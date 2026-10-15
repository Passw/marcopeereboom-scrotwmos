/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * virtio_gpu -- the VM's GPU device, the no-GPU path (2D)
 * (doc/design-vm-gpu.md).
 *
 * The guest's kernel drives it as any virtio-gpu: it makes resources,
 * images in its own RAM described by a scatter list, sets one on the
 * scanout and flushes what changed.  The flush copies the flushed
 * rectangle, row by row, from guest RAM into the pixel window dom0
 * already reads.  Nothing else leaves the VMM: no resource has a host
 * copy, and no command reaches another process.
 *
 * Present only with -G.  It offers VERSION_1 alone: no 3D, no EDID, no
 * blobs, no capset.  A guest that accepts more never gets FEATURES_OK.
 * Every 3D command is refused, counted, and its first said once.
 *
 * Served as the disk is: on the vcpu that wrote QueueNotify, under the
 * device's mutex, in ring order.  The ring is the guest's and hostile:
 * each command is copied out of the chain once, into this file's own
 * buffer, and only the copy is checked and used.  A descriptor outside
 * guest RAM, or a scatter entry outside it, is a lie: the guest halts
 * (vq_wedge).  A command that breaks a bound is the guest's error: it is
 * answered with an error and changes nothing.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/mman.h>

#include <err.h>
#include <malloc.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define VGPU_VENDOR	0x006d7773	/* "swm" */
#define VGPU_NQUEUES	2		/* control 0, cursor 1 */
/*
 * A command's descriptors at most: ATTACH_BACKING's 16384 entries are
 * 256 KiB, one descriptor a page when the guest's kernel vmallocs them,
 * plus the command and the response.
 */
#define VGPU_NSEGS	72
#define VF_WORDS	2

/* Bounds (doc/design-vm-gpu.md, "Bounds"). */
#define VGPU_RES_MAX		64		/* 2D resources a VM */
#define VGPU_DIM_MAX		8192
#define VGPU_RES_BYTES_MAX	(64ULL << 20)
#define VGPU_ENT_RES_MAX	16384		/* scatter entries a resource */
#define VGPU_ENT_VM_MAX		65536		/* scatter entries a VM */
#define VGPU_CMD_MAX		(32 + 16 * VGPU_ENT_RES_MAX)

/* The scanout's mode as GET_DISPLAY_INFO tells it; the guest sets its own. */
#define VGPU_DISPLAY_W	1920
#define VGPU_DISPLAY_H	1080

struct vgpu_ent {
	uint64_t	addr;
	uint32_t	len;
};

struct vgpu_res {
	uint32_t	 id;		/* 0: free slot */
	uint32_t	 format;
	uint32_t	 width, height;
	struct vgpu_ent	*ent;		/* NULL: no backing */
	uint32_t	 nent;
	uint64_t	 bytes;		/* the entries' sum */
};

static struct {
	pthread_mutex_t	 mtx;
	int		 enabled;
	uint32_t	 status;
	uint32_t	 dev_feat_sel;
	uint32_t	 drv_feat_sel;
	uint32_t	 drv_feat[VF_WORDS];
	uint32_t	 queue_sel;
	uint32_t	 isr;
	struct vq	 q[VGPU_NQUEUES];

	struct vgpu_res	 res[VGPU_RES_MAX];
	uint32_t	 nent;		/* scatter entries held, a VM */
	uint32_t	 scanout;	/* its resource id; 0: off */
	struct vgpu_rect sr;		/* the scanout's rectangle */

	uint32_t	 said;		/* VGPU_SAID_*: refusals said once */
	uint64_t	 refused;

	struct vq_seg	 segs[VGPU_NSEGS];
	/* The command, copied out of the guest's chain. */
	uint8_t		 cmd[VGPU_CMD_MAX] __attribute__((aligned(8)));
} vg = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
};

#define VGPU_SAID_3D	0x01
#define VGPU_SAID_CMD	0x02
#define VGPU_SAID_FEAT	0x04

/* A refusal: counted; the first of each kind said, one line. */
static void
refuse(uint32_t kind, const char *what)
{
	vg.refused++;
	if (vg.said & kind)
		return;
	vg.said |= kind;
	warnx("vgpu: refused %s", what);
}

static void
raise_irq(struct vm *vm)
{
	vg.isr |= INT_VRING;
	vq_irq(vm, VGPU_IRQ, 1);
}

static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vg.status, "virtio-gpu", what);
}

static struct vgpu_res *
res_find(uint32_t id)
{
	size_t	i;

	if (id == 0)
		return (NULL);
	for (i = 0; i < VGPU_RES_MAX; i++)
		if (vg.res[i].id == id)
			return (&vg.res[i]);
	return (NULL);
}

static void
res_detach(struct vgpu_res *r)
{
	vg.nent -= r->nent;
	free(r->ent);
	r->ent = NULL;
	r->nent = 0;
	r->bytes = 0;
}

static void
res_free(struct vgpu_res *r)
{
	if (vg.scanout == r->id)
		vg.scanout = 0;
	res_detach(r);
	memset(r, 0, sizeof(*r));
}

/*
 * Device reset: every resource and the scanout go with what the driver
 * negotiated.
 */
static void
vgpu_reset(void)
{
	size_t	i;

	for (i = 0; i < VGPU_RES_MAX; i++)
		if (vg.res[i].id != 0)
			res_free(&vg.res[i]);
	memset(vg.q, 0, sizeof(vg.q));
	memset(vg.drv_feat, 0, sizeof(vg.drv_feat));
	vg.scanout = 0;
	vg.status = 0;
	vg.isr = 0;
	vg.dev_feat_sel = 0;
	vg.drv_feat_sel = 0;
	vg.queue_sel = 0;
}

/* A rectangle not empty and inside w x h, in 64 bits. */
static int
rect_in(const struct vgpu_rect *r, uint32_t w, uint32_t h)
{
	return (r->width != 0 && r->height != 0 &&
	    (uint64_t)r->x + r->width <= w && (uint64_t)r->y + r->height <= h);
}

/*
 * len bytes from offset off of r's backing into dst, entry by entry,
 * never past an entry's end.  0, or -1 past the backing (the caller
 * checked it is not).
 */
static int
res_read(struct vm *vm, const struct vgpu_res *r, uint64_t off, uint8_t *dst,
    uint64_t len)
{
	const uint8_t	*p;
	uint64_t	 n;
	uint32_t	 i;

	for (i = 0; i < r->nent && len > 0; i++) {
		if (off >= r->ent[i].len) {
			off -= r->ent[i].len;
			continue;
		}
		n = r->ent[i].len - off;
		if (n > len)
			n = len;
		if ((p = vm_gpa(vm, r->ent[i].addr + off, n)) == NULL)
			return (-1);
		memcpy(dst, p, (size_t)n);
		dst += n;
		len -= n;
		off = 0;
	}
	return (len == 0 ? 0 : -1);
}

/* GET_DISPLAY_INFO: one scanout, enabled. */
static uint32_t
cmd_display_info(uint8_t *resp, uint32_t *rlen)
{
	struct vgpu_resp_display_info	d;

	memset(&d, 0, sizeof(d));
	d.pmodes[0].r.width = VGPU_DISPLAY_W;
	d.pmodes[0].r.height = VGPU_DISPLAY_H;
	d.pmodes[0].enabled = 1;
	memcpy(resp, &d, sizeof(d));
	*rlen = sizeof(d);
	return (VGPU_RESP_OK_DISPLAY_INFO);
}

static uint32_t
cmd_create_2d(const uint8_t *c)
{
	struct vgpu_resource_create_2d	a0, *a = &a0;
	struct vgpu_res			*r = NULL;
	size_t				 i;

	memcpy(&a0, c, sizeof(a0));
	if (a->resource_id == 0 || res_find(a->resource_id) != NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if ((a->format != VGPU_FORMAT_B8G8R8X8 &&
	    a->format != VGPU_FORMAT_B8G8R8A8) || a->width == 0 ||
	    a->height == 0 || a->width > VGPU_DIM_MAX ||
	    a->height > VGPU_DIM_MAX ||
	    (uint64_t)a->width * 4 * a->height > VGPU_RES_BYTES_MAX)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	for (i = 0; i < VGPU_RES_MAX && r == NULL; i++)
		if (vg.res[i].id == 0)
			r = &vg.res[i];
	if (r == NULL)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	r->id = a->resource_id;
	r->format = a->format;
	r->width = a->width;
	r->height = a->height;
	return (VGPU_RESP_OK_NODATA);
}

static uint32_t
cmd_unref(const uint8_t *c)
{
	struct vgpu_resource_unref	a0, *a = &a0;
	struct vgpu_res			*r;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	res_free(r);
	return (VGPU_RESP_OK_NODATA);
}

/*
 * ATTACH_BACKING: the entries, copied once with the command, kept in
 * this file's own table.  Each inside guest RAM, or the guest lied.
 */
static uint32_t
cmd_attach(struct vm *vm, const uint8_t *c, uint32_t clen, int *hostile)
{
	struct vgpu_resource_attach_backing	a0, *a = &a0;
	struct vgpu_mem_entry			e;
	struct vgpu_res				*r;
	struct vgpu_ent				*t;
	uint64_t				 sum = 0, bytes;
	uint32_t				 i;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	/* At most an entry a page of the image, and 16384. */
	bytes = (uint64_t)r->width * 4 * r->height;
	if (r->ent != NULL || a->nr_entries == 0 ||
	    a->nr_entries > VGPU_ENT_RES_MAX ||
	    a->nr_entries > (bytes + 4095) / 4096 ||
	    clen != sizeof(*a) + (uint64_t)a->nr_entries * sizeof(e))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg.nent + a->nr_entries > VGPU_ENT_VM_MAX)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	for (i = 0; i < a->nr_entries; i++) {
		memcpy(&e, c + sizeof(*a) + (size_t)i * sizeof(e), sizeof(e));
		if (e.length == 0)
			return (VGPU_RESP_ERR_INVALID_PARAMETER);
		/* Outside guest RAM: the guest lied (decision 6). */
		if (vm_gpa(vm, e.addr, e.length) == NULL) {
			*hostile = 1;
			return (VGPU_RESP_ERR_INVALID_PARAMETER);
		}
		sum += e.length;
	}
	if (sum < bytes)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if ((t = calloc(a->nr_entries, sizeof(*t))) == NULL)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	for (i = 0; i < a->nr_entries; i++) {
		memcpy(&e, c + sizeof(*a) + (size_t)i * sizeof(e), sizeof(e));
		t[i].addr = e.addr;
		t[i].len = e.length;
	}
	r->ent = t;
	r->nent = a->nr_entries;
	r->bytes = sum;
	vg.nent += a->nr_entries;
	return (VGPU_RESP_OK_NODATA);
}

static uint32_t
cmd_detach(const uint8_t *c)
{
	struct vgpu_resource_detach_backing	a0, *a = &a0;
	struct vgpu_res				*r;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (r->ent == NULL)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg.scanout == r->id)
		vg.scanout = 0;
	res_detach(r);
	return (VGPU_RESP_OK_NODATA);
}

/* TRANSFER_TO_HOST_2D: checked; the copy is the flush's. */
static uint32_t
cmd_transfer(const uint8_t *c)
{
	struct vgpu_transfer_to_host_2d	a0, *a = &a0;
	struct vgpu_res			*r;
	uint64_t			 stride, need;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (r->ent == NULL || !rect_in(&a->r, r->width, r->height))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	stride = (uint64_t)r->width * 4;
	need = (uint64_t)(a->r.height - 1) * stride + (uint64_t)a->r.width * 4;
	/* Neither sum wraps: offset first, then what is left of it. */
	if (a->offset > r->bytes || need > r->bytes - a->offset)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	return (VGPU_RESP_OK_NODATA);
}

static uint32_t
cmd_set_scanout(struct vm *vm, const uint8_t *c)
{
	struct vgpu_set_scanout	 a0, *a = &a0;
	struct vgpu_res		*r;

	memcpy(&a0, c, sizeof(a0));
	if (a->scanout_id != 0)
		return (VGPU_RESP_ERR_INVALID_SCANOUT_ID);
	if (a->resource_id == 0) {
		vg.scanout = 0;
		return (VGPU_RESP_OK_NODATA);
	}
	if ((r = res_find(a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (r->ent == NULL || !rect_in(&a->r, r->width, r->height) ||
	    (uint64_t)r->width * 4 * r->height > vm->fb_size)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	vg.scanout = r->id;
	vg.sr = a->r;
	return (VGPU_RESP_OK_NODATA);
}

/*
 * RESOURCE_FLUSH: of the resource on the scanout, the rectangle copied
 * row by row from guest RAM into the window, at y * stride + x * 4,
 * stride the resource's width * 4.  Another resource's flush copies
 * nothing.
 */
static uint32_t
cmd_flush(struct vm *vm, const uint8_t *c, int *hostile)
{
	struct vgpu_resource_flush	a0, *a = &a0;
	struct vgpu_res			*r;
	uint64_t			 stride, off, y;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (!rect_in(&a->r, r->width, r->height))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg.scanout != r->id || r->ent == NULL)
		return (VGPU_RESP_OK_NODATA);
	stride = (uint64_t)r->width * 4;
	for (y = a->r.y; y < (uint64_t)a->r.y + a->r.height; y++) {
		off = y * stride + (uint64_t)a->r.x * 4;
		/* set_scanout bounded the whole resource to the window. */
		if (res_read(vm, r, off, vm->fb + off,
		    (uint64_t)a->r.width * 4) != 0) {
			*hostile = 1;
			return (VGPU_RESP_ERR_UNSPEC);
		}
	}
	return (VGPU_RESP_OK_NODATA);
}

/* The bytes a command of type t is, exactly; 0: not one this path takes. */
static uint32_t
cmd_size(uint32_t t)
{
	switch (t) {
	case VGPU_CMD_GET_DISPLAY_INFO:
		return (sizeof(struct vgpu_ctrl_hdr));
	case VGPU_CMD_RESOURCE_CREATE_2D:
		return (sizeof(struct vgpu_resource_create_2d));
	case VGPU_CMD_RESOURCE_UNREF:
		return (sizeof(struct vgpu_resource_unref));
	case VGPU_CMD_SET_SCANOUT:
		return (sizeof(struct vgpu_set_scanout));
	case VGPU_CMD_RESOURCE_FLUSH:
		return (sizeof(struct vgpu_resource_flush));
	case VGPU_CMD_TRANSFER_TO_HOST_2D:
		return (sizeof(struct vgpu_transfer_to_host_2d));
	case VGPU_CMD_RESOURCE_ATTACH_BACKING:
		return (sizeof(struct vgpu_resource_attach_backing));
	case VGPU_CMD_RESOURCE_DETACH_BACKING:
		return (sizeof(struct vgpu_resource_detach_backing));
	default:
		return (0);
	}
}

/*
 * One control command, already copied into vg.cmd (clen bytes): the
 * response type and its length into resp.  *hostile set when the guest
 * named memory not its own.
 */
static uint32_t
cmd_run(struct vm *vm, uint32_t clen, uint8_t *resp, uint32_t *rlen,
    int *hostile)
{
	struct vgpu_ctrl_hdr	h0, *h = &h0;
	uint32_t		need;

	*rlen = sizeof(struct vgpu_ctrl_hdr);
	if (clen < sizeof(*h))
		return (VGPU_RESP_ERR_UNSPEC);
	memcpy(&h0, vg.cmd, sizeof(h0));
	if (h->type >= VGPU_CMD_CTX_CREATE && h->type < VGPU_CMD_UPDATE_CURSOR) {
		refuse(VGPU_SAID_3D, "a 3D command on the no-GPU path");
		return (VGPU_RESP_ERR_UNSPEC);
	}
	if ((need = cmd_size(h->type)) == 0) {
		refuse(VGPU_SAID_CMD, "a command this path does not take");
		return (VGPU_RESP_ERR_UNSPEC);
	}
	/* Exactly the command; ATTACH_BACKING its entries after. */
	if (h->type == VGPU_CMD_RESOURCE_ATTACH_BACKING ? clen < need :
	    clen != need)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	switch (h->type) {
	case VGPU_CMD_GET_DISPLAY_INFO:
		return (cmd_display_info(resp, rlen));
	case VGPU_CMD_RESOURCE_CREATE_2D:
		return (cmd_create_2d(vg.cmd));
	case VGPU_CMD_RESOURCE_UNREF:
		return (cmd_unref(vg.cmd));
	case VGPU_CMD_SET_SCANOUT:
		return (cmd_set_scanout(vm, vg.cmd));
	case VGPU_CMD_RESOURCE_FLUSH:
		return (cmd_flush(vm, vg.cmd, hostile));
	case VGPU_CMD_TRANSFER_TO_HOST_2D:
		return (cmd_transfer(vg.cmd));
	case VGPU_CMD_RESOURCE_ATTACH_BACKING:
		return (cmd_attach(vm, vg.cmd, clen, hostile));
	default:
		return (cmd_detach(vg.cmd));
	}
}

/*
 * A chain: its readable descriptors first, then its writable ones, as
 * the spec lays a request.  The readable bytes are copied into vg.cmd
 * (at most VGPU_CMD_MAX, more is the guest's error); the response goes
 * into the writable ones.  0, or -1 when the chain's shape lies.
 */
static int
chain_split(uint32_t n, uint32_t *clen, uint32_t *wfirst, int *toolong)
{
	uint32_t	i, len = 0;

	*toolong = 0;
	for (i = 0; i < n && !vg.segs[i].write; i++) {
		if (vg.segs[i].len > VGPU_CMD_MAX - len) {
			*toolong = 1;
			len = VGPU_CMD_MAX;
			continue;
		}
		if (!*toolong && vg.segs[i].len > 0)
			memcpy(vg.cmd + len, vg.segs[i].p, vg.segs[i].len);
		len += vg.segs[i].len;
	}
	*wfirst = i;
	for (; i < n; i++)
		if (!vg.segs[i].write)
			return (-1);
	/* Too long: nothing of it is the request, not even its header. */
	*clen = *toolong ? 0 : len;
	return (0);
}

/* The bytes the writable descriptors hold. */
static uint64_t
wbytes(uint32_t wfirst, uint32_t n)
{
	uint64_t	b = 0;
	uint32_t	i;

	for (i = wfirst; i < n; i++)
		b += vg.segs[i].len;
	return (b);
}

/* The response, header first, into the writable descriptors. */
static uint32_t
resp_put(uint32_t wfirst, uint32_t n, const uint8_t *resp, uint32_t rlen)
{
	uint32_t	i, k, put = 0;

	for (i = wfirst; i < n && put < rlen; i++) {
		k = vg.segs[i].len < rlen - put ? vg.segs[i].len : rlen - put;
		if (k == 0)
			continue;
		memcpy(vg.segs[i].p, resp + put, k);
		put += k;
	}
	return (put);
}

/*
 * A queue, one ring's worth a pass, in order.  The control queue runs
 * each command; the cursor queue's are taken and dropped: dom0 draws
 * the pointer.
 */
static void
queue_drain(struct vm *vm, int qi)
{
	struct vq		*q = &vg.q[qi];
	struct vgpu_ctrl_hdr	 req, rh;
	uint8_t			 resp[sizeof(struct vgpu_resp_display_info)];
	uint32_t		 k, n, clen, wfirst, rlen, type, put;
	uint16_t		 head;
	int			 rv, irq = 0, toolong, hostile;

	for (k = 0; k < q->num && vq_live(q, vg.status) && !vm_stopping();
	    k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vg.segs, VGPU_NSEGS, &n) != 0 ||
		    chain_split(n, &clen, &wfirst, &toolong) != 0) {
			wedge(vm, "descriptor chain");
			break;
		}
		/*
		 * The cursor queue: the guest's kernel asks for no response
		 * (it posts no writable part), and dom0 draws the pointer, so
		 * each command is taken and done with.
		 */
		if (qi == VGPU_CURSOR_VQ) {
			if ((rv = vq_used(vm, q, head, 0)) < 0) {
				wedge(vm, "used ring");
				break;
			}
			irq |= rv;
			continue;
		}
		/* A control command with no room for a response header lied. */
		if (wbytes(wfirst, n) < sizeof(rh)) {
			wedge(vm, "no room for a response");
			break;
		}
		memset(resp, 0, sizeof(resp));
		hostile = 0;
		rlen = sizeof(rh);
		if (toolong)
			type = VGPU_RESP_ERR_INVALID_PARAMETER;
		else
			type = cmd_run(vm, clen, resp, &rlen, &hostile);
		if (hostile) {
			wedge(vm, "memory outside the guest's");
			break;
		}
		/* The whole response, or only an error header: never a part. */
		if (wbytes(wfirst, n) < rlen) {
			type = VGPU_RESP_ERR_UNSPEC;
			rlen = sizeof(rh);
		}
		/* The request's fence, echoed: answered in order, at once. */
		memset(&rh, 0, sizeof(rh));
		rh.type = type;
		if (clen >= sizeof(req)) {
			memcpy(&req, vg.cmd, sizeof(req));
			rh.flags = req.flags & VGPU_FLAG_FENCE;
			rh.fence_id = rh.flags ? req.fence_id : 0;
		}
		memcpy(resp, &rh, sizeof(rh));
		put = resp_put(wfirst, n, resp, rlen);
		rv = vq_used(vm, q, head, put);
		if (rv < 0) {
			wedge(vm, "used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		raise_irq(vm);
}

/* FEATURES_OK only for exactly what was offered: VERSION_1. */
static void
status_write(uint32_t v)
{
	if (v == 0) {
		vgpu_reset();
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vg.drv_feat[0] != 0 || vg.drv_feat[1] != VF_VERSION_1)) {
		v &= ~VIRTIO_S_FEATURES_OK;
		refuse(VGPU_SAID_FEAT, "features not offered");
	}
	vg.status = v | (vg.status & VIRTIO_S_NEEDS_RESET);
}

/* Config space: events_read 0, num_scanouts 1, num_capsets 0. */
static uint32_t
mmio_read(uint64_t off)
{
	const struct vq	*q = vg.queue_sel < VGPU_NQUEUES ?
	    &vg.q[vg.queue_sel] : NULL;

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_GPU);
	case R_VENDOR_ID:
		return (VGPU_VENDOR);
	case R_DEV_FEAT:
		return (vg.dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VGPU_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vg.isr);
	case R_STATUS:
		return (vg.status);
	case R_CONFIG + VGPU_CFG_NUM_SCANOUTS:
		return (1);
	/*
	 * No shared memory region on this path: ~0, as the spec says.  A
	 * length of 0 would be a region of no bytes at address 0, which
	 * the guest's driver fails to reserve, and it would not load.
	 */
	case R_SHM_LEN_LO:
	case R_SHM_LEN_HI:
	case R_SHM_BASE_LO:
	case R_SHM_BASE_HI:
		return (0xffffffffU);
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vg.queue_sel < VGPU_NQUEUES ?
	    &vg.q[vg.queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vg.dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vg.drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vg.drv_feat_sel < VF_WORDS)
			vg.drv_feat[vg.drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vg.queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v < VGPU_NQUEUES)
			queue_drain(vm, (int)v);
		break;
	case R_INT_ACK:
		vg.isr &= ~v;
		if (vg.isr == 0)
			vq_irq(vm, VGPU_IRQ, 0);
		break;
	case R_STATUS:
		status_write(v);
		break;
	case R_QUEUE_NUM:
	case R_QUEUE_READY:
	case R_QUEUE_DESC_LO:
	case R_QUEUE_DESC_HI:
	case R_QUEUE_DRV_LO:
	case R_QUEUE_DRV_HI:
	case R_QUEUE_DEV_LO:
	case R_QUEUE_DEV_HI:
		if (q != NULL)
			vq_queue_write(vm, q, off, v, VGPU_QUEUE_MAX,
			    &vg.status, "virtio-gpu");
		break;
	default:
		/* events_clear: no event is ever set. */
		break;
	}
}

/* An MMIO exit: 1 inside the window and handled, 0 not ours. */
int
vgpu_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	uint32_t	v;

	if (!vg.enabled || addr < VGPU_MMIO_BASE ||
	    addr - VGPU_MMIO_BASE >= VGPU_MMIO_SIZE)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);
	(void)pthread_mutex_lock(&vg.mtx);
	if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, addr - VGPU_MMIO_BASE, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(addr - VGPU_MMIO_BASE);
			memcpy(data, &v, sizeof(v));
		}
	}
	(void)pthread_mutex_unlock(&vg.mtx);
	return (1);
}

/*
 * -G: the path the monitor named.  Only "none" is served by this build;
 * the 3D paths need vmm-gfx.  The window must exist: the flush
 * has nowhere else to go.
 */
int
vgpu_start(struct vm *vm, const char *path)
{
	if (strcmp(path, "none") != 0) {
		warnx("vgpu: path %s: only none in this build", path);
		return (-1);
	}
	if (vm->fb == NULL || vm->fb == MAP_FAILED || vm->fb_size == 0) {
		warnx("vgpu: no pixel window to flush into");
		return (-1);
	}
	/*
	 * The seccomp filter refuses mmap: a scatter table grown later
	 * must come from the heap's brk arena, as the share pins it.
	 */
	(void)mallopt(M_MMAP_MAX, 0);
	(void)mallopt(M_ARENA_MAX, 1);
	vgpu_reset();
	vg.said = 0;
	vg.refused = 0;
	vg.enabled = 1;
	return (0);
}

void
vgpu_stop(void)
{
	vg.enabled = 0;
}
