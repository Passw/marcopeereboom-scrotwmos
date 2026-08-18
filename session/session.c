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
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

/* Prefix for host-side paths accessed before umount of old root. */
#define OLD_ROOT		"/.old_root"

/* DRI render node minor number range (Linux). */
#define RENDER_MINOR_MIN	128
#define RENDER_MINOR_MAX	192

/* Polling interval for session_kill(), milliseconds. */
#define KILL_POLL_STEP_MS	50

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
	char	*p;
	size_t	 len;
	char	 tmp[SESSION_PATH_MAX];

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
	if (mount("tmpfs", "/dev", "tmpfs",
	    MS_NOSUID | MS_NOEXEC | MS_STRICTATIME,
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
	int	i, fd, found;
	char	src[SESSION_PATH_MAX];
	char	dst[SESSION_PATH_MAX];

	if (mkdir("/dev/dri", 0755) != 0 && errno != EEXIST)
		return (-1);

	found = 0;
	for (i = RENDER_MINOR_MIN; i < RENDER_MINOR_MAX; i++) {
		if (snprintf_safe(src, sizeof(src),
		    OLD_ROOT "/dev/dri/renderD%d", i) != 0)
			return (-1);

		if (access(src, F_OK) != 0)
			continue;

		if (snprintf_safe(dst, sizeof(dst),
		    "/dev/dri/renderD%d", i) != 0)
			return (-1);

		/* Create mount point (placeholder only). */
		fd = open(dst, O_CREAT | O_WRONLY, 0600);
		if (fd < 0)
			return (-1);
		(void)close(fd);

		if (mount(src, dst, NULL, MS_BIND, NULL) != 0)
			return (-1);
		found++;
	}

	return (found > 0 ? 0 : -1);
}

/*
 * Apply user-specified bind mounts.
 * Called BEFORE umount of old root — src paths via OLD_ROOT.
 */
static int
setup_mounts(const struct session_mount *mounts, int nmounts)
{
	unsigned long	flags;
	int		i;
	char		src[SESSION_PATH_MAX];

	for (i = 0; i < nmounts; i++) {
		if (snprintf_safe(src, sizeof(src), OLD_ROOT "%s",
		    mounts[i].src) != 0)
			return (-1);

		if (mkdirp(mounts[i].dst, 0755) != 0)
			return (-1);

		if (mount(src, mounts[i].dst, NULL, MS_BIND, NULL) != 0)
			return (-1);

		/*
		 * MS_BIND ignores most flags on the initial call.
		 * Always remount with MS_NOSUID|MS_NODEV to prevent
		 * setuid execution and device node access from user
		 * mounts.  Add MS_RDONLY if requested.
		 */
		flags = MS_BIND | MS_REMOUNT | MS_NOSUID | MS_NODEV;
		if (mounts[i].flags == SESSION_MOUNT_RO)
			flags |= MS_RDONLY;
		if (mount(NULL, mounts[i].dst, NULL, flags, NULL) != 0)
			return (-1);
	}

	return (0);
}

/*
 * Returns 1 if dst is a reserved mount destination that could
 * shadow critical filesystems or reach the host via old root.
 */
static int
mount_dst_reserved(const char *dst)
{
	static const char	*reserved[] = {
		"/", "/proc", "/dev", "/tmp", OLD_ROOT,
	};
	size_t			 i, len;

	/* Reject path traversal components. */
	if (strstr(dst, "/..") != NULL)
		return (1);

	for (i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
		if (strcmp(dst, reserved[i]) == 0)
			return (1);
		len = strlen(reserved[i]);
		if (len > 1 && strncmp(dst, reserved[i], len) == 0 &&
		    dst[len] == '/')
			return (1);
	}

	return (0);
}

/*
 * Drop all capabilities and prevent regaining them.
 *
 * 1. PR_SET_NO_NEW_PRIVS prevents privilege escalation via setuid/setgid
 *    binaries across execve.
 * 2. Clear ambient caps (Linux 4.3+) which survive execve.
 * 3. Clear effective, permitted, and inheritable capability sets via capset.
 * 4. Drop every capability from the bounding set via prctl.
 */
static int
drop_caps(void)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	data[2];
	int				cap;

	/* Prevent privilege escalation across execve. */
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		return (-1);

	/* Clear ambient capabilities (survive execve). */
	(void)prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);

	/*
	 * Drop every capability from the bounding set.
	 * Must happen before capset zeroes CAP_SETPCAP.
	 * Two u32 words = 64 bits; ignore EINVAL for caps
	 * the running kernel does not support.
	 */
	for (cap = 0; cap <= 63; cap++)
		(void)prctl(PR_CAPBSET_DROP, (unsigned long)cap, 0, 0, 0);

	/* Clear effective, permitted, and inheritable sets. */
	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	hdr.pid = 0;	/* this process */
	if (syscall(SYS_capset, &hdr, data) != 0)
		return (-1);

	return (0);
}

/*
 * Validate mount entries in a session config.
 */
static int
validate_mounts(const struct session_config *cfg, char *errbuf, size_t errlen)
{
	int	i;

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
		if (mount_dst_reserved(cfg->mounts[i].dst)) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst is reserved: %s",
				    i, cfg->mounts[i].dst);
			return (-1);
		}
	}

	return (0);
}

int
session_config_validate(const struct session_config *cfg,
    char *errbuf, size_t errlen)
{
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

	return (validate_mounts(cfg, errbuf, errlen));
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
 * Intermediate child: relay signals to the grandchild and
 * wait for it to exit.  Never returns.
 */
static void __attribute__((__noreturn__))
relay_and_exit(pid_t child)
{
	struct sigaction	sa;
	int			status;

	relay_child_pid = child;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = relay_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGQUIT, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR2, &sa, NULL);

	for (;;) {
		if (waitpid(child, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			_exit(126);
		}
		break;
	}
	if (WIFEXITED(status))
		_exit(WEXITSTATUS(status));
	if (WIFSIGNALED(status)) {
		int	termsig = WTERMSIG(status);

		signal(termsig, SIG_DFL);
		raise(termsig);
		_exit(128 + termsig);
	}
	_exit(126);
}

/*
 * Close all file descriptors above start_fd.
 * Uses close_range(2) (Linux 5.9+) with sysconf fallback.
 */
static void
close_fds_above(int start_fd)
{
	int	fd, max_fd;

#ifdef SYS_close_range
	if (syscall(SYS_close_range, (unsigned int)(start_fd + 1),
	    ~0U, 0) == 0)
		return;
#endif

	/* Fallback for older kernels. */
	max_fd = (int)sysconf(_SC_OPEN_MAX);
	if (max_fd < 0)
		max_fd = 1024;
	for (fd = start_fd + 1; fd < max_fd; fd++)
		(void)close(fd);
}

/*
 * Set up the rootfs inside the namespace.  Called in the grandchild
 * after entering the new PID namespace.  Returns 0 on success.
 */
/*
 * Post-pivot mount setup: /proc, /tmp, /dev, GPU, user mounts,
 * detach old root, remount read-only, set hostname.
 */
static int
setup_rootfs_inner(const struct session_config *cfg)
{
	char	hostname[SESSION_NAME_MAX];

	if (mkdir("/proc", 0555) != 0 && errno != EEXIST)
		return (-1);
	if (mount("proc", "/proc", "proc",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		return (-1);

	if (mkdir("/tmp", 01777) != 0 && errno != EEXIST)
		return (-1);
	if (mount("tmpfs", "/tmp", "tmpfs",
	    MS_NOSUID | MS_NODEV, "size=64m") != 0)
		return (-1);

	/* Set up /dev with static nodes. */
	if (setup_dev() != 0)
		return (-1);

	/* GPU render nodes. */
	if (cfg->gpu) {
		if (setup_gpu() != 0)
			return (-1);
	}

	/* User bind mounts. */
	if (setup_mounts(cfg->mounts, cfg->nmounts) != 0)
		return (-1);

	/* Detach old root now that all bind mounts are done. */
	if (umount2(OLD_ROOT, MNT_DETACH) != 0)
		return (-1);
	(void)rmdir(OLD_ROOT);

	/* Remount rootfs read-only. */
	if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_BIND,
	    NULL) != 0)
		return (-1);

	/* Set hostname to session name. */
	if (snprintf_safe(hostname, sizeof(hostname), "%s", cfg->name) != 0)
		return (-1);
	(void)sethostname(hostname, strlen(hostname));

	return (0);
}

static int
setup_rootfs(const struct session_config *cfg)
{
	char	oldroot[SESSION_PATH_MAX];

	/*
	 * Make all mounts private so changes don't propagate
	 * to the host.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return (-1);

	/* Bind-mount rootfs onto itself so pivot_root works. */
	if (mount(cfg->rootfs, cfg->rootfs, NULL, MS_BIND | MS_REC,
	    NULL) != 0)
		return (-1);

	if (chdir(cfg->rootfs) != 0)
		return (-1);

	/* Create old_root mountpoint inside the new rootfs. */
	if (snprintf_safe(oldroot, sizeof(oldroot), "%s/.old_root",
	    cfg->rootfs) != 0)
		return (-1);
	if (mkdir(oldroot, 0700) != 0 && errno != EEXIST)
		return (-1);

	if (do_pivot_root(cfg->rootfs, oldroot) != 0)
		return (-1);

	if (chdir("/") != 0)
		return (-1);

	return (setup_rootfs_inner(cfg));
}

/*
 * Harden and exec the daemon.  Called in the grandchild after
 * rootfs setup.  Never returns.
 */
static void __attribute__((__noreturn__))
child_exec(const struct session_config *cfg)
{
	char		*argv[4];
	char		*envp[2];
	sigset_t	 empty;
	int		 fd, bus_fd, flags;
	char		 fdarg[] = "-f";
	char		 fdstr[16];
	char		 pathenv[] = "PATH=/usr/bin:/bin";

	if (drop_caps() != 0)
		_exit(126);

	/*
	 * Close all fds except the bus fd.  Compositor fds (DRM, GPU,
	 * Wayland) must not leak into the namespace.
	 */
	bus_fd = cfg->bus_fd;
	for (fd = 3; fd < bus_fd; fd++)
		(void)close(fd);
#ifdef SYS_close_range
	(void)syscall(SYS_close_range, bus_fd + 1, ~0U, 0);
#else
	close_fds_above(bus_fd);
#endif

	/*
	 * Clear CLOEXEC on bus_fd so it survives execve.
	 * The socketpair was created with SOCK_CLOEXEC.
	 */
	flags = fcntl(bus_fd, F_GETFD);
	if (flags != -1)
		(void)fcntl(bus_fd, F_SETFD, flags & ~FD_CLOEXEC);

	/* Reset signal mask before exec. */
	sigemptyset(&empty);
	(void)sigprocmask(SIG_SETMASK, &empty, NULL);

	if (snprintf_safe(fdstr, sizeof(fdstr), "%d", bus_fd) != 0)
		_exit(126);

	argv[0] = (char *)cfg->daemon_path;
	argv[1] = fdarg;
	argv[2] = fdstr;
	argv[3] = NULL;
	envp[0] = pathenv;
	envp[1] = NULL;

	execve(cfg->daemon_path, argv, envp);
	_exit(127);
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

	clone_flags = CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS |
	    CLONE_NEWIPC | CLONE_NEWCGROUP;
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
		/* Close leaked compositor fds. */
		close_fds_above(STDERR_FILENO);
		if (chdir("/") != 0)
			_exit(126);
		relay_and_exit(pid);
		/* NOTREACHED */
	}

	/* Grandchild: PID 1 in the new namespace. */
	if (setup_rootfs(cfg) != 0)
		_exit(126);

	child_exec(cfg);
	/* NOTREACHED */
}

pid_t
session_launch(struct session_config *cfg)
{
	pid_t	pid;
	int	sv[2];
	char	errbuf[256];

	if (session_config_validate(cfg, errbuf, sizeof(errbuf)) != 0)
		return (-1);

	/*
	 * Create a socketpair for bus communication.  sv[0] stays
	 * with the compositor (caller), sv[1] goes to the daemon
	 * via fd inheritance + execve -f.
	 *
	 * SOCK_CLOEXEC ensures the compositor's end does not leak
	 * into subsequent sessions.  The child clears CLOEXEC on
	 * its end before execve.
	 */
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);

	cfg->bus_fd = sv[1];

	pid = fork();
	if (pid < 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-1);
	}

	if (pid == 0) {
		(void)close(sv[0]);	/* child doesn't need compositor's end */
		child_setup(cfg);
		/* NOTREACHED */
	}

	/* Parent: close daemon's end, keep compositor's end. */
	(void)close(sv[1]);
	cfg->bus_fd = sv[0];

	/*
	 * Return the intermediate child PID.  This child:
	 * - Forwards signals to the grandchild (PID 1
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

	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		break;
	}

	return (status);
}

int
session_kill(pid_t pid, int timeout_ms)
{
	struct pollfd	dummy;
	pid_t		ret;
	int		elapsed, step, status;

	if (timeout_ms < 0)
		timeout_ms = 0;

	if (kill(pid, SIGTERM) != 0 && errno != ESRCH)
		return (-1);

	/* Poll in KILL_POLL_STEP_MS steps. */
	elapsed = 0;
	step = KILL_POLL_STEP_MS;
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

	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			if (errno != ECHILD)
				return (-1);
		}
		break;
	}

	return (0);
}
