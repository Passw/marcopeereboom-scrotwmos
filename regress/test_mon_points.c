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
 * test_mon_points -- a home's local points, the pure rules
 * (lib/libsession/mon_points.c; doc/design-timemachine.md, build order
 * 2): the hour's text and its strict parse; the store's room at 5% and
 * 1%; the thinning's keep set over hours, days and weeks, and a clock
 * set back; the ranges a copy writes (doc/design-timemachine-place.md):
 * a whole copy's data, a clone unchanged, one block written, a hole
 * punched, a grown size, a file not a clone.  The clones need reflink
 * where this binary is; without it they say SKIP.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* fallocate */
#endif

#include "lib/libsession/mon_points.h"

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <linux/falloc.h>	/* FALLOC_FL_PUNCH_HOLE */
#include <linux/fs.h>		/* FICLONE */

#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tally.h"

#define HOUR	3600
#define DAY	(24 * HOUR)
/* 2026-10-23T14:00:00Z, a Friday. */
#define NOW	((time_t)1792764000)

static void
test_hour(void)
{
	char	h[POINTS_HOUR_LEN + 1];
	time_t	t;

	tally_check(points_hour(NOW, h) == 0 && strcmp(h, "20261023T14Z") == 0,
	    "hour: 2026-10-23 14:00 UTC is 20261023T14Z");
	tally_check(points_hour(NOW + HOUR - 1, h) == 0 &&
	    strcmp(h, "20261023T14Z") == 0, "hour: 14:59:59 is still 14");
	tally_check(points_hour_parse("20261023T14Z", &t) == 0 && t == NOW,
	    "parse: back to the hour's start");
	tally_check(points_hour_parse("20261023T24Z", &t) == -1 &&
	    points_hour_parse("20261032T14Z", &t) == -1 &&
	    points_hour_parse("20260229T00Z", &t) == -1 &&
	    points_hour_parse("20280229T00Z", &t) == 0,
	    "parse: hour 24, day 32 and a 29 February not leap refused");
	tally_check(points_hour_parse("20261023T14", &t) == -1 &&
	    points_hour_parse("20261023T14Z ", &t) == -1 &&
	    points_hour_parse("2026102XT14Z", &t) == -1 &&
	    points_hour_parse("20261023 14Z", &t) == -1 &&
	    points_hour_parse("+2026102T14Z", &t) == -1 &&
	    points_hour_parse(NULL, &t) == -1,
	    "parse: short, long, a letter, no T, a sign, NULL refused");
}

static void
test_room(void)
{
	tally_check(points_room(50, 1000) == POINTS_ROOM_OK,
	    "room: 5%% free takes a point");
	tally_check(points_room(49, 1000) == POINTS_ROOM_LOW,
	    "room: under 5%% takes none");
	tally_check(points_room(10, 1000) == POINTS_ROOM_LOW &&
	    points_room(9, 1000) == POINTS_ROOM_FULL,
	    "room: under 1%% every point goes");
	tally_check(points_room(0, 0) == POINTS_ROOM_FULL,
	    "room: a store of no size is full");
	tally_check(points_room(UINT64_MAX / 2, UINT64_MAX) == POINTS_ROOM_OK,
	    "room: no overflow at the top");
}

/*
 * POINTS_WEEKS weekly points kept at most: a point a week for 120 weeks
 * before the daily tier, the newest 104 kept, the oldest 16 not.
 */
static void
test_keep_weeks(void)
{
	static time_t	t[200];
	static int	keep[200];
	size_t		n = 0, i, kept;
	int		ok = 1;

	for (i = 0; i < 120; i++)
		t[n++] = NOW - 8 * DAY - (time_t)i * 7 * DAY;
	kept = points_keep(t, n, NOW, keep);
	for (i = 0; i < n; i++)
		ok = ok && keep[i] == (i < POINTS_WEEKS);
	tally_check(kept == POINTS_WEEKS && ok,
	    "keep: %d weekly at most, the newest; the oldest go",
	    POINTS_WEEKS);
	/*
	 * The newest never goes: a root unchanged since its one point, three
	 * years ago (doc/design-points-later.md, D), keeps it.
	 */
	t[0] = NOW - 3 * 365 * DAY;
	tally_check(points_keep(t, 1, NOW, keep) == 1 && keep[0] == 1,
	    "keep: a lone point three years old, the newest, kept");
}

static void
test_keep(void)
{
	time_t	t[64];
	int	keep[64];
	size_t	n = 0, i, kept;
	int	ok;

	/* Every hour of the last 24: all kept. */
	for (i = 0; i < 24; i++)
		t[n++] = NOW - (time_t)i * HOUR;
	kept = points_keep(t, n, NOW, keep);
	tally_check(kept == 24, "keep: every point of the last 24 hours");

	/* Three a day for the six days before: one a day, the newest. */
	for (i = 1; i <= 6; i++) {
		t[n++] = NOW - (time_t)i * DAY - 2 * HOUR;	/* 12:00 */
		t[n++] = NOW - (time_t)i * DAY - 6 * HOUR;	/* 08:00 */
		t[n++] = NOW - (time_t)i * DAY - 10 * HOUR;	/* 04:00 */
	}
	kept = points_keep(t, n, NOW, keep);
	ok = kept == 24 + 6;
	for (i = 24; i < n; i++)
		ok = ok && keep[i] == ((i - 24) % 3 == 0);
	tally_check(ok,
	    "keep: the newest of each of the days before, no other");

	/*
	 * Weeks before, Monday to Sunday: 10-12 alone in its week; 10-10
	 * and 10-05 in one, the Saturday newer; 10-03 and 10-01 in one.
	 */
	t[n++] = NOW - 11 * DAY;	/* Monday 2026-10-12 */
	t[n++] = NOW - 13 * DAY + HOUR;	/* Saturday 2026-10-10 */
	t[n++] = NOW - 18 * DAY;	/* Monday 2026-10-05 */
	t[n++] = NOW - 20 * DAY;	/* Saturday 2026-10-03 */
	t[n++] = NOW - 22 * DAY;	/* Thursday 2026-10-01 */
	kept = points_keep(t, n, NOW, keep);
	tally_check(kept == 24 + 6 + 3 && keep[n - 5] == 1 &&
	    keep[n - 4] == 1 &&
	    keep[n - 3] == 0 && keep[n - 2] == 1 && keep[n - 1] == 0,
	    "keep: the newest of each week before, Monday to Sunday");

	/*
	 * The tiers' edges: a point a second inside the last 24 hours is
	 * hourly (kept beside a newer of its day); one at 24 hours exactly
	 * is not; one inside 7 days is daily, at 7 days weekly.
	 */
	{
		time_t	e[4];
		int	ek[4];

		e[0] = NOW - DAY + 1;		/* hourly */
		e[1] = NOW - DAY + 1 - HOUR;	/* hourly too */
		(void)points_keep(e, 2, NOW, ek);
		ok = ek[0] && ek[1];
		e[0] = NOW - DAY;		/* daily, the newest of its day */
		e[1] = NOW - DAY - HOUR;	/* daily, an older of that day */
		(void)points_keep(e, 2, NOW, ek);
		/* NOW is 14:00 UTC: the two are of one day. */
		ok = ok && ek[0] && !ek[1];
		e[0] = NOW - 7 * DAY + 1;	/* daily: alone in its tier */
		e[1] = NOW - 7 * DAY;		/* weekly */
		e[2] = NOW - 7 * DAY - HOUR;	/* weekly, an older */
		(void)points_keep(e, 3, NOW, ek);
		ok = ok && ek[0] && ek[1] && !ek[2];
		tally_check(ok,
		    "keep: the tiers' edges, 24 hours and 7 days, exact");
	}

	/* Thirteen weeks back, a point a week: every one kept. */
	{
		time_t	e[13];
		int	ek[13];

		for (i = 0; i < 13; i++)
			e[i] = NOW - 8 * DAY - (time_t)i * 7 * DAY;
		ok = points_keep(e, 13, NOW, ek) == 13;
		tally_check(ok,
		    "keep: a point a week, thirteen weeks back, all kept");
	}

	/* A clock set back: a point after now is kept. */
	t[0] = NOW + 5 * HOUR;
	(void)points_keep(t, n, NOW, keep);
	tally_check(keep[0] == 1,
	    "keep: a point after now (clock set back) kept");

	tally_check(points_keep(t, 0, NOW, keep) == 0,
	    "keep: no points, none kept");
}

/* A stand-in for keys_point_name: the label and the hour, readable. */
static int
fake_name(const void *arg, const char *label, const char *hour,
    char out[POINTS_NAME_LEN + 1])
{
	if (strcmp(label, "bad") == 0 || (arg != NULL && strcmp(arg,
	    "key") != 0))
		return (-1);
	(void)snprintf(out, POINTS_NAME_LEN + 1, "%s-%s", label, hour);
	return (0);
}

/*
 * More points than one list holds (POINTS_MAX + 88): paged as the
 * deleters page (world_points_del, monitor_points_drop), older each
 * page, every one is found once.
 */
#define FIND_MANY	(POINTS_MAX + 88)
static void
test_find_pages(const char *self)
{
	static struct points_found	f[POINTS_MAX];
	char				d[PATH_MAX], b[PATH_MAX];
	char				h[POINTS_HOUR_LEN + 1];
	char				nm[POINTS_NAME_LEN + 1];
	time_t				to = points_top(NOW);
	long				n, total = 0, i;
	int				sfd, fd, pages = 0, ok = 1;

	(void)snprintf(b, sizeof(b), "%s", self);
	(void)snprintf(d, sizeof(d), "%s/points-pages.XXXXXX", dirname(b));
	if (mkdtemp(d) == NULL || (sfd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		tally_check(0, "pages: a scratch store");
		return;
	}
	for (i = 0; i < FIND_MANY; i++) {
		(void)points_hour(NOW - (time_t)i * HOUR, h);
		(void)snprintf(nm, sizeof(nm), "h-%s", h);
		if ((fd = openat(sfd, nm, O_CREAT | O_WRONLY, 0600)) >= 0)
			(void)close(fd);
	}
	do {
		n = points_find(sfd, fake_name, NULL, "h", NOW - FIND_MANY *
		    HOUR, to, f, POINTS_MAX);
		ok = ok && n >= 0 && (n == 0 || f[0].hour == NOW - total *
		    HOUR);
		if (n > 0) {
			total += n;
			to = f[n - 1].hour - HOUR;
		}
		pages++;
	} while (n == POINTS_MAX && pages < 4);
	tally_check(ok && total == FIND_MANY && pages == 2, "pages: past "
	    "POINTS_MAX, two pages find every point once, newest first");
	for (i = 0; i < FIND_MANY; i++) {
		(void)points_hour(NOW - (time_t)i * HOUR, h);
		(void)snprintf(nm, sizeof(nm), "h-%s", h);
		(void)unlinkat(sfd, nm, 0);
	}
	(void)close(sfd);
	(void)rmdir(d);
}

static void
test_find(const char *self)
{
	struct points_found	f[8];
	char			d[PATH_MAX], b[PATH_MAX];
	char			ah[POINTS_HOUR_LEN + 1];
	char			an[POINTS_NAME_LEN + 1];
	int			sfd, fd;
	long			n;

	(void)snprintf(b, sizeof(b), "%s", self);
	(void)snprintf(d, sizeof(d), "%s/points-find.XXXXXX", dirname(b));
	if (mkdtemp(d) == NULL || (sfd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		tally_check(0, "find: a scratch store");
		return;
	}
	/* Points at 14:00 and 11:00; another home's at 13:00; a dir. */
	fd = openat(sfd, "h-20261023T14Z", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	fd = openat(sfd, "h-20261023T11Z", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	fd = openat(sfd, "o-20261023T13Z", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	(void)mkdirat(sfd, "h-20261023T12Z", 0700);
	n = points_find(sfd, fake_name, NULL, "h", NOW - 5 * HOUR, NOW + 1800,
	    f, 8);
	tally_check(n == 2 && f[0].hour == NOW && f[1].hour == NOW - 3 * HOUR &&
	    strcmp(f[0].name, "h-20261023T14Z") == 0,
	    "find: its home's points, newest first, not a dir, no other's");
	tally_check(points_find(sfd, fake_name, NULL, "h", NOW - 5 * HOUR, NOW,
	    f,
	    1) == 1 && f[0].hour == NOW, "find: at most max");
	tally_check(points_find(sfd, fake_name, NULL, "bad", NOW - HOUR, NOW, f,
	    8) == -1, "find: a name refused, -1");
	tally_check(points_find(sfd, fake_name, "key", "h", NOW - 5 * HOUR, NOW,
	    f,
	    8) == 2 && points_find(sfd, fake_name, "other", "h", NOW - HOUR,
	    NOW, f, 8) == -1, "find: the caller's arg given to its name");
	/* A clock 400 days ahead named one: points_top reaches it. */
	(void)points_hour(NOW + (time_t)POINTS_AHEAD, ah);
	(void)snprintf(an, sizeof(an), "h-%s", ah);
	fd = openat(sfd, an, O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	tally_check(points_top(NOW) ==
	    NOW + (time_t)(POINTS_AHEAD + POINTS_HOURLY) &&
	    points_find(sfd, fake_name, NULL, "h", NOW - 5 * HOUR,
	    points_top(NOW), f, 8) == 3 && f[0].hour == NOW +
	    (time_t)POINTS_AHEAD, "find: to points_top, a point named "
	    "POINTS_AHEAD ahead found");
	(void)unlinkat(sfd, an, 0);
	(void)unlinkat(sfd, "h-20261023T14Z", 0);
	(void)unlinkat(sfd, "h-20261023T11Z", 0);
	(void)unlinkat(sfd, "o-20261023T13Z", 0);
	(void)unlinkat(sfd, "h-20261023T12Z", AT_REMOVEDIR);
	(void)close(sfd);
	(void)rmdir(d);
}

/* A scratch points directory beside self, open as *fd; 0, or -1 said. */
static int
list_dir(const char *self, const char *what, char *d, size_t dlen, int *fd)
{
	char	b[PATH_MAX];

	(void)snprintf(b, sizeof(b), "%s", self);
	(void)snprintf(d, dlen, "%s/points-%s.XXXXXX", dirname(b), what);
	if (mkdtemp(d) == NULL || (*fd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		tally_check(0, "list: a scratch points directory");
		return (-1);
	}
	return (0);
}

static void
list_touch(int fd, const char *name)
{
	int	f;

	if ((f = openat(fd, name, O_CREAT | O_WRONLY | O_CLOEXEC, 0600)) >= 0)
		(void)close(f);
}

/*
 * A session's points directory: the hour names alone, newest first, at
 * most max (the newest), to for a page; not a .part, a link, a
 * directory, a name not an hour, nor an hour that is not one.
 */
static void
test_list(const char *self)
{
	struct points_found	f[8];
	char			d[PATH_MAX];
	int			fd;

	if (list_dir(self, "list", d, sizeof(d), &fd) != 0)
		return;
	/* Out of order on purpose: the list sorts. */
	list_touch(fd, "20261023T11Z");
	list_touch(fd, "20261023T14Z");
	list_touch(fd, "20261023T12Z");
	list_touch(fd, "20261023T13Z.part");
	list_touch(fd, "20261032T00Z");		/* no such day */
	list_touch(fd, "anchor");
	(void)mkdirat(fd, "20261023T10Z", 0700);
	(void)symlinkat("20261023T14Z", fd, "20261023T09Z");
	tally_check(points_list(fd, points_top(NOW), f, 8) == 3 &&
	    f[0].hour == NOW && f[1].hour == NOW - 2 * HOUR &&
	    f[2].hour == NOW - 3 * HOUR &&
	    strcmp(f[0].name, "20261023T14Z") == 0 &&
	    strcmp(f[2].name, "20261023T11Z") == 0,
	    "list: the hours alone, newest first; no .part, day 32, other "
	    "name, directory or link");
	tally_check(points_list(fd, points_top(NOW), f, 2) == 2 &&
	    f[0].hour == NOW && f[1].hour == NOW - 2 * HOUR,
	    "list: at most max, the newest of them");
	tally_check(points_list(fd, NOW - HOUR, f, 8) == 2 &&
	    f[0].hour == NOW - 2 * HOUR, "list: to, a page's end");
	tally_check(points_list(fd, points_top(NOW), f, 0) == -1,
	    "list: no room, -1");
	(void)unlinkat(fd, "20261023T11Z", 0);
	(void)unlinkat(fd, "20261023T14Z", 0);
	(void)unlinkat(fd, "20261023T12Z", 0);
	(void)unlinkat(fd, "20261023T13Z.part", 0);
	(void)unlinkat(fd, "20261032T00Z", 0);
	(void)unlinkat(fd, "anchor", 0);
	(void)unlinkat(fd, "20261023T10Z", AT_REMOVEDIR);
	(void)unlinkat(fd, "20261023T09Z", 0);
	(void)close(fd);
	(void)rmdir(d);
}

/*
 * More points than one list holds (POINTS_MAX + 88), in readdir's order:
 * paged as the deleters page, older each page, every one found once.
 */
static void
test_list_pages(const char *self)
{
	static struct points_found	f[POINTS_MAX];
	char				d[PATH_MAX];
	char				h[POINTS_HOUR_LEN + 1];
	time_t				to = points_top(NOW);
	long				n, total = 0, i;
	int				fd, pages = 0, ok = 1;

	if (list_dir(self, "list-pages", d, sizeof(d), &fd) != 0)
		return;
	for (i = 0; i < FIND_MANY; i++) {
		(void)points_hour(NOW - (time_t)((i * 7) % FIND_MANY) * HOUR,
		    h);
		list_touch(fd, h);
	}
	do {
		n = points_list(fd, to, f, POINTS_MAX);
		ok = ok && n >= 0 && (n == 0 || f[0].hour == NOW - total *
		    HOUR);
		if (n > 0) {
			total += n;
			to = f[n - 1].hour - HOUR;
		}
		pages++;
	} while (n == POINTS_MAX && pages < 4);
	tally_check(ok && total == FIND_MANY && pages == 2, "list: past "
	    "POINTS_MAX, two pages list every point once, newest first");
	for (i = 0; i < FIND_MANY; i++) {
		(void)points_hour(NOW - (time_t)i * HOUR, h);
		(void)unlinkat(fd, h, 0);
	}
	(void)close(fd);
	(void)rmdir(d);
}

/*
 * The flat store's points moved into a session's directory: each to its
 * hour, the anchor to POINTS_ANCHOR and its .new removed, another home's
 * left; a point already there never replaced; a second move (a power cut
 * part way, then the next boot) moves the rest, the moved ones once.
 */
static void
test_move(const char *self)
{
	struct points_found	f[8];
	char			d[PATH_MAX], t[PATH_MAX + 4];
	int			sfd, tfd, fd;
	ssize_t			n;
	char			b[8];

	if (list_dir(self, "move", d, sizeof(d), &sfd) != 0)
		return;
	(void)snprintf(t, sizeof(t), "%s/tt", d);
	if (mkdir(t, 0700) != 0 || (tfd = open(t, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		tally_check(0, "move: a scratch session directory");
		return;
	}
	list_touch(sfd, "h-20261023T14Z");
	list_touch(sfd, "h-20261023T11Z");
	list_touch(sfd, "o-20261023T13Z");	/* another home's */
	list_touch(sfd, "h-anchor");
	list_touch(sfd, "h-anchor.new");
	/* The hour 12's there already (a point since): never replaced. */
	list_touch(sfd, "h-20261023T12Z");
	if ((fd = openat(tfd, "20261023T12Z", O_CREAT | O_WRONLY, 0600)) >= 0) {
		(void)write(fd, "new", 3);
		(void)close(fd);
	}
	tally_check(points_move(sfd, tfd, fake_name, NULL, "h", "h-anchor",
	    NOW - 5 * HOUR, f, 2) == 2 &&
	    faccessat(tfd, "20261023T14Z", F_OK, 0) == 0 &&
	    faccessat(tfd, "20261023T11Z", F_OK, 0) == 0 &&
	    faccessat(sfd, "h-20261023T14Z", F_OK, 0) != 0 &&
	    faccessat(sfd, "h-20261023T11Z", F_OK, 0) != 0 &&
	    faccessat(tfd, POINTS_ANCHOR, F_OK, 0) == 0 &&
	    faccessat(sfd, "h-anchor", F_OK, 0) != 0 &&
	    faccessat(sfd, "h-anchor.new", F_OK, 0) != 0 &&
	    faccessat(sfd, "o-20261023T13Z", F_OK, 0) == 0,
	    "move: each point to its hour, a page at a time, the anchor to "
	    "anchor, its .new gone, another home's left");
	n = -1;
	if ((fd = openat(tfd, "20261023T12Z", O_RDONLY)) >= 0) {
		n = read(fd, b, sizeof(b));
		(void)close(fd);
	}
	tally_check(n == 3 && faccessat(sfd, "h-20261023T12Z", F_OK, 0) == 0,
	    "move: a point there already is not replaced, the flat one kept");
	/* The next boot's: what is left of this home's moves, nothing twice. */
	(void)unlinkat(sfd, "h-20261023T12Z", 0);
	list_touch(sfd, "h-20261023T10Z");
	tally_check(points_move(sfd, tfd, fake_name, NULL, "h", "h-anchor",
	    NOW - 5 * HOUR, f, 8) == 1 &&
	    points_list(tfd, points_top(NOW), f, 8) == 4,
	    "move: again, the rest alone");
	tally_check(points_move(sfd, tfd, fake_name, NULL, "bad", NULL,
	    NOW - HOUR, f, 8) == -1, "move: a name refused, -1");
	(void)unlinkat(sfd, "o-20261023T13Z", 0);
	(void)unlinkat(tfd, "20261023T14Z", 0);
	(void)unlinkat(tfd, "20261023T12Z", 0);
	(void)unlinkat(tfd, "20261023T11Z", 0);
	(void)unlinkat(tfd, "20261023T10Z", 0);
	(void)unlinkat(tfd, POINTS_ANCHOR, 0);
	(void)close(tfd);
	(void)rmdir(t);
	(void)close(sfd);
	(void)rmdir(d);
}

/* The oldest modify time of the store and its files; a .part not one. */
static void
test_oldest(const char *self)
{
	struct timespec	ts[2], got;
	char		d[PATH_MAX], b[PATH_MAX];
	int		sfd, fd, ok;

	(void)snprintf(b, sizeof(b), "%s", self);
	(void)snprintf(d, sizeof(d), "%s/points-oldest.XXXXXX", dirname(b));
	if (mkdtemp(d) == NULL || (sfd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		tally_check(0, "oldest: a scratch store");
		return;
	}
	fd = openat(sfd, "a", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	fd = openat(sfd, "b.part", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	ts[0].tv_nsec = ts[1].tv_nsec = 0;
	ts[0].tv_sec = ts[1].tv_sec = NOW - HOUR;
	(void)utimensat(sfd, "a", ts, 0);
	ts[0].tv_sec = ts[1].tv_sec = NOW - 9 * HOUR;
	(void)utimensat(sfd, "b.part", ts, 0);
	ts[0].tv_sec = ts[1].tv_sec = NOW;
	(void)futimens(sfd, ts);
	ok = points_oldest(sfd, &got) == 0 && got.tv_sec == NOW - HOUR;
	ts[0].tv_sec = ts[1].tv_sec = NOW - 2 * HOUR;
	(void)futimens(sfd, ts);
	tally_check(ok && points_oldest(sfd, &got) == 0 && got.tv_sec ==
	    NOW - 2 * HOUR, "oldest: a file's or the store's, a .part not");
	(void)unlinkat(sfd, "a", 0);
	(void)unlinkat(sfd, "b.part", 0);
	(void)close(sfd);
	(void)rmdir(d);
}

/* The runs points_ranges reports, in order. */
#define RANGES_MAX	8
struct ranges {
	size_t		n;
	uint64_t	off[RANGES_MAX], len[RANGES_MAX];
	int		data[RANGES_MAX];
};

static int
ranges_add(void *arg, uint64_t off, uint64_t len, int data)
{
	struct ranges	*r = arg;

	if (r->n == RANGES_MAX)
		return (-1);
	r->off[r->n] = off;
	r->len[r->n] = len;
	r->data[r->n++] = data;
	return (0);
}

static int
ranges(int a, int b, struct ranges *r)
{
	memset(r, 0, sizeof(*r));
	return (points_ranges(a, b, ranges_add, r));
}

#define BLK	4096
#define MIB	(1024 * 1024)

/* len bytes of c at off in fd, synced. */
static int
fill(int fd, off_t off, size_t len, int c)
{
	static char	buf[BLK];
	size_t		n;

	memset(buf, c, sizeof(buf));
	for (n = 0; n < len; n += BLK)
		if (pwrite(fd, buf, BLK, off + (off_t)n) != BLK)
			return (-1);
	return (fdatasync(fd));
}

static void
test_ranges(const char *self)
{
	struct ranges	r;
	char		d[PATH_MAX], b[PATH_MAX];
	int		dfd, f, c, n;

	(void)snprintf(b, sizeof(b), "%s", self);
	(void)snprintf(d, sizeof(d), "%s/points-ranges.XXXXXX", dirname(b));
	if (mkdtemp(d) == NULL || (dfd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		tally_check(0, "ranges: a scratch dir");
		return;
	}
	/* 4 MiB: data at 0 and at 2 MiB, a hole between and after. */
	f = openat(dfd, "f", O_CREAT | O_RDWR, 0600);
	tally_check(f >= 0 && ftruncate(f, 4 * MIB) == 0 && fill(f, 0,
	    64 * 1024,
	    'a') == 0 && fill(f, 2 * MIB, BLK, 'b') == 0, "ranges: the rig");
	tally_check(ranges(-1, f, &r) == 0 && r.n == 2 && r.off[0] == 0 &&
	    r.len[0] == 64 * 1024 && r.off[1] == 2 * MIB && r.len[1] == BLK &&
	    r.data[0] && r.data[1], "ranges: a whole copy is the data only");
	tally_check(ranges(f, f, &r) == 0 && r.n == 0,
	    "ranges: a file and itself");
	tally_check(points_unshared(f) == 64 * 1024 + BLK,
	    "unshared: a file no other shares, its data alone");

	/* Not a clone: every byte of data is elsewhere. */
	c = openat(dfd, "copy", O_CREAT | O_RDWR, 0600);
	tally_check(c >= 0 && ftruncate(c, 4 * MIB) == 0 && fill(c, 0,
	    64 * 1024,
	    'a') == 0 && fill(c, 2 * MIB, BLK, 'b') == 0 && ranges(c, f, &r) ==
	    0 && r.n == 2 && r.data[0] && r.data[1],
	    "ranges: a file not a clone, all its data");
	/* a's data where b has a hole: punched. */
	tally_check(c >= 0 && fill(c, 3 * MIB, BLK, 'c') == 0 && ranges(c, f,
	    &r) ==
	    0 && r.n == 3 && !r.data[2] && r.off[2] == 3 * MIB &&
	    r.len[2] == BLK, "ranges: the anchor's data in a hole, punched");
	if (c >= 0)
		(void)close(c);
	(void)unlinkat(dfd, "copy", 0);

	c = openat(dfd, "clone", O_CREAT | O_RDWR, 0600);
	if (c < 0 || ioctl(c, FICLONE, f) != 0) {
		tally_skip_note(6, "ranges of a clone: no reflink here");
		goto out;
	}
	tally_check(ranges(f, c, &r) == 0 && r.n == 0,
	    "ranges: a clone unchanged, nothing");
	tally_check(points_unshared(f) == 0 && points_unshared(c) == 0,
	    "unshared: a clone and its source, nothing of their own");
	tally_check(fill(c, 32 * 1024, BLK, 'x') == 0 && ranges(f, c,
	    &r) == 0 &&
	    r.n == 1 && r.data[0] && r.off[0] <= 32 * 1024 &&
	    r.off[0] + r.len[0] >= 32 * 1024 + BLK && r.len[0] <= 64 * 1024,
	    "ranges: one block written, one run over it");
	tally_check(points_unshared(c) >= BLK &&
	    points_unshared(c) < 64 * 1024 &&
	    points_unshared(f) >= BLK && points_unshared(f) < 64 * 1024,
	    "unshared: one block written in the clone: that block its own, "
	    "the one it hid the source's");
	tally_check(fallocate(c, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
	    2 * MIB, BLK) == 0 && ranges(f, c, &r) == 0 && r.n == 2 &&
	    !r.data[1] && r.off[1] == 2 * MIB && r.len[1] == BLK,
	    "ranges: a hole punched, a punch");
	n = ftruncate(c, 6 * MIB) == 0 && fill(c, 5 * MIB, BLK, 'y') == 0;
	tally_check(n && ranges(f, c, &r) == 0 && r.n == 3 && r.data[2] &&
	    r.off[2] == 5 * MIB && r.len[2] == BLK,
	    "ranges: grown, the new data past the anchor's end");
out:
	if (c >= 0)
		(void)close(c);
	if (f >= 0)
		(void)close(f);
	(void)unlinkat(dfd, "clone", 0);
	(void)unlinkat(dfd, "f", 0);
	(void)close(dfd);
	(void)rmdir(d);
}

/*
 * A last point at power-down (doc/design-points-later.md, E): an image,
 * closed, cloned into its hour's point; again unchanged, nothing; written,
 * the hour's point replaced by it.
 */
static void
test_last(const char *self)
{
	char	d[PATH_MAX], h[POINTS_HOUR_LEN + 1];
	time_t	t = 1793865600;		/* an hour */
	int	dfd, f, pt, rc;

	if (list_dir(self, "last", d, sizeof(d), &dfd) != 0)
		return;
	(void)points_hour(t, h);
	f = openat(dfd, "img", O_CREAT | O_RDWR, 0600);
	if (f < 0 || ftruncate(f, 4 * MIB) != 0 || fill(f, 0, 64 * 1024,
	    'a') != 0 || (rc = points_last(dfd, f, t)) == POINTS_NOREFLINK) {
		tally_skip_note(3, "last: no reflink here");
		goto out;
	}
	tally_check(rc == POINTS_TAKEN && (pt = openat(dfd, h, O_RDONLY)) >=
	    0 && points_same(f, pt) == 1 && close(pt) == 0,
	    "last: the closed image its hour's point");
	tally_check(points_last(dfd, f, t) == POINTS_UNCHANGED,
	    "last: again, unchanged: nothing");
	tally_check(fill(f, 2 * MIB, BLK, 'b') == 0 &&
	    points_last(dfd, f, t) == POINTS_TAKEN &&
	    (pt = openat(dfd, h, O_RDONLY)) >= 0 && points_same(f, pt) == 1 &&
	    close(pt) == 0, "last: written after, the hour's point replaced");
out:
	if (f >= 0)
		(void)close(f);
	(void)unlinkat(dfd, h, 0);
	(void)unlinkat(dfd, "img", 0);
	(void)close(dfd);
	(void)rmdir(d);
}

int
main(int argc, char **argv)
{
	(void)argc;
	printf("a home's local points:\n");
	tally_plan(50);
	test_hour();
	test_room();
	test_keep();
	test_keep_weeks();
	test_find(argv[0]);
	test_find_pages(argv[0]);
	test_list(argv[0]);
	test_list_pages(argv[0]);
	test_move(argv[0]);
	test_oldest(argv[0]);
	test_ranges(argv[0]);
	test_last(argv[0]);
	/* FAIL_ON_SKIP=1 (check-root): a skip is a failure. */
	return (tally_done());
}
