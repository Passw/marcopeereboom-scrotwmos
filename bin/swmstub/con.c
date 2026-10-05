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
 * The firmware console, shared by swmstub and swminstall: both boots wipe
 * the firmware logo to the same green screen and type the same banner.
 */
#include "efi.h"

void
puts16(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

void
putc16(EFI_SYSTEM_TABLE *st, CHAR16 c)
{
	CHAR16	s[2];

	s[0] = c;
	s[1] = 0;
	st->ConOut->OutputString(st->ConOut, s);
}

/*
 * The console look: green phosphor on black with a blinking cursor, the
 * same machine as the compositor's lock screen (bin/swm-wl/wl_lock.c).
 * ConOut reaches the screen and, on OVMF, the serial line too.  All of
 * this is cosmetic: a firmware that does not support a call carries on
 * without it, so no status is checked.
 */
#define TTY_ART_US	4000	/* teletype delay per banner character */

static const CHAR16 *const banner[] = {
	u"          ####   ####  ####    ###   #####  #   #  #   #   ###"
	    u"    ####",
	u"         #      #      #   #  #   #    #    #   #  ## ##  #   #"
	    u"  #",
	u"          ###   #      ####   #   #    #    # # #  # # #  #   #"
	    u"   ###",
	u"             #  #      #  #   #   #    #    ## ##  #   #  #   #"
	    u"      #",
	u"         ####    ####  #   #   ###     #    #   #  #   #   ###"
	    u"   ####",
};

/* Print s one character at a time, like a teletype; spaces are free. */
void
teletype(EFI_SYSTEM_TABLE *st, const CHAR16 *s, UINTN us)
{
	for (; *s != 0; s++) {
		putc16(st, *s);
		if (*s != u' ')
			(void)st->BootServices->Stall(us);
	}
}

/*
 * Wipe the screen (the firmware logo with it) to green on black, then
 * type the banner.  With READY. the effect takes about 1.2 seconds.
 */
void
welcome(EFI_SYSTEM_TABLE *st)
{
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL	*co = st->ConOut;
	UINTN				 i;

	/* ClearScreen fills with the current background: color first. */
	(void)co->SetAttribute(co, EFI_LIGHTGREEN | EFI_BACKGROUND_BLACK);
	(void)co->ClearScreen(co);
	(void)co->EnableCursor(co, 1);

	puts16(st, u"\r\n\r\n");
	for (i = 0; i < sizeof(banner) / sizeof(banner[0]); i++) {
		teletype(st, banner[i], TTY_ART_US);
		puts16(st, u"\r\n");
	}
	puts16(st, u"\r\n\r\n");
	teletype(st, u"                      * * *  WELCOME TO THE MACHINE"
	    u"  * * *\r\n\r\n\r\n", TTY_TEXT_US);
	if (pinned_is_test)
		puts16(st, u"                       ** TEST KEY -- NOT FOR "
		    u"PRODUCTION **\r\n\r\n");
	else if (pinned_not_release)
		puts16(st, u"                       ** NIGHTLY KEY -- NOT A "
		    u"RELEASE **\r\n\r\n");
}

/* Stop for good: the power button is the way out. */
void
con_halt(void)
{
	for (;;)
		__asm__ volatile ("hlt");
}
