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
 * test_mon_tm -- time travel's decisions (lib/libsession/mon_tm.c),
 * the monitor's own: the place's round (which job next, on which disk,
 * what a job's end leaves), the record's mark and merge, the scrub's day,
 * the hour's points plan.  No I/O, no root.
 */

#include "lib/libsession/mon_tm.h"
#include "lib/libsession/session.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define DISK	0x0810		/* the place's */
#define OTHER	0x0820
#define RETRY	(15 * 60 * 1000ULL)

/* A job that ended with code, merged into a fresh record at now. */
static void
ended(struct tm_round *r, int mode, int code, int due, uint64_t now_ms)
{
	struct place_out	o;
	struct tm_merged	m;

	memset(&o, 0, sizeof(o));
	memset(&m, 0, sizeof(m));
	o.code = code;
	m.due = due;
	m.retry = code != PLACE_COPIED && code != PLACE_SCRUBBED &&
	    code != PLACE_ABSENT && code != PLACE_FULL;
	tm_round_end(r, mode, &o, &m, DISK, now_ms, RETRY);
}

static void
round_tests(void)
{
	struct tm_round	r;
	const dev_t	one[] = { DISK }, two[] = { DISK, OTHER };
	long		i;

	/* A copy, a scrub due after it: the scrub on the same disk. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_COPY && r.poke == 0,
	    "round: poked, a copy next, the poke taken");
	i = tm_round_pick(&r, PLACE_JOB_COPY, one, 1);
	tally_check(i == 0 && r.ntried == 1,
	    "round: the copy on the disk, tried");
	ended(&r, PLACE_JOB_COPY, PLACE_COPIED, 1, 1000);
	tally_check(r.found == DISK && r.scrub_due && r.ntried == 0,
	    "round: copied, a scrub due, the disk the place's, the round over");
	tally_check(tm_round_next(&r, 1000) == PLACE_JOB_SCRUB,
	    "round: the scrub "
	    "next");
	/* The tried list as it was before the fix: the scrub still finds it. */
	r.tried[0] = DISK;
	r.ntried = 1;
	tally_check(tm_round_pick(&r, PLACE_JOB_SCRUB, one, 1) == 0,
	    "round: the scrub on the place's disk, tried this round or not");

	/* A point taken during the copy: its copy after the scrub. */
	memset(&r, 0, sizeof(r));
	r.found = DISK;
	r.scrub_due = 1;
	r.poke = 1;
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_SCRUB && r.poke == 1,
	    "round: a scrub due first, the copy's poke kept");
	ended(&r, PLACE_JOB_SCRUB, PLACE_SCRUBBED, 0, 1000);
	tally_check(!r.scrub_due && tm_round_next(&r, 1000) == PLACE_JOB_COPY,
	    "round: scrubbed, then the copy poked before it");

	/* A copy that failed: the same copy again after the wait. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	(void)tm_round_pick(&r, PLACE_JOB_COPY, one, 1);
	ended(&r, PLACE_JOB_COPY, PLACE_UNREACHABLE, 0, 5000);
	tally_check(tm_round_next(&r, 5000 + RETRY - 1) == -1,
	    "round: a failed copy, nothing within the wait");
	tally_check(tm_round_next(&r, 5000 + RETRY) == PLACE_JOB_COPY &&
	    tm_round_pick(&r, PLACE_JOB_COPY, one, 1) == 0,
	    "round: after the wait, the copy again, on the same disk");

	/* A failed scrub: due still, after the wait. */
	memset(&r, 0, sizeof(r));
	r.found = DISK;
	r.scrub_due = 1;
	(void)tm_round_next(&r, 0);
	ended(&r, PLACE_JOB_SCRUB, PLACE_UNREACHABLE, 0, 5000);
	tally_check(r.scrub_due && tm_round_next(&r, 5000) == -1 &&
	    tm_round_next(&r, 5000 + RETRY) == PLACE_JOB_SCRUB,
	    "round: a failed scrub, due again after the wait");

	/* Absent on one disk: the next disk, then the round over. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	tally_check(tm_round_pick(&r, PLACE_JOB_COPY, two, 2) == 0,
	    "round: the "
	    "first disk tried");
	ended(&r, PLACE_JOB_COPY, PLACE_ABSENT, 0, 0);
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_COPY &&
	    tm_round_pick(&r, PLACE_JOB_COPY, two, 2) == 1,
	    "round: absent there, the next disk");
	ended(&r, PLACE_JOB_COPY, PLACE_ABSENT, 0, 0);
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_COPY &&
	    tm_round_pick(&r, PLACE_JOB_COPY, two, 2) == -1,
	    "round: every disk tried, none left");
	tm_round_over(&r, PLACE_JOB_COPY);
	tally_check(r.ntried == 0 && tm_round_next(&r, 0) == -1,
	    "round: over, nothing more until a poke");

	/* A poke mid-round (a header to write): every disk again. */
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	(void)tm_round_pick(&r, PLACE_JOB_COPY, two, 2);
	(void)tm_round_pick(&r, PLACE_JOB_COPY, two, 2);
	tm_round_poke(&r);
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_COPY &&
	    tm_round_pick(&r, PLACE_JOB_COPY, two, 2) == 0,
	    "round: poked with every disk tried: the round anew, the first "
	    "disk again");

	/* A scrub whose disk is not in: the scrub dropped, the round over. */
	memset(&r, 0, sizeof(r));
	r.found = OTHER;
	r.scrub_due = 1;
	tally_check(tm_round_pick(&r, PLACE_JOB_SCRUB, one, 1) == -1,
	    "round: the place's disk out, no scrub on another");
	tm_round_over(&r, PLACE_JOB_SCRUB);
	tally_check(!r.scrub_due,
	    "round: the scrub dropped till the next copy");

	/* A full place: no retry storm, nothing until the next poke. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	ended(&r, PLACE_JOB_COPY, PLACE_FULL, 0, 0);
	tally_check(tm_round_next(&r, RETRY * 10) == -1,
	    "round: full, wrote nothing: no retry of itself");

	/* Points off: a poke waits, a scrub still runs. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	r.off = 1;
	tally_check(tm_round_next(&r, 0) == -1 && r.poke == 1,
	    "round: points off, no copy (no anchor made again), the poke kept");
	r.scrub_due = 1;
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_SCRUB,
	    "round: points off, the scrub runs");
	r.scrub_due = 0;
	r.off = 0;
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_COPY,
	    "round: points on again, the kept poke's copy");

	/* A network place: the net VM not ready, the job waits. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	tally_check(tm_round_next(&r, 0) == PLACE_JOB_COPY,
	    "round: a copy taken");
	tm_round_wait(&r, PLACE_JOB_COPY, 0, 2000);
	tally_check(tm_round_next(&r, 1999) == -1 && tm_round_next(&r, 2000) ==
	    PLACE_JOB_COPY, "round: the net VM not ready: the copy kept, "
	    "tried after the wait");
	/* Absent with no disk: no next disk, the retry's wait. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	{
		struct place_out	o;
		struct tm_merged	m;

		memset(&o, 0, sizeof(o));
		memset(&m, 0, sizeof(m));
		o.code = PLACE_ABSENT;
		tm_round_end(&r, PLACE_JOB_COPY, &o, &m, 0, 100, RETRY);
	}
	tally_check(tm_round_next(&r, 100) == -1 && tm_round_next(&r,
	    100 + RETRY) ==
	    PLACE_JOB_COPY, "round: a network place absent: again after the "
	    "retry's wait, not at once");
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	ended(&r, PLACE_JOB_COPY, PLACE_ABSENT, 0, 100);
	tally_check(tm_round_next(&r, 100) == PLACE_JOB_COPY,
	    "round: a USB disk "
	    "absent: the next disk at once");

	/* Past its end: retried, and a streak F6 says. */
	memset(&r, 0, sizeof(r));
	r.poke = 1;
	(void)tm_round_next(&r, 0);
	ended(&r, PLACE_JOB_COPY, PLACE_LATE, 0, 0);
	tally_check(r.nlate == 1 && tm_round_next(&r, RETRY) == PLACE_JOB_COPY,
	    "round: a copy past its end, tried again after the wait");
	ended(&r, PLACE_JOB_COPY, PLACE_LATE, 0, RETRY);
	ended(&r, PLACE_JOB_SCRUB, PLACE_SCRUBBED, 0, RETRY);
	ended(&r, PLACE_JOB_COPY, PLACE_LATE, 0, RETRY);
	tally_check(r.nlate == TM_PLACE_LATE_ALERT,
	    "round: three past their end, "
	    "a scrub between: the alert's count");
	ended(&r, PLACE_JOB_COPY, PLACE_COPIED, 0, RETRY);
	tally_check(r.nlate == 0, "round: a copy made ends the streak");
}

/* The backup VM's network: kind x the switch path x reach. */
static void
net_tests(void)
{
	static const uint32_t	kinds[] = { KEYS_PLACE_USB, KEYS_PLACE_NFS,
				    KEYS_PLACE_SMB };
	int			k, sw, reach, want, bad = 0;

	for (k = 0; k < 3; k++)
		for (sw = 0; sw < 2; sw++)
			for (reach = 0; reach <= SESSION_REACH_FULL; reach++) {
				want = kinds[k] == KEYS_PLACE_USB ?
				    TM_NET_NONE : sw && reach >=
				    SESSION_REACH_GUEST ? TM_NET_SWITCH :
				    TM_NET_NO;
				if (tm_place_net(kinds[k], sw, reach) != want)
					bad++;
			}
	tally_check(bad == 0,
	    "net: the table, kind x switch x reach: USB none; "
	    "NFS and SMB a switch port with the net VM and reach, else no "
	    "network");
	tally_check(tm_place_net(KEYS_PLACE_USB, 0, SESSION_REACH_NONE) ==
	    TM_NET_NONE, "net: a USB place needs none, a world with no "
	    "reach or no net VM");
	tally_check(tm_place_net(KEYS_PLACE_NFS, 1, SESSION_REACH_NONE) ==
	    TM_NET_NO && tm_place_net(KEYS_PLACE_SMB, 0, SESSION_REACH_FULL) ==
	    TM_NET_NO, "net: NFS with a world of no reach, SMB with no "
	    "switch: no network, never dom0's tap");
	tally_check(tm_place_net(KEYS_PLACE_SMB, 1, SESSION_REACH_LAN) ==
	    TM_NET_SWITCH, "net: SMB, the switch, the LAN: its port");
}

static void
by_tests(void)
{
	tally_check(tm_place_by(1000, 0) == 1000 + 10 * 60 * 1000,
	    "by: an empty home, 10 minutes");
	tally_check(tm_place_by(0, 100ULL << 30) == 10 * 60 * 1000 + 51200ULL *
	    1000, "by: 100 GiB allocated, 10 minutes and 100 GiB at 2 MiB/s");
	tally_check(tm_place_by(0, 1ULL << 20) == 10 * 60 * 1000 + 500,
	    "by: 1 MiB, half a second more");
}

/* begin's callbacks: the store's record as written, a launch's fate. */
static struct keys_place_rec	stored;
static int			nwrites, launch_rc;

static struct keys_place_rec	launched;

/* 1 when p[0..n) is all zeros. */
static int
zero(const void *p, size_t n)
{
	const uint8_t	*b = p;
	size_t		 i;

	for (i = 0; i < n; i++)
		if (b[i] != 0)
			return (0);
	return (1);
}

static int
fake_write(void *arg, const struct keys_place_rec *r)
{
	(void)arg;
	stored = *r;
	nwrites++;
	return (0);
}

static int
fake_launch(void *arg, const struct keys_place_rec *j)
{
	(void)arg;
	launched = *j;
	return ((j->flags & KEYS_PLACE_UNCLEAN) ? -1 : launch_rc);
}

static void
begin_tests(void)
{
	struct keys_place_rec	r, j;
	uint32_t		was;

	memset(&r, 0, sizeof(r));
	nwrites = 0;
	launch_rc = 0;
	tally_check(tm_place_begin(&r, &j, PLACE_JOB_COPY, &was, fake_write,
	    fake_launch, NULL) ==
	    0 && (stored.flags & KEYS_PLACE_UNCLEAN) &&
	    !(j.flags & KEYS_PLACE_UNCLEAN) && nwrites == 1,
	    "begin: the store's record unclean before the job, the job's "
	    "clean as it was");
	/* The job's copy: no key that opens the header. */
	memset(&r, 0, sizeof(r));
	memset(r.place.master, 0x11, sizeof(r.place.master));
	memset(r.old, 0x22, sizeof(r.old));
	memset(r.screen, 0x33, sizeof(r.screen));
	memset(r.place.manifest, 0x44, sizeof(r.place.manifest));
	memset(r.place.names, 0x55, sizeof(r.place.names));
	memset(r.place.home, 0x77, sizeof(r.place.home));
	r.wifi[0].ssid_len = 4;
	memset(r.wifi[0].pass, 0x66, KEYS_WIFI_PASS_MIN);
	launch_rc = 0;
	(void)tm_place_begin(&r, &j, PLACE_JOB_COPY, &was, fake_write,
	    fake_launch, NULL);
	tally_check(zero(launched.place.master,
	    sizeof(launched.place.master)) &&
	    zero(launched.old, sizeof(launched.old)) &&
	    zero(launched.screen, sizeof(launched.screen)) &&
	    zero(launched.wifi, sizeof(launched.wifi)) &&
	    zero(launched.place.home, sizeof(launched.place.home)) &&
	    launched.place.manifest[0] == 0x44 && launched.place.names[0] ==
	    0x55 && stored.place.master[0] == 0x11 && stored.old[0] == 0x22 &&
	    stored.wifi[0].pass[0] == 0x66 && stored.place.home[0] == 0x77,
	    "begin: the job has no place master, old master, screen hash, "
	    "Wi-Fi network or home key (the world's file opens under it), its "
	    "manifest and names keys; the store's record keeps them");
	(void)tm_place_begin(&r, &j, PLACE_JOB_SCRUB, &was, fake_write,
	    fake_launch, NULL);
	tally_check(zero(launched.place.master,
	    sizeof(launched.place.master)) &&
	    zero(launched.old, sizeof(launched.old)) &&
	    zero(launched.place.home, sizeof(launched.place.home)) &&
	    launched.place.manifest[0] == 0x44, "begin: a scrub's job "
	    "stripped the same");
	memset(&r, 0, sizeof(r));
	nwrites = 0;
	launch_rc = -1;
	tally_check(tm_place_begin(&r, &j, PLACE_JOB_COPY, &was, fake_write,
	    fake_launch, NULL) ==
	    -2 && !(stored.flags & KEYS_PLACE_UNCLEAN) && nwrites == 2,
	    "begin: the launch failed, the store's record clean again (no "
	    "base read back for nothing)");
	memset(&r, 0, sizeof(r));
	r.flags = KEYS_PLACE_UNCLEAN;
	launch_rc = -1;
	(void)tm_place_begin(&r, &j, PLACE_JOB_COPY, &was, fake_write, fake_launch, NULL);
	tally_check((stored.flags & KEYS_PLACE_UNCLEAN) != 0,
	    "begin: cut short "
	    "before, a failed launch leaves it so");
	/* A scrub writes no copy: no mark, no write before it. */
	memset(&r, 0, sizeof(r));
	memset(&stored, 0, sizeof(stored));
	nwrites = 0;
	launch_rc = 0;
	tally_check(tm_place_begin(&r, &j, PLACE_JOB_SCRUB, &was, fake_write,
	    fake_launch, NULL) == 0 && nwrites == 0 && was == 0 &&
	    !(r.flags & KEYS_PLACE_UNCLEAN), "begin: a scrub marks nothing "
	    "(killed at the end, no base read back after for nothing)");
	r.flags = KEYS_PLACE_UNCLEAN;
	(void)tm_place_begin(&r, &j, PLACE_JOB_SCRUB, &was, fake_write,
	    fake_launch, NULL);
	tally_check(was == KEYS_PLACE_UNCLEAN && (j.flags & KEYS_PLACE_UNCLEAN),
	    "begin: a scrub after a cut copy: the mark kept, the job sees it");
}

static void
merge_tests(void)
{
	struct keys_place_rec	r, c;
	struct place_out	o;
	struct tm_merged	m;
	uint32_t		was;

	/* The mark: the store's unclean, the job's the flag as it was. */
	memset(&r, 0, sizeof(r));
	was = tm_place_mark(&r);
	c = r;
	tm_place_unmark(&c, was);
	tally_check(was == 0 && (r.flags & KEYS_PLACE_UNCLEAN) &&
	    !(c.flags & KEYS_PLACE_UNCLEAN), "mark: the store's record "
	    "unclean, the job's clean as it was");
	r.flags = KEYS_PLACE_UNCLEAN;
	was = tm_place_mark(&r);
	c = r;
	tm_place_unmark(&c, was);
	tally_check(was != 0 && (c.flags & KEYS_PLACE_UNCLEAN),
	    "mark: cut short "
	    "last time, the job's unclean too (its base read first)");

	/* A copy: the anchor moves, clean, a scrub due the first time. */
	memset(&r, 0, sizeof(r));
	r.flags = KEYS_PLACE_UNCLEAN;
	memset(&o, 0, sizeof(o));
	o.code = PLACE_COPIED;
	o.clean = 1;
	(void)snprintf(o.anchor.hour, sizeof(o.anchor.hour), "20261025T09Z");
	tm_place_merge(&r, &o, PLACE_JOB_COPY, 0, 0, 1000000, &m);
	tally_check(strcmp(r.anchor.hour, "20261025T09Z") == 0 &&
	    !(r.flags & KEYS_PLACE_UNCLEAN) && m.due && !m.retry,
	    "merge: copied, the anchor moved, clean, the first scrub due");
	o.code = PLACE_SCRUBBED;
	tm_place_merge(&r, &o, PLACE_JOB_SCRUB, 0, 0, 1000100, &m);
	tally_check(r.scrubbed == 1000100, "merge: scrubbed, its time kept");
	o.code = PLACE_COPIED;
	tm_place_merge(&r, &o, PLACE_JOB_COPY, 0, 0, 1000100 + TM_SCRUB_S - 1,
	    &m);
	tally_check(!m.due, "merge: a copy within the scrub's day, none due");
	tm_place_merge(&r, &o, PLACE_JOB_COPY, 0, 0, 1000100 + TM_SCRUB_S, &m);
	tally_check(m.due, "merge: a day after, due");
	tm_place_merge(&r, &o, PLACE_JOB_COPY, 0, 0, 1000000, &m);
	tally_check(m.due, "merge: the clock before the last scrub, due");

	/* Killed after it answered: its anchor did not move, unclean kept. */
	memset(&c, 0, sizeof(c));
	c.flags = KEYS_PLACE_UNCLEAN;
	(void)snprintf(c.anchor.hour, sizeof(c.anchor.hour), "20261025T08Z");
	c.anchor.ino = 42;
	o.code = PLACE_COPIED;
	o.clean = 1;
	tm_place_merge(&c, &o, PLACE_JOB_COPY, 0, 1, 1000200, &m);
	tally_check(strcmp(c.anchor.hour, "20261025T08Z") == 0 &&
	    c.anchor.ino ==
	    42 && (c.flags & KEYS_PLACE_UNCLEAN), "merge: killed after it "
	    "answered copied: the old anchor kept (no zero fields), unclean "
	    "kept");

	/* A damaged newest copy: the anchor gone, the next copy whole. */
	o.code = PLACE_DAMAGED;
	o.clean = 0;
	tm_place_merge(&r, &o, PLACE_JOB_SCRUB, 0, 0, 2000000, &m);
	tally_check(r.anchor.copy[0] == '\0' && r.anchor.hour[0] == '\0' &&
	    m.retry, "merge: damaged, the anchor dropped");

	/*
	 * A copy's base found damaged is no scrub: its day not moved; but
	 * the next copy is whole, its anchor dropped (the 92-day run's d15).
	 */
	memset(&r, 0, sizeof(r));
	r.scrubbed = 1000;
	(void)snprintf(r.anchor.copy, sizeof(r.anchor.copy), "%032x", 7);
	o.code = PLACE_DAMAGED;
	tm_place_merge(&r, &o, PLACE_JOB_COPY, 0, 0, 5000, &m);
	tally_check(r.scrubbed == 1000 && r.anchor.copy[0] == '\0',
	    "merge: a copy's damage, the scrub's time not moved, the anchor "
	    "dropped: the next copy whole");

	/* Wrote nothing: the flag back as it was; killed: unclean. */
	memset(&r, 0, sizeof(r));
	was = tm_place_mark(&r);
	o.code = PLACE_FULL;
	tm_place_merge(&r, &o, PLACE_JOB_COPY, was, 0, 0, &m);
	tally_check(!(r.flags & KEYS_PLACE_UNCLEAN) && m.wrote_nothing &&
	    !m.retry,
	    "merge: full, wrote nothing, clean again, no retry");
	was = tm_place_mark(&r);
	o.code = PLACE_UNREACHABLE;
	tm_place_merge(&r, &o, PLACE_JOB_COPY, was, 1, 0, &m);
	tally_check((r.flags & KEYS_PLACE_UNCLEAN) && m.retry,
	    "merge: killed, unclean kept, a retry");

	/* A change's header on the place: done, and the record keeps it. */
	memset(&r, 0, sizeof(r));
	memset(&o, 0, sizeof(o));
	r.flags = KEYS_PLACE_PENDING;
	r.place.gen = 2;
	memset(r.old, 1, sizeof(r.old));
	memset(r.hdr, 7, sizeof(r.hdr));
	o.code = PLACE_COPIED;
	o.rewrapped = 2;
	tm_place_merge(&r, &o, PLACE_JOB_COPY, 0, 0, 0, &m);
	tally_check(!(r.flags & KEYS_PLACE_PENDING) && r.old[0] == 0 &&
	    r.hdr[0] == 7 && r.hdr[sizeof(r.hdr) - 1] == 7, "merge: the "
	    "change's header written: not pending, the old master gone, the "
	    "header kept as the place's current one");
}

/* Fakes for the point's gate and the resume after it. */
static int	fake_mounted_rc, fake_resume_rc, fake_suspended_rc, nmounted;

static int
fake_mounted(const char *node)
{
	(void)node;
	nmounted++;
	return (fake_mounted_rc);
}

static int
fake_resume(const char *dm)
{
	(void)dm;
	return (fake_resume_rc);
}

static int
fake_suspended(const char *dm)
{
	(void)dm;
	return (fake_suspended_rc);
}

/* tm_thin_held's question: the hour at arg is the one mounted. */
static int
fake_held(void *arg, time_t hour)
{
	return (hour == *(const time_t *)arg);
}

/* No point until the home mounts; a resumed point is seen as resumed. */
static void
point_gate_tests(void)
{
	const time_t	hour = 1792900800;
	time_t		hour_t;

	fake_mounted_rc = 0;
	tally_check(!tm_point_due(1, hour - 3600, hour, fake_mounted, "n"),
	    "point due: mapped, not mounted: no point (the log not replayed)");
	fake_mounted_rc = 1;
	tally_check(tm_point_due(1, hour - 3600, hour, fake_mounted, "n"),
	    "point due: mapped and mounted, not tried this hour: a point");
	nmounted = 0;
	tally_check(!tm_point_due(1, hour, hour, fake_mounted, "n") &&
	    !tm_point_due(0, hour - 3600, hour, fake_mounted, "n") &&
	    nmounted == 0, "point due: tried this hour, or not mapped: none, "
	    "the node not opened");
	{
		static struct points_job	j;
		time_t				held = hour - 2 * 3600;

		memset(&j, 0, sizeof(j));
		(void)strlcpy(j.thin[0], POINTS_ANCHOR, sizeof(j.thin[0]));
		(void)points_hour(hour - 3600, j.thin[1]);
		(void)points_hour(held, j.thin[2]);
		(void)points_hour(hour - 3 * 3600, j.thin[3]);
		j.nthin = 4;
		tm_thin_held(&j, fake_held, &held);
		tally_check(j.nthin == 3 &&
		    strcmp(j.thin[0], POINTS_ANCHOR) == 0 &&
		    points_hour_parse(j.thin[1], &hour_t) == 0 &&
		    hour_t == hour - 3600 &&
		    points_hour_parse(j.thin[2], &hour_t) == 0 &&
		    hour_t == hour - 3 * 3600, "thin: a mounted point kept "
		    "out of the thinning, the rest and the anchor in order");
	}
	fake_resume_rc = -1;
	fake_suspended_rc = 1;
	tally_check(!tm_resumed("dm", fake_resume, fake_suspended),
	    "resumed: the resume failed: still suspended, kept");
	fake_resume_rc = 0;
	tally_check(!tm_resumed("dm", fake_resume, fake_suspended),
	    "resumed: the resume said 0, the device still suspended: kept");
	fake_suspended_rc = 0;
	tally_check(tm_resumed("dm", fake_resume, fake_suspended),
	    "resumed: the resume and the device agree: done");
}

/* A running job's tick: the VMM never outlives its child for long. */
static void
tick_tests(void)
{
	const uint64_t	by = 600000, done = 100000;

	tally_check(tm_place_tick(done, by, 0, 1, done, 0) == TM_TICK_END,
	    "tick: the child and its VM reaped: the merge");
	tally_check(tm_place_tick(done + 1000, by, 0, 1, done,
	    1) == TM_TICK_WAIT,
	    "tick: the child ended, its VM powering off: a wait");
	tally_check(tm_place_tick(done + TM_PLACE_DOWN_MS, by, 0, 1, done, 1) ==
	    TM_TICK_VMM, "tick: the child ended (unreachable, late), its VM "
	    "up past the power-off: the VMM killed, long before by_ms");
	tally_check(tm_place_tick(by + TM_PLACE_GRACE_MS, by, 0, 0, 0, 1) ==
	    TM_TICK_LATE && tm_place_tick(by + TM_PLACE_GRACE_MS - 1, by, 0,
	    0, 0, 1) == TM_TICK_WAIT, "tick: past by_ms and its grace: the "
	    "job killed late, not before");
	tally_check(tm_place_tick(by + TM_PLACE_GRACE_MS, by, 1, 0, 0, 1) ==
	    TM_TICK_WAIT, "tick: killed already: the reap awaited");
}

/* A copy job only with something new (no VM for "already there"). */
static void
copy_new_tests(void)
{
	struct keys_place_rec	r;

	memset(&r, 0, sizeof(r));
	tally_check(tm_copy_new(&r, "20261025T10Z"), "copy new: no copy yet: a "
	    "job");
	(void)snprintf(r.anchor.copy, sizeof(r.anchor.copy), "c");
	(void)snprintf(r.anchor.hour, sizeof(r.anchor.hour), "20261025T10Z");
	tally_check(!tm_copy_new(&r, "20261025T10Z"),
	    "copy new: the newest point "
	    "is the record's last copy: no job, no VM");
	tally_check(tm_copy_new(&r, "20261025T11Z"),
	    "copy new: a newer point: a "
	    "job");
	r.flags |= KEYS_PLACE_PENDING;
	tally_check(tm_copy_new(&r, "20261025T10Z"),
	    "copy new: nothing new but a "
	    "header waits for the place: a job");
}

/* The clock's gate: a table. */
static void
clock_tests(void)
{
	struct tm_clock	c;
	time_t		h = 1792900800, one = h - 30 * 86400;

	tm_clock(h + 400 * 86400, 0, 1, h, one, &c);
	tally_check(c.point && !c.thin,
	    "clock: 400 days ahead, not confirmed: a "
	    "point, no thinning");
	tm_clock(h + 400 * 86400, 1, 1, h, one, &c);
	tally_check(c.point && c.thin, "clock: 400 days ahead, network time: "
	    "thinning");
	tm_clock(h + 3 * 86400, 0, 1, h, one, &c);
	tally_check(c.point && c.thin,
	    "clock: 3 days on, not confirmed: within "
	    "the slack, thinning");
	tm_clock(h - 2 * 86400, 0, 1, h, one, &c);
	tally_check(!c.point && !c.thin,
	    "clock: 2 days behind the newest point: "
	    "no point, no thinning");
	tm_clock(one - 3600, 1, 1, 0, one, &c);
	tally_check(!c.point, "clock: before the store's one time: no point");
	tm_clock(h, 1, 1, h + 400 * 86400, one, &c);
	tally_check(c.point && c.thin,
	    "clock: synced, the newest 400 days ahead "
	    "of it: not the newest, points go on");
	/* The boot has not looked yet (the home not mounted): not "none". */
	tm_clock(h + 400 * 86400, 0, 0, 0, one, &c);
	tally_check(!c.point && !c.thin, "clock: the newest not known yet, not "
	    "confirmed: no point, no thinning (store or place)");
	tm_clock(h + 400 * 86400, 1, 0, 0, one, &c);
	tally_check(c.thin,
	    "clock: the newest not known yet, synced: thinning");
	tm_clock(h + 400 * 86400, 0, 1, 0, one, &c);
	tally_check(c.point && c.thin, "clock: known, no point and no copy: "
	    "nothing older to lose, thinning");
	/* The anchor's age: on that clock, never by age. */
	tm_clock(h + 400 * 86400, 0, 0, 0, one, &c);
	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, c.thin, h + 400 * 86400,
	    h) ==
	    NULL, "clock: the newest not known, 400 days ahead: the anchor "
	    "kept, no age");
	{
		struct points_found	f[2];

		memset(f, 0, sizeof(f));
		f[0].hour = h + 400 * 86400;	/* a clock ahead named it */
		f[1].hour = h - 3600;
		tally_check(tm_points_newest(f, 2, h, 1) == 1 &&
		    tm_points_newest(f, 2, h, 0) == 0 &&
		    tm_points_newest(f, 1, h, 1) == -1,
		    "clock: a point ahead of a synced clock is never the "
		    "newest a copy takes; unsynced, it may be");
	}
}

/* A uevent as NUL-separated text, its length. */
static size_t
ue(char *b, const char *const *f)
{
	size_t	n = 0;

	for (; *f != NULL; f++) {
		memcpy(b + n, *f, strlen(*f) + 1);
		n += strlen(*f) + 1;
	}
	return (n);
}

static void
uevent_tests(void)
{
	char		b[512];
	size_t		n;
	const dev_t	pl = makedev(8, 16);

	n = ue(b, (const char *[]){ "add@/devices/pci0000:00/0000:00:14.0/"
	    "usb2/2-1/2-1:1.0/host0/target0:0:0/0:0:0:0/block/sdb",
	    "ACTION=add", "SUBSYSTEM=block", "DEVTYPE=disk", "MAJOR=8",
	    "MINOR=16", NULL });
	tally_check(tm_uevent(b, n, 0) == TM_UE_USB_ADD && tm_uevent(b, n,
	    pl) ==
	    TM_UE_USB_ADD, "uevent: a USB disk come, the place's own too (a "
	    "job after it with nothing new does not start)");
	n = ue(b, (const char *[]){ "add@/devices/virtual/block/loop3",
	    "SUBSYSTEM=block", "DEVTYPE=disk", "MAJOR=7", "MINOR=3", NULL });
	tally_check(tm_uevent(b, n, pl) == TM_UE_NONE,
	    "uevent: a loop's add, none");
	n = ue(b, (const char *[]){ "remove@/devices/x/block/sdb",
	    "SUBSYSTEM=block", "DEVTYPE=disk", "MAJOR=8", "MINOR=16", NULL });
	{
		struct tm_round	r;

		memset(&r, 0, sizeof(r));
		tm_round_pulled(&r, b, n);	/* none found: nothing */
		tm_round_found(&r, pl);
		tm_round_pulled(&r, b, n);
		tally_check(r.pulled && r.found == pl && (tm_round_found(&r,
		    pl), !r.pulled), "uevent: the place's disk pulled: not "
		    "named, still tried first; found again, named");
	}
	tally_check(tm_uevent(b, n, pl) == TM_UE_PULLED &&
	    tm_uevent(b, n, makedev(8, 32)) == TM_UE_NONE,
	    "uevent: the place's disk pulled; another's, none");
	n = ue(b, (const char *[]){ "change@/devices/x/block/sdb",
	    "SUBSYSTEM=block", "DEVTYPE=disk", "DISK_MEDIA_CHANGE=1",
	    "MAJOR=8", "MINOR=16", NULL });
	tally_check(tm_uevent(b, n, pl) == TM_UE_CHANGED, "uevent: the place's "
	    "medium changed under its dev_t (a card swapped): its job dies");
	n = ue(b, (const char *[]){ "change@/devices/x/block/sdb",
	    "SUBSYSTEM=block", "DEVTYPE=disk", "MAJOR=8", "MINOR=16", NULL });
	tally_check(tm_uevent(b, n, pl) == TM_UE_NONE,
	    "uevent: a change not the "
	    "medium's, none");
}

static void
drop_tests(void)
{
	tally_check(tm_points_drop_now(0, 0, 0, 0), "drop: points = 0, nothing "
	    "set in F11: every point goes");
	tally_check(!tm_points_drop_now(0, 0, 0, 1),
	    "drop: not while a copy runs "
	    "(it holds a point and moves the anchor)");
	tally_check(!tm_points_drop_now(0, 0, 1, 0), "drop: once");
	tally_check(!tm_points_drop_now(0, KEYS_PLACE_TM_SET, 0, 0) &&
	    !tm_points_drop_now(1, 0, 0, 0), "drop: F11's switch, or points "
	    "on, keeps them");
}

static void
anchor_tests(void)
{
	const time_t	now = 1792764000, day = 86400;

	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, 1, now,
	    now - 3600) == NULL,
	    "anchor: points on, room, a copy an hour ago: kept");
	tally_check(tm_anchor_drop(0, POINTS_ROOM_OK, 1, now,
	    now - 3600) != NULL,
	    "anchor: points off: it goes");
	tally_check(tm_anchor_drop(1, POINTS_ROOM_LOW, 1, now,
	    now - 3600) != NULL &&
	    tm_anchor_drop(1, POINTS_ROOM_FULL, 1, now, now - 3600) != NULL,
	    "anchor: the store under 5%% (or 1%%) free: it goes");
	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, 1, now, 0) != NULL,
	    "anchor: the record names no copy (a scrub's damaged newest): "
	    "it goes");
	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, 1, now, now - 15 * day) !=
	    NULL, "anchor: no copy for 15 days, the clock trusted: it goes");
	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, 1, now, now - 14 * day) ==
	    NULL, "anchor: 14 days to the hour: kept");
	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, 0, now, now - 15 * day) ==
	    NULL, "anchor: 15 days on a clock not trusted (a jump): kept");
	tally_check(tm_anchor_drop(1, POINTS_ROOM_OK, 1, now, now + 30 * day) ==
	    NULL, "anchor: a copy named ahead of the clock: kept");
}

static void
plan_tests(void)
{
	static struct points_job	j;
	struct points_found		f[3];
	time_t				h = 1792900800;

	memset(f, 0, sizeof(f));
	f[0].hour = h - 3600;
	(void)snprintf(f[0].name, sizeof(f[0].name), "a");
	f[1].hour = h - 2 * 86400;
	(void)snprintf(f[1].name, sizeof(f[1].name), "b");
	f[2].hour = h - 2 * 86400 - 3600;
	(void)snprintf(f[2].name, sizeof(f[2].name), "c");
	tally_check(tm_points_plan(f, 3, h, h + 60, TM_TAKE_HOUR,
	    POINTS_ROOM_OK, 1, 0, &j) == TM_PT_TAKE &&
	    strcmp(j.newest, "a") == 0 && j.nthin == 1 &&
	    strcmp(j.thin[0], "c") == 0, "plan: a point, the newest given, "
	    "the older of one day thinned");
	tally_check(tm_points_plan(f, 3, h - 3600, h + 60, TM_TAKE_HOUR,
	    POINTS_ROOM_OK, 1, 0, &j) == TM_PT_THIN && j.nthin == 1 &&
	    strcmp(j.thin[0], "c") == 0 && tm_points_plan(f, 2, h - 3600,
	    h + 60, TM_TAKE_HOUR, POINTS_ROOM_OK, 1, 0, &j) == TM_PT_EXISTS &&
	    j.nthin == 0, "plan: this hour's there, none taken, the thinning "
	    "all the same; none to thin, no job");
	tally_check(tm_points_plan(f, 3, h - 3600, h + 60, TM_TAKE_NOW,
	    POINTS_ROOM_OK, 1, 0, &j) == TM_PT_TAKE && j.replace == 1 &&
	    strcmp(j.newest, "a") == 0 && j.nthin == 0 &&
	    tm_points_plan(f, 3, h, h + 60, TM_TAKE_NOW, POINTS_ROOM_OK, 1, 0,
	    &j) == TM_PT_TAKE && j.replace == 0 && j.nthin == 0 &&
	    tm_points_plan(f, 3, h - 3600, h + 60, TM_TAKE_NOW,
	    POINTS_ROOM_LOW, 1, 0, &j) == TM_PT_LOW,
	    "plan: F11's n: this hour's there replaced, compared with it, "
	    "nothing thinned; a new hour's taken; under 5%% free, none");
	tally_check(tm_points_plan(f, 3, h, h + 60, TM_TAKE_OFF,
	    POINTS_ROOM_OK, 1, 0, &j) == TM_PT_THIN &&
	    j.nthin == 1 && j.newest[0] == '\0', "plan: points off, thinned "
	    "only");
	tally_check(tm_points_plan(f, 2, h, h + 60, TM_TAKE_OFF,
	    POINTS_ROOM_OK, 1, 0, &j) == TM_PT_NONE,
	    "plan: points off, nothing to thin, no job");
	tally_check(tm_points_plan(f, 3, h, h + 60, TM_TAKE_HOUR,
	    POINTS_ROOM_OK, 0, 0, &j) == TM_PT_TAKE &&
	    j.nthin == 0, "plan: the clock not confirmed: a point, nothing "
	    "thinned");
	/* Under 5% free: no point, but the keep set's thinning still. */
	tally_check(tm_points_plan(f, 3, h, h + 60, TM_TAKE_HOUR,
	    POINTS_ROOM_LOW, 1, 0, &j) == TM_PT_LOW && j.nthin == 1 &&
	    strcmp(j.thin[0], "c") == 0 && j.newest[0] == '\0',
	    "plan: the store under 5%% free: no point, the older of one day "
	    "thinned all the same");
	tally_check(tm_points_plan(f, 2, h, h + 60, TM_TAKE_HOUR,
	    POINTS_ROOM_LOW, 1, 0, &j) == TM_PT_LOW && j.nthin == 0,
	    "plan: under 5%% free, nothing to thin: no point, no job");
}

/* The sweep: a power cut's .part points and a half-moved anchor. */
static void
sweep_tests(void)
{
	static const char *const	gone[] = { "20261023T14Z.part", "x.part",
					    POINTS_ANCHOR ".new" };
	static const char *const	kept[] = { "20261023T14Z",
					    POINTS_ANCHOR, "record", "notes.new",
					    "0123456789abcdef0123456789abcdef"
					    ".new", "anchor.new.x" };
	char				d[] = "/var/tmp/test_mon_tm.XXXXXX";
	size_t				i;
	int				dfd, ok = 1, n;

	if (mkdtemp(d) == NULL || (dfd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		tally_check(0, "sweep: a scratch directory");
		return;
	}
	for (i = 0; i < sizeof(gone) / sizeof(gone[0]); i++)
		(void)close(openat(dfd, gone[i], O_CREAT | O_WRONLY, 0600));
	for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
		(void)close(openat(dfd, kept[i], O_CREAT | O_WRONLY, 0600));
	n = tm_parts_sweep(dfd);
	for (i = 0; i < sizeof(gone) / sizeof(gone[0]); i++)
		ok = ok && faccessat(dfd, gone[i], F_OK, 0) != 0;
	tally_check(ok && n == 3,
	    "sweep: the .part points and anchor.new gone");
	ok = 1;
	for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
		ok = ok && faccessat(dfd, kept[i], F_OK, 0) == 0;
		(void)unlinkat(dfd, kept[i], 0);
	}
	tally_check(ok,
	    "sweep: a point, the anchor, the record, and a .new not "
	    "the anchor's (a flat one's too), kept");
	(void)close(dfd);
	(void)rmdir(d);
}

/* A record of point idx: kind k, a file's size and times t, or a digest. */
static struct tm_look_rec
look_rec(uint32_t idx, uint32_t k, int64_t t, uint8_t dg)
{
	struct tm_look_rec	r;

	memset(&r, 0, sizeof(r));
	r.idx = idx;
	r.kind = k;
	r.size = k == HELPER_TM_KIND_FILE ? (uint64_t)t : 0;
	r.mtime = r.ctime = t;
	memset(r.digest, dg, sizeof(r.digest));
	return (r);
}

/*
 * A path's versions (tm_look_*): only the points where it changed, each
 * saying what it was against the one before; a gone span its own
 * version; a path not in the oldest points has none there, and the one
 * in the oldest point says so; a point that did not open passed over; a
 * directory's names added, gone and changed, and its digest moved by a
 * row's change time alone.
 */
static void
look_tests(void)
{
	static struct tm_look	lk;
	struct tm_look_rec	r;
	struct tm_look_row	a[3], b[3];
	uint32_t		i;
	/* Points 0..7, newest first: the file's state at each. */
	static const struct {
		uint32_t	kind;
		int64_t		t;
		uint32_t	code;
	} pts[] = {
		{ HELPER_TM_KIND_FILE, 30, 0 },	/* 0: v0, changed */
		{ HELPER_TM_KIND_FILE, 20, 0 },	/* 1: v1, added */
		{ HELPER_TM_KIND_FILE, 20, 1 },	/* 2: did not open */
		{ 0, 0, 0 },			/* 3: v2, gone */
		{ HELPER_TM_KIND_FILE, 10, 0 },	/* 4: v3, added */
		{ HELPER_TM_KIND_FILE, 10, 0 },	/* 5: v3 still */
		{ 0, 0, 0 },			/* 6: not there */
		{ 0, 0, 0 },			/* 7: not there */
	};

	memset(&lk, 0, sizeof(lk));
	lk.of = 8;
	for (i = 0; i < 8; i++)
		lk.hours[i] = (time_t)(1000 - i);
	for (i = 0; i < 8; i++) {
		r = look_rec(i, pts[i].kind, pts[i].t, 0);
		r.code = pts[i].code;
		tm_look_take(&lk, &r);
	}
	tm_look_end(&lk);
	tally_check(lk.done == 8 && lk.n == 4 && lk.v[0].hour == 1000 &&
	    lk.v[1].hour == 999 && lk.v[2].hour == 997 &&
	    lk.v[3].hour == 996, "look: a version only where the file "
	    "changed, a point not opened passed over, the same points one");
	tally_check(lk.v[0].what == HELPER_TM_WHAT_CHANGED &&
	    lk.v[1].what == HELPER_TM_WHAT_ADDED &&
	    lk.v[2].kind == 0 && lk.v[2].what == HELPER_TM_WHAT_GONE &&
	    lk.v[3].what == HELPER_TM_WHAT_ADDED && lk.v[1].size == 20,
	    "look: changed, added after a gone span, the gone span, added "
	    "after the oldest points that had none, each said");
	memset(&lk, 0, sizeof(lk));
	lk.of = 2;
	r = look_rec(0, HELPER_TM_KIND_FILE, 5, 0);
	tm_look_take(&lk, &r);
	r = look_rec(1, HELPER_TM_KIND_FILE, 5, 0);
	tm_look_take(&lk, &r);
	tm_look_end(&lk);
	tally_check(lk.n == 1 && lk.v[0].what == HELPER_TM_WHAT_OLDEST,
	    "look: one version, in the oldest point, says so");
	memset(&lk, 0, sizeof(lk));
	lk.of = 2;
	r = look_rec(0, 0, 0, 0);
	tm_look_take(&lk, &r);
	r = look_rec(1, 0, 0, 0);
	tm_look_take(&lk, &r);
	tm_look_end(&lk);
	tally_check(lk.n == 0, "look: a path in no point has no version");

	/* A directory: its names, and its digest. */
	memset(a, 0, sizeof(a));
	memset(b, 0, sizeof(b));
	(void)snprintf(a[0].name, sizeof(a[0].name), "keep");
	(void)snprintf(a[1].name, sizeof(a[1].name), "new");
	(void)snprintf(a[2].name, sizeof(a[2].name), "x");
	(void)snprintf(b[0].name, sizeof(b[0].name), "keep");
	(void)snprintf(b[1].name, sizeof(b[1].name), "old");
	(void)snprintf(b[2].name, sizeof(b[2].name), "x");
	a[2].ctime = 2;
	qsort(a, 3, sizeof(a[0]), tm_look_row_cmp);
	qsort(b, 3, sizeof(b[0]), tm_look_row_cmp);
	r = look_rec(1, HELPER_TM_KIND_DIR, 0, 0);
	tm_look_dir(a, 3, b, 3, &r);
	tally_check(r.added == 1 && r.gone == 1 && r.changed == 1,
	    "look: a directory's names added, gone and changed against the "
	    "point before");
	{
		struct tm_look_rec	r2 = r;

		tm_look_dir(NULL, 0, a, 3, &r2);
		tally_check(!tm_look_same(&r, &r2) && r2.added == 1,
		    "look: a directory's digest moves with its rows");
		b[2].ctime = 2;
		(void)snprintf(b[1].name, sizeof(b[1].name), "new");
		qsort(b, 3, sizeof(b[0]), tm_look_row_cmp);
		r = look_rec(1, HELPER_TM_KIND_DIR, 0, 0);
		tm_look_dir(NULL, 0, b, 3, &r);
		tally_check(tm_look_same(&r, &r2),
		    "look: the same rows, the same "
		    "digest, one version");
	}
}

int
main(void)
{
	tally_plan(117);
	printf("time travel's decisions:\n");
	round_tests();
	begin_tests();
	merge_tests();
	plan_tests();
	clock_tests();
	copy_new_tests();
	tick_tests();
	point_gate_tests();
	uevent_tests();
	drop_tests();
	anchor_tests();
	by_tests();
	net_tests();
	sweep_tests();
	look_tests();
	return (tally_done());
}
