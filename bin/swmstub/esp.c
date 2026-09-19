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
 * esp_read reads a whole (small) file into a firmware-allocated buffer.
 * It is for metadata like keys.wrap; the caller frees the buffer with
 * bs->FreePool.  A file larger than ESP_READ_MAX is refused rather than
 * silently truncated -- the large boot blob gets its own size-aware
 * reader.
 */
#include "efi.h"

#define ESP_READ_MAX	(1U << 20)	/* 1 MiB cap for metadata files */

/* EFI_LOADED_IMAGE_PROTOCOL_GUID */
static EFI_GUID li_guid = { 0x5b1b31a1, 0x9562, 0x11d2,
	{ 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
/* EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID */
static EFI_GUID fs_guid = { 0x964e5b22, 0x6459, 0x11d2,
	{ 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };

EFI_STATUS
esp_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const CHAR16 *name,
    void **buf_out, UINTN *len_out)
{
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*li;
	EFI_SIMPLE_FILE_SYSTEM_PROTOCOL	*fs;
	EFI_FILE_PROTOCOL		*root, *file;
	UINT8				*buf;
	EFI_STATUS			 s;
	UINTN				 cap = ESP_READ_MAX + 1, total = 0;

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

	s = bs->AllocatePool(EfiLoaderData, cap, (void **)&buf);
	if (s != EFI_SUCCESS) {
		file->Close(file);
		return (s);
	}

	/*
	 * Read to EOF.  cap is one byte past the limit, so filling it means
	 * the file is larger than ESP_READ_MAX -- refuse rather than return a
	 * truncated container.
	 */
	for (;;) {
		UINTN	chunk = cap - total;

		if (chunk == 0)
			break;
		s = file->Read(file, &chunk, buf + total);
		if (s != EFI_SUCCESS) {
			bs->FreePool(buf);
			file->Close(file);
			return (s);
		}
		if (chunk == 0)
			break;			/* EOF */
		total += chunk;
	}
	file->Close(file);

	if (total > ESP_READ_MAX) {
		bs->FreePool(buf);
		return (EFI_BUFFER_TOO_SMALL);
	}

	*buf_out = buf;
	*len_out = total;
	return (EFI_SUCCESS);
}
