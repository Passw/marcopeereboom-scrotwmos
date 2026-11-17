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
#include <dirent.h>
#include <stdint.h>
#include <time.h>
#include "lib/libkeys/keys.h"	/* KEYS_TT_DIR_LEN */
#include "lib/libsession/dmcrypt.h"	/* DMCRYPT_NAME_MAX */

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
 * UTC) before that, POINTS_WEEKS of them at most, the newest.  Returns
 * how many are kept.
 */
#define POINTS_HOURLY		(24 * 3600)
/* The weekly points kept, at most: two years (doc/design-timemachine.md). */
#define POINTS_WEEKS		104
/*
 * How far past now every lister looks (points_top, points_find's to): a
 * point a clock ahead by up to this named is still found, thinned and
 * deleted.
 */
#define POINTS_AHEAD		(400LL * 86400)
#define POINTS_DAILY		(7 * 24 * 3600)
/*
 * Reads t[0..n) and no more: a caller fills that far, not the array, and
 * -O2's analysis is told so rather than reporting the tail uninitialised
 * (gcc's attribute; another compiler is told nothing).
 */
#ifdef __has_attribute
#if __has_attribute(access)
#define POINTS_READS(p, n)	__attribute__((access(read_only, p, n)))
#endif
#endif
#ifndef POINTS_READS
#define POINTS_READS(p, n)
#endif
size_t	points_keep(const time_t *t, size_t n, time_t now, int *keep)
	    POINTS_READS(1, 2);

/*
 * A session's directory in the store's tt/ (doc/design-libtt.md) holds
 * its points, each named by its hour (points_hour), its anchor and its
 * record.  The flat store of parts 1 and 2 named each point by
 * keys_point_name under the world's master, 32 hex: points_find finds
 * those, for their move into the directory alone.
 */
#define POINTS_NAME_LEN		32	/* an hour, or a flat point's name */
#define POINTS_ANCHOR		"anchor"
/*
 * The store's directory of the sessions' directories, each named
 * keys_tt_dir(master, session): hex, as every name in the store is.
 */
#define POINTS_STORE_DIR	"tt"
/*
 * The world's share's directory in it is named as a session's is, for
 * this name, which no session has: the share's group's (session_uid.h's
 * SESSION_SHARE_GROUP, refused as a session's name).
 */
#define POINTS_SHARE		"share"
#define POINTS_DIR_MAX		KEYS_TT_DIR_LEN
#define POINTS_MAX		512
struct points_found {
	time_t		hour;
	uint64_t	bytes;		/* its file's on disk, st_blocks' */
	char		name[POINTS_NAME_LEN + 1];
};
/*
 * The flat points of one home: each hour from `from` to `to` named by
 * name(arg, ...) and looked up, the ones there into found[], newest
 * first, at most max.  How many, or -1 when name() refused one.
 */
typedef int	(*points_name_fn)(const void *arg, const char *label,
		    const char *hour, char out[POINTS_NAME_LEN + 1]);
long	points_find(int store_fd, points_name_fn name, const void *arg,
	    const char *label, time_t from, time_t to,
	    struct points_found *found, size_t max);
/*
 * The points in a session's directory dir_fd: each regular file
 * named by its hour as points_hour writes it, at or before to, into
 * found[], newest first, the newest max of them.  A name not an hour, a
 * .part, a link or a directory is not a point.  How many, or -1.
 */
long	points_list(int dir_fd, time_t to, struct points_found *found,
	    size_t max);
/*
 * A home's flat points moved from the store into its session's directory
 * dir_fd (doc/design-libtt.md, "The old flat points"): each found from
 * `from` on renamed to its hour, never over a file there; then the flat
 * anchor, when anchor names it, to POINTS_ANCHOR, and its .new removed.
 * A rename is atomic, so a power cut part way leaves each point in one
 * place or the other; the next call moves the rest.  found holds max, a
 * page.  How many moved, or -1.
 */
long	points_move(int store_fd, int dir_fd, points_name_fn name,
	    const void *arg, const char *label, const char *anchor,
	    time_t from, struct points_found *found, size_t max);
/* Every lister's to at now: past any point POINTS_AHEAD ahead named. */
time_t	points_top(time_t now);
/* A to past every hour: the points whatever the clock says, for a list. */
#define POINTS_EVERY	((time_t)0x7fffffffffffffffLL)

/*
 * The store's one time (doc/design-timemachine.md, "The store's one
 * time, kept"): the oldest modify time of the store and its files, a
 * point's .part passed over.  The first hour a point can have.  0, or
 * -1 (the store not read).
 */
int	points_oldest(int store_fd, struct timespec *ts);

/*
 * A point's clone in the store directory sfd, for a read-only mount
 * that replays its log there and never in the point:
 * <point>.open.part (a .part, so a boot's sweep takes one a crash left),
 * a reflink of it, open read-write, then unlinked, the fd its last name.
 * Rescue's open --point and F11's open take it.  The fd, or -1 (ENOENT:
 * no such point).
 */
int	points_clone(int sfd, const char *point);
/* The clone's name, <point>.open.part, into out: 0, or -1 too long. */
int	points_open_part(const char *point, char *out, size_t len);

/* Whether name is a point still being written, its .part.  1 or 0. */
int	points_is_part(const char *name);

/*
 * The bytes of fd's extents no other file shares (FIEMAP_EXTENT_SHARED
 * not set): what deleting it would free, as F11 says of the anchor.  -1
 * on an error.
 */
int64_t	points_unshared(int fd);

/*
 * 1 when the files a and b have every block in the same place (a clone
 * not written since), 0 when not, -1 on an error.  FIEMAP with
 * FIEMAP_FLAG_SYNC, so pending writes are in; read in chunks and stopped
 * at the first difference.
 */
int	points_same(int a, int b);

/*
 * What a copy of b writes (doc/design-timemachine-place.md, "Copying"),
 * to fn in order, adjacent runs of one kind merged: with a an earlier
 * clone of b (the anchor), each run of b not where a has it -- data b
 * holds elsewhere or a does not (data 1: read and write it), or a hole
 * where a has data (data 0: punch it).  a -1: a whole copy into an empty
 * file, b's data only.  Up to b's size; past it the caller truncates.
 * 0; 1 when an extent's place is not known (fn may have had some runs:
 * the caller starts again whole); -1 on an error or fn's nonzero.
 */
typedef int	(*points_range_fn)(void *arg, uint64_t off, uint64_t len,
		    int data);
int	points_ranges(int a, int b, points_range_fn fn, void *arg);

/*
 * A point child's work (doc/design-timemachine.md, "Taking a point"), in
 * the store store_fd: with a name, the home's file system synced through
 * dev_fd (BLKFLSBUF; -1, or a failure: no compare), skip it when newest
 * is the same as the image (UNCHANGED), else suspend the home's device
 * dm with lockfs, clone
 * the image into <name>.part, resume, fsync, rename it to name with no
 * replace (EXISTS when there is one), fsync the store.  Then unlink each
 * name in thin and syncfs the store.  dm "": no device, no point.  The
 * code is the child's exit status.
 *
 * A VM session's disk with qz_fd (-1 none) is quiesced around the clone
 * (doc/design-points-later.md, A1; qz.h): after the compare, the guest
 * asked to freeze, QZ_WAIT_MS for its answer; the clone, frozen or not;
 * then a thaw asked always (a late freeze lands too), its answer
 * whether the root was still frozen.  How it went is in the status's
 * two high bits, POINTS_QZ(status): the code is POINTS_CODE(status).
 */
#define POINTS_TAKEN		0
#define POINTS_UNCHANGED	1
#define POINTS_EXISTS		2
#define POINTS_NOREFLINK	3
#define POINTS_THINNED		4
#define POINTS_FAILED		5
#define POINTS_QZ_NONE		0	/* not asked: crash-consistent */
#define POINTS_QZ_CLEAN		1	/* frozen through the clone */
#define POINTS_QZ_NOFREEZE	2	/* no answer, or not frozen */
#define POINTS_QZ_EARLY		3	/* frozen, but thawed before the end */
#define POINTS_QZ_SHIFT		6
#define POINTS_CODE(s)		((s) & ((1 << POINTS_QZ_SHIFT) - 1))
/*
 * A quiesced VM point's mark, on the point's file: "clean", or "crash"
 * when asked and not frozen through.  None: not asked, crash-consistent.
 */
#define POINTS_QZ_XATTR		"trusted.swm.quiesce"
/* Point name's mark in dir_fd: POINTS_QZ_CLEAN, _NOFREEZE, or _NONE. */
int	points_qz_mark(int dir_fd, const char *name);
#define POINTS_QZ(s)		((s) >> POINTS_QZ_SHIFT & 3)
struct points_job {
	int		img_fd;
	int		store_fd;
	int		dev_fd;		/* the home's mapped device: synced */
	int		qz_fd;		/* a VM's quiesce socket: <= 0 none */
	char		dm[DMCRYPT_NAME_MAX];
	char		name[POINTS_NAME_LEN + 1];	/* "": thin only */
	char		newest[POINTS_NAME_LEN + 1];	/* "": none */
	int		replace;	/* name there goes for it */
	size_t		nthin;
	char		thin[POINTS_MAX][POINTS_NAME_LEN + 1];
};
int	points_run(const struct points_job *j);
/*
 * At power-down (doc/design-points-later.md, E): the image at img_fd,
 * closed (its session stopped, its file system unmounted), cloned into
 * hour's point in its directory dfd, replacing one there; nothing when
 * it is as its newest point.  No suspend: nothing has it open.
 * POINTS_TAKEN, _UNCHANGED, _NOREFLINK or _FAILED.
 */
int	points_last(int dfd, int img_fd, time_t hour);

#endif /* _MON_POINTS_H_ */
