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
 * the grammar, for none, one and two devices.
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

	CHECK(acpi_build(buf, LEN - 1, BASE, ACPI_DEV_CONSOLE, 1) == 0,
	    "a block under the 4K the tables are laid out in is refused");

	used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE | ACPI_DEV_DISK, 1);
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
	    ACPI_DEV_FS, 1);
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
	    ACPI_DEV_FS | ACPI_DEV_BALLOON, 1);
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
	    ACPI_DEV_FS | ACPI_DEV_BALLOON | ACPI_DEV_NET, 1);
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

	used = acpi_build(buf, LEN, BASE, ACPI_DEV_DISK, 1);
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

	used = acpi_build(buf, LEN, BASE, 0, 1);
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
			    ACPI_DEV_DISK, n);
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
		CHECK(acpi_build(buf, LEN, BASE, 0, 0) == 0 &&
		    acpi_build(buf, LEN, BASE, 0, VMM_NVCPU_MAX + 1) == 0,
		    "MADT: no vcpu, and one past the most, refused");
	}

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
