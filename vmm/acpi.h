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
 * The ACPI tables a Linux kernel needs to find this machine without a
 * device tree or a command-line token: RSDP, XSDT, a hardware-reduced
 * FADT, a MADT naming the one vcpu and the IOAPIC, and a DSDT whose
 * AML declares one LNRO0005 device per virtio-mmio window with its
 * memory range and its level-triggered line, the serial port as
 * PNP0501 with IRQ 4 (without it the 8250 driver has no line for
 * ttyS0 and the guest's own console writes stall), and _S5_ with the
 * sleep registers that let the guest power itself off; with the PCI
 * bus, an MCFG naming the ECAM and a PCIe root bridge with its windows.
 * Host-authored, read by the guest, no guest input.
 */

#ifndef _ACPI_H_
#define _ACPI_H_

#include <stddef.h>
#include <stdint.h>

/* Which devices the DSDT declares. */
#define ACPI_DEV_CONSOLE	1
#define ACPI_DEV_DISK		2
#define ACPI_DEV_FS		4
#define ACPI_DEV_BALLOON	8
#define ACPI_DEV_NET		16
#define ACPI_DEV_UPLINK		32	/* the net VM's second net device */
#define ACPI_DEV_GPU		64	/* the GPU device (-G) */
#define ACPI_DEV_PCI		128	/* the PCI bus: MCFG, PCI0, MRES */
#define ACPI_DEV_GPU_SLOTS	256	/* the gfx VM's four (-Y) */
#define ACPI_DEV_RODISK		512	/* the read-only disk (-r) */

/*
 * The sleep control and status registers the FADT names: one byte
 * each in I/O port space, at ports the VMM answers.  A write to the
 * control port with SLP_EN set is the guest powering itself off.
 */
#define ACPI_SLEEP_CTL_PORT	0x600
#define ACPI_SLEEP_STS_PORT	0x601
#define ACPI_SLP_EN		(1U << 5)

/*
 * The reset register the FADT names, one byte in I/O port space: a
 * write of the reset value is the guest asking to reboot, a distinct
 * end the launcher decides about.
 */
#define ACPI_RESET_PORT		0x602
#define ACPI_RESET_VALUE	0xcf

/*
 * An INTx line the DSDT's _PRT names: a PCI function's slot on bus 0, its
 * pin (0 to 3, INTA to INTD) and the GSI it reaches, which Linux takes as
 * level-triggered and active-low (drivers/acpi/pci_irq.c).
 */
struct acpi_prt {
	uint8_t		slot;
	uint8_t		pin;
	uint8_t		gsi;
};
#define ACPI_PRT_MAX	8

/*
 * Write the tables into buf, which the guest will see at physical
 * address base (the pointers inside are absolute).  mem64_end is the
 * 64-bit PCI window's end (pci_mem64_end), 0 for no such window.  prt,
 * nprt: the INTx lines of PCI0's _PRT, at most ACPI_PRT_MAX; with none,
 * no _PRT.  Returns the bytes used, 0 when len is under the 4K block the
 * tables are laid out in.
 */
size_t	acpi_build(uint8_t *buf, size_t len, uint64_t base,
	    unsigned devs, int nvcpu, uint64_t mem64_end,
	    const struct acpi_prt *prt, int nprt);


/*
 * Where x86 keeps its APICs: the MADT publishes both, and they are
 * the first things above the pixel window, which vmm.h keeps below
 * them.
 */
#define LAPIC_ADDR	0xfee00000U
#define IOAPIC_ADDR	0xfec00000U

#endif
