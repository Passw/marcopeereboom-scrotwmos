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

#ifndef REGRESS_TALLY_H
#define REGRESS_TALLY_H

/*
 * tally.sh's contract for a C suite.  The plan is the number of asserts
 * a full run makes, and it never moves: a run that reaches fewer has
 * skipped work it never announced, one that reaches more has a stale
 * plan, and either fails.  A skip says how many asserts it stands for.
 *
 * tally_unplanned instead of tally_plan: a suite whose plan is not yet
 * set.  Its counts and FAIL_ON_SKIP are the tally's; tally_done
 * reconciles no plan, and says so.
 */

#include <stdarg.h>
#include <stdint.h>
#include <time.h>

/* The monotonic clock in milliseconds: every regress program's. */
static inline int64_t
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void	tally_plan(int);
void	tally_unplanned(void);
void	tally_pass(const char *, ...)
	    __attribute__((format(printf, 1, 2)));
void	tally_fail(const char *, ...)
	    __attribute__((format(printf, 1, 2)));
void	tally_detail(const char *, ...)
	    __attribute__((format(printf, 1, 2)));
int	tally_check(int, const char *, ...)
	    __attribute__((format(printf, 2, 3)));
void	tally_skip_note(int, const char *, ...)
	    __attribute__((format(printf, 2, 3)));
void	tally_skip(const char *, ...)
	    __attribute__((noreturn, format(printf, 1, 2)));
int	tally_failed(void);
int	tally_done(void);

#endif /* REGRESS_TALLY_H */
