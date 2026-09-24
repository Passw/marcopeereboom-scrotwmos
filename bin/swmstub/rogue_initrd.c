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
 * rogue_initrd: a test-only EFI app for the swmstub boot test
 * (regress/test_stub.sh).  It plays a loader or driver that ran before the
 * stub and left its own LoadFile2 on the Linux initrd device path.  It
 * installs that provider, then loads swmstub.efi from the root of its own
 * ESP and starts it.  The stub must refuse to boot: it is the only initrd
 * provider.  NOT part of the signed stub and not built by `all`.
 */
#include "efi.h"

/* The stub it loads is small; a cap of its own, not a boot blob's. */
#define ROGUE_STUB_MAX	(4UL << 20)

/* Firmware entry; no C caller, so declare it for -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static const EFI_INITRD_DEVICE_PATH	initrd_dp = {
	{ { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP,
	    { sizeof(VENDOR_DEVICE_PATH), 0 } },
	    LINUX_EFI_INITRD_MEDIA_GUID },
	{ END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
	    { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

static EFI_GUID			dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static EFI_GUID			lf2_guid = EFI_LOAD_FILE2_PROTOCOL_GUID;
static EFI_GUID			li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_LOAD_FILE2_PROTOCOL	rogue;

static void
say(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

/* It serves nothing: the stub must halt before anyone asks. */
static EFI_STATUS EFIAPI
rogue_load_file(EFI_LOAD_FILE2_PROTOCOL *this, EFI_DEVICE_PATH_PROTOCOL *fp,
    UINT8 boot_policy, UINTN *size, VOID *buf)
{
	(void)this;
	(void)fp;
	(void)boot_policy;
	(void)buf;
	if (size != (UINTN *)0)
		*size = 0;
	return (EFI_NOT_FOUND);
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*li;
	EFI_HANDLE			 h = (EFI_HANDLE)0, child;
	VOID				*esp_dp, *buf;
	UINTN				 len;

	rogue.LoadFile = rogue_load_file;
	if (bs->InstallMultipleProtocolInterfaces(&h, &dp_guid,
	    (VOID *)&initrd_dp, &lf2_guid, &rogue, (VOID *)0) != EFI_SUCCESS) {
		say(st, u"rogue_initrd: FAIL install\r\n");
		return (EFI_LOAD_ERROR);
	}
	say(st, u"rogue_initrd: initrd provider installed\r\n");

	/*
	 * Load the stub from a buffer, with the ESP's device path, so its
	 * loaded image names the ESP as DeviceHandle and it reads its own
	 * files as when the firmware boots it.
	 */
	if (bs->HandleProtocol(image, &li_guid, (VOID **)&li) != EFI_SUCCESS ||
	    bs->HandleProtocol(li->DeviceHandle, &dp_guid, &esp_dp) !=
	    EFI_SUCCESS ||
	    esp_read(image, st, u"swmstub.efi", ROGUE_STUB_MAX, &buf, &len) != EFI_SUCCESS ||
	    bs->LoadImage(0, image, esp_dp, buf, len, &child) != EFI_SUCCESS) {
		say(st, u"rogue_initrd: FAIL load the stub\r\n");
		return (EFI_LOAD_ERROR);
	}
	(void)bs->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	say(st, u"rogue_initrd: the stub returned\r\n");
	return (EFI_SUCCESS);
}
