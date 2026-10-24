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
 * acpi — the smallest set of tables that makes a stock Linux kernel
 * find what this machine has (ACPI 6.5: 5.2.5 RSDP, 5.2.8 XSDT,
 * 5.2.9 FADT, 5.2.12 MADT, 5.2.11 DSDT; the AML grammar in 20.2).  A
 * distro kernel builds virtio-mmio without command-line devices and
 * has no device tree on x86; what it does have is an ACPI driver
 * binding that matches the id LNRO0005 and reads the window and the
 * line out of the device's _CRS.  So: a hardware-reduced FADT (no PM
 * registers to emulate, and told there is no CMOS RTC and no VGA,
 * or the kernel spends two seconds polling a clock that is not
 * there), a MADT for the local APIC and the IOAPIC the in-kernel
 * irqchip provides, and a DSDT with one device per window and the
 * serial port as PNP0501 — without that the 8250 driver has no line
 * for ttyS0, polls, and the guest's own console writes stall.
 *
 * The PCI bus (doc/design-vm-pci.md) is declared here and nowhere
 * else: an MCFG (PCI Firmware Specification 3.3, 4.1.2) naming bus
 * 0's ECAM, a PCIe root bridge PCI0 whose _CRS names bus 0 and the
 * windows BARs go in (the 64-bit one when the guest's address width
 * leaves room for it), and a PNP0C02 motherboard resource reserving
 * the ECAM, as that spec asks.  No _OSC, so the guest keeps PCIe
 * hot-plug, AER, PME, LTR and DPC to the firmware, which is to say
 * off; a _PRT naming each INTx line a function of the bus has.
 *
 * The one thing the guest may do to the host through these tables
 * is power itself off: _S5_ names the sleep type and the FADT names
 * a sleep-control port the VMM owns, and a write there with SLP_EN
 * ends the VM cleanly.  Everything else is written once, before the
 * guest runs, from constants; nothing in the tables comes from the
 * guest.
 */

#include "vmm/acpi.h"
#include "vmm/vmm.h"

#include <string.h>

/* Where each table sits inside the block; each has room to spare. */
#define OFF_RSDP	0x000
#define OFF_XSDT	0x040
#define OFF_FADT	0x080
#define OFF_MCFG	0x1a0	/* past the FADT's 276 bytes */
#define OFF_MADT	0x200
#define OFF_DSDT	0x480	/* past a MADT of VMM_NVCPU_MAX LAPICs */
#define BLOCK_MAX	0x1000

_Static_assert(VCON_MMIO_BASE + VCON_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the console window");
_Static_assert(VBLK_MMIO_BASE + VBLK_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the disk window");
_Static_assert(VBRO_MMIO_BASE + VBLK_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the read-only disk's window");
_Static_assert(VFS_MMIO_BASE + VFS_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the share window");
_Static_assert(VNET_MMIO_BASE + VNET_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the net window");
_Static_assert(VUPL_MMIO_BASE + VUPL_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the uplink window");
_Static_assert(VGPU_N_MMIO(VGPU_DEVS) <= 0x100000000ULL,
    "the GPU windows must fit a Memory32Fixed descriptor");
_Static_assert(6 + VGPU_DEVS <= 99,
    "a GPU device's name, VR06 on, takes two digits");
_Static_assert(VBAL_MMIO_BASE + VBAL_MMIO_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the balloon window");
_Static_assert(PCI_ECAM_BASE + PCI_ECAM_SIZE <= 0x100000000ULL,
    "Memory32Fixed cannot name the ECAM");

/* Table header (5.2.6): signature, length, revision, checksum, ids. */
#define HDR_LEN		36
#define HDR_LENGTH	4
#define HDR_REVISION	8
#define HDR_CHECKSUM	9
#define HDR_OEMID	10
#define HDR_OEMTABLE	16
#define HDR_OEMREV	24
#define HDR_CREATOR	28
#define HDR_CREATORREV	32

/* RSDP (5.2.5.3): signature, checksum, oem, revision, xsdt, ext sum. */
#define RSDP_LEN	36
#define RSDP_CHECKSUM	8
#define RSDP_OEMID	9
#define RSDP_REVISION	15
#define RSDP_RSDT	16
#define RSDP_LENGTH	20
#define RSDP_XSDT	24
#define RSDP_EXTSUM	32

/* FADT (5.2.9), revision 6: the fields a reduced-hardware kernel reads. */
#define FADT_LEN	276
#define FADT_REV	6
#define FADT_DSDT	40
#define FADT_BOOT_ARCH	109	/* IA-PC boot architecture, u16 */
#define FADT_FLAGS	112
#define FADT_RESET_REG	116	/* GAS: the reset register */
#define FADT_RESET_VALUE 128
#define FADT_MINOR	131
#define FADT_XDSDT	140
#define FADT_SLEEP_CTL	244	/* GAS: the sleep control register */
#define FADT_SLEEP_STS	256	/* GAS: the sleep status register */
#define BOOT_ARCH_NO_VGA	(1U << 2)
#define BOOT_ARCH_NO_CMOS_RTC	(1U << 5)
#define RESET_REG_SUP	(1U << 10)
#define HW_REDUCED_ACPI	(1U << 20)

/* Generic address structure (5.2.3.2): space, widths, address. */
#define GAS_SYSTEM_IO	1
#define GAS_ACCESS_BYTE	1

/* MADT (5.2.12): the local APIC address and flags, then entries. */
#define MADT_REV	5
#define MADT_LAPIC_ADDR	36
#define MADT_FLAGS	40
#define MADT_ENTRIES	44
#define MADT_PCAT_COMPAT	1
#define MADT_TYPE_LAPIC	0
#define MADT_LAPIC_LEN	8
#define MADT_TYPE_IOAPIC	1
#define MADT_IOAPIC_LEN	12
#define LAPIC_ENABLED	1
#define MADT_LEN(n)	(HDR_LEN + 8 + (n) * MADT_LAPIC_LEN + MADT_IOAPIC_LEN)

/*
 * MCFG (PCI Firmware 3.3, 4.1.2): the header, 8 reserved bytes, then
 * one entry: the ECAM's base, the segment, the first and last bus.
 */
#define MCFG_REV	1
#define MCFG_ENTRY	44
#define MCFG_LEN	(MCFG_ENTRY + 16)

/* The XSDT names the FADT, the MADT and, with the bus, the MCFG. */
#define XSDT_MAX	3

_Static_assert(OFF_XSDT + HDR_LEN + XSDT_MAX * 8 <= OFF_FADT,
    "an XSDT of three entries runs into the FADT");
_Static_assert(OFF_FADT + FADT_LEN <= OFF_MCFG,
    "the FADT runs into the MCFG");
_Static_assert(OFF_MCFG + MCFG_LEN <= OFF_MADT,
    "the MCFG runs into the MADT");

/* AML opcodes and prefixes (20.2.2 names, 20.2.3 data, 20.2.5 terms). */
#define AML_SCOPE	0x10
#define AML_NAME	0x08
#define AML_BUFFER	0x11
#define AML_PACKAGE	0x12
#define AML_STRING	0x0d
#define AML_BYTE	0x0a
#define AML_DWORD	0x0c
#define AML_ZERO	0x00
#define AML_ONE		0x01
#define AML_EXT		0x5b
#define AML_DEVICE	0x82
#define AML_ROOT	0x5c

/*
 * Resource descriptors: 6.4.2.1 IRQ and 6.4.2.5 I/O port, the small
 * ones, for the serial port; 6.4.3.4 Memory32Fixed and 6.4.3.6
 * Extended Interrupt, the large ones, for the virtio windows and the
 * ECAM; 6.4.3.5 the Word, DWord and QWord address spaces, for the
 * root bridge's bus range and windows.
 */
#define RES_IRQ		0x22	/* two bytes of mask: edge, high */
#define RES_IO		0x47	/* decode, min, max, align, length */
#define RES_MEM32FIXED	0x86
#define RES_DWORD	0x87
#define RES_WORD	0x88
#define RES_EXTIRQ	0x89
#define RES_QWORD	0x8a
#define RES_END		0x79
#define EXTIRQ_CONSUMER	0x01	/* level, high, exclusive: the rest 0 */
#define MEM32FIXED_LEN	12
#define ADDR_MEM	0	/* resource types */
#define ADDR_BUS	2
#define ADDR_PRODUCER	0x0c	/* min and max fixed, positive, passed on */
#define ADDR_MEM_RW	0x01	/* type flags: read-write, */
#define ADDR_MEM_PREF	0x06	/* prefetchable */
#define ADDR_LEN(w)	(6 + 5 * (w))	/* tag to flags 6, then 5 of w */

/* COM1 as the kernel's 8250 driver expects to be told about it. */
#define PNP0501		0x0105d041U	/* EISA id "PNP0501" */

/* The root bridge, PCIe and PCI, and the motherboard resource. */
#define PNP0A08		0x080ad041U	/* EISA id "PNP0A08" */
#define PNP0A03		0x030ad041U	/* EISA id "PNP0A03" */
#define PNP0C02		0x020cd041U	/* EISA id "PNP0C02" */
#define COM1_PORT	0x3f8
#define COM1_PORTS	8
#define COM1_IRQ	4

/* The sleep type _S5_ names; the kernel writes it with SLP_EN set. */
#define S5_TYPE		5

static void
wr8(uint8_t *p, size_t off, uint8_t v)
{
	p[off] = v;
}

static void
wr16(uint8_t *p, size_t off, uint16_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static void
wr32(uint8_t *p, size_t off, uint32_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static void
wr64(uint8_t *p, size_t off, uint64_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

/* Every table's bytes sum to zero, mod 256. */
static void
checksum(uint8_t *t, size_t len, size_t at)
{
	uint8_t	sum = 0;
	size_t	i;

	t[at] = 0;
	for (i = 0; i < len; i++)
		sum = (uint8_t)(sum + t[i]);
	t[at] = (uint8_t)(0u - sum);
}

/* A system description table header; the checksum is set last. */
static void
header(uint8_t *t, const char *sig, uint32_t len, uint8_t rev)
{
	memset(t, 0, HDR_LEN);
	memcpy(t, sig, 4);
	wr32(t, HDR_LENGTH, len);
	wr8(t, HDR_REVISION, rev);
	memcpy(t + HDR_OEMID, "SWM   ", 6);
	memcpy(t + HDR_OEMTABLE, "SWMVMM  ", 8);
	wr32(t, HDR_OEMREV, 1);
	memcpy(t + HDR_CREATOR, "SWM ", 4);
	wr32(t, HDR_CREATORREV, 1);
}

/* A generic address: a byte-wide register in I/O port space. */
static void
gas_io(uint8_t *t, size_t off, uint16_t port)
{
	wr8(t, off + 0, GAS_SYSTEM_IO);
	wr8(t, off + 1, 8);		/* bit width */
	wr8(t, off + 2, 0);		/* bit offset */
	wr8(t, off + 3, GAS_ACCESS_BYTE);
	wr64(t, off + 4, port);
}

/*
 * The AML encoder: a cursor into the DSDT body.  A package's length
 * is not known until its body is written, so a package opens with
 * two bytes reserved and closes by writing the length back into
 * them.  PkgLength (20.2.4) counts itself: one byte carries up to 63,
 * and a package that small is slid down to use one, as iasl would
 * encode it; two bytes carry up to 4095, more than these tables will
 * ever need.
 */
struct aml {
	uint8_t	*p;
	size_t	 n;
	size_t	 cap;		/* p[0..cap) is writable */
	int	 overflow;	/* a write would have passed cap */
};

static void
put(struct aml *a, uint8_t b)
{
	if (a->n >= a->cap) {
		a->overflow = 1;
		return;
	}
	a->p[a->n++] = b;
}

static void
put_bytes(struct aml *a, const void *b, size_t n)
{
	if (n > a->cap - a->n) {
		a->overflow = 1;
		return;
	}
	memcpy(a->p + a->n, b, n);
	a->n += n;
}

/* Reserve the PkgLength; returns where it goes. */
static size_t
open_pkg(struct aml *a)
{
	size_t	at = a->n;

	if (a->cap - a->n < 2) {
		a->overflow = 1;
		return (at);
	}
	a->n += 2;
	return (at);
}

/* The package is complete: its length, PkgLength bytes included. */
static void
close_pkg(struct aml *a, size_t at)
{
	size_t	body, total;

	/*
	 * Past the buffer, open_pkg reserved nothing and the cursor is
	 * no longer a length: patch nothing, and say so.
	 */
	if (a->overflow || a->n < at + 2) {
		a->overflow = 1;
		return;
	}
	body = a->n - at - 2;
	if (body + 1 < 64) {
		memmove(a->p + at + 1, a->p + at + 2, body);
		a->p[at] = (uint8_t)(body + 1);
		a->n--;
		return;
	}
	total = body + 2;
	a->p[at] = (uint8_t)(0x40 | (total & 0x0f));
	a->p[at + 1] = (uint8_t)(total >> 4);
}

/* Name(_XXX, "string"), Name(_XXX, byte), Name(_XXX, dword). */
static void
name_string(struct aml *a, const char *name, const char *s)
{
	put(a, AML_NAME);
	put_bytes(a, name, 4);
	put(a, AML_STRING);
	put_bytes(a, s, strlen(s) + 1);
}

static void
name_byte(struct aml *a, const char *name, uint8_t v)
{
	put(a, AML_NAME);
	put_bytes(a, name, 4);
	put(a, AML_BYTE);
	put(a, v);
}

static void
name_dword(struct aml *a, const char *name, uint32_t v)
{
	put(a, AML_NAME);
	put_bytes(a, name, 4);
	put(a, AML_DWORD);
	put_bytes(a, &v, sizeof(v));
}

/* Name(_CRS, ResourceTemplate() { the bytes }). */
static void
name_crs(struct aml *a, const uint8_t *res, uint8_t len)
{
	size_t	pkg;

	put(a, AML_NAME);
	put_bytes(a, "_CRS", 4);
	put(a, AML_BUFFER);
	pkg = open_pkg(a);
	put(a, AML_BYTE);
	put(a, len);
	put_bytes(a, res, len);
	close_pkg(a, pkg);
}

/* Memory32Fixed: tag, length 9, read-write, base, size. */
static void
mem32fixed(uint8_t *res, uint32_t base, uint32_t size)
{
	res[0] = RES_MEM32FIXED;
	res[1] = 9;
	res[2] = 0;
	res[3] = 1;
	memcpy(res + 4, &base, 4);
	memcpy(res + 8, &size, 4);
}

/*
 * A Word, DWord or QWord address space, w bytes a field: tag, length,
 * the type and its flags, then granularity, min, max, translation and
 * length.  A range the bridge passes on, min and max fixed, granularity
 * and translation 0.  Returns the bytes written, ADDR_LEN(w).
 */
static size_t
addr_space(uint8_t *res, uint8_t tag, size_t w, uint8_t type,
    uint8_t flags, uint64_t base, uint64_t size)
{
	uint64_t	f[5];
	size_t		i;

	res[0] = tag;
	wr16(res, 1, (uint16_t)(ADDR_LEN(w) - 3));
	res[3] = type;
	res[4] = ADDR_PRODUCER;
	res[5] = flags;
	f[0] = 0;
	f[1] = base;
	f[2] = base + size - 1;
	f[3] = 0;
	f[4] = size;
	for (i = 0; i < 5; i++)
		memcpy(res + 6 + i * w, &f[i], w);	/* the low w bytes */
	return (ADDR_LEN(w));
}

/*
 * One virtio-mmio device: Device(VRnn) { Name(_HID, "LNRO0005")
 * Name(_UID, n) Name(_CRS, ResourceTemplate() { Memory32Fixed(RW,
 * base, size) Interrupt(ResourceConsumer, Level, ActiveHigh, Exclusive)
 * {irq} }) }.
 */
static void
device(struct aml *a, uint8_t uid, uint32_t base, uint32_t size, uint32_t irq)
{
	uint8_t	res[MEM32FIXED_LEN + 9 + 2], seg[4];
	size_t	pkg;

	put(a, AML_EXT);
	put(a, AML_DEVICE);
	pkg = open_pkg(a);
	seg[0] = 'V';
	seg[1] = 'R';
	seg[2] = (uint8_t)('0' + uid / 10);
	seg[3] = (uint8_t)('0' + uid % 10);
	put_bytes(a, seg, 4);
	name_string(a, "_HID", "LNRO0005");
	name_byte(a, "_UID", uid);

	mem32fixed(res, base, size);
	/* Extended interrupt: tag, length 6, flags, one line, the line. */
	res[12] = RES_EXTIRQ;
	res[13] = 6;
	res[14] = 0;
	res[15] = EXTIRQ_CONSUMER;
	res[16] = 1;
	memcpy(res + 17, &irq, 4);
	res[21] = RES_END;
	res[22] = 0;
	name_crs(a, res, sizeof(res));
	close_pkg(a, pkg);
}

/*
 * The serial port: Device(COM1) { Name(_HID, EisaId("PNP0501"))
 * Name(_UID, 1) Name(_CRS, ResourceTemplate() { IO(Decode16, 0x3f8,
 * 0x3f8, 8, 8) IRQNoFlags() {4} }) }.  The line is GSI 4, an edge
 * through the IOAPIC, which is the pulse the emulation sends.
 */
static void
com1(struct aml *a)
{
	uint8_t		res[8 + 3 + 2];
	uint16_t	port = COM1_PORT, mask = 1U << COM1_IRQ;
	size_t		pkg;

	put(a, AML_EXT);
	put(a, AML_DEVICE);
	pkg = open_pkg(a);
	put_bytes(a, "COM1", 4);
	name_dword(a, "_HID", PNP0501);
	name_byte(a, "_UID", 1);

	res[0] = RES_IO;
	res[1] = 1;			/* 16-bit decode */
	memcpy(res + 2, &port, 2);	/* min */
	memcpy(res + 4, &port, 2);	/* max */
	res[6] = 1;			/* alignment */
	res[7] = COM1_PORTS;
	res[8] = RES_IRQ;
	memcpy(res + 9, &mask, 2);
	res[11] = RES_END;
	res[12] = 0;
	name_crs(a, res, sizeof(res));
	close_pkg(a, pkg);
}

/*
 * Name(\_S5_, Package() { 5, 0, 0, 0 }): the sleep type for soft
 * off, and the three the kernel ignores.
 */
static void
s5(struct aml *a)
{
	size_t	pkg;

	put(a, AML_NAME);
	put(a, AML_ROOT);
	put_bytes(a, "_S5_", 4);
	put(a, AML_PACKAGE);
	pkg = open_pkg(a);
	put(a, 4);			/* elements */
	put(a, AML_BYTE);
	put(a, S5_TYPE);
	put(a, AML_ZERO);
	put(a, AML_ZERO);
	put(a, AML_ZERO);
	close_pkg(a, pkg);
}

/*
 * An integer as iasl writes one: Zero, One, a byte or a dword (20.2.3).
 */
static void
integer(struct aml *a, uint32_t v)
{
	if (v == 0)
		put(a, AML_ZERO);
	else if (v == 1)
		put(a, AML_ONE);
	else if (v <= UINT8_MAX) {
		put(a, AML_BYTE);
		put(a, (uint8_t)v);
	} else {
		put(a, AML_DWORD);
		put_bytes(a, &v, sizeof(v));
	}
}

/*
 * Name(_PRT, Package() { Package() { slot << 16 | 0xffff, pin, 0, gsi },
 * ... }): each INTx line straight to its GSI, no link device, which
 * Linux takes as level-triggered and active-low (drivers/acpi/pci_irq.c).
 */
static void
prt_name(struct aml *a, const struct acpi_prt *prt, int nprt)
{
	size_t	pkg, ent;
	int	i;

	put(a, AML_NAME);
	put_bytes(a, "_PRT", 4);
	put(a, AML_PACKAGE);
	pkg = open_pkg(a);
	put(a, (uint8_t)nprt);
	for (i = 0; i < nprt; i++) {
		put(a, AML_PACKAGE);
		ent = open_pkg(a);
		put(a, 4);
		integer(a, (uint32_t)prt[i].slot << 16 | 0xffff);
		integer(a, prt[i].pin);
		integer(a, 0);
		integer(a, prt[i].gsi);
		close_pkg(a, ent);
	}
	close_pkg(a, pkg);
}

/*
 * The root bridge: Device(PCI0) { Name(_HID, EisaId("PNP0A08"))
 * Name(_CID, EisaId("PNP0A03")) Name(_UID, 0) Name(_SEG, 0)
 * Name(_BBN, 0) Name(_CRS, ResourceTemplate() { WordBusNumber(bus 0
 * to 0) DWordMemory(the 32-bit window, non-cacheable)
 * QWordMemory(the 64-bit window, prefetchable) }) }, each range one
 * the bridge produces, and with INTx lines their Name(_PRT).  No 64-bit
 * window when mem64_end is 0.  No I/O range: no function has a port BAR.
 */
static void
pci0(struct aml *a, uint64_t mem64_end, const struct acpi_prt *prt,
    int nprt)
{
	uint8_t	res[ADDR_LEN(2) + ADDR_LEN(4) + ADDR_LEN(8) + 2];
	size_t	pkg, n;

	_Static_assert(sizeof(res) <= UINT8_MAX,
	    "the bridge's _CRS outgrows its length byte");

	put(a, AML_EXT);
	put(a, AML_DEVICE);
	pkg = open_pkg(a);
	put_bytes(a, "PCI0", 4);
	name_dword(a, "_HID", PNP0A08);
	name_dword(a, "_CID", PNP0A03);
	name_byte(a, "_UID", 0);
	name_byte(a, "_SEG", 0);
	name_byte(a, "_BBN", 0);
	if (nprt > 0)
		prt_name(a, prt, nprt);

	n = addr_space(res, RES_WORD, 2, ADDR_BUS, 0, 0, 1);
	n += addr_space(res + n, RES_DWORD, 4, ADDR_MEM, ADDR_MEM_RW,
	    PCI_MEM32_BASE, PCI_MEM32_SIZE);
	if (mem64_end > PCI_MEM64_BASE)
		n += addr_space(res + n, RES_QWORD, 8, ADDR_MEM,
		    ADDR_MEM_RW | ADDR_MEM_PREF, PCI_MEM64_BASE,
		    mem64_end - PCI_MEM64_BASE);
	res[n++] = RES_END;
	res[n++] = 0;
	name_crs(a, res, (uint8_t)n);
	close_pkg(a, pkg);
}

/*
 * The ECAM as a motherboard resource: Device(MRES) { Name(_HID,
 * EisaId("PNP0C02")) Name(_CRS, ResourceTemplate() {
 * Memory32Fixed(RW, the ECAM's base, its size) }) }.
 */
static void
mres(struct aml *a)
{
	uint8_t	res[MEM32FIXED_LEN + 2];
	size_t	pkg;

	put(a, AML_EXT);
	put(a, AML_DEVICE);
	pkg = open_pkg(a);
	put_bytes(a, "MRES", 4);
	name_dword(a, "_HID", PNP0C02);
	mem32fixed(res, (uint32_t)PCI_ECAM_BASE, (uint32_t)PCI_ECAM_SIZE);
	res[MEM32FIXED_LEN] = RES_END;
	res[MEM32FIXED_LEN + 1] = 0;
	name_crs(a, res, sizeof(res));
	close_pkg(a, pkg);
}

/*
 * The DSDT body: \_S5_, then Scope(\_SB) { COM1, the devices, and with
 * the bus PCI0 and MRES }.
 */
static size_t
dsdt_body(uint8_t *p, size_t cap, unsigned devs, uint64_t mem64_end,
    const struct acpi_prt *prt, int nprt)
{
	struct aml	a;
	size_t		pkg;
	int		n;

	a.p = p;
	a.n = 0;
	a.cap = cap;
	a.overflow = 0;
	s5(&a);
	put(&a, AML_SCOPE);
	pkg = open_pkg(&a);
	put(&a, AML_ROOT);
	put_bytes(&a, "_SB_", 4);
	com1(&a);
	if (devs & ACPI_DEV_CONSOLE)
		device(&a, 0, (uint32_t)VCON_MMIO_BASE,
		    (uint32_t)VCON_MMIO_SIZE, VCON_IRQ);
	if (devs & ACPI_DEV_DISK)
		device(&a, 1, (uint32_t)VBLK_MMIO_BASE,
		    (uint32_t)VBLK_MMIO_SIZE, VBLK_IRQ);
	if (devs & ACPI_DEV_FS)
		device(&a, 2, (uint32_t)VFS_MMIO_BASE,
		    (uint32_t)VFS_MMIO_SIZE, VFS_IRQ);
	if (devs & ACPI_DEV_BALLOON)
		device(&a, 3, (uint32_t)VBAL_MMIO_BASE,
		    (uint32_t)VBAL_MMIO_SIZE, VBAL_IRQ);
	if (devs & ACPI_DEV_NET)
		device(&a, 4, (uint32_t)VNET_MMIO_BASE,
		    (uint32_t)VNET_MMIO_SIZE, VNET_IRQ);
	if (devs & ACPI_DEV_UPLINK)
		device(&a, 5, (uint32_t)VUPL_MMIO_BASE,
		    (uint32_t)VUPL_MMIO_SIZE, VUPL_IRQ);
	/* One GPU device, a client's; or the gfx VM's slots', VR06 on. */
	for (n = 0; n < ((devs & ACPI_DEV_GPU_SLOTS) ? VGPU_DEVS :
	    (devs & ACPI_DEV_GPU) ? 1 : 0); n++)
		device(&a, (uint8_t)(6 + n), (uint32_t)VGPU_N_MMIO(n),
		    (uint32_t)VGPU_MMIO_SIZE, (uint32_t)VGPU_N_IRQ(n));
	if (devs & ACPI_DEV_RODISK)
		device(&a, (uint8_t)(6 + VGPU_DEVS), (uint32_t)VBRO_MMIO_BASE,
		    (uint32_t)VBLK_MMIO_SIZE, (uint32_t)VBRO_IRQ);
	if (devs & ACPI_DEV_PCI) {
		pci0(&a, mem64_end, prt, nprt);
		mres(&a);
	}
	close_pkg(&a, pkg);
	/* Past the buffer means the device set outgrew the block. */
	if (a.overflow)
		return (0);
	return (a.n);
}

_Static_assert(OFF_MADT + MADT_LEN(VMM_NVCPU_MAX) <= OFF_DSDT,
    "a MADT of every vcpu runs into the DSDT");

size_t
acpi_build(uint8_t *buf, size_t len, uint64_t base, unsigned devs, int nvcpu,
    uint64_t mem64_end, const struct acpi_prt *prt, int nprt)
{
	uint8_t	*t, *e;
	size_t	 aml, dsdt_len;
	int	 i, nx;

	if (len < BLOCK_MAX || nvcpu < 1 || nvcpu > VMM_NVCPU_MAX ||
	    nprt < 0 || nprt > ACPI_PRT_MAX)
		return (0);
	memset(buf, 0, BLOCK_MAX);

	/* DSDT first: its length feeds nothing, but its address does. */
	t = buf + OFF_DSDT;
	aml = dsdt_body(t + HDR_LEN, BLOCK_MAX - OFF_DSDT - HDR_LEN, devs,
	    mem64_end, prt, nprt);
	if (aml == 0)
		return (0);
	dsdt_len = HDR_LEN + aml;
	header(t, "DSDT", (uint32_t)dsdt_len, 2);
	checksum(t, dsdt_len, HDR_CHECKSUM);

	/*
	 * FADT: hardware-reduced, no CMOS RTC and no VGA to probe, the
	 * DSDT named both ways, the sleep registers the guest writes to
	 * power itself off, and the reset register it writes to reboot.
	 */
	t = buf + OFF_FADT;
	header(t, "FACP", FADT_LEN, FADT_REV);
	wr32(t, FADT_DSDT, (uint32_t)(base + OFF_DSDT));
	wr16(t, FADT_BOOT_ARCH, BOOT_ARCH_NO_VGA | BOOT_ARCH_NO_CMOS_RTC);
	wr32(t, FADT_FLAGS, HW_REDUCED_ACPI | RESET_REG_SUP);
	gas_io(t, FADT_RESET_REG, ACPI_RESET_PORT);
	wr8(t, FADT_RESET_VALUE, ACPI_RESET_VALUE);
	wr8(t, FADT_MINOR, 0);
	wr64(t, FADT_XDSDT, base + OFF_DSDT);
	gas_io(t, FADT_SLEEP_CTL, ACPI_SLEEP_CTL_PORT);
	gas_io(t, FADT_SLEEP_STS, ACPI_SLEEP_STS_PORT);
	checksum(t, FADT_LEN, HDR_CHECKSUM);

	/*
	 * MADT: a local APIC for each vcpu, enabled, processor and APIC id
	 * the vcpu id (the in-kernel LAPIC's), and the IOAPIC at GSI 0.
	 */
	t = buf + OFF_MADT;
	header(t, "APIC", MADT_LEN(nvcpu), MADT_REV);
	wr32(t, MADT_LAPIC_ADDR, LAPIC_ADDR);
	wr32(t, MADT_FLAGS, MADT_PCAT_COMPAT);
	for (i = 0; i < nvcpu; i++) {
		e = t + MADT_ENTRIES + i * MADT_LAPIC_LEN;
		wr8(e, 0, MADT_TYPE_LAPIC);
		wr8(e, 1, MADT_LAPIC_LEN);
		wr8(e, 2, (uint8_t)i);		/* ACPI processor id */
		wr8(e, 3, (uint8_t)i);		/* APIC id */
		wr32(e, 4, LAPIC_ENABLED);
	}
	e = t + MADT_ENTRIES + nvcpu * MADT_LAPIC_LEN;
	wr8(e, 0, MADT_TYPE_IOAPIC);
	wr8(e, 1, MADT_IOAPIC_LEN);
	wr8(e, 2, 0);				/* IOAPIC id */
	wr8(e, 3, 0);
	wr32(e, 4, IOAPIC_ADDR);
	wr32(e, 8, 0);				/* GSI base */
	checksum(t, MADT_LEN(nvcpu), HDR_CHECKSUM);

	/*
	 * MCFG, with the bus: bus 0's ECAM, segment 0, buses 0 to 0.  The
	 * rest of the room is declared to no one.
	 */
	nx = 2;
	if (devs & ACPI_DEV_PCI) {
		t = buf + OFF_MCFG;
		header(t, "MCFG", MCFG_LEN, MCFG_REV);
		wr64(t, MCFG_ENTRY, PCI_ECAM_BASE);
		wr16(t, MCFG_ENTRY + 8, 0);		/* segment */
		wr8(t, MCFG_ENTRY + 10, 0);		/* first bus */
		wr8(t, MCFG_ENTRY + 11, 0);		/* last bus */
		checksum(t, MCFG_LEN, HDR_CHECKSUM);
		nx = 3;
	}

	/* XSDT: the FADT, the MADT and the MCFG. */
	t = buf + OFF_XSDT;
	header(t, "XSDT", (uint32_t)(HDR_LEN + nx * 8), 1);
	wr64(t, HDR_LEN, base + OFF_FADT);
	wr64(t, HDR_LEN + 8, base + OFF_MADT);
	if (nx == 3)
		wr64(t, HDR_LEN + 16, base + OFF_MCFG);
	checksum(t, HDR_LEN + nx * 8, HDR_CHECKSUM);

	/* RSDP, revision 2: the XSDT, two checksums. */
	t = buf + OFF_RSDP;
	memcpy(t, "RSD PTR ", 8);
	memcpy(t + RSDP_OEMID, "SWM   ", 6);
	wr8(t, RSDP_REVISION, 2);
	wr32(t, RSDP_RSDT, 0);
	wr32(t, RSDP_LENGTH, RSDP_LEN);
	wr64(t, RSDP_XSDT, base + OFF_XSDT);
	checksum(t, 20, RSDP_CHECKSUM);
	checksum(t, RSDP_LEN, RSDP_EXTSUM);

	return (OFF_DSDT + dsdt_len);
}
