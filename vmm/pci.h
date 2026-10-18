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
 * One access to a BAR of a function: its number, the offset inside it,
 * and 1, 2, 4 or 8 bytes, whose meaning is the function's.  The bus has
 * bounded the offset and the length to the BAR; the call runs under no
 * lock of the bus's.
 */
typedef void	(*pci_io)(struct vm *vm, void *arg, int bar, uint64_t off,
		    uint32_t len, uint8_t *data, int is_write);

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
 * without which the slot's functions above 0 are not seen.
 */
struct pci_func {
	uint8_t		dev;		/* 0 to 31 */
	uint8_t		fn;		/* 0 to 7 */
	uint16_t	vendor;
	uint16_t	device;
	uint16_t	subvendor;
	uint16_t	subdevice;
	uint8_t		revision;
	uint32_t	class;
	int		multi;
	struct pci_bar	bar[PCI_BAR_MAX];
	pci_io		io;
	void		*arg;
};

/*
 * Register a function, before the guest runs, in slot order: each BAR
 * placed in the 32-bit window from its base, aligned to its size, or,
 * if 64-bit and it has no room there, in the 64-bit window; decode off.
 * A function with a BAR needs a handler.  Returns 0, or -1 with the
 * reason said.
 */
int	pci_add(struct vm *vm, const struct pci_func *f);
/*
 * An MMIO exit no virtio-mmio device took: the declared ECAM's, or a
 * decoded BAR's.  Returns 1 = ours (data filled or consumed), 0 = not.
 */
int	pci_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);
/* At exit: what was refused, said; the functions gone. */
void	pci_stop(void);

#endif
