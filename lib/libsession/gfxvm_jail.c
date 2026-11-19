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
 * gfxvm_jail -- a vmm-gfx's jail in the gfx VM; gfxvm_jail.h says each
 * step and how it stands beside dom0's.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* unshare(2), AT_EMPTY_PATH; the agent's build sets it */
#endif

#include "lib/libsession/gfxvm_jail.h"
#include "lib/libsession/mon_gfx.h"		/* GFX_PIDS_MAX */
#include "lib/libsession/session.h"		/* session_now_ms */
#include "lib/libsession/session_caps.h"
#include "lib/libsession/sysfs.h"		/* sys_gfx_subset */
#include "lib/libcompat/closefrom.h"
#include "vmm/vgpu_wire.h"			/* GFX_NOFILE */

#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define JAIL_TOP	"/run"	/* the new root mounted over it, the child's ns */

/* Up to len - 1 bytes of path into buf.  Its length, or -1. */
static ssize_t
get(const char *path, char *buf, size_t len)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = read(fd, buf, len - 1);
	(void)close(fd);
	if (n >= 0)
		buf[n] = '\0';
	return (n);
}

static int
cg_path(char *buf, size_t len, const char *root, int slot, const char *file)
{
	int	n;

	n = file == NULL ? snprintf(buf, len, "%s/slot%d", root, slot) :
	    snprintf(buf, len, "%s/slot%d/%s", root, slot, file);
	return (n < 0 || (size_t)n >= len ? -1 : 0);
}

/* Whether the controllers of path's subtree_control include all three. */
static int
has_controllers(const char *path)
{
	char	buf[256];

	char	*w, *last;
	int	have = 0;

	if (get(path, buf, sizeof(buf)) < 0)
		return (0);
	/* Whole words: "cpu" is not "cpuset". */
	for (w = strtok_r(buf, " \n", &last); w != NULL;
	    w = strtok_r(NULL, " \n", &last))
		have |= (strcmp(w, "memory") == 0) | (strcmp(w, "pids") == 0) <<
		    1 | (strcmp(w, "cpu") == 0) << 2;
	return (have == 7);
}

int
gfxvm_jail_init(const char *root)
{
	char		path[PATH_MAX];
	const char	*slash;
	int		n;

	/* The parent's, written only when it lacks one of them. */
	if ((slash = strrchr(root, '/')) == NULL || slash == root)
		return (-1);
	n = snprintf(path, sizeof(path), "%.*s/cgroup.subtree_control",
	    (int)(slash - root), root);
	if (n < 0 || (size_t)n >= sizeof(path) ||
	    (!has_controllers(path) && sys_put(path, "+memory +pids +cpu") != 0))
		return (-1);
	if (mkdir(root, 0700) != 0 && errno != EEXIST)
		return (-1);
	n = snprintf(path, sizeof(path), "%s/cgroup.subtree_control", root);
	if (n < 0 || (size_t)n >= sizeof(path) ||
	    sys_put(path, "+memory +pids +cpu") != 0)
		return (-1);
	return (0);
}

/* The slot's cgroup, made new and bounded.  0 or -1. */
static int
cg_make(const char *root, int slot, uint64_t ram, uint32_t cpu)
{
	char		path[PATH_MAX], value[64], back[64];
	uint64_t	mem;

	if (__builtin_add_overflow(ram, GFXVM_SLOT_HV, &mem))
		return (-1);
	if (cg_path(path, sizeof(path), root, slot, NULL) != 0 ||
	    mkdir(path, 0700) != 0)
		return (-1);
	(void)snprintf(value, sizeof(value), "%llu",
	    (unsigned long long)mem);
	if (cg_path(path, sizeof(path), root, slot, "memory.max") != 0 ||
	    sys_put(path, value) != 0)
		return (-1);
	(void)snprintf(value, sizeof(value), "%d", GFX_PIDS_MAX);
	if (cg_path(path, sizeof(path), root, slot, "pids.max") != 0 ||
	    sys_put(path, value) != 0)
		return (-1);
	/* As dom0's: percent of one CPU out of a 100 ms period. */
	if (cpu == 0)
		(void)snprintf(value, sizeof(value), "max 100000");
	else
		(void)snprintf(value, sizeof(value), "%llu 100000",
		    (unsigned long long)cpu * 1000);
	if (cg_path(path, sizeof(path), root, slot, "cpu.max") != 0 ||
	    sys_put(path, value) != 0 || get(path, back, sizeof(back)) < 0 ||
	    strncmp(back, value, strlen(value)) != 0)
		return (-1);
	if (cg_path(path, sizeof(path), root, slot, "memory.oom.group") != 0 ||
	    sys_put(path, "1") != 0)
		return (-1);
	return (0);
}

/*
 * The slot's render node in the new root (doc/design-gfx-vm.md, decision
 * 48), as dom0's vmm-gfx root has its own (session.c, setup_gfx_root):
 * the node bound over an empty file, read-only, nosuid and noexec but
 * not nodev, on a root that stays nodev; and libdrm's sysfs subset for
 * it (sys_gfx_subset) on a tmpfs of its own at /sys, read-only.  No
 * /proc.  0, or -1.
 */
static int
jail_node(int minor)
{
	char	src[64], dst[96], err[256];
	int	fd, rv;

	(void)snprintf(src, sizeof(src), "/dev/dri/renderD%d", minor);
	(void)snprintf(dst, sizeof(dst), JAIL_TOP "%s", src);
	if (mkdir(JAIL_TOP "/dev", 0755) != 0 ||
	    mkdir(JAIL_TOP "/dev/dri", 0755) != 0 ||
	    (fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) < 0 || close(fd) != 0 ||
	    mount(src, dst, NULL, MS_BIND, NULL) != 0 ||
	    mount(NULL, dst, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY |
	    MS_NOSUID | MS_NOEXEC, NULL) != 0 ||
	    mkdir(JAIL_TOP "/sys", 0755) != 0 ||
	    mount("tmpfs", JAIL_TOP "/sys", "tmpfs", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, "size=64k,mode=0755") != 0 ||
	    (fd = open(JAIL_TOP "/sys", O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) < 0)
		return (-1);
	rv = sys_gfx_subset("/sys", minor, fd, err, sizeof(err));
	(void)close(fd);
	if (rv != 0 || mount(NULL, JAIL_TOP "/sys", NULL, MS_REMOUNT |
	    MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		return (-1);
	return (0);
}

/*
 * The child's steps, as root in the new namespaces: its own root, empty
 * but for the slot's render node when it has one (minor, -1 none), then
 * the slot's identity with no capability, then the exec.  Each failure
 * its own exit code.
 */
static void __attribute__((__noreturn__))
jail_child(int slot, int exe, char *const argv[], int minor)
{
	static char *const	envp[] = { NULL };
	struct rlimit		r;
	uid_t			uid = GFXVM_UID(slot);

	/*
	 * Nothing of ours propagates back, and the old root goes.  The new
	 * root is a tmpfs over JAIL_TOP, a directory there already, in this
	 * namespace alone: nothing is made in the tree the gfx VM shares.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", JAIL_TOP, "tmpfs", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, "size=64k,mode=0755") != 0 ||
	    (minor >= 0 && jail_node(minor) != 0) ||
	    mkdir(JAIL_TOP "/old", 0700) != 0 ||
	    syscall(SYS_pivot_root, JAIL_TOP, JAIL_TOP "/old") != 0 ||
	    chdir("/") != 0 || umount2("/old", MNT_DETACH) != 0 ||
	    rmdir("/old") != 0 ||
	    mount(NULL, "/", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY |
	    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		_exit(GFXVM_JAIL_EXIT_ROOT);
	/* The descriptors, set while root, who alone may raise them. */
	r.rlim_cur = r.rlim_max = GFX_NOFILE;
	if (setrlimit(RLIMIT_NOFILE, &r) != 0)
		_exit(GFXVM_JAIL_EXIT_ID);
	r.rlim_cur = r.rlim_max = 0;
	if (setrlimit(RLIMIT_CORE, &r) != 0)
		_exit(GFXVM_JAIL_EXIT_ID);
	if (session_caps_become(uid, uid, NULL, 0, 0) != 0 ||
	    prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
		_exit(GFXVM_JAIL_EXIT_ID);
	/*
	 * Its parent is outside its PID namespace, so getppid says 0 and
	 * cannot tell a parent gone before the arm: that parent goes only
	 * when PID 1 kills it, and the cgroup's kill takes this one too.
	 */
	(void)syscall(SYS_execveat, exe, "", argv, envp, AT_EMPTY_PATH);
	_exit(GFXVM_JAIL_EXIT_EXEC);
}

/*
 * The process that unshares, PID 1's child: in the slot's cgroup first,
 * so its cgroup namespace is rooted there -- its parent moves it in, as
 * dom0's launch moves its child, and says so on go; then the namespaces;
 * then the child, the new PID namespace's first, whose exit it waits for
 * and takes as its own.  Killed, it takes that child with it.
 */
static void __attribute__((__noreturn__))
jail_outer(int go, int slot, int exe, int fd, int log, char *const argv[],
    int minor)
{
	sigset_t	all;
	pid_t		c;
	ssize_t		n;
	int		st, null;
	char		b;

	/* A byte: in the cgroup.  EOF: its parent failed, or is gone. */
	while ((n = read(go, &b, 1)) < 0 && errno == EINTR)
		;
	if (n != 1 || close(go) != 0)
		_exit(GFXVM_JAIL_EXIT_CGROUP);
	/*
	 * Its descriptors: the socket as 3, the binary, its log as its
	 * stderr when it has one, nothing else -- not PID 1's console as its
	 * stdio.  The binary and the log moved above 3 first, which either
	 * may be.
	 */
	if ((exe = fcntl(exe, F_DUPFD_CLOEXEC, 4)) < 0 ||
	    (log >= 0 && (log = fcntl(log, F_DUPFD_CLOEXEC, 4)) < 0) ||
	    (fd != 3 && (dup2(fd, 3) != 3 || close(fd) != 0)) ||
	    fcntl(3, F_SETFD, 0) != 0 ||
	    (null = open("/dev/null", O_RDWR | O_CLOEXEC)) < 0 ||
	    dup2(null, 0) != 0 || dup2(null, 1) != 1 ||
	    dup2(log >= 0 ? log : null, 2) != 2 ||
	    (null > 3 && null != exe && close(null) != 0) ||
	    (exe > 4 && syscall(SYS_close_range, 4, exe - 1, 0) != 0))
		_exit(GFXVM_JAIL_EXIT_NS);
	closefrom(exe + 1);
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 ||
	    unshare(CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS |
	    CLONE_NEWCGROUP | CLONE_NEWNET | CLONE_NEWPID) != 0)
		_exit(GFXVM_JAIL_EXIT_NS);
	if ((c = fork()) < 0)
		_exit(GFXVM_JAIL_EXIT_NS);
	if (c == 0)
		jail_child(slot, exe, argv, minor);
	(void)close(exe);
	(void)close(3);
	(void)sigfillset(&all);
	(void)sigprocmask(SIG_BLOCK, &all, NULL);
	while (waitpid(c, &st, 0) < 0)
		if (errno != EINTR)
			_exit(GFXVM_JAIL_EXIT_NS);
	_exit(WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

pid_t
gfxvm_jail_start(const char *root, int slot, uint64_t ram, uint32_t cpu,
    int exe, int fd, int log, char *const argv[], int minor)
{
	char	path[PATH_MAX], value[16];
	pid_t	pid;
	int	go[2], st;

	if (slot < 1 || slot > GFXVM_SLOTS || cpu > GFXVM_CPU_MAX_PCT ||
	    exe < 0 || fd < 0)
		return (-1);
	if (cg_make(root, slot, ram, cpu) != 0) {
		if (cg_path(path, sizeof(path), root, slot, NULL) == 0)
			(void)rmdir(path);
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, go) != 0) {
		(void)gfxvm_jail_stop(root, slot);
		return (-1);
	}
	if ((pid = fork()) < 0) {
		(void)close(go[0]);
		(void)close(go[1]);
		(void)gfxvm_jail_stop(root, slot);
		return (-1);
	}
	if (pid == 0) {
		(void)close(go[1]);
		jail_outer(go[0], slot, exe, fd, log, argv, minor);
	}
	(void)close(go[0]);
	/*
	 * The child in the slot's cgroup before this returns, so a stop or
	 * a kill at once takes it: cgroup.kill takes only the processes in
	 * the cgroup, and a child that joined after it would run on, its
	 * slot never empty.
	 */
	(void)snprintf(value, sizeof(value), "%d", (int)pid);
	if (cg_path(path, sizeof(path), root, slot, "cgroup.procs") != 0 ||
	    sys_put(path, value) != 0 ||
	    send(go[1], "", 1, MSG_NOSIGNAL) != 1) {
		/* Not yet in namespaces of its own: its pid is ours to kill. */
		(void)kill(pid, SIGKILL);
		(void)close(go[1]);
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
		(void)gfxvm_jail_stop(root, slot);
		return (-1);
	}
	(void)close(go[1]);
	return (pid);
}

int
gfxvm_jail_kill(const char *root, int slot)
{
	char	path[PATH_MAX];

	if (cg_path(path, sizeof(path), root, slot, NULL) != 0)
		return (-1);
	if (access(path, F_OK) != 0)
		return (errno == ENOENT ? 0 : -1);
	if (cg_path(path, sizeof(path), root, slot, "cgroup.kill") != 0 ||
	    sys_put(path, "1") != 0)
		return (-1);
	return (0);
}

int
gfxvm_jail_reap(const char *root, int slot)
{
	char	path[PATH_MAX], ev[256];

	if (cg_path(path, sizeof(path), root, slot, NULL) != 0)
		return (0);
	if (access(path, F_OK) != 0)
		return (errno == ENOENT);
	if (cg_path(path, sizeof(path), root, slot, "cgroup.events") != 0 ||
	    get(path, ev, sizeof(ev)) < 0 ||
	    strstr(ev, "populated 0") == NULL ||
	    cg_path(path, sizeof(path), root, slot, NULL) != 0)
		return (0);
	return (rmdir(path) == 0);
}

int
gfxvm_jail_stop(const char *root, int slot)
{
	char		path[PATH_MAX], ev[256];
	uint64_t	end;

	if (cg_path(path, sizeof(path), root, slot, NULL) != 0)
		return (-1);
	if (access(path, F_OK) != 0)
		return (errno == ENOENT ? 0 : -1);
	if (cg_path(path, sizeof(path), root, slot, "cgroup.kill") != 0 ||
	    sys_put(path, "1") != 0)
		return (-1);
	if (cg_path(path, sizeof(path), root, slot, "cgroup.events") != 0)
		return (-1);
	for (end = session_now_ms() + GFXVM_KILL_MS;;) {
		if (get(path, ev, sizeof(ev)) < 0)
			return (-1);
		if (strstr(ev, "populated 0") != NULL)
			break;
		if (session_now_ms() >= end)
			return (-1);
		(void)poll(NULL, 0, 10);
	}
	if (cg_path(path, sizeof(path), root, slot, NULL) != 0 ||
	    rmdir(path) != 0)
		return (-1);
	return (0);
}
