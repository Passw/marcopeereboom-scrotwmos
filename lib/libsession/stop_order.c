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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* getdents64(), struct dirent64 */
#endif
#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE	/* musl's names for them */
#endif

#include "lib/libsession/stop_order.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define STOP_KIDS_MAX	256

/* STOP_ALL's leaders: the caller's children, each held by a pidfd. */
struct stop_kids {
	int	fd[STOP_KIDS_MAX];
	int	n;
};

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

/*
 * openat(2) with flags exactly as given, as the reaper's filter allows
 * them (lib/libsession/seccomp_relay.c): a libc may add O_LARGEFILE.
 */
static int
stop_open(int dir, const char *path, int flags)
{
	return ((int)syscall(SYS_openat, (long)dir, path, (long)flags));
}

/* The parent of process name in /proc, its pid in *pid; -1 if unread. */
static pid_t
stop_parent(int proc, const char *name, pid_t *pid)
{
	char	path[32], buf[512], *p;
	ssize_t	len;
	int	fd, id, ppid;

	if (snprintf(path, sizeof(path), "%s/stat", name) >= (int)sizeof(path))
		return (-1);
	if ((fd = stop_open(proc, path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	len = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (len <= 0)
		return (-1);
	buf[len] = '\0';
	/* "pid (comm) state ppid ...": comm may hold ')' too. */
	if ((p = strrchr(buf, ')')) == NULL || sscanf(buf, "%d", &id) != 1 ||
	    sscanf(p + 1, " %*c %d", &ppid) != 1)
		return (-1);
	*pid = id;
	return (ppid);
}

/*
 * SIGHUP to each of the caller's children, once, by a pidfd kept in k.
 * A pid in /proc may be another process's by the time its pidfd opens:
 * the pidfd's process is checked to be a child again before the signal.
 * None when /proc is not of the caller's pid namespace.
 */
static void
stop_kids_hup(struct stop_kids *k)
{
	struct dirent64	 d[16], *e;
	pid_t		 me = getpid(), pid;
	ssize_t		 len, off;
	int		 proc, fd;

	k->n = 0;
	if ((proc = stop_open(AT_FDCWD, "/proc", O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) < 0)
		return;
	if (stop_parent(proc, "self", &pid) < 0 || pid != me) {
		(void)close(proc);
		return;
	}
	while (k->n < STOP_KIDS_MAX &&
	    (len = getdents64(proc, d, sizeof(d))) > 0)
		for (off = 0; off < len && k->n < STOP_KIDS_MAX;
		    off += e->d_reclen) {
			e = (struct dirent64 *)((char *)d + off);
			if (e->d_name[0] < '1' || e->d_name[0] > '9' ||
			    stop_parent(proc, e->d_name, &pid) != me)
				continue;
			if ((fd = (int)syscall(SYS_pidfd_open, (long)pid,
			    0L)) < 0)
				continue;
			if (stop_parent(proc, e->d_name, &pid) != me ||
			    syscall(SYS_pidfd_send_signal, (long)fd,
			    (long)SIGHUP, NULL, 0L) != 0) {
				(void)close(fd);
				continue;
			}
			k->fd[k->n++] = fd;
		}
	(void)close(proc);
}

/* The leaders left: a group's, the process of its id; STOP_ALL's kids. */
static int
stop_leads(pid_t *pg, int n, const struct stop_kids *k)
{
	int	i, left = 0;

	for (i = 0; i < n; i++)
		if (pg[i] > 0 && pg[i] != STOP_ALL && kill(pg[i], 0) == 0)
			left++;
	for (i = 0; i < k->n; i++)
		if (syscall(SYS_pidfd_send_signal, (long)k->fd[i], 0L, NULL,
		    0L) == 0)
			left++;
	return (left);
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
    stop_close_fn closefn, stop_wait_fn waitfn, void *arg,
    struct stop_res *res)
{
	struct stop_kids	k;
	int64_t			t0, end;
	int			all, hup, term, i, t;

	res->close = res->hup = res->term = res->killed = 0;
	all = stop_left(pg, n);

	/*
	 * A close to each window first, as the user's: a signal is no
	 * quit to a browser.  Firefox dies on SIGHUP or SIGTERM, its
	 * session never saved; Chromium saves only on a SIGHUP to its
	 * browser alone.  The wait ends once each client asked is gone,
	 * in a group or not; a window that comes meanwhile is asked too.
	 * A leader is no witness: a shell's that forked the program and
	 * went, a program with no window.
	 */
	if (closefn != NULL && plan->close_ms > 0) {
		end = stop_now_ms() + plan->close_ms;
		while (closefn(arg) > 0 &&
		    (t = (int)(end - stop_now_ms())) > 0)
			waitfn(arg, t < STOP_STEP_MS ? t : STOP_STEP_MS);
		t = stop_left(pg, n);
		res->close = all - t;
		all = t;
	}
	if (all == 0)
		return;

	/*
	 * SIGHUP to each leader alone, and half the wait for them:
	 * Chromium's browser saves its profile on it and closes its own
	 * children, but its zygote, renderers and GPU process die on it at
	 * once, and a browser that loses them before it is done aborts, its
	 * profile marked crashed.  A group's id is not reused while the
	 * group has a member, so its leader is the spawn or no process.
	 */
	t0 = stop_now_ms();
	k.n = 0;
	for (i = 0; i < n; i++)
		if (pg[i] == STOP_ALL)
			stop_kids_hup(&k);
		else if (pg[i] > 0)
			(void)kill(pg[i], SIGHUP);
	while (stop_left(pg, n) > 0 && stop_leads(pg, n, &k) > 0 &&
	    (t = (int)(t0 + plan->hup_ms / 2 - stop_now_ms())) > 0)
		waitfn(arg, t < STOP_STEP_MS ? t : STOP_STEP_MS);
	for (i = 0; i < k.n; i++)
		(void)close(k.fd[i]);
	/* The rest, the other half. */
	t = (int)(t0 + plan->hup_ms - stop_now_ms());
	hup = stop_stage(pg, n, SIGHUP, t > 0 ? t : 0, waitfn, arg);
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
