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
 * swmstub: the scrotwmos M6 appliance boot stub.
 *
 * The signed, measured EFI stub that will prompt username + password,
 * unwrap keys.wrap, derive a per-world boot blob's filename and key,
 * authenticate-and-decrypt it, and chainload it -- with no filesystem
 * code of its own (it reads files off the ESP FAT through the firmware).
 *
 * It builds freestanding with the tree's
 * own gcc, links to a PE32+ EFI application via ld -m i386pep, and boots
 * under OVMF -- proving the toolchain end to end before the crypto and
 * console/file plumbing land on top.
 */
#include "efi.h"

static const CHAR16 banner[] = u"swmstub: scrotwmos boot stub\r\n";

/* The firmware entry point; no C caller, so declare it to satisfy
 * -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	(void)image;

	st->ConOut->OutputString(st->ConOut, (CHAR16 *)banner);

	/*
	 * Nothing to do yet.  Halt rather than return: returning to the
	 * boot manager here would just drop to firmware, and a spinning
	 * halt keeps the banner on screen and serial for the boot test.
	 */
	for (;;)
		__asm__ volatile ("hlt");
}
