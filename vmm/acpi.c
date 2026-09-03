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
 * find virtio-mmio devices (ACPI 6.5: 5.2.5 RSDP, 5.2.8 XSDT, 5.2.9
 * FADT, 5.2.12 MADT, 5.2.11 DSDT; the AML grammar in 20.2).  A
 * distro kernel builds virtio-mmio without command-line devices and
 * has no device tree on x86; what it does have is an ACPI driver
 * binding that matches the id LNRO0005 and reads the window and the
 * line out of the device's _CRS.  So: a hardware-reduced FADT (no PM
 * registers to emulate), a MADT for the local APIC and the IOAPIC the
 * in-kernel irqchip provides, and a DSDT with one device per window.
 *
 * The line is declared level-triggered, active high, which is how
 * virtqueue.c drives it.  The tables are written once, before the
 * guest runs, from constants; nothing in them comes from the guest.
 */

#include "vmm/acpi.h"
#include "vmm/vmm.h"

#include <string.h>

/* Where each table sits inside the block; each has room to spare. */
#define OFF_RSDP	0x000
#define OFF_XSDT	0x040
#define OFF_FADT	0x080
#define OFF_MADT	0x200
#define OFF_DSDT	0x300
#define BLOCK_MAX	0x1000

#define HDR_LEN		36
#define RSDP_LEN	36
#define FADT_LEN	276	/* revision 6 */
#define FADT_REV	6
#define FADT_FLAGS_OFF	112
#define FADT_MINOR_OFF	131
#define FADT_DSDT_OFF	40
#define FADT_XDSDT_OFF	140
#define HW_REDUCED_ACPI	(1U << 20)
#define MADT_REV	5
#define LAPIC_ADDR	0xfee00000U
#define IOAPIC_ADDR	0xfec00000U
#define MADT_PCAT_COMPAT	1

/* AML opcodes and prefixes (20.2.1, 20.2.3, 20.2.5). */
#define AML_SCOPE	0x10
#define AML_NAME	0x08
#define AML_BUFFER	0x11
#define AML_STRING	0x0d
#define AML_BYTE	0x0a
#define AML_EXT		0x5b
#define AML_DEVICE	0x82
#define AML_ROOT	0x5c

/*
 * Resource descriptors: 6.4.2.2 IRQ and 6.4.2.5 I/O port, the small
 * ones, for the serial port; 6.4.3.4 Memory32Fixed and 6.4.3.6
 * Extended Interrupt, the large ones, for the virtio windows.
 */
#define RES_IRQ		0x22	/* two bytes of mask: edge, active high */
#define RES_IO		0x47	/* 16-bit decode, min, max, align, length */
#define RES_MEM32FIXED	0x86
#define RES_EXTIRQ	0x89
#define RES_END		0x79
#define EXTIRQ_CONSUMER	0x01	/* level, active high, exclusive: the rest 0 */

/* COM1 as the kernel's 8250 driver expects to be told about it. */
#define AML_DWORD	0x0c
#define PNP0501		0x0105d041U	/* EISA id "PNP0501", encoded */
#define COM1_PORT	0x3f8
#define COM1_PORTS	8
#define COM1_IRQ	4

static void
wr8(uint8_t *p, size_t off, uint8_t v)
{
	p[off] = v;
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
	memcpy(t + 0, sig, 4);
	wr32(t, 4, len);
	wr8(t, 8, rev);
	memcpy(t + 10, "SWM   ", 6);
	memcpy(t + 16, "SWMVMM  ", 8);
	wr32(t, 24, 1);
	memcpy(t + 28, "SWM ", 4);
	wr32(t, 32, 1);
}

/*
 * The AML encoder: a cursor into the DSDT body.  PkgLength (20.2.4)
 * counts itself; one byte carries up to 63, two carry up to 4095,
 * which is more than these tables will ever need.
 */
struct aml {
	uint8_t	*p;
	size_t	 n;
};

static void
put(struct aml *a, uint8_t b)
{
	a->p[a->n++] = b;
}

static void
put_bytes(struct aml *a, const void *b, size_t n)
{
	memcpy(a->p + a->n, b, n);
	a->n += n;
}

static size_t
pkglen_size(size_t body)
{
	return (body + 1 < 64 ? 1 : 2);
}

static void
put_pkglen(struct aml *a, size_t body)
{
	size_t	total = body + pkglen_size(body);

	if (total < 64) {
		put(a, (uint8_t)total);
		return;
	}
	put(a, (uint8_t)(0x40 | (total & 0x0f)));
	put(a, (uint8_t)(total >> 4));
}

/* Name(_XXX, "string") and Name(_XXX, byte). */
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

/*
 * One virtio-mmio device: Device(VRnn) { Name(_HID, "LNRO0005")
 * Name(_UID, n) Name(_CRS, ResourceTemplate() { Memory32Fixed(RW,
 * base, size) Interrupt(Consumer, Level, ActiveHigh, Exclusive) {irq}
 * }) }.  The body is a fixed size, so it is emitted straight.
 */
#define RES_LEN		(12 + 9 + 2)
#define CRS_BODY	(1 + 1 + RES_LEN)		/* size prefix, size, bytes */
#define DEV_BODY	(15 + 7 + (1 + 4 + 1 + 1 + CRS_BODY))

static void
device(struct aml *a, uint8_t uid, uint32_t base, uint32_t size, uint32_t irq)
{
	char	seg[5];

	put(a, AML_EXT);
	put(a, AML_DEVICE);
	put_pkglen(a, 4 + DEV_BODY);
	seg[0] = 'V';
	seg[1] = 'R';
	seg[2] = (char)('0' + uid / 10);
	seg[3] = (char)('0' + uid % 10);
	seg[4] = '\0';
	put_bytes(a, seg, 4);

	name_string(a, "_HID", "LNRO0005");
	name_byte(a, "_UID", uid);

	put(a, AML_NAME);
	put_bytes(a, "_CRS", 4);
	put(a, AML_BUFFER);
	put_pkglen(a, CRS_BODY);
	put(a, AML_BYTE);
	put(a, RES_LEN);
	/* Memory32Fixed: tag, length 9, read-write, base, size. */
	put(a, RES_MEM32FIXED);
	put(a, 9);
	put(a, 0);
	put(a, 1);
	put_bytes(a, &base, 4);
	put_bytes(a, &size, 4);
	/* Extended interrupt: tag, length 6, flags, one line, the line. */
	put(a, RES_EXTIRQ);
	put(a, 6);
	put(a, 0);
	put(a, EXTIRQ_CONSUMER);
	put(a, 1);
	put_bytes(a, &irq, 4);
	put(a, RES_END);
	put(a, 0);
}

/*
 * The serial port: Device(COM1) { Name(_HID, EisaId("PNP0501"))
 * Name(_UID, 1) Name(_CRS, ResourceTemplate() { IO(Decode16, 0x3f8,
 * 0x3f8, 8, 8) IRQNoFlags() {4} }) }.  Without it the 8250 driver on
 * an ACPI system has no line for ttyS0 and polls, and the guest's
 * writes to its console stall; with it the driver takes IRQ 4 as an
 * edge through the IOAPIC, which is the pulse the emulation sends.
 */
#define COM1_RES	(8 + 3 + 2)
#define COM1_CRS_BODY	(1 + 1 + COM1_RES)
#define COM1_BODY	(10 + 7 + (1 + 4 + 1 + 1 + COM1_CRS_BODY))

static void
com1(struct aml *a)
{
	uint32_t	hid = PNP0501;
	uint16_t	port = COM1_PORT, mask = 1U << COM1_IRQ;

	put(a, AML_EXT);
	put(a, AML_DEVICE);
	put_pkglen(a, 4 + COM1_BODY);
	put_bytes(a, "COM1", 4);

	put(a, AML_NAME);
	put_bytes(a, "_HID", 4);
	put(a, AML_DWORD);
	put_bytes(a, &hid, 4);
	name_byte(a, "_UID", 1);

	put(a, AML_NAME);
	put_bytes(a, "_CRS", 4);
	put(a, AML_BUFFER);
	put_pkglen(a, COM1_CRS_BODY);
	put(a, AML_BYTE);
	put(a, COM1_RES);
	put(a, RES_IO);
	put(a, 1);			/* 16-bit decode */
	put_bytes(a, &port, 2);		/* min */
	put_bytes(a, &port, 2);		/* max */
	put(a, 1);			/* alignment */
	put(a, COM1_PORTS);
	put(a, RES_IRQ);
	put_bytes(a, &mask, 2);
	put(a, RES_END);
	put(a, 0);
}

/* The DSDT body: Scope(\_SB) { the serial port, the devices }. */
static size_t
dsdt_body(uint8_t *p, unsigned devs)
{
	struct aml	a;
	size_t		n, body;

	n = 0;
	if (devs & ACPI_DEV_CONSOLE)
		n++;
	if (devs & ACPI_DEV_DISK)
		n++;
	body = 5 + (2 + pkglen_size(4 + COM1_BODY) + 4 + COM1_BODY) +
	    n * (2 + pkglen_size(4 + DEV_BODY) + 4 + DEV_BODY);

	a.p = p;
	a.n = 0;
	put(&a, AML_SCOPE);
	put_pkglen(&a, body);
	put(&a, AML_ROOT);
	put_bytes(&a, "_SB_", 4);
	com1(&a);
	if (devs & ACPI_DEV_CONSOLE)
		device(&a, 0, (uint32_t)VCON_MMIO_BASE, (uint32_t)VCON_MMIO_SIZE,
		    VCON_IRQ);
	if (devs & ACPI_DEV_DISK)
		device(&a, 1, (uint32_t)VBLK_MMIO_BASE, (uint32_t)VBLK_MMIO_SIZE,
		    VBLK_IRQ);
	return (a.n);
}

size_t
acpi_build(uint8_t *buf, size_t len, uint64_t base, unsigned devs)
{
	uint8_t	*t;
	size_t	 aml, dsdt_len;

	if (len < BLOCK_MAX)
		return (0);
	memset(buf, 0, BLOCK_MAX);

	/* DSDT first: its length feeds nothing, but its address does. */
	t = buf + OFF_DSDT;
	aml = dsdt_body(t + HDR_LEN, devs);
	dsdt_len = HDR_LEN + aml;
	header(t, "DSDT", (uint32_t)dsdt_len, 2);
	checksum(t, dsdt_len, 9);

	/* FADT: hardware-reduced, pointing at the DSDT both ways. */
	t = buf + OFF_FADT;
	header(t, "FACP", FADT_LEN, FADT_REV);
	wr32(t, FADT_DSDT_OFF, (uint32_t)(base + OFF_DSDT));
	wr32(t, FADT_FLAGS_OFF, HW_REDUCED_ACPI);
	wr8(t, FADT_MINOR_OFF, 0);
	wr64(t, FADT_XDSDT_OFF, base + OFF_DSDT);
	checksum(t, FADT_LEN, 9);

	/* MADT: one local APIC, enabled, and the IOAPIC at GSI 0. */
	t = buf + OFF_MADT;
	header(t, "APIC", HDR_LEN + 8 + 8 + 12, MADT_REV);
	wr32(t, 36, LAPIC_ADDR);
	wr32(t, 40, MADT_PCAT_COMPAT);
	wr8(t, 44, 0);			/* processor local APIC */
	wr8(t, 45, 8);
	wr8(t, 46, 0);			/* ACPI processor id */
	wr8(t, 47, 0);			/* APIC id */
	wr32(t, 48, 1);			/* enabled */
	wr8(t, 52, 1);			/* I/O APIC */
	wr8(t, 53, 12);
	wr8(t, 54, 0);			/* id */
	wr8(t, 55, 0);
	wr32(t, 56, IOAPIC_ADDR);
	wr32(t, 60, 0);			/* GSI base */
	checksum(t, HDR_LEN + 28, 9);

	/* XSDT: the FADT and the MADT. */
	t = buf + OFF_XSDT;
	header(t, "XSDT", HDR_LEN + 16, 1);
	wr64(t, 36, base + OFF_FADT);
	wr64(t, 44, base + OFF_MADT);
	checksum(t, HDR_LEN + 16, 9);

	/* RSDP, revision 2: the XSDT, two checksums. */
	t = buf + OFF_RSDP;
	memcpy(t, "RSD PTR ", 8);
	memcpy(t + 9, "SWM   ", 6);
	wr8(t, 15, 2);
	wr32(t, 16, 0);
	wr32(t, 20, RSDP_LEN);
	wr64(t, 24, base + OFF_XSDT);
	checksum(t, 20, 8);
	checksum(t, RSDP_LEN, 32);

	return (OFF_DSDT + dsdt_len);
}
