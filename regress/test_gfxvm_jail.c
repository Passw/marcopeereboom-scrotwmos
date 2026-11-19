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
 * test_gfxvm_jail -- a vmm-gfx's jail in the gfx VM
 * (lib/libsession/gfxvm_jail.c; doc/design-gfx-vm.md, decision 26), on
 * a real child, as root (check-root): regress/jail_probe, static, run
 * where vmm-gfx would be, says what it finds itself to be, and each row
 * of gfxvm_jail.h's table is held to it -- the slot's uid and no group,
 * no capability, NO_NEW_PRIVS, its parent-death signal, its limits, no
 * environment, its socket its one descriptor but stdio, stdin and stdout
 * on /dev/null and stderr the log pipe given, whose line the probe
 * says is read here, an
 * empty read-only root, its six namespaces, read from the host's /proc,
 * PID 1 of its own -- and
 * the cgroup's files to what was asked.  Then the slot's end: the
 * cgroup killed, emptied and gone, the probe's socket at EOF; a second
 * slot's first process in its cgroup as its start returns, its stop at
 * once taking it.  Each wait has its deadline (reap): a jail that
 * outlives its slot is killed and fails its check, never hangs here.
 *
 * The jails' cgroup is made under the host's cgroup2 root, which must
 * have the memory, pids and cpu controllers on already: the test never
 * writes the host's own subtree_control.
 *
 * usage: test_gfxvm_jail jail_probe
 */

#include "lib/libsession/gfxvm_jail.h"
#include "lib/libsession/mon_gfx.h"
#include "vmm/vgpu_wire.h"
#include "tally.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* How long a jail's first process may take to end once its slot is. */
#define REAP_MS		(2 * GFXVM_KILL_MS)

static char	root[128];

static int
file_is(int slot, const char *file, const char *want)
{
	char	path[256], buf[128];
	ssize_t	n;
	int	fd;

	(void)snprintf(path, sizeof(path), "%s/slot%d/%s", root, slot, file);
	if ((fd = open(path, O_RDONLY)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	return (strncmp(buf, want, strlen(want)) == 0);
}

static int
slot_gone(int slot)
{
	char	path[256];

	(void)snprintf(path, sizeof(path), "%s/slot%d", root, slot);
	return (access(path, F_OK) != 0 && errno == ENOENT);
}

/* Whether pid is among the processes of the slot's cgroup. */
static int
in_slot(int slot, pid_t pid)
{
	char	path[256], buf[128], *w, *last;
	ssize_t	n;
	int	fd;

	(void)snprintf(path, sizeof(path), "%s/slot%d/cgroup.procs", root,
	    slot);
	if ((fd = open(path, O_RDONLY)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	for (w = strtok_r(buf, "\n", &last); w != NULL;
	    w = strtok_r(NULL, "\n", &last))
		if (strtol(w, NULL, 10) == pid)
			return (1);
	return (0);
}

/*
 * Whether the jail's vmm-gfx, the cgroup's process that is not the jail's
 * first, has each namespace apart from ours.
 */
static int
ns_apart(pid_t outer)
{
	static const char	*ns[] = { "mnt", "ipc", "uts", "net", "cgroup",
				    "pid" };
	struct stat		a, b;
	char			path[256], buf[128], *p;
	ssize_t			n;
	size_t			i;
	long			v = 0;
	int			fd;

	(void)snprintf(path, sizeof(path), "%s/slot1/cgroup.procs", root);
	if ((fd = open(path, O_RDONLY)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	for (p = buf; *p != '\0'; p++) {
		v = strtol(p, &p, 10);
		if (v != outer)
			break;
	}
	if (v == 0 || v == outer)
		return (0);
	for (i = 0; i < sizeof(ns) / sizeof(ns[0]); i++) {
		(void)snprintf(path, sizeof(path), "/proc/%ld/ns/%s", v, ns[i]);
		if (stat(path, &a) != 0)
			return (0);
		(void)snprintf(path, sizeof(path), "/proc/self/ns/%s", ns[i]);
		if (stat(path, &b) != 0 || a.st_ino == b.st_ino)
			return (0);
	}
	return (1);
}

/*
 * pid reaped, by a deadline: a jail's first process not ended by
 * REAP_MS is killed and reaped, so the suite never hangs on one.  1
 * when it ended in time, else 0.
 */
static int
reap(pid_t pid, int *st)
{
	struct pollfd	p;
	int		in;

	*st = 0;
	if (pid <= 0)
		return (0);
	if ((p.fd = (int)syscall(SYS_pidfd_open, pid, 0)) < 0)
		err(1, "pidfd_open");
	p.events = POLLIN;
	in = poll(&p, 1, REAP_MS) == 1;
	if (!in) {
		fprintf(stderr, "pid %d not ended in %d ms: killed\n",
		    (int)pid, REAP_MS);
		(void)kill(pid, SIGKILL);
	}
	(void)close(p.fd);
	return (waitpid(pid, st, 0) == pid && in);
}

static void
skip(const char *why)
{
	const char	*f = getenv("FAIL_ON_SKIP");

	printf("SKIP: %s\n", why);
	exit(f != NULL && strcmp(f, "1") == 0 ? 1 : 0);
}

int
main(int argc, char **argv)
{
	static char *const	jargv[] = { (char *)"vmm-gfx", (char *)"-G",
				    (char *)"venus", (char *)"-R", (char *)"3",
				    (char *)"-n", (char *)"client-0", NULL };
	unsigned		uid, gid;
	unsigned long long	nofile, core, eff, bnd;
	struct pollfd		p;
	char			line[512], want[64];
	ssize_t			n;
	pid_t			pid;
	int			exe, sv[2], ngroups, mypid, ppid, nnp, ac, nfd;
	int			ndent, nenv, st, fd, pdeath, mk, stdio, lp[2];

	tally_unplanned();
	if (argc != 2)
		errx(2, "usage: test_gfxvm_jail jail_probe");
	if (geteuid() != 0)
		skip("not root (check-root)");
	fd = open("/sys/fs/cgroup/cgroup.subtree_control", O_RDONLY);
	if (fd < 0 || (n = read(fd, line, sizeof(line) - 1)) <= 0)
		skip("no cgroup2 at /sys/fs/cgroup");
	line[n] = '\0';
	(void)close(fd);
	if (strstr(line, "memory") == NULL || strstr(line, "pids") == NULL ||
	    strstr(line, "cpu") == NULL)
		skip("the host's cgroup root lacks memory, pids or cpu");
	(void)snprintf(root, sizeof(root), "/sys/fs/cgroup/gfxvm-test-%d",
	    (int)getpid());
	if ((exe = open(argv[1], O_PATH | O_CLOEXEC)) < 0)
		err(1, "%s", argv[1]);

	tally_check(gfxvm_jail_init(root) == 0, "init: the jails' cgroup made, "
	    "its controllers on");
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    pipe2(lp, O_CLOEXEC) != 0)
		err(1, "socketpair or pipe");
	pid = gfxvm_jail_start(root, 1, 1ULL << 30, 150, exe, sv[1], lp[1],
	    jargv, -1);
	(void)close(sv[1]);
	(void)close(lp[1]);
	tally_check(pid > 0, "start: the jail's child forked");

	p.fd = sv[0];
	p.events = POLLIN;
	n = poll(&p, 1, 10000) == 1 ? recv(sv[0], line, sizeof(line) - 1, 0) :
	    -1;
	if (n > 0)
		line[n] = '\0';
	tally_check(n > 0 && sscanf(line,
	    "%u %u %d %d %d %llu %llu %d %d %d %d %d "
	    "%llx %llx %d %d %d", &uid, &gid, &ngroups, &mypid, &ppid, &nofile,
	    &core, &nnp, &ac, &nfd, &ndent, &nenv, &eff, &bnd, &pdeath, &mk,
	    &stdio) == 17,
	    "the probe ran as vmm-gfx and said what it is");
	if (n <= 0) {
		/* Said why, and nothing left behind in the host's tree. */
		if (reap(pid, &st))
			fprintf(stderr, "the jail's child: %s %d\n",
			    WIFEXITED(st) ? "exit" : "signal", WIFEXITED(st) ?
			    WEXITSTATUS(st) : WTERMSIG(st));
		(void)gfxvm_jail_stop(root, 1);
		(void)rmdir(root);
		errx(1, "no report from the probe");
	}
	tally_check(uid == GFXVM_UID(1) && gid == GFXVM_UID(1) && ngroups == 0,
	    "its uid and gid the slot's, no supplementary group");
	tally_check(eff == 0 && bnd == 0,
	    "no capability, none in its bounding set");
	tally_check(nnp == 1, "NO_NEW_PRIVS");
	tally_check(nofile == GFX_NOFILE && core == 0,
	    "RLIMIT_NOFILE GFX_NOFILE, RLIMIT_CORE 0");
	tally_check(mypid == 1 && ppid == 0,
	    "PID 1 of its own PID namespace, its parent outside it");
	tally_check(ac == 7 && nenv == 0,
	    "vmm-gfx's arguments, no environment");
	tally_check(nfd == 4 && stdio == (1 | 2 | 8),
	    "its socket, 3, its one descriptor but stdio: stdin and stdout "
	    "/dev/null, stderr the log pipe");
	p.fd = lp[0];
	n = poll(&p, 1, 5000) == 1 ? read(lp[0], line, sizeof(line) - 1) : -1;
	if (n > 0)
		line[n] = '\0';
	tally_check(n > 0 && strcmp(line, "jail_probe: its stderr\n") == 0,
	    "its stderr's line read from the log pipe");
	(void)close(lp[0]);
	p.fd = sv[0];
	tally_check(ndent == 0, "an empty root: nothing of the host's");
	tally_check(mk == EROFS, "its root read-only");
	tally_check(pdeath == SIGKILL, "its parent's death kills it");
	tally_check(ns_apart(pid), "its mount, IPC, UTS, net, cgroup and PID "
	    "namespaces all its own");

	(void)snprintf(want, sizeof(want), "%llu", (1ULL << 30) +
	    GFXVM_SLOT_HV);
	tally_check(file_is(1, "memory.max", want),
	    "memory.max the client's RAM and its host-visible region");
	(void)snprintf(want, sizeof(want), "%d", GFX_PIDS_MAX);
	tally_check(file_is(1, "pids.max", want), "pids.max GFX_PIDS_MAX");
	tally_check(file_is(1, "cpu.max", "150000 100000"),
	    "cpu.max the client's, out of dom0's period");
	tally_check(file_is(1, "memory.oom.group", "1"), "memory.oom.group 1");

	tally_check(gfxvm_jail_stop(root, 1) == 0 && slot_gone(1),
	    "stop: the slot's cgroup killed, emptied and removed");
	tally_check(poll(&p, 1, 5000) == 1 && recv(sv[0], line, 1, 0) == 0,
	    "its vmm-gfx is gone: its socket at EOF");
	tally_check(reap(pid, &st) && WIFSIGNALED(st),
	    "the jail's first process killed, reaped");
	(void)close(sv[0]);
	tally_check(gfxvm_jail_stop(root, 1) == 0, "stop of an empty slot: 0");

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	pid = gfxvm_jail_start(root, 2, 1ULL << 30, 0, exe, sv[1], -1, jargv,
	    -1);
	(void)close(sv[1]);
	tally_check(pid > 0 && in_slot(2, pid),
	    "start: its first process in the slot's cgroup at the return, so "
	    "a stop at once takes it");
	tally_check(pid > 0 && file_is(2, "cpu.max", "max 100000"),
	    "a cpu.max of 0: max, no limit");
	tally_check(gfxvm_jail_stop(root, 2) == 0 && slot_gone(2),
	    "and its slot ends the same");
	tally_check(reap(pid, &st), "its first process ended, reaped");
	(void)close(sv[0]);
	tally_check(gfxvm_jail_start(root, 3, 1, 0, -1, 0, -1, jargv,
	    -1) == -1 &&
	    slot_gone(3) && gfxvm_jail_start(root, GFXVM_SLOTS + 1, 1, 0,
	    exe, 0, -1, jargv, -1) == -1 && gfxvm_jail_start(root, 3, 1,
	    GFXVM_CPU_MAX_PCT + 1, exe, 0, -1, jargv, -1) == -1 && slot_gone(3),
	    "refused: no binary, a slot past the slots, a cpu.max past its "
	    "bound; no cgroup left");
	tally_check(gfxvm_jail_start(root, 3, UINT64_MAX, 0, exe, 0, -1,
	    jargv, -1) == -1 &&
	    slot_gone(3),
	    "refused: a RAM whose sum with the region overflows, no cgroup");

	/*
	 * A slot's render node that is not there: the child's
	 * root cannot be made, and it exits so, never running vmm-gfx.
	 */
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	pid = gfxvm_jail_start(root, 3, 1ULL << 30, 0, exe, sv[1], -1, jargv,
	    250);
	(void)close(sv[1]);
	tally_check(reap(pid, &st) && WIFEXITED(st) &&
	    WEXITSTATUS(st) == GFXVM_JAIL_EXIT_ROOT,
	    "a render node not there: the root is not made, exit "
	    "GFXVM_JAIL_EXIT_ROOT");
	(void)close(sv[0]);
	(void)gfxvm_jail_stop(root, 3);

	(void)rmdir(root);
	return (tally_done());
}
