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
 * The caller's loop (the display) runs till the end.  Then a browser,
 * as Chromium's: its children die on SIGHUP, and it needs a while after
 * its own to save, with them there; and a leader that ignores SIGHUP,
 * whose children have it after half the wait.  Then the same as a
 * namespace's PID 1 stops everything (STOP_ALL), as the VM's PID 1
 * (guest_end) and a container's reaper do: without its own /proc, and
 * with it under the reaper's own filter.
 */

#include "lib/libsession/seccomp_relay.h"
#include "lib/libsession/stop_order.h"
#include "tally.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/wait.h>

enum fake { HUP_SAVER, TERM_EXITER, IGNORER };

/* Wide, for a loaded make test -j: each check has its margin in these. */
#define NFAKE		3
#define HUP_MS		1200
#define TERM_MS		1200
#define KILL_MS		2000
#define SAVE_MS		150	/* the browser's save after SIGHUP */
#define NKID		2
#define CLOSE_MS	1200

static const struct stop_plan	plan = {
	.hup_ms = HUP_MS,
	.term_ms = TERM_MS,
	.kill_ms = KILL_MS,
};
static const struct stop_plan	close_plan = {
	.close_ms = CLOSE_MS,
	.hup_ms = HUP_MS,
	.term_ms = TERM_MS,
	.kill_ms = KILL_MS,
};

static struct {
	pid_t	pid;
	int	status;
	int64_t	end;		/* ms from t0; -1 not reaped */
} fk[NFAKE];
static int64_t	t0;
static int	display_up, dispatched, down_seen;
static int64_t	last_dispatch;

static char			tdir[] = "/var/tmp/test_stop_order.XXXXXX";
static char			saved[sizeof(tdir) + 8];
static int			verdict[2];	/* a kid's byte at SIGHUP */
static int			win[2];		/* a window's close */
static volatile sig_atomic_t	hup_seen;

/* A kid's note of a signal: which, and when, ms on the clock. */
struct note {
	int	sig;
	int64_t	ms;
};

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

static void
hup_note(int sig)
{
	(void)sig;
	hup_seen = 1;
}

/* A renderer: SIGHUP ends it; it says if the profile was saved by then. */
static void
kid_hup(int sig)
{
	char	c = access(saved, F_OK) == 0 ? 'S' : 'C';

	(void)sig;
	(void)write(verdict[1], &c, 1);
	_exit(0);
}

/* A child of the leader that ignores SIGHUP: notes each, ends on TERM. */
static void
kid_note(int sig)
{
	struct note	n;

	n.sig = sig;
	n.ms = now_ms();
	(void)write(verdict[1], &n, sizeof(n));
	if (sig == SIGTERM)
		_exit(0);
}

/* A fake program, in a group of its own (setsid, as every spawn). */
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

/*
 * A browser with NKID renderers in its group.  On SIGHUP it saves,
 * SAVE_MS on, and exits 3, its renderers left to the stop; a renderer
 * gone before then is the browser's abort, exit 9, nothing saved.
 */
static pid_t
browser_start(int own_group)
{
	int	p[2], fd, i;
	pid_t	pid;
	char	c = 0;

	if (pipe(p) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		if (own_group)
			(void)setsid();
		(void)signal(SIGHUP, kid_hup);
		for (i = 0; i < NKID; i++)
			if (fork() == 0)
				for (;;)
					(void)pause();
		(void)signal(SIGHUP, hup_note);
		(void)signal(SIGTERM, SIG_IGN);
		(void)write(p[1], &c, 1);
		while (!hup_seen)
			(void)poll(NULL, 0, 10);
		(void)poll(NULL, 0, SAVE_MS);
		if (waitpid(-1, NULL, WNOHANG) != 0)
			_exit(9);
		if ((fd = open(saved, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
		    0600)) < 0)
			_exit(10);
		(void)close(fd);
		_exit(3);
	}
	(void)close(p[1]);
	if (pid > 0)
		(void)read(p[0], &c, 1);
	(void)close(p[0]);
	return (pid);
}

/*
 * Firefox: its window's close (a byte on win) saves, SAVE_MS on, and
 * exits 5; SIGHUP or SIGTERM ends it at once, nothing saved.  WIN_LINGER
 * leaves a helper in its group till SIGHUP; WIN_CHILD's leader forks
 * the window's process and goes at once, as sh -c 'firefox &'; WIN_HUNG
 * takes its close and does nothing.  win_pid is the window's process.
 */
enum win_mode { WIN_SELF, WIN_LINGER, WIN_CHILD, WIN_HUNG };

static pid_t	win_pid;

static pid_t
window_start(enum win_mode mode)
{
	int	p[2], fd;
	pid_t	pid, w;
	char	c;

	if (pipe(p) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)setsid();
		(void)signal(SIGHUP, SIG_DFL);
		(void)signal(SIGTERM, SIG_DFL);
		if (mode == WIN_LINGER && fork() == 0)
			for (;;)
				(void)pause();
		if (mode == WIN_CHILD && (w = fork()) != 0) {
			(void)write(p[1], &w, sizeof(w));
			_exit(0);
		}
		if (mode != WIN_CHILD) {
			w = getpid();
			(void)write(p[1], &w, sizeof(w));
		}
		if (read(win[0], &c, 1) != 1)
			_exit(11);
		if (mode == WIN_HUNG)
			for (;;)
				(void)pause();
		(void)poll(NULL, 0, SAVE_MS);
		if ((fd = open(saved, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
		    0600)) < 0)
			_exit(10);
		(void)close(fd);
		_exit(5);
	}
	(void)close(p[1]);
	win_pid = -1;
	if (pid > 0 && read(p[0], &win_pid, sizeof(win_pid)) !=
	    (ssize_t)sizeof(win_pid))
		win_pid = -1;
	(void)close(p[0]);
	return (pid);
}

/*
 * The caller's close: to the window, once, if arg says there is one
 * (its flag, set once asked); the window's process up is one left.
 */
static int
fake_close(void *arg)
{
	int	*asked = arg;
	char	 c = 'c';

	if (asked == NULL)
		return (0);
	if (!*asked) {
		(void)write(win[1], &c, 1);
		*asked = 1;
	}
	return (win_pid > 0 && kill(win_pid, 0) == 0);
}

/* A leader that ignores SIGHUP and ends on SIGTERM, NKID noting kids. */
static pid_t
deaf_start(void)
{
	int	p[2], i;
	pid_t	pid;
	char	c = 0;

	if (pipe(p) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)setsid();
		(void)signal(SIGHUP, kid_note);
		(void)signal(SIGTERM, kid_note);
		for (i = 0; i < NKID; i++)
			if (fork() == 0)
				for (;;)
					(void)pause();
		(void)signal(SIGHUP, SIG_IGN);
		(void)signal(SIGTERM, term_exit);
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

/* The renderers' bytes: "SS" each signalled after the save. */
static int
kids_after_save(void)
{
	char	b[NKID + 1];

	return (read(verdict[0], b, sizeof(b)) == NKID &&
	    memcmp(b, "SS", NKID) == 0);
}

/* The caller's loop: waits, then reaps as scrotwmd's SIGCHLD does. */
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
	(void)poll(NULL, 0, ms);
	while ((p = waitpid(-1, &st, WNOHANG)) > 0)
		for (i = 0; i < NFAKE; i++)
			if (fk[i].pid == p) {
				fk[i].status = st;
				fk[i].end = now_ms() - t0;
			}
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
	dispatched = down_seen = 0;
	t0 = now_ms();
	stop_order(pg, NFAKE + 1, &plan, NULL, fake_loop, NULL, &res);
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
	tally_check(ended(HUP_SAVER, 3) && fk[HUP_SAVER].end < HUP_MS / 2,
	    "groups: the saver ends on SIGHUP, in its half (%lld ms)",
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
	stop_order(pg, 2, &plan, NULL, fake_loop, NULL, &res);
	took = now_ms() - t0;
	tally_check(res.hup == 2 && res.term == 0 && res.killed == 0 &&
	    took < HUP_MS / 2, "early: all gone on SIGHUP, done at once "
	    "(%lld ms)", (long long)took);

	t0 = now_ms();
	pg[0] = pg[1] = -1;
	stop_order(pg, 2, &plan, NULL, fake_loop, NULL, &res);
	stop_order(NULL, 0, &plan, NULL, fake_loop, NULL, &res);
	tally_check(res.hup == 0 && res.killed == 0 && now_ms() - t0 < 50,
	    "early: no group, nothing waited");
}

/*
 * The windows' close first: the window saves and exits, no signal, and
 * its process gone ends the wait, a leader's with no window too.  A
 * leader that forked the window's process and went ends nothing; a hung
 * window holds the wait to its end, the loop run and the display up.
 * No window asked, no close wait.
 */
static void
test_close(void)
{
	struct stop_res	res;
	pid_t		pg[2];
	int64_t		took;
	int		asked;

	(void)unlink(saved);
	fk[0].pid = pg[0] = window_start(WIN_SELF);
	fk[1].pid = pg[1] = fake_start(HUP_SAVER, 1);
	fk[0].end = fk[1].end = -1;
	fk[2].pid = -1;
	display_up = 1;
	asked = 0;
	t0 = now_ms();
	stop_order(pg, 2, &close_plan, fake_close, fake_loop, &asked, &res);
	tally_check(ended(0, 5) && access(saved, F_OK) == 0 &&
	    fk[0].end < CLOSE_MS,
	    "close: the window saved and exited on its close (%lld ms)",
	    (long long)fk[0].end);
	tally_check(ended(1, 3) && fk[1].end >= fk[0].end &&
	    fk[1].end < CLOSE_MS,
	    "close: the windowless one's SIGHUP once the window is gone "
	    "(%lld ms)", (long long)fk[1].end);
	tally_check(res.close == 1 && res.hup == 1 && res.term == 0 &&
	    res.killed == 0, "close: 1 on close, 1 on SIGHUP (%d %d %d %d)",
	    res.close, res.hup, res.term, res.killed);

	(void)unlink(saved);
	fk[0].pid = pg[0] = window_start(WIN_LINGER);
	fk[0].end = -1;
	fk[1].pid = -1;
	asked = 0;
	t0 = now_ms();
	stop_order(pg, 1, &close_plan, fake_close, fake_loop, &asked, &res);
	took = now_ms() - t0;
	tally_check(ended(0, 5) && access(saved, F_OK) == 0 &&
	    res.close == 0 && res.hup == 1 && res.term == 0 &&
	    took < CLOSE_MS, "close: the window quit, its helper's SIGHUP "
	    "then (%d %d, %lld ms)", res.close, res.hup, (long long)took);

	(void)unlink(saved);
	fk[0].pid = pg[0] = window_start(WIN_CHILD);
	fk[0].end = -1;
	asked = 0;
	t0 = now_ms();
	stop_order(pg, 1, &close_plan, fake_close, fake_loop, &asked, &res);
	took = now_ms() - t0;
	tally_check(access(saved, F_OK) == 0 && res.close == 1 &&
	    res.hup == 0 && took >= SAVE_MS && took < CLOSE_MS,
	    "close: the leader gone at once, the window's process waited "
	    "for, saved (%d %d, %lld ms)", res.close, res.hup,
	    (long long)took);

	fk[0].pid = pg[0] = window_start(WIN_HUNG);
	fk[0].end = -1;
	asked = 0;
	dispatched = down_seen = 0;
	t0 = now_ms();
	stop_order(pg, 1, &close_plan, fake_close, fake_loop, &asked, &res);
	took = now_ms() - t0;
	tally_check(fk[0].end >= CLOSE_MS && WIFSIGNALED(fk[0].status) &&
	    WTERMSIG(fk[0].status) == SIGHUP && res.close == 0 &&
	    res.hup == 1 && dispatched > 0 && !down_seen &&
	    took < CLOSE_MS + HUP_MS / 2, "close: a hung window, the wait "
	    "bounded, the loop run, then SIGHUP (%lld ms)",
	    (long long)fk[0].end);

	fk[0].pid = pg[0] = fake_start(HUP_SAVER, 1);
	fk[0].end = -1;
	t0 = now_ms();
	stop_order(pg, 1, &close_plan, fake_close, fake_loop, NULL, &res);
	took = now_ms() - t0;
	tally_check(ended(0, 3) && res.close == 0 && res.hup == 1 &&
	    took < HUP_MS / 2, "close: no window, no close wait (%lld ms)",
	    (long long)took);
}

/*
 * The browser's group: SIGHUP to it alone, its renderers only once it
 * saved and went.  A SIGHUP to the whole group at once would end them
 * first, and the browser unsaved.
 */
static void
test_browser(void)
{
	struct stop_res	res;
	pid_t		pg[1];
	int64_t		took;

	(void)unlink(saved);
	fk[0].pid = pg[0] = browser_start(1);
	fk[0].end = -1;
	fk[1].pid = fk[2].pid = -1;
	display_up = 1;
	t0 = now_ms();
	stop_order(pg, 1, &plan, NULL, fake_loop, NULL, &res);
	took = now_ms() - t0;

	tally_check(ended(0, 3) && access(saved, F_OK) == 0,
	    "browser: saved on its SIGHUP, its renderers there");
	tally_check(kids_after_save(),
	    "browser: its renderers signalled after the save");
	tally_check(res.hup == 1 && res.term == 0 && res.killed == 0 &&
	    took >= SAVE_MS && took < HUP_MS && pg[0] == -1,
	    "browser: the group gone on SIGHUP (%d %d %d, %lld ms)",
	    res.hup, res.term, res.killed, (long long)took);
}

/*
 * A leader that ignores SIGHUP: its children have their SIGHUP once
 * half the wait is over, not before, and SIGTERM after all of it.
 */
static void
test_deaf(void)
{
	struct stop_res	res;
	struct note	n[2 * NKID + 1];
	pid_t		pg[1];
	ssize_t		len;
	int		i, hups = 0, terms = 0, early = 0;

	fk[0].pid = pg[0] = deaf_start();
	fk[0].end = -1;
	fk[1].pid = fk[2].pid = -1;
	display_up = 1;
	t0 = now_ms();
	stop_order(pg, 1, &plan, NULL, fake_loop, NULL, &res);
	len = read(verdict[0], n, sizeof(n));
	for (i = 0; len > 0 && i < (int)(len / (ssize_t)sizeof(n[0])); i++)
		if (n[i].sig == SIGHUP) {
			hups++;
			if (n[i].ms - t0 < HUP_MS / 2)
				early++;
		} else if (n[i].sig == SIGTERM) {
			terms++;
			if (n[i].ms - t0 < HUP_MS)
				early++;
		}
	tally_check(hups == NKID && terms == NKID && early == 0,
	    "deaf leader: its children SIGHUP after half the wait, SIGTERM "
	    "after it (%d %d, %d early)", hups, terms, early);
	tally_check(ended(0, 4) && res.term == 1 && res.killed == 0,
	    "deaf leader: ends on SIGTERM (%d %d %d)", res.hup, res.term,
	    res.killed);
}

/*
 * STOP_ALL as a namespace's PID 1 with no /proc of its own (the host's
 * names other processes): no leaders, kill(-1) at once.  The three
 * fakes, not in groups of their own, and an orphan the namespace hands
 * PID 1.  The exit code says what it saw: 0 all as it should be.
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
	stop_order(&all, 1, &plan, NULL, stop_reap_wait, NULL, &res);
	took = now_ms() - t0;
	if (res.hup != 0 || res.term != 0 || res.killed != 1)
		return (11);
	if (took < HUP_MS + TERM_MS || took >= HUP_MS + TERM_MS + KILL_MS)
		return (12);
	if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD)
		return (13);
	return (0);
}

/*
 * STOP_ALL as a container's reaper: its own /proc, its filter armed
 * (seccomp_reaper_install), a browser its child and an orphan that
 * ends on SIGTERM.  The browser has SIGHUP first; its renderers, its
 * grandchildren, once it is gone.  A call outside the filter kills
 * PID 1: the exit code is then not seen.
 */
static int
all_reaper_pid1(void)
{
	struct stop_res	res;
	pid_t		all = STOP_ALL;

	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		return (77);
	if (browser_start(0) < 0)
		return (10);
	if (fork() == 0) {
		(void)fake_start(TERM_EXITER, 0);
		_exit(0);
	}
	(void)wait(NULL);
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_reaper_install() != 0)
		return (11);
	stop_order(&all, 1, &plan, NULL, stop_reap_wait, NULL, &res);
	if (res.hup != 0 || res.term != 1 || res.killed != 0)
		return (12);
	if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD)
		return (13);
	return (0);
}

/* fn's exit code, run as PID 1 of a new namespace; 77 none here. */
static int
in_pid1(int (*fn)(void), int flags)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == 0) {
		pid_t	p1;

		if (unshare(CLONE_NEWUSER | CLONE_NEWPID | flags) != 0)
			_exit(77);
		if ((p1 = fork()) == 0)
			_exit(getpid() == 1 ? fn() : 20);
		if (p1 < 0 || waitpid(p1, &st, 0) != p1)
			_exit(21);
		if (WIFSIGNALED(st))
			_exit(100 + WTERMSIG(st));
		_exit(WEXITSTATUS(st));
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

static void
test_all(void)
{
	int	rv;

	if ((rv = in_pid1(all_pid1, 0)) == 77)
		tally_skip("all: no user namespace here");
	else
		tally_check(rv == 0, "all, no /proc of its own: kill(-1) at "
		    "once, the orphan too (%d)", rv);
	(void)unlink(saved);
	if ((rv = in_pid1(all_reaper_pid1, CLONE_NEWNS)) == 77)
		tally_skip("all: no namespace with its own /proc here");
	else {
		tally_check(rv == 0, "all, the reaper's filter: no call "
		    "outside it, the orphan ended (%d; %d is SIGSYS)", rv,
		    100 + SIGSYS);
		tally_check(access(saved, F_OK) == 0 && kids_after_save(),
		    "all: PID 1's child saved before its renderers' SIGHUP");
	}
}

int
main(void)
{
	tally_plan(24);
	if (mkdtemp(tdir) == NULL || pipe2(verdict, O_NONBLOCK) != 0 ||
	    pipe(win) != 0) {
		perror("test_stop_order");
		return (1);
	}
	(void)snprintf(saved, sizeof(saved), "%s/saved", tdir);
	/* The renderers, orphaned, are reaped here. */
	(void)prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
	test_groups();
	test_early();
	test_close();
	test_browser();
	test_deaf();
	test_all();
	(void)unlink(saved);
	(void)rmdir(tdir);
	return (tally_done());
}
