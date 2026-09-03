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
 * inside the block at their absolute addresses, the hardware-reduced
 * flag, the one vcpu and the IOAPIC, and the DSDT's AML compared byte
 * for byte against an encoding worked out by hand from the grammar,
 * for one device and for two.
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

int
main(void)
{
	static uint8_t	buf[LEN];
	const uint8_t	*rsdp, *xsdt, *fadt, *madt, *dsdt, *aml;
	size_t		 used, aml_len;

	fprintf(stderr, "--- test_acpi ---\n");

	CHECK(acpi_build(buf, LEN - 1, BASE, ACPI_DEV_CONSOLE) == 0,
	    "a block smaller than the tables need is refused");

	used = acpi_build(buf, LEN, BASE, ACPI_DEV_CONSOLE | ACPI_DEV_DISK);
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

	fadt = at(buf, rd64(xsdt, 36));
	madt = at(buf, rd64(xsdt, 44));
	CHECK(fadt != NULL && memcmp(fadt, "FACP", 4) == 0 &&
	    rd32(fadt, 4) == 276 && fadt[8] == 6 &&
	    sums_to_zero(fadt, 276), "FADT: revision 6, 276 bytes, checksum");
	CHECK((rd32(fadt, 112) & (1U << 20)) != 0,
	    "FADT: hardware-reduced, no PM registers to emulate");
	dsdt = at(buf, rd64(fadt, 140));
	CHECK(dsdt != NULL && rd32(fadt, 40) == (uint32_t)rd64(fadt, 140),
	    "FADT: X_DSDT and DSDT name the same table, in the block");

	CHECK(madt != NULL && memcmp(madt, "APIC", 4) == 0 &&
	    rd32(madt, 4) == 36 + 8 + 8 + 12 && sums_to_zero(madt, rd32(madt, 4)),
	    "MADT: in the block, one LAPIC and one IOAPIC entry, checksum");
	CHECK(rd32(madt, 36) == 0xfee00000U && (rd32(madt, 40) & 1) != 0,
	    "MADT: the local APIC address, the 8259s present");
	CHECK(madt[44] == 0 && madt[45] == 8 && madt[46] == 0 && madt[47] == 0 &&
	    rd32(madt, 48) == 1, "MADT: processor 0, APIC id 0, enabled");
	CHECK(madt[52] == 1 && madt[53] == 12 && rd32(madt, 56) == 0xfec00000U &&
	    rd32(madt, 60) == 0, "MADT: IOAPIC 0 at its address, GSI base 0");

	CHECK(memcmp(dsdt, "DSDT", 4) == 0 && dsdt[8] == 2 &&
	    sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: revision 2, checksum");
	aml = dsdt + 36;
	aml_len = rd32(dsdt, 4) - 36;
	/*
	 * ScopeOp, then PkgLength 175 = its two bytes + \_SB_ + COM1 +
	 * two devices, encoded 0x4f 0x0a.
	 */
	CHECK(aml_len == 1 + 2 + 5 + sizeof(com1_dev) + sizeof(console_dev) +
	    sizeof(disk_dev) && aml[0] == 0x10 && aml[1] == 0x4f &&
	    aml[2] == 0x0a && memcmp(aml + 3, "\\_SB_", 5) == 0,
	    "DSDT: Scope(\\_SB) with a two-byte PkgLength of 175");
	CHECK(memcmp(aml + 8, com1_dev, sizeof(com1_dev)) == 0,
	    "DSDT: the serial port, byte for byte");
	CHECK(memcmp(aml + 8 + sizeof(com1_dev), console_dev,
	    sizeof(console_dev)) == 0, "DSDT: the console device, byte for byte");
	CHECK(memcmp(aml + 8 + sizeof(com1_dev) + sizeof(console_dev), disk_dev,
	    sizeof(disk_dev)) == 0, "DSDT: the disk device, byte for byte");

	used = acpi_build(buf, LEN, BASE, ACPI_DEV_DISK);
	dsdt = at(buf, rd64(buf + 0x80, 140));
	aml = dsdt + 36;
	aml_len = rd32(dsdt, 4) - 36;
	/* COM1 and one device: a 112-byte body, PkgLength 114. */
	CHECK(used > 0 &&
	    aml_len == 1 + 2 + 5 + sizeof(com1_dev) + sizeof(disk_dev) &&
	    aml[0] == 0x10 && aml[1] == 0x42 && aml[2] == 0x07 &&
	    memcmp(aml + 8 + sizeof(com1_dev), disk_dev, sizeof(disk_dev)) == 0 &&
	    sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: one device, a two-byte PkgLength of 114, checksum");

	used = acpi_build(buf, LEN, BASE, 0);
	dsdt = at(buf, rd64(buf + 0x80, 140));
	aml = dsdt + 36;
	/* COM1 alone: a 51-byte body, one PkgLength byte, 52. */
	CHECK(used > 0 && rd32(dsdt, 4) == 36 + 1 + 1 + 5 + sizeof(com1_dev) &&
	    aml[1] == 0x34 && memcmp(aml + 7, com1_dev, sizeof(com1_dev)) == 0 &&
	    sums_to_zero(dsdt, rd32(dsdt, 4)),
	    "DSDT: no virtio devices, the serial port alone, still valid");

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
