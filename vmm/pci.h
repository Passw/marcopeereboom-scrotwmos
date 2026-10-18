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

#ifndef _VMM_PCI_H_
#define _VMM_PCI_H_

#include "vmm/vmm.h"

#include <linux/pci_regs.h>

#include <pthread.h>
#include <stdint.h>

/*
 * pci.c — the VM's PCI bus (doc/design-vm-pci.md): bus 0 alone, its
 * config space reached through the ECAM, its functions fixed before the
 * guest runs and kept until it ends.  00:00.0 is kept for a host bridge
 * function and takes none of these.
 */
#define PCI_FN_MAX	16		/* functions a VM */
#define PCI_BAR_MAX	6		/* BARs a function, memory only */
#define PCI_DECODE_MAX	(PCI_FN_MAX * PCI_BAR_MAX)
#define PCI_CFG_SIZE	4096		/* a function's config space */
#define PCI_BAR_MIN	0x1000ULL	/* a BAR's least size, a page */
#define PCI_BAR_TOP	(256ULL << 30)	/* and its most */

/*
 * MSI-X: a function's table and PBA in a 4 KiB BAR of their own, the
 * table from 0, 16 bytes a vector, the PBA from PCI_MSIX_PBA_OFF.  Each
 * vector is an eventfd and an irqfd on a GSI of its own, made at
 * pci_add; PCI_GSI_MAX of them a VM, the GSIs from PCI_GSI_BASE, above
 * the IOAPIC's 24 lines.
 */
#define PCI_MSIX_MAX	128		/* vectors a function of the VMM's */
#define PCI_MSIX_BAR	0x1000ULL	/* the table and PBA's BAR */
#define PCI_MSIX_PBA_OFF 0x800ULL
#define PCI_GSI_BASE	24
#define PCI_GSI_MAX	256

_Static_assert(PCI_MSIX_MAX * PCI_MSIX_ENTRY_SIZE <= PCI_MSIX_PBA_OFF,
    "the MSI-X table runs into the PBA");
_Static_assert(PCI_MSIX_PBA_OFF + PCI_MSIX_MAX / 8 <= PCI_MSIX_BAR,
    "the PBA runs past its BAR");

struct pci_fn;

/*
 * One access to a BAR of a function: its number, the offset inside it,
 * and 1, 2, 4 or 8 bytes, whose meaning is the function's.  The bus has
 * bounded the offset and the length to the BAR; the call runs under no
 * lock of the bus's.
 */
typedef void	(*pci_io)(struct vm *vm, void *arg, int bar, uint64_t off,
		    uint32_t len, uint8_t *data, int is_write);
/*
 * Bus Master Enable has just changed to on (1) or off (0): called under
 * the bus lock and the device's own, after the bus's copy of the bit,
 * so a device that held work while it was off serves it now.
 */
typedef void	(*pci_master_fn)(struct vm *vm, void *arg, int on);

/*
 * A capability of the function's own, len bytes of it whole, its id
 * first: placed in the list from 0x40, 4-byte aligned, in order, before
 * MSI-X's; the bus writes its next pointer.  Read-only: a capability
 * with bits the guest may write comes with its own masks.
 */
struct pci_cap {
	const void	*data;
	uint8_t		 len;
};
#define PCI_CAP_MAX	8		/* a function's own */

/*
 * A BAR: size 0 for none, else a power of two from PCI_BAR_MIN to
 * PCI_BAR_TOP.  A 64-bit BAR takes the next BAR's register too, whose
 * size is then 0; one of 4 GiB or more is 64-bit.
 */
struct pci_bar {
	uint64_t	size;
	int		is64;
	int		prefetch;
};

/*
 * A function as it registers: where it sits, the ids of its type 0
 * header, its BARs and its handler.  class is the three class bytes,
 * base class highest; multi sets the multifunction bit of function 0,
 * without which the slot's functions above 0 are not seen.  nvec, 1 to
 * PCI_MSIX_MAX, gives it an MSI-X capability with that many vectors,
 * their table and PBA in BAR msix_bar, of PCI_MSIX_BAR bytes, which the
 * bus serves and io never sees; 0, none.  lock is the device's own
 * mutex, or NULL: the bus takes it before the vectors' lock, around the
 * guest's table accesses and its writes to the command register and the
 * MSI-X control word, so the device sees each whole; master, or NULL,
 * hears Bus Master Enable change, under that lock.  cap, ncap: its own
 * capabilities, up to PCI_CAP_MAX, all in config space's first 256
 * bytes with MSI-X's.
 */
struct pci_func {
	uint8_t		 dev;		/* 0 to 31 */
	uint8_t		 fn;		/* 0 to 7 */
	uint16_t	 vendor;
	uint16_t	 device;
	uint16_t	 subvendor;
	uint16_t	 subdevice;
	uint8_t		 revision;
	uint32_t	 class;
	int		 multi;
	struct pci_bar	 bar[PCI_BAR_MAX];
	pci_io		 io;
	void		*arg;
	int		 nvec;
	int		 msix_bar;
	pthread_mutex_t	*lock;
	pci_master_fn	 master;
	const struct pci_cap *cap;
	int		 ncap;
};

/*
 * Register a function, before the guest runs, in slot order: each BAR
 * placed in the 32-bit window from its base, aligned to its size, or,
 * if 64-bit and it has no room there, in the 64-bit window; decode off.
 * A function with a BAR needs a handler.  Its capabilities linked from
 * 0x40, MSI-X's last.  With MSI-X, each vector's
 * eventfd and irqfd, and KVM's routing checked for once.  Returns the
 * function, for pci_msix_fire and pci_master, or NULL with the reason
 * said.
 */
struct pci_fn	*pci_add(struct vm *vm, const struct pci_func *f);
/*
 * An MMIO exit no virtio-mmio device took: the declared ECAM's, or a
 * decoded BAR's.  Returns 1 = ours (data filled or consumed), 0 = not.
 */
int	pci_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);
/*
 * The device raises vector v, under its own lock: nothing without Bus
 * Master Enable or with MSI-X off, counted; its PBA bit while it is
 * masked; else its eventfd, if its entry is routed.
 */
void	pci_msix_fire(struct pci_fn *f, int v);
/* 1 while Bus Master Enable is set: the device may touch guest memory. */
int	pci_master(struct pci_fn *f);
/* 1 when a function has MSI-X: the filter then lets the routes go to KVM. */
int	pci_msix(void);
/* At exit: what was refused, said; the functions and their eventfds gone. */
void	pci_stop(void);

#endif
