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
 * `all`; it stands in for the real boot image.  It prints a marker the
 * test greps for, then returns to the stub (a real OS image would call
 * ExitBootServices and never return).
 *
 * It also takes the boot handoff the way the kernel's EFI stub does
 * (efi_load_initrd_dev_path): LocateDevicePath on the Linux initrd device
 * path, LoadFile2 for the size, then to fill.  It checks the archive shape
 * and proves the stub gave it once: a third call finds nothing.  It proves
 * the stub kept no copy: it follows its own LoadedImage ParentHandle to the
 * stub's loaded image and scans the stub's whole image (ImageBase,
 * ImageSize: code, data, the static archive) for the handoff payload and
 * for the master.  It checks that no handoff EFI variable exists.  It
 * prints verdicts only, never a handoff byte, and wipes its copy.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

/* Firmware entry; no C caller, so declare it for -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static void
say(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

/* No libc here: a byte compare and a wipe the compiler must keep. */
static int
same(const UINT8 *a, const char *b, UINTN n)
{
	UINTN	i;

	for (i = 0; i < n; i++)
		if (a[i] != (UINT8)b[i])
			return (0);
	return (1);
}

static void
wipe(UINT8 *p, UINTN n)
{
	volatile UINT8	*v = p;

	while (n-- > 0)
		*v++ = 0;
}

/* n bytes at needle occur somewhere in the len bytes at hay. */
static int
occurs(const UINT8 *hay, UINTN len, const UINT8 *needle, UINTN n)
{
	UINTN	i, j;

	for (i = 0; i + n <= len; i++) {
		for (j = 0; j < n && hay[i + j] == needle[j]; j++)
			;
		if (j == n)
			return (1);
	}
	return (0);
}

/*
 * The stub's image still holds the payload, or a secret in it: the master,
 * the disk key, and the home key when the handoff carries one.  The keys
 * are the archive's tail, what a short wipe would leave.  The stub is our
 * parent: LoadImage named it ParentImageHandle.  -1 if its loaded image
 * cannot be found (a failure too: nothing was scanned).
 */
static int
stub_holds(EFI_SYSTEM_TABLE *st, EFI_HANDLE image, const UINT8 *payload)
{
	EFI_GUID			 li_guid =
					    EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*me, *stub;
	const UINT8			*base;

	if (bs->HandleProtocol(image, &li_guid, (VOID **)&me) != EFI_SUCCESS ||
	    me->ParentHandle == (EFI_HANDLE)0 ||
	    bs->HandleProtocol(me->ParentHandle, &li_guid, (VOID **)&stub) !=
	    EFI_SUCCESS || stub->ImageBase == (VOID *)0 || stub->ImageSize == 0)
		return (-1);
	base = stub->ImageBase;
	return (occurs(base, stub->ImageSize, payload, KEYS_HANDOFF_LEN) ||
	    occurs(base, stub->ImageSize, payload + KEYS_HANDOFF_OFF_MASTER,
	    KEYS_MASTER_LEN) ||
	    occurs(base, stub->ImageSize, payload + KEYS_HANDOFF_OFF_DISK,
	    KEYS_DISK_KEY_LEN) ||
	    ((payload[KEYS_HANDOFF_OFF_FLAGS] & KEYS_HANDOFF_HOME) != 0 &&
	    occurs(base, stub->ImageSize, payload + KEYS_HANDOFF_OFF_HOME,
	    KEYS_HOME_KEY_LEN)));
}

/* The Linux initrd device path, as the kernel's EFI stub spells it. */
static const EFI_INITRD_DEVICE_PATH	initrd_dp = {
	{ { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP,
	    { sizeof(VENDOR_DEVICE_PATH), 0 } },
	    LINUX_EFI_INITRD_MEDIA_GUID },
	{ END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
	    { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

/* The newc file entry up to nlink: magic, ino 1, 0100400, uid 0, gid 0, 1. */
static const char	entry_head[] = "070701" "00000001" "00008100"
    "00000000" "00000000" "00000001";

/* The archive shape: file entry, name, payload magic, trailer name. */
static int
archive_ok(const UINT8 *buf)
{
	UINTN	off, trl;

	off = KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_HANDOFF_FILE));
	trl = off + KEYS_CPIO_ALIGN((size_t)KEYS_HANDOFF_LEN);
	return (same(buf, entry_head, sizeof(entry_head) - 1) &&
	    same(buf + KEYS_CPIO_HDR_LEN, KEYS_HANDOFF_FILE,
	    sizeof(KEYS_HANDOFF_FILE)) &&
	    same(buf + off, "SWMB", 4) &&
	    same(buf + trl + KEYS_CPIO_HDR_LEN, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER)));
}

/* Did the handoff carry a home key (its flags word)?  -1: not read. */
static int	home_flag = -1;

/* Take the handoff as the kernel does.  Returns the verdict to print. */
static const CHAR16 *
take_handoff(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	EFI_GUID			 lf2_guid =
					    EFI_LOAD_FILE2_PROTOCOL_GUID;
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_DEVICE_PATH_PROTOCOL	*dp;
	EFI_LOAD_FILE2_PROTOCOL		*lf2;
	EFI_HANDLE			 h;
	UINT8				*buf;
	UINTN				 size = 0;
	int				 ok, held = -1;

	dp = (EFI_DEVICE_PATH_PROTOCOL *)&initrd_dp;
	if (bs->LocateDevicePath(&lf2_guid, &dp, &h) != EFI_SUCCESS)
		return (u"chainload_test: handoff FAIL no initrd path\r\n");
	if (bs->HandleProtocol(h, &lf2_guid, (VOID **)&lf2) != EFI_SUCCESS)
		return (u"chainload_test: handoff FAIL no LoadFile2\r\n");
	if (lf2->LoadFile(lf2, dp, 0, &size, (VOID *)0) !=
	    EFI_BUFFER_TOO_SMALL || size != KEYS_HANDOFF_CPIO_LEN)
		return (u"chainload_test: handoff FAIL size query\r\n");
	if (bs->AllocatePool(EfiLoaderData, size, (VOID **)&buf) !=
	    EFI_SUCCESS)
		return (u"chainload_test: handoff FAIL AllocatePool\r\n");
	ok = lf2->LoadFile(lf2, dp, 0, &size, buf) == EFI_SUCCESS &&
	    size == KEYS_HANDOFF_CPIO_LEN && archive_ok(buf);
	if (ok) {
		const UINT8	*pl = buf + KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN +
				    sizeof(KEYS_HANDOFF_FILE));

		held = stub_holds(st, image, pl);
		home_flag = (pl[KEYS_HANDOFF_OFF_FLAGS] & KEYS_HANDOFF_HOME) != 0;
	}
	wipe(buf, KEYS_HANDOFF_CPIO_LEN);
	bs->FreePool(buf);
	if (!ok)
		return (u"chainload_test: handoff FAIL fill or shape\r\n");
	if (held < 0)
		return (u"chainload_test: handoff FAIL no stub image\r\n");
	if (held)
		return (u"chainload_test: handoff FAIL copy in stub image\r\n");
	/* A second taker gets nothing: the stub wiped its copy. */
	size = 0;
	if (lf2->LoadFile(lf2, dp, 0, &size, (VOID *)0) != EFI_NOT_FOUND)
		return (u"chainload_test: handoff FAIL served twice\r\n");
	return (u"chainload_test: handoff initrd OK, served once, "
	    u"no copy in the stub image\r\n");
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	/* The retired handoff variable: SwmHandoff, vendor 53574d42-... */
	EFI_GUID	var_guid = { 0x53574d42, 0x484f, 0x4646,
			    { 0x9a, 0x5c, 0x00, 0x00, 0x00, 0x00, 0x00,
			    0x01 } };
	UINTN		size = 0;

	say(st, take_handoff(image, st));
	if (home_flag == 1)
		say(st, u"chainload_test: handoff home key: yes\r\n");
	else if (home_flag == 0)
		say(st, u"chainload_test: handoff home key: no\r\n");
	if (st->RuntimeServices->GetVariable((CHAR16 *)u"SwmHandoff",
	    &var_guid, (UINT32 *)0, &size, (VOID *)0) == EFI_NOT_FOUND)
		say(st, u"chainload_test: no handoff EFI variable\r\n");
	else
		say(st, u"chainload_test: handoff EFI variable FOUND\r\n");
	say(st, u"chainload_test: payload OK\r\n");
	return (EFI_SUCCESS);
}
