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
 * fuzz_vgpu -- libFuzzer harness for the GPU device (vmm/virtio_gpu.c,
 * doc/design-vm-gpu.md): the command parser, the 2D copy
 * and the 3D front, driven through the device's registers as the guest's
 * kernel drives it.  Guest RAM and the pixel window each sit between
 * PROT_NONE guard pages, so a read or a copy one byte outside either
 * faults, and AddressSanitizer catches the device's own buffers.
 *
 * An input is a byte that names the path -- 0 none, 1 nctx, 2 venus,
 * modulo 3 -- then a run of records, each one command chain, on a device
 * started afresh at the start of the input:
 *
 *	u8	flags	bit 0: the cursor queue, not the control queue
 *			bit 1: the command split over two descriptors
 *			bit 2: no response descriptor
 *			bit 3: the response split over two descriptors
 *			bit 4: held: posted with no notify, so the next
 *			notify serves it with the chains after it
 *			bit 5: long: the command is clen * 256 bytes
 *			(capped to a slot), its first 64 the input's and
 *			the rest zero, so a short input names a command
 *			past the device's largest
 *	u8	rsel	the response's length, rsel * 8
 *	u24	clen	the command's length, little-endian (capped to
 *			what is left of the input, and to a slot)
 *	clen bytes	the command, as the guest wrote it (64 when long)
 *
 * Up to SLOTS chains are in flight, each in its own descriptors, command
 * and response; a chain that fills the last slot is notified, held or
 * not, and so is a held chain the input ends on.
 *
 * On a 3D path the device's peer is the fake vmm-gfx (vgfx_fake.c) on a
 * thread of its own: it replies OK to every CTX_CREATE and BLOB_CREATE,
 * signals every FENCE, and checks every message -- its length, SUBMIT's
 * pieces in order, and no descriptor.  A held chain is answered by the
 * device's io thread, so after each notify the harness waits for every
 * chain in flight; one never answered is a bug.
 *
 * The rings and descriptors are this harness's, well formed: the
 * transport's own checks (a ring or descriptor outside RAM, a loop, a
 * bad index) are test_virtqueue's, not this.  What is fuzzed is what the
 * guest writes in the chain.
 *
 * After each notify every chain in flight must be used, exactly once --
 * in order on the no-GPU path, in any order on a 3D path, where a held
 * chain is answered after those that came behind it; on the control
 * queue a response of a length virtio-gpu defines for its type, inside
 * the response descriptors and nothing written past it, with the fence
 * echoed only of a command that asked for one, and every other header
 * field 0; on the cursor queue nothing written.  The guest halted only
 * for a cause: a control chain with no room for a response, or, on the
 * no-GPU path, a scatter entry outside RAM (ATTACH_BACKING).  vmm-gfx
 * saw nothing that broke the protocol.  Anything else is a bug, and
 * abort() says so.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/vgpu_wire.h"
#include "regress/vgfx_fake.h"

#include <sys/mman.h>

#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE	(8ULL << 20)
#define FB_SIZE		(1ULL << 20)
#define QNUM		16
#define NQUEUES		2	/* control, cursor */

/* Each queue's rings: the control queue's, then the cursor queue's. */
#define Q_SPAN		0x3000ULL
#define Q_DESC(q)	(0x10000ULL + (q) * Q_SPAN)
#define Q_AVAIL(q)	(Q_DESC(q) + 0x1000ULL)
#define Q_USED(q)	(Q_DESC(q) + 0x2000ULL)

/* Each chain in flight: four descriptors, a command and a response. */
#define SLOTS		4
#define SLOT_DESC	4
/*
 * The device's largest command, virtio_gpu.c's VGPU_CMD_MAX: SUBMIT_3D
 * of 1 MiB.  Past it not even the header is read: no fence echoed, no
 * command run.
 */
#define DEV_CMD_MAX	(sizeof(struct vgpu_cmd_submit) + VGW_SUBMIT_MAX)
#define CMD_MAX		0x110000ULL	/* above the device's largest */
#define CMD_BUF(s)	(0x20000ULL + (s) * CMD_MAX)
#define RESP_MAX	(255 * 8)
#define RESP_BUF(s)	(CMD_BUF(SLOTS) + (s) * 0x1000ULL)

#define REC_HDR		5
#define F_CURSOR	0x01
#define F_SPLIT		0x02
#define F_NORESP	0x04
#define F_RSPLIT	0x08
#define F_HOLD		0x10
#define F_LONG		0x20
#define LONG_HEAD	64

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			 VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define F3D		(VGPU_F_VIRGL | VGPU_F_RESOURCE_BLOB | \
			 VGPU_F_CONTEXT_INIT)
#define WAIT_MS		5000	/* a chain's answer, at most */

_Static_assert(DEV_CMD_MAX < CMD_MAX, "a slot cannot hold a too-long command");
_Static_assert(SLOTS * SLOT_DESC <= QNUM, "the slots outgrow the ring");
_Static_assert(RESP_BUF(SLOTS) <= RAM_SIZE, "the slots outgrow RAM");

/* A chain in flight: what it was, to check what it got. */
struct slot {
	uint32_t		q;
	uint8_t			flags;
	uint32_t		rlen;
	uint32_t		clen;
	struct vgpu_ctrl_hdr	req;	/* the command's header, if whole */
};

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

static struct vm	vm;
static struct slot	slot[SLOTS];
static uint32_t		nslot;
static uint16_t		avail_idx[NQUEUES];
static uint16_t		before[NQUEUES];	/* used, as the batch began */
static int		halted;
static int		path3d;		/* 0 none, else the capset's size */
static int		gfx = -1;	/* the fake vmm-gfx's end */
static pthread_t	gfx_thread;
static struct vgfx_stats gfx_st;
static int		gfx_stop;

/* A drm capset's head; a Venus capset of zeroes, use_guest_vram 0. */
static const uint32_t	drm_cap[8] = { 1, 1, 6, 0, 3, 0, 0, 0 };
static const uint8_t	venus_cap[160];

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	(void)why;
	__atomic_store_n(&halted, 1, __ATOMIC_RELEASE);
}

int
vm_stopping(void)
{
	return (0);
}

static int
is_halted(void)
{
	return (__atomic_load_n(&halted, __ATOMIC_ACQUIRE));
}

/* len bytes between a PROT_NONE page on each side; never unmapped. */
static uint8_t *
guarded(size_t len)
{
	size_t	 pg;
	uint8_t	*p;

	pg = (size_t)sysconf(_SC_PAGESIZE);
	p = mmap(NULL, len + 2 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
	    -1, 0);
	if (p == MAP_FAILED ||
	    mprotect(p + pg, len, PROT_READ | PROT_WRITE) != 0)
		abort();
	return (p + pg);
}

static uint32_t
reg_read(uint64_t off)
{
	uint8_t		data[4];
	uint32_t	v;

	if (vgpu_mmio(&vm, VGPU_MMIO_BASE + off, sizeof(data), data, 0) != 1)
		abort();
	memcpy(&v, data, sizeof(v));
	return (v);
}

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t	data[4];

	memcpy(data, &v, sizeof(data));
	if (vgpu_mmio(&vm, VGPU_MMIO_BASE + off, sizeof(data), data, 1) != 1)
		abort();
}

static void
desc_set(uint32_t q, uint16_t i, uint64_t addr, uint32_t len,
    uint16_t flags, uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(vm.ram + Q_DESC(q) + VRING_DESC_SIZE(i), &d, sizeof(d));
}

static void
queue_up(uint32_t q)
{
	reg_write(R_QUEUE_SEL, q);
	reg_write(R_QUEUE_NUM, QNUM);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)Q_DESC(q));
	reg_write(R_QUEUE_DESC_HI, 0);
	reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL(q));
	reg_write(R_QUEUE_DRV_HI, 0);
	reg_write(R_QUEUE_DEV_LO, (uint32_t)Q_USED(q));
	reg_write(R_QUEUE_DEV_HI, 0);
	reg_write(R_QUEUE_READY, 1);
}

static void *
gfx_main(void *arg)
{
	(void)arg;
	vgfx_serve(gfx, &gfx_st, &gfx_stop, 0, 0);
	return (NULL);
}

/*
 * The last input's device stopped -- its socket closed, so the fake's
 * serve ends -- and the fake checked: nothing it got broke the protocol.
 */
static void
device_down(void)
{
	vgpu_stop();
	if (gfx == -1)
		return;
	if (pthread_join(gfx_thread, NULL) != 0 || gfx_st.bad != 0)
		abort();
	(void)close(gfx);
	gfx = -1;
}

/*
 * A device started afresh on the input's path, both queues live: what
 * every input starts from.  vgpu_start forgets what was refused and said,
 * so each input's coverage is its own.  A 3D path gets a fresh pair and
 * the fake vmm-gfx, its CAPSET queued ahead of the setup's read.
 */
static void
driver_up(int p)
{
	static const char	*paths[] = { "none", "nctx", "venus" };
	uint8_t			 buf[VGW_READ_GFX];
	int			 sv[2] = { -1, -1 };

	device_down();
	path3d = 0;
	if (p != 0) {
		if (vgfx_pair(sv) != 0)
			abort();
		gfx = sv[1];
		if (p == 1)
			path3d = vgfx_capset(gfx, 6, 0, drm_cap,
			    sizeof(drm_cap)) == 0 ? (int)sizeof(drm_cap) : 0;
		else
			path3d = vgfx_capset(gfx, 4, 0, venus_cap,
			    sizeof(venus_cap)) == 0 ?
			    (int)sizeof(venus_cap) : 0;
		if (path3d == 0)
			abort();
	}
	if (vgpu_start(&vm, paths[p], sv[0], -1) != 0)
		abort();
	if (p != 0) {
		if (vgfx_recv(gfx, buf, 1000) != sizeof(struct vgw_hello))
			abort();
		memset(&gfx_st, 0, sizeof(gfx_st));
		if (pthread_create(&gfx_thread, NULL, gfx_main, NULL) != 0)
			abort();
	}
	reg_write(R_STATUS, 0);
	memset(vm.ram + Q_DESC(0), 0, Q_DESC(NQUEUES) - Q_DESC(0));
	memset(avail_idx, 0, sizeof(avail_idx));
	nslot = 0;
	halted = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, VF_VERSION_1);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, p != 0 ? F3D : 0);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	queue_up(VGPU_CONTROL_VQ);
	queue_up(VGPU_CURSOR_VQ);
	reg_write(R_STATUS, STATUS_LIVE);
	if (reg_read(R_STATUS) != STATUS_LIVE)
		abort();
}

/* A response's length is one its type has on this path. */
static int
resp_ok(uint32_t t, uint32_t len)
{
	if (t >= VGPU_RESP_ERR_UNSPEC && t <= VGPU_RESP_ERR_INVALID_PARAMETER)
		return (len == sizeof(struct vgpu_ctrl_hdr));
	switch (t) {
	case VGPU_RESP_OK_NODATA:
		return (len == sizeof(struct vgpu_ctrl_hdr));
	case VGPU_RESP_OK_DISPLAY_INFO:
		return (!path3d &&
		    len == sizeof(struct vgpu_resp_display_info));
	case VGPU_RESP_OK_CAPSET_INFO:
		return (path3d &&
		    len == sizeof(struct vgpu_resp_capset_info));
	case VGPU_RESP_OK_CAPSET:
		return (path3d &&
		    len == sizeof(struct vgpu_ctrl_hdr) + (uint32_t)path3d);
	default:
		return (0);
	}
}

/* Did this chain give the device a cause to halt the guest? */
static int
halt_cause(const struct slot *s)
{
	if (s->q != VGPU_CONTROL_VQ)
		return (0);
	if ((s->flags & F_NORESP) || s->rlen < sizeof(struct vgpu_ctrl_hdr))
		return (1);
	return (!path3d && s->clen >= sizeof(s->req) &&
	    s->clen <= DEV_CMD_MAX &&
	    s->req.type == VGPU_CMD_RESOURCE_ATTACH_BACKING);
}

/* Slot i's chain, answered with ue: its response checked. */
static void
check_used(uint32_t i, const struct vring_used_elem *ue)
{
	const struct slot	*s = &slot[i];
	struct vgpu_ctrl_hdr	 r;
	const uint8_t		*resp = vm.ram + RESP_BUF(i);
	uint32_t		 k, fence;

	if (s->q == VGPU_CURSOR_VQ) {
		for (k = 0; k < RESP_MAX; k++)
			if (resp[k] != 0)
				abort();
		if (ue->len != 0)
			abort();
		return;
	}
	if (ue->len > s->rlen)
		abort();
	for (k = ue->len; k < RESP_MAX; k++)
		if (resp[k] != 0)
			abort();
	memcpy(&r, resp, sizeof(r));
	if (!resp_ok(r.type, ue->len))
		abort();
	fence = s->clen >= sizeof(s->req) && s->clen <= DEV_CMD_MAX &&
	    (s->req.flags & VGPU_FLAG_FENCE) != 0;
	/*
	 * The no-GPU path echoes every fence asked for; a 3D path clears it
	 * on a fence it refuses (on a ring past the last, or not above its
	 * timeline's last).
	 */
	if (r.flags != (fence ? VGPU_FLAG_FENCE : 0) &&
	    !(path3d && fence && r.flags == 0))
		abort();
	if (r.fence_id != (r.flags ? s->req.fence_id : 0) ||
	    r.ctx_id != 0 || r.ring_idx != 0 ||
	    r.padding[0] != 0 || r.padding[1] != 0 || r.padding[2] != 0)
		abort();
}

/* Slot i's place among its queue's chains in flight. */
static uint32_t
ring_pos(uint32_t i)
{
	uint32_t	j, n = 0;

	for (j = 0; j < i; j++)
		n += slot[j].q == slot[i].q;
	return (n);
}

/* The used index of q, as the device published it. */
static uint16_t
used_idx(uint32_t q)
{
	return (__atomic_load_n((uint16_t *)(vm.ram + Q_USED(q) +
	    VRING_USED_IDX), __ATOMIC_ACQUIRE));
}

/*
 * The chains in flight, notified queue by queue: each used once -- in
 * order on the no-GPU path -- unless the guest was halted for a cause one
 * of them gave.  On a 3D path the io thread answers held chains, so the
 * used index is waited for; and it may take a chain before its notify,
 * when the socket drains, as a device may, so the used index is the one
 * read as the batch's first chain was posted.
 */
static void
notify(void)
{
	struct vring_used_elem	ue;
	struct timespec		ts = { 0, 100 * 1000 };
	uint16_t		after;
	uint32_t		i, q, n, k, seen[SLOTS];
	int			w;

	for (q = 0; q < NQUEUES; q++) {
		for (i = 0, n = 0; i < nslot; i++)
			if (slot[i].q == q)
				n++;
		if (n != 0)
			reg_write(R_QUEUE_NOTIFY, q);
	}
	for (q = 0; q < NQUEUES; q++) {
		for (i = 0, n = 0; i < nslot; i++)
			if (slot[i].q == q)
				n++;
		for (w = 0; path3d && !is_halted() &&
		    (uint16_t)(used_idx(q) - before[q]) < n &&
		    w < WAIT_MS * 10; w++)
			(void)nanosleep(&ts, NULL);
	}
	if (is_halted()) {
		for (i = 0; i < nslot && !halt_cause(&slot[i]); i++)
			;
		if (i == nslot)
			abort();
		return;
	}
	memset(seen, 0, sizeof(seen));
	for (q = 0; q < NQUEUES; q++) {
		after = used_idx(q);
		for (i = 0, n = 0; i < nslot; i++)
			if (slot[i].q == q)
				n++;
		if ((uint16_t)(after - before[q]) != n)
			abort();
		for (k = 0; k < n; k++) {
			memcpy(&ue, vm.ram + Q_USED(q) +
			    VRING_USED_ELEM((uint16_t)(before[q] + k) % QNUM),
			    sizeof(ue));
			i = ue.id / SLOT_DESC;
			if (ue.id % SLOT_DESC != 0 || i >= nslot ||
			    slot[i].q != q || seen[i]++ != 0)
				abort();
			/* The no-GPU path answers in ring order. */
			if (!path3d && ring_pos(i) != k)
				abort();
			check_used(i, &ue);
		}
	}
	nslot = 0;
}

/* One chain, in the next slot: posted, and notified unless held. */
static void
post(uint8_t flags, uint32_t rlen, const uint8_t *cmd, uint32_t clen,
    uint32_t in)
{
	struct slot	*s = &slot[nslot];
	uint16_t	 d, nf, head;
	uint32_t	 i = nslot, q;

	if (nslot == 0)
		for (q = 0; q < NQUEUES; q++)
			before[q] = used_idx(q);
	s->q = flags & F_CURSOR ? VGPU_CURSOR_VQ : VGPU_CONTROL_VQ;
	s->flags = flags;
	s->rlen = flags & F_NORESP ? 0 : rlen;
	s->clen = clen;
	memset(&s->req, 0, sizeof(s->req));
	memset(vm.ram + CMD_BUF(i), 0, clen);
	memcpy(vm.ram + CMD_BUF(i), cmd, in);
	if (clen >= sizeof(s->req))
		memcpy(&s->req, vm.ram + CMD_BUF(i), sizeof(s->req));
	memset(vm.ram + RESP_BUF(i), 0, RESP_MAX);

	head = d = i * SLOT_DESC;
	nf = flags & F_NORESP ? 0 : DESC_F_NEXT;
	if ((flags & F_SPLIT) && clen > 1) {
		desc_set(s->q, d, CMD_BUF(i), clen / 2, DESC_F_NEXT, d + 1);
		d++;
		desc_set(s->q, d, CMD_BUF(i) + clen / 2, clen - clen / 2, nf,
		    d + 1);
	} else {
		desc_set(s->q, d, CMD_BUF(i), clen, nf, d + 1);
	}
	d++;
	if (nf != 0 && (flags & F_RSPLIT) && rlen > 1) {
		desc_set(s->q, d, RESP_BUF(i), rlen / 2,
		    DESC_F_WRITE | DESC_F_NEXT, d + 1);
		desc_set(s->q, d + 1, RESP_BUF(i) + rlen / 2, rlen - rlen / 2,
		    DESC_F_WRITE, 0);
	} else if (nf != 0) {
		desc_set(s->q, d, RESP_BUF(i), rlen, DESC_F_WRITE, 0);
	}

	memcpy(vm.ram + Q_AVAIL(s->q) +
	    VRING_AVAIL_RING(avail_idx[s->q] % QNUM), &head, sizeof(head));
	avail_idx[s->q]++;
	__atomic_store_n((uint16_t *)(vm.ram + Q_AVAIL(s->q) +
	    VRING_AVAIL_IDX), avail_idx[s->q], __ATOMIC_RELEASE);
	nslot++;
	if (!(flags & F_HOLD) || nslot == SLOTS)
		notify();
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static int	started;
	uint32_t	clen, in;

	if (!started) {
		vm.ram = guarded(RAM_SIZE);
		vm.fb = guarded(FB_SIZE);
		vm.ram_size = RAM_SIZE;
		vm.fb_size = FB_SIZE;
		vm.vm_fd = -1;
		(void)signal(SIGPIPE, SIG_IGN);
		started = 1;
	}
	if (size < 1)
		return (0);
	driver_up(data[0] % 3);
	data++;
	size--;
	while (size >= REC_HDR && !is_halted()) {
		clen = (uint32_t)data[2] | (uint32_t)data[3] << 8 |
		    (uint32_t)data[4] << 16;
		if (data[0] & F_LONG) {
			in = size - REC_HDR < LONG_HEAD ?
			    (uint32_t)(size - REC_HDR) : LONG_HEAD;
			clen = clen > CMD_MAX / 256 ? CMD_MAX : clen * 256;
			if (in > clen)
				in = clen;
		} else {
			if (clen > size - REC_HDR)
				clen = (uint32_t)(size - REC_HDR);
			if (clen > CMD_MAX)
				clen = CMD_MAX;
			in = clen;
		}
		post(data[0], (uint32_t)data[1] * 8, data + REC_HDR, clen, in);
		data += REC_HDR + in;
		size -= REC_HDR + in;
	}
	if (nslot != 0 && !is_halted())
		notify();
	return (0);
}
