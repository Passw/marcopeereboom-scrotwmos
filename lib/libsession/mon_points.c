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
 * A home's local points: the pure rules (mon_points.h).  The hours are
 * UTC, so a change of zone or of summer time never makes two hours one
 * name.
 */

#include "lib/libsession/mon_points.h"

#include <string.h>

/* 1970-01-05, the first Monday: weeks are counted from it. */
#define POINTS_MONDAY0		(4 * 24 * 3600)
#define POINTS_WEEK		(7 * 24 * 3600)
#define POINTS_DAY		(24 * 3600)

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

enum points_room
points_room(uint64_t avail, uint64_t total)
{
	/* In hundredths, without the product overflowing. */
	if (total == 0 || avail < total / 100 * POINTS_FULL_PCT)
		return (POINTS_ROOM_FULL);
	if (avail < total / 100 * POINTS_LOW_PCT)
		return (POINTS_ROOM_LOW);
	return (POINTS_ROOM_OK);
}

/* The day or week t is in, counted on from the epoch's own. */
static long long
points_bucket(time_t t, int weekly)
{
	long long	s = (long long)t;

	if (weekly) {
		s -= POINTS_MONDAY0;
		return (s >= 0 ? s / POINTS_WEEK : -((-s + POINTS_WEEK - 1) /
		    POINTS_WEEK));
	}
	return (s >= 0 ? s / POINTS_DAY : -((-s + POINTS_DAY - 1) /
	    POINTS_DAY));
}

size_t
points_keep(const time_t *t, size_t n, time_t now, int *keep)
{
	size_t	i, j, kept = 0;

	for (i = 0; i < n; i++) {
		int	weekly;

		if (t[i] > now - POINTS_HOURLY) {
			keep[i] = 1;
			kept++;
			continue;
		}
		/* The newest of its day (or week): none newer in it. */
		weekly = t[i] <= now - POINTS_DAILY;
		keep[i] = 1;
		for (j = 0; j < n && keep[i]; j++) {
			if (j == i || t[j] <= t[i] || t[j] > now -
			    POINTS_HOURLY || (t[j] <= now - POINTS_DAILY) !=
			    weekly)
				continue;
			if (points_bucket(t[j], weekly) ==
			    points_bucket(t[i], weekly))
				keep[i] = 0;
		}
		kept += (size_t)keep[i];
	}
	return (kept);
}
