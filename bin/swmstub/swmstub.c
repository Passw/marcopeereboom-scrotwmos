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
 * swmstub: the scrotwmos M6 appliance boot stub.
 *
 * The signed, measured EFI stub that will prompt username + password,
 * unwrap keys.wrap, derive a per-world boot blob's filename and key,
 * authenticate-and-decrypt it, and chainload it -- with no filesystem
 * code of its own (it reads files off the ESP FAT through the firmware).
 *
 * The credential prompt: username (echoed) and password
 * (no echo, the OpenBSD getpass idiom), read off the firmware console.
 * Pre-ExitBootServices there is no mlock, no dumpable flag, no process
 * teardown to lean on, so the whole secret discipline reduces to one
 * rule: the password lives in a single buffer and is wiped the instant
 * we are done with it.  The crypto that consumes it lands in a later
 * slice; here we prove capture and the wipe.
 *
 * One residual we cannot close and do not pretend to: the firmware's own
 * console input implementation buffered every keystroke in its memory,
 * which the stub cannot reach or wipe before ExitBootServices.  That is
 * an accepted boundary of a pre-boot credential prompt, not a leak this
 * code can fix.
 *
 * Credentials are ASCII.  The stub and the installer must derive the
 * same key bytes from the same typed password; non-ASCII input invites a
 * Unicode-normalization mismatch (one glyph, two byte strings, no
 * unlock), so the console accepts only printable ASCII and ignores the
 * rest.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

#define USER_MAX	64
#define PASS_MAX	128

#define CHAR_CR		((CHAR16)0x000d)	/* Enter */
#define CHAR_BS		((CHAR16)0x0008)	/* Backspace */
#define CHAR_DEL	((CHAR16)0x007f)	/* Delete (some terminals) */

/* The firmware entry point; no C caller, so declare it to satisfy
 * -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static void
puts16(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

static void
putc16(EFI_SYSTEM_TABLE *st, CHAR16 c)
{
	CHAR16	s[2];

	s[0] = c;
	s[1] = 0;
	st->ConOut->OutputString(st->ConOut, s);
}

/* Echo a captured ASCII string back as UTF-16 (used for the non-secret
 * username only). */
static void
puts_ascii(EFI_SYSTEM_TABLE *st, const char *s)
{
	while (*s != '\0')
		putc16(st, (CHAR16)(unsigned char)*s++);
}

/* Print an unsigned decimal. */
static void
puts_uint(EFI_SYSTEM_TABLE *st, UINTN v)
{
	char	buf[21];		/* 2^64 is 20 digits + NUL */
	int	i = (int)sizeof(buf) - 1;

	buf[i] = '\0';
	if (v == 0)
		buf[--i] = '0';
	while (v > 0) {
		buf[--i] = (char)('0' + (v % 10));
		v /= 10;
	}
	puts_ascii(st, buf + i);
}

/*
 * Read one line from the console into buf (NUL-terminated, at most
 * cap-1 bytes).  Enter ends the line; Backspace erases; keys with no
 * character (arrows, function keys) are ignored.  With echo, each
 * character is shown; without it (a password), nothing is -- and qemu
 * does not echo serial input either, so a no-echo line never reaches
 * the log.  Returns the byte length.
 */
static UINTN
read_line(EFI_SYSTEM_TABLE *st, char *buf, UINTN cap, int echo)
{
	EFI_INPUT_KEY	key;
	EFI_STATUS	s;
	UINTN		len = 0;

	for (;;) {
		s = st->ConIn->ReadKeyStroke(st->ConIn, &key);
		if (s == EFI_NOT_READY) {
			__asm__ volatile ("pause");
			continue;
		}
		if (s != EFI_SUCCESS)
			continue;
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
		 */
		if (key.UnicodeChar < 0x20 || key.UnicodeChar > 0x7e)
			continue;
		if (len + 1 < cap) {
			buf[len++] = (char)key.UnicodeChar;
			if (echo)
				putc16(st, key.UnicodeChar);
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
	return len;
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	void		*keys;
	struct keys_wrap kw;
	UINTN		 keys_len;
	EFI_STATUS	 s;
	int		 rc;
	uint8_t		 master[KEYS_MASTER_LEN];
	char		 user[USER_MAX];
	char		 pass[PASS_MAX];

	rt_init(st->BootServices);	/* the firmware-pool heap libkeys uses */

	puts16(st, u"swmstub: scrotwmos boot stub\r\n");

	/*
	 * Read the key container off the ESP through the firmware.  It holds
	 * only wrapped (ciphertext) key material -- not a secret in the clear
	 * -- so no wipe is owed here; the unwrapped master in the crypto slice
	 * will be.  Without it there is nothing to unlock, so a failure halts.
	 */
	s = esp_read(image, st, u"keys.wrap", &keys, &keys_len);
	if (s != EFI_SUCCESS) {
		puts16(st, u"swmstub: cannot read keys.wrap\r\n");
		for (;;)
			__asm__ volatile ("hlt");
	}
	puts16(st, u"swmstub: keys.wrap ");
	puts_uint(st, keys_len);
	puts16(st, u" bytes\r\n");

	/* Parse the container into kw, then release the raw buffer. */
	if (keys_deserialize(&kw, keys, keys_len) != 0) {
		st->BootServices->FreePool(keys);
		puts16(st, u"swmstub: keys.wrap is corrupt\r\n");
		for (;;)
			__asm__ volatile ("hlt");
	}
	st->BootServices->FreePool(keys);

	puts16(st, u"username: ");
	(void)read_line(st, user, sizeof(user), 1);
	puts16(st, u"password: ");
	(void)read_line(st, pass, sizeof(pass), 0);

	/*
	 * Unwrap the master with the typed credential.  The password goes
	 * straight into keys_unwrap -- no intermediate copy (keys_unwrap wipes
	 * the KEK it derives) -- and is wiped the instant unwrap returns,
	 * whether it succeeded or not.  keys_unwrap returns the slot index on
	 * success or -1; the username selects the world, so a wrong username
	 * and a wrong password are the same "unlock failed", by design.
	 */
	rc = keys_unwrap(&kw, user, pass, master);
	explicit_bzero(pass, sizeof(pass));

	if (rc < 0) {
		puts16(st, u"swmstub: unlock failed\r\n");
		/*
		 * master is provably all-zero here (keys_unwrap zeroes it on
		 * failure), but wipe it unconditionally so the invariant is
		 * structural, not a property of code two libraries away.
		 */
		explicit_bzero(master, sizeof(master));
		stack_wipe();
		for (;;)
			__asm__ volatile ("hlt");
	}

	/*
	 * The master is live.  XXX derive this world's boot blob from it
	 * and chainloads; here we prove the unlock, then wipe it -- the master
	 * never outlives its use.  The username is not a secret.
	 */
	puts16(st, u"swmstub: unlocked, world '");
	puts_ascii(st, user);
	puts16(st, u"'\r\n");
	explicit_bzero(master, sizeof(master));

	/*
	 * Scrub the crypto's stack window before we ever leave for another
	 * stage: bcrypt left a password-equivalent (SHA512(password)) on it,
	 * and ExitBootServices would hand that memory to the OS.
	 *
	 * INVARIANT: when the halt loop below becomes derive-blob ->
	 * load -> ExitBootServices -> chainload, that master-consuming work
	 * runs on this same stack region AFTER this point.  stack_wipe() and
	 * the master wipe must then MOVE to immediately before
	 * ExitBootServices -- no secret-touching code may run between the
	 * final stack_wipe() and ExitBootServices, or the scrub stops
	 * covering the memory the OS actually inherits.
	 */
	stack_wipe();

	for (;;)
		__asm__ volatile ("hlt");
}
