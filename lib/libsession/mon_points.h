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

#ifndef _MON_POINTS_H_
#define _MON_POINTS_H_

/*
 * mon_points -- a home's local points (doc/design-timemachine.md).  The
 * pure rules: a point's hour as its name has it, the store's room for
 * one, and which points the thinning keeps.  No disk, no clock: the
 * caller passes the times.
 */

#include <stddef.h>
#include <stdint.h>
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

/*
 * The store's room, from statvfs's f_bavail and f_blocks: under 5% free
 * no new point (LOW), under 1% every point goes (FULL).
 */
#define POINTS_LOW_PCT		5
#define POINTS_FULL_PCT		1
enum points_room {
	POINTS_ROOM_OK,
	POINTS_ROOM_LOW,
	POINTS_ROOM_FULL
};
enum points_room	points_room(uint64_t avail, uint64_t total);

/*
 * The thinning: of the n points at hours t[] (any order, each one once),
 * keep[i] is set for those kept at now: every point of the last 24
 * hours (and any after now: a clock set back), the newest of each UTC
 * day of the last 7 days, and the newest of each week (Monday to Sunday,
 * UTC) before that.  Returns how many are kept.
 */
#define POINTS_HOURLY		(24 * 3600)
#define POINTS_DAILY		(7 * 24 * 3600)
size_t	points_keep(const time_t *t, size_t n, time_t now, int *keep);

#endif /* _MON_POINTS_H_ */
