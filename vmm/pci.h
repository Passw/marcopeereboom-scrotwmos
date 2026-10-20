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

/*
 * A passed-through function's interrupts (vfio.c; doc/design-vm-vfio.md,
 * "Interrupts"): its INTx line, plain MSI with up to PCI_MSI_MAX vectors,
 * or MSI-X, one at a time, as the guest enables them.  Its vectors are
 * the device's: VFIO writes their eventfds, the bus never fires them.
 */
#define PCI_MSI_MAX	32
#define PCI_IRQ_INTX	0
#define PCI_IRQ_MSI	1
#define PCI_IRQ_MSIX	2

/*
 * The changes a guest causes to a passed-through function's interrupts
 * a second, each route commit, irqfd taken off or put back and
 * VFIO_DEVICE_SET_IRQS: past it a vcpu whose exit could make another
 * sleeps until the debt is paid before the exit does anything, holding
 * no lock; an exit begun under it makes its changes whole, at most
 * PCI_BURST, and the next seconds pay what it made past the budget, so
 * over time a function makes PCI_BUDGET a second
 * (doc/design-vm-vfio.md, decision 8).
 * A function of the VMM's own has its route commits counted and said.
 */
#define PCI_BUDGET	100

/*
 * The most the exits begun under the budget make: one config write's,
 * two a vector it arms, one a vector it stops and the switch's three,
 * and a table write's two.  doc/design-vm-vfio.md states it, in its
 * Bounds row and decision 8: a change of PCI_MSIX_MAX or PCI_MSI_MAX
 * changes it there too.
 */
#define PCI_BURST	(2 * PCI_MSIX_MAX + PCI_MSI_MAX + 3 + 2)
_Static_assert(PCI_BURST == 293, "the burst doc/design-vm-vfio.md states");

/*
 * INTx: a line of its own for each function with a pin, a GSI of the
 * IOAPIC's free pins 16 to 23, in the order the functions come; never
 * two on one line.
 */
#define PCI_INTX_BASE	16
_Static_assert(VGPU_N_IRQ(VGPU_DEVS) <= PCI_INTX_BASE,
    "the gfx VM's GPU devices' lines reach the PCI functions'");
#define PCI_INTX_MAX	8
#define PCI_PIN_MAX	4		/* INTA to INTD, a slot */

_Static_assert(PCI_INTX_MAX <= ACPI_PRT_MAX, "an INTx line the _PRT drops");

/*
 * A passed-through BAR's memslots (vfio.c): each mapped piece of it one
 * memslot, present while the bus decodes that BAR.  A BAR is one piece,
 * or up to three around its trapped pages; a function's BARs take at
 * most 6 + 2 pieces, since only its MSI-X table and its PBA are trapped,
 * each splitting one piece in two.  PCI_SLOT_FN slots a function, from
 * PCI_SLOT_BASE, past the GPU device's 2 to 4097 (virtio_gpu.c), for
 * PCI_SLOT_FNS functions, inside the 4098 to 4353 the bus's design keeps.
 */
#define PCI_TRAP_MAX	2		/* trapped ranges a BAR */
#define PCI_PIECE_MAX	(PCI_TRAP_MAX + 1)	/* pieces a BAR */
#define PCI_SLOT_BASE	4098
#define PCI_SLOT_FN	(PCI_BAR_MAX + PCI_TRAP_MAX)
#define PCI_SLOT_FNS	VFIO_FN_MAX
#define PCI_SLOT_END	4354

_Static_assert(PCI_SLOT_BASE + PCI_SLOT_FNS * PCI_SLOT_FN <= PCI_SLOT_END,
    "the BAR memslots run past 4353");

/*
 * Mapped host blobs a GPU device, at most, each a memslot (virtio_gpu.c):
 * slots 0 and 1 are RAM and the window, so a client's device, instance 0,
 * has 2 to 4097 (doc/design-vm-gpu.md, "Bounds"), and the gfx VM's slots'
 * devices 1 to 3 have the 4096 each past the BARs' (doc/design-gfx-vm.md,
 * decision 36), under the 32764 KVM gives a VM.
 */
#define VGPU_MAPS_MAX	4096
#define VGPU_MAP_SLOT	2
#define VGPU_N_SLOT(n)	((n) == 0 ? VGPU_MAP_SLOT : \
			    PCI_SLOT_END + ((n) - 1) * VGPU_MAPS_MAX)
#define KVM_SLOTS_MAX	32764

_Static_assert(VGPU_MAP_SLOT + VGPU_MAPS_MAX <= PCI_SLOT_BASE,
    "the GPU's memslots run into the BARs'");
_Static_assert(VGPU_N_SLOT(VGPU_DEVS - 1) + VGPU_MAPS_MAX <= KVM_SLOTS_MAX,
    "the GPU devices' memslots run past KVM's");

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
 * A passed-through function's command register has just changed in
 * Memory Space Enable, Bus Master Enable or INTx Disable: cmd is the
 * three bits, for the device.  Called under the bus lock: after the
 * function's BAR memslots go when Memory Space Enable clears, before
 * they come when it is set, so no memslot reaches a BAR the device does
 * not decode.
 */
typedef void	(*pci_cmd_fn)(struct vm *vm, void *arg, uint16_t cmd);
/*
 * A passed-through function's interrupt mode has just changed, by the
 * guest's MSI or MSI-X Enable: now mode, PCI_IRQ_*, its n vectors'
 * eventfds in efd (none for INTx), for the device.  Called under the
 * bus lock and the vector lock (and the device's, when it has one), so
 * every other vcpu's exit to the bus waits while VFIO sets up as many
 * as PCI_MSIX_MAX host vectors; after the vectors that became
 * deliverable have their routes and irqfds, before those that stopped
 * lose theirs.  The calls it made, each counted against the budget, in
 * *calls; returns 0, or -1: the VMM's failure, said.
 */
typedef int	(*pci_irq_fn)(struct vm *vm, void *arg, int mode, int n,
		    const int *efd, uint32_t *calls);

/*
 * A capability of the function's own, len bytes of it whole, its id
 * first: placed in the list from 0x40, 4-byte aligned, in order, before
 * MSI-X's; the bus writes its next pointer.  wmask, len bytes, the bits
 * the guest may write in the bus's copy, or NULL: read-only.
 */
struct pci_cap {
	const void	*data;
	const void	*wmask;
	uint8_t		 len;
};
#define PCI_CAP_MAX	8		/* a function's own */

/* A range inside a BAR: its offset and length. */
struct pci_range {
	uint64_t	off;
	uint64_t	len;
};

/*
 * A BAR: size 0 for none, else a power of two from PCI_BAR_MIN to
 * PCI_BAR_TOP.  A 64-bit BAR takes the next BAR's register too, whose
 * size is then 0; one of 4 GiB or more is 64-bit.  host: a
 * passed-through BAR's mapping, size bytes, which the bus makes memslots
 * of while it decodes the BAR, or NULL: every access exits to the
 * handler.  trap: page-aligned ranges of it that exit even so, length 0
 * for none (the MSI-X table's and the PBA's).
 */
struct pci_bar {
	uint64_t	 size;
	int		 is64;
	int		 prefetch;
	uint8_t		*host;
	struct pci_range trap[PCI_TRAP_MAX];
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
 * bytes with MSI-X's.  intx gives it an INTx line of its own: a GSI,
 * and an Interrupt Pin the slot's functions do not share, since the
 * guest finds a line in the DSDT's _PRT by slot and pin alone
 * (drivers/acpi/pci_irq.c), so at most four a slot.  cmd, or NULL, is a
 * passed-through function's: it hears the command register's three
 * writable bits, for the device.
 *
 * irq, or NULL, makes the function's vectors a passed-through device's
 * (doc/design-vm-vfio.md, "Interrupts"): they get eventfds and GSIs at
 * pci_add but an irqfd only while deliverable, so a masked vector's
 * interrupts count in its eventfd, which a read of its pending bit
 * polls; and irq hears each change of mode.  Such a function may have
 * plain MSI: msi vectors, a power of two to PCI_MSI_MAX, its capability
 * after its own, 64-bit with msi64, with per-vector masking with
 * msi_mask.  Its MSI-X table is at msix_tab in BAR msix_bar and its PBA
 * at msix_pba in BAR msix_pba_bar, inside the device's own BARs, whose
 * other offsets reach io; without irq the bus's own BAR holds both.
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
	int		 intx;
	pci_cmd_fn	 cmd;
	pci_irq_fn	 irq;
	int		 msi;
	int		 msi64;
	int		 msi_mask;
	uint64_t	 msix_tab;
	int		 msix_pba_bar;
	uint64_t	 msix_pba;
};

/*
 * Register a function, before the guest runs, in slot order: its BARs
 * placed largest first, each aligned to its size from its window's free
 * end, decode off.  A prefetchable 64-bit BAR goes in the 64-bit window,
 * or in the 32-bit window when there is no room above; every other BAR
 * in the 32-bit window, since Linux puts a BAR that is not prefetchable
 * in no prefetchable window, and the 64-bit window is one.  A function
 * with a BAR needs a handler.  Its capabilities linked from 0x40, then
 * MSI's, then MSI-X's.  With MSI or MSI-X, each vector's eventfd and,
 * but for a passed-through function's, its irqfd, and KVM's routing
 * checked for once.  With intx, the next INTx line and pin.
 * With a BAR mapping, its memslots' numbers.  Returns the function, for
 * pci_msix_fire, pci_master and pci_intx, or NULL with the reason said.
 */
struct pci_fn	*pci_add(struct vm *vm, const struct pci_func *f);
/* A function's INTx line, its GSI; -1 when it has none. */
int	pci_intx(struct pci_fn *f);
/*
 * The INTx lines, for the DSDT's _PRT: each function's slot, pin and
 * GSI, into prt, at most max; their count.
 */
int	pci_prt(struct acpi_prt *prt, int max);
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
/*
 * 1 when a function has MSI or MSI-X: the filter then lets the routes go
 * to KVM.
 */
int	pci_msix(void);
/* At exit: what was refused, said; the functions and their eventfds gone. */
void	pci_stop(void);

#endif
