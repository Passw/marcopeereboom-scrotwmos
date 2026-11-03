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
 * runbox -- a root suite run in a box of its own, so two runs of it, from
 * one checkout or two, never meet: what the suite and the product it
 * drives name by a fixed name is the box's.
 *
 *   cgroup   /sys/fs/cgroup/swmbox-<pid> on the host, the root of the
 *            box's cgroup namespace and of a cgroup2 mounted there: the
 *            product's scrotwm/<session>, net.trunk, gfx.vm, and a suite's
 *            sweep of them, are the box's
 *   network  a namespace of its own, loopback up: taps, bridges, the nat
 *            table, addresses and ports
 *   /run     a tmpfs: the seat socket, the image nodes, the e2e harness's
 *            locks and states (E2E_WATCH_DIR); the host's /run/udev in it,
 *            so dmsetup still waits on udev for the nodes it makes
 *   /tmp     a tmpfs, 1777: a suite's scratch and its sweep of it
 *
 * Device-mapper names and loop devices are the kernel's, not a
 * namespace's: the suites name theirs by their pid, the product by its
 * tag (dmcrypt_tag).  The rest of the file system is the host's, the
 * tree's build/ with it.
 *
 * usage: runbox [-u] command [arg ...]
 *
 * Run as root (sudo).  -u runs command as the user sudo ran for
 * (SUDO_UID, SUDO_GID, SUDO_USER's groups), a suite that calls sudo
 * itself; else as root.  The box ends with command: what is left in its
 * cgroup killed, the cgroup removed.  The exit is command's.
 */

#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <net/if.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/mount_api.h"

#define CG		"/sys/fs/cgroup"
/* The controllers the product enables at its root (session_cgroup_*). */
static const char *const controllers[] = { "+memory", "+cpu", "+pids",
    "+io", NULL };

static char	box[64];	/* CG "/swmbox-<pid>" */

/* s written to path, whole.  0, or -1. */
static int
put(const char *path, const char *s)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = write(fd, s, strlen(s));
	(void)close(fd);
	return (n == (ssize_t)strlen(s) ? 0 : -1);
}

/* The calling process into cgroup dir.  0, or -1. */
static int
join(const char *dir)
{
	char	p[PATH_MAX], pid[32];

	(void)snprintf(pid, sizeof(pid), "%d", (int)getpid());
	if (snprintf(p, sizeof(p), "%s/cgroup.procs", dir) >= (int)sizeof(p))
		return (-1);
	return (put(p, pid));
}

/* The cgroup tree at dir removed, children first.  Its processes gone. */
static void
cg_remove(const char *dir, int depth)
{
	struct dirent	*d;
	DIR		*dp;
	char		 p[PATH_MAX];

	if (depth > 32 || (dp = opendir(dir)) == NULL)
		return;
	while ((d = readdir(dp)) != NULL) {
		if (d->d_type != DT_DIR || strcmp(d->d_name, ".") == 0 ||
		    strcmp(d->d_name, "..") == 0)
			continue;
		if (snprintf(p, sizeof(p), "%s/%s", dir, d->d_name) <
		    (int)sizeof(p))
			cg_remove(p, depth + 1);
	}
	(void)closedir(dp);
	(void)rmdir(dir);
}

/* The box's end: what is left in it killed, its cgroups removed. */
static void
box_end(void)
{
	char	p[PATH_MAX];
	int	i;

	(void)snprintf(p, sizeof(p), "%s/cgroup.kill", box);
	(void)put(p, "1");
	/* A kill is asynchronous: the tree goes as its processes do. */
	for (i = 0; i < 100 && access(box, F_OK) == 0; i++) {
		cg_remove(box, 0);
		if (access(box, F_OK) == 0)
			(void)usleep(50000);
	}
	if (access(box, F_OK) == 0)
		warnx("%s not removed", box);
}

/* Loopback up in the box's network namespace.  0, or -1. */
static int
lo_up(void)
{
	struct ifreq	ifr;
	int		s, rc;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
	rc = ioctl(s, SIOCGIFFLAGS, &ifr);
	ifr.ifr_flags |= IFF_UP;
	rc = rc == 0 ? ioctl(s, SIOCSIFFLAGS, &ifr) : rc;
	(void)close(s);
	return (rc);
}

/* The user sudo ran for, taken.  0, or -1 said. */
static int
to_user(void)
{
	const char	*u = getenv("SUDO_USER"), *su = getenv("SUDO_UID");
	const char	*sg = getenv("SUDO_GID");
	struct passwd	*pw;
	uid_t		 uid;
	gid_t		 gid;

	if (u == NULL || su == NULL || sg == NULL) {
		warnx("-u: not run by sudo (no SUDO_USER, SUDO_UID, SUDO_GID)");
		return (-1);
	}
	uid = (uid_t)strtoul(su, NULL, 10);
	gid = (gid_t)strtoul(sg, NULL, 10);
	if (uid == 0 || initgroups(u, gid) != 0 || setgid(gid) != 0 ||
	    setuid(uid) != 0) {
		warn("-u: %s", u);
		return (-1);
	}
	if ((pw = getpwuid(uid)) != NULL) {
		(void)setenv("HOME", pw->pw_dir, 1);
		(void)setenv("USER", pw->pw_name, 1);
		(void)setenv("LOGNAME", pw->pw_name, 1);
	}
	return (0);
}

/*
 * The box, in the child: into its cgroup, the namespaces, the mounts, then
 * command.  The cgroup namespace's root is the box's cgroup itself, the
 * child moved below it after, so the box's root holds no process and the
 * product can enable controllers under it.
 */
static void
box_child(int user, char **argv)
{
	char		 sup[PATH_MAX], p[PATH_MAX];
	size_t		 i;
	unsigned long	 mf = MS_NOSUID | MS_NODEV;
	int		 udev;

	(void)snprintf(sup, sizeof(sup), "%s/sup", box);
	if (join(box) != 0)
		err(1, "into %s", box);
	if (unshare(CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWCGROUP) != 0)
		err(1, "unshare");
	if (mkdir(sup, 0755) != 0 || join(sup) != 0)
		err(1, "into %s", sup);
	(void)snprintf(p, sizeof(p), "%s/cgroup.subtree_control", box);
	for (i = 0; controllers[i] != NULL; i++)
		if (put(p, controllers[i]) != 0)
			warn("%s %s", p, controllers[i]);
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		err(1, "the box's mounts");
	/* udev's, before the tmpfs hides it: none on a box with no udev. */
	udev = open_tree(AT_FDCWD, "/run/udev", OPEN_TREE_CLONE |
	    OPEN_TREE_CLOEXEC | AT_RECURSIVE);
	if (mount("sysfs", "/sys", "sysfs", mf | MS_NOEXEC, NULL) != 0 ||
	    mount("cgroup2", CG, "cgroup2", mf | MS_NOEXEC, NULL) != 0 ||
	    mount("runbox", "/run", "tmpfs", mf, "mode=0755") != 0 ||
	    mount("runbox", "/tmp", "tmpfs", mf, "mode=1777") != 0)
		err(1, "the box's mounts");
	if (udev >= 0 && (mkdir("/run/udev", 0755) != 0 ||
	    move_mount(udev, "", AT_FDCWD, "/run/udev",
	    MOVE_MOUNT_F_EMPTY_PATH) != 0))
		err(1, "/run/udev");
	if (lo_up() != 0)
		err(1, "lo");
	if (user && to_user() != 0)
		_exit(1);
	execvp(argv[0], argv);
	err(127, "%s", argv[0]);
}

int
main(int argc, char *argv[])
{
	pid_t	pid;
	size_t	i;
	int	user = 0, st;

	if (argc > 1 && strcmp(argv[1], "-u") == 0) {
		user = 1;
		argv++;
		argc--;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: runbox [-u] command [arg ...]\n");
		return (2);
	}
	if (geteuid() != 0)
		errx(2, "root only (sudo)");
	for (i = 0; controllers[i] != NULL; i++)
		(void)put(CG "/cgroup.subtree_control", controllers[i]);
	(void)snprintf(box, sizeof(box), "%s/swmbox-%d", CG, (int)getpid());
	if (mkdir(box, 0755) != 0)
		err(1, "%s", box);
	if ((pid = fork()) < 0) {
		warn("fork");
		box_end();
		return (1);
	}
	if (pid == 0)
		box_child(user, argv + 1);
	/* The suite's signals are its own; the box ends when it does. */
	(void)signal(SIGINT, SIG_IGN);
	(void)signal(SIGHUP, SIG_IGN);
	(void)signal(SIGTERM, SIG_IGN);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	box_end();
	return (WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}
