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
 * virtio_balloon — free page reporting only.
 *
 * The point is reclaim without a policy: a guest declared generously
 * fills its free RAM with page cache and holds it, so the host's RSS
 * ratchets to the high-water mark and stays.  Free page reporting lets
 * the GUEST hand back what it is not using, on its own, and the host
 * discards those pages with madvise(MADV_REMOVE), which frees the
 * memfd's pages under them (MADV_DONTNEED would only drop this
 * mapping's view, the memfd keeping every page); a page faults back in
 * as zero if the guest ever reuses it.  This is guest-initiated: there
 * is no host-driven inflate or deflate here, which is the forced cap we
 * do not want -- the memslot bounds the guest and the operator's cgroup
 * caps the VMM; the balloon is only how a cooperative guest gives
 * headroom back.
 *
 * Because it is guest-initiated it needs no thread: every report is an
 * MMIO exit on whichever vcpu thread took it, served synchronously in
 * the QueueNotify exit under the device's mutex, exactly like the
 * disk.  It needs no fd and no config, so it is always
 * present and costs nothing until a guest reports a page.
 *
 * Trust boundary: the ring is the guest's and hostile.  Each reported
 * range is a descriptor whose address and length virtqueue.c has
 * already bounded to inside guest RAM (vq_chain), so seg->p .. +len is
 * a host pointer wholly within the guest's own memory before madvise
 * touches it.  A guest that reports a page it is in fact still using
 * only corrupts itself, exactly as a real guest that lied to its own
 * reporting would; the host is never pointed outside the guest.
 *
 * Queues: with only PAGE_REPORTING negotiated the Linux driver still
 * creates inflate (0) and deflate (1) and puts reporting at 2.  Only
 * queue 2 carries work; 0 and 1 are never posted because the balloon
 * target (num_pages) is zero, and a notify on them is ignored.
 */

#define _GNU_SOURCE	/* MADV_REMOVE */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/mman.h>

#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>


#define VBAL_VENDOR	0x006d7773	/* "swm" */
#define VBAL_NQUEUES	3		/* inflate 0, deflate 1, reporting 2 */
#define VBAL_REPORT_VQ	2
#define VBAL_NSEGS	VBAL_QUEUE_MAX	/* a report fills the ring at most */
#define VF_WORDS	2		/* 64 feature bits, two selectors */

#define VBAL_FEATURES	VBAL_F_PAGE_REPORTING

static struct {
	pthread_mutex_t	mtx;		/* any vcpu's MMIO access */
	int		enabled;
	int		refused;	/* the first madvise failure was logged */
	uint64_t	reclaimed;	/* lifetime bytes madvise'd away */
	uint64_t	logged;		/* reclaimed at the last log line */

	uint32_t	status;
	uint32_t	dev_feat_sel;
	uint32_t	drv_feat_sel;
	uint32_t	drv_feat[VF_WORDS];
	uint32_t	queue_sel;
	uint32_t	isr;
	struct vq	q[VBAL_NQUEUES];

	struct vq_seg	segs[VBAL_NSEGS];
} vba = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
};

/* The used-buffer interrupt: note it in the isr, then raise the line. */
static void
raise_irq(struct vm *vm)
{
	vba.isr |= INT_VRING;
	vq_irq(vm, VBAL_IRQ, 1);
}

/* The ring lied; vq_wedge() says what that means. */
static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vba.status, "virtio-balloon", what);
}

/*
 * Device reset: status 0 from the driver, or power-on.  Everything the
 * driver negotiated is forgotten.
 */
static void
vbal_reset(void)
{
	memset(vba.q, 0, sizeof(vba.q));
	memset(vba.drv_feat, 0, sizeof(vba.drv_feat));
	vba.status = 0;
	vba.isr = 0;
	vba.dev_feat_sel = 0;
	vba.drv_feat_sel = 0;
	vba.queue_sel = 0;
}

/*
 * The reporting queue, one ring's worth per pass.  Each descriptor in a
 * chain is a free range the guest is handing back; vq_chain has already
 * bounded every one inside guest RAM, so each seg->p .. +len is a host
 * pointer wholly within the guest's memory.  Discard each: the page
 * faults back as zero if the guest reuses it.  The buffers carry no
 * reply, so each chain is returned with a used length of zero.  A stop
 * that arrived is honoured between chains; a chain not yet consumed is
 * left for the next pass.
 */
static void
report_drain(struct vm *vm)
{
	struct vq	*q = &vba.q[VBAL_REPORT_VQ];
	uint32_t	 k, n, i;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, vba.status) && !vm_stopping();
	    k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vba.segs, VBAL_NSEGS, &n) != 0) {
			wedge(vm, "descriptor chain");
			break;
		}
		for (i = 0; i < n; i++) {
			if (vba.segs[i].len == 0)
				continue;
			/*
			 * The range is inside guest RAM (vq_chain bounded it).
			 * madvise wants a page-aligned start and rounds the
			 * length up to a page; an unaligned start it refuses
			 * with EINVAL, which is a guest that did not report
			 * whole pages -- ignored, its own affair.  ram_size is
			 * whole pages (vm_ram refuses another: KVM's memslot
			 * wants them), so a rounded tail stays in the mapping.
			 */
			if (madvise(vba.segs[i].p, vba.segs[i].len,
			    MADV_REMOVE) != 0) {
				if (!vba.refused) {
					vba.refused = 1;
					warnx("virtio-balloon: madvise(REMOVE) "
					    "of a reported range failed: %s",
					    strerror(errno));
				}
				continue;
			}
			/*
			 * A running total of what the guest has handed back,
			 * logged once per 64 MiB crossed so an operator (and the
			 * live test) can see reporting actually reclaim, not just
			 * infer it from an RSS that host pressure could also move.
			 * Rare by construction: one line per 64 MiB, not per range.
			 */
			vba.reclaimed += vba.segs[i].len;
			if ((vba.reclaimed >> 26) != (vba.logged >> 26)) {
				vba.logged = vba.reclaimed;
				warnx("virtio-balloon: reclaimed %llu KiB total",
				    (unsigned long long)(vba.reclaimed / 1024));
			}
		}
		rv = vq_used(vm, q, head, 0);
		if (rv < 0) {
			wedge(vm, "used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		raise_irq(vm);
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted exactly what we offered; NEEDS_RESET is the device's bit,
 * never the driver's to set, and once we set it, it outlives every
 * write but zero.
 */
static void
status_write(uint32_t v)
{
	if (v == 0) {
		vbal_reset();
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vba.drv_feat[0] != VBAL_FEATURES || vba.drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	vba.status = v | (vba.status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Register reads.  The config space holds num_pages and actual, both
 * zero: we drive no balloon target.  Everything not listed reads as
 * zero.
 */
static uint32_t
mmio_read(uint64_t off)
{
	const struct vq	*q = vba.queue_sel < VBAL_NQUEUES ?
	    &vba.q[vba.queue_sel] : NULL;

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_BALLOON);
	case R_VENDOR_ID:
		return (VBAL_VENDOR);
	case R_DEV_FEAT:
		if (vba.dev_feat_sel == 0)
			return (VBAL_FEATURES);
		return (vba.dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VBAL_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vba.isr);
	case R_STATUS:
		return (vba.status);
	case R_CONFIG + VBAL_CFG_NUM_PAGES:
	case R_CONFIG + VBAL_CFG_ACTUAL:
	case R_CONFIG_GEN:
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vba.queue_sel < VBAL_NQUEUES ?
	    &vba.q[vba.queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vba.dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vba.drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vba.drv_feat_sel < VF_WORDS)
			vba.drv_feat[vba.drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vba.queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		/* Only the reporting queue does work; 0 and 1 stay idle. */
		if (v == VBAL_REPORT_VQ)
			report_drain(vm);
		break;
	case R_INT_ACK:
		vba.isr &= ~v;
		if (vba.isr == 0)
			vq_irq(vm, VBAL_IRQ, 0);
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
			vq_queue_write(vm, q, off, v, VBAL_QUEUE_MAX,
			    &vba.status, "virtio-balloon");
		break;
	default:
		break;
	}
}

/*
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.
 * virtio-mmio registers are 32-bit; any other width reads as zero and
 * writes to nowhere.  The offset is bounded before it selects anything,
 * so the guest cannot reach past the window.
 */
int
vbal_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	uint32_t	v;

	if (!vba.enabled || addr < VBAL_MMIO_BASE ||
	    addr - VBAL_MMIO_BASE >= VBAL_MMIO_SIZE)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);

	(void)pthread_mutex_lock(&vba.mtx);
	if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, addr - VBAL_MMIO_BASE, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(addr - VBAL_MMIO_BASE);
			memcpy(data, &v, sizeof(v));
		}
	}
	(void)pthread_mutex_unlock(&vba.mtx);
	return (1);
}

/* Always on: no fd, no config, nothing to refuse. */
int
vbal_start(struct vm *vm)
{
	(void)vm;
	vbal_reset();
	vba.refused = 0;
	vba.enabled = 1;
	return (0);
}

void
vbal_stop(void)
{
	vba.enabled = 0;
}
