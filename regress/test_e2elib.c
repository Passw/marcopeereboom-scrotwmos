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
 * test_e2elib -- the pieces an end-to-end suite in C stands on, proven
 * before a suite leans on them: the tally's contract (a short run, a
 * stale plan, a skip with no weight, FAIL_ON_SKIP), the log reader
 * (complete lines only, a NUL, offsets, the wait), every pattern
 * test_vm_switch uses against a line it must match and a near miss, the
 * /proc readers on processes of this test's own, a unix socket's peer,
 * a child spawned bare and its parent's death, the pid trust, and the
 * supervisor's sweep after a run that crashed.  As root: the drop and
 * its caps, the dumpable probe and its control, a dropped child's
 * parent death, and netns links, addresses, neighbours and connects.
 *
 * Not root: the root rows are one announced skip.  check-root runs it
 * with FAIL_ON_SKIP=1.
 */

#define _GNU_SOURCE	/* setns, unshare, pipe2 */

#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"

#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <linux/capability.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "e2e.h"
#include "tally.h"
#define VMSW_RE_TABLE
#include "vmsw_re.h"
#include "vmm/vmm.h"

#define ROOT_ROWS	21
#define NOBODY		65534

static char	self[4096];
static char	tmp[256];

/*
 * The tally's probes: small suites, each run by exec'ing this program
 * again, so each starts from a fresh tally.
 */
static int
probe_suite(int n)
{
	switch (n) {
	case 0:				/* a full run */
		tally_plan(2);
		tally_pass("a");
		tally_pass("b");
		break;
	case 1:				/* a failed assert */
		tally_plan(2);
		tally_pass("a");
		tally_fail("b");
		break;
	case 2:				/* fewer reached than planned */
		tally_plan(3);
		tally_pass("a");
		tally_pass("b");
		break;
	case 3:				/* a stale plan */
		tally_plan(1);
		tally_pass("a");
		tally_pass("b");
		break;
	case 4:				/* an announced skip reconciles */
		tally_plan(3);
		tally_pass("a");
		tally_skip_note(2, "b and c");
		break;
	case 5:				/* a skip that says no weight */
		tally_plan(1);
		tally_skip_note(0, "what");
		tally_pass("a");
		break;
	case 6:				/* the suite skipped whole */
		tally_skip("nothing here");
		break;
	case 7:				/* tally_check both ways */
		tally_plan(2);
		tally_check(1, "yes");
		tally_check(0, "no");
		break;
	case 8:				/* no plan yet, a skip */
		tally_unplanned();
		tally_pass("a");
		tally_skip_note(1, "b");
		break;
	case 9:				/* no plan yet, a failure */
		tally_unplanned();
		tally_fail("a");
		break;
	}
	return (tally_done());
}

/*
 * This program run as a probe, its stdout into out: its exit status,
 * E2E_TTY_LATE killed.
 */
static int
probe(int n, const char *fos, char *out, size_t len)
{
	char		 arg[16], *argv[4], *envp[2];
	char		 env[32];
	struct e2e_tty	 t;

	(void)snprintf(arg, sizeof(arg), "%d", n);
	argv[0] = self;
	argv[1] = (char *)"--probe";
	argv[2] = arg;
	argv[3] = NULL;
	envp[0] = NULL;
	if (fos != NULL) {
		(void)snprintf(env, sizeof(env), "FAIL_ON_SKIP=%s", fos);
		envp[0] = env;
		envp[1] = NULL;
	}
	memset(&t, 0, sizeof(t));
	t.argv = argv;
	t.envp = envp;
	t.ms = 10000;
	t.outfd = -1;
	t.out = out;
	t.outcap = len;
	return (e2e_tty_run(&t));
}

/* A password asked as ask_secret asks it: its echo off, what came read. */
static int
tty_ask(void *arg)
{
	struct termios	tio, was;
	char		line[64];

	(void)arg;
	printf("word: ");
	(void)fflush(stdout);
	if (tcgetattr(STDIN_FILENO, &was) != 0)
		return (2);
	tio = was;
	tio.c_lflag &= ~(tcflag_t)ECHO;
	if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &tio) != 0)
		return (2);
	if (fgets(line, sizeof(line), stdin) == NULL)
		return (1);
	(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &was);
	printf("got %s", line);
	return (0);
}

/* "word: " in out: line 0's prompt. */
static int
tty_word(const char *out, size_t i, void *arg)
{
	(void)arg;
	return (i == 0 && strstr(out, "word: ") != NULL);
}

/* e2e_tty_run: a pipe, the pty each way, a line at its prompt, a Ctrl-C. */
static void
test_tty(void)
{
	static char *const	pipe_av[] = { (char *)"/bin/sh", (char *)"-c",
	    (char *)"echo out; echo err >&2", NULL };
	static char *const	tty_av[] = { (char *)"/bin/sh", (char *)"-c",
	    (char *)"[ -t 1 ] && echo tty", NULL };
	static char *const	late_av[] = { (char *)"/bin/sleep",
	    (char *)"30", NULL };
	static const char *const	word[] = { "banana12" };
	static const char *const	intr[] = { E2E_TTY_INTR };
	struct e2e_tty		t;
	char			out[256], err[256], echo[256];
	long long		t0;
	int			rc;

	memset(&t, 0, sizeof(t));
	t.argv = pipe_av;
	t.ms = 5000;
	t.outfd = -1;
	t.out = out;
	t.outcap = sizeof(out);
	t.err = err;
	t.errcap = sizeof(err);
	rc = e2e_tty_run(&t);
	tally_check(rc == 0 && strcmp(out, "out\n") == 0 &&
	    strcmp(err, "err\n") == 0,
	    "tty: off the pty, stdout and stderr each its own");

	memset(&t, 0, sizeof(t));
	t.argv = tty_av;
	t.tty = E2E_TTY_OUT;
	t.ms = 5000;
	t.outfd = -1;
	t.out = out;
	t.outcap = sizeof(out);
	rc = e2e_tty_run(&t);
	tally_check(rc == 0 && strstr(out, "tty") != NULL,
	    "tty: E2E_TTY_OUT, its stdout a terminal");

	memset(&t, 0, sizeof(t));
	t.fn = tty_ask;
	t.tty = E2E_TTY_IN;
	t.typed = word;
	t.ntyped = 1;
	t.asked = tty_word;
	t.ms = 5000;
	t.outfd = -1;
	t.out = out;
	t.outcap = sizeof(out);
	t.echo = echo;
	t.echocap = sizeof(echo);
	rc = e2e_tty_run(&t);
	tally_check(rc == 0 && strstr(out, "got banana12\n") != NULL &&
	    strstr(echo, "banana12") == NULL && t.echo_on,
	    "tty: a line typed at its prompt, the echo off, not echoed, "
	    "the echo back on");

	t.typed = intr;
	t0 = e2e_ms();
	rc = e2e_tty_run(&t);
	tally_check(rc == E2E_TTY_LATE && e2e_ms() - t0 < 4000 &&
	    strstr(out, "got") == NULL,
	    "tty: E2E_TTY_INTR at a prompt, the child killed by SIGINT");

	memset(&t, 0, sizeof(t));
	t.argv = late_av;
	t.ms = 300;
	t.outfd = -1;
	t0 = e2e_ms();
	rc = e2e_tty_run(&t);
	tally_check(rc == E2E_TTY_LATE && e2e_ms() - t0 < 6000,
	    "tty: past its deadline, TERM: E2E_TTY_LATE");
}

static void
test_tally(void)
{
	char	out[4096];

	tally_check(probe(0, NULL, out, sizeof(out)) == 0 &&
	    strstr(out, "--- 2/2 passed, 0 failed, 0 skipped ---") != NULL,
	    "tally: a full run passes");
	tally_check(probe(1, NULL, out, sizeof(out)) == 1 &&
	    strstr(out, "  FAIL: b\n") != NULL,
	    "tally: a failed assert fails the run, named");
	tally_check(probe(2, NULL, out, sizeof(out)) == 1 &&
	    strstr(out, "the plan is 3 asserts and 2 were reached") != NULL,
	    "tally: fewer asserts than planned fails, the shortfall named");
	tally_check(probe(3, NULL, out, sizeof(out)) == 1 &&
	    strstr(out, "the plan is 1 asserts and 2 were reached") != NULL,
	    "tally: more asserts than planned (a stale plan) fails");
	tally_check(probe(4, NULL, out, sizeof(out)) == 0 &&
	    strstr(out, "(2 asserts)") != NULL,
	    "tally: an announced skip with its weight reconciles");
	tally_check(probe(4, "1", out, sizeof(out)) == 1 &&
	    strstr(out, "FAIL_ON_SKIP: 2 asserts did not run") != NULL,
	    "tally: FAIL_ON_SKIP=1 makes a skip the failure");
	tally_check(probe(5, NULL, out, sizeof(out)) == 1 &&
	    strstr(out, "a skip of 0 asserts") != NULL &&
	    strstr(out, "PASS") == NULL,
	    "tally: a skip that states no weight is refused, the run ended");
	tally_check(probe(6, NULL, out, sizeof(out)) == 0 &&
	    probe(6, "1", out, sizeof(out)) == 1 &&
	    strstr(out, "this suite did not run at all") != NULL,
	    "tally: a suite skipped whole passes, but not under FAIL_ON_SKIP");
	tally_check(probe(7, NULL, out, sizeof(out)) == 1 &&
	    strstr(out, "  PASS: yes\n  FAIL: no\n") != NULL,
	    "tally: tally_check counts each way");
	tally_check(probe(8, NULL, out, sizeof(out)) == 0 &&
	    strstr(out, "1/2 passed, 0 failed, 1 skipped (no plan set)") !=
	    NULL && probe(8, "", out, sizeof(out)) == 0 &&
	    probe(8, "1", out, sizeof(out)) == 1 &&
	    strstr(out, "FAIL_ON_SKIP: 1 asserts did not run") != NULL &&
	    probe(9, NULL, out, sizeof(out)) == 1,
	    "tally: no plan yet: the counts said, a failure fails, a skip "
	    "fails only under FAIL_ON_SKIP=1");
}

static int
append(const char *path, const void *b, size_t n)
{
	int	fd, rv;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
	    0600)) == -1)
		return (-1);
	rv = write(fd, b, n) == (ssize_t)n ? 0 : -1;
	(void)close(fd);
	return (rv);
}

static void
test_log(void)
{
	struct e2e_log	 l;
	char		 path[512], line[256];
	long		 at, a2;
	long long	 t;
	size_t		 mark;

	(void)snprintf(path, sizeof(path), "%s/log", tmp);
	(void)unlink(path);
	(void)e2e_log_open(&l, path);
	tally_check(e2e_log_poll(&l) == 0 && e2e_log_end(&l) == 0 &&
	    e2e_log_count(&l, "x", 0) == 0,
	    "log: no file yet is an empty log");

	(void)append(path, "a line\nswmbulk 83", 17);
	tally_check(e2e_log_count(&l, "^swmbulk [0-9]+$", 0) == 0 &&
	    e2e_log_count(&l, "^a line$", 0) == 1,
	    "log: a line half written is not a line yet");
	(void)append(path, "88608\n", 6);
	tally_check(e2e_log_count(&l, "^swmbulk 8388608$", 0) == 1,
	    "log: the line whole, it matches whole");

	(void)append(path, "\0\0net: eth0.2 up\n", 17);
	tally_check(e2e_log_count(&l, "net: eth0\\.2 up$", 0) == 1,
	    "log: a NUL before the text does not end the line");

	mark = e2e_log_end(&l);
	(void)append(path, "one\ntwo\none\n", 12);
	at = e2e_log_find(&l, "^one$", mark);
	a2 = e2e_log_find(&l, "^one$", (size_t)at + 1);
	e2e_log_line(&l, a2, line, sizeof(line));
	tally_check(at == (long)mark && a2 == (long)mark + 8 &&
	    strcmp(line, "one") == 0 &&
	    e2e_log_count(&l, "^one$", mark) == 2 &&
	    e2e_log_count(&l, "^one$", e2e_log_end(&l)) == 0 &&
	    e2e_log_find(&l, "^a line$", mark) == -1,
	    "log: offsets: the first at since, one past it the next, none "
	    "before");

	(void)append(path, "k 1\nk 2\n", 8);
	tally_check(e2e_log_last(&l, "^k ", 0, line, sizeof(line)) == 0 &&
	    strcmp(line, "k 2") == 0 &&
	    e2e_log_last(&l, "^z", 0, line, sizeof(line)) == -1 &&
	    line[0] == '\0',
	    "log: the last match, and none");

	t = e2e_ms();
	at = e2e_log_wait(&l, "^never$", 0, 300);
	t = e2e_ms() - t;
	tally_check(at == -1 && t >= 300 && t < 1500,
	    "log: a wait for what never comes ends at its time");
	(void)append(path, "late\n", 5);
	tally_check(e2e_log_wait(&l, "^late$", mark, 1000) != -1,
	    "log: a wait finds a line appended");
	e2e_log_close(&l);
	(void)unlink(path);
}

/*
 * The progname a dom0 line begins with, or NULL for none: "swm-wl: " for
 * the compositor and monitor, "swm-vmm: " for the VMM's own stderr.
 */
static const char *
dom0_progname(const char *hit)
{
	static const char	*progs[] = { "swm-wl: ", "swm-vmm: ", NULL };
	int			 i;

	for (i = 0; progs[i] != NULL; i++)
		if (strncmp(hit, progs[i], strlen(progs[i])) == 0)
			return (progs[i]);
	return (NULL);
}

static int
prefixed(const char *s, const char *pfx)
{
	return (strncmp(s, pfx, strlen(pfx)) == 0);
}

/* 1, said, when re takes line, a forge of another writer's. */
static int
forged(const char *re, const char *line)
{
	if (!e2e_match(re, line))
		return (0);
	printf("    forged: /%s/ on '%s'\n", re, line);
	return (1);
}

/*
 * Every pattern test_vm_switch reads the log with: a line it must match,
 * taken from what the code prints, and a near miss it must not.  Each is
 * also anchored to its writer (RE_DOM0, RE_VMM or RE_GUEST): a guest's
 * copy of a dom0 line, or a dom0 copy of a guest's, must miss.
 */
static void
test_patterns(void)
{
	const struct vmsw_re	*r;
	const char		*prog;
	char			 re[512], frame[SERIAL_PREFIX_MAX], f[1024];
	size_t			 fl;
	int			 bad = 0, anch = 0, n = 0;

	(void)snprintf(frame, sizeof(frame), SERIAL_PREFIX_FMT, 7);
	fl = strlen(frame);
	tally_check(strcmp(frame, "vmm 7| ") == 0,
	    "patterns: the table's guest frame is the VMM's, of pid 7");
	for (r = vmsw_res; r->re != NULL; r++, n++) {
		if (vmsw_fill(re, sizeof(re), r->re, r->arg) != 0 ||
		    strstr(re, "%s") != NULL) {
			printf("    unfilled: /%s/\n", r->re);
			bad++;
			continue;
		}
		if (!e2e_match(re, r->hit)) {
			printf("    no match: /%s/ on '%s'\n", re, r->hit);
			bad++;
		}
		if (e2e_match(re, r->miss)) {
			printf("    matched: /%s/ on '%s'\n", re, r->miss);
			bad++;
		}
		/*
		 * The writer, from the anchor: a dom0 line copied by a
		 * guest, or one with a guest's frame after its progname,
		 * misses; a guest line without its frame misses.
		 */
		prog = dom0_progname(r->hit);
		if (prefixed(r->re, RE_DOM0) || prefixed(r->re, RE_VMM)) {
			(void)snprintf(f, sizeof(f), "%s%s", frame, r->hit);
			anch += forged(re, f);
			if (prog != NULL) {
				(void)snprintf(f, sizeof(f), "%s%s%s", prog,
				    frame, r->hit + strlen(prog));
				anch += forged(re, f);
			}
		} else if (prefixed(r->re, RE_GUEST)) {
			if (strncmp(r->hit, frame, fl) == 0)
				anch += forged(re, r->hit + fl);
		} else if (strcmp(r->re, RE_CMD_DNS) != 0 &&
		    strcmp(r->re, RE_CMD_NTP) != 0 &&
		    (prog != NULL || e2e_match(RE_GUEST, r->hit))) {
			/*
			 * Not RE_CMD_DNS or RE_CMD_NTP, matched within a line
			 * RE_CMD_TRUNK found: a dom0 or guest line left
			 * unanchored.
			 */
			printf("    unanchored: /%s/ on '%s'\n", r->re,
			    r->hit);
			anch++;
		}
	}
	tally_check(bad == 0 && n > 0,
	    "patterns: each of %d matches its line, and not its near miss", n);
	tally_check(anch == 0, "patterns: each is anchored to its writer; a "
	    "guest's copy of a dom0 line, and a dom0 copy of a guest's, miss");
}

/* A shell that stays (no exec) with argv the test can read. */
static pid_t
argv_child(int *pfd, int *hold)
{
	static char		*argv[] = {
		(char *)"/bin/sh", (char *)"-c", (char *)"read x", (char *)"sh",
		(char *)"-n", (char *)"7", (char *)"-L", (char *)"9", NULL
	};
	struct e2e_child	 c;
	int			 p[2];
	pid_t			 pid;

	if (pipe2(p, O_CLOEXEC) != 0)
		return (-1);
	memset(&c, 0, sizeof(c));
	c.argv = argv;
	c.netns = -1;
	c.out = -1;
	c.in = p[0];
	pid = e2e_spawn(&c, pfd);
	(void)close(p[0]);
	/* Its stdin's other end, held until the test ends the child. */
	*hold = p[1];
	return (pid);
}

static void
test_proc(void)
{
	static pid_t	 many[4096];
	char		 buf[256];
	uid_t		 u[4];
	gid_t		 g[4];
	uint64_t	 caps[5];
	unsigned long	 ino[8];
	pid_t		 pids[64], pid, zpid;
	struct stat	 st, st2;
	int		 sv[2], dupfd, n, fd, pfd, i, ok, st2i, hold = -1;

	tally_check(e2e_ppid(getpid()) == getppid() &&
	    e2e_comm(getpid(), buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "test_e2elib") == 0 && !e2e_exited(getpid()) &&
	    e2e_start(getpid()) > 0,
	    "proc: this process's parent, comm, state and start");

	pid = argv_child(&pfd, &hold);
	/* Wait for the shell's own argv, not the fork's. */
	for (i = 0; i < 100 && !e2e_arghas(pid, "-L"); i++)
		e2e_sleep(10);
	ok = e2e_argafter(pid, "-n", buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "7") == 0 && e2e_arghas(pid, "-L") &&
	    !e2e_arghas(pid, "-") && !e2e_arghas(pid, "L") &&
	    e2e_argafter(pid, "-x", buf, sizeof(buf)) == -1;
	tally_check(ok, "proc: argv read by whole elements: after -n, 7; "
	    "-L there; - and L not");
	tally_check(e2e_start(pid) >= e2e_start(getpid()) &&
	    e2e_ppid(pid) == getpid(),
	    "proc: a child's start is not before its parent's");
	n = e2e_children(getpid(), pids, 64);
	ok = 0;
	for (i = 0; i < n; i++)
		if (pids[i] == pid)
			ok = 1;
	tally_check(ok, "proc: a child is among this process's children");

	/* The trust: each of the role's four facts, and the pidfd. */
	fd = e2e_pid_trust(pid, getpid(), "sh", geteuid(),
	    e2e_start(getpid()) - 1);
	ok = fd != -1;
	if (fd != -1)
		(void)close(fd);
	ok = ok && e2e_pid_trust(pid, getpid(), "sleep", geteuid(), 0) == -1 &&
	    e2e_pid_trust(pid, getppid(), "sh", geteuid(), 0) == -1 &&
	    e2e_pid_trust(pid, getpid(), "sh", geteuid() + 1, 0) == -1 &&
	    e2e_pid_trust(pid, getpid(), "sh", geteuid(),
	    e2e_start(pid)) == -1;
	tally_check(ok, "trust: the role's parent, comm, uid and start, or "
	    "no pidfd");
	(void)e2e_stop(pid, pfd, 2000);
	(void)close(pfd);
	(void)close(hold);
	tally_check(e2e_exited(pid) && e2e_ppid(pid) == -1 &&
	    e2e_start(pid) == 0,
	    "proc: a child stopped and reaped reads as gone");

	/* A zombie is exited, though /proc still has it. */
	if ((zpid = fork()) == 0)
		_exit(0);
	for (i = 0; i < 200 && !e2e_exited(zpid); i++)
		e2e_sleep(10);
	tally_check(e2e_exited(zpid) && e2e_ppid(zpid) == getpid(),
	    "proc: a zombie is exited");
	(void)waitpid(zpid, NULL, 0);

	tally_check(e2e_ids(getpid(), u, g) == 0 && u[0] == getuid() &&
	    u[1] == geteuid() && g[0] == getgid() && g[1] == getegid() &&
	    e2e_caps(getpid(), caps) == 0 && caps[3] != 0,
	    "proc: this process's ids and its five cap sets");

	(void)socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
	(void)fstat(sv[0], &st);
	(void)fstat(sv[1], &st2);
	dupfd = fcntl(sv[0], F_DUPFD_CLOEXEC, 0);
	n = e2e_sockets(getpid(), ino, 8);
	ok = 0;
	for (i = 0; i + 1 < n; i++)
		if (ino[i] == st.st_ino && ino[i + 1] == st.st_ino)
			ok = 1;
	tally_check(e2e_fdino(getpid(), sv[0]) == st.st_ino && ok,
	    "proc: an fd's socket inode; a dup counted twice");
	tally_check(e2e_unix_peer(st.st_ino) == st2.st_ino &&
	    e2e_unix_peer(st2.st_ino) == st.st_ino && e2e_unix_peer(1) == 0,
	    "sock_diag: a unix socket's peer, each way; none for no socket");
	(void)close(dupfd);
	(void)close(sv[0]);
	(void)close(sv[1]);

	/*
	 * A table it may not read fails the walk: never a smaller set.  In a
	 * PID namespace of its own PID 1 is the test's, every table read.
	 */
	if (geteuid() != 0 && stat("/proc/1", &st) == 0 &&
	    st.st_uid == geteuid())
		tally_skip_note(1, "proc: PID 1 is ours: no table refused");
	else {
		if ((pid = fork()) == 0) {
			pid_t	h[64];

			if (geteuid() == 0 &&
			    e2e_drop(NOBODY, NOBODY, 0) != 0)
				_exit(2);
			_exit(e2e_holders(1, h, 64) == -1 &&
			    errno == EACCES ? 0 : 1);
		}
		(void)waitpid(pid, &st2i, 0);
		tally_check(WIFEXITED(st2i) && WEXITSTATUS(st2i) == 0,
		    "proc: holders over a table refused is -1, EACCES");
	}

	n = e2e_uid_procs(geteuid(), many, 4096);
	ok = 0;
	for (i = 0; i < n; i++)
		if (many[i] == getpid())
			ok = 1;
	tally_check(n > 0 && ok, "proc: this process among its uid's");
}

static void
test_spawn(void)
{
	char			 path[512], out[512], leak[128];
	char			*argv[4];
	static char		*envp[] = { (char *)"A=1", NULL };
	struct e2e_child	 c;
	pid_t			 pid, g;
	int			 fd, lfd, st, p[2], pfd;
	ssize_t			 n;

	memset(&c, 0, sizeof(c));
	c.netns = -1;
	c.in = -1;
	c.out = -1;
	argv[0] = (char *)"/nonexistent/x";
	argv[1] = NULL;
	c.argv = argv;
	errno = 0;
	tally_check(e2e_spawn(&c, NULL) == -1 && errno == ENOENT,
	    "spawn: an exec that fails is -1, the child's errno");

	/* An fd with no CLOEXEC is still closed in the child. */
	lfd = open("/dev/null", O_RDONLY);
	(void)snprintf(path, sizeof(path), "%s/out", tmp);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	(void)snprintf(leak, sizeof(leak), "echo \"$A:${HOME-unset}\";"
	    " test -e /proc/self/fd/%d && echo leak || echo none", lfd);
	argv[0] = (char *)"/bin/sh";
	argv[1] = (char *)"-c";
	argv[2] = leak;
	argv[3] = NULL;
	c.envp = envp;
	c.out = fd;
	pid = e2e_spawn(&c, &pfd);
	st = e2e_pidfd_wait(pfd, 5000);
	(void)waitpid(pid, NULL, 0);
	(void)close(pfd);
	(void)close(fd);
	(void)close(lfd);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	n = read(fd, out, sizeof(out) - 1);
	out[n > 0 ? n : 0] = '\0';
	(void)close(fd);
	(void)unlink(path);
	tally_check(st == 0 && strcmp(out, "1:unset\nnone\n") == 0,
	    "spawn: its envp alone, its output to the file, no fd leaked");
	if (st != 0 || strcmp(out, "1:unset\nnone\n") != 0)
		tally_detail("got '%s'", out);

	/*
	 * The parent's death: a middle process spawns a sleep and exits;
	 * the sleep's PDEATHSIG ends it.  This process the subreaper, so
	 * the sleep comes back to it.
	 */
	(void)prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
	(void)pipe2(p, O_CLOEXEC);
	if ((pid = fork()) == 0) {
		argv[0] = (char *)"/bin/sh";
		argv[1] = (char *)"-c";
		argv[2] = (char *)"exec sleep 30";
		argv[3] = NULL;
		c.envp = NULL;
		c.out = -1;
		g = e2e_spawn(&c, NULL);
		(void)!write(p[1], &g, sizeof(g));
		_exit(0);
	}
	(void)close(p[1]);
	g = -1;
	(void)!read(p[0], &g, sizeof(g));
	(void)close(p[0]);
	(void)waitpid(pid, NULL, 0);
	st = -1;
	if (g > 0) {
		long long	until = e2e_ms() + 5000;

		while (waitpid(g, &st, WNOHANG) == 0 && e2e_ms() < until)
			e2e_sleep(20);
	}
	tally_check(g > 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM,
	    "spawn: its parent gone, the child is TERMed");
	(void)prctl(PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0);
}

/* The supervisor's probes: a run that leaves a grandchild and crashes. */
static int
crash_run(void *arg)
{
	const char	*dir = arg;
	char		 path[600], body[800];
	pid_t		 x, y, kids[4];
	int		 p[2], fd, i;

	(void)snprintf(body, sizeof(body), "trap 'echo termed > %s.termed; "
	    "exit 0' TERM; while :; do sleep 1; done", dir);
	e2e_state("dir %s", dir);
	(void)mkdir(dir, 0700);
	if (pipe2(p, O_CLOEXEC) != 0)
		return (1);
	/*
	 * A grandchild, stopped, its parent gone: only a sweep ends it, and
	 * only CONT then TERM runs its trap -- a KILL alone leaves no file.
	 */
	if ((x = fork()) == 0) {
		if ((y = fork()) == 0) {
			(void)execl("/bin/sh", "sh", "-c", body, (char *)NULL);
			_exit(1);
		}
		(void)!write(p[1], &y, sizeof(y));
		_exit(0);
	}
	(void)close(p[1]);
	y = -1;
	(void)!read(p[0], &y, sizeof(y));
	(void)close(p[0]);
	(void)waitpid(x, NULL, 0);
	/* Its trap set: its first sleep runs. */
	for (i = 0; i < 500 && e2e_children(y, kids, 4) <= 0; i++)
		e2e_sleep(10);
	if (y > 0)
		(void)kill(y, SIGSTOP);
	(void)snprintf(path, sizeof(path), "%s.pid", dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) != -1) {
		(void)dprintf(fd, "%d\n", (int)y);
		(void)close(fd);
	}
	(void)raise(SIGKILL);
	return (0);
}

static int
left_run(void *arg)
{
	e2e_state("cgroup /proc");
	return (0);
}

/* A run that ignores TERM and never ends: the deadline's. */
static int
hang_run(void *arg)
{
	(void)signal(SIGTERM, SIG_IGN);
	for (;;)
		(void)pause();
	/* NOTREACHED */
	return (0);
}

static int
say_run(void *arg)
{
	printf("hello from the run\n");
	return (0);
}

/* The pid crash_run left in dir.pid, the file then gone; or -1. */
static pid_t
pid_in(const char *dir)
{
	char	path[600], buf[32];
	ssize_t	n;
	int	fd;

	(void)snprintf(path, sizeof(path), "%s.pid", dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	(void)unlink(path);
	buf[n > 0 ? n : 0] = '\0';
	return ((pid_t)strtol(buf, NULL, 10));
}

struct sup {
	const char	*lock, *state, *out;
	int		 deadline;
	int		(*fn)(void *);
	void		*arg;
};

/* The supervisor in a child, its stdout into out: its exit status. */
static int
supervised(struct sup *s, char *out, size_t len)
{
	pid_t	pid;
	int	p[2], st;
	ssize_t	r;
	size_t	got = 0;

	fflush(stdout);
	if (pipe2(p, O_CLOEXEC) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)dup2(p[1], 1);
		st = e2e_supervise(s->lock, s->state, "a test", s->out, s->fn,
		    s->arg, 2000, s->deadline);
		fflush(stdout);
		_exit(st);
	}
	(void)close(p[1]);
	while (got + 1 < len && (r = read(p[0], out + got,
	    len - 1 - got)) > 0)
		got += (size_t)r;
	out[got] = '\0';
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* The deadline, the kept output, and a sweep alone. */
static void
test_supervise2(const char *lock, const char *state, const char *dir)
{
	char		 out[4096], path[600], kept[4096];
	struct sup	 s;
	struct stat	 sb;
	long long	 t;
	pid_t		 pid;
	int		 rv, fd, p[2], st;
	ssize_t		 n;

	memset(&s, 0, sizeof(s));
	s.lock = lock;
	s.state = state;
	s.deadline = 2;
	s.fn = hang_run;
	t = e2e_ms();
	rv = supervised(&s, out, sizeof(out));
	t = e2e_ms() - t;
	if (!tally_check(rv == 1 && strstr(out, "passed its 2 s deadline") !=
	    NULL && strstr(out, "ended on signal 9") != NULL && t < 10000,
	    "supervise: past its deadline a run that ignores TERM is KILLed"))
		tally_detail("%lld ms: %s", t, out);

	(void)snprintf(path, sizeof(path), "%s.out", dir);
	s.deadline = 60;
	s.fn = say_run;
	s.out = path;
	rv = supervised(&s, out, sizeof(out));
	kept[0] = '\0';
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) != -1) {
		n = read(fd, kept, sizeof(kept) - 1);
		kept[n > 0 ? n : 0] = '\0';
		(void)close(fd);
	}
	(void)unlink(path);
	if (!tally_check(rv == 0 && strstr(kept, "hello from the run") !=
	    NULL && strstr(kept, "sweep: clean") != NULL &&
	    strstr(out, "hello from the run") != NULL,
	    "supervise: what the run and the sweep said, kept in its file too"))
		tally_detail("%s", kept);

	/* A state left by a run, swept alone. */
	(void)mkdir(dir, 0700);
	if ((fd = open(state, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) != -1) {
		(void)dprintf(fd, "dir %s\n", dir);
		(void)close(fd);
	}
	(void)pipe2(p, O_CLOEXEC);
	fflush(stdout);
	if ((pid = fork()) == 0) {
		(void)dup2(p[1], 1);
		_exit(e2e_sweep(lock, state));
	}
	(void)close(p[1]);
	n = read(p[0], out, sizeof(out) - 1);
	out[n > 0 ? n : 0] = '\0';
	(void)close(p[0]);
	(void)waitpid(pid, &st, 0);
	if (!tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
	    stat(dir, &sb) == -1 && stat(state, &sb) == -1 &&
	    strstr(out, "sweep: clean") != NULL,
	    "sweep: a state left, swept alone, then gone"))
		tally_detail("%s", out);
	(void)unlink(lock);
}

static void
test_supervise(void)
{
	char		 lock[512], state[512], dir[512], out[4096];
	char		 termed[600];
	struct sup	 s;
	struct stat	 sb;
	pid_t		 orphan;
	int		 lfd, rv;

	(void)snprintf(lock, sizeof(lock), "%s/lock", tmp);
	(void)snprintf(state, sizeof(state), "%s/state", tmp);
	(void)snprintf(dir, sizeof(dir), "%s/made", tmp);
	memset(&s, 0, sizeof(s));
	s.lock = lock;
	s.state = state;
	s.deadline = 60;
	s.fn = crash_run;
	s.arg = dir;
	rv = supervised(&s, out, sizeof(out));
	orphan = pid_in(dir);
	(void)snprintf(termed, sizeof(termed), "%s.termed", dir);
	if (!tally_check(rv == 1 && strstr(out, "sweep: clean") != NULL &&
	    strstr(out, "ended on signal 9") != NULL &&
	    stat(dir, &sb) == -1 && stat(state, &sb) == -1 &&
	    orphan > 0 && e2e_exited(orphan) && stat(termed, &sb) == 0,
	    "supervise: a run that crashed: its stopped orphan CONTed and "
	    "TERMed, what it made swept, the state gone, the crash its "
	    "status")) {
		tally_detail("%s", out);
		if (orphan > 0 && !e2e_exited(orphan))
			(void)kill(orphan, SIGKILL);
	}
	(void)unlink(termed);

	s.fn = left_run;
	rv = supervised(&s, out, sizeof(out));
	if (!tally_check(rv == 1 && strstr(out, "sweep: LEFT cgroup /proc") !=
	    NULL && stat(state, &sb) == 0,
	    "supervise: what the sweep cannot remove is LEFT, the run failed, "
	    "the state kept"))
		tally_detail("%s", out);

	rv = supervised(&s, out, sizeof(out));
	if (!tally_check(rv == 1 && strstr(out, "is a run not swept") != NULL,
	    "supervise: a state file there at the start is refused"))
		tally_detail("%s", out);
	(void)unlink(state);

	lfd = open(lock, O_RDWR | O_CLOEXEC);
	(void)flock(lfd, LOCK_EX);
	rv = supervised(&s, out, sizeof(out));
	(void)close(lfd);
	if (!tally_check(rv == 1 && strstr(out, "another run holds") != NULL,
	    "supervise: one run at a time: a lock held is refused"))
		tally_detail("%s", out);
	(void)unlink(lock);
	(void)unlink(state);
	test_supervise2(lock, state, dir);
}

/* A MAC from its link over rtnetlink. */
static int
mac_of(const char *name, uint8_t mac[6])
{
	struct nl_link	l;

	if (nl_link_get(name, 0, &l) != 0)
		return (-1);
	memcpy(mac, l.own, 6);
	return (0);
}

/*
 * RTNLGRP_LINK heard from before a veth is made: no message for its
 * index carries another MAC than the one it was made with.
 */
static int
link_watch(void)
{
	struct sockaddr_nl	sa;
	int			fd;

	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_LINK;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

static int
link_heard(int fd, int index, const uint8_t mac[6], int *other)
{
	static uint8_t		 buf[65536];
	struct nlmsghdr		*h;
	struct ifinfomsg	*ifi;
	struct rtattr		*a;
	ssize_t			 n;
	int			 len, alen, seen = 0;

	while ((n = recv(fd, buf, sizeof(buf), 0)) > 0) {
		len = (int)n;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type != RTM_NEWLINK)
				continue;
			ifi = NLMSG_DATA(h);
			if (ifi->ifi_index != index)
				continue;
			seen++;
			alen = (int)(h->nlmsg_len -
			    NLMSG_LENGTH(sizeof(*ifi)));
			for (a = IFLA_RTA(ifi); RTA_OK(a, alen);
			    a = RTA_NEXT(a, alen))
				if (a->rta_type == IFLA_ADDRESS &&
				    RTA_PAYLOAD(a) == 6 &&
				    memcmp(RTA_DATA(a), mac, 6) != 0)
					(*other)++;
		}
	}
	return (seen);
}

static const uint8_t	root_mac[6] = { 0x52, 0x54, 0x00, 0x3a, 0x00, 0x77 };
static char		*sleeper[] = {
	(char *)"/bin/sh", (char *)"-c", (char *)"exec sleep 30", NULL
};

/* A socket's holders: this process, then a fork, then this again. */
static void
root_holders(void)
{
	struct stat	st;
	pid_t		pid, hp[2];
	int		p[2], rv, i;

	(void)socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, p);
	(void)fstat(p[0], &st);
	hp[0] = getpid();
	rv = e2e_held_by(st.st_ino, hp, 1);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		(void)pause();
		_exit(0);
	}
	hp[1] = pid;
	for (i = 0; i < 100 && !e2e_held_by(st.st_ino, hp, 2); i++)
		e2e_sleep(10);
	rv = rv && e2e_held_by(st.st_ino, hp, 2) &&
	    !e2e_held_by(st.st_ino, hp, 1);
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, NULL, 0);
	tally_check(rv && e2e_held_by(st.st_ino, hp, 1),
	    "proc: a socket's holders, a fork among them, and gone");
	(void)close(p[0]);
	(void)close(p[1]);
}

/* The drop, and the caps kept across an exec. */
static void
root_drop(void)
{
	static char		*capsh[] = {
		(char *)"/bin/sh", (char *)"-c",
		(char *)"grep ^CapEff /proc/self/status", NULL
	};
	const uint64_t		 keep = 1ULL << CAP_NET_RAW |
	    1ULL << CAP_NET_BIND_SERVICE;
	struct e2e_child	 c;
	char			 path[512], out[256], want[64];
	uint64_t		 caps[5];
	pid_t			 pid;
	int			 fd, st;
	ssize_t			 n;

	if ((pid = fork()) == 0)
		_exit(e2e_drop(NOBODY, NOBODY, 0) == 0 &&
		    getgroups(0, NULL) == 0 && e2e_ids_are(getpid(), NOBODY) &&
		    e2e_caps(getpid(), caps) == 0 && caps[1] == 0 &&
		    caps[2] == 0 && caps[4] == 0 ? 0 : 1);
	(void)waitpid(pid, &st, 0);
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "drop: no groups, all eight ids nobody's, no caps");
	memset(&c, 0, sizeof(c));
	c.netns = -1;
	c.in = -1;
	c.drop = 1;
	c.uid = NOBODY;
	c.gid = NOBODY;
	c.keep = keep;
	c.argv = capsh;
	(void)snprintf(path, sizeof(path), "%s/caps", tmp);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	c.out = fd;
	pid = e2e_spawn(&c, NULL);
	(void)waitpid(pid, NULL, 0);
	n = pread(fd, out, sizeof(out) - 1, 0);
	out[n > 0 ? n : 0] = '\0';
	(void)close(fd);
	(void)unlink(path);
	(void)snprintf(want, sizeof(want), "CapEff:\t%016llx\n",
	    (unsigned long long)keep);
	tally_check(pid > 0 && strcmp(out, want) == 0,
	    "drop: NET_RAW and NET_BIND_SERVICE kept across the exec, alone");
}

/* The dumpable probe and its control. */
static void
root_dumpable(void)
{
	pid_t	t;
	int	p[2], i, rv, pfd;
	char	b;

	tally_check(e2e_peer_reads(NOBODY, NOBODY) == 1,
	    "dumpable: the control: a sleep exec'd under nobody is read by "
	    "another of nobody's");
	(void)pipe2(p, O_CLOEXEC);
	if ((t = fork()) == 0) {
		(void)close(p[1]);
		if (e2e_drop(NOBODY, NOBODY, 0) != 0 ||
		    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
			_exit(1);
		(void)!read(p[0], &b, 1);
		_exit(0);
	}
	(void)close(p[0]);
	for (i = 0; i < 200 && !e2e_ids_are(t, NOBODY); i++)
		e2e_sleep(10);
	e2e_sleep(50);
	rv = e2e_uid_reads(t, NOBODY, NOBODY);
	pfd = e2e_pidfd(t);
	tally_check(rv == 0 && e2e_pidfd_wait(pfd, 0) == -1,
	    "dumpable: a process not dumpable refuses its own uid, EACCES, "
	    "while it lives");
	(void)close(p[1]);
	(void)waitpid(t, NULL, 0);
	(void)close(pfd);
	tally_check(e2e_uid_reads(t, NOBODY, NOBODY) == -1,
	    "dumpable: a pid gone reads -1, not as refused");
}

/* A dropped child's parent dies: the PDEATHSIG set after the drop. */
static void
root_pdeath(void)
{
	struct e2e_child	c;
	long long		until;
	pid_t			pid, g = -1;
	int			p[2], st = -1;

	memset(&c, 0, sizeof(c));
	c.netns = -1;
	c.in = -1;
	c.out = -1;
	c.drop = 1;
	c.uid = NOBODY;
	c.gid = NOBODY;
	c.argv = sleeper;
	(void)prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
	(void)pipe2(p, O_CLOEXEC);
	if ((pid = fork()) == 0) {
		g = e2e_spawn(&c, NULL);
		(void)!write(p[1], &g, sizeof(g));
		_exit(0);
	}
	(void)close(p[1]);
	(void)!read(p[0], &g, sizeof(g));
	(void)close(p[0]);
	(void)waitpid(pid, NULL, 0);
	until = e2e_ms() + 5000;
	while (g > 0 && waitpid(g, &st, WNOHANG) == 0 && e2e_ms() < until)
		e2e_sleep(20);
	tally_check(g > 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM,
	    "spawn: a dropped child is TERMed when its parent goes");
	(void)prctl(PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0);
}

/* A TCP listener on addr:port in the netns entered, or -1. */
static int
listen_on(uint32_t addr, uint16_t port)
{
	struct sockaddr_in	sin;
	int			fd;

	if ((fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(addr);
	if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(fd, 1) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* Netns: a veth made with its MAC in the one message, and its peer. */
static void
root_veth(int ns, int ns2)
{
	uint8_t	got[6];
	int	wfd, rv, idx, heard, other = 0;

	(void)e2e_ns_enter(ns);
	wfd = link_watch();
	rv = e2e_veth("e2ea", root_mac, "e2eb", ns2);
	idx = (int)if_nametoindex("e2ea");
	e2e_sleep(100);
	heard = link_heard(wfd, idx, root_mac, &other);
	(void)close(wfd);
	tally_check(rv == 0 && mac_of("e2ea", got) == 0 &&
	    memcmp(got, root_mac, 6) == 0 && heard > 0 && other == 0,
	    "veth: its MAC in the create: no message for it says another");
	tally_check(e2e_link_exists("e2ea") && !e2e_link_exists("e2eb"),
	    "veth: the peer in the other netns");
	(void)e2e_ns_enter(ns2);
	tally_check(e2e_link_exists("e2eb") &&
	    e2e_addr_add("e2eb", 0x0a090001, 24) == 0 &&
	    e2e_link_set("e2eb", 1) == 0 && e2e_link_set("lo", 1) == 0 &&
	    e2e_offload_off("e2eb") == 0,
	    "link: an address, up, and tx, TSO and GSO off, read back");
	(void)e2e_ns_enter(ns);
	(void)e2e_addr_up("e2ea", 0x0a090032, 24);
	(void)e2e_link_set("lo", 1);
}

/* Neighbours, routes and connects over the veth. */
static void
root_paths(int ns, int ns2)
{
	int	i, rv, fd, fwd, wit;

	/* From ns2: ARP learns ns's end. */
	(void)e2e_ns_enter(ns2);
	(void)e2e_neigh_del("e2eb", 0x0a090032);
	(void)e2e_udp_send(0x0a090032, 9, 0);
	for (i = 0; i < 30 &&
	    !e2e_neigh_reachable("e2eb", 0x0a090032, root_mac); i++)
		e2e_sleep(100);
	rv = e2e_neigh_reachable("e2eb", 0x0a090032, root_mac);
	tally_check(rv && e2e_neigh_del("e2eb", 0x0a090032) == 0 &&
	    !e2e_neigh_reachable("e2eb", 0x0a090032, root_mac) &&
	    e2e_neigh_del("e2eb", 0x0a090032) == 0,
	    "neigh: REACHABLE with the MAC; dropped; dropped again is no "
	    "error");
	/*
	 * R: nothing listens; T: a route into a void; C: a listener.  The
	 * void is ns2 not forwarding: a new netns takes ip_forward from the
	 * host, and one that forwards answers net unreachable instead.
	 */
	(void)e2e_ns_enter(ns);
	tally_check(e2e_route(0xc6336400, 0xffffff00, 0x0a090001, 1) == 0,
	    "route: added through a gateway");
	(void)e2e_ns_enter(ns2);
	fwd = net_ip_forward(0);
	fd = listen_on(0x0a090001, 7);
	wit = e2e_syn_open("e2eb");
	(void)e2e_ns_enter(ns);
	tally_check(fwd == 0, "ns2: ip_forward off");
	rv = fd != -1 && e2e_connect(0x0a090001, 9, 2000) == 'R' &&
	    e2e_connect(0x0a090001, 7, 2000) == 'C';
	tally_check(rv && e2e_connect(0xc6336401, 9, 500) == 'T',
	    "connect: refused, connected, and timed out apart");
	(void)e2e_ns_enter(ns);
	(void)e2e_connect(0x0a090001, 9, 2000);
	tally_check(wit != -1 && e2e_syn_count(wit, 0, 0x0a090001, 9) >= 1 &&
	    e2e_syn_count(wit, 0x0a090032, 0x0a090001, 9) == 0,
	    "witness: the SYNs a link carried, from any source, counted "
	    "once, drained");
	if (wit != -1)
		(void)close(wit);
	if (fd != -1)
		(void)close(fd);
	tally_check(e2e_route(0xc6336400, 0xffffff00, 0x0a090001, 0) == 0,
	    "route: deleted");
}

/* A child in a netns: its ns link the netns given. */
static void
root_netns_child(int ns2)
{
	struct e2e_child	c;
	struct stat		st, cs;
	char			nsl[64];
	pid_t			pid;
	int			pfd, rv;

	memset(&c, 0, sizeof(c));
	c.netns = ns2;
	c.in = -1;
	c.out = -1;
	c.argv = sleeper;
	pid = e2e_spawn(&c, &pfd);
	(void)snprintf(nsl, sizeof(nsl), "/proc/%d/ns/net", (int)pid);
	rv = fstat(ns2, &st) == 0 && stat(nsl, &cs) == 0 &&
	    cs.st_ino == st.st_ino;
	(void)e2e_stop(pid, pfd, 2000);
	(void)close(pfd);
	tally_check(pid > 0 && rv, "spawn: a child in the netns given");
}

/* The device-mapper device a thaw row holds, suspended. */
static char	thaw_dm[64];

/*
 * A write to the suspended device, in D state until it is resumed;
 * then deaf to TERM, so only the KILL ends it.
 */
static int
thaw_run(void *arg)
{
	char	path[128];
	void	*b;
	int	fd;

	e2e_state_rig(arg);
	(void)signal(SIGTERM, SIG_IGN);
	(void)snprintf(path, sizeof(path), "/dev/mapper/%s", thaw_dm);
	if ((fd = open(path, O_WRONLY | O_DIRECT | O_CLOEXEC)) == -1 ||
	    posix_memalign(&b, 4096, 4096) != 0)
		return (2);
	memset(b, 'x', 4096);
	(void)!pwrite(fd, b, 4096, 0);
	for (;;)
		(void)pause();
	/* NOTREACHED */
	return (3);
}

/* A shell line run, its output away: its exit status. */
static int
sh(const char *fmt, ...)
{
	char	cmd[1200];
	va_list	ap;
	int	st;

	va_start(ap, fmt);
	(void)vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	st = system(cmd);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/*
 * A run in D state on a device-mapper device it suspended: past the
 * deadline the supervisor resumes it before the KILL, then removes it
 * and the loop under it.  Without the thaw the KILL never lands; the
 * guard resumes it at 30 s so the row fails rather than hangs.
 */
static void
root_thaw(void)
{
	struct sup	 s;
	char		 dir[300], img[400], lock[400], state[400], out[8192];
	char		 loopdev[64];
	FILE		*f;
	long long	 t;
	pid_t		 guard;
	int		 rv, fd, gone;

	(void)snprintf(dir, sizeof(dir), "%s/thaw", tmp);
	(void)snprintf(img, sizeof(img), "%s/img", dir);
	(void)snprintf(lock, sizeof(lock), "%s/thaw.lock", tmp);
	(void)snprintf(state, sizeof(state), "%s/thaw.state", tmp);
	(void)snprintf(thaw_dm, sizeof(thaw_dm), "e2e-thaw-%d", (int)getpid());
	loopdev[0] = '\0';
	if (mkdir(dir, 0700) != 0 || (fd = open(img, O_CREAT | O_RDWR |
	    O_CLOEXEC, 0600)) == -1 || ftruncate(fd, 4 << 20) != 0 ||
	    close(fd) != 0 || (f = popen((snprintf(out, sizeof(out),
	    "losetup -f --show %s", img), out), "r")) == NULL) {
		tally_fail("thaw: the rig");
		return;
	}
	if (fgets(loopdev, sizeof(loopdev), f) != NULL)
		loopdev[strcspn(loopdev, "\n")] = '\0';
	(void)pclose(f);
	if (loopdev[0] == '\0' || sh("echo '0 8192 linear %s 0' | dmsetup "
	    "create %s", loopdev, thaw_dm) != 0 ||
	    sh("dmsetup suspend %s", thaw_dm) != 0) {
		tally_fail("thaw: the rig's device-mapper device");
		goto out;
	}
	fflush(stdout);
	if ((guard = fork()) == 0) {
		(void)sleep(30);
		_exit(sh("dmsetup resume %s", thaw_dm));
	}
	memset(&s, 0, sizeof(s));
	s.lock = lock;
	s.state = state;
	s.deadline = 2;
	s.fn = thaw_run;
	s.arg = dir;
	t = e2e_ms();
	rv = supervised(&s, out, sizeof(out));
	t = e2e_ms() - t;
	(void)kill(guard, SIGKILL);
	(void)waitpid(guard, NULL, 0);
	gone = access((snprintf(img, sizeof(img), "/dev/mapper/%s", thaw_dm),
	    img), F_OK) != 0;
	if (!tally_check(rv == 1 && t < 25000 && gone &&
	    strstr(out, "passed its 2 s deadline") != NULL &&
	    strstr(out, "sweep: clean") != NULL && strstr(out, "LEFT") == NULL,
	    "supervise: a run held in D state by a suspended device-mapper "
	    "device: resumed, KILLed, the device and its loop swept"))
		tally_detail("rv %d, %lld ms, device gone %d: %s", rv, t, gone,
		    out);
out:
	(void)sh("dmsetup resume %s 2>/dev/null; dmsetup remove %s "
	    "2>/dev/null", thaw_dm, thaw_dm);
	if (loopdev[0] != '\0')
		(void)sh("losetup -d %s 2>/dev/null", loopdev);
	(void)snprintf(img, sizeof(img), "%s/img", dir);
	(void)unlink(img);
	(void)rmdir(dir);
}

static void
test_root(void)
{
	int	base, ns, ns2, rv;
	char	priv[300];

	root_holders();
	root_drop();
	root_dumpable();
	root_pdeath();
	root_thaw();
	(void)snprintf(priv, sizeof(priv), "%s/priv", tmp);
	rv = e2e_private_dir(priv) == 0 && e2e_private_dir(priv) == 0;
	(void)chmod(priv, 0755);
	tally_check(rv && e2e_private_dir(priv) == -1 && errno == EPERM,
	    "private dir: made root's 0700, taken again; 0755 refused");
	(void)rmdir(priv);
	base = e2e_ns_base();
	ns = e2e_ns_new();
	ns2 = e2e_ns_new();
	tally_check(base != -1 && ns != -1 && ns2 != -1 && ns != ns2,
	    "netns: two new, this one kept");
	root_veth(ns, ns2);
	root_paths(ns, ns2);
	(void)e2e_ns_enter(base);
	root_netns_child(ns2);
	(void)e2e_ns_enter(ns);
	tally_check(e2e_link_del("e2ea") == 0 && !e2e_link_exists("e2ea"),
	    "link: deleted");
	(void)e2e_ns_enter(base);
	(void)close(ns);
	(void)close(ns2);
}


int
main(int argc, char *argv[])
{
	ssize_t	n;

	if (argc == 3 && strcmp(argv[1], "--probe") == 0)
		return (probe_suite(atoi(argv[2])));
	if ((n = readlink("/proc/self/exe", self, sizeof(self) - 1)) <= 0)
		return (1);
	self[n] = '\0';
	(void)snprintf(tmp, sizeof(tmp), "/tmp/e2elib.XXXXXX");
	if (mkdtemp(tmp) == NULL)
		return (1);
	tally_plan(10 + 5 + 8 + 3 + 12 + 3 + 7 + ROOT_ROWS);
	printf("=== e2e library tests ===\n");
	test_tally();
	test_tty();
	test_log();
	test_patterns();
	test_proc();
	test_spawn();
	test_supervise();
	if (geteuid() == 0)
		test_root();
	else
		tally_skip_note(ROOT_ROWS, "not root: the drop, dumpable, "
		    "netns rows");
	(void)rmdir(tmp);
	return (tally_done());
}
