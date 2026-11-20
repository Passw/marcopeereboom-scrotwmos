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

#ifndef _MON_TM_H_
#define _MON_TM_H_

/*
 * mon_tm -- time travel's decisions, the monitor's (privsep.c) and
 * its long test's (regress/test_months.c), so the test runs the code the
 * box runs: which point an hour takes and which points go; how a place
 * job marks the record before it starts; how its result merges into the
 * record after (D21); when a scrub is due; the .part files a power cut
 * left.  No I/O but tm_parts_sweep's; the clock is the caller's.
 */

#include <sys/types.h>

#include <limits.h>
#include <stdint.h>
#include <time.h>

#include "lib/libkeys/keys.h"
#include "lib/libsession/helper.h"		/* helper_tm_version */
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"

/*
 * The hour's points job from the home's points f[0..n) (newest first,
 * points_find's) at now; thin 0 (tm_clock's): nothing thinned; newest
 * the index tm_points_newest gave (-1 none), "unchanged" compared with.
 * take TM_TAKE_HOUR: newest and the thinning as if this hour's is taken
 * (it is kept, alone in its band); this hour's there already (an
 * earlier boot's, or F11's n): the thinning alone, TM_PT_THIN, or
 * TM_PT_EXISTS when none goes.  TM_TAKE_NOW (F11's n): a point and no
 * thinning, this hour's there replaced (j's replace).  TM_TAKE_OFF
 * (points off in F11, or F11's c): no point, the kept ones thinned,
 * TM_PT_NONE when none goes.  room (points_room's) not OK: no point, the
 * thinning as TM_TAKE_OFF (thinning is what keeps the store off 1%),
 * TM_PT_LOW.  j's newest, thin and nthin set; its fds, dm and name are
 * the caller's.
 */
#define TM_TAKE_OFF	0
#define TM_TAKE_HOUR	1
#define TM_TAKE_NOW	2
#define TM_PT_TAKE	0
#define TM_PT_EXISTS	1
#define TM_PT_THIN	2
#define TM_PT_NONE	3
#define TM_PT_LOW	4	/* under 5% free: j's thinning alone, if any */
int	tm_points_plan(const struct points_found *f, long n, time_t hour,
	    time_t now, int take, int room, int thin, long newest,
	    struct points_job *j);

/*
 * Of f[0..n) (newest first), the newest a copy takes and an hour's
 * "unchanged" compares with: on a synced clock not one ahead of now by
 * over a day (a clock ahead named it; it is kept, never "the newest").
 * Its index, or -1 for none.
 */
long	tm_points_newest(const struct points_found *f, long n, time_t now,
	    int synced);

/*
 * The clock's gate, one for the store and the place: now, the
 * wall clock's; synced, network time taken this boot; newest, the newest
 * hour the box holds as the boot found it (a point's, or the record's
 * last copy's; 0 none), and known 0 when the boot has not looked yet
 * (the home not mounted): unknown is never "none"; one, the store's one
 * time.  point: newest known and the clock not behind it nor the one
 * time (a point ahead of a synced clock by more than a day is not "the
 * newest").  thin: the keep set may unlink, the clock synced, or newest
 * known and the clock at most TM_CLOCK_SLACK past it (none: nothing older
 * to lose); else every point and copy stays and the log says thinning
 * waits.
 */
#define TM_CLOCK_SLACK	(8 * 86400)
struct tm_clock {
	int	point;
	int	thin;
};
void	tm_clock(time_t now, int synced, int known, time_t newest,
	    time_t one, struct tm_clock *c);

/*
 * A place job's start: r marked unclean, to be written before the job,
 * so a power cut leaves it so; the flag as it was returned.  The job's
 * own copy of the record takes the flag as it was (tm_place_unmark): set,
 * the last job was cut short and its base is read back first.
 */
uint32_t	tm_place_mark(struct keys_place_rec *r);
void		tm_place_unmark(struct keys_place_rec *r, uint32_t was);
/*
 * A home's point is due this hour: mapped, not tried this hour (tried,
 * the hour of its last try), and mounted (mounted(node) 1, dmcrypt's;
 * asked last, it opens the node): a home the session has not mounted
 * has no live log to freeze, and after a crash its image holds a log no
 * one replayed.  Its point waits for the mount.
 */
int	tm_point_due(int mapped, time_t tried, time_t hour,
	    int (*mounted)(const char *), const char *node);
/*
 * j's thinning less each point a session has mounted (held(arg, its
 * hour) 1): a mounted point is kept until it is unmounted, then the
 * next thinning takes it.  A name that is no hour (the anchor) stays.
 */
void	tm_thin_held(struct points_job *j, int (*held)(void *, time_t),
	    void *arg);
/*
 * The home's device dm resumed after a point child: resume(dm), then
 * suspended(dm) (dmcrypt's) asked, a 0 from the resume not trusted
 * alone.  1 resumed and seen so; 0 still suspended: the caller keeps the
 * name and tries each pass, no point before.
 */
int	tm_resumed(const char *dm, int (*resume)(const char *),
	    int (*suspended)(const char *));

/*
 * Points off by dom0.conf (points_on 0) and F11's switch not set (tm the
 * record's KEYS_PLACE_TM): every point goes, once (dropped), and never
 * while a copy runs (copying), which holds a point and moves the anchor.
 * 1 when the drop runs now.
 */
int	tm_points_drop_now(int points_on, uint32_t tm, int dropped,
	    int copying);

/*
 * Why the anchor goes, NULL when it stays; the next copy is
 * then whole.  Points off (F11 or dom0.conf); the store's room (mon_points
 * POINTS_ROOM_*) under 5% free; the record naming no copy (copied 0: a
 * scrub found the newest damaged, the anchor matches nothing); or, on a
 * clock the gate trusts (thin, tm_clock), the record's last copy, at
 * hour copied, more than TM_ANCHOR_AGE old.  An anchor pins every block
 * the home overwrote since that copy, up to a whole home.
 */
#define TM_ANCHOR_AGE	(14 * 86400)
const char	*tm_anchor_drop(int points_on, int room, int thin, time_t now,
		    time_t copied);

/*
 * A job's start: a copy's, r (the store's record) marked and written,
 * the job's copy *j of it as it was, with no key that opens the place's
 * header (place.master, old, the screen hash: the child facing the VM
 * needs none); then launch.  A launch that fails
 * puts the store's record back as it was: no job ran, nothing was cut
 * short.  Any other job (a scrub) writes no copy, so nothing it leaves
 * cut short needs a read-back: r neither marked nor written.  write and
 * launch are the caller's (0, or -1); *was the mark's.  0, -1 the write
 * failed (no launch), -2 the launch failed.
 */
/*
 * A password change into r (doc/design-timemachine-place.md, "A password
 * change"): np the place's new keys (keys_place_rotate), hdr its new
 * header under the new password.  The old master and the era before kept
 * unless a change is pending already (its era is still the place's); the
 * new keys, generation and header in; pending.  The monitor's re-wrap and
 * rescue's swmtool passwd both.
 */
void	tm_rec_rotate(struct keys_place_rec *r, const struct keys_place *np,
	    const uint8_t hdr[KEYS_PLACE_HDR_LEN]);
int	tm_place_begin(struct keys_place_rec *r, struct keys_place_rec *j,
	    int mode, uint32_t *was,
	    int (*write)(void *, const struct keys_place_rec *),
	    int (*launch)(void *, const struct keys_place_rec *), void *arg);

/*
 * A job's result o merged into r, the record as it is now (a password
 * change may have moved it): the anchor's fields of a copy; a scrub's
 * damaged newest copy drops the anchor (the next copy whole); a scrub's
 * time; the unclean flag cleared, or put back as it was when the job
 * wrote nothing; a pending header's old master gone once the place has
 * the new one, the header kept as the place's current one.  mode the job's, was tm_place_mark's, killed the job's
 * kill (an answer it gave first is merged, but not its anchor nor its
 * clean: the anchor's move never ran), now the wall clock's seconds.
 */
struct tm_merged {
	int	wrote_nothing;
	int	due;		/* a copy, and a scrub due after it */
	int	retry;		/* a failure: the next try after a wait */
};
void	tm_place_merge(struct keys_place_rec *r, const struct place_out *o,
	    int mode, uint32_t was, int killed, int64_t now,
	    struct tm_merged *m);

/*
 * A scrub due at now: none yet, a day since the record's last, or the
 * clock before it (set back: one scrub more, never one less).
 */
#define TM_SCRUB_S	(24 * 3600)
int	tm_scrub_due(int64_t scrubbed, int64_t now);

/*
 * The place's round (monitor_place_tick, _start, _finish): which job
 * runs next, on which disk, and what its end leaves.  A scrub due runs
 * first and a copy poked stays poked through it; a scrub goes to the
 * place's own disk (found), tried this round or not; a copy to the next
 * disk not tried this round.  A failure waits retry_ms, then the job
 * again: a copy poked once more, the round's disks untried.
 */
#define TM_PLACE_DISKS	8
struct tm_round {
	int		poke;		/* a point taken, a disk come, a boot */
	int		scrub_due;
	uint64_t	not_before;	/* ms: after a failure */
	dev_t		found;		/* the place's disk last time, 0 none */
	int		pulled;		/* found pulled since: no name said */
	dev_t		tried[TM_PLACE_DISKS];
	size_t		ntried;		/* this round's */
	int		off;		/* points off: a poke waits */
	int		nlate;		/* PLACE_LATE in a row, till a copy */
};
/*
 * A job's end on CLOCK_MONOTONIC, from what the monitor knows,
 * never what the child says: 10 minutes, and the home image's allocated
 * bytes at TM_PLACE_RATE (a whole copy, or a scrub, of all of it).  The
 * child's bus calls fail past it (PLACE_LATE); the monitor kills the job
 * TM_PLACE_GRACE_MS after.  TM_PLACE_LATE_ALERT kills in a row and F6
 * says copies keep timing out, until a copy is made.
 */
/*
 * ttvm's network for a place of kind KEYS_PLACE_*:
 * TM_NET_NONE, none needed (a USB place's, byol's directory's);
 * TM_NET_SWITCH, an NFS or SMB place's port on the net VM's switch, when
 * the trunk's path is the switch
 * (net_trunk_nat_path: the net VM can run, an uplink) and the booted world
 * reaches past itself (reach SESSION_REACH_GUEST..FULL); else TM_NET_NO:
 * the job does not start, F6 says "no network for ttvm", never
 * "absent", and dom0's own tap is never used.
 */
#define TM_NET_NONE	0
#define TM_NET_SWITCH	1
#define TM_NET_NO	2
int	tm_place_net(uint32_t kind, int switch_path, int reach);

#define TM_PLACE_BASE_MS	(10ULL * 60 * 1000)
#define TM_PLACE_RATE		(2ULL << 20)	/* bytes a second */
#define TM_PLACE_GRACE_MS	30000
#define TM_PLACE_LATE_ALERT	3
uint64_t	tm_place_by(uint64_t now_ms, uint64_t alloc);
/*
 * An F11 make's end: a MOUNT, two PUTs and two GETs of the header, and
 * the probe; a hostile stick's PROGRESS holds it no longer.
 */
#define TM_PLACE_MAKE_MS	(5ULL * 60 * 1000)
/*
 * A running job at now_ms (CLOCK_MONOTONIC): its child and VM both
 * reaped, TM_TICK_END (the merge); past by_ms + TM_PLACE_GRACE_MS and
 * not killed yet, TM_TICK_LATE (kill both); the child ended at done_ms
 * and its VMM up TM_PLACE_DOWN_MS on (a DONE's power-off is quicker),
 * TM_TICK_VMM: kill the VMM, which holds the place's disk O_EXCL and its
 * switch port; else TM_TICK_WAIT.
 */
#define TM_PLACE_DOWN_MS	10000
#define TM_TICK_WAIT		0
#define TM_TICK_END		1
#define TM_TICK_LATE		2
#define TM_TICK_VMM		3
int	tm_place_tick(uint64_t now_ms, uint64_t by_ms, int killed,
	    int child_done, uint64_t done_ms, int vmm_up);
/*
 * A copy job for the newest point, of hour (points_hour's text), against
 * the record r: 1 when r's last copy is of another hour or a header
 * waits for the place (KEYS_PLACE_PENDING); 0, nothing new: no job, no
 * VM.  A copy gone from the place is the daily scrub's to find.
 */
int	tm_copy_new(const struct keys_place_rec *r, const char *hour);
/*
 * The next job at now_ms: PLACE_JOB_COPY or _SCRUB, or -1 for none.  off
 * (the caller's: points off and no header pending) holds a poke until
 * points are on: a copy would make the anchor again.
 */
int	tm_round_next(struct tm_round *r, uint64_t now_ms);
/*
 * When tm_round_next has a job: the ms it is due at (not_before), or
 * TM_ROUND_NONE: no scrub due, no poke that off does not hold.
 */
#define TM_ROUND_NONE	UINT64_MAX
uint64_t	tm_round_due(const struct tm_round *r);
/* The disk of d[0..n) the job opens: its index, or -1 for none left. */
long	tm_round_pick(struct tm_round *r, int mode, const dev_t *d,
	    size_t n);
/*
 * A poke (a point taken, a disk come, a medium changed, a header to
 * write, a place made): a copy wanted, the round anew, its disks
 * untried.
 */
void	tm_round_poke(struct tm_round *r);
/* The job did not start (no disk, no point): the round is over. */
void	tm_round_over(struct tm_round *r, int mode);
/*
 * The job not started yet, to be tried wait_ms on (a network place's port
 * before the net VM is ready): the round's job kept.
 */
void	tm_round_wait(struct tm_round *r, int mode, uint64_t now_ms,
	    uint64_t wait_ms);
/*
 * A job on disk (0: a network place's, which has none) ended with o,
 * merged as m.  Absent: the round's next disk at once; a network place,
 * the retry's wait.
 */
/*
 * The round's place found on disk (a job reached it, or F11 made it
 * there): kept to try first, named again.
 */
void	tm_round_found(struct tm_round *r, dev_t disk);
/*
 * A block device's uevent buf[0..n): the place's disk (found) pulled
 * marks it pulled: its number may be another disk's next, so no name is
 * said for it until it is found again (tm_round_found).
 */
void	tm_round_pulled(struct tm_round *r, const char *buf, size_t n);
void	tm_round_end(struct tm_round *r, int mode, const struct place_out *o,
	    const struct tm_merged *m, dev_t disk, uint64_t now_ms,
	    uint64_t retry_ms);

/*
 * A block uevent (a NETLINK_KOBJECT_UEVENT message, NUL-separated) as
 * the place's round reads it: a USB whole disk come (a round starts);
 * the place's disk, place, gone; or its medium changed under the same
 * dev_t (a card reader's card swapped: DISK_MEDIA_CHANGE=1), whose job
 * dies at once, its writes else the other card's.
 */
#define TM_UE_NONE	0
#define TM_UE_USB_ADD	1
#define TM_UE_PULLED	2
#define TM_UE_CHANGED	3
int	tm_uevent(const char *buf, size_t n, dev_t place);

/*
 * What a power cut or a killed job left in a session's directory,
 * unlinked: a point's .part, and POINTS_ANCHOR ".new" (a whole home's
 * clone the anchor's move had not renamed).  How many.
 */
int	tm_parts_sweep(int dir_fd);

/*
 * A path's versions (doc/design-timemachine.md, "A file's versions"):
 * the look child records each of a home's points, newest first, and the
 * monitor makes the versions of them.  A file's version is its size and
 * its modify and change times (ns): every write moves the change time
 * and no call sets it, so equal times are the same bytes and no file is
 * read.  A directory's is a digest of its rows; its names added, gone
 * and changed come from two points' rows side by side.
 */
struct tm_look_row {
	char		name[NAME_MAX + 1];
	uint32_t	kind;		/* HELPER_TM_KIND_* */
	uint64_t	size;
	int64_t		mtime, ctime;	/* ns */
};
struct tm_look_rec {
	uint32_t	idx;		/* the point's, newest 0 */
	uint32_t	kind;		/* HELPER_TM_KIND_*, 0 not there */
	uint64_t	size;
	int64_t		mtime, ctime;	/* ns */
	uint8_t		digest[KEYS_CHUNK_HASH_LEN];	/* a directory's */
	/* A directory's names: the point before this one's against it. */
	uint32_t	added, gone, changed;
	uint32_t	code;		/* 0; 1 the point did not open */
};
struct tm_look {
	uint32_t			done, of;
	time_t				hours[POINTS_MAX];	/* looked at */
	struct tm_look_rec		last;
	uint32_t			n;
	struct helper_tm_version	v[POINTS_MAX];
};
/* Rows by name, for qsort. */
int	tm_look_row_cmp(const void *a, const void *b);
/*
 * rec's directory digest of its rows b (nb, by name), and, with a the
 * newer point's rows (NULL: none), the names a added, lost and changed
 * against b.
 */
void	tm_look_dir(const struct tm_look_row *a, size_t na,
	    const struct tm_look_row *b, size_t nb, struct tm_look_rec *rec);
/* Two points' records one version of the path: 1, else 0. */
int	tm_look_same(const struct tm_look_rec *a, const struct tm_look_rec *b);
/*
 * A point's record into lk: one not the same as the last point's is a
 * new version, and says what the version before it was against it
 * (added, gone, changed, a directory's names).  A point that did not
 * open is passed over.
 */
void	tm_look_take(struct tm_look *lk, const struct tm_look_rec *rec);
/*
 * The look's end: a path not in the oldest points has no version there,
 * and the oldest version there in the oldest point says so.
 */
void	tm_look_end(struct tm_look *lk);

#endif /* _MON_TM_H_ */
