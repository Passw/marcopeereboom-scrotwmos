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
 * The Linux initrd hand-over, shared by swmstub and swminstall.  The
 * kernel's EFI stub asks LocateDevicePath for LoadFile2 on the Linux initrd
 * device path and loads whatever handle it gets, over the initramfs built
 * in.  So a provider already there (firmware, a driver, a loader before
 * us) would feed the kernel an initrd of its own, or take swmstub's
 * handoff: both loaders refuse to start a kernel while one is there, and
 * swmstub then puts down its own.
 */
#include "efi.h"

static const EFI_INITRD_DEVICE_PATH	initrd_dp = {
	{ { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP,
	    { sizeof(VENDOR_DEVICE_PATH), 0 } },
	    LINUX_EFI_INITRD_MEDIA_GUID },
	{ END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
	    { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

static EFI_GUID	dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static EFI_GUID	lf2_guid = EFI_LOAD_FILE2_PROTOCOL_GUID;

/* Nonzero when any handle provides the initrd: not ours to start into. */
int
initrd_foreign(EFI_BOOT_SERVICES *bs)
{
	EFI_DEVICE_PATH_PROTOCOL	*dp = (EFI_DEVICE_PATH_PROTOCOL *)&initrd_dp;
	EFI_HANDLE			 found;

	return (bs->LocateDevicePath(&lf2_guid, &dp, &found) != EFI_NOT_FOUND);
}

/*
 * Put lf2 down as the one initrd provider: the device path and LoadFile2 on
 * a new handle with InstallMultipleProtocolInterfaces, which refuses a
 * device path already on a handle, then check that the lookup the kernel
 * makes finds ours.  0, or -1 on any failure (the caller halts).
 */
int
initrd_offer(EFI_BOOT_SERVICES *bs, EFI_LOAD_FILE2_PROTOCOL *lf2)
{
	EFI_DEVICE_PATH_PROTOCOL	*dp;
	EFI_HANDLE			 h = (EFI_HANDLE)0, found;

	if (bs->InstallMultipleProtocolInterfaces(&h, &dp_guid,
	    (VOID *)&initrd_dp, &lf2_guid, lf2, (VOID *)0) != EFI_SUCCESS)
		return (-1);
	dp = (EFI_DEVICE_PATH_PROTOCOL *)&initrd_dp;
	if (bs->LocateDevicePath(&lf2_guid, &dp, &found) != EFI_SUCCESS ||
	    found != h)
		return (-1);
	return (0);
}
