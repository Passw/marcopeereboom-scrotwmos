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

#include <pthread.h>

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
	/*
	 * The driver took VF_INDIRECT_DESC: a chain's head may point at a
	 * table (vq_chain).  Set as FEATURES_OK is granted, cleared by the
	 * reset, both under the device's mutex, as every walk is.
	 */
	uint32_t	indirect;
	uint64_t	taken[VQ_TAKE_MAX / 64];
};

/* One descriptor of a chain, translated and inside guest RAM. */
struct vq_seg {
	uint8_t		*p;
	uint32_t	 len;
	int		 write;		/* device-writable */
};

/*
 * The virtio-mmio transport (virtio 1.2, 4.2), one for the devices on
 * it: the registers every device answers alike -- the magic, the
 * version, the ids, the feature words and their selectors, the queue
 * selector and its queue's registers (vq_queue_write), the interrupt
 * status and its ack, the device status -- and the device's own through
 * ops.  The device holds its queues, its window and its mutex; the
 * transport points at them.
 */
struct vmmio_ops {
	/*
	 * A register's value, and a write: the device's own registers
	 * (config space, a region), the transport's through vmmio_read and
	 * vmmio_write, around which the device reacts.  NULL: the
	 * transport's alone.
	 */
	uint32_t (*read)(void *dev, uint64_t off);
	void	 (*write)(struct vm *vm, void *dev, uint64_t off,
		    uint32_t v);
	/*
	 * Config space byte-wise, off from R_CONFIG, for a device whose
	 * config is not 32-bit words alone; NULL: words, through read.
	 */
	void	 (*config)(void *dev, uint64_t off, uint32_t len,
		    uint8_t *data, int is_write);
	/* QueueNotify of queue q. */
	void	 (*notify)(struct vm *vm, void *dev, uint32_t q);
	/* Its own state on a reset, the transport's and the rings zeroed. */
	void	 (*reset)(void *dev);
};

struct vmmio {
	const struct vmmio_ops	*ops;
	void			*dev;
	const char		*name;		/* the log's */
	uint32_t		 id;		/* VMMIO_ID_* */
	uint32_t		 vendor;
	uint32_t		 features;	/* offered, word 0 */
	uint32_t		 must;		/* what a driver must take */
	uint32_t		 queue_max;
	uint32_t		 nq;
	struct vq		*q;		/* the device's nq queues */
	int			 irq;
	pthread_mutex_t		*mtx;		/* the device's, any vcpu's */
	int			 dead;		/* ended: NEEDS_RESET is read */
	uint32_t		 status;
	uint32_t		 isr;
	uint32_t		 dev_feat_sel;
	uint32_t		 drv_feat_sel;
	uint32_t		 drv_feat[VMMIO_FEAT_WORDS];
	uint32_t		 queue_sel;
	uint32_t		 gen;		/* the config's generation */
};

/* The selected queue, or NULL past the device's. */
struct vq	*vmmio_queue(const struct vmmio *t);
/*
 * The transport's registers, off from the window's start: a value (0
 * for one it does not hold), and a write taken, the device's ops called
 * as they say.
 */
uint32_t	 vmmio_read(const struct vmmio *t, uint64_t off);
void		 vmmio_write(struct vm *vm, struct vmmio *t, uint64_t off,
		    uint32_t v);
/* A reset: the transport's state and the rings zeroed, then ops->reset. */
void		 vmmio_reset(struct vmmio *t);
/* bits (INT_VRING, INT_CONFIG) into the interrupt status, the line up. */
void		 vmmio_fire(struct vm *vm, struct vmmio *t, uint32_t bits);
/*
 * The device's config changed (a disk's capacity): its generation up,
 * so a driver reading it across the change reads it again, and
 * INT_CONFIG fired once the driver is up (DRIVER_OK).  The device's
 * mutex held.
 */
void		 vmmio_config_changed(struct vm *vm, struct vmmio *t);
/*
 * One access of the window at off, len bytes of data, under the
 * device's mutex: 32-bit registers, config space as the device says,
 * any other width read as zero and written to nowhere.  1.
 */
int		 vmmio_access(struct vm *vm, struct vmmio *t, uint64_t off,
		    uint32_t len, uint8_t *data, int is_write);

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
