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

#ifndef LIBSESSION_POINTS_HOUR_H
#define LIBSESSION_POINTS_HOUR_H

#include <time.h>

/* "YYYYMMDDTHHZ": a point's hour, UTC, in its name and on swmtool's line. */
#define POINTS_HOUR_LEN		12

/*
 * The hour t falls in, as text, into out.  0, or -1 for a time gmtime
 * cannot take or a year not of four digits.
 */
int	points_hour(time_t t, char out[POINTS_HOUR_LEN + 1]);
/* s, exactly as points_hour writes one, into *t (the hour's start). */
int	points_hour_parse(const char *s, time_t *t);

#endif /* LIBSESSION_POINTS_HOUR_H */
