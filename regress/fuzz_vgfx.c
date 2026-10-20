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
 * fuzz_vgfx -- libFuzzer harness for the GPU device's reader of vmm-gfx
 * (vmm/virtio_gpu.c, doc/design-vm-gpu.md): the bytes vmm-gfx
 * sends, fed to the VMM on its -R socket, at setup and once chains are
 * held.  fuzz_vgpu fuzzes what the guest writes; this, what the other
 * side of the device writes.
 *
 * An input is a byte of flags, then a run of records, each one message:
 *
 *	u8	flags	bit 0: the first record is the setup's CAPSET,
 *			not a good one of the harness's
 *			bit 1: the Venus path, not native context
 *	u16	len	the message's length, little-endian; 0xffff is
 *			no message but vmm-gfx hanging up (capped to what
 *			is left of the input)
 *	len bytes	the message, as vmm-gfx wrote it
 *
 * A len with bit 15 set, but 0xffff, is a message of len & 0x7fff bytes
 * with descriptors beside it, of the kind its first byte names (fds_of):
 * the MAP_REPLY's way, and every way it can be wrong.
 *
 * A setup's CAPSET must be taken exactly when it is a CAPSET of its
 * length, of the path's id, and on Venus not asking for guest VRAM.
 * Then the harness, as the guest's driver, holds a chain each way it can
 * be held: a context made, then fenced SUBMIT_3D on the device's timeline
 * and on the context's ring 0, twice there, a CTX_CREATE waiting for
 * both its REPLY and its fence, and a BLOB_CREATE for its REPLY; then a
 * second blob made, and a MAP of it held for its MAP_REPLY.  The
 * messages the VMM sends for them are read, every one, and come in a
 * fixed order, so their sequence numbers are the same each input, and so
 * is the context's handle, 256: the first a device started afresh makes
 * (cmd_ctx_create), and the one the corpus's FENCE_SIGNALED name.  The
 * records are then written, each waited for until the VMM has read it.
 *
 * Whatever vmm-gfx sends: the guest never halts (vmm-gfx cannot take the
 * VM down, decision 7); every chain is answered at most once, with a
 * code a REPLY may give -- the MAP, OK_MAP_INFO too, its map info after
 * it -- its fence echoed; ring 0's fence 2 never before
 * its fence 1; and when the device has ended, every held chain answered
 * ERR_UNSPEC.  A hang-up ends the device.  Anything else is a bug, and
 * abort() says so.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/vgpu_wire.h"
#include "regress/vgfx_fake.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <linux/kvm.h>
#include <linux/sockios.h>

#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE	(1ULL << 20)
#define FB_SIZE		(1ULL << 20)
#define QNUM		16
#define Q_DESC		0x10000ULL
#define Q_AVAIL		(Q_DESC + 0x1000ULL)
#define Q_USED		(Q_DESC + 0x2000ULL)
#define CMD_BUF(s)	(0x20000ULL + (uint64_t)(s) * 0x1000)
#define RESP_BUF(s)	(0x30000ULL + (uint64_t)(s) * 0x1000)
#define RESP_LEN	64

/* The chains: a slot each, two descriptors, its command and response. */
#define S_CTX		0	/* CTX_CREATE of 1, answered before input */
#define S_DEV		1	/* SUBMIT_3D, the device's fence 1 */
#define S_RING1		2	/* SUBMIT_3D, ring 0's fence 1 */
#define S_RING2		3	/* SUBMIT_3D, ring 0's fence 2 */
#define S_CTX2		4	/* CTX_CREATE of 2, its REPLY and fence 2 */
#define S_BLOB		5	/* BLOB_CREATE, its REPLY */
#define S_BLOB8		6	/* BLOB_CREATE of 8, answered before input */
#define S_MAP		7	/* MAP of 8, its MAP_REPLY */
#define NSLOT		8
#define ARM_MSGS	9	/* what the held chains sent */
#define MAP_SIZE	4096	/* blob 8's */
#define SUB_LEN		16

#define F_SETUP		0x01
#define F_VENUS		0x02
#define REC_HDR		2
#define HANG_UP		0xffff
#define WITH_FDS	0x8000
#define WAIT_MS		2000

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			 VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define F3D		(VGPU_F_VIRGL | VGPU_F_RESOURCE_BLOB | \
			 VGPU_F_CONTEXT_INIT)

_Static_assert(RESP_BUF(NSLOT) <= RAM_SIZE, "the slots outgrow RAM");

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

static struct vm	vm;
static int		halted;
static int		gfx = -1;	/* vmm-gfx's end: the harness's */
static uint16_t		avail_idx;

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

/* KVM: the memslots of the mappings taken; any other request the kernel's. */
int
ioctl(int fd, unsigned long req, ...)
{
	va_list	 ap;
	void	*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (_IOC_TYPE(req) == KVMIO)
		return (0);
	return ((int)syscall(SYS_ioctl, fd, req, arg));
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

static void
ms_sleep(int ms)
{
	struct timespec	ts = { 0, ms * 1000 * 1000 };

	(void)nanosleep(&ts, NULL);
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

static uint16_t
used_idx(void)
{
	return (__atomic_load_n((uint16_t *)(vm.ram + Q_USED +
	    VRING_USED_IDX), __ATOMIC_ACQUIRE));
}

/* Slot s's command, clen bytes, posted with its response; not notified. */
static void
post(uint32_t s, const void *cmd, uint32_t clen)
{
	struct vring_desc	d;
	uint16_t		head = (uint16_t)(2 * s);

	memcpy(vm.ram + CMD_BUF(s), cmd, clen);
	memset(vm.ram + RESP_BUF(s), 0, RESP_LEN);
	d.addr = CMD_BUF(s);
	d.len = clen;
	d.flags = DESC_F_NEXT;
	d.next = head + 1;
	memcpy(vm.ram + Q_DESC + VRING_DESC_SIZE(head), &d, sizeof(d));
	d.addr = RESP_BUF(s);
	d.len = RESP_LEN;
	d.flags = DESC_F_WRITE;
	d.next = 0;
	memcpy(vm.ram + Q_DESC + VRING_DESC_SIZE(head + 1), &d, sizeof(d));
	memcpy(vm.ram + Q_AVAIL + VRING_AVAIL_RING(avail_idx % QNUM), &head,
	    sizeof(head));
	avail_idx++;
	__atomic_store_n((uint16_t *)(vm.ram + Q_AVAIL + VRING_AVAIL_IDX),
	    avail_idx, __ATOMIC_RELEASE);
}

static void
hdr3(struct vgpu_ctrl_hdr *h, uint32_t type, uint32_t ctx, uint64_t fence,
    int ring)
{
	memset(h, 0, sizeof(*h));
	h->type = type;
	h->ctx_id = ctx;
	if (fence != 0) {
		h->flags = VGPU_FLAG_FENCE;
		h->fence_id = fence;
	}
	if (ring >= 0) {
		h->flags |= VGPU_FLAG_INFO_RING_IDX;
		h->ring_idx = (uint8_t)ring;
	}
}

static void
post_ctx(uint32_t s, uint32_t ctx, uint32_t capset, uint64_t fence)
{
	struct vgpu_ctx_create	c;

	memset(&c, 0, sizeof(c));
	hdr3(&c.hdr, VGPU_CMD_CTX_CREATE, ctx, fence, -1);
	c.context_init = capset;
	post(s, &c, sizeof(c));
}

static void
post_submit(uint32_t s, uint64_t fence, int ring)
{
	uint8_t			buf[sizeof(struct vgpu_cmd_submit) + SUB_LEN];
	struct vgpu_cmd_submit	c;

	memset(&c, 0, sizeof(c));
	hdr3(&c.hdr, VGPU_CMD_SUBMIT_3D, 1, fence, ring);
	c.size = SUB_LEN;
	memset(buf, 0xa5, sizeof(buf));
	memcpy(buf, &c, sizeof(c));
	post(s, buf, sizeof(buf));
}

static void
post_blob(uint32_t s, uint32_t id)
{
	struct vgpu_resource_create_blob	b;

	memset(&b, 0, sizeof(b));
	hdr3(&b.hdr, VGPU_CMD_RESOURCE_CREATE_BLOB, 1, 0, -1);
	b.resource_id = id;
	b.blob_mem = VGPU_BLOB_MEM_HOST3D;
	b.blob_flags = VGPU_BLOB_FLAG_MAPPABLE;
	b.size = MAP_SIZE;
	post(s, &b, sizeof(b));
}

static void
post_map(uint32_t s)
{
	struct vgpu_resource_map_blob	m;

	memset(&m, 0, sizeof(m));
	hdr3(&m.hdr, VGPU_CMD_RESOURCE_MAP_BLOB, 1, 0, -1);
	m.resource_id = 8;
	post(s, &m, sizeof(m));
}

/* n messages from the VMM, each read whole, none with a descriptor. */
static void
drain(int n)
{
	uint8_t	buf[VGW_READ_GFX];

	while (n-- > 0)
		if (vgfx_recv(gfx, buf, WAIT_MS) <= 0)
			abort();
	if (vgfx_recv(gfx, buf, 0) != -1)
		abort();
}

/*
 * Would the VMM take this CAPSET at setup?  What vmm-gfx's CAPSET must
 * be, said without the device's code: a CAPSET of its length, the path's
 * id, and on Venus no guest VRAM asked for -- no byte of use_guest_vram,
 * 156 to 159, that the capset holds set: the guest's kernel copies a
 * short capset into Mesa's zeroed struct.
 */
static int
capset_good(const uint8_t *m, size_t n, uint32_t id)
{
	struct vgw_capset	c;
	uint32_t		i;

	if (vgw_check(m, n) != VGW_CAPSET)
		return (0);
	memcpy(&c, m, sizeof(c));
	if (c.id != id)
		return (0);
	for (i = 156; id == VGPU_CAPSET_VENUS && i < 160 && i < c.size; i++)
		if (m[sizeof(c) + i] != 0)
			return (0);
	return (1);
}

/*
 * The device on a fresh pair, setup given the first message (m, n bytes)
 * or a good capset of the path's; the driver up.  0, or -1 when the setup
 * refused the message, as it must, and fell through to the no-GPU path.
 */
static int
device_up(int venus, const uint8_t *m, size_t n)
{
	uint8_t		buf[VGW_READ_GFX];
	uint32_t	id = venus ? VGPU_CAPSET_VENUS : VGPU_CAPSET_DRM;
	int		sv[2], rv, good;
	int		g[VGPU_DEVS];

	if (vgfx_pair(sv) != 0)
		abort();
	gfx = sv[1];
	if (m == NULL) {
		good = 1;
		rv = venus ? vgfx_capset(gfx, id, 0, venus_cap,
		    sizeof(venus_cap)) : vgfx_capset(gfx, id, 0, drm_cap,
		    sizeof(drm_cap));
	} else {
		good = capset_good(m, n, id);
		rv = write(gfx, m, n) == (ssize_t)n ? 0 : -1;
	}
	if (rv != 0)
		abort();
	/* A CAPSET refused: the no-GPU path, -R closed (decision 11). */
	if (vgpu_start(&vm, venus ? "venus" : "nctx", sv[0], -1) != 0)
		abort();
	if ((vgpu_region(g) == 1) != good)
		abort();
	if (!good)
		return (-1);
	if (vgfx_recv(gfx, buf, WAIT_MS) != sizeof(struct vgw_hello))
		abort();

	memset(vm.ram + Q_DESC, 0, 0x3000);
	avail_idx = 0;
	reg_write(R_STATUS, 0);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, VF_VERSION_1);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, F3D);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	reg_write(R_QUEUE_SEL, VGPU_CONTROL_VQ);
	reg_write(R_QUEUE_NUM, QNUM);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)Q_DESC);
	reg_write(R_QUEUE_DESC_HI, 0);
	reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL);
	reg_write(R_QUEUE_DRV_HI, 0);
	reg_write(R_QUEUE_DEV_LO, (uint32_t)Q_USED);
	reg_write(R_QUEUE_DEV_HI, 0);
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_STATUS, STATUS_LIVE);
	if (reg_read(R_STATUS) != STATUS_LIVE)
		abort();
	return (0);
}

/*
 * The chains held: context 1 made, its REPLY given by the harness; then
 * the five that wait, each sent, read, and none answered.
 */
static void
arm(uint32_t capset)
{
	uint8_t		buf[VGW_READ_GFX];
	struct vgw_hdr	h;
	int		i;

	post_ctx(S_CTX, 1, capset, 0);
	reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
	if (vgfx_recv(gfx, buf, WAIT_MS) != sizeof(struct vgw_ctx_create))
		abort();
	memcpy(&h, buf, sizeof(h));
	if (vgfx_reply(gfx, h.seq, VGPU_RESP_OK_NODATA) != 0)
		abort();
	for (i = 0; i < WAIT_MS && used_idx() != 1; i++)
		ms_sleep(1);
	if (used_idx() != 1)
		abort();
	post_submit(S_DEV, 1, -1);
	post_submit(S_RING1, 1, 0);
	post_submit(S_RING2, 2, 0);
	post_ctx(S_CTX2, 2, capset, 2);
	post_blob(S_BLOB, 7);
	reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
	drain(ARM_MSGS);
	if (used_idx() != 1)
		abort();
	/* After them, so their sequence numbers are as they were. */
	post_blob(S_BLOB8, 8);
	reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
	if (vgfx_recv(gfx, buf, WAIT_MS) != sizeof(struct vgw_blob_create))
		abort();
	memcpy(&h, buf, sizeof(h));
	if (vgfx_reply(gfx, h.seq, VGPU_RESP_OK_NODATA) != 0)
		abort();
	for (i = 0; i < WAIT_MS && used_idx() != 2; i++)
		ms_sleep(1);
	if (used_idx() != 2)
		abort();
	post_map(S_MAP);
	reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
	drain(1);
}

/* Until the VMM has read every message written, or the device ended. */
static void
consumed(void)
{
	int	q, i;

	for (i = 0; i < WAIT_MS; i++) {
		if (ioctl(gfx, SIOCOUTQ, &q) != 0)
			abort();
		if (q == 0 || (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET))
			break;
		ms_sleep(1);
	}
	/* The read and its effect are one under the device's mutex. */
	(void)reg_read(R_STATUS);
}

/*
 * A message with descriptors beside it, of kind k: 0, a sealed memfd of
 * blob 8's size, the one a MAP_REPLY carries; 1, the same not sealed; 2,
 * sealed and a page short; 3, a pipe; 4, /dev/null; 5, two sealed memfds;
 * 6, a socket; 7, a sealed memfd twice the size.  The harness's copies
 * are closed once it is sent: what the VMM took is its own to close.
 */
static void
send_fds(const uint8_t *m, size_t len, uint8_t k)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	int		 fd[2] = { -1, -1 }, n = 1;

	switch (k % 8) {
	case 0:
		fd[0] = vgfx_memfd(MAP_SIZE, 1);
		break;
	case 1:
		fd[0] = vgfx_memfd(MAP_SIZE, 0);
		break;
	case 2:
		fd[0] = vgfx_memfd(0, 1);
		break;
	case 3:
		if (pipe(fd) != 0)
			abort();
		(void)close(fd[1]);
		fd[1] = -1;
		break;
	case 4:
		fd[0] = open("/dev/null", O_RDWR | O_CLOEXEC);
		break;
	case 5:
		fd[0] = vgfx_memfd(MAP_SIZE, 1);
		fd[1] = vgfx_memfd(MAP_SIZE, 1);
		n = 2;
		break;
	case 6:
		fd[0] = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		break;
	default:
		fd[0] = vgfx_memfd(2 * MAP_SIZE, 1);
		break;
	}
	if (fd[0] == -1 || (n == 2 && fd[1] == -1))
		abort();
	iov.iov_base = (void *)(uintptr_t)m;
	iov.iov_len = len;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = CMSG_SPACE((size_t)n * sizeof(int));
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
	memcpy(CMSG_DATA(cp), fd, (size_t)n * sizeof(int));
	(void)sendmsg(gfx, &mh, 0);
	(void)close(fd[0]);
	if (fd[1] != -1)
		(void)close(fd[1]);
}

/* What the used ring says of the chains, checked; 1 if the device ended. */
static int
check(void)
{
	struct vring_used_elem	ue;
	struct vgpu_ctrl_hdr	req, r;
	struct vgpu_resp_map_info mi;
	uint32_t		seen[NSLOT], s;
	uint16_t		n, k, at1 = 0, at2 = 0;
	int			dead;

	if (__atomic_load_n(&halted, __ATOMIC_ACQUIRE))
		abort();
	dead = (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) != 0;
	n = used_idx();
	memset(seen, 0, sizeof(seen));
	for (k = 0; k < n; k++) {
		memcpy(&ue, vm.ram + Q_USED + VRING_USED_ELEM(k % QNUM),
		    sizeof(ue));
		s = ue.id / 2;
		if (ue.id % 2 != 0 || s >= NSLOT || seen[s]++ != 0)
			abort();
		if (s == S_RING1)
			at1 = k + 1;
		if (s == S_RING2)
			at2 = k + 1;
		memcpy(&req, vm.ram + CMD_BUF(s), sizeof(req));
		memcpy(&r, vm.ram + RESP_BUF(s), sizeof(r));
		/* The map info after MAP_BLOB's header, when it is OK. */
		if (ue.len != (r.type == VGPU_RESP_OK_MAP_INFO ?
		    sizeof(struct vgpu_resp_map_info) : sizeof(r)))
			abort();
		memcpy(&mi, vm.ram + RESP_BUF(s), sizeof(mi));
		if (r.type == VGPU_RESP_OK_MAP_INFO && (s != S_MAP ||
		    mi.map_info < VGW_CACHE_CACHED ||
		    mi.map_info > VGW_CACHE_WC))
			abort();
		if (r.type != VGPU_RESP_OK_MAP_INFO &&
		    r.type != VGPU_RESP_OK_NODATA &&
		    r.type != VGPU_RESP_ERR_UNSPEC &&
		    r.type != VGPU_RESP_ERR_OUT_OF_MEMORY &&
		    r.type != VGPU_RESP_ERR_INVALID_PARAMETER)
			abort();
		if (r.flags != (req.flags & VGPU_FLAG_FENCE) ||
		    r.fence_id != (r.flags ? req.fence_id : 0))
			abort();
	}
	if (at2 != 0 && (at1 == 0 || at1 > at2))
		abort();
	if (dead && n != NSLOT)
		abort();
	return (dead);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static int	started;
	size_t		len;
	int		venus, i, kind;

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
	venus = (data[0] & F_VENUS) != 0;
	if (data[0] & F_SETUP) {
		if (size < 1 + REC_HDR)
			return (0);
		len = (size_t)data[1] | (size_t)data[2] << 8;
		if (len > size - 1 - REC_HDR)
			len = size - 1 - REC_HDR;
		i = device_up(venus, data + 1 + REC_HDR, len);
		data += 1 + REC_HDR + len;
		size -= 1 + REC_HDR + len;
	} else {
		i = device_up(venus, NULL, 0);
		data++;
		size--;
	}
	if (i != 0)
		goto out;
	arm(venus ? VGPU_CAPSET_VENUS : VGPU_CAPSET_DRM);
	while (size >= REC_HDR && !check()) {
		len = (size_t)data[0] | (size_t)data[1] << 8;
		data += REC_HDR;
		size -= REC_HDR;
		if (len == HANG_UP) {
			(void)close(gfx);
			gfx = -1;
			for (i = 0; i < WAIT_MS && !(reg_read(R_STATUS) &
			    VIRTIO_S_NEEDS_RESET); i++)
				ms_sleep(1);
			if (!check())
				abort();
			break;
		}
		kind = -1;
		if (len & WITH_FDS) {
			if (size < 1)
				break;
			kind = data[0];
			data++;
			size--;
			len &= ~WITH_FDS;
		}
		if (len > size)
			len = size;
		/* The VMM's end may be closed already: the device ended. */
		if (kind == -1)
			(void)write(gfx, data, len);
		else
			send_fds(data, len, kind);
		data += len;
		size -= len;
		consumed();
	}
	(void)check();
out:
	vgpu_stop();
	if (gfx != -1)
		(void)close(gfx);
	gfx = -1;
	return (0);
}
