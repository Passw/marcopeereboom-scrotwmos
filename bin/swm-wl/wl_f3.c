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
 * wl_f3.c -- F3 log's words (wl_f3.h).
 */

#include "bin/swm-wl/wl_f3.h"

#include <stdio.h>
#include <string.h>

static const struct panel_key	f3_key_list[] = {
	{ "/", "filter", "show only lines with a word", F3_S_VIEW | F3_S_LOG },
	{ "b", "older boot", "show one boot older, 4 boots at most",
	    F3_S_VIEW | F3_S_LOG | F3_S_OLDER },
	{ "l", "this boot", "back to this boot", F3_S_VIEW | F3_S_PAST },
	{ "Esc", "clear", "typing filter: clear it", PANEL_S_PROMPT },
	{ "Enter", "keep", "typing filter: keep it", PANEL_S_PROMPT },
};

/* Typing a filter: Backspace, in the help page's columns. */
static const char *const	f3_note[] = {
	"Backspace    typing filter: erase last letter",
};

const struct panel_keys	f3_keys = { f3_key_list,
	    (int)(sizeof(f3_key_list) / sizeof(f3_key_list[0])), f3_note,
	    (int)(sizeof(f3_note) / sizeof(f3_note[0])),
	    PANEL_S_SCROLLS | PANEL_S_PROMPT };

int
f3_state_of(bool typing, bool ok, uint32_t total, uint32_t rows,
    uint32_t boot)
{
	int	state = F3_S_VIEW;

	if (typing)
		return (PANEL_S_PROMPT);
	if (ok)
		state |= F3_S_LOG;
	if (ok && total > rows)
		state |= PANEL_S_SCROLLS;
	if (boot + 1 < HELPER_LOG_BOOTS)
		state |= F3_S_OLDER;
	if (boot > 0)
		state |= F3_S_PAST;
	return (state);
}

void
f3_foot(char *raw, size_t len, uint32_t boot, uint32_t first, uint32_t n,
    uint32_t total, const char *match)
{
	size_t	at = 0;

	raw[0] = '\0';
	if (boot > 0)
		at = (size_t)snprintf(raw, len, "%u boot%s older   ", boot,
		    boot > 1 ? "s" : "");
	if (at < len && match[0] != '\0')
		at += (size_t)snprintf(raw + at, len - at, "filter \"%s\"   ",
		    match);
	if (at >= len)
		return;
	if (n > 0)
		(void)snprintf(raw + at, len - at, "lines %u-%u of %u", first,
		    first + n - 1, total);
	else
		(void)snprintf(raw + at, len - at, "no lines");
}
