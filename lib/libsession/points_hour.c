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
 * points_hour.c -- a point's hour as text and back, "YYYYMMDDTHHZ": a
 * point's name, a copy's, swmtool's line and an answer's restore_hour,
 * with nothing else of the points' (mon_points.c) behind it.
 */

#include <string.h>
#include <time.h>

#include "lib/libsession/points_hour.h"

/* v, 0 to 10^n - 1, in n decimal digits at out. */
static void
points_digits(char *out, int v, int n)
{
	while (n-- > 0) {
		out[n] = (char)('0' + v % 10);
		v /= 10;
	}
}

int
points_hour(time_t t, char out[POINTS_HOUR_LEN + 1])
{
	struct tm	tm;

	out[0] = '\0';
	if (gmtime_r(&t, &tm) == NULL || tm.tm_year + 1900 < 1000 ||
	    tm.tm_year + 1900 > 9999)
		return (-1);
	points_digits(out, tm.tm_year + 1900, 4);
	points_digits(out + 4, tm.tm_mon + 1, 2);
	points_digits(out + 6, tm.tm_mday, 2);
	out[8] = 'T';
	points_digits(out + 9, tm.tm_hour, 2);
	out[11] = 'Z';
	out[POINTS_HOUR_LEN] = '\0';
	return (0);
}

int
points_hour_parse(const char *s, time_t *t)
{
	static const int	at[4] = { 0, 4, 6, 9 }, len[4] = { 4, 2, 2, 2 };
	char			back[POINTS_HOUR_LEN + 1];
	struct tm		tm;
	int			i, k, v[4];

	if (s == NULL || strlen(s) != POINTS_HOUR_LEN || s[8] != 'T' ||
	    s[11] != 'Z')
		return (-1);
	for (i = 0; i < 4; i++) {
		v[i] = 0;
		for (k = 0; k < len[i]; k++) {
			if (s[at[i] + k] < '0' || s[at[i] + k] > '9')
				return (-1);
			v[i] = v[i] * 10 + (s[at[i] + k] - '0');
		}
	}
	memset(&tm, 0, sizeof(tm));
	tm.tm_year = v[0] - 1900;
	tm.tm_mon = v[1] - 1;
	tm.tm_mday = v[2];
	tm.tm_hour = v[3];
	*t = timegm(&tm);
	/* timegm rolls 20261032 over to November: the text must come back. */
	if (points_hour(*t, back) != 0 || strcmp(back, s) != 0)
		return (-1);
	return (0);
}
