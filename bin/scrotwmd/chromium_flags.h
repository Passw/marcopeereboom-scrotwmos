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

#ifndef CHROMIUM_FLAGS_H
#define CHROMIUM_FLAGS_H

/*
 * The root's Chromium flags (fill root writes them: the screen's scale,
 * dark), which scrotwmd hands every spawn as CHROME_FLAGS: Void's
 * chromium reads it.  One line of at most CHROMIUM_FLAGS_MAX bytes.
 */
#define CHROMIUM_FLAGS_FILE	"/etc/scrotwmos/chromium-flags"
#define CHROMIUM_FLAGS_MAX	256

/*
 * 1 if line (no newline) is words joined by single spaces, each --name
 * or --name=value: name one or more of [a-z0-9-], value one or more of
 * [0-9.].  Else 0: nothing of it reaches a program.
 */
int	chromium_flags_ok(const char *line);

#endif
