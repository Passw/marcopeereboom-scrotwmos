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
 * A session's programs stopped in order (lib/libsession/stop_order.c), on
 * fake programs: one that saves and exits on SIGHUP, one that exits on
 * SIGTERM alone, one that ignores both and is killed at the deadline.
 * The caller's loop (the display) runs till the end.  Then the same as
 * a namespace's PID 1 stops everything (STOP_ALL), as the VM's PID 1
 * (guest_end) and a container's reaper do.
 */

#include "lib/libsession/stop_order.h"
#include "tally.h"

#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

enum fake { HUP_SAVER, TERM_EXITER, IGNORER };

#define NFAKE		3
#define HUP_MS		400
#define TERM_MS		400
#define KILL_MS		1000

static const struct stop_plan	plan = { HUP_MS, TERM_MS, KILL_MS };

static struct {
	pid_t	pid;
	int	status;
	int64_t	end;		/* ms from t0; -1 not reaped */
} fk[NFAKE];
static int64_t	t0;
static int	display_up, dispatched, down_seen;
static int64_t	last_dispatch;

static void
hup_exit(int sig)
{
	(void)sig;
	_exit(3);		/* its profile saved */
}

static void
term_exit(int sig)
{
	(void)sig;
	_exit(4);
}

/* A fake program in a group of its own (setsid, as every spawn). */
static pid_t
fake_start(enum fake f, int own_group)
{
	int	p[2];
	pid_t	pid;
	char	c = 0;

	if (pipe(p) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		if (own_group)
			(void)setsid();
		switch (f) {
		case HUP_SAVER:
			(void)signal(SIGHUP, hup_exit);
			(void)signal(SIGTERM, SIG_IGN);
			break;
		case TERM_EXITER:
			(void)signal(SIGHUP, SIG_IGN);
			(void)signal(SIGTERM, term_exit);
			break;
		case IGNORER:
			(void)signal(SIGHUP, SIG_IGN);
			(void)signal(SIGTERM, SIG_IGN);
			break;
		}
		(void)write(p[1], &c, 1);
		for (;;)
			(void)pause();
	}
	(void)close(p[1]);
	if (pid > 0)
		(void)read(p[0], &c, 1);
	(void)close(p[0]);
	return (pid);
}

/* The caller's loop: reaps, as scrotwmd's SIGCHLD does, and notes it. */
static void
fake_loop(void *arg, int ms)
{
	pid_t	p;
	int	st, i;

	(void)arg;
	dispatched++;
	if (!display_up)
		down_seen = 1;
	last_dispatch = now_ms() - t0;
	while ((p = waitpid(-1, &st, WNOHANG)) > 0)
		for (i = 0; i < NFAKE; i++)
			if (fk[i].pid == p) {
				fk[i].status = st;
				fk[i].end = now_ms() - t0;
			}
	(void)poll(NULL, 0, ms);
}

static int
ended(int i, int code)
{
	return (fk[i].end >= 0 && WIFEXITED(fk[i].status) &&
	    WEXITSTATUS(fk[i].status) == code);
}

static void
test_groups(void)
{
	struct stop_res	res;
	pid_t		pg[NFAKE + 1];
	int64_t		took;
	int		i;

	for (i = 0; i < NFAKE; i++) {
		fk[i].pid = fake_start((enum fake)i, 1);
		fk[i].end = -1;
		pg[i] = fk[i].pid;
	}
	pg[NFAKE] = -1;		/* a group already gone */
	display_up = 1;
	t0 = now_ms();
	stop_order(pg, NFAKE + 1, &plan, fake_loop, NULL, &res);
	took = now_ms() - t0;
	display_up = 0;
	/* What the last turn did not reap. */
	for (i = 0; i < NFAKE; i++)
		if (fk[i].end < 0 &&
		    waitpid(fk[i].pid, &fk[i].status, 0) == fk[i].pid)
			fk[i].end = took;

	tally_check(res.hup == 1 && res.term == 1 && res.killed == 1,
	    "groups: 1 on SIGHUP, 1 on SIGTERM, 1 killed (%d %d %d)",
	    res.hup, res.term, res.killed);
	tally_check(ended(HUP_SAVER, 3) && fk[HUP_SAVER].end < HUP_MS,
	    "groups: the saver ends on SIGHUP, in its wait (%lld ms)",
	    (long long)fk[HUP_SAVER].end);
	tally_check(ended(TERM_EXITER, 4) &&
	    fk[TERM_EXITER].end >= HUP_MS &&
	    fk[TERM_EXITER].end < HUP_MS + TERM_MS,
	    "groups: SIGTERM only after SIGHUP's wait (%lld ms)",
	    (long long)fk[TERM_EXITER].end);
	tally_check(fk[IGNORER].end >= HUP_MS + TERM_MS &&
	    WIFSIGNALED(fk[IGNORER].status) &&
	    WTERMSIG(fk[IGNORER].status) == SIGKILL,
	    "groups: the ignorer SIGKILLed at the deadline (%lld ms)",
	    (long long)fk[IGNORER].end);
	tally_check(dispatched > 0 && !down_seen &&
	    last_dispatch >= HUP_MS + TERM_MS - STOP_STEP_MS,
	    "groups: the loop ran, the display up, till the kill "
	    "(last turn %lld ms)", (long long)last_dispatch);
	tally_check(took < HUP_MS + TERM_MS + KILL_MS,
	    "groups: the killed reaped, no wait out (%lld ms)",
	    (long long)took);
	tally_check(pg[0] == -1 && pg[1] == -1 && pg[2] == -1 && pg[3] == -1,
	    "groups: each entry dropped once empty");
}

/* Every program ends on SIGHUP: no SIGTERM wait, no kill. */
static void
test_early(void)
{
	struct stop_res	res;
	pid_t		pg[2];
	int64_t		took;
	int		i;

	for (i = 0; i < 2; i++) {
		fk[i].pid = pg[i] = fake_start(HUP_SAVER, 1);
		fk[i].end = -1;
	}
	fk[2].pid = -1;
	display_up = 1;
	t0 = now_ms();
	stop_order(pg, 2, &plan, fake_loop, NULL, &res);
	took = now_ms() - t0;
	tally_check(res.hup == 2 && res.term == 0 && res.killed == 0 &&
	    took < HUP_MS, "early: all gone on SIGHUP, done at once "
	    "(%lld ms)", (long long)took);

	t0 = now_ms();
	pg[0] = pg[1] = -1;
	stop_order(pg, 2, &plan, fake_loop, NULL, &res);
	stop_order(NULL, 0, &plan, fake_loop, NULL, &res);
	tally_check(res.hup == 0 && res.killed == 0 && now_ms() - t0 < 50,
	    "early: no group, nothing waited");
}

/*
 * STOP_ALL as a namespace's PID 1: the three fakes, not in groups of
 * their own, and an orphan the namespace hands PID 1.  The exit code
 * says what it saw: 0 all as it should be.
 */
static int
all_pid1(void)
{
	struct stop_res	res;
	pid_t		all = STOP_ALL;
	int64_t		took;
	int		i;

	for (i = 0; i < NFAKE; i++)
		if (fake_start((enum fake)i, 0) < 0)
			return (10);
	/* An orphan: its parent gone, PID 1's child now. */
	if (fork() == 0) {
		(void)fake_start(TERM_EXITER, 0);
		_exit(0);
	}
	(void)wait(NULL);
	t0 = now_ms();
	stop_order(&all, 1, &plan, stop_reap_wait, NULL, &res);
	took = now_ms() - t0;
	if (res.hup != 0 || res.term != 0 || res.killed != 1)
		return (11);
	if (took < HUP_MS + TERM_MS || took >= HUP_MS + TERM_MS + KILL_MS)
		return (12);
	if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD)
		return (13);
	return (0);
}

static void
test_all(void)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == 0) {
		pid_t	p1;

		if (unshare(CLONE_NEWUSER | CLONE_NEWPID) != 0)
			_exit(77);
		if ((p1 = fork()) == 0)
			_exit(getpid() == 1 ? all_pid1() : 14);
		if (p1 < 0 || waitpid(p1, &st, 0) != p1 || !WIFEXITED(st))
			_exit(15);
		_exit(WEXITSTATUS(st));
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) {
		tally_fail("all: the namespace's run");
		return;
	}
	if (WEXITSTATUS(st) == 77) {
		tally_skip("all: no user namespace here");
		return;
	}
	tally_check(WEXITSTATUS(st) == 0, "all: PID 1 stops its namespace "
	    "in order, the orphan too (%d)", WEXITSTATUS(st));
}

int
main(void)
{
	tally_plan(10);
	test_groups();
	test_early();
	test_all();
	return (tally_done());
}
