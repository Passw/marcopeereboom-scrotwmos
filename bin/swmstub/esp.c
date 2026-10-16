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
 * Read a file off the ESP through the firmware's own file protocols -- no
 * filesystem code of our own.  The stub was loaded from the ESP, so its
 * loaded-image protocol names the DeviceHandle we came from; that handle
 * carries a simple-file-system protocol whose volume root opens files by
 * name.  This is how keys.wrap and the per-world boot blob are fetched.
 *
 * esp_read reads a whole file into a firmware-allocated buffer.  The caller
 * passes an explicit max and frees the buffer with bs->FreePool: keys.wrap
 * is metadata (a tight cap), the per-world boot blob is the whole encrypted
 * OS image (a large cap).  A file larger than max is refused rather than
 * silently truncated.
 */
#include "efi.h"

static EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
/* EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID */
static EFI_GUID fs_guid = { 0x964e5b22, 0x6459, 0x11d2,
	{ 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
/* EFI_FILE_INFO_ID */
static EFI_GUID fi_guid = { 0x09576e92, 0x6d3f, 0x11d2,
	{ 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };

EFI_STATUS
esp_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const CHAR16 *name,
    UINTN max, void **buf_out, UINTN *len_out)
{
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*li;
	EFI_SIMPLE_FILE_SYSTEM_PROTOCOL	*fs;
	EFI_FILE_PROTOCOL		*root, *file;
	/* 8-byte aligned: GetInfo writes an EFI_FILE_INFO (UINT64 fields) here. */
	_Alignas(8) UINT8		 info[512];	/* EFI_FILE_INFO + name */
	EFI_FILE_INFO			*fi = (EFI_FILE_INFO *)info;
	UINT8				*buf;
	EFI_STATUS			 s;
	UINTN				 infosz = sizeof(info), size, total = 0;

	*buf_out = NULL;
	*len_out = 0;

	/* the volume we were loaded from */
	s = bs->HandleProtocol(image, &li_guid, (void **)&li);
	if (s != EFI_SUCCESS)
		return (s);
	s = bs->HandleProtocol(li->DeviceHandle, &fs_guid, (void **)&fs);
	if (s != EFI_SUCCESS)
		return (s);
	s = fs->OpenVolume(fs, &root);
	if (s != EFI_SUCCESS)
		return (s);

	s = root->Open(root, &file, (CHAR16 *)name, EFI_FILE_MODE_READ, 0);
	root->Close(root);
	if (s != EFI_SUCCESS)
		return (s);

	/*
	 * Ask the firmware for the file size and allocate exactly that -- a
	 * boot image is tens to hundreds of MiB, so preallocating the cap would
	 * be absurd (and fail on modest firmware).  Refuse a file larger than
	 * max before allocating anything.
	 */
	s = file->GetInfo(file, &fi_guid, &infosz, info);
	if (s != EFI_SUCCESS) {
		file->Close(file);
		return (s);
	}
	if (fi->FileSize > max) {
		file->Close(file);
		return (EFI_BUFFER_TOO_SMALL);
	}
	size = (UINTN)fi->FileSize;

	s = bs->AllocatePool(EfiLoaderData, size == 0 ? 1 : size, (void **)&buf);
	if (s != EFI_SUCCESS) {
		file->Close(file);
		return (s);
	}

	/*
	 * Read exactly size bytes; a short read (EOF early) is a truncated file.
	 * At most ESP_READ_CHUNK at a time, as the kernel's EFI stub reads
	 * (EFI_READ_CHUNK_SIZE): some firmware fails one large read.
	 */
	while (total < size) {
		UINTN	chunk = size - total;

		if (chunk > ESP_READ_CHUNK)
			chunk = ESP_READ_CHUNK;

		s = file->Read(file, &chunk, buf + total);
		if (s != EFI_SUCCESS) {
			bs->FreePool(buf);
			file->Close(file);
			return (s);
		}
		if (chunk == 0) {		/* EOF before the declared size */
			bs->FreePool(buf);
			file->Close(file);
			return (EFI_LOAD_ERROR);
		}
		total += chunk;
	}
	file->Close(file);

	*buf_out = buf;
	*len_out = total;
	return (EFI_SUCCESS);
}

/*
 * The partition the stub came from, for the dom0 to find its disk by
 * (keys.h KEYS_CONFIG_PART_FILE).  The DeviceHandle esp_read opens the
 * volume on carries the device path the firmware reached it by:
 * controller, disk, then a hard-drive node for the partition.  The last
 * such node is the ESP's.  The walk ends at the END node, or at a node
 * whose length could not hold its header (a firmware's bad path ends it,
 * and none is given).
 */
int
esp_part(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, UINT8 guid[16])
{
	EFI_GUID			 dp_guid =
					    EFI_DEVICE_PATH_PROTOCOL_GUID;
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*li;
	EFI_DEVICE_PATH_PROTOCOL	*dp;
	const HARDDRIVE_DEVICE_PATH	*hd = NULL;
	const UINT8			*p;
	UINTN				 len;

	if (bs->HandleProtocol(image, &li_guid, (void **)&li) != EFI_SUCCESS ||
	    bs->HandleProtocol(li->DeviceHandle, &dp_guid, (void **)&dp) !=
	    EFI_SUCCESS || dp == NULL)
		return (-1);
	for (p = (const UINT8 *)dp; ; p += len) {
		dp = (EFI_DEVICE_PATH_PROTOCOL *)p;
		len = (UINTN)dp->Length[0] | (UINTN)dp->Length[1] << 8;
		if (dp->Type == END_DEVICE_PATH_TYPE ||
		    len < sizeof(EFI_DEVICE_PATH_PROTOCOL))
			break;
		if (dp->Type == MEDIA_DEVICE_PATH &&
		    dp->SubType == MEDIA_HARDDRIVE_DP &&
		    len >= sizeof(HARDDRIVE_DEVICE_PATH))
			hd = (const HARDDRIVE_DEVICE_PATH *)p;
	}
	if (hd == NULL || hd->SignatureType != HARDDRIVE_SIGNATURE_GUID)
		return (-1);
	memcpy(guid, hd->Signature, sizeof(hd->Signature));
	return (0);
}
