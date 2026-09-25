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
 * watchdog: a test-only EFI app for the loaders' boot test
 * (regress/test_stub.sh).  It plays the boot manager, which arms the
 * firmware watchdog before it starts a boot option (UEFI 2.x, 3.1.2), but
 * for WATCHDOG_SECS, not 5 minutes.  Then it loads loader.efi from the
 * root of its own ESP and starts it.  A loader that halts must have turned
 * the watchdog off, or the firmware resets the box.  NOT part of a signed
 * loader and not built by `all`.
 */
#include "efi.h"

#define WATCHDOG_SECS	10
/* Codes up to 0xffff are the firmware's. */
#define WATCHDOG_CODE	0x10000
/* The loader it starts is small; a cap of its own, not a boot blob's. */
#define LOADER_MAX	(4UL << 20)

/* Firmware entry; no C caller, so declare it for -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static EFI_GUID			dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static EFI_GUID			li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;

static void
say(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*li;
	EFI_HANDLE			 child;
	VOID				*esp_dp, *buf;
	UINTN				 len;

	/*
	 * Load the loader from a buffer, with the ESP's device path, so its
	 * loaded image names the ESP as DeviceHandle and it reads its own
	 * files as when the firmware boots it.
	 */
	if (bs->HandleProtocol(image, &li_guid, (VOID **)&li) != EFI_SUCCESS ||
	    bs->HandleProtocol(li->DeviceHandle, &dp_guid, &esp_dp) !=
	    EFI_SUCCESS ||
	    esp_read(image, st, u"loader.efi", LOADER_MAX, &buf, &len) !=
	    EFI_SUCCESS ||
	    bs->LoadImage(0, image, esp_dp, buf, len, &child) != EFI_SUCCESS) {
		say(st, u"watchdog: FAIL load the loader\r\n");
		return (EFI_LOAD_ERROR);
	}
	/* Armed last: the loader's own time starts here. */
	if (bs->SetWatchdogTimer(WATCHDOG_SECS, WATCHDOG_CODE, 0,
	    (CHAR16 *)0) != EFI_SUCCESS) {
		say(st, u"watchdog: FAIL arm\r\n");
		return (EFI_LOAD_ERROR);
	}
	say(st, u"watchdog: armed\r\n");
	(void)bs->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	say(st, u"watchdog: the loader returned\r\n");
	return (EFI_SUCCESS);
}
