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
 * net_time -- the monitor's rules for dom0's clock.  The net VM's ntpd keeps
 * the net VM's clock; one number crosses, d = the net VM's clock minus
 * dom0's, in ns, and the monitor decides here what dom0 does with it: an
 * OFFSET to the kernel's PLL, within a budget; one STEP a boot past what the
 * PLL takes at once (ntpd -s at boot); a floor that only dom0's own clock
 * writes.  Every time here is CLOCK_BOOTTIME, never CLOCK_REALTIME, which
 * the monitor moves.  No system call is made here: net_time_offset_tx and
 * net_time_step_tx fill what the monitor hands clock_adjtime, so a table
 * proves it.
 */

#ifndef _NET_TIME_H_
#define _NET_TIME_H_

#include <stddef.h>
#include <stdint.h>
#include <time.h>

struct timex;

#define NET_TIME_OFFSET		1	/* d to the PLL */
#define NET_TIME_STEP		2	/* d at once, once a boot */

#define NET_TIME_NS		1000000000LL
#define NET_TIME_OFFSET_MAX	(128LL * 1000000)	/* 128 ms */
#define NET_TIME_INTERVAL	(32LL * NET_TIME_NS)	/* one per 32 s */
#define NET_TIME_TC		5			/* log2 of it */
/*
 * The net VM sends an OFFSET no sooner than this after the last: past
 * NET_TIME_INTERVAL by the most two clocks and a relay can disagree.
 */
#define NET_TIME_SEND		(34LL * NET_TIME_NS)
#define NET_TIME_PPM_DIV	2000			/* 500 ppm */
#define NET_TIME_STEP_MIN	NET_TIME_OFFSET_MAX	/* ntpd -s at boot */
#define NET_TIME_STEP_MAX	(366LL * 86400 * NET_TIME_NS)
/* A STEP past this is an alert (ALERT_NET_TIME_STEP): 30 days. */
#define NET_TIME_STEP_FAR	(30LL * 86400 * NET_TIME_NS)
#define NET_TIME_WINDOW		(60LL * NET_TIME_NS)	/* after READY */

/*
 * The floor's bounds, in seconds since the epoch: none before the build
 * (the library's Makefile sets it; else 2026-01-01), and none more than
 * 30 years past it.  A clock behind the least floor at boot is stepped
 * to it, so a dead RTC starts within a STEP's year.
 */
#ifndef NET_TIME_FLOOR_MIN
#define NET_TIME_FLOOR_MIN	1767225600LL
#endif
#define NET_TIME_FLOOR_MAX	(NET_TIME_FLOOR_MIN + 30LL * 366 * 86400)
#define NET_TIME_FLOOR_DIR	"time"		/* under swmdata, 0700 */
#define NET_TIME_FLOOR_FILE	"floor"
#define NET_TIME_FLOOR_TMP	"floor.tmp"

struct net_time {
	int	judged;		/* the floor is judged: records may count */
	int	ready;		/* a READY was seen this boot */
	int64_t	ready_ns;	/* the first READY's BOOTTIME */
	int	closed;		/* the STEP window closed */
	int	back;		/* stepped back: no floor this boot */
	int	offsets;	/* OFFSETs applied */
	int64_t	last_ns;	/* the last applied OFFSET's BOOTTIME */
	int64_t	taken;		/* the last OFFSET taken, clamped */
	int64_t	real0;		/* the clock when judged, s */
	int64_t	boot0;		/* BOOTTIME then, ns */
};

/* Nothing judged, nothing seen: last_ns the boot (0). */
void	net_time_init(struct net_time *t);

/*
 * The floor is judged (read, stepped to, or none): records now count,
 * and real0 (CLOCK_REALTIME s) at boot0 (CLOCK_BOOTTIME ns) is dom0's
 * own clock, the one the floor is written from.
 */
void	net_time_judged(struct net_time *t, int64_t real0, int64_t boot0);

/*
 * The floor to write at boot_ns: real0 plus the time since boot0, in
 * seconds -- never a record's time; -1 before the floor is judged, and
 * for the rest of a boot that took a backward STEP (a fast clock stepped
 * back must not have written its own floor ahead).
 */
int64_t	net_time_floor_sec(const struct net_time *t, int64_t boot_ns);

/* A trunk's READY at boot_ns: the first of the boot opens the window. */
void	net_time_ready(struct net_time *t, int64_t boot_ns);

/*
 * A record, op and d, at boot_ns: NULL when dom0 takes it -- the state
 * then says so (the budget spent, the window closed) whether or not the
 * kernel then takes it -- else why not, for the log.  OFFSET: after the
 * floor is judged, NET_TIME_INTERVAL after the last one taken; taken is
 * d clamped to the budget -- NET_TIME_OFFSET_MAX, and 500 ppm of the time
 * since the last one (or the boot) -- so dom0 follows a clock too far
 * off to take at once no faster than the budget, and a slew the net VM
 * makes, at the kernel's 500 ppm, is followed as it goes.  An OFFSET
 * taken closes the window.  STEP: after the floor is
 * judged; the first of the boot, before any OFFSET, within
 * NET_TIME_WINDOW of the first READY; NET_TIME_STEP_MIN < |d| <=
 * NET_TIME_STEP_MAX.  Any STEP judged closes the window.
 */
const char	*net_time_judge(struct net_time *t, uint64_t op, int64_t d,
		    int64_t boot_ns);

/* 1 when a STEP of d moves the clock more than NET_TIME_STEP_FAR, else 0. */
int	net_time_step_far(int64_t d);

/*
 * What clock_adjtime takes for an OFFSET of d ns: ADJ_OFFSET | ADJ_NANO
 * | ADJ_STATUS | ADJ_TIMECONST, status STA_PLL | STA_UNSYNC -- the
 * kernel's status word is replaced, and STA_UNSYNC keeps the kernel off
 * the RTC -- the constant NET_TIME_TC; no error bound is claimed, since
 * none holds (dom0 follows a far error at its budget).  For a STEP:
 * ADJ_SETOFFSET | ADJ_NANO, time normalized (tv_usec in ns, 0 to 1e9).
 */
void	net_time_offset_tx(struct timex *tx, int64_t d);
void	net_time_step_tx(struct timex *tx, int64_t d);

/*
 * A record judged (net_time_judge) and, taken, applied: as PID 1 (pid1),
 * adj -- clock_adjtime -- on CLOCK_REALTIME with what net_time_offset_tx
 * or _step_tx fill, *rc its return; else no call and *rc 0 (byol or a
 * test's init applies none).  NULL when taken, else why not; *rc -1
 * when not taken.
 */
const char	*net_time_take(struct net_time *t, uint64_t op, int64_t d,
		    int64_t boot_ns, int pid1, int (*adj)(clockid_t,
		    struct timex *), int *rc);

/*
 * A refusal to say, at now_ns: the count to say with it -- those held
 * since the last said, and this one -- when none was said yet or the
 * last was a second ago or more; else 0, the refusal held and counted.
 */
struct net_time_say {
	int64_t	said_ns;	/* the last said, BOOTTIME */
	int	said;		/* one was said */
	int	held;		/* refusals since, not said */
};
int	net_time_say(struct net_time_say *s, int64_t now_ns);

/*
 * The boot's step, before any record: now (the clock, s) behind the
 * floor -- the one read (have) or else NET_TIME_FLOOR_MIN, and never
 * less than it -- steps to it: that second, or -1 for none.
 */
int64_t	net_time_floor_step(int64_t now, int have, int64_t floor);

/*
 * A floor file's bytes, n of them: strict decimal seconds, one optional
 * newline, between NET_TIME_FLOOR_MIN and NET_TIME_FLOOR_MAX -- ten
 * digits, none a zero ahead.  0 with *sec, or -1.
 */
int	net_time_floor_parse(const char *buf, size_t n, int64_t *sec);

/*
 * The floor under dir (swmdata's fd): NET_TIME_FLOOR_DIR/_FILE, opened
 * beneath dir with no link followed, in a directory of ours (the
 * monitor's: root), 0700; a regular file of ours, 0600, that parses.  0
 * with *sec; -1 with *why (none, or refused).
 */
int	net_time_floor_read(int dir, int64_t *sec, const char **why);

/*
 * Write sec as the floor under dir: NET_TIME_FLOOR_DIR made 0700, ours,
 * when missing and refused when it is not that; the tmp file made new
 * (no link followed), written, fsync'd, renamed over the floor, the
 * directory fsync'd.  0, or -1 with *why and the old floor as it was.
 */
int	net_time_floor_write(int dir, int64_t sec, const char **why);

#endif
