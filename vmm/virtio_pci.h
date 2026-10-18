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

#ifndef _VIRTIO_PCI_H_
#define _VIRTIO_PCI_H_

#include "vmm/pci.h"
#include "vmm/virtqueue.h"

#include <pthread.h>
#include <stdint.h>

/*
 * virtio_pci.c — virtio on a function of the PCI bus
 * (doc/design-vm-pci.md): the modern transport alone, one queue, its
 * interrupts MSI-X and nothing else.  BAR 0 holds the registers: the
 * common configuration, the ISR and the notify range; BAR 2 the MSI-X
 * table and PBA, two vectors, which the bus serves.  No device
 * configuration: the one device on it, the entropy device, has none.
 */
#define VPCI_BAR		0
#define VPCI_BAR_SIZE		0x4000ULL
#define VPCI_COMMON		0x0000ULL
#define VPCI_COMMON_LEN		0x38ULL	/* struct virtio_pci_common_cfg */
#define VPCI_ISR		0x1000ULL
#define VPCI_NOTIFY		0x3000ULL
#define VPCI_NOTIFY_MULT	4
#define VPCI_MSIX_BAR		2
#define VPCI_NVEC		2
#define VPCI_FEAT_WORDS		2	/* 64 feature bits, two selectors */
#define VPCI_VENDOR		0x1af4	/* virtio's, as Linux matches it */
#define VPCI_DEVICE_BASE	0x1040	/* a modern device's id less its own */

struct vpci;

/*
 * The queue's work, under the device's lock, with Bus Master Enable set
 * and the driver's notify since: the device takes what is on the ring.
 */
typedef void	(*vpci_serve)(struct vm *vm, struct vpci *t);

/*
 * A device on the transport.  The device fills in the first five before
 * vpci_add; the rest is the transport's, under mtx, the device's lock,
 * which the bus takes too around what the device must see whole.
 */
struct vpci {
	const char	*name;		/* for the log */
	uint8_t		 slot;		/* on bus 0 */
	uint16_t	 id;		/* the virtio device id */
	uint32_t	 queue_max;
	vpci_serve	 serve;

	pthread_mutex_t	 mtx;
	struct pci_fn	*fn;
	uint32_t	 status;
	uint32_t	 dev_feat_sel;
	uint32_t	 drv_feat_sel;
	uint32_t	 drv_feat[VPCI_FEAT_WORDS];
	uint16_t	 msix_config;	/* the driver's vector numbers */
	uint16_t	 queue_vec;
	uint16_t	 queue_sel;
	int		 pending;	/* a notify while not bus master */
	struct vq	 q;
};

/* The function at 00:slot.0, reset; 0, or -1 with the reason said. */
int	vpci_add(struct vm *vm, struct vpci *t);
/* The queue answered: its vector, the driver's choice, raised. */
void	vpci_fire(struct vpci *t);
/* The ring lied: vq_wedge's verdict, in the device's name. */
void	vpci_wedge(struct vm *vm, struct vpci *t, const char *what);

#endif
