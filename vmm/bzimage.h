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
 * The x86 boot protocol as the loader uses it — the bzImage setup
 * header, the boot_params zero page, the e820 types — and where in
 * guest physical memory the loader puts things.  Shared by the loader
 * and the test that hands it images, so both read the same offsets.
 */

#ifndef _BZIMAGE_H_
#define _BZIMAGE_H_

/*
 * Guest physical layout the loader writes.  The ACPI tables sit in
 * the hole under 1M where firmware keeps them, declared as such in
 * e820; the initrd goes to the top of RAM, where the kernel's own
 * decompression cannot reach it.
 */
#define BOOT_PARAMS_GPA	0x10000ULL
#define CMDLINE_GPA	0x20000ULL
#define ACPI_GPA	0xe0000ULL
#define ACPI_SIZE	0x1000ULL
#define KERNEL_GPA	0x100000ULL

/* boot_params (the zero page). */
#define BP_ACPI_RSDP	0x070	/* u64, boot protocol 2.14 */
#define BP_E820_ENTRIES	0x1e8
#define BP_HDR		0x1f1
#define BP_E820_TABLE	0x2d0
#define BP_SIZE		4096

#define E820_USABLE	1
#define E820_RESERVED	2
#define E820_ACPI	3

/* The setup header, offsets from the start of the image. */
#define SH_SETUP_SECTS	0x1f1
#define SH_SYSSIZE	0x1f4	/* payload length, 16-byte paragraphs */
#define SH_BOOT_FLAG	0x1fe	/* 0xaa55 */
#define SH_HEADER	0x202	/* "HdrS" */
#define SH_VERSION	0x206
#define SH_TYPE_LOADER	0x210
#define SH_LOADFLAGS	0x211
#define SH_RAMDISK	0x218
#define SH_RAMDISK_SZ	0x21c
#define SH_HEAP_END	0x224
#define SH_CMDLINE_PTR	0x228
#define SH_INITRD_MAX	0x22c	/* highest address an initrd may end */
#define SH_KERNEL_ALIGN	0x230	/* the run address aligns to this */
#define SH_RELOCATABLE	0x234	/* runs where loaded, aligned up */
#define SH_MIN_ALIGN	0x235	/* log2 of the least alignment it takes */
#define SH_XLOADFLAGS	0x236	/* 64-bit entry, what it can take */
#define SH_PREF_ADDRESS	0x258	/* where it would rather run, u64 */
#define SH_INIT_SIZE	0x260	/* needed from its run address */
#define SH_END		0x290	/* copy header up to here */

#define GPA_PAGE_MASK	(~0xfffULL)

#define SH_BOOT_MAGIC	0xaa55
#define SH_HEADER_MAGIC	0x53726448	/* "HdrS" */
#define SH_MIN_VERSION	0x020c

/* What the loader writes below 1M must not write over itself. */
#define CMDLINE_MAX	512
_Static_assert(BOOT_PARAMS_GPA + BP_SIZE <= CMDLINE_GPA,
    "the zero page overlaps the command line");
_Static_assert(CMDLINE_GPA + CMDLINE_MAX <= ACPI_GPA,
    "the command line overlaps the ACPI tables");
_Static_assert(ACPI_GPA + ACPI_SIZE <= KERNEL_GPA,
    "the ACPI tables overlap the kernel");

#endif
