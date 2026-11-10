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
 * The root's Chromium flags' shape (bin/scrotwmd/chromium_flags.c): what
 * fill root writes is taken; anything else, which a session's root could
 * hold, is not, so nothing of it reaches a program's CHROME_FLAGS.
 */

#include "bin/scrotwmd/chromium_flags.h"
#include "tally.h"

#include <string.h>

int
main(void)
{
	static const struct {
		const char	*line;
		int		 ok;
		const char	*what;
	} t[] = {
		{ "--force-device-scale-factor=1.5 --force-dark-mode", 1,
		    "fill root's, HiDPI and dark" },
		{ "--force-device-scale-factor=1.0", 1, "fill root's, light" },
		{ "--force-dark-mode", 1, "one word" },
		{ "", 0, "empty" },
		{ "--", 0, "no name" },
		{ "--=1", 0, "a value, no name" },
		{ "--a=", 0, "a name, an empty value" },
		{ "-- --x", 0, "an empty word" },
		{ "--a  --b", 0, "two spaces" },
		{ "--a ", 0, "a trailing space" },
		{ " --a", 0, "a leading space" },
		{ "-a", 0, "one dash" },
		{ "--A", 0, "upper case" },
		{ "--a=1x", 0, "a letter in a value" },
		{ "--a=1=2", 0, "two values" },
		{ "--a;rm", 0, "a shell character" },
		{ "--a\t--b", 0, "a tab" },
		{ "--user-data-dir=/tmp", 0, "a path" },
	};
	char	 big[CHROMIUM_FLAGS_MAX + 2];
	size_t	 i;

	tally_plan(sizeof(t) / sizeof(t[0]) + 2);
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		tally_check(chromium_flags_ok(t[i].line) == t[i].ok, "%s",
		    t[i].what);
	memset(big, 'a', sizeof(big));
	memcpy(big, "--", 2);
	big[CHROMIUM_FLAGS_MAX] = '\0';
	tally_check(chromium_flags_ok(big) == 1, "CHROMIUM_FLAGS_MAX bytes");
	big[CHROMIUM_FLAGS_MAX] = 'a';
	big[CHROMIUM_FLAGS_MAX + 1] = '\0';
	tally_check(chromium_flags_ok(big) == 0, "one byte more");
	return (tally_done());
}
