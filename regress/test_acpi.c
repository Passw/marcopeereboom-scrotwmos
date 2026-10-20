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
 * test_acpi — the tables the VMM hands a guest, read back the way a
 * kernel reads them: signatures and lengths, every checksum, the
 * pointers RSDP -> XSDT -> FADT -> DSDT and XSDT -> MADT all landing
 * inside the block at their absolute addresses and always followed
 * rather than assumed, the hardware-reduced flag and the boot-arch
 * flags that keep a kernel from probing an RTC and a VGA that are not
 * there, the sleep registers a guest powers itself off through, the
 * vcpus (one, eight, the most) and the IOAPIC, and the DSDT's AML
 * compared byte for byte against an encoding worked out by hand from
 * the grammar, for none, one and two devices; and the PCI bus: the
 * MCFG the XSDT names third, the root bridge PCI0 with and without its
 * 64-bit window, the PNP0C02 resource for the ECAM, no _PRT and no
 * _OSC, every table in the block with every device and every vcpu.
 */

#include "vmm/acpi.h"
#include "vmm/vmm.h"

#include <stdio.h>
#include <string.h>

#define BASE	0xe0000ULL
#define LEN	0x1000

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

static uint16_t
rd16(const uint8_t *p, size_t off)
{
	uint16_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

static uint32_t
rd32(const uint8_t *p, size_t off)
{
	uint32_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

static uint64_t
rd64(const uint8_t *p, size_t off)
{
	uint64_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

/* A table's bytes sum to zero. */
static int
sums_to_zero(const uint8_t *t, size_t len)
{
	uint8_t	sum = 0;
	size_t	i;

	for (i = 0; i < len; i++)
		sum = (uint8_t)(sum + t[i]);
	return (sum == 0);
}

/* The table at an absolute address, or NULL when it is not in the block. */
static const uint8_t *
at(const uint8_t *buf, uint64_t addr)
{
	if (addr < BASE || addr >= BASE + LEN)
		return (NULL);
	return (buf + (addr - BASE));
}

/*
 * The chain a kernel follows: RSDP -> XSDT -> FADT -> X_DSDT.  NULL
 * when any link points outside the block; every test that reads a
 * table goes through here, so a broken pointer is a FAIL, never a
 * read past the end of the block.
 */
static const uint8_t *
chain(const uint8_t *buf, const uint8_t **fadtp, const uint8_t **madtp)
{
	const uint8_t	*xsdt, *fadt;

	xsdt = at(buf, rd64(buf, 24));
	if (xsdt == NULL)
		return (NULL);
	fadt = at(buf, rd64(xsdt, 36));
	if (fadtp != NULL)
		*fadtp = fadt;
	if (madtp != NULL)
		*madtp = at(buf, rd64(xsdt, 44));
	if (fadt == NULL)
		return (NULL);
	return (at(buf, rd64(fadt, 140)));
}

/*
 * Name(\_S5_, Package() { 5, 0, 0, 0 }): NameOp, RootChar, the
 * NameSeg, PackageOp, PkgLength 7 (itself + 6), four elements: a
 * ByteConst 5 and three ZeroOps.
 */
static const uint8_t s5_pkg[] = {
	0x08, 0x5c, '_', 'S', '5', '_', 0x12, 0x07, 0x04, 0x0a, 0x05,
	0x00, 0x00, 0x00,
};

/*
 * Device(VR00) { Name(_HID, "LNRO0005") Name(_UID, 0)
 *   Name(_CRS, ResourceTemplate() { Memory32Fixed(ReadWrite,
 *   0xd0000000, 0x1000) Interrupt(ResourceConsumer, Level,
 *   ActiveHigh, Exclusive) { 5 } }) }
 * encoded by hand: ExtOpPrefix DeviceOp, PkgLength 59 (1 + 4 + 54),
 * NameSeg, then the three Names.
 */
static const uint8_t console_dev[] = {
	0x5b, 0x82, 0x3b, 'V', 'R', '0', '0',
	0x08, '_', 'H', 'I', 'D', 0x0d, 'L', 'N', 'R', 'O', '0', '0', '0', '5',
	0x00,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x00,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x1a, 0x0a, 0x17,
	0x86, 0x09, 0x00, 0x01, 0x00, 0x00, 0x00, 0xd0, 0x00, 0x10, 0x00, 0x00,
	0x89, 0x06, 0x00, 0x01, 0x01, 0x05, 0x00, 0x00, 0x00,
	0x79, 0x00,
};

/*
 * Device(COM1) { Name(_HID, EisaId("PNP0501")) Name(_UID, 1)
 *   Name(_CRS, ResourceTemplate() { IO(Decode16, 0x3f8, 0x3f8, 8, 8)
 *   IRQNoFlags() {4} }) }
 * PkgLength 44 (1 + 4 + 39); the I/O descriptor is the small kind.
 */
static const uint8_t com1_dev[] = {
	0x5b, 0x82, 0x2c, 'C', 'O', 'M', '1',
	0x08, '_', 'H', 'I', 'D', 0x0c, 0x41, 0xd0, 0x05, 0x01,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x01,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x10, 0x0a, 0x0d,
	0x47, 0x01, 0xf8, 0x03, 0xf8, 0x03, 0x01, 0x08,
	0x22, 0x10, 0x00,
	0x79, 0x00,
};

/* The same for VR01 at 0xd0001000, line 6. */
static const uint8_t disk_dev[] = {
	0x5b, 0x82, 0x3b, 'V', 'R', '0', '1',
	0x08, '_', 'H', 'I', 'D', 0x0d, 'L', 'N', 'R', 'O', '0', '0', '0', '5',
	0x00,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x01,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x1a, 0x0a, 0x17,
	0x86, 0x09, 0x00, 0x01, 0x00, 0x10, 0x00, 0xd0, 0x00, 0x10, 0x00, 0x00,
	0x89, 0x06, 0x00, 0x01, 0x01, 0x06, 0x00, 0x00, 0x00,
	0x79, 0x00,
};
/* uid 2, the window at 0xd0002000, irq 7 — the virtio-fs share. */
static const uint8_t share_dev[] = {
	0x5b, 0x82, 0x3b, 'V', 'R', '0', '2',
	0x08, '_', 'H', 'I', 'D', 0x0d, 'L', 'N', 'R', 'O', '0', '0', '0', '5',
	0x00,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x02,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x1a, 0x0a, 0x17,
	0x86, 0x09, 0x00, 0x01, 0x00, 0x20, 0x00, 0xd0, 0x00, 0x10, 0x00, 0x00,
	0x89, 0x06, 0x00, 0x01, 0x01, 0x07, 0x00, 0x00, 0x00,
	0x79, 0x00,
};

/* uid 3, the window at 0xd0003000, irq 8 — the memory balloon. */
static const uint8_t balloon_dev[] = {
	0x5b, 0x82, 0x3b, 'V', 'R', '0', '3',
	0x08, '_', 'H', 'I', 'D', 0x0d, 'L', 'N', 'R', 'O', '0', '0', '0', '5',
	0x00,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x03,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x1a, 0x0a, 0x17,
	0x86, 0x09, 0x00, 0x01, 0x00, 0x30, 0x00, 0xd0, 0x00, 0x10, 0x00, 0x00,
	0x89, 0x06, 0x00, 0x01, 0x01, 0x08, 0x00, 0x00, 0x00,
	0x79, 0x00,
};

/* The net device: uid 4, window 0xd0004000, irq 9. */
static const uint8_t net_dev[] = {
	0x5b, 0x82, 0x3b, 'V', 'R', '0', '4',
	0x08, '_', 'H', 'I', 'D', 0x0d, 'L', 'N', 'R', 'O', '0', '0', '0', '5',
	0x00,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x04,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x1a, 0x0a, 0x17,
	0x86, 0x09, 0x00, 0x01, 0x00, 0x40, 0x00, 0xd0, 0x00, 0x10, 0x00, 0x00,
	0x89, 0x06, 0x00, 0x01, 0x01, 0x09, 0x00, 0x00, 0x00,
	0x79, 0x00,
};

/*
 * Device(PCI0) { Name(_HID, EisaId("PNP0A08")) Name(_CID,
 *   EisaId("PNP0A03")) Name(_UID, 0) Name(_SEG, 0) Name(_BBN, 0)
 *   Name(_CRS, ResourceTemplate() {
 *   WordBusNumber(ResourceProducer, MinFixed, MaxFixed, PosDecode,
 *   0, 0, 0, 0, 1)
 *   DWordMemory(ResourceProducer, PosDecode, MinFixed, MaxFixed,
 *   NonCacheable, ReadWrite, 0, 0xe1000000, 0xfebfffff, 0, 0x1dc00000)
 *   QWordMemory(ResourceProducer, PosDecode, MinFixed, MaxFixed,
 *   Prefetchable, ReadWrite, 0, 64 GiB, 512 GiB - 1, 0, 448 GiB) }) }
 * PkgLength 147 (2 + 4 + 141), encoded 0x43 0x09; the buffer's 94
 * (2 + BufferSize 90 + 2), 0x4e 0x05.
 */
static const uint8_t pci0_dev[] = {
	0x5b, 0x82, 0x43, 0x09, 'P', 'C', 'I', '0',
	0x08, '_', 'H', 'I', 'D', 0x0c, 0x41, 0xd0, 0x0a, 0x08,
	0x08, '_', 'C', 'I', 'D', 0x0c, 0x41, 0xd0, 0x0a, 0x03,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x00,
	0x08, '_', 'S', 'E', 'G', 0x0a, 0x00,
	0x08, '_', 'B', 'B', 'N', 0x0a, 0x00,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x4e, 0x05, 0x0a, 0x5a,
	0x88, 0x0d, 0x00, 0x02, 0x0c, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
	0x87, 0x17, 0x00, 0x00, 0x0c, 0x01,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe1,
	0xff, 0xff, 0xbf, 0xfe, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xc0, 0x1d,
	0x8a, 0x2b, 0x00, 0x00, 0x0c, 0x07,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
	0xff, 0xff, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00,
	0x79, 0x00,
};

/*
 * The same with no 64-bit window, a guest width of 36 bits: PkgLength
 * 100, 0x44 0x06; the buffer's 47 (1 + 2 + BufferSize 44), one byte.
 */
static const uint8_t pci0_dev32[] = {
	0x5b, 0x82, 0x44, 0x06, 'P', 'C', 'I', '0',
	0x08, '_', 'H', 'I', 'D', 0x0c, 0x41, 0xd0, 0x0a, 0x08,
	0x08, '_', 'C', 'I', 'D', 0x0c, 0x41, 0xd0, 0x0a, 0x03,
	0x08, '_', 'U', 'I', 'D', 0x0a, 0x00,
	0x08, '_', 'S', 'E', 'G', 0x0a, 0x00,
	0x08, '_', 'B', 'B', 'N', 0x0a, 0x00,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x2f, 0x0a, 0x2c,
	0x88, 0x0d, 0x00, 0x02, 0x0c, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
	0x87, 0x17, 0x00, 0x00, 0x0c, 0x01,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe1,
	0xff, 0xff, 0xbf, 0xfe, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xc0, 0x1d,
	0x79, 0x00,
};

/*
 * Device(MRES) { Name(_HID, EisaId("PNP0C02")) Name(_CRS,
 *   ResourceTemplate() { Memory32Fixed(ReadWrite, 0xe0000000,
 *   0x100000) }) }: PkgLength 38 (1 + 4 + 33).
 */
static const uint8_t mres_dev[] = {
	0x5b, 0x82, 0x26, 'M', 'R', 'E', 'S',
	0x08, '_', 'H', 'I', 'D', 0x0c, 0x41, 0xd0, 0x0c, 0x02,
	0x08, '_', 'C', 'R', 'S', 0x11, 0x11, 0x0a, 0x0e,
	0x86, 0x09, 0x00, 0x01, 0x00, 0x00, 0x00, 0xe0, 0x00, 0x00, 0x10, 0x00,
	0x79, 0x00,
};

/* Where the bytes first are in the AML, or NULL. */
static const uint8_t *
find(const uint8_t *aml, size_t len, const void *b, size_t n)
{
	size_t	i;

	for (i = 0; i + n <= len; i++)
		if (memcmp(aml + i, b, n) == 0)
			return (aml + i);
	return (NULL);
}

/* A generic address: byte-wide, in I/O port space, at the port. */
static int
gas_is_port(const uint8_t *fadt, size_t off, uint16_t port)
{
	return (fadt[off] == 1 && fadt[off + 1] == 8 && fadt[off + 2] == 0 &&
	    fadt[off + 3] == 1 && rd64(fadt, off + 4) == port);
}

int
main(void)
{
	static uint8_t	buf[LEN];
	const uint8_t	*rsdp, *xsdt, *fadt, *madt, *dsdt, *aml;
	size_t		 used, aml_len, scope;

	fprintf(stderr, "--- test_acpi ---\n");

	CHECK(acpi_build(buf, LEN - 1, BASE, ACPI_DEV_CONSOLE, 1, 0, NULL,
	    0) == 0,
	    "a block under the 4K the tables are laid out in is refused");

	used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE | ACPI_DEV_DISK, 1,
	    0, NULL, 0);
	CHECK(used > 0 && used <= LEN, "both devices fit in the block");

	rsdp = buf;
	CHECK(memcmp(rsdp, "RSD PTR ", 8) == 0 && rsdp[15] == 2 &&
	    rd32(rsdp, 20) == 36,
	    "RSDP: signature, revision 2, length 36");
	CHECK(sums_to_zero(rsdp, 20) && sums_to_zero(rsdp, 36),
	    "RSDP: both checksums");

	xsdt = at(buf, rd64(rsdp, 24));
	CHECK(xsdt != NULL && memcmp(xsdt, "XSDT", 4) == 0 &&
	    rd32(xsdt, 4) == 36 + 16 && sums_to_zero(xsdt, rd32(xsdt, 4)),
	    "XSDT: in the block, two entries, checksum");
	dsdt = chain(buf, &fadt, &madt);
	CHECK(fadt != NULL && madt != NULL && dsdt != NULL,
	    "the chain RSDP -> XSDT -> FADT -> DSDT, and the MADT, all land");
	if (fadt == NULL || madt == NULL || dsdt == NULL) {
		fprintf(stderr, "--- %d/%d passed ---\n", tests - failures,
		    tests);
		return (1);
	}

	CHECK(memcmp(fadt, "FACP", 4) == 0 && rd32(fadt, 4) == 276 &&
	    fadt[8] == 6 && sums_to_zero(fadt, 276),
	    "FADT: revision 6, 276 bytes, checksum");
	CHECK((rd32(fadt, 112) & (1U << 20)) != 0,
	    "FADT: hardware-reduced, no PM registers to emulate");
	CHECK(rd16(fadt, 109) == ((1U << 2) | (1U << 5)),
	    "FADT: boot arch says no VGA and no CMOS RTC, nothing to poll");
	CHECK(gas_is_port(fadt, 244, ACPI_SLEEP_CTL_PORT) &&
	    gas_is_port(fadt, 256, ACPI_SLEEP_STS_PORT),
	    "FADT: the sleep control and status registers are the VMM's ports");
	CHECK((rd32(fadt, 112) & (1U << 10)) != 0,
	    "FADT: RESET_REG_SUP, so a kernel reboots through the register");
	CHECK(gas_is_port(fadt, 116, ACPI_RESET_PORT) &&
	    fadt[128] == ACPI_RESET_VALUE,
	    "FADT: the reset register is the VMM's port, with its value");
	CHECK(rd32(fadt, 40) == (uint32_t)rd64(fadt, 140),
	    "FADT: X_DSDT and DSDT name the same table");

	CHECK(memcmp(madt, "APIC", 4) == 0 &&
	    rd32(madt, 4) == 36 + 8 + 8 + 12 &&
	    sums_to_zero(madt, rd32(madt, 4)),
	    "MADT: in the block, one LAPIC and one IOAPIC entry, checksum");
	CHECK(rd32(madt, 36) == 0xfee00000U && (rd32(madt, 40) & 1) != 0,
	    "MADT: the local APIC address, the 8259s present");
	CHECK(madt[44] == 0 && madt[45] == 8 && madt[46] == 0 &&
	    madt[47] == 0 && rd32(madt, 48) == 1,
	    "MADT: processor 0, APIC id 0, enabled");
	CHECK(madt[52] == 1 && madt[53] == 12 &&
	    rd32(madt, 56) == 0xfec00000U && rd32(madt, 60) == 0,
	    "MADT: IOAPIC 0 at its address, GSI base 0");

	CHECK(memcmp(dsdt, "DSDT", 4) == 0 && dsdt[8] == 2 &&
	    sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: revision 2, checksum");
	aml = dsdt + 36;
	aml_len = rd32(dsdt, 4) - 36;
	CHECK(aml_len > sizeof(s5_pkg) &&
	    memcmp(aml, s5_pkg, sizeof(s5_pkg)) == 0,
	    "DSDT: \\_S5_ first, the soft-off sleep type, byte for byte");
	/*
	 * Then ScopeOp with PkgLength 175 = its two bytes + \_SB_ + COM1
	 * + two devices, encoded 0x4f 0x0a.
	 */
	scope = sizeof(s5_pkg);
	CHECK(aml_len == scope + 1 + 2 + 5 + sizeof(com1_dev) +
	    sizeof(console_dev) + sizeof(disk_dev) &&
	    aml[scope] == 0x10 && aml[scope + 1] == 0x4f &&
	    aml[scope + 2] == 0x0a &&
	    memcmp(aml + scope + 3, "\\_SB_", 5) == 0,
	    "DSDT: Scope(\\_SB) with a two-byte PkgLength of 175");
	aml += scope + 8;
	CHECK(memcmp(aml, com1_dev, sizeof(com1_dev)) == 0,
	    "DSDT: the serial port, byte for byte");
	CHECK(memcmp(aml + sizeof(com1_dev), console_dev,
	    sizeof(console_dev)) == 0,
	    "DSDT: the console device, byte for byte");
	CHECK(memcmp(aml + sizeof(com1_dev) + sizeof(console_dev), disk_dev,
	    sizeof(disk_dev)) == 0, "DSDT: the disk device, byte for byte");

	/* CONSOLE, DISK and the share: the third device joins the body. */
	used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE | ACPI_DEV_DISK |
	    ACPI_DEV_FS, 1, 0, NULL, 0);
	dsdt = chain(buf, NULL, NULL);
	CHECK(used > 0 && dsdt != NULL, "three devices: built, the chain lands");
	if (dsdt == NULL) {
		fprintf(stderr, "--- %d/%d passed ---\n", tests - failures,
		    tests);
		return (1);
	}
	aml = dsdt + 36;
	aml_len = rd32(dsdt, 4) - 36;
	/* ScopeOp PkgLength 236 = 175 + the share device, encoded 0x4c 0x0e. */
	CHECK(aml_len == scope + 1 + 2 + 5 + sizeof(com1_dev) +
	    sizeof(console_dev) + sizeof(disk_dev) + sizeof(share_dev) &&
	    aml[scope] == 0x10 && aml[scope + 1] == 0x4c &&
	    aml[scope + 2] == 0x0e,
	    "DSDT: Scope(\\_SB) with a two-byte PkgLength of 236");
	aml += scope + 8;
	CHECK(memcmp(aml + sizeof(com1_dev) + sizeof(console_dev) +
	    sizeof(disk_dev), share_dev, sizeof(share_dev)) == 0 &&
	    sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: the share device, byte for byte, checksum");

	/* CONSOLE, DISK, the share and the balloon: the fourth device. */
	used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE | ACPI_DEV_DISK |
	    ACPI_DEV_FS | ACPI_DEV_BALLOON, 1, 0, NULL, 0);
	dsdt = chain(buf, NULL, NULL);
	CHECK(used > 0 && dsdt != NULL, "four devices: built, the chain lands");
	if (dsdt == NULL) {
		fprintf(stderr, "--- %d/%d passed ---\n", tests - failures,
		    tests);
		return (1);
	}
	aml = dsdt + 36;
	aml_len = rd32(dsdt, 4) - 36;
	/* ScopeOp PkgLength 297 = 236 + the balloon device, encoded 0x49 0x12. */
	CHECK(aml_len == scope + 1 + 2 + 5 + sizeof(com1_dev) +
	    sizeof(console_dev) + sizeof(disk_dev) + sizeof(share_dev) +
	    sizeof(balloon_dev) &&
	    aml[scope] == 0x10 && aml[scope + 1] == 0x49 &&
	    aml[scope + 2] == 0x12,
	    "DSDT: Scope(\\_SB) with a two-byte PkgLength of 297");
	aml += scope + 8;
	CHECK(memcmp(aml + sizeof(com1_dev) + sizeof(console_dev) +
	    sizeof(disk_dev) + sizeof(share_dev), balloon_dev,
	    sizeof(balloon_dev)) == 0 && sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: the balloon device, byte for byte, checksum");

	/* CONSOLE, DISK, share, balloon and net: the fifth device joins. */
	used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE | ACPI_DEV_DISK |
	    ACPI_DEV_FS | ACPI_DEV_BALLOON | ACPI_DEV_NET, 1, 0, NULL, 0);
	dsdt = chain(buf, NULL, NULL);
	CHECK(used > 0 && dsdt != NULL, "five devices: built, the chain lands");
	if (dsdt == NULL) {
		fprintf(stderr, "--- %d/%d passed ---\n", tests - failures,
		    tests);
		return (1);
	}
	aml = dsdt + 36;
	aml_len = rd32(dsdt, 4) - 36;
	/* ScopeOp PkgLength 358 = 297 + the net device, encoded 0x46 0x16. */
	CHECK(aml_len == scope + 1 + 2 + 5 + sizeof(com1_dev) +
	    sizeof(console_dev) + sizeof(disk_dev) + sizeof(share_dev) +
	    sizeof(balloon_dev) + sizeof(net_dev) &&
	    aml[scope] == 0x10 && aml[scope + 1] == 0x46 &&
	    aml[scope + 2] == 0x16,
	    "DSDT: Scope(\\_SB) with a two-byte PkgLength of 358");
	aml += scope + 8;
	CHECK(memcmp(aml + sizeof(com1_dev) + sizeof(console_dev) +
	    sizeof(disk_dev) + sizeof(share_dev) + sizeof(balloon_dev), net_dev,
	    sizeof(net_dev)) == 0 && sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: the net device, byte for byte, checksum");

	used = acpi_build(buf, LEN, BASE, ACPI_DEV_DISK, 1, 0, NULL, 0);
	dsdt = chain(buf, NULL, NULL);
	CHECK(used > 0 && dsdt != NULL, "one device: built, the chain lands");
	if (dsdt == NULL) {
		fprintf(stderr, "--- %d/%d passed ---\n", tests - failures,
		    tests);
		return (1);
	}
	aml = dsdt + 36 + scope;
	aml_len = rd32(dsdt, 4) - 36 - scope;
	/* COM1 and one device: a 112-byte body, PkgLength 114. */
	CHECK(aml_len == 1 + 2 + 5 + sizeof(com1_dev) + sizeof(disk_dev) &&
	    aml[0] == 0x10 && aml[1] == 0x42 && aml[2] == 0x07 &&
	    memcmp(aml + 8 + sizeof(com1_dev), disk_dev,
	    sizeof(disk_dev)) == 0 && sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: one device, a two-byte PkgLength of 114, checksum");

	used = acpi_build(buf, LEN, BASE, 0, 1, 0, NULL, 0);
	dsdt = chain(buf, NULL, NULL);
	CHECK(used > 0 && dsdt != NULL, "no device: built, the chain lands");
	if (dsdt == NULL) {
		fprintf(stderr, "--- %d/%d passed ---\n", tests - failures,
		    tests);
		return (1);
	}
	aml = dsdt + 36 + scope;
	/* COM1 alone: a 51-byte body, one PkgLength byte, 52. */
	CHECK(rd32(dsdt, 4) == 36 + scope + 1 + 1 + 5 + sizeof(com1_dev) &&
	    aml[1] == 0x34 &&
	    memcmp(aml + 7, com1_dev, sizeof(com1_dev)) == 0 &&
	    sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: no virtio devices, the serial port alone, still valid");

	/*
	 * A MADT for every vcpu: n LAPICs, processor and APIC id the vcpu
	 * id, then the IOAPIC, at 1, 8 and VMM_NVCPU_MAX -- and the DSDT
	 * after it still whole.  None and one too many are refused.
	 */
	{
		static const int	ns[] = { 1, 8, VMM_NVCPU_MAX };
		size_t			k;
		int			n, i, ok;

		for (k = 0; k < sizeof(ns) / sizeof(ns[0]); k++) {
			n = ns[k];
			used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE |
			    ACPI_DEV_DISK, n, 0, NULL, 0);
			dsdt = chain(buf, &fadt, &madt);
			ok = used > 0 && dsdt != NULL && madt != NULL &&
			    memcmp(madt, "APIC", 4) == 0 &&
			    rd32(madt, 4) == (uint32_t)(36 + 8 + n * 8 + 12) &&
			    sums_to_zero(madt, rd32(madt, 4)) &&
			    sums_to_zero(dsdt, rd32(dsdt, 4)) &&
			    madt + rd32(madt, 4) <= dsdt;
			for (i = 0; ok && i < n; i++)
				ok = madt[44 + i * 8] == 0 &&
				    madt[45 + i * 8] == 8 &&
				    madt[46 + i * 8] == i &&
				    madt[47 + i * 8] == i &&
				    rd32(madt, 48 + i * 8) == 1;
			ok = ok && madt[44 + n * 8] == 1 &&
			    madt[45 + n * 8] == 12 &&
			    rd32(madt, 48 + n * 8) == 0xfec00000U;
			fprintf(stderr, "  %d vcpus:\n", n);
			CHECK(ok, "MADT: a LAPIC for each vcpu, then the "
			    "IOAPIC, the DSDT after it whole");
		}
		CHECK(acpi_build(buf, LEN, BASE, 0, 0, 0, NULL, 0) == 0 &&
		    acpi_build(buf, LEN, BASE, 0, VMM_NVCPU_MAX + 1, 0, NULL,
		    0) == 0,
		    "MADT: no vcpu, and one past the most, refused");
	}

	/*
	 * The PCI bus: the XSDT names a third table, the MCFG, with bus
	 * 0's ECAM; the DSDT ends its scope with PCI0 and MRES, byte for
	 * byte; no _PRT, no _OSC.
	 */
	{
		const uint8_t	*mcfg, *pci0;

		used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE |
		    ACPI_DEV_DISK | ACPI_DEV_PCI, 1, PCI_MEM64_END, NULL, 0);
		xsdt = at(buf, rd64(buf, 24));
		dsdt = chain(buf, &fadt, &madt);
		CHECK(used > 0 && xsdt != NULL && dsdt != NULL &&
		    madt != NULL && rd32(xsdt, 4) == 36 + 24 &&
		    sums_to_zero(xsdt, rd32(xsdt, 4)),
		    "PCI: the XSDT names three tables, checksum");
		if (xsdt == NULL || dsdt == NULL || madt == NULL) {
			fprintf(stderr, "--- %d/%d passed ---\n",
			    tests - failures, tests);
			return (1);
		}
		mcfg = at(buf, rd64(xsdt, 52));
		CHECK(mcfg != NULL && memcmp(mcfg, "MCFG", 4) == 0 &&
		    rd32(mcfg, 4) == 60 && mcfg[8] == 1 &&
		    sums_to_zero(mcfg, 60) &&
		    sums_to_zero(fadt, rd32(fadt, 4)) &&
		    sums_to_zero(madt, rd32(madt, 4)) &&
		    sums_to_zero(dsdt, rd32(dsdt, 4)),
		    "PCI: MCFG in the block, 60 bytes, revision 1; every "
		    "table's checksum zero");
		CHECK(mcfg != NULL && rd64(mcfg, 36) == 0 &&
		    rd64(mcfg, 44) == PCI_ECAM_BASE && rd16(mcfg, 52) == 0 &&
		    mcfg[54] == 0 && mcfg[55] == 0 && rd32(mcfg, 56) == 0,
		    "PCI: MCFG's one entry: the ECAM's base, segment 0, buses "
		    "0 to 0");
		CHECK(mcfg != NULL && mcfg + 60 <= madt &&
		    fadt + rd32(fadt, 4) <= mcfg,
		    "PCI: the MCFG sits between the FADT and the MADT");

		aml = dsdt + 36;
		aml_len = rd32(dsdt, 4) - 36;
		/*
		 * ScopeOp PkgLength 364 = 175 + PCI0 + MRES, 0x4c 0x16;
		 * PCI0 and MRES after the two devices.
		 */
		CHECK(aml_len == scope + 1 + 2 + 5 + sizeof(com1_dev) +
		    sizeof(console_dev) + sizeof(disk_dev) +
		    sizeof(pci0_dev) + sizeof(mres_dev) &&
		    aml[scope] == 0x10 && aml[scope + 1] == 0x4c &&
		    aml[scope + 2] == 0x16,
		    "PCI: Scope(\\_SB) with a two-byte PkgLength of 364");
		pci0 = aml + scope + 8 + sizeof(com1_dev) +
		    sizeof(console_dev) + sizeof(disk_dev);
		CHECK(memcmp(pci0, pci0_dev, sizeof(pci0_dev)) == 0,
		    "PCI: PCI0, PNP0A08 and PNP0A03, _UID _SEG _BBN 0, its "
		    "_CRS bus 0 and both windows, byte for byte");
		/*
		 * The _CRS's descriptors from byte 59: the Word's 16 bytes,
		 * the DWord's 26 (min at 10, length at 22), the QWord's
		 * (min at 14, max at 22, length at 38).
		 */
		CHECK(rd32(pci0, 59 + 16 + 10) == PCI_MEM32_BASE &&
		    rd32(pci0, 59 + 16 + 22) == PCI_MEM32_SIZE &&
		    rd64(pci0, 59 + 42 + 14) == PCI_MEM64_BASE &&
		    rd64(pci0, 59 + 42 + 22) == PCI_MEM64_END - 1 &&
		    rd64(pci0, 59 + 42 + 38) == PCI_MEM64_END - PCI_MEM64_BASE,
		    "PCI: the windows in _CRS are the constants");
		CHECK(memcmp(pci0 + sizeof(pci0_dev), mres_dev,
		    sizeof(mres_dev)) == 0,
		    "PCI: MRES, PNP0C02 reserving the ECAM, byte for byte");
		CHECK(find(aml, aml_len, "_PRT", 4) == NULL &&
		    find(aml, aml_len, "_OSC", 4) == NULL,
		    "PCI: with no INTx line no _PRT, and no _OSC");

		/*
		 * Two INTx lines: PCI0's _PRT right after _BBN, each entry
		 * slot 2's every function, its pin, no link device, its GSI.
		 */
		{
			static const struct acpi_prt	two[] = {
				{ 2, 0, 16 }, { 2, 1, 17 } };
			static const uint8_t		prt[] = {
				0x08, '_', 'B', 'B', 'N', 0x0a, 0x00,
				0x08, '_', 'P', 'R', 'T', 0x12, 0x1a, 0x02,
				0x12, 0x0b, 0x04, 0x0c, 0xff, 0xff, 0x02, 0x00,
				0x00, 0x00, 0x0a, 0x10,
				0x12, 0x0b, 0x04, 0x0c, 0xff, 0xff, 0x02, 0x00,
				0x01, 0x00, 0x0a, 0x11 };
			struct acpi_prt			nine[ACPI_PRT_MAX + 1];

			used = acpi_build(buf, LEN, BASE, ACPI_DEV_PCI, 1,
			    PCI_MEM64_END, two, 2);
			dsdt = chain(buf, NULL, NULL);
			CHECK(used > 0 && dsdt != NULL &&
			    find(dsdt + 36, rd32(dsdt, 4) - 36, prt,
			    sizeof(prt)) != NULL &&
			    sums_to_zero(dsdt, rd32(dsdt, 4)),
			    "PCI: two INTx lines, PCI0's _PRT after _BBN, "
			    "GSIs 16 and 17, byte for byte");
			memset(nine, 0, sizeof(nine));
			CHECK(acpi_build(buf, LEN, BASE, ACPI_DEV_PCI, 1,
			    PCI_MEM64_END, nine, ACPI_PRT_MAX + 1) == 0,
			    "PCI: a _PRT past ACPI_PRT_MAX lines refused");
		}

		/* No 64-bit window: the QWord range is left out. */
		used = acpi_build(buf, LEN, BASE, ACPI_DEV_PCI, 1, 0, NULL, 0);
		dsdt = chain(buf, NULL, NULL);
		CHECK(used > 0 && dsdt != NULL &&
		    find(dsdt + 36, rd32(dsdt, 4) - 36, pci0_dev32,
		    sizeof(pci0_dev32)) != NULL &&
		    sums_to_zero(dsdt, rd32(dsdt, 4)),
		    "PCI: with no 64-bit window, _CRS names bus 0 and the "
		    "32-bit window alone");

		/* Without the bus: two tables, no PCI0, no MRES. */
		used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE, 1,
		    PCI_MEM64_END, NULL, 0);
		xsdt = at(buf, rd64(buf, 24));
		dsdt = chain(buf, NULL, NULL);
		CHECK(used > 0 && xsdt != NULL && dsdt != NULL &&
		    rd32(xsdt, 4) == 36 + 16 &&
		    find(dsdt, rd32(dsdt, 4), "PCI0", 4) == NULL &&
		    find(dsdt, rd32(dsdt, 4), "MRES", 4) == NULL,
		    "PCI: not asked for, no MCFG, no PCI0, no MRES");

		/* Every device, the bus, the most vcpus: in the 4K. */
		used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE |
		    ACPI_DEV_DISK | ACPI_DEV_FS | ACPI_DEV_BALLOON |
		    ACPI_DEV_NET | ACPI_DEV_UPLINK | ACPI_DEV_GPU |
		    ACPI_DEV_PCI, VMM_NVCPU_MAX, PCI_MEM64_END, NULL, 0);
		dsdt = chain(buf, NULL, &madt);
		CHECK(used > 0 && used <= LEN && dsdt != NULL &&
		    madt != NULL && madt + rd32(madt, 4) <= dsdt &&
		    find(dsdt + 36, rd32(dsdt, 4) - 36, pci0_dev,
		    sizeof(pci0_dev)) != NULL &&
		    find(dsdt + 36, rd32(dsdt, 4) - 36, mres_dev,
		    sizeof(mres_dev)) != NULL &&
		    sums_to_zero(dsdt, rd32(dsdt, 4)),
		    "PCI: every device, the bus and 64 vcpus fit the 4K block");

		/*
		 * The gfx VM's slots' devices (-Y; doc/design-gfx-vm.md,
		 * decision 36): VR06 to VR09, each its window and its line,
		 * byte for byte, beside every other device, the bus and the
		 * most vcpus, in the 4K; a client's GPU, VR06 alone.
		 */
		{
			uint8_t		d[sizeof(console_dev)];
			uint32_t	v;
			int		n, ok;

			used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE |
			    ACPI_DEV_DISK | ACPI_DEV_FS | ACPI_DEV_BALLOON |
			    ACPI_DEV_NET | ACPI_DEV_UPLINK |
			    ACPI_DEV_GPU_SLOTS | ACPI_DEV_PCI, VMM_NVCPU_MAX,
			    PCI_MEM64_END, NULL, 0);
			dsdt = chain(buf, NULL, NULL);
			ok = used > 0 && used <= LEN && dsdt != NULL &&
			    sums_to_zero(dsdt, rd32(dsdt, 4));
			for (n = 0; ok && n < VGPU_DEVS; n++) {
				memcpy(d, console_dev, sizeof(d));
				d[6] = (uint8_t)('6' + n);
				d[28] = (uint8_t)(6 + n);
				v = (uint32_t)VGPU_N_MMIO(n);
				memcpy(d + 42, &v, 4);
				v = (uint32_t)VGPU_N_IRQ(n);
				memcpy(d + 55, &v, 4);
				ok = find(dsdt + 36, rd32(dsdt, 4) - 36, d,
				    sizeof(d)) != NULL;
			}
			CHECK(ok && find(dsdt, rd32(dsdt, 4), "VR10", 4) ==
			    NULL, "gfx VM: VR06 to VR09 at 0xd0006000 to "
			    "0xd0009000, lines 11 to 14, with every device in "
			    "the 4K");
			used = acpi_build(buf, LEN, BASE, ACPI_DEV_GPU, 1,
			    PCI_MEM64_END, NULL, 0);
			dsdt = chain(buf, NULL, NULL);
			CHECK(used > 0 && dsdt != NULL &&
			    find(dsdt, rd32(dsdt, 4), "VR06", 4) != NULL &&
			    find(dsdt, rd32(dsdt, 4), "VR07", 4) == NULL,
			    "a client's GPU: VR06 alone");
		}
	}

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
