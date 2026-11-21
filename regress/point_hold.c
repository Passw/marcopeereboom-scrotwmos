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
 * point_hold -- a point held in its suspend, for test_ttd.sh: the host
 * (ttd or a bare tt, pid) traced for its forks; each child of it traced
 * at its syscalls until one returns from a DM_DEV_SUSPEND ioctl that
 * suspends (DM_SUSPEND_FLAG), the point's (lib/libsession/mon_points.c
 * point_into).  That child is left stopped (SIGSTOP at its detach), the
 * device still suspended, and its pid printed; the rest are let go.  A
 * child's own child (the suspend's guard) is let go at once: it is what
 * the test proves.
 *
 * A host stopped by its caller (SIGSTOP) stays stopped until the
 * caller's SIGCONT.
 *
 * usage: point_hold pid seconds
 *
 * 0 and the pid on stdout; 1 when no suspend came in seconds.  At its
 * end it lets each tracee go itself, with the signal its stop holds.
 */

#include <sys/ioctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <linux/dm-ioctl.h>

#include <err.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HOLD_MAX	64

/* A child of the host: its pid, its last syscall entry's ioctl. */
static struct {
	pid_t	pid;
	int	suspend;	/* the entry: DM_DEV_SUSPEND, a suspend */
} kids[HOLD_MAX];

#define RELEASE_MS	2000	/* the tracees' stops for their release */

static pid_t	host;

/*
 * pid's parent, from /proc: its real one, not its tracer.  A new child's
 * first stop can come before its parent's fork event, so the event's pid
 * (PTRACE_GETEVENTMSG) is not there yet.  -1 none.
 */
static pid_t
parent_of(pid_t pid)
{
	char	path[64], line[128];
	FILE	*f;
	pid_t	pp = -1;

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, "PPid:", 5) == 0) {
			pp = (pid_t)strtol(line + 5, NULL, 10);
			break;
		}
	(void)fclose(f);
	return (pp);
}

/* The slot of pid: a child of the host's, added at its first stop. */
static int
kid(pid_t pid)
{
	int	i, slot = -1;

	for (i = 0; i < HOLD_MAX; i++) {
		if (kids[i].pid == pid)
			return (i);
		if (kids[i].pid == 0 && slot == -1)
			slot = i;
	}
	if (slot == -1 || parent_of(pid) != host)
		return (-1);
	kids[slot].pid = pid;
	kids[slot].suspend = 0;
	return (slot);
}

/* pid gone: its slot free. */
static void
kid_gone(pid_t pid)
{
	int	i;

	for (i = 0; i < HOLD_MAX; i++)
		if (kids[i].pid == pid)
			kids[i].pid = 0;
}

/*
 * The suspend asked: the dm_ioctl at addr in pid has DM_SUSPEND_FLAG
 * (a resume has none).  1 or 0.
 */
static int
suspends(pid_t pid, uint64_t addr)
{
	struct dm_ioctl	di;
	struct iovec	l = { &di, sizeof(di) };
	struct iovec	r = { (void *)(uintptr_t)addr, sizeof(di) };

	if (process_vm_readv(pid, &l, 1, &r, 1, 0) != (ssize_t)sizeof(di))
		return (0);
	return ((di.flags & DM_SUSPEND_FLAG) != 0);
}

/* now + ms on CLOCK_MONOTONIC, into end. */
static void
deadline(struct timespec *end, long long ms)
{
	(void)clock_gettime(CLOCK_MONOTONIC, end);
	end->tv_sec += (time_t)(ms / 1000);
	end->tv_nsec += (long)(ms % 1000) * 1000000L;
	if (end->tv_nsec >= 1000000000L) {
		end->tv_sec++;
		end->tv_nsec -= 1000000000L;
	}
}

/*
 * A stop or an end of pid (-1: any tracee) by end: its pid; 0 at end; -1
 * none to wait for.  SIGCHLD is blocked (main): a stop that comes before
 * the sigtimedwait stays pending, so no wake is lost.
 */
static pid_t
wait_until(pid_t pid, int *st, const struct timespec *end)
{
	struct timespec	now, left;
	sigset_t	set;
	pid_t		r;

	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGCHLD);
	for (;;) {
		if ((r = waitpid(pid, st, __WALL | WNOHANG)) != 0)
			return (r < 0 ? -1 : r);
		(void)clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > end->tv_sec || (now.tv_sec == end->tv_sec &&
		    now.tv_nsec >= end->tv_nsec))
			return (0);
		left.tv_sec = end->tv_sec - now.tv_sec;
		left.tv_nsec = end->tv_nsec - now.tv_nsec;
		if (left.tv_nsec < 0) {
			left.tv_sec--;
			left.tv_nsec += 1000000000L;
		}
		(void)sigtimedwait(&set, NULL, &left);
	}
}

/*
 * pid, stopped with status st, detached with the signal its stop holds,
 * so a signal on its way to it is not lost.
 */
static void
let_go(pid_t pid, int st)
{
	int	sig = WSTOPSIG(st);

	/* An event's stop, the interrupt's or a syscall's: no signal. */
	if (st >> 16 != 0 || sig == SIGTRAP || sig == (SIGTRAP | 0x80))
		sig = 0;
	(void)ptrace(PTRACE_DETACH, pid, NULL, (void *)(long)sig);
}

/*
 * pid let go: stopped by PTRACE_INTERRUPT, then detached (let_go).  One
 * that does not stop by end (D state, on the suspended root) is left to
 * the kernel's detach at this process's exit.
 */
static void
release(pid_t pid, const struct timespec *end)
{
	int	st;

	if (ptrace(PTRACE_INTERRUPT, pid, NULL, NULL) == 0 &&
	    wait_until(pid, &st, end) == pid && WIFSTOPPED(st))
		let_go(pid, st);
}

int
main(int argc, char *argv[])
{
	struct __ptrace_syscall_info	si;
	struct timespec			end;
	sigset_t			set;
	pid_t				pid, held = 0;
	int				st, sig, k, s;

	if (argc != 3)
		errx(2, "usage: point_hold pid seconds");
	host = (pid_t)strtol(argv[1], NULL, 10);
	/*
	 * SIGCHLD blocked, its action the default (an ignored one, from the
	 * caller across exec, sends no SIGCHLD at a stop): each wait is a
	 * bounded sigtimedwait (wait_until).
	 */
	(void)signal(SIGCHLD, SIG_DFL);
	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGCHLD);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0)
		err(1, "point_hold: sigprocmask");
	deadline(&end, strtoll(argv[2], NULL, 10) * 1000);
	if (ptrace(PTRACE_SEIZE, host, NULL, (void *)(long)
	    (PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE |
	    PTRACE_O_TRACESYSGOOD)) != 0)
		err(1, "point_hold: seize %d", (int)host);
	while (held == 0) {
		if ((pid = wait_until(-1, &st, &end)) <= 0)
			break;
		if (!WIFSTOPPED(st)) {
			kid_gone(pid);
			continue;
		}
		sig = WSTOPSIG(st);
		if (pid == host) {
			/*
			 * Its group-stop (the caller's SIGSTOP, at the seize
			 * or after it): kept, listened in (PTRACE_LISTEN).  It
			 * runs at the caller's SIGCONT, once the caller sees it
			 * traced: a host let run at its attach can end its
			 * point and this hold before then, and is left
			 * stopped.  Its forks alone: a signal it got passed on.
			 */
			if (st >> 16 == PTRACE_EVENT_STOP && sig != SIGTRAP) {
				(void)ptrace(PTRACE_LISTEN, pid, NULL, NULL);
				continue;
			}
			if (st >> 16 != 0 || sig == SIGTRAP)
				sig = 0;
			(void)ptrace(PTRACE_CONT, pid, NULL, (void *)(long)sig);
			continue;
		}
		if ((k = kid(pid)) == -1) {
			/* The guard, or what a child runs: let go. */
			(void)ptrace(PTRACE_DETACH, pid, NULL, NULL);
			continue;
		}
		if (sig == (SIGTRAP | 0x80)) {
			memset(&si, 0, sizeof(si));
			if (ptrace(PTRACE_GET_SYSCALL_INFO, pid,
			    (void *)sizeof(si), &si) <= 0)
				s = -1;
			else
				s = si.op;
			if (s == PTRACE_SYSCALL_INFO_ENTRY)
				kids[k].suspend = si.entry.nr == SYS_ioctl &&
				    si.entry.args[1] == DM_DEV_SUSPEND &&
				    suspends(pid, si.entry.args[2]);
			else if (s == PTRACE_SYSCALL_INFO_EXIT &&
			    kids[k].suspend && si.exit.rval == 0) {
				/* Held: stopped once let go. */
				(void)ptrace(PTRACE_DETACH, pid, NULL,
				    (void *)(long)SIGSTOP);
				kid_gone(pid);
				held = pid;
				continue;
			}
			sig = 0;
		} else if (st >> 16 != 0 || sig == SIGSTOP || sig == SIGTRAP)
			sig = 0;
		(void)ptrace(PTRACE_SYSCALL, pid, NULL, (void *)(long)sig);
	}
	/*
	 * The rest let go, each with its own signal: first each stop already
	 * reported (a new fork's too), then each tracee known, stopped for it,
	 * all within one RELEASE_MS.
	 */
	deadline(&end, RELEASE_MS);
	while ((pid = waitpid(-1, &st, __WALL | WNOHANG)) > 0)
		if (WIFSTOPPED(st))
			let_go(pid, st);
	for (k = 0; k < HOLD_MAX; k++)
		if (kids[k].pid != 0)
			release(kids[k].pid, &end);
	release(host, &end);
	if (held == 0)
		return (1);
	printf("%d\n", (int)held);
	return (0);
}
