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
 * virtqueue — the split virtqueue (spec 2.7), one copy for every
 * virtio-mmio device the VMM models.
 *
 * Ring memory is the guest's and therefore hostile: every descriptor
 * address and length is bounds-checked against guest RAM, every ring
 * index against the ring size, and every chain walk is capped at the
 * ring size.  The device that owns a queue supplies what differs per
 * device — its queue size limit, its status word, its name for the
 * log, its interrupt line — and keeps the policy: a ring that lies is
 * a compromised guest, and vq_wedge() halts it.
 *
 * Nothing here locks.  A device with more than one thread holds its
 * own mutex around these calls.
 */

#ifndef _VIRTQUEUE_H_
#define _VIRTQUEUE_H_

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"

#include <sys/uio.h>

/*
 * The heads a device took with vq_take and has not put yet, one bit a
 * head: a queue answered out of order holds at most VQ_TAKE_MAX
 * entries, so its size is at most that.
 */
#define VQ_TAKE_MAX	256

struct vq {
	uint32_t	num;
	uint32_t	ready;
	uint64_t	desc;
	uint64_t	avail;
	uint64_t	used;
	uint16_t	last_avail;
	uint16_t	used_idx;
	uint64_t	taken[VQ_TAKE_MAX / 64];
};

/* One descriptor of a chain, translated and inside guest RAM. */
struct vq_seg {
	uint8_t		*p;
	uint32_t	 len;
	int		 write;		/* device-writable */
};

int	vq_live(const struct vq *q, uint32_t status);
void	vq_wedge(struct vm *vm, uint32_t *status, const char *dev,
	    const char *what);
int	vq_desc(struct vm *vm, const struct vq *q, uint16_t i,
	    struct vring_desc *d);
int	vq_peek(struct vm *vm, const struct vq *q, uint16_t *head);
int	vq_used(struct vm *vm, struct vq *q, uint16_t head, uint32_t len);
int	vq_take(struct vm *vm, struct vq *q, uint16_t *head);
int	vq_put(struct vm *vm, struct vq *q, uint16_t head, uint32_t len);
int	vq_valid(struct vm *vm, const struct vq *q, uint32_t queue_max);
int	vq_chain(struct vm *vm, const struct vq *q, uint16_t head,
	    struct vq_seg *segs, uint32_t max, uint32_t *n);
uint32_t vq_iov(const struct vq_seg *segs, uint32_t n, uint64_t skip,
	    uint64_t max, struct iovec *iov);
void	vq_irq(struct vm *vm, int irq, int level);
void	vq_notify(struct vm *vm, const struct vq *q, int on);
void	vq_queue_write(struct vm *vm, struct vq *q, uint64_t off, uint32_t v,
	    uint32_t queue_max, uint32_t *status, const char *dev);

#endif
