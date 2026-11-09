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
 * swminstall: the install media's loader, \EFI\BOOT\BOOTX64.EFI on the
 * stick.  See doc/open-questions.html, "swminstall, the media's loader."
 *
 * The firmware logo stays up while the firmware reads the installer kernel
 * off the stick, so this wipes it first: the stub's green screen and
 * banner (con.c).  Then it reads installer.signed ([sig || header || the
 * installer PE]) off the ESP, verifies it under the installer key built in
 * (key.c), holds its header to this architecture and no handoff,
 * and starts it from memory, as swmstub starts a world's boot image.
 * Nothing secret passes through here: no password, no key but the public
 * one.  Any failure halts; the kernel does not start.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

#define INSTALLER_FILE	u"installer.signed"

/* The firmware entry point; no C caller, so declare it to satisfy
 * -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	EFI_BOOT_SERVICES	*bs = st->BootServices;
	void			*buf;
	UINTN			 len;
	uint8_t			*pe;
	size_t			 pe_len;
	struct keys_image_hdr	 hdr;
	EFI_HANDLE		 child;
	EFI_STATUS		 s;
	static const struct con_look look = CON_LOOK_APPLIANCE;

	rt_init(bs);
	/* The firmware's 5-minute watchdog off: a halt stays a halt. */
	(void)bs->SetWatchdogTimer(0, 0, 0, (CHAR16 *)0);
	welcome(st, &look, pinned_warning());	/* a TEST key's warning */
	teletype(st, u"LOADING\r\n", TTY_TEXT_US);

	s = esp_read(image, st, INSTALLER_FILE, KEYS_BOOT_BLOB_MAX, &buf,
	    &len);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- "
		    u"cannot read installer.signed\r\n");
		con_halt();
	}

	/*
	 * [sig || header || PE] under the installer key, checked where it
	 * lies: for this architecture, and an image that takes no handoff.
	 */
	if (keys_image_accept(pinned_pk, buf, len, KEYS_IMAGE_NO_HANDOFF,
	    &hdr) != 0) {
		puts16(st, u"?LOAD  ERROR -- installer.signed failed "
		    u"its check\r\n");
		con_halt();
	}
	pe = (uint8_t *)buf + KEYS_IMAGE_PREFIX_LEN;
	pe_len = (size_t)hdr.image_len;

	/*
	 * From memory: SourceBuffer is the PE, no device path needed.  LoadImage
	 * copies it, so the verified buffer is spent.  The installer's
	 * initramfs is built in: no initrd is offered, and none may be
	 * (initrd.c) -- the kernel would unpack it over the verified one.
	 */
	s = bs->LoadImage((UINT8)0, image, (VOID *)0, pe, pe_len, &child);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- LoadImage failed\r\n");
		con_halt();
	}
	bs->FreePool(buf);
	if (initrd_foreign(bs)) {
		puts16(st, u"?LOAD  ERROR -- another initrd provider is up\r\n");
		con_halt();
	}
	s = bs->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	puts16(st, u"?BREAK  ERROR -- the installer returned\r\n");
	(void)s;
	con_halt();
}
