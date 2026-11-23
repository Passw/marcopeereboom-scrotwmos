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
 * The firmware console, shared by the loaders: each boot wipes the
 * firmware logo to its look's screen and types the same banner.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_layout.h"

#define CHAR_CR		((CHAR16)0x000d)	/* Enter */
#define CHAR_BS		((CHAR16)0x0008)	/* Backspace */
#define CHAR_DEL	((CHAR16)0x007f)	/* Delete (some terminals) */

#define POLL_US		10000	/* key poll interval */
#define BLINK_POLLS	50	/* polls per cursor phase: 500 ms */
#define DRAIN_MAX	256	/* keys thrown away at most, per drain */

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
 * The console look: phosphor on black with a blinking cursor -- green, the
 * same machine as the compositor's lock screen (bin/swm-wl/wl_lock.c), or
 * byol's amber.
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
 * Wipe the screen (the firmware logo with it) to the look's color on
 * black, then type the banner.  With READY. the effect takes about 1.2
 * seconds.
 */
void
welcome(EFI_SYSTEM_TABLE *st, const struct con_look *look,
    const CHAR16 *warn)
{
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL	*co = st->ConOut;
	UINTN				 i;

	/* ClearScreen fills with the current background: color first. */
	(void)co->SetAttribute(co, look->attr);
	(void)co->ClearScreen(co);
	(void)co->EnableCursor(co, 1);

	puts16(st, u"\r\n\r\n");
	for (i = 0; i < sizeof(banner) / sizeof(banner[0]); i++) {
		teletype(st, banner[i], TTY_ART_US);
		puts16(st, u"\r\n");
	}
	puts16(st, u"\r\n\r\n");
	teletype(st, look->tag, TTY_TEXT_US);
	puts16(st, u"\r\n\r\n\r\n");
	if (warn != (const CHAR16 *)0) {
		puts16(st, warn);
		puts16(st, u"\r\n\r\n");
	}
}

/* The layout keys.wrap names (con_layout); NULL, US. */
static const struct keys_layout	*layout;

void
con_layout(const char *name)
{
	UINTN	n;

	for (n = 0; n < KEYS_LAYOUT_NAME_MAX && name[n] != '\0'; n++)
		;
	layout = n == 0 ? NULL : keys_layout_find(name, n);
}

/*
 * Read one line from the console into buf (NUL-terminated, at most
 * cap-1 bytes).  Enter ends the line; Backspace erases; keys with no
 * character (arrows, function keys) are ignored.  With echo, each
 * character is shown; without it (a password), nothing is -- and qemu
 * does not echo serial input either, so a no-echo line never reaches
 * the log.  Returns the byte length.
 *
 * While no key is waiting the firmware's cursor blinks: it is turned off
 * and on every BLINK_POLLS polls.  A key shows it solid again.
 */
UINTN
con_read_line(EFI_SYSTEM_TABLE *st, char *buf, UINTN cap, int echo)
{
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL	*co = st->ConOut;
	EFI_INPUT_KEY			 key;
	EFI_STATUS			 s;
	UINTN				 len = 0, polls = 0;
	UINT8				 on = 1;
	int				 c;

	(void)co->EnableCursor(co, on);
	for (;;) {
		s = st->ConIn->ReadKeyStroke(st->ConIn, &key);
		if (s == EFI_NOT_READY) {
			(void)st->BootServices->Stall(POLL_US);
			if (++polls == BLINK_POLLS) {
				polls = 0;
				on = !on;
				(void)co->EnableCursor(co, on);
			}
			continue;
		}
		if (s != EFI_SUCCESS)
			continue;
		polls = 0;
		if (!on) {
			on = 1;
			(void)co->EnableCursor(co, on);
		}
		if (key.UnicodeChar == CHAR_CR)
			break;
		if (key.UnicodeChar == CHAR_BS || key.UnicodeChar == CHAR_DEL) {
			if (len > 0) {
				len--;
				if (echo)
					puts16(st, u"\b \b");
			}
			continue;
		}
		if (key.UnicodeChar == 0)
			continue;		/* scancode-only key */
		/*
		 * Printable ASCII only (see the file header): reject control
		 * characters and anything above 0x7e rather than mask a UTF-16
		 * unit down to a wrong byte.  CR/BS/DEL were handled above.
		 * The firmware keys as US: the key read in the layout, one it
		 * types as no printable ASCII dropped.
		 */
		if (!keys_typeable(key.UnicodeChar) ||
		    (c = keys_layout_char(layout, key.UnicodeChar)) == 0)
			continue;
		if (len + 1 < cap) {
			buf[len++] = (char)c;
			if (echo)
				putc16(st, (CHAR16)c);
		}
		/* buffer full: drop extra characters silently */
	}
	buf[len] = '\0';
	puts16(st, u"\r\n");
	/*
	 * key held one input character at a time; at loop exit it is CR, not
	 * secret -- but wipe it so the single-buffer story stays provable and
	 * survives a future change to the exit condition.
	 */
	explicit_bzero(&key, sizeof(key));
	explicit_bzero(&c, sizeof(c));	/* the last character read */
	return (len);
}

/*
 * Throw away the keys waiting in the console's input: until it says none
 * are left, not at the first error a non-EDK2 firmware may return, and at
 * most DRAIN_MAX, so a stuck key or an injector cannot hold the stub here.
 */
void
con_drain(EFI_SYSTEM_TABLE *st)
{
	EFI_INPUT_KEY	key;
	UINTN		i;

	for (i = 0; i < DRAIN_MAX; i++)
		if (st->ConIn->ReadKeyStroke(st->ConIn, &key) == EFI_NOT_READY)
			break;
	explicit_bzero(&key, sizeof(key));
}

/* Stop for good: the power button is the way out. */
void
con_halt(void)
{
	for (;;)
		__asm__ volatile ("hlt");
}
