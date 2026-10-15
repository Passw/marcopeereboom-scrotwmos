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
 * fuzz_vgpu -- libFuzzer harness for the GPU device's no-GPU path
 * (vmm/virtio_gpu.c, doc/design-vm-gpu.md): the command parser and
 * the 2D copy, driven through the device's registers as the guest's
 * kernel drives it.  Guest RAM and the pixel window each sit between
 * PROT_NONE guard pages, so a read or a copy one byte outside either
 * faults, and AddressSanitizer catches the device's own buffers.
 *
 * An input is a run of records, each one command chain, on a device
 * started afresh at the start of the input:
 *
 *	u8	flags	bit 0: the cursor queue, not the control queue
 *			bit 1: the command split over two descriptors
 *			bit 2: no response descriptor
 *			bit 3: the response split over two descriptors
 *			bit 4: held: posted with no notify, so the next
 *			notify serves it with the chains after it
 *	u8	rsel	the response's length, rsel * 8
 *	u24	clen	the command's length, little-endian (capped to
 *			what is left of the input, and to a slot)
 *	clen bytes	the command, as the guest wrote it
 *
 * Up to SLOTS chains are in flight, each in its own descriptors, command
 * and response; a chain that fills the last slot is notified, held or
 * not, and so is a held chain the input ends on.
 *
 * The rings and descriptors are this harness's, well formed: the
 * transport's own checks (a ring or descriptor outside RAM, a loop, a
 * bad index) are test_virtqueue's, not this.  What is fuzzed is what the
 * guest writes in the chain.
 *
 * After each notify every chain in flight must be used, exactly once,
 * and in order; on the control queue a response of 24 bytes or the
 * display info, inside the response descriptors and nothing written past
 * it, of a type virtio-gpu defines, with the fence echoed exactly when
 * asked of a command the device read (one too long is not read, not
 * even its header), and every other header field 0; on the cursor queue
 * nothing written.  The guest halted only for a cause: a control chain with no
 * room for a response, or a scatter entry outside RAM (ATTACH_BACKING).
 * Anything else is a bug, and abort() says so.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/mman.h>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(4ULL << 20)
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
 * The device's largest command, virtio_gpu.c's VGPU_CMD_MAX: an attach of
 * its VGPU_ENT_RES_MAX entries, 16384, both static to that file.  Past
 * it not even the header is read: no fence echoed, no command run.
 */
#define DEV_CMD_MAX	(sizeof(struct vgpu_resource_attach_backing) + \
			 sizeof(struct vgpu_mem_entry) * 16384)
#define CMD_MAX		0x60000ULL	/* above the device's largest */
#define CMD_BUF(s)	(0x20000ULL + (s) * CMD_MAX)
#define RESP_MAX	(255 * 8)
#define RESP_BUF(s)	(CMD_BUF(SLOTS) + (s) * 0x1000ULL)

#define REC_HDR		5
#define F_CURSOR	0x01
#define F_SPLIT		0x02
#define F_NORESP	0x04
#define F_RSPLIT	0x08
#define F_HOLD		0x10

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			 VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)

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
static int		halted;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	(void)why;
	halted = 1;
}

int
vm_stopping(void)
{
	return (0);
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

/*
 * A device started afresh, both queues live: what every input starts
 * from.  vgpu_start forgets what was refused and said, so each input's
 * coverage is its own.
 */
static void
driver_up(void)
{
	if (vgpu_start(&vm, "none") != 0)
		abort();
	reg_write(R_STATUS, 0);
	memset(vm.ram + Q_DESC(0), 0, Q_DESC(NQUEUES) - Q_DESC(0));
	memset(avail_idx, 0, sizeof(avail_idx));
	nslot = 0;
	halted = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, VF_VERSION_1);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, 0);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	queue_up(VGPU_CONTROL_VQ);
	queue_up(VGPU_CURSOR_VQ);
	reg_write(R_STATUS, STATUS_LIVE);
	if (reg_read(R_STATUS) != STATUS_LIVE)
		abort();
}

static int
resp_type_ok(uint32_t t)
{
	return (t == VGPU_RESP_OK_NODATA || t == VGPU_RESP_OK_DISPLAY_INFO ||
	    (t >= VGPU_RESP_ERR_UNSPEC &&
	    t <= VGPU_RESP_ERR_INVALID_PARAMETER));
}

/* Did this chain give the device a cause to halt the guest? */
static int
halt_cause(const struct slot *s)
{
	if (s->q != VGPU_CONTROL_VQ)
		return (0);
	if ((s->flags & F_NORESP) || s->rlen < sizeof(struct vgpu_ctrl_hdr))
		return (1);
	return (s->clen >= sizeof(s->req) && s->clen <= DEV_CMD_MAX &&
	    s->req.type == VGPU_CMD_RESOURCE_ATTACH_BACKING);
}

/* Slot i's chain: the used element at, and its response, checked. */
static void
check_used(uint32_t i, uint16_t at)
{
	const struct slot	*s = &slot[i];
	struct vring_used_elem	 ue;
	struct vgpu_ctrl_hdr	 r;
	const uint8_t		*resp = vm.ram + RESP_BUF(i);
	uint32_t		 k, fence;

	memcpy(&ue, vm.ram + Q_USED(s->q) + VRING_USED_ELEM(at % QNUM),
	    sizeof(ue));
	if (ue.id != i * SLOT_DESC)
		abort();
	if (s->q == VGPU_CURSOR_VQ) {
		for (k = 0; k < RESP_MAX; k++)
			if (resp[k] != 0)
				abort();
		if (ue.len != 0)
			abort();
		return;
	}
	if ((ue.len != sizeof(r) &&
	    ue.len != sizeof(struct vgpu_resp_display_info)) ||
	    ue.len > s->rlen)
		abort();
	for (k = ue.len; k < RESP_MAX; k++)
		if (resp[k] != 0)
			abort();
	memcpy(&r, resp, sizeof(r));
	if (!resp_type_ok(r.type) ||
	    (r.type == VGPU_RESP_OK_DISPLAY_INFO) !=
	    (ue.len == sizeof(struct vgpu_resp_display_info)))
		abort();
	fence = s->clen >= sizeof(s->req) && s->clen <= DEV_CMD_MAX &&
	    (s->req.flags & VGPU_FLAG_FENCE) != 0;
	if (r.flags != (fence ? VGPU_FLAG_FENCE : 0) ||
	    r.fence_id != (fence ? s->req.fence_id : 0) ||
	    r.ctx_id != 0 || r.ring_idx != 0 ||
	    r.padding[0] != 0 || r.padding[1] != 0 || r.padding[2] != 0)
		abort();
}

/*
 * The chains in flight, notified queue by queue: each used once and in
 * order, unless the guest was halted for a cause one of them gave.
 */
static void
notify(void)
{
	uint16_t	before[NQUEUES], after;
	uint32_t	i, q, n;

	for (q = 0; q < NQUEUES; q++)
		memcpy(&before[q], vm.ram + Q_USED(q) + VRING_USED_IDX,
		    sizeof(before[q]));
	for (q = 0; q < NQUEUES; q++) {
		for (i = 0, n = 0; i < nslot; i++)
			if (slot[i].q == q)
				n++;
		if (n != 0)
			reg_write(R_QUEUE_NOTIFY, q);
	}
	if (halted) {
		for (i = 0; i < nslot && !halt_cause(&slot[i]); i++)
			;
		if (i == nslot)
			abort();
		return;
	}
	for (q = 0; q < NQUEUES; q++) {
		memcpy(&after, vm.ram + Q_USED(q) + VRING_USED_IDX,
		    sizeof(after));
		for (i = 0, n = 0; i < nslot; i++)
			if (slot[i].q == q)
				check_used(i, before[q] + n++);
		if ((uint16_t)(after - before[q]) != n)
			abort();
	}
	nslot = 0;
}

/* One chain, in the next slot: posted, and notified unless held. */
static void
post(uint8_t flags, uint32_t rlen, const uint8_t *cmd, uint32_t clen)
{
	struct slot	*s = &slot[nslot];
	uint16_t	 d, nf, head;
	uint32_t	 i = nslot;

	s->q = flags & F_CURSOR ? VGPU_CURSOR_VQ : VGPU_CONTROL_VQ;
	s->flags = flags;
	s->rlen = flags & F_NORESP ? 0 : rlen;
	s->clen = clen;
	memset(&s->req, 0, sizeof(s->req));
	if (clen >= sizeof(s->req))
		memcpy(&s->req, cmd, sizeof(s->req));
	memcpy(vm.ram + CMD_BUF(i), cmd, clen);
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
	memcpy(vm.ram + Q_AVAIL(s->q) + VRING_AVAIL_IDX, &avail_idx[s->q],
	    sizeof(avail_idx[s->q]));
	nslot++;
	if (!(flags & F_HOLD) || nslot == SLOTS)
		notify();
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static int	started;
	uint32_t	clen;

	if (!started) {
		vm.ram = guarded(RAM_SIZE);
		vm.fb = guarded(FB_SIZE);
		vm.ram_size = RAM_SIZE;
		vm.fb_size = FB_SIZE;
		vm.vm_fd = -1;
		started = 1;
	}
	driver_up();
	while (size >= REC_HDR && !halted) {
		clen = (uint32_t)data[2] | (uint32_t)data[3] << 8 |
		    (uint32_t)data[4] << 16;
		if (clen > size - REC_HDR)
			clen = (uint32_t)(size - REC_HDR);
		if (clen > CMD_MAX)
			clen = CMD_MAX;
		post(data[0], (uint32_t)data[1] * 8, data + REC_HDR, clen);
		data += REC_HDR + clen;
		size -= REC_HDR + clen;
	}
	if (nslot != 0 && !halted)
		notify();
	return (0);
}
