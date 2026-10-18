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
 * virtio_rng — the entropy device (virtio id 4) on virtio-pci, the
 * function that proves the PCI bus (doc/design-vm-pci.md, decision 10).
 * Built into every VMM, registered at 00:01.0 in the test build alone
 * (make vmm VMM_PCI_TEST=1): the shipped VMM's guest finds bus 0 empty.
 *
 * One queue of VRNG_QUEUE_MAX entries.  A request is served on the vcpu
 * that wrote the notify, as the disk's is, under the device's lock; or,
 * for a notify held while Bus Master Enable was clear, on the vcpu whose
 * command register write set it again, under the bus lock as well
 * (pci.h, pci_master_fn): one ring's worth, so every other vcpu's config
 * access and BAR lookup waits that long.  Each chain's buffers filled
 * from getrandom, at most VRNG_CHAIN_MAX bytes a chain, the length said
 * in the used ring, then the queue's vector.
 * getrandom may come back short, or with EINTR, when a signal is pending
 * (a vcpu thread takes SIGUSR1 to leave KVM_RUN), so it is called until
 * each buffer is full.
 *
 * Trust boundary: the ring is the guest's.  virtqueue.c bounds every
 * buffer inside guest RAM before a byte is written; a chain with a buffer
 * the device would read is a lie, since a request carries nothing to
 * read, and the guest is halted as hostile, the disk's rule.  Without Bus
 * Master Enable the transport holds the notify and nothing here runs.
 */

#include "vmm/virtio_pci.h"

#include <sys/random.h>

#include <err.h>
#include <errno.h>
#include <string.h>

#define VRNG_ID		4		/* the virtio entropy device */
#define VRNG_SLOT	1		/* 00:01.0 */
#define VRNG_QUEUE_MAX	64
#define VRNG_CHAIN_MAX	4096		/* bytes a chain */
#define VRNG_NSEGS	VRNG_QUEUE_MAX	/* a chain fills the ring at most */

static struct {
	struct vpci	t;
	struct vq_seg	segs[VRNG_NSEGS];
} vr;

/* len bytes at p from getrandom, whatever a signal cuts; -1 on failure. */
static int
fill(uint8_t *p, uint32_t len)
{
	ssize_t	n;

	while (len > 0) {
		if ((n = getrandom(p, len, 0)) < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		p += n;
		len -= (uint32_t)n;
	}
	return (0);
}

/*
 * The queue, one ring's worth a pass.  A stop that arrived is honoured
 * between chains; a chain not yet taken is left for the next notify.
 */
static void
serve(struct vm *vm, struct vpci *t)
{
	struct vq	*q = &t->q;
	uint32_t	 k, n, i, len, part;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, t->status) && !vm_stopping();
	    k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			vpci_wedge(vm, t, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vr.segs, VRNG_NSEGS, &n) != 0) {
			vpci_wedge(vm, t, "descriptor chain");
			break;
		}
		for (i = 0; i < n && vr.segs[i].write; i++)
			;
		if (i < n) {
			vpci_wedge(vm, t, "readable buffer");
			break;
		}
		for (i = 0, len = 0; i < n && len < VRNG_CHAIN_MAX; i++) {
			part = vr.segs[i].len;
			if (part > VRNG_CHAIN_MAX - len)
				part = VRNG_CHAIN_MAX - len;
			if (fill(vr.segs[i].p, part) != 0) {
				warn("virtio-rng: getrandom");
				vm_halt(vm, VMM_HALT_FAILURE);
				goto out;
			}
			len += part;
		}
		rv = vq_used(vm, q, head, len);
		if (rv < 0) {
			vpci_wedge(vm, t, "used ring");
			break;
		}
		irq |= rv;
	}
out:
	if (irq)
		vpci_fire(t);
}

int
vrng_start(struct vm *vm)
{
	memset(&vr, 0, sizeof(vr));
	vr.t.name = "virtio-rng";
	vr.t.slot = VRNG_SLOT;
	vr.t.id = VRNG_ID;
	vr.t.queue_max = VRNG_QUEUE_MAX;
	vr.t.serve = serve;
	return (vpci_add(vm, &vr.t));
}
