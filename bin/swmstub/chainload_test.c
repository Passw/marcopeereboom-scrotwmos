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
 * chainload_test: a minimal EFI payload used ONLY by the swmstub boot test
 * (regress/test_stub.sh) to prove the stub's LoadImage/StartImage
 * chainload path.  It is NOT part of the signed stub and is not built by
 * `all`; it stands in for the real boot image, which the stub will
 * decrypt and verify.  It prints a marker the test greps for, then returns
 * to the stub (a real OS image would call ExitBootServices and never
 * return).
 */
#include "efi.h"

/* Firmware entry; no C caller, so declare it for -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	(void)image;
	st->ConOut->OutputString(st->ConOut,
	    (CHAR16 *)u"chainload_test: payload OK\r\n");
	return EFI_SUCCESS;
}
