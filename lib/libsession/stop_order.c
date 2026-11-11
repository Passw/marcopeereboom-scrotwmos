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

#include "lib/libsession/stop_order.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <sys/wait.h>

static int64_t
stop_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int
stop_sig(pid_t pg, int sig)
{
	return (kill(pg == STOP_ALL ? -1 : -pg, sig));
}

/*
 * STOP_ALL is empty when its caller has no child: it is PID 1, so every
 * process left is its descendant.  kill(-1, 0) cannot tell: it counts
 * the kernel's threads.  The children that ended are reaped here.
 */
static int
stop_all_gone(void)
{
	pid_t	p;
	int	st;

	while ((p = waitpid(-1, &st, WNOHANG)) > 0)
		;
	return (p < 0 && errno == ECHILD);
}

/* The targets still with a process; an empty one is dropped. */
static int
stop_left(pid_t *pg, int n)
{
	int	i, gone, left = 0;

	for (i = 0; i < n; i++) {
		if (pg[i] <= 0)
			continue;
		if (pg[i] == STOP_ALL)
			gone = stop_all_gone();
		else
			gone = stop_sig(pg[i], 0) != 0 && errno == ESRCH;
		if (gone)
			pg[i] = -1;
		else
			left++;
	}
	return (left);
}

/* Sends sig to each target left, waits ms at most; returns those left. */
static int
stop_stage(pid_t *pg, int n, int sig, int ms, stop_wait_fn waitfn, void *arg)
{
	int64_t	end;
	int	i, left, t;

	for (i = 0; i < n; i++)
		if (pg[i] > 0 && stop_sig(pg[i], sig) != 0 && errno == ESRCH)
			pg[i] = -1;
	end = stop_now_ms() + ms;
	while ((left = stop_left(pg, n)) > 0) {
		t = (int)(end - stop_now_ms());
		if (t <= 0)
			break;
		waitfn(arg, t < STOP_STEP_MS ? t : STOP_STEP_MS);
	}
	return (left);
}

void
stop_order(pid_t *pg, int n, const struct stop_plan *plan,
    stop_wait_fn waitfn, void *arg, struct stop_res *res)
{
	int	all, hup, term;

	res->hup = res->term = res->killed = 0;
	all = stop_left(pg, n);
	if (all == 0)
		return;
	hup = stop_stage(pg, n, SIGHUP, plan->hup_ms, waitfn, arg);
	res->hup = all - hup;
	if (hup == 0)
		return;
	term = stop_stage(pg, n, SIGTERM, plan->term_ms, waitfn, arg);
	res->term = hup - term;
	if (term == 0)
		return;
	res->killed = term;
	(void)stop_stage(pg, n, SIGKILL, plan->kill_ms, waitfn, arg);
}

void
stop_reap_wait(void *arg, int ms)
{
	struct timespec	ts;
	int		st;

	(void)arg;
	while (waitpid(-1, &st, WNOHANG) > 0)
		;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	(void)clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
	while (waitpid(-1, &st, WNOHANG) > 0)
		;
}
