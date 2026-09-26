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
 * test_safe_text -- the sanitiser, case by case: what stands for itself,
 * what is escaped, and where a copy that does not fit stops.  Table
 * driven; each row names the line of safe_text.h it proves.  Held to
 * 100% lines and branches by make cover.
 */

#include "lib/libswm/safe_text.h"

#include <stdio.h>
#include <string.h>

struct row {
	const char	*why;
	const char	*src;
	size_t		 dstsz;
	const char	*want;
};

static const struct row	rows[] = {
	{ "printable ASCII stands for itself",
	    "wl_testapp", 64, "wl_testapp" },
	{ "a space and a tilde are the ends of printable",
	    " ~", 64, " ~" },
	{ "a backslash is escaped, so an escape is never forged",
	    "a\\x41", 64, "a\\x5cx41" },
	{ "ESC and the CSI after it are text",
	    "\x1b[2Jfake", 64, "\\x1b[2Jfake" },
	{ "a newline cannot start a forged log line",
	    "a\nlock: unlocked", 64, "a\\x0alock: unlocked" },
	{ "CR and TAB are escaped",
	    "\r\t", 64, "\\x0d\\x09" },
	{ "DEL is escaped",
	    "\x7f", 64, "\\x7f" },
	{ "high bytes, a bidi override among them, are escaped",
	    "\xe2\x80\xae", 64, "\\xe2\\x80\\xae" },
	{ "+@fg= passes unchanged: markup is the renderer's to turn off",
	    "+@fg=1;", 64, "+@fg=1;" },
	{ "+@bg= passes unchanged",
	    "+@bg=1;", 64, "+@bg=1;" },
	{ "+@stp; passes unchanged",
	    "+@stp;", 64, "+@stp;" },
	{ "++ passes unchanged",
	    "a++b", 64, "a++b" },
	{ "a NUL ends the text: C has nothing past it to escape",
	    "ab\0cd", 64, "ab" },
	{ "a NULL src is empty",
	    NULL, 64, "" },
	{ "an empty src is empty",
	    "", 64, "" },
	{ "a copy that does not fit stops at the last byte that does",
	    "abcdef", 4, "abc" },
	{ "one byte of room holds only the terminator",
	    "abc", 1, "" },
	{ "an escape that does not fit is not cut",
	    "ab\x1b", 6, "ab" },
	{ "an escape that just fits is kept",
	    "ab\x1b", 7, "ab\\x1b" },
};

int
main(void)
{
	char	buf[64];
	size_t	i;
	int	failures = 0;

	for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		memset(buf, 'Z', sizeof(buf));
		if (safe_text(buf, rows[i].dstsz, rows[i].src) != buf ||
		    strcmp(buf, rows[i].want) != 0) {
			printf("  FAIL: %s: got \"%s\"\n", rows[i].why, buf);
			failures++;
		} else
			printf("  PASS: %s\n", rows[i].why);
	}

	/* The longest: far more than fits, cut at the last byte that does. */
	{
		char	src[1024], want[64];

		memset(src, 'a', sizeof(src) - 1);
		src[sizeof(src) - 1] = '\0';
		memset(want, 'a', sizeof(want) - 1);
		want[sizeof(want) - 1] = '\0';
		if (strcmp(safe_text(buf, sizeof(buf), src), want) != 0) {
			printf("  FAIL: the longest is cut to fit\n");
			failures++;
		} else
			printf("  PASS: the longest is cut to fit\n");
	}

	/* A dstsz of 0 leaves dst untouched. */
	memset(buf, 'Z', sizeof(buf));
	if (safe_text(buf, 0, "abc") != buf || buf[0] != 'Z') {
		printf("  FAIL: a dstsz of 0 wrote into dst\n");
		failures++;
	} else
		printf("  PASS: a dstsz of 0 leaves dst untouched\n");

	printf("--- %zu cases, %d failed ---\n",
	    sizeof(rows) / sizeof(rows[0]) + 2, failures);
	return (failures != 0);
}
