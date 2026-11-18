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
 * The TOTP codes at the prompt (unlock.h, struct unlock_codes), byol's
 * and dom0's alike: the loader's code drawn, the login's checked.  The
 * clock is the RTC's, read as UTC (efi.h, EFI_TIME).
 */
#include "unlock.h"

/* The RTC's time, read as UTC (efi.h, EFI_TIME): 0 with *now, or -1. */
static int
rtc_now(EFI_SYSTEM_TABLE *st, uint64_t *now)
{
	EFI_TIME	tm;

	if (st->RuntimeServices->GetTime(&tm, (VOID *)0) != EFI_SUCCESS)
		return (-1);
	*now = keys_totp_time(tm.Year, tm.Month, tm.Day, tm.Hour, tm.Minute,
	    tm.Second);
	return (0);
}

int
totp_ok(EFI_SYSTEM_TABLE *st, const uint8_t *login, const char *typed)
{
	uint64_t	now;

	return (rtc_now(st, &now) == 0 &&
	    keys_totp_check(login, typed, now));
}

/* Each mark in line, right to left, a decimal digit of v, the lowest first. */
static void
digits(CHAR16 *line, CHAR16 mark, uint32_t v)
{
	CHAR16	*p;

	for (p = line; *p != 0; p++)
		;
	while (p-- > line)
		if (*p == mark) {
			*p = (CHAR16)(u'0' + v % 10);
			v /= 10;
		}
}

/* In line, c is a digit of the code, s of the seconds left. */
void
totp_show(EFI_SYSTEM_TABLE *st, const uint8_t *loader)
{
	uint64_t	now;
	CHAR16		line[] = u"LOADER CODE ccc ccc  ssS\r\n";

	if (rtc_now(st, &now) != 0) {
		puts16(st, u"?TOTP ERROR -- no clock\r\n");
		return;
	}
	digits(line, u'c', keys_totp(loader, now));
	digits(line, u's', (uint32_t)(KEYS_TOTP_STEP - now % KEYS_TOTP_STEP));
	puts16(st, line);
	puts16(st, u"NOTE: if authenticator does not match boot has been "
	    u"tampered with.\r\n"
	    u"NOTE: hit enter to refresh loader code.\r\n\r\n");
}
