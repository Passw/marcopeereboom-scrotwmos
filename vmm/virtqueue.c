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
 * The split virtqueue, shared by every device; see virtqueue.h.  The
 * checks are the whole point: a guest can put anything in its ring
 * memory, and nothing here reaches a byte outside guest RAM because
 * of it.
 */

#include "vmm/virtqueue.h"

#include <sys/ioctl.h>

#include <err.h>
#include <string.h>

/*
 * A queue is served only by a driver that finished the whole dance:
 * features accepted, DRIVER_OK set, and nothing hostile since.
 */
int
vq_live(const struct vq *q, uint32_t status)
{
	return (q->ready && (status & VIRTIO_S_FEATURES_OK) &&
	    (status & VIRTIO_S_DRIVER_OK) &&
	    !(status & VIRTIO_S_NEEDS_RESET));
}

/*
 * The ring lied.  The driver is ours, so this is a compromised guest,
 * not a bug to retry: stop serving the device's queues and halt the
 * guest with the hostile exit.  The status bit keeps the device quiet
 * until the halt lands, and makes the log line once per wedge, so
 * once per VMM.
 */
void
vq_wedge(struct vm *vm, uint32_t *status, const char *dev, const char *what)
{
	if (!(*status & VIRTIO_S_NEEDS_RESET)) {
		warnx("%s: hostile %s, halting guest", dev, what);
		vm_halt(vm, VMM_HALT_HOSTILE);
	}
	*status |= VIRTIO_S_NEEDS_RESET;
}

/*
 * Fetch descriptor i from the table.  -1 means a hostile index or
 * address.  1 means an indirect descriptor, copied into *d: a table the
 * guest points at instead of a buffer, which vq_chain alone takes, at a
 * chain's head on a queue that took VF_INDIRECT_DESC; every other walker
 * refuses any answer but 0, so a table is a lie to it, as it was before
 * any device offered the feature.  The copy is what gets used, so the
 * guest cannot change a descriptor between its check and its use.
 */
int
vq_desc(struct vm *vm, const struct vq *q, uint16_t i, struct vring_desc *d)
{
	uint8_t	*p;

	if (i >= q->num)
		return (-1);
	p = vm_gpa(vm, q->desc + VRING_DESC_SIZE(i), sizeof(*d));
	if (p == NULL)
		return (-1);
	memcpy(d, p, sizeof(*d));
	if ((d->flags & DESC_F_INDIRECT) != 0)
		return (1);
	return (0);
}

/*
 * Peek the next available chain head without consuming it.  1 with
 * *head set, 0 when the driver has nothing queued, -1 when the avail
 * ring lies.  Nothing is consumed until vq_used(), so a hostile ring
 * never costs us a chain we did not serve.
 */
int
vq_peek(struct vm *vm, const struct vq *q, uint16_t *head)
{
	uint8_t		*a;
	uint16_t	 idx, h;

	a = vm_gpa(vm, q->avail, VRING_AVAIL_SIZE(q->num));
	if (a == NULL)
		return (-1);
	idx = __atomic_load_n((uint16_t *)(a + VRING_AVAIL_IDX),
	    __ATOMIC_ACQUIRE);
	if (idx == q->last_avail)
		return (0);
	if ((uint16_t)(idx - q->last_avail) > q->num)
		return (-1);
	h = __atomic_load_n((uint16_t *)(a +
	    VRING_AVAIL_RING(q->last_avail % q->num)), __ATOMIC_RELAXED);
	if (h >= q->num)
		return (-1);
	*head = h;	/* only a checked index reaches the caller's state */
	return (1);
}

/*
 * One used element, head and len, then the index that publishes it.  1
 * = an interrupt is owed (the device notes it in its isr and batches the
 * pulse), 0 = the driver opted out in the avail flags, -1 = the used
 * ring lies.
 */
static int
vq_publish(struct vm *vm, struct vq *q, uint16_t head, uint32_t len)
{
	uint8_t		*u, *a, *e;
	uint16_t	 flags;

	u = vm_gpa(vm, q->used, VRING_USED_SIZE(q->num));
	a = vm_gpa(vm, q->avail, VRING_AVAIL_SIZE(q->num));
	if (u == NULL || a == NULL)
		return (-1);
	e = u + VRING_USED_ELEM(q->used_idx % q->num);
	__atomic_store_n((uint32_t *)(e + offsetof(struct vring_used_elem, id)),
	    (uint32_t)head, __ATOMIC_RELAXED);
	__atomic_store_n((uint32_t *)(e + offsetof(struct vring_used_elem, len)),
	    len, __ATOMIC_RELAXED);
	q->used_idx++;
	__atomic_store_n((uint16_t *)(u + VRING_USED_IDX), q->used_idx,
	    __ATOMIC_RELEASE);

	/*
	 * Publish, then look.  The driver enables interrupts and then
	 * re-checks the used ring; a full fence on both sides is what
	 * keeps a notification from falling between the two.
	 */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	flags = __atomic_load_n((uint16_t *)(a + VRING_AVAIL_FLAGS),
	    __ATOMIC_RELAXED);
	if (flags & AVAIL_F_NO_INTERRUPT)
		return (0);
	return (1);
}

/*
 * Hand the chain at the head of the avail ring back to the driver, in
 * order: its used element, and the avail entry consumed.  As
 * vq_publish answers.
 */
int
vq_used(struct vm *vm, struct vq *q, uint16_t head, uint32_t len)
{
	int	rv;

	if ((rv = vq_publish(vm, q, head, len)) != -1)
		q->last_avail++;
	return (rv);
}

/*
 * Out of order: consume the chain at the head of the avail ring now and
 * answer it later with vq_put, after chains taken after it.  1 with
 * *head set, 0 when the driver has nothing queued, -1 when the avail
 * ring lies -- a head this queue holds already, in a ring that names it
 * twice, is a lie too, as is a queue larger than VQ_TAKE_MAX.
 */
int
vq_take(struct vm *vm, struct vq *q, uint16_t *head)
{
	uint16_t	h;
	int		rv;

	if (q->num > VQ_TAKE_MAX)
		return (-1);
	if ((rv = vq_peek(vm, q, &h)) != 1)
		return (rv);
	if (q->taken[h / 64] & (1ULL << (h % 64)))
		return (-1);
	q->taken[h / 64] |= 1ULL << (h % 64);
	q->last_avail++;
	*head = h;
	return (1);
}

/*
 * The answer to a head taken with vq_take, in any order.  As
 * vq_publish answers; a head not taken, or put already, is -1 and
 * nothing is published: the device's own bug, never the guest's.
 */
int
vq_put(struct vm *vm, struct vq *q, uint16_t head, uint32_t len)
{
	int	rv;

	if (head >= q->num || head >= VQ_TAKE_MAX ||
	    !(q->taken[head / 64] & (1ULL << (head % 64))))
		return (-1);
	if ((rv = vq_publish(vm, q, head, len)) != -1)
		q->taken[head / 64] &= ~(1ULL << (head % 64));
	return (rv);
}

/*
 * A queue the driver just marked ready: a power-of-two size no larger
 * than the device advertised, and three ring areas aligned as the
 * spec demands and lying entirely inside guest RAM.  The alignment is
 * what makes the atomic ring accesses above legal on every arch.
 */
int
vq_valid(struct vm *vm, const struct vq *q, uint32_t queue_max)
{
	uint64_t	n = q->num;

	if (n == 0 || n > queue_max || (n & (n - 1)) != 0)
		return (0);
	if (q->desc % VRING_DESC_ALIGN != 0 ||
	    q->avail % VRING_AVAIL_ALIGN != 0 ||
	    q->used % VRING_USED_ALIGN != 0)
		return (0);
	if (vm_gpa(vm, q->desc, VRING_DESC_SIZE(n)) == NULL ||
	    vm_gpa(vm, q->avail, VRING_AVAIL_SIZE(n)) == NULL ||
	    vm_gpa(vm, q->used, VRING_USED_SIZE(n)) == NULL)
		return (0);
	return (1);
}

/*
 * Walk a whole chain into segments before a device touches any of
 * it: every descriptor inside the ring, every non-empty one inside
 * guest RAM, the walk capped at the ring size, and at most max
 * segments.  -1 when the chain lies or does not fit.  Each segment
 * is the descriptor as it was read; a guest that rewrites one
 * afterwards changes only what its own buffer held.
 *
 * On a queue that took VF_INDIRECT_DESC the head may point at a table
 * (virtio 1.2, split virtqueues, indirect descriptors): then the chain
 * is the table's entries from entry 0, linked by next inside it.  The
 * head's own WRITE flag is ignored, as the spec says.  Refused: a table
 * on a queue that did not take the feature, a head with NEXT too, a
 * len of 0 or not whole entries or of more entries than the queue's
 * size, a table not wholly in guest RAM, an entry that is a table
 * again, a next at or past the table's end.  Each entry is copied once,
 * at its step, as a ring descriptor is; the walk's caps stop a cycle
 * in the table as they stop one in the ring.
 */
int
vq_chain(struct vm *vm, const struct vq *q, uint16_t head,
    struct vq_seg *segs, uint32_t max, uint32_t *n)
{
	struct vring_desc	d;
	uint8_t			*t = NULL;
	uint32_t		k, tn = 0;
	uint16_t		i = 0;
	int			rv;

	if ((rv = vq_desc(vm, q, head, &d)) < 0)
		return (-1);
	if (rv > 0) {
		if (!q->indirect || (d.flags & DESC_F_NEXT) != 0 ||
		    d.len == 0 || d.len % sizeof(d) != 0 ||
		    d.len / sizeof(d) > q->num ||
		    (t = vm_gpa(vm, d.addr, d.len)) == NULL)
			return (-1);
		tn = d.len / sizeof(d);
	}
	for (k = 0;; i = d.next, k++) {
		if (k >= q->num || k >= max)
			return (-1);
		if (t != NULL) {
			if (i >= tn)
				return (-1);
			memcpy(&d, t + (size_t)i * sizeof(d), sizeof(d));
			if ((d.flags & DESC_F_INDIRECT) != 0)
				return (-1);
		} else if (k > 0 && vq_desc(vm, q, i, &d) != 0)
			return (-1);
		segs[k].p = NULL;
		if (d.len > 0) {
			segs[k].p = vm_gpa(vm, d.addr, d.len);
			if (segs[k].p == NULL)
				return (-1);
		}
		segs[k].len = d.len;
		segs[k].write = (d.flags & DESC_F_WRITE) != 0;
		if ((d.flags & DESC_F_NEXT) == 0) {
			*n = k + 1;
			return (0);
		}
	}
}

/*
 * A walked chain's bytes from offset skip on, at most max of them, as an
 * iovec straight over guest RAM -- the segments as vq_chain resolved
 * them, the first cut at skip and the last at max, empty ones left out
 * -- so a device reads into or writes from the guest's own buffers with
 * no copy.  iov holds at least n entries; returns how many it filled.  A
 * header a device skips is skip bytes, wherever the segments cut it.
 */
uint32_t
vq_iov(const struct vq_seg *segs, uint32_t n, uint64_t skip, uint64_t max,
    struct iovec *iov)
{
	uint64_t	len;
	uint32_t	i, cnt;

	for (i = 0, cnt = 0; i < n && max > 0; i++) {
		if (skip >= segs[i].len) {
			skip -= segs[i].len;
			continue;
		}
		len = segs[i].len - skip;
		if (len > max)
			len = max;
		iov[cnt].iov_base = segs[i].p + skip;
		iov[cnt].iov_len = len;
		max -= len;
		skip = 0;
		cnt++;
	}
	return (cnt);
}

/*
 * Set the device's interrupt line.  A device raises it when its
 * interrupt status becomes non-zero and drops it when the driver's
 * acknowledge clears the status: a level, which is what virtio-mmio
 * describes and what the level-triggered IOAPIC entry our DSDT
 * declares (acpi.c) delivers without losing a completion that lands
 * while the previous interrupt is in service; an edge-mode 8259, for
 * a guest that ignored the tables, would too.  KVM_IRQ_LINE on the
 * VM fd is safe from any thread; a device raises and lowers its line
 * under its own mutex, with the InterruptStatus that says why, so a
 * raise after an ack is never lost to a lower from another vcpu.  A
 * line that cannot be set is a guest waiting on its I/O for ever; say
 * so once, since a guest that notifies in a loop must not turn it into
 * a log flood.
 */
void
vq_irq(struct vm *vm, int irq, int level)
{
	static int		said;
	struct kvm_irq_level	il;

	memset(&il, 0, sizeof(il));
	il.irq = irq;
	il.level = level;
	if (ioctl(vm->vm_fd, KVM_IRQ_LINE, &il) != 0 &&
	    !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
		warn("KVM_IRQ_LINE %d", irq);
}

static void
set_half(uint64_t *a, int hi, uint32_t v)
{
	if (hi)
		*a = (*a & 0xffffffffULL) | ((uint64_t)v << 32);
	else
		*a = (*a & ~0xffffffffULL) | v;
}

/*
 * Queue geometry lands in the device's shadow, never in guest memory,
 * and is checked once when the driver flips QueueReady; a queue that
 * fails the check stays dead and the guest is halted as hostile.
 * Geometry writes to a live queue are ignored, so what was checked is
 * what gets used.
 */
void
vq_queue_write(struct vm *vm, struct vq *q, uint64_t off, uint32_t v,
    uint32_t queue_max, uint32_t *status, const char *dev)
{
	if (off == R_QUEUE_READY) {
		q->ready = 0;
		if ((v & 1) != 0) {
			if (vq_valid(vm, q, queue_max))
				q->ready = 1;
			else
				vq_wedge(vm, status, dev, "queue layout");
		}
		return;
	}
	if (q->ready)
		return;
	switch (off) {
	case R_QUEUE_NUM:
		q->num = v;
		break;
	case R_QUEUE_DESC_LO:
	case R_QUEUE_DESC_HI:
		set_half(&q->desc, off == R_QUEUE_DESC_HI, v);
		break;
	case R_QUEUE_DRV_LO:
	case R_QUEUE_DRV_HI:
		set_half(&q->avail, off == R_QUEUE_DRV_HI, v);
		break;
	case R_QUEUE_DEV_LO:
	case R_QUEUE_DEV_HI:
		set_half(&q->used, off == R_QUEUE_DEV_HI, v);
		break;
	default:
		break;
	}
}

/*
 * Whether the driver should notify the device when it posts a chain:
 * the used ring's NO_NOTIFY flag, cleared for on.  A hint the driver
 * may ignore; a device that asks again for notifies looks at the avail
 * ring once more after, for a chain posted before the driver saw it, so
 * the fence keeps the flag's store before that load.
 */
void
vq_notify(struct vm *vm, const struct vq *q, int on)
{
	uint8_t	*u;

	if ((u = vm_gpa(vm, q->used, VRING_USED_SIZE(q->num))) == NULL)
		return;
	__atomic_store_n((uint16_t *)(u + VRING_USED_FLAGS),
	    (uint16_t)(on ? 0 : USED_F_NO_NOTIFY), __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

struct vq *
vmmio_queue(const struct vmmio *t)
{
	return (t->queue_sel < t->nq ? &t->q[t->queue_sel] : NULL);
}

uint32_t
vmmio_read(const struct vmmio *t, uint64_t off)
{
	const struct vq	*q = vmmio_queue(t);

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (t->id);
	case R_VENDOR_ID:
		return (t->vendor);
	case R_DEV_FEAT:
		if (t->dev_feat_sel == 0)
			return (t->features);
		return (t->dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? t->queue_max : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (t->isr);
	case R_STATUS:
		return (t->status | (t->dead ? VIRTIO_S_NEEDS_RESET : 0));
	case R_CONFIG_GEN:
		return (t->gen);
	default:
		return (0);	/* config: the device's */
	}
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * took VERSION_1, what it must and nothing it was not offered;
 * NEEDS_RESET is the device's bit, never the driver's to set, and once
 * set it outlives every write but zero.  With FEATURES_OK the queues
 * learn whether the driver took VF_INDIRECT_DESC, which only a device
 * that offered it can grant; the reset clears it with the queues.
 */
static void
status_write(struct vmmio *t, uint32_t v)
{
	uint32_t	i;

	if (v == 0) {
		vmmio_reset(t);
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    ((t->drv_feat[0] & ~t->features) != 0 ||
	    (t->drv_feat[0] & t->must) != t->must ||
	    t->drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	if ((v & VIRTIO_S_FEATURES_OK) != 0)
		for (i = 0; i < t->nq; i++)
			t->q[i].indirect =
			    (t->drv_feat[0] & VF_INDIRECT_DESC) != 0;
	t->status = v | (t->status & VIRTIO_S_NEEDS_RESET);
}

void
vmmio_write(struct vm *vm, struct vmmio *t, uint64_t off, uint32_t v)
{
	struct vq	*q = vmmio_queue(t);

	switch (off) {
	case R_DEV_FEAT_SEL:
		t->dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		t->drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (t->drv_feat_sel < VMMIO_FEAT_WORDS)
			t->drv_feat[t->drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		t->queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		t->ops->notify(vm, t->dev, v);
		break;
	case R_INT_ACK:
		t->isr &= ~v;
		if (t->isr == 0)
			vq_irq(vm, t->irq, 0);
		break;
	case R_STATUS:
		status_write(t, v);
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
			vq_queue_write(vm, q, off, v, t->queue_max, &t->status,
			    t->name);
		break;
	default:
		break;
	}
}

void
vmmio_reset(struct vmmio *t)
{
	memset(t->q, 0, t->nq * sizeof(t->q[0]));
	memset(t->drv_feat, 0, sizeof(t->drv_feat));
	t->status = 0;
	t->isr = 0;
	t->dev_feat_sel = 0;
	t->drv_feat_sel = 0;
	t->queue_sel = 0;
	if (t->ops->reset != NULL)
		t->ops->reset(t->dev);
}

void
vmmio_fire(struct vm *vm, struct vmmio *t, uint32_t bits)
{
	t->isr |= bits;
	vq_irq(vm, t->irq, 1);
}

void
vmmio_config_changed(struct vm *vm, struct vmmio *t)
{
	t->gen++;
	/* A driver not up reads the config whole when it comes up. */
	if ((t->status & VIRTIO_S_DRIVER_OK) != 0)
		vmmio_fire(vm, t, INT_CONFIG);
}

int
vmmio_access(struct vm *vm, struct vmmio *t, uint64_t off, uint32_t len,
    uint8_t *data, int is_write)
{
	uint32_t	v;

	if (len > VMM_MMIO_DATA_MAX)
		return (1);
	(void)pthread_mutex_lock(t->mtx);
	if (off >= R_CONFIG && t->ops->config != NULL) {
		t->ops->config(t->dev, off - R_CONFIG, len, data, is_write);
	} else if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			if (t->ops->write != NULL)
				t->ops->write(vm, t->dev, off, v);
			else
				vmmio_write(vm, t, off, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = t->ops->read != NULL ? t->ops->read(t->dev, off) :
			    vmmio_read(t, off);
			memcpy(data, &v, sizeof(v));
		}
	}
	(void)pthread_mutex_unlock(t->mtx);
	return (1);
}
