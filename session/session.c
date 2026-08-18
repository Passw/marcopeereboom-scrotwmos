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

#define _GNU_SOURCE	/* unshare(2), sethostname(2), pipe2(2) */

#include "session/session.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <linux/capability.h>
#include <linux/sched.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

/* Bus socket location inside the container. */
#define CONTAINER_SOCK_DIR	"/run/scrotwm"
#define CONTAINER_SOCK_PATH	"/run/scrotwm/bus.sock"

/* Prefix for host-side paths accessed before umount of old root. */
#define OLD_ROOT		"/.old_root"

/* Static /dev nodes to create. */
static const struct {
	const char	*name;
	mode_t		 mode;
	int		 major;
	int		 minor;
} devnodes[] = {
	{ "null",	S_IFCHR | 0666,	1, 3 },
	{ "zero",	S_IFCHR | 0666,	1, 5 },
	{ "full",	S_IFCHR | 0666,	1, 7 },
	{ "random",	S_IFCHR | 0444,	1, 8 },
	{ "urandom",	S_IFCHR | 0444,	1, 9 },
	{ "tty",	S_IFCHR | 0666,	5, 0 },
};

#define NDEVNODES	(sizeof(devnodes) / sizeof(devnodes[0]))

static int
snprintf_safe(char *buf, size_t len, const char *fmt, ...)
{
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(buf, len, fmt, ap);
	va_end(ap);

	if (n < 0 || (size_t)n >= len)
		return (-1);
	return (0);
}

static int
mkdirp(const char *path, mode_t mode)
{
	char	tmp[SESSION_PATH_MAX];
	char	*p;
	size_t	len;

	len = strlen(path);
	if (len == 0 || len >= sizeof(tmp))
		return (-1);

	memcpy(tmp, path, len + 1);

	for (p = tmp + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, mode) != 0 && errno != EEXIST)
				return (-1);
			*p = '/';
		}
	}
	if (mkdir(tmp, mode) != 0 && errno != EEXIST)
		return (-1);

	return (0);
}

/*
 * pivot_root is not wrapped by glibc on all versions.
 */
static int
do_pivot_root(const char *new_root, const char *put_old)
{
	return ((int)syscall(SYS_pivot_root, new_root, put_old));
}

/*
 * Set up a minimal /dev with static nodes.  Called after pivot_root.
 */
static int
setup_dev(void)
{
	size_t	i;
	char	path[SESSION_PATH_MAX];

	if (mkdir("/dev", 0755) != 0 && errno != EEXIST)
		return (-1);

	/* tmpfs so we control the contents. */
	if (mount("tmpfs", "/dev", "tmpfs", MS_NOSUID | MS_STRICTATIME,
	    "mode=0755,size=512k") != 0)
		return (-1);

	for (i = 0; i < NDEVNODES; i++) {
		if (snprintf_safe(path, sizeof(path), "/dev/%s",
		    devnodes[i].name) != 0)
			return (-1);
		if (mknod(path, devnodes[i].mode,
		    makedev(devnodes[i].major, devnodes[i].minor)) != 0)
			return (-1);
	}

	/* /dev/pts for ptys. */
	if (mkdir("/dev/pts", 0755) != 0)
		return (-1);
	if (mount("devpts", "/dev/pts", "devpts",
	    MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666") != 0)
		return (-1);

	/* Symlink /dev/ptmx -> /dev/pts/ptmx. */
	if (symlink("pts/ptmx", "/dev/ptmx") != 0)
		return (-1);

	return (0);
}

/*
 * Bind-mount GPU render nodes into /dev/dri/ from the old root.
 * Only renderD* nodes (card* nodes are for modesetting and belong
 * to the compositor).  Called after pivot_root but BEFORE umount
 * of old root, so host paths are accessed via OLD_ROOT prefix.
 */
static int
setup_gpu(void)
{
	char	src[SESSION_PATH_MAX];
	char	dst[SESSION_PATH_MAX];
	int	i, fd, found;

	if (mkdir("/dev/dri", 0755) != 0 && errno != EEXIST)
		return (-1);

	found = 0;
	for (i = 128; i < 192; i++) {
		if (snprintf_safe(src, sizeof(src),
		    OLD_ROOT "/dev/dri/renderD%d", i) != 0)
			return (-1);

		if (access(src, F_OK) != 0)
			continue;

		if (snprintf_safe(dst, sizeof(dst),
		    "/dev/dri/renderD%d", i) != 0)
			return (-1);

		/* Create mount point. */
		fd = open(dst, O_CREAT | O_WRONLY, 0666);
		if (fd < 0)
			return (-1);
		close(fd);

		if (mount(src, dst, NULL, MS_BIND, NULL) != 0)
			return (-1);
		found++;
	}

	return (found > 0 ? 0 : -1);
}

/*
 * Bind-mount the bus socket into the container.
 * Called BEFORE umount of old root — host_path via OLD_ROOT.
 */
static int
setup_socket(const char *host_path)
{
	char	src[SESSION_PATH_MAX];
	int	fd;

	if (snprintf_safe(src, sizeof(src), OLD_ROOT "%s", host_path) != 0)
		return (-1);

	if (mkdirp(CONTAINER_SOCK_DIR, 0755) != 0)
		return (-1);

	/* Create mount point for the socket. */
	fd = open(CONTAINER_SOCK_PATH, O_CREAT | O_WRONLY, 0600);
	if (fd < 0)
		return (-1);
	close(fd);

	if (mount(src, CONTAINER_SOCK_PATH, NULL, MS_BIND, NULL) != 0)
		return (-1);

	return (0);
}

/*
 * Apply user-specified bind mounts.
 * Called BEFORE umount of old root — src paths via OLD_ROOT.
 */
static int
setup_mounts(const struct session_mount *mounts, int nmounts)
{
	char		src[SESSION_PATH_MAX];
	unsigned long	flags;
	int		i;

	for (i = 0; i < nmounts; i++) {
		if (snprintf_safe(src, sizeof(src), OLD_ROOT "%s",
		    mounts[i].src) != 0)
			return (-1);

		if (mkdirp(mounts[i].dst, 0755) != 0)
			return (-1);

		if (mount(src, mounts[i].dst, NULL, MS_BIND, NULL) != 0)
			return (-1);

		/* Remount read-only if requested (MS_BIND ignores flags). */
		if (mounts[i].flags == SESSION_MOUNT_RO) {
			flags = MS_BIND | MS_REMOUNT | MS_RDONLY;
			if (mount(NULL, mounts[i].dst, NULL, flags,
			    NULL) != 0)
				return (-1);
		}
	}

	return (0);
}

/*
 * Drop all capabilities.  After namespace setup is done and before
 * exec, scrotwmd should not retain CAP_SYS_ADMIN.
 */
static int
drop_caps(void)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	data[2];

	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	hdr.pid = 0;	/* this process */

	/* Clear all capability sets. */
	if (syscall(SYS_capset, &hdr, data) != 0)
		return (-1);

	return (0);
}

int
session_config_validate(const struct session_config *cfg,
    char *errbuf, size_t errlen)
{
	int	i;

	if (cfg == NULL) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "config is NULL");
		return (-1);
	}

	if (cfg->name == NULL || cfg->name[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "name is empty");
		return (-1);
	}

	if (strlen(cfg->name) >= SESSION_NAME_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "name too long");
		return (-1);
	}

	if (cfg->rootfs == NULL || cfg->rootfs[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "rootfs is empty");
		return (-1);
	}

	if (cfg->socket_path == NULL || cfg->socket_path[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "socket_path is empty");
		return (-1);
	}

	if (cfg->daemon_path == NULL || cfg->daemon_path[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "daemon_path is empty");
		return (-1);
	}

	if (cfg->net < SESSION_NET_NONE || cfg->net > SESSION_NET_HOST) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "invalid net policy: %d",
			    cfg->net);
		return (-1);
	}

	if (cfg->nmounts < 0 || cfg->nmounts > SESSION_MOUNTS_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "nmounts out of range: %d",
			    cfg->nmounts);
		return (-1);
	}

	for (i = 0; i < cfg->nmounts; i++) {
		if (cfg->mounts[i].src == NULL ||
		    cfg->mounts[i].src[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] src is empty", i);
			return (-1);
		}
		if (cfg->mounts[i].dst == NULL ||
		    cfg->mounts[i].dst[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst is empty", i);
			return (-1);
		}
		if (cfg->mounts[i].flags != SESSION_MOUNT_RW &&
		    cfg->mounts[i].flags != SESSION_MOUNT_RO) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] invalid flags: %d",
				    i, cfg->mounts[i].flags);
			return (-1);
		}
	}

	return (0);
}

/*
 * Signal forwarding for the intermediate child.
 * When the parent sends SIGTERM to kill the session, the intermediate
 * child relays it to the grandchild (PID 1 in the namespace).
 */
static volatile sig_atomic_t	relay_child_pid;

static void
relay_signal(int sig)
{
	if (relay_child_pid > 0)
		kill(relay_child_pid, sig);
}

/*
 * Namespace setup: called in the child after fork.
 * Does unshare, double-fork for PID namespace, pivot_root,
 * mount setup, cap drop, and exec.  Never returns on success.
 *
 * On the double fork: unshare(CLONE_NEWPID) doesn't put the
 * calling process into the new PID namespace — only its children.
 * So we fork again; the grandchild is PID 1 in the new namespace.
 * The intermediate child stays alive, forwarding signals and
 * relaying the grandchild's exit status.
 */
static void __attribute__((__noreturn__))
child_setup(const struct session_config *cfg)
{
	pid_t	pid;
	int	clone_flags;
	char	oldroot[SESSION_PATH_MAX];
	char	hostname[SESSION_NAME_MAX];

	clone_flags = CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS |
	    CLONE_NEWIPC;
	if (cfg->net != SESSION_NET_HOST)
		clone_flags |= CLONE_NEWNET;

	if (unshare(clone_flags) != 0)
		_exit(126);

	/*
	 * Fork to enter the new PID namespace as PID 1.
	 * The intermediate child stays alive to relay signals
	 * and exit status.
	 */
	pid = fork();
	if (pid < 0)
		_exit(126);
	if (pid > 0) {
		struct sigaction	sa;
		int			status;

		/* Set up signal relay to grandchild. */
		relay_child_pid = pid;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = relay_signal;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);

		/* Wait for grandchild and relay exit status. */
		for (;;) {
			if (waitpid(pid, &status, 0) < 0) {
				if (errno == EINTR)
					continue;
				_exit(126);
			}
			break;
		}
		if (WIFEXITED(status))
			_exit(WEXITSTATUS(status));
		_exit(126);
	}

	/* Grandchild: PID 1 in the new namespace. */

	/*
	 * Make all mounts private so changes don't propagate
	 * to the host.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		_exit(126);

	/* Bind-mount rootfs onto itself so pivot_root works. */
	if (mount(cfg->rootfs, cfg->rootfs, NULL, MS_BIND | MS_REC,
	    NULL) != 0)
		_exit(126);

	if (chdir(cfg->rootfs) != 0)
		_exit(126);

	/* Create old_root mountpoint inside the new rootfs. */
	if (snprintf_safe(oldroot, sizeof(oldroot), "%s/.old_root",
	    cfg->rootfs) != 0)
		_exit(126);
	if (mkdir(oldroot, 0700) != 0 && errno != EEXIST)
		_exit(126);

	if (do_pivot_root(cfg->rootfs, oldroot) != 0)
		_exit(126);

	if (chdir("/") != 0)
		_exit(126);

	if (mkdir("/proc", 0555) != 0 && errno != EEXIST)
		_exit(126);
	if (mount("proc", "/proc", "proc",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		_exit(126);

	if (mkdir("/tmp", 01777) != 0 && errno != EEXIST)
		_exit(126);
	if (mount("tmpfs", "/tmp", "tmpfs",
	    MS_NOSUID | MS_NODEV, "size=64m") != 0)
		_exit(126);

	/* Set up /dev with static nodes. */
	if (setup_dev() != 0)
		_exit(126);

	/*
	 * Bind mounts from host filesystem.  Old root is still
	 * mounted at /.old_root — source paths go through there.
	 */

	/* GPU render nodes. */
	if (cfg->gpu) {
		if (setup_gpu() != 0)
			_exit(126);
	}

	/* Bus socket. */
	if (setup_socket(cfg->socket_path) != 0)
		_exit(126);

	/* User bind mounts. */
	if (setup_mounts(cfg->mounts, cfg->nmounts) != 0)
		_exit(126);

	/* Detach old root now that all bind mounts are done. */
	if (umount2(OLD_ROOT, MNT_DETACH) != 0)
		_exit(126);
	(void)rmdir(OLD_ROOT);

	/* Remount rootfs read-only. */
	if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_BIND,
	    NULL) != 0)
		_exit(126);

	/* Set hostname to session name. */
	memset(hostname, 0, sizeof(hostname));
	snprintf(hostname, sizeof(hostname), "%s", cfg->name);
	(void)sethostname(hostname, strlen(hostname));

	if (drop_caps() != 0)
		_exit(126);

	/* Exec the daemon. */
	{
		char	sockarg[] = "-s";
		char	sockpath[] = CONTAINER_SOCK_PATH;
		char	pathenv[] = "PATH=/usr/bin:/bin";
		char	*argv[4];
		char	*envp[2];

		argv[0] = (char *)cfg->daemon_path;
		argv[1] = sockarg;
		argv[2] = sockpath;
		argv[3] = NULL;
		envp[0] = pathenv;
		envp[1] = NULL;

		execve(cfg->daemon_path, argv, envp);
		_exit(127);
	}
}

pid_t
session_launch(const struct session_config *cfg)
{
	pid_t	pid;
	char	errbuf[256];

	if (session_config_validate(cfg, errbuf, sizeof(errbuf)) != 0)
		return (-1);

	pid = fork();
	if (pid < 0)
		return (-1);

	if (pid == 0) {
		child_setup(cfg);
		/* NOTREACHED */
	}

	/*
	 * Return the intermediate child PID.  This child:
	 * - Forwards SIGTERM/SIGINT to the grandchild (PID 1
	 *   in the new namespace).
	 * - Exits with the grandchild's exit status.
	 * So session_wait() and session_kill() both work on
	 * this PID.
	 */
	return (pid);
}

int
session_wait(pid_t pid)
{
	int	status;

	if (waitpid(pid, &status, 0) < 0)
		return (-1);

	return (status);
}

int
session_kill(pid_t pid, int timeout_ms)
{
	struct pollfd	dummy;
	int		elapsed, step;
	int		status;
	pid_t		ret;

	if (timeout_ms < 0)
		timeout_ms = 0;

	if (kill(pid, SIGTERM) != 0 && errno != ESRCH)
		return (-1);

	/* Poll in 50ms steps. */
	elapsed = 0;
	step = 50;
	while (elapsed < timeout_ms) {
		ret = waitpid(pid, &status, WNOHANG);
		if (ret > 0)
			return (0);
		if (ret < 0) {
			if (errno == ECHILD)
				return (0);	/* already reaped */
			return (-1);
		}

		/* Sleep via poll with no fds. */
		memset(&dummy, 0, sizeof(dummy));
		dummy.fd = -1;
		(void)poll(&dummy, 1, step);
		elapsed += step;
	}

	/* Still alive — SIGKILL. */
	if (kill(pid, SIGKILL) != 0 && errno != ESRCH)
		return (-1);

	if (waitpid(pid, &status, 0) < 0 && errno != ECHILD)
		return (-1);

	return (0);
}
