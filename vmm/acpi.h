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
 * The ACPI tables a Linux kernel needs to find our virtio-mmio devices
 * without a device tree or a command-line token: RSDP, XSDT, a
 * hardware-reduced FADT, a MADT naming the one vcpu and the IOAPIC,
 * and a DSDT whose AML declares one LNRO0005 device per window with
 * its memory range and its level-triggered line.  Host-authored, read
 * by the guest, no guest input.
 */

#ifndef _ACPI_H_
#define _ACPI_H_

#include <stddef.h>
#include <stdint.h>

/* Which devices the DSDT declares. */
#define ACPI_DEV_CONSOLE	1
#define ACPI_DEV_DISK		2

/*
 * Write the tables into buf, which the guest will see at physical
 * address base (the pointers inside are absolute).  Returns the bytes
 * used, 0 when len is too small.
 */
size_t	acpi_build(uint8_t *buf, size_t len, uint64_t base, unsigned devs);

#endif
