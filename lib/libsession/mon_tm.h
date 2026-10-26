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
 * mon_tm -- the Time Machine's decisions, the monitor's (privsep.c) and
 * its long test's (regress/test_months.c), so the test runs the code the
 * box runs: which point an hour takes and which points go; how a place
 * job marks the record before it starts; how its result merges into the
 * record after (D21); when a scrub is due; the .part files a power cut
 * left.  No I/O but tm_parts_sweep's; the clock is the caller's.
 */

#include <stdint.h>
#include <time.h>

#include "lib/libkeys/keys.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"

/*
 * The hour's points job from the home's points f[0..n) (newest first,
 * points_find's) at now.  take: newest and the thinning as if this hour's
 * is taken (it is kept, alone in its band); TM_PT_EXISTS when an earlier
 * boot took this hour's.  take 0 (points off in F11): no point, the kept
 * ones thinned, TM_PT_NONE when none goes.  j's newest, thin and nthin
 * set; its fds, dm and name are the caller's.
 */
#define TM_PT_TAKE	0
#define TM_PT_EXISTS	1
#define TM_PT_THIN	2
#define TM_PT_NONE	3
int	tm_points_plan(const struct points_found *f, long n, time_t hour,
	    time_t now, int take, struct points_job *j);

/*
 * A place job's start: r marked unclean, to be written before the job,
 * so a power cut leaves it so; the flag as it was returned.  The job's
 * own copy of the record takes the flag as it was (tm_place_unmark): set,
 * the last job was cut short and its base is read back first.
 */
uint32_t	tm_place_mark(struct keys_place_rec *r);
void		tm_place_unmark(struct keys_place_rec *r, uint32_t was);

/*
 * A job's result o merged into r, the record as it is now (a password
 * change may have moved it): the anchor's fields of a copy; a scrub's
 * damaged newest copy drops the anchor (the next copy whole); a scrub's
 * time; the unclean flag cleared, or put back as it was when the job
 * wrote nothing; a pending header's old master gone once the place has
 * the new one.  mode the job's, was tm_place_mark's, killed the job's
 * kill, now the wall clock's seconds.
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

/* The .part files a power cut left in the store, unlinked: how many. */
int	tm_parts_sweep(int store_fd);

#endif /* _MON_TM_H_ */
