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

#include "lib/libsession/session.h"

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>

#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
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

/* Buffer size for cgroup value strings (uint64_t max is 20 digits). */
#define CGROUP_VALUE_MAX	32

const char *
session_exit_str(int code)
{
	switch (code) {
	case SESSION_EXIT_UNSHARE:	return ("unshare failed");
	case SESSION_EXIT_FORK:		return ("double-fork failed");
	case SESSION_EXIT_CHDIR:	return ("chdir failed in relay");
	case SESSION_EXIT_ROOTFS:	return ("rootfs/mount setup failed");
	case SESSION_EXIT_CAPS:		return ("capability drop failed");
	case SESSION_EXIT_FDSETUP:	return ("fd string format failed");
	case SESSION_EXIT_SETID:	return ("setuid/setgid failed");
	case SESSION_EXIT_REAPER:	return ("reaper fork failed");
	case SESSION_EXIT_CGROUP:	return ("cgroup setup failed");
	case SESSION_EXIT_SECCOMP:	return ("seccomp install failed");
	case SESSION_EXIT_NET:		return ("loopback bring-up failed");
	case SESSION_EXIT_PDEATH:	return ("parent-death signal refused");
	case SESSION_EXIT_EXEC:		return ("execve failed");
	default:			return (NULL);
	}
}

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
 * Write a string value to a cgroup control file.
 * Returns 0 on success, -1 on error.
 */
static int
cgroup_write(const char *path, const char *value)
{
	ssize_t	 n;
	size_t	 len;
	int	 fd;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return (-1);

	len = strlen(value);
	n = write(fd, value, len);
	(void)close(fd);

	if (n < 0 || (size_t)n != len)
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
 *
 * Provides the POSIX device floor expected by everything from shells
 * to browsers: null, zero, full, random, urandom, tty, ptys, shm,
 * and the /proc/self/fd convenience symlinks.
 */
static int
setup_dev(void)
{
	mode_t	old_umask;
	size_t	i;
	char	path[SESSION_PATH_MAX];

	if (mkdir("/dev", 0755) != 0 && errno != EEXIST)
		return (-1);

	/* tmpfs so we control the contents. */
	if (mount("tmpfs", "/dev", "tmpfs",
	    MS_NOSUID | MS_NOEXEC | MS_STRICTATIME,
	    "mode=0755,size=512k") != 0)
		return (-1);

	/* mknod honours umask; clear it so 0666 stays 0666. */
	old_umask = umask(0);

	for (i = 0; i < NDEVNODES; i++) {
		if (snprintf_safe(path, sizeof(path), "/dev/%s",
		    devnodes[i].name) != 0) {
			(void)umask(old_umask);
			return (-1);
		}
		if (mknod(path, devnodes[i].mode,
		    makedev(devnodes[i].major, devnodes[i].minor)) != 0) {
			(void)umask(old_umask);
			return (-1);
		}
	}

	(void)umask(old_umask);

	/* /dev/pts for ptys. */
	if (mkdir("/dev/pts", 0755) != 0)
		return (-1);
	if (mount("devpts", "/dev/pts", "devpts",
	    MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666") != 0)
		return (-1);

	/* Symlink /dev/ptmx -> /dev/pts/ptmx. */
	if (symlink("pts/ptmx", "/dev/ptmx") != 0)
		return (-1);

	/*
	 * /dev/shm for POSIX shared memory.  Browsers use this
	 * heavily for multi-process IPC.  256m matches common
	 * container defaults; 64m causes allocation failures.
	 */
	if (mkdir("/dev/shm", 01777) != 0)
		return (-1);
	if (mount("tmpfs", "/dev/shm", "tmpfs",
	    MS_NOSUID | MS_NODEV, "size=256m") != 0)
		return (-1);

	/* /proc/self/fd convenience symlinks. */
	if (symlink("/proc/self/fd", "/dev/fd") != 0)
		return (-1);
	if (symlink("/proc/self/fd/0", "/dev/stdin") != 0)
		return (-1);
	if (symlink("/proc/self/fd/1", "/dev/stdout") != 0)
		return (-1);
	if (symlink("/proc/self/fd/2", "/dev/stderr") != 0)
		return (-1);

	return (0);
}

/*
 * Raise lo in a fresh netns.  Needs CAP_NET_ADMIN in the netns;
 * called right after unshare, before any privilege drop.
 */
static int
setup_loopback(void)
{
	struct ifreq	ifr;
	int		fd;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd == -1)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, "lo", sizeof(ifr.ifr_name));
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) == -1) {
		(void)close(fd);
		return (-1);
	}
	ifr.ifr_flags |= IFF_UP;
	if (ioctl(fd, SIOCSIFFLAGS, &ifr) == -1) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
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
 * Create mount point at dst.  For directories, create the full path.
 * For non-directories (files, sockets, device nodes), create parent
 * directories and touch an empty file at dst.
 */
static int
create_mountpoint(const char *src, const char *dst)
{
	struct stat	 st;
	char		*slash;
	int		 fd;
	char		 parent[SESSION_PATH_MAX];

	if (stat(src, &st) != 0)
		return (-1);

	if (S_ISDIR(st.st_mode))
		return (mkdirp(dst, 0755));

	/* Non-directory: create parent dirs, then touch a file. */
	if (strlen(dst) >= sizeof(parent))
		return (-1);
	memcpy(parent, dst, strlen(dst) + 1);
	slash = strrchr(parent, '/');
	if (slash != NULL && slash != parent) {
		*slash = '\0';
		if (mkdirp(parent, 0755) != 0)
			return (-1);
	}

	fd = open(dst, O_CREAT | O_WRONLY, 0600);
	if (fd < 0)
		return (-1);
	(void)close(fd);

	return (0);
}

/*
 * Apply user-specified bind mounts.
 * Called BEFORE umount of old root — src paths via OLD_ROOT.
 *
 * Note: mount(2) follows symlinks in the destination path.  The
 * reserved-path check in mount_dst_reserved() operates on the
 * literal string, not the resolved path.  A symlink in the rootfs
 * (e.g. /safe -> /proc) could bypass the check.  This is safe as
 * long as the rootfs is trusted (admin-controlled host / or a
 * signed image).  Proper rootfs support should resolve symlinks
 * before the reserved check.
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

		if (create_mountpoint(src, mounts[i].dst) != 0)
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
 *
 * Two classes:
 *   Sealed: block exact match AND children.  Mounting into
 *           /proc or /dev could shadow security-critical paths.
 *   Exact: block only the exact path.  /tmp is a tmpfs that
 *          user mounts are expected to populate (Wayland
 *          sockets, state files).
 *
 * Paths must be normalized (no double slashes, no trailing slash
 * except root "/").
 */
static int
mount_dst_reserved(const char *dst)
{
	static const char	*sealed[] = {
		"/", "/proc", "/dev", "/sys", OLD_ROOT,
	};
	static const char	*exact[] = {
		"/tmp",
	};
	const char		*p;
	size_t			 dstlen, i, len;

	/*
	 * Reject non-normalized paths.  The kernel resolves /./proc
	 * to /proc, so any dot-component or double-slash would bypass
	 * the sealed-path string comparisons below.
	 */
	if (strstr(dst, "//") != NULL)
		return (1);
	dstlen = strlen(dst);
	if (dstlen > 1 && dst[dstlen - 1] == '/')
		return (1);

	/* Reject "." and ".." path components (not substrings). */
	for (p = dst; *p != '\0'; ) {
		if (*p == '/') {
			p++;
			if (p[0] == '.' &&
			    (p[1] == '/' || p[1] == '\0'))
				return (1);
			if (p[0] == '.' && p[1] == '.' &&
			    (p[2] == '/' || p[2] == '\0'))
				return (1);
		} else {
			p++;
		}
	}

	for (i = 0; i < sizeof(sealed) / sizeof(sealed[0]); i++) {
		if (strcmp(dst, sealed[i]) == 0)
			return (1);
		len = strlen(sealed[i]);
		if (len > 1 && strncmp(dst, sealed[i], len) == 0 &&
		    dst[len] == '/')
			return (1);
	}

	for (i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
		if (strcmp(dst, exact[i]) == 0)
			return (1);
	}

	return (0);
}

/*
 * Two-phase cap drop for identity change.
 *
 * Phase 1: NO_NEW_PRIVS, clear ambient, drop bounding set.
 * After this, setuid/setgid is still possible (CAP_SETUID and
 * CAP_SETGID are in the effective set, which hasn't been zeroed).
 *
 * Phase 2: zero effective/permitted/inheritable via capset.
 * After setuid from root to non-root, the kernel auto-clears
 * the effective and permitted sets but NOT the inheritable set.
 * The explicit capset zeroes all three as defense in depth.
 */
static int
drop_caps_phase1(void)
{
	int	cap;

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

	return (0);
}

static int
drop_caps_phase2(void)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	data[2];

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
 * Drop all capabilities.  Combines phase 1 (bounding set) and
 * phase 2 (effective/permitted/inheritable) in one call.
 * Used when no identity change is needed between phases.
 */
static int
drop_caps(void)
{
	if (drop_caps_phase1() != 0)
		return (-1);
	return (drop_caps_phase2());
}

/*
 * Seccomp-BPF syscall filtering.
 *
 * Three filters for three process roles:
 *   relay  — signal relay (intermediate child)
 *   reaper — PID 1 zombie reaper
 *   app    — the target application (browser, etc.)
 *
 * Relay and reaper use SECCOMP_RET_KILL_PROCESS since they should
 * never call anything outside the allowlist.  The app filter uses
 * SECCOMP_RET_ERRNO(EPERM) because browsers probe for syscalls
 * (clone3, io_uring_setup, etc.) and expect graceful failure.
 *
 * Every filter opens with an architecture check: the compile-time
 * SECCOMP_AUDIT_ARCH must match, otherwise the process is killed.
 * On x86_64, a second check rejects x32 ABI syscall numbers.
 */

/* Guard for older kernel headers. */
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS	0x80000000U
#endif
#ifndef SECCOMP_MODE_FILTER
#define SECCOMP_MODE_FILTER		2
#endif

/* Stable ABI offsets into struct seccomp_data. */
#define SECCOMP_DATA_NR		0
#define SECCOMP_DATA_ARCH	4

/* Compile-time arch selection for the BPF arch check. */
#if defined(__x86_64__)
#define SECCOMP_AUDIT_ARCH	AUDIT_ARCH_X86_64
#define SECCOMP_X32_CHECK	1	/* reject x32 ABI via bit 30 */
#elif defined(__aarch64__)
#define SECCOMP_AUDIT_ARCH	AUDIT_ARCH_AARCH64
#define SECCOMP_X32_CHECK	0	/* no x32 ABI on aarch64 */
#else
#error "seccomp: unsupported architecture"
#endif

/* x32 ABI syscall bit (x86_64 only). */
#define X32_SYSCALL_BIT		0x40000000

/* Maximum allowed rules in a filter.  Sized for the app allowlist. */
#define SECCOMP_MAX_RULES	192
#if SECCOMP_MAX_RULES > 255
#error "SECCOMP_MAX_RULES exceeds BPF uint8_t jump offset limit"
#endif

/*
 * BPF filter overhead: preamble (arch check, load NR, optional x32
 * guard) plus epilogue (deny, allow).  Worst case is x86_64 with
 * the x32 check: 4 preamble + 2 x32 + 2 epilogue = 8.
 */
#define SECCOMP_FILTER_OVERHEAD	8

/*
 * Relay/reaper allowlist: waitpid + signal forwarding loop.
 * Both roles do the same work after seccomp is installed.
 */
static const int seccomp_relay[] = {
	SYS_wait4,
	SYS_kill,
	SYS_tgkill,
	SYS_tkill,		/* older glibc raise() uses tkill, not tgkill */
	SYS_getpid,
	SYS_gettid,
	SYS_rt_sigaction,
	SYS_rt_sigprocmask,
	SYS_rt_sigreturn,
	SYS_exit_group,
	SYS_restart_syscall,
};

/*
 * App allowlist: full Wayland + GPU + browser syscall set.
 * Notably absent: mount, ptrace, io_uring_*, bpf, perf_event_open,
 * kexec_load, add_key, keyctl, personality, pivot_root, unshare,
 * setns, settimeofday, reboot.  Blocked calls return EPERM so
 * applications that probe for newer syscalls fall back gracefully.
 *
 * Accepted risks (documented, not bugs):
 *   clone/clone3: allow CLONE_NEWUSER (browsers need it for their
 *     own sandbox).  Mitigated by host sysctl and cap drop.
 *   ioctl: blanket allow — argument filtering impractical given
 *     DRM/tty/socket diversity.  Render nodes limit DRM surface.
 *   prctl: blanket allow — dangerous ops require capabilities
 *     that are already dropped.
 */
static const int seccomp_app[] = {
	/* Memory management. */
	SYS_brk, SYS_mmap, SYS_munmap, SYS_mprotect, SYS_mremap,
	SYS_madvise, SYS_mlock, SYS_mlock2, SYS_munlock,
	SYS_memfd_create, SYS_msync,

	/* File I/O. */
	SYS_read, SYS_write, SYS_readv, SYS_writev,
	SYS_pread64, SYS_pwrite64, SYS_lseek, SYS_sendfile,

	/* File operations. */
	SYS_openat, SYS_close, SYS_fstat, SYS_newfstatat, SYS_statx,
	SYS_fcntl, SYS_dup, SYS_dup3,
	SYS_getdents64, SYS_readlinkat, SYS_statfs, SYS_fstatfs,
	SYS_ftruncate, SYS_fallocate, SYS_faccessat, SYS_faccessat2,
	SYS_unlinkat, SYS_mkdirat, SYS_renameat2, SYS_renameat,
	SYS_fchmod, SYS_fchmodat, SYS_flock, SYS_getcwd,
	SYS_chdir, SYS_fchdir, SYS_utimensat, SYS_fadvise64,
	SYS_close_range, SYS_copy_file_range, SYS_splice,
	SYS_inotify_init1, SYS_inotify_add_watch, SYS_inotify_rm_watch,

	/* Sockets.  accept exists beside accept4 on BOTH arches and
	 * glibc's accept() uses it directly — netprobe proved it. */
	SYS_socket, SYS_connect, SYS_bind, SYS_listen, SYS_accept4,
	SYS_accept, SYS_sendmsg, SYS_recvmsg, SYS_sendto, SYS_recvfrom,
	SYS_sendmmsg, SYS_recvmmsg,
	SYS_getsockname, SYS_getpeername,
	SYS_getsockopt, SYS_setsockopt, SYS_shutdown, SYS_socketpair,

	/* Event polling. */
	SYS_ppoll, SYS_epoll_create1, SYS_epoll_ctl,
	SYS_epoll_pwait, SYS_pselect6,

	/* Signals.  sigsuspend is how shells wait for job control;
	 * a terminal whose shell cannot wait is a dead terminal. */
	SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn,
	SYS_sigaltstack, SYS_kill, SYS_tgkill,
	SYS_rt_sigsuspend, SYS_rt_sigtimedwait, SYS_rt_sigpending,
	SYS_signalfd4,		/* wl_event_loop_add_signal — every
				 * wayland daemon dies at startup
				 * without it */

	/* Process management. */
	SYS_clone, SYS_clone3, SYS_execve, SYS_wait4,
	SYS_exit, SYS_exit_group,
	SYS_getpid, SYS_getppid, SYS_gettid,
	SYS_getuid, SYS_getgid, SYS_geteuid, SYS_getegid,
	SYS_set_tid_address, SYS_set_robust_list,
	SYS_sched_getaffinity, SYS_sched_yield,
	SYS_setsid, SYS_setpgid, SYS_getpgid,

	/* Time.  The POSIX timer family is how vim (E1286, seen) and
	 * every glib main loop arm timeouts; setitimer is the classic
	 * form the same programs fall back to. */
	SYS_clock_gettime, SYS_clock_getres, SYS_clock_nanosleep,
	SYS_nanosleep, SYS_gettimeofday,
	SYS_timer_create, SYS_timer_settime, SYS_timer_gettime,
	SYS_timer_getoverrun, SYS_timer_delete,
	SYS_setitimer, SYS_getitimer,

	/* Durability and links — editors fsync, sqlite (browsers)
	 * fsyncs constantly, profile locks are symlinks. */
	SYS_fsync, SYS_fdatasync, SYS_syncfs, SYS_sync_file_range,
	SYS_symlinkat, SYS_linkat,

	/*
	 * Identity syscalls.  With every capability dropped and
	 * NO_NEW_PRIVS set, the kernel lets these only shed within the
	 * session uid — they cannot escalate — and browsers' sandbox
	 * helpers (chromium's zygote) die at startup without them.
	 * Docker's default profile draws the same line.
	 */
	SYS_capget, SYS_capset,
	SYS_setuid, SYS_setgid, SYS_setreuid, SYS_setregid,
	SYS_setresuid, SYS_setresgid, SYS_setgroups,
	SYS_setfsuid, SYS_setfsgid,

	/* Read-only identity and metadata queries.  getgroups is the
	 * one loksh dies without — a terminal whose shell is loksh
	 * comes up black. */
	SYS_getresuid, SYS_getresgid, SYS_getgroups,
	SYS_getxattr, SYS_lgetxattr, SYS_fgetxattr,
	SYS_listxattr, SYS_llistxattr, SYS_flistxattr,
	SYS_membarrier,

	/* IPC primitives. */
	SYS_pipe2, SYS_eventfd2,
	SYS_timerfd_create, SYS_timerfd_settime, SYS_timerfd_gettime,

	/* Miscellaneous. */
	SYS_ioctl, SYS_prctl, SYS_futex, SYS_getrandom,
	SYS_uname, SYS_sysinfo, SYS_umask,
	SYS_getrlimit, SYS_prlimit64, SYS_getrusage,
	SYS_setpriority, SYS_getpriority,
	SYS_rseq, SYS_restart_syscall,
	SYS_seccomp,		/* browsers use seccomp(2) with TSYNC */

	/*
	 * Legacy aliases that exist only on some architectures —
	 * x86_64 glibc still emits these where aarch64 glibc has only
	 * the modern form.  arch_prctl is the hard one: the dynamic
	 * linker sets up TLS with it, so without it every exec'd
	 * binary on x86_64 dies before main().
	 */
#ifdef SYS_arch_prctl
	SYS_arch_prctl,
#endif
#ifdef SYS_open
	SYS_open,
#endif
#ifdef SYS_access
	SYS_access,
#endif
#ifdef SYS_stat
	SYS_stat,
#endif
#ifdef SYS_lstat
	SYS_lstat,
#endif
#ifdef SYS_readlink
	SYS_readlink,
#endif
#ifdef SYS_mkdir
	SYS_mkdir,
#endif
#ifdef SYS_unlink
	SYS_unlink,
#endif
#ifdef SYS_rename
	SYS_rename,
#endif
#ifdef SYS_chmod
	SYS_chmod,
#endif
#ifdef SYS_dup2
	SYS_dup2,
#endif
#ifdef SYS_pipe
	SYS_pipe,
#endif
#ifdef SYS_poll
	SYS_poll,
#endif
#ifdef SYS_select
	SYS_select,
#endif
#ifdef SYS_epoll_wait
	SYS_epoll_wait,
#endif
#ifdef SYS_epoll_create
	SYS_epoll_create,
#endif
#ifdef SYS_signalfd
	SYS_signalfd,
#endif
#ifdef SYS_eventfd
	SYS_eventfd,
#endif
#ifdef SYS_inotify_init
	SYS_inotify_init,
#endif
#ifdef SYS_getdents
	SYS_getdents,
#endif
#ifdef SYS_getpgrp
	SYS_getpgrp,
#endif
#ifdef SYS_alarm
	SYS_alarm,
#endif
#ifdef SYS_symlink
	SYS_symlink,
#endif
#ifdef SYS_link
	SYS_link,
#endif
#ifdef SYS_time
	SYS_time,
#endif
#ifdef SYS_vfork
	/*
	 * Raw vfork exists on x86_64 and Void's toolchain emits it
	 * (signify's chain under the VMM: "Cannot fork", EPERM from
	 * this filter, one strace line to find it).  A vfork child
	 * shares nothing an allowed clone+execve doesn't.
	 */
	SYS_vfork,
#endif
};

/* Named element counts — avoids repeating sizeof at each call site. */
#define NSECCOMP_RELAY	\
	(int)(sizeof(seccomp_relay) / sizeof(seccomp_relay[0]))
#define NSECCOMP_APP	\
	(int)(sizeof(seccomp_app) / sizeof(seccomp_app[0]))

_Static_assert(sizeof(seccomp_relay) / sizeof(seccomp_relay[0])
    <= SECCOMP_MAX_RULES, "seccomp_relay exceeds SECCOMP_MAX_RULES");
_Static_assert(sizeof(seccomp_app) / sizeof(seccomp_app[0])
    <= SECCOMP_MAX_RULES, "seccomp_app exceeds SECCOMP_MAX_RULES");

/*
 * Install a seccomp-BPF allowlist filter.
 *
 * Build a BPF program that:
 *   1. Checks arch matches the compile-time target (kills on mismatch)
 *   2. On x86_64: rejects x32 ABI syscalls (bit 30 set)
 *   3. Allows each syscall in the list
 *   4. Returns deny_action for anything else
 *
 * Requires NO_NEW_PRIVS (set in drop_caps_phase1).
 */
static int
seccomp_install(const int *allowlist, int nrules, uint32_t deny_action)
{
	struct sock_filter	filter[SECCOMP_MAX_RULES + SECCOMP_FILTER_OVERHEAD];
	struct sock_fprog	prog;
	int			i, off;

	if (nrules <= 0 || nrules > SECCOMP_MAX_RULES)
		return (-1);

	/* Check architecture — reject wrong ABI. */
	filter[0] = (struct sock_filter)
	    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, SECCOMP_DATA_ARCH);
	filter[1] = (struct sock_filter)
	    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SECCOMP_AUDIT_ARCH, 1, 0);
	filter[2] = (struct sock_filter)
	    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);

	filter[3] = (struct sock_filter)
	    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, SECCOMP_DATA_NR);

	off = 4;

#if SECCOMP_X32_CHECK
	/* Reject x32 ABI (syscall numbers with bit 30 set). */
	filter[off] = (struct sock_filter)
	    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, X32_SYSCALL_BIT, 0, 1);
	filter[off + 1] = (struct sock_filter)
	    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
	off += 2;
#endif

	for (i = 0; i < nrules; i++) {
		filter[off + i] = (struct sock_filter)
		    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
		    (uint32_t)allowlist[i], nrules - i, 0);
	}

	filter[off + nrules] = (struct sock_filter)
	    BPF_STMT(BPF_RET | BPF_K, deny_action);

	filter[off + nrules + 1] = (struct sock_filter)
	    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

	prog.len = (unsigned short)(off + nrules + 2);
	prog.filter = filter;

	if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
		return (-1);

	return (0);
}

/*
 * Validate mount entries in a session config.
 */
static int
validate_mounts(const struct session_config *cfg, char *errbuf, size_t errlen)
{
	int	i, j;

	for (i = 0; i < cfg->nmounts; i++) {
		if (cfg->mounts[i].src == NULL ||
		    cfg->mounts[i].src[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] src is empty", i);
			return (-1);
		}
		if (cfg->mounts[i].src[0] != '/') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] src must be absolute: %s",
				    i, cfg->mounts[i].src);
			return (-1);
		}
		if (cfg->mounts[i].dst == NULL ||
		    cfg->mounts[i].dst[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst is empty", i);
			return (-1);
		}
		if (cfg->mounts[i].dst[0] != '/') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst must be absolute: %s",
				    i, cfg->mounts[i].dst);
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
		/* Reject duplicate destinations (mount stacking). */
		for (j = 0; j < i; j++) {
			if (strcmp(cfg->mounts[i].dst,
			    cfg->mounts[j].dst) == 0) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen,
					    "mount[%d] duplicate dst: %s",
					    i, cfg->mounts[i].dst);
				return (-1);
			}
		}
	}

	return (0);
}

/*
 * Validate session name characters.  Names are used as directory
 * names in the cgroup hierarchy — reject anything that could
 * allow path traversal.
 */
static int
validate_session_name(const char *name)
{
	const char	*p;

	if (name == NULL)
		return (-1);

	/* Reject names starting with '.' (covers "." and ".."). */
	if (name[0] == '.')
		return (-1);

	/* Reject slashes — name must be a single path component. */
	for (p = name; *p != '\0'; p++) {
		if (*p == '/')
			return (-1);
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

	if (validate_session_name(cfg->name) != 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "name contains invalid characters");
		return (-1);
	}

	if (cfg->rootfs == NULL || cfg->rootfs[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "rootfs is empty");
		return (-1);
	}

	if (cfg->rootfs[0] != '/') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "rootfs must be absolute");
		return (-1);
	}

	if (strlen(cfg->rootfs) >= SESSION_PATH_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "rootfs path too long");
		return (-1);
	}

	/*
	 * Rootfs sanity check: if the directory exists and is not "/",
	 * it should contain /bin or /usr/bin.  This catches wrong paths
	 * and empty directories at config time.  Skip the check when the
	 * directory doesn't exist yet -- it might be created between
	 * validation and launch.
	 */
	if (strcmp(cfg->rootfs, "/") != 0) {
		struct stat	st;
		char		probe[SESSION_PATH_MAX];
		int		have_bin;

		have_bin = 0;
		if (lstat(cfg->rootfs, &st) == 0 && S_ISDIR(st.st_mode)) {
			if (snprintf(probe, sizeof(probe), "%s/usr/bin",
			    cfg->rootfs) < (int)sizeof(probe) &&
			    stat(probe, &st) == 0 && S_ISDIR(st.st_mode))
				have_bin = 1;
			if (!have_bin &&
			    snprintf(probe, sizeof(probe), "%s/bin",
			    cfg->rootfs) < (int)sizeof(probe) &&
			    stat(probe, &st) == 0 && S_ISDIR(st.st_mode))
				have_bin = 1;
			if (!have_bin) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen,
					    "rootfs %s: no /bin or /usr/bin",
					    cfg->rootfs);
				return (-1);
			}
		}
	}

	if (cfg->daemon_path == NULL || cfg->daemon_path[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "daemon_path is empty");
		return (-1);
	}

	/*
	 * socket_path is unused — bus mode passes the fd via
	 * socketpair, not a named socket.  Kept in the struct
	 * for potential future use but not validated.
	 */

	if (cfg->argv != NULL) {
		int	ei;

		if (cfg->nenvp < 0 || cfg->nenvp > SESSION_ENV_MAX) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "nenvp out of range: %d", cfg->nenvp);
			return (-1);
		}
		for (ei = 0; ei < cfg->nenvp; ei++) {
			if (cfg->envp[ei] == NULL) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen,
					    "envp[%d] is NULL", ei);
				return (-1);
			}
		}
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

	/*
	 * Identity change: run_gid must be set when run_uid is set.
	 * Leaving run_gid at 0 would keep gid root.
	 */
	if (cfg->run_uid != 0 && cfg->run_gid == 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "run_gid must be set when run_uid is set");
		return (-1);
	}

	if (cfg->seccomp < SESSION_SECCOMP_NONE ||
	    cfg->seccomp > SESSION_SECCOMP_BASIC) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "invalid seccomp policy: %d", cfg->seccomp);
		return (-1);
	}

	if (cfg->kind != SESSION_KIND_DAEMON &&
	    cfg->kind != SESSION_KIND_VM) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "invalid session kind: %d", cfg->kind);
		return (-1);
	}

	/* A VM speaks only the bus: custom argv has no meaning. */
	if (cfg->kind == SESSION_KIND_VM && cfg->argv != NULL) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "vm sessions take no argv");
		return (-1);
	}

	/* Cgroup resource limits validation. */

	if (cfg->cg_cpu_max > SESSION_CPU_MAX_PCT) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cg_cpu_max out of range: %u",
			    cfg->cg_cpu_max);
		return (-1);
	}

	if (cfg->cg_cpu_weight > SESSION_CPU_WEIGHT_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cg_cpu_weight out of range: %u",
			    cfg->cg_cpu_weight);
		return (-1);
	}
	if (cfg->cg_mem_high != 0 && cfg->cg_mem_max != 0 &&
	    cfg->cg_mem_high > cfg->cg_mem_max) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cg_mem_high exceeds cg_mem_max");
		return (-1);
	}

	return (validate_mounts(cfg, errbuf, errlen));
}

/* Exit code for "killed by signal N" per POSIX convention. */
#define SIG_EXIT_BASE		128

/* Signals forwarded between relay/reaper layers. */
static const int fwd_signals[] = {
	SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2
};
#define NFWD_SIGNALS	(sizeof(fwd_signals) / sizeof(fwd_signals[0]))

/*
 * Block the forwarded signal set.  Used before fork so the child
 * can install handlers before any signal arrives.  If oldmask is
 * non-NULL, the previous signal mask is stored there.
 */
static void
block_fwd_signals(sigset_t *oldmask)
{
	sigset_t	set;
	size_t		i;

	sigemptyset(&set);
	for (i = 0; i < NFWD_SIGNALS; i++)
		sigaddset(&set, fwd_signals[i]);
	(void)sigprocmask(SIG_BLOCK, &set, oldmask);
}

/*
 * Install a signal handler for all forwarded signals and restore
 * the signal mask.
 *
 * sa_flags is deliberately 0 (no SA_RESTART).  This is load-bearing:
 * the relay and reaper both block in waitpid(-1).  Without SA_RESTART,
 * signal delivery causes waitpid to return EINTR, which the loop
 * retries.  With SA_RESTART, waitpid would silently restart and the
 * caller could miss a child exit if SIGCHLD arrives during the
 * handler.  Do not add SA_RESTART.
 */
static void
install_fwd_handlers(void (*handler)(int), const sigset_t *oldmask)
{
	struct sigaction	sa;
	size_t			i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	for (i = 0; i < NFWD_SIGNALS; i++)
		(void)sigaction(fwd_signals[i], &sa, NULL);

	(void)sigprocmask(SIG_SETMASK, oldmask, NULL);
}

/*
 * Propagate a child's exit status.  For normal exit, call _exit
 * with the child's code.  For signal death, re-raise the signal
 * so the parent sees the correct wait status.
 */
static void __attribute__((__noreturn__))
propagate_exit(int status, int fallback)
{
	int	termsig;

	if (WIFEXITED(status))
		_exit(WEXITSTATUS(status));
	if (WIFSIGNALED(status)) {
		termsig = WTERMSIG(status);
		signal(termsig, SIG_DFL);
		raise(termsig);
		_exit(SIG_EXIT_BASE + termsig);
	}
	_exit(fallback);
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
 *
 * oldmask is the signal mask to restore after handlers are
 * installed, closing the window between fork and handler setup.
 */
static void __attribute__((__noreturn__))
relay_and_exit(pid_t child, const sigset_t *oldmask)
{
	int	status;

	relay_child_pid = child;
	install_fwd_handlers(relay_signal, oldmask);

	for (;;) {
		if (waitpid(child, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			_exit(SESSION_EXIT_FORK);
		}
		break;
	}
	propagate_exit(status, SESSION_EXIT_FORK);
	/* NOTREACHED */
}

/* Forward declaration; defined after close_fds_above(). */
static void __attribute__((__noreturn__))
child_exec(const struct session_config *cfg, pid_t launcher);

/*
 * Signal forwarding for the PID 1 reaper.
 * Same pattern as relay_signal() but in the grandchild's address
 * space (separate process after fork, so the global is independent).
 */
static volatile sig_atomic_t	reaper_app_pid;

static void
reaper_signal(int sig)
{
	if (reaper_app_pid > 0)
		kill(reaper_app_pid, sig);
}

/*
 * PID 1 reaper: fork the actual application as a child, then
 * enter a waitpid loop that reaps both the app and any orphaned
 * descendants.  Without this, programs that double-fork (browsers,
 * daemons) would leave zombies because PID 1 never called waitpid.
 *
 * The great-grandchild calls child_exec() and becomes the target
 * application.  This process (PID 1) stays alive forwarding signals
 * and reaping until the app exits.
 */
static void __attribute__((__noreturn__))
reaper_exec(const struct session_config *cfg, const sigset_t *oldmask)
{
	pid_t	pid;
	int	status;

	block_fwd_signals(NULL);

	pid = fork();
	if (pid < 0)
		_exit(SESSION_EXIT_REAPER);
	if (pid == 0) {
		/* Great-grandchild: the actual application. */
		(void)sigprocmask(SIG_SETMASK, oldmask, NULL);
		child_exec(cfg, 0);
		/* NOTREACHED */
	}

	/*
	 * PID 1 reaper.  It only needs waitpid(2) and kill(2) on its own
	 * children, so it takes the session's identity, then no caps.
	 *
	 * Then the parent-death signal.  The relay is this process's
	 * parent, and kill -9 on the relay — the session's host pid —
	 * is the one signal no relay can forward: PID 1 must die with
	 * it, and PID 1 dying takes the whole namespace, so no container
	 * outlives its pid and the compositor gets the bus EOF that is
	 * its only truth.  A parent-death signal is a kill(2) like any
	 * other: the relay runs as the session uid, so this must too,
	 * and the signal is set after the identity change, which would
	 * clear it.  Before seccomp, which forbids prctl.
	 */
	if (cfg->run_uid != 0) {
		if (drop_caps_phase1() != 0)
			_exit(SESSION_EXIT_CAPS);
		if (setgroups(0, NULL) != 0 ||
		    setgid(cfg->run_gid) != 0 ||
		    setuid(cfg->run_uid) != 0)
			_exit(SESSION_EXIT_SETID);
		if (drop_caps_phase2() != 0)
			_exit(SESSION_EXIT_CAPS);
	} else {
		if (drop_caps() != 0)
			_exit(SESSION_EXIT_CAPS);
	}
	/* No getppid() recheck: PID-ns getppid() reads 0 — see the
	 * first arm in child_setup(). */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
		_exit(SESSION_EXIT_PDEATH);
	if (cfg->seccomp != SESSION_SECCOMP_NONE) {
		if (seccomp_install(seccomp_relay, NSECCOMP_RELAY,
		    SECCOMP_RET_KILL_PROCESS) != 0)
			_exit(SESSION_EXIT_SECCOMP);
	}

	reaper_app_pid = pid;
	install_fwd_handlers(reaper_signal, oldmask);

	/*
	 * Reap loop: wait for any child.  When the app exits, break.
	 * All other exits are orphaned descendants being reaped.
	 */
	for (;;) {
		pid = waitpid(-1, &status, 0);
		if (pid < 0) {
			if (errno == EINTR)
				continue;
			_exit(SESSION_EXIT_REAPER);
		}
		if (pid == reaper_app_pid)
			break;
		/* Reaped an orphan; continue. */
	}

	propagate_exit(status, SESSION_EXIT_REAPER);
	/* NOTREACHED */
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
 * Writable mount paths exempt from the read-only remount.
 * These are our own mounts (tmpfs, procfs, devpts), not host
 * bind mounts.
 */
static const char *rw_exempt[] = {
	"/proc",
	"/tmp",
	"/dev",
	"/dev/pts",
	"/dev/shm",
};
#define N_RW_EXEMPT	(sizeof(rw_exempt) / sizeof(rw_exempt[0]))

/* Limits for remount_recursive_ro mountinfo parsing. */
#define MOUNTINFO_BUFSZ		65536
#define MOUNTINFO_MAX		1024

/*
 * Remount all host bind mounts read-only by walking
 * /proc/self/mountinfo.  Skips our own writable mounts
 * (tmpfs, procfs, devpts) and user-specified RW bind mounts.
 *
 * A single MS_REMOUNT|MS_RDONLY|MS_BIND on "/" only affects the
 * root mount itself — nested mounts from the recursive bind of
 * the host rootfs keep their original read-write state.  Walking
 * mountinfo and remounting each individually is the proven approach
 * used by runc and bubblewrap.
 *
 * Must be called after /proc is mounted.
 */
static int
remount_recursive_ro(const struct session_config *cfg)
{
	char	*mpoints[MOUNTINFO_MAX];
	char	*line, *end, *p, *mp;
	size_t	 i;
	ssize_t	 r;
	int	 fd, j, n, total, skip;
	char	 buf[MOUNTINFO_BUFSZ];

	fd = open("/proc/self/mountinfo", O_RDONLY);
	if (fd < 0)
		return (-1);

	/* Read entire mountinfo; loop until EOF or buffer full. */
	total = 0;
	while (total < (int)sizeof(buf) - 1) {
		r = read(fd, buf + total, sizeof(buf) - 1 - total);
		if (r < 0) {
			(void)close(fd);
			return (-1);
		}
		if (r == 0)
			break;
		total += (int)r;
	}
	(void)close(fd);

	if (total <= 0)
		return (-1);

	/* Detect truncation: mountinfo didn't fit in buffer. */
	if (total == (int)sizeof(buf) - 1)
		return (-1);
	buf[total] = '\0';

	/* Parse mount points from mountinfo. */
	n = 0;
	line = buf;
	while (line != NULL && *line != '\0' && n < MOUNTINFO_MAX) {
		end = strchr(line, '\n');
		if (end != NULL)
			*end = '\0';

		/*
		 * mountinfo format:
		 * id parent major:minor root mount_point ...
		 * Skip to the 5th field (mount_point).
		 */
		p = line;
		for (j = 0; j < 4 && *p != '\0'; j++) {
			while (*p != '\0' && *p != ' ')
				p++;
			while (*p == ' ')
				p++;
		}
		mp = p;
		while (*p != '\0' && *p != ' ')
			p++;
		*p = '\0';

		mpoints[n++] = mp;
		line = (end != NULL) ? end + 1 : NULL;
	}

	/* Detect array overflow. */
	if (n == MOUNTINFO_MAX && line != NULL && *line != '\0')
		return (-1);

	/*
	 * Remount leaf-first (reverse order) so children are
	 * made read-only before parents.
	 */
	for (j = n - 1; j >= 0; j--) {
		/* Skip our own writable mounts. */
		skip = 0;
		for (i = 0; i < N_RW_EXEMPT; i++) {
			if (strcmp(mpoints[j], rw_exempt[i]) == 0) {
				skip = 1;
				break;
			}
		}
		if (skip)
			continue;

		/* Skip render node bind mounts under /dev/dri/. */
		if (strncmp(mpoints[j], "/dev/dri/", 9) == 0)
			continue;

		/* Skip user-specified writable mounts. */
		for (i = 0; i < (size_t)cfg->nmounts; i++) {
			if (cfg->mounts[i].flags == SESSION_MOUNT_RW &&
			    strcmp(mpoints[j], cfg->mounts[i].dst) == 0) {
				skip = 1;
				break;
			}
		}
		if (skip)
			continue;

		/*
		 * Remount read-only.  Non-bind mounts (our tmpfs,
		 * procfs) fail with EINVAL — that's expected.
		 * Stale mount points (host mounts shadowed by our
		 * overlay, e.g. /dev/shm after we mount tmpfs on
		 * /dev) fail with ENOENT — also expected.
		 */
		if (mount(NULL, mpoints[j], NULL,
		    MS_REMOUNT | MS_RDONLY | MS_BIND |
		    MS_NOSUID | MS_NODEV, NULL) != 0 &&
		    errno != EINVAL && errno != ENOENT)
			return (-1);
	}

	return (0);
}

/*
 * Post-pivot mount setup: /proc, /tmp, /dev, GPU, user mounts,
 * detach old root, remount read-only, set hostname.
 * Called in the grandchild after pivot_root.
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

	/*
	 * Mount /sys read-only.  Browsers (Chromium, Firefox) probe
	 * /sys/devices for GPU enumeration and PCI bus info.  Without
	 * it they crash or fall into error storms.
	 *
	 * EBUSY: rootfs="/" inherits the host's sysfs via the
	 * bind-mount — already present, nothing to do.
	 */
	if (mkdir("/sys", 0555) != 0 && errno != EEXIST)
		return (-1);
	if (mount("sysfs", "/sys", "sysfs",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY, NULL) != 0 &&
	    errno != EBUSY)
		return (-1);

	/* Mount /tmp — 512m for browser caches, profiles, crash dumps. */
	if (mkdir("/tmp", 01777) != 0 && errno != EEXIST)
		return (-1);
	if (mount("tmpfs", "/tmp", "tmpfs",
	    MS_NOSUID | MS_NODEV, "size=512m") != 0)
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

	/*
	 * Remount all host bind mounts read-only.  Walks
	 * /proc/self/mountinfo to catch nested mounts that a
	 * single remount of "/" would miss.
	 */
	if (remount_recursive_ro(cfg) != 0)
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
	const char	*rootfs;
	char		 oldroot[SESSION_PATH_MAX];
	char		 staging[SESSION_PATH_MAX];

	/*
	 * Make all mounts private so changes don't propagate
	 * to the host.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return (-1);

	rootfs = cfg->rootfs;

	/*
	 * pivot_root(2) rejects new_root="/".  When the caller
	 * wants to use the host root as rootfs, bind-mount it
	 * to a random staging directory and pivot from there.
	 * mkdtemp avoids TOCTOU on a predictable path.
	 */
	if (strcmp(rootfs, "/") == 0) {
		if (snprintf_safe(staging, sizeof(staging),
		    "/tmp/.session_XXXXXX") != 0)
			return (-1);
		if (mkdtemp(staging) == NULL)
			return (-1);
		if (mount("/", staging, NULL,
		    MS_BIND | MS_REC, NULL) != 0) {
			(void)rmdir(staging);
			return (-1);
		}
		rootfs = staging;
	} else {
		/* Bind-mount rootfs onto itself so pivot_root works. */
		if (mount(rootfs, rootfs, NULL,
		    MS_BIND | MS_REC, NULL) != 0)
			return (-1);
	}

	if (chdir(rootfs) != 0)
		return (-1);

	/* Create old_root mountpoint inside the new rootfs. */
	if (snprintf_safe(oldroot, sizeof(oldroot), "%s/.old_root",
	    rootfs) != 0)
		return (-1);
	if (mkdir(oldroot, 0700) != 0 && errno != EEXIST)
		return (-1);

	if (do_pivot_root(rootfs, oldroot) != 0)
		return (-1);

	if (chdir("/") != 0)
		return (-1);

	return (setup_rootfs_inner(cfg));
}

/*
 * Harden and exec the target.  Called in the grandchild after
 * rootfs setup.  Never returns.
 *
 * Bus mode (argv == NULL): exec daemon_path with "-f <bus_fd>".
 * Custom mode (argv != NULL): exec daemon_path with caller's argv/envp.
 */
static void __attribute__((__noreturn__))
child_exec(const struct session_config *cfg, pid_t launcher)
{
	char		*full_envp[SESSION_ENV_MAX + 4];
	char		*bus_argv[4];
	sigset_t	 empty;
	int		 bus_fd, fd, flags, i, ei;
	char		 fdarg[] = "-f";
	char		 fdstr[16];
	char		 pathenv[] = "PATH=/usr/bin:/bin:/usr/local/bin";
	char		 xdgenv[] = "XDG_RUNTIME_DIR=/tmp";

	/*
	 * Drop capabilities and optionally change identity.
	 *
	 * Two-phase when run_uid is set: drop bounding set first
	 * (requires CAP_SETPCAP), then clear supplementary groups
	 * and setgid/setuid (requires CAP_SETGID/CAP_SETUID),
	 * then zero remaining capability sets.
	 *
	 * After setuid from root to non-root, the kernel auto-clears
	 * the effective and permitted sets but NOT the inheritable
	 * set.  The explicit capset in phase 2 zeroes all three.
	 */
	if (cfg->run_uid != 0) {
		if (drop_caps_phase1() != 0)
			_exit(SESSION_EXIT_CAPS);
		/*
		 * A VM session IS the kvm consumer: /dev/kvm is
		 * group-gated on sane hosts, and clearing every
		 * supplementary group strips the one this kind
		 * exists to use.  Keep exactly kvm, nothing else;
		 * daemons keep the empty set.  No kvm group on the
		 * host degrades to the empty set and the VMM fails
		 * closed at open(2), with the honest errno.
		 */
		if (cfg->kind == SESSION_KIND_VM) {
			struct group	*gr;
			gid_t		 kg;

			gr = getgrnam("kvm");
			if (gr != NULL) {
				kg = gr->gr_gid;
				if (setgroups(1, &kg) != 0)
					_exit(SESSION_EXIT_SETID);
			} else if (setgroups(0, NULL) != 0) {
				_exit(SESSION_EXIT_SETID);
			}
		} else if (setgroups(0, NULL) != 0) {
			_exit(SESSION_EXIT_SETID);
		}
		if (setgid(cfg->run_gid) != 0 ||
		    setuid(cfg->run_uid) != 0)
			_exit(SESSION_EXIT_SETID);
		if (drop_caps_phase2() != 0)
			_exit(SESSION_EXIT_CAPS);
	} else {
		if (drop_caps() != 0)
			_exit(SESSION_EXIT_CAPS);
	}

	/*
	 * A VM session has no PID-1 reaper above it, so the VMM
	 * carries its own parent-death signal: armed after the
	 * identity change that would clear it, before seccomp, and
	 * it survives the execve below.  A parent that died before
	 * the arm never delivers — the getppid() recheck closes
	 * that window.
	 */
	if (cfg->kind == SESSION_KIND_VM) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
			_exit(SESSION_EXIT_PDEATH);
		if (getppid() != launcher)
			_exit(SESSION_EXIT_PDEATH);
	}

	if (cfg->seccomp != SESSION_SECCOMP_NONE) {
		if (seccomp_install(seccomp_app, NSECCOMP_APP,
		    SECCOMP_RET_ERRNO | EPERM) != 0)
			_exit(SESSION_EXIT_SECCOMP);
	}

	if (cfg->argv != NULL) {
		/*
		 * Custom exec mode.  Close all fds above stderr;
		 * the bus fd is not passed to custom-mode targets.
		 */
		close_fds_above(STDERR_FILENO);

		/* Reset signal mask before exec. */
		sigemptyset(&empty);
		(void)sigprocmask(SIG_SETMASK, &empty, NULL);

		/* Build envp: PATH + XDG_RUNTIME_DIR, then caller's.
		 * Skip caller duplicates of PATH/XDG_RUNTIME_DIR to
		 * avoid ambiguity on non-glibc (POSIX allows any match
		 * for duplicate keys). */
		ei = 0;
		full_envp[ei++] = pathenv;
		full_envp[ei++] = xdgenv;
		for (i = 0; i < cfg->nenvp && i < SESSION_ENV_MAX; i++) {
			if (strncmp(cfg->envp[i], "PATH=", 5) == 0)
				continue;
			if (strncmp(cfg->envp[i], "XDG_RUNTIME_DIR=", 17) == 0)
				continue;
			full_envp[ei++] = (char *)cfg->envp[i];
		}
		full_envp[ei] = NULL;

		execve(cfg->daemon_path, (char *const *)cfg->argv,
		    full_envp);
		_exit(SESSION_EXIT_EXEC);
	}

	/*
	 * Bus mode: close all fds except the bus fd.
	 * Compositor fds (DRM, GPU, Wayland) must not leak
	 * into the namespace.
	 */
	bus_fd = cfg->bus_fd;
	for (fd = 3; fd < bus_fd; fd++)
		(void)close(fd);
	close_fds_above(bus_fd);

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

	/* Bus mode: daemon_path -f <bus_fd>. */
	if (snprintf_safe(fdstr, sizeof(fdstr), "%d", bus_fd) != 0)
		_exit(SESSION_EXIT_FDSETUP);

	bus_argv[0] = (char *)cfg->daemon_path;
	bus_argv[1] = fdarg;
	bus_argv[2] = fdstr;
	bus_argv[3] = NULL;

	/*
	 * Build envp: PATH and XDG_RUNTIME_DIR first, then caller's
	 * env vars.  The session daemon needs XDG_RUNTIME_DIR to create
	 * its Wayland socket — inside the container, /tmp is a fresh
	 * tmpfs and is the natural location.
	 */
	ei = 0;
	full_envp[ei++] = pathenv;
	full_envp[ei++] = xdgenv;
	for (i = 0; i < cfg->nenvp && i < SESSION_ENV_MAX; i++) {
		if (strncmp(cfg->envp[i], "PATH=", 5) == 0)
			continue;
		if (strncmp(cfg->envp[i], "XDG_RUNTIME_DIR=", 17) == 0)
			continue;
		full_envp[ei++] = (char *)cfg->envp[i];
	}
	full_envp[ei] = NULL;

	execve(cfg->daemon_path, bus_argv, full_envp);
	_exit(SESSION_EXIT_EXEC);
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
 *
 * The grandchild is PID 1 in the namespace and acts as a minimal
 * init/reaper via reaper_exec().  It forks the actual application
 * as a great-grandchild, then enters a waitpid(-1) loop to reap
 * orphaned descendants from programs that double-fork.
 */
static void __attribute__((__noreturn__))
child_setup(const struct session_config *cfg, int sync_fd)
{
	sigset_t	old;
	pid_t		pid, launcher;
	int		clone_flags;

	/*
	 * Wait for the parent to finish cgroup setup.  The parent
	 * writes one byte on success; EOF (read returns 0) means
	 * cgroup setup failed and we must exit.  The read must
	 * happen before unshare so the child is in the cgroup
	 * before entering the new cgroup namespace.
	 */
	if (sync_fd >= 0) {
		ssize_t	 n;
		char	 byte;

		for (;;) {
			n = read(sync_fd, &byte, 1);
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		(void)close(sync_fd);
		if (n != 1)
			_exit(SESSION_EXIT_CGROUP);
	}

	launcher = getppid();

	/*
	 * A VM session: the guest is the jail, so no PID/mount
	 * namespaces, no double fork, no reaper.  The network policy
	 * still binds, though — an escaped guest must find the netns
	 * the config promised, never the host's — so the one
	 * namespace a VM does get is netns, while still privileged.
	 * The bus fd crosses namespaces untouched.  Then
	 * child_exec()'s bus mode is exactly the recipe — identity,
	 * caps, fd hygiene, parent-death signal, seccomp, exec
	 * swm-vmm -f <fd> — so monitor death takes the VMM the way
	 * PID 1's death takes a container.
	 */
	if (cfg->kind == SESSION_KIND_VM) {
		if (cfg->net != SESSION_NET_HOST) {
			if (unshare(CLONE_NEWNET) != 0)
				_exit(SESSION_EXIT_UNSHARE);
			if (cfg->net == SESSION_NET_LOOPBACK &&
			    setup_loopback() != 0)
				_exit(SESSION_EXIT_NET);
		}
		child_exec(cfg, launcher);
		/* NOTREACHED */
	}

	clone_flags = CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS |
	    CLONE_NEWIPC | CLONE_NEWCGROUP;
	if (cfg->net != SESSION_NET_HOST)
		clone_flags |= CLONE_NEWNET;

	if (unshare(clone_flags) != 0)
		_exit(SESSION_EXIT_UNSHARE);

	/*
	 * A fresh netns has lo DOWN; loopback mode is only loopback
	 * if someone raises it.  Done here while still privileged.
	 */
	if (cfg->net == SESSION_NET_LOOPBACK && setup_loopback() != 0)
		_exit(SESSION_EXIT_NET);

	/*
	 * Block relay-forwarded signals before forking so the
	 * intermediate child can install handlers before any
	 * signal arrives.
	 */
	block_fwd_signals(&old);

	/*
	 * Fork to enter the new PID namespace as PID 1.
	 * The intermediate child stays alive to relay signals
	 * and exit status.
	 */
	pid = fork();
	if (pid < 0)
		_exit(SESSION_EXIT_FORK);
	if (pid > 0) {
		/*
		 * Intermediate relay: close leaked compositor fds,
		 * drop privileges.  When identity change is configured,
		 * change uid/gid to match the grandchild so signal
		 * delivery works without CAP_KILL.
		 */
		close_fds_above(STDERR_FILENO);
		if (chdir("/") != 0)
			_exit(SESSION_EXIT_CHDIR);
		if (cfg->run_uid != 0) {
			if (drop_caps_phase1() != 0)
				_exit(SESSION_EXIT_CAPS);
			if (setgroups(0, NULL) != 0 ||
			    setgid(cfg->run_gid) != 0 ||
			    setuid(cfg->run_uid) != 0)
				_exit(SESSION_EXIT_SETID);
			if (drop_caps_phase2() != 0)
				_exit(SESSION_EXIT_CAPS);
		} else {
			if (drop_caps() != 0)
				_exit(SESSION_EXIT_CAPS);
		}
		/*
		 * The launcher dying must cascade: the relay dies with
		 * the compositor or monitor, the reaper dies with the
		 * relay, PID 1 takes the namespace.  Same rule as the
		 * reaper's: armed after the identity change that would
		 * clear it, before seccomp forbids prctl.  A launcher
		 * already dead never delivers — recheck.
		 */
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
			_exit(SESSION_EXIT_PDEATH);
		if (getppid() != launcher)
			_exit(SESSION_EXIT_PDEATH);
		if (cfg->seccomp != SESSION_SECCOMP_NONE) {
			if (seccomp_install(seccomp_relay, NSECCOMP_RELAY,
			    SECCOMP_RET_KILL_PROCESS) != 0)
				_exit(SESSION_EXIT_SECCOMP);
		}
		relay_and_exit(pid, &old);
		/* NOTREACHED */
	}

	/*
	 * Grandchild: PID 1 in the new namespace.  Death containment
	 * is armed as the first instruction: if the relay is killed
	 * before reaper_exec() re-arms this after the identity change,
	 * PID 1 must still die with it, or the namespace outlives its
	 * host pid with nobody left to tell the compositor.  The
	 * microseconds before this prctl are covered by the launcher's
	 * unconditional cgroup: session_cleanup() writes cgroup.kill.
	 * No getppid() recheck here: PID 1's parent lives outside
	 * this PID namespace, so getppid() reads 0 whether the relay
	 * is alive or dead — the arm-after-death sliver stays with
	 * the cgroup.kill backstop.
	 */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
		_exit(SESSION_EXIT_PDEATH);

	/*
	 * Close all inherited fds except the bus fd.  Move the bus
	 * fd to fd 3 (lowest slot above stderr) so close_fds_above
	 * can wipe everything else.  This prevents compositor fds
	 * (DRM, GPU, Wayland) from leaking into the namespace while
	 * keeping the bus channel alive for child_exec().
	 */
	{
		int	bfd = cfg->bus_fd;

		if (bfd != 3) {
			if (dup2(bfd, 3) < 0)
				_exit(SESSION_EXIT_FDSETUP);
			(void)close(bfd);
		}
		/* Safe: we own this memory post-fork, const is advisory. */
		((struct session_config *)cfg)->bus_fd = 3;
	}
	close_fds_above(3);
	(void)sigprocmask(SIG_SETMASK, &old, NULL);

	if (setup_rootfs(cfg) != 0)
		_exit(SESSION_EXIT_ROOTFS);

	reaper_exec(cfg, &old);
	/* NOTREACHED */
}

/*
 * Set up cgroup v2 resource limits for a session.
 *
 * Creates the per-session cgroup directory under SESSION_CGROUP_ROOT,
 * enables memory/pids/cpu controllers, writes the requested limits,
 * and moves the child process into the cgroup.
 *
 * Called from the parent after fork, before signaling the child
 * to proceed with namespace setup.  The child inherits the cgroup
 * membership; all its descendants (grandchild, reaper, app) end
 * up in the same cgroup.
 */
static int
cgroup_setup(const struct session_config *cfg, pid_t child_pid)
{
	char	path[SESSION_PATH_MAX];
	char	value[CGROUP_VALUE_MAX];

	/*
	 * Create the scrotwm parent cgroup.  0755 per cgroup2
	 * convention: control files stay root-writable, and an
	 * unprivileged lookup under the root gets an honest ENOENT
	 * instead of EACCES.
	 */
	if (mkdirp(SESSION_CGROUP_ROOT, 0755) != 0)
		return (-1);
	/* mkdir mode is umask-filtered; pin it. */
	if (chmod(SESSION_CGROUP_ROOT, 0755) != 0)
		return (-1);

	/*
	 * Memory accounting is unconditional: a VM's guest RAM (and
	 * any session's footprint) must be charged to the session
	 * cgroup whether or not a limit is configured, or "OOM kills
	 * the right thing" is a claim, not a property.  Accounting
	 * without limits costs next to nothing.
	 */
	(void)cgroup_write(SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
	    "+memory");
	(void)cgroup_write(SESSION_CGROUP_ROOT "/cgroup.subtree_control",
	    "+memory");

	/*
	 * Enable controllers at each level of the hierarchy.
	 * Write one controller at a time — the kernel processes
	 * subtree_control writes atomically, so requesting an
	 * unavailable controller would block all others.
	 * These writes are idempotent.
	 */
	if (snprintf_safe(path, sizeof(path),
	    SESSION_CGROUP_ROOT "/cgroup.subtree_control") != 0)
		return (-1);
	if (cfg->cg_mem_max != 0 || cfg->cg_mem_high != 0 ||
	    cfg->cg_swap_max != 0) {
		(void)cgroup_write(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
		    "+memory");
		if (cgroup_write(path, "+memory") != 0)
			return (-1);
	}
	if (cfg->cg_pids_max != 0) {
		(void)cgroup_write(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
		    "+pids");
		if (cgroup_write(path, "+pids") != 0)
			return (-1);
	}
	if (cfg->cg_cpu_weight != 0 || cfg->cg_cpu_max != 0) {
		(void)cgroup_write(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
		    "+cpu");
		if (cgroup_write(path, "+cpu") != 0)
			return (-1);
	}

	/* Create per-session cgroup. */
	if (snprintf_safe(path, sizeof(path), SESSION_CGROUP_ROOT "/%s",
	    cfg->name) != 0)
		return (-1);
	if (mkdir(path, 0700) != 0 && errno != EEXIST)
		return (-1);

	/* Write resource limits. */
	if (cfg->cg_mem_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    SESSION_CGROUP_ROOT "/%s/memory.max",
		    cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu",
		    (unsigned long long)cfg->cg_mem_max) != 0)
			return (-1);
		if (cgroup_write(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_mem_high != 0) {
		if (snprintf_safe(path, sizeof(path),
		    SESSION_CGROUP_ROOT "/%s/memory.high",
		    cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu",
		    (unsigned long long)cfg->cg_mem_high) != 0)
			return (-1);
		if (cgroup_write(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_swap_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    SESSION_CGROUP_ROOT "/%s/memory.swap.max",
		    cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu",
		    (unsigned long long)cfg->cg_swap_max) != 0)
			return (-1);
		if (cgroup_write(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_pids_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    SESSION_CGROUP_ROOT "/%s/pids.max",
		    cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%u",
		    cfg->cg_pids_max) != 0)
			return (-1);
		if (cgroup_write(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_cpu_weight != 0) {
		if (snprintf_safe(path, sizeof(path),
		    SESSION_CGROUP_ROOT "/%s/cpu.weight",
		    cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%u",
		    cfg->cg_cpu_weight) != 0)
			return (-1);
		if (cgroup_write(path, value) != 0)
			return (-1);
	}

	/*
	 * cpu.max is the ceiling cpu.weight is not: quota out of the
	 * kernel's 100 ms period.  100 percent = one full CPU, so a
	 * spinning guest burns its budget, not the machine's idle.
	 */
	if (cfg->cg_cpu_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    SESSION_CGROUP_ROOT "/%s/cpu.max",
		    cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu 100000",
		    (unsigned long long)cfg->cg_cpu_max * 1000) != 0)
			return (-1);
		if (cgroup_write(path, value) != 0)
			return (-1);
	}

	/* Move child into the cgroup. */
	if (snprintf_safe(path, sizeof(path),
	    SESSION_CGROUP_ROOT "/%s/cgroup.procs", cfg->name) != 0)
		return (-1);
	if (snprintf_safe(value, sizeof(value), "%d",
	    (int)child_pid) != 0)
		return (-1);
	if (cgroup_write(path, value) != 0)
		return (-1);

	return (0);
}

pid_t
session_launch(struct session_config *cfg)
{
	pid_t	pid;
	int	sv[2];
	int	sync_fd[2];
	int	do_cgroup;
	char	errbuf[256];

	if (session_config_validate(cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("session config invalid: %s", errbuf);
		return (-1);
	}

	/*
	 * Every session gets a cgroup, limits or not: it is the one
	 * handle that can always kill whatever the namespace still
	 * holds — the backstop for the instants before PID 1 arms its
	 * parent-death signal.  The limit writes stay conditional.
	 */
	do_cgroup = 1;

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

	/*
	 * Sync pipe for cgroup setup.  The child blocks on
	 * read(sync_fd[0]) until the parent has created the
	 * cgroup, written limits, and moved the child into it.
	 * One byte means proceed; EOF means cgroup setup failed.
	 */
	sync_fd[0] = -1;
	sync_fd[1] = -1;
	if (do_cgroup) {
		if (pipe2(sync_fd, O_CLOEXEC) != 0) {
			(void)close(sv[0]);
			(void)close(sv[1]);
			return (-1);
		}
	}

	cfg->bus_fd = sv[1];

	pid = fork();
	if (pid < 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		if (sync_fd[0] >= 0)
			(void)close(sync_fd[0]);
		if (sync_fd[1] >= 0)
			(void)close(sync_fd[1]);
		return (-1);
	}

	if (pid == 0) {
		(void)close(sv[0]);	/* child doesn't need compositor's end */
		if (sync_fd[1] >= 0)
			(void)close(sync_fd[1]);
		child_setup(cfg, sync_fd[0]);
		/* NOTREACHED */
	}

	/* Parent: close daemon's end, keep compositor's end. */
	(void)close(sv[1]);
	if (sync_fd[0] >= 0)
		(void)close(sync_fd[0]);

	/*
	 * Set up cgroup resource limits before signaling the child
	 * to proceed.  On failure, close the sync pipe without
	 * writing — the child sees EOF and exits SESSION_EXIT_CGROUP.
	 */
	if (do_cgroup) {
		if (cgroup_setup(cfg, pid) != 0) {
			(void)close(sync_fd[1]);
			(void)waitpid(pid, NULL, 0);
			(void)session_cleanup(cfg->name);
			(void)close(sv[0]);
			return (-1);
		}
		/*
		 * Signal child to proceed.  Block SIGPIPE so a
		 * broken pipe (child died) yields EPIPE instead
		 * of killing the compositor.  Per-thread mask
		 * via sigprocmask — safe even if compositor
		 * becomes multi-threaded (on Linux, sigprocmask
		 * is per-thread when linked against glibc).
		 */
		{
			sigset_t	set, oset, pend;
			ssize_t		nw;
			int		sig;
			char		byte;

			sigemptyset(&set);
			sigaddset(&set, SIGPIPE);
			(void)sigprocmask(SIG_BLOCK, &set, &oset);

			byte = 1;
			for (;;) {
				nw = write(sync_fd[1], &byte, 1);
				if (nw < 0 && errno == EINTR)
					continue;
				break;
			}

			/* Drain pending SIGPIPE before restoring mask. */
			sigpending(&pend);
			if (sigismember(&pend, SIGPIPE))
				(void)sigwait(&set, &sig);
			(void)sigprocmask(SIG_SETMASK, &oset, NULL);

			if (nw != 1) {
				(void)close(sync_fd[1]);
				(void)waitpid(pid, NULL, 0);
				(void)session_cleanup(cfg->name);
				(void)close(sv[0]);
				return (-1);
			}
		}
		(void)close(sync_fd[1]);
	}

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

	/*
	 * Already reaped by whoever owns SIGCHLD: gone is gone, and
	 * kill(0)/kill(-1) must never leave this function.
	 */
	if (pid <= 0)
		return (0);

	if (timeout_ms < 0)
		timeout_ms = 0;

	if (kill(pid, SIGTERM) != 0 && errno != ESRCH)
		return (-1);

	/* Poll in KILL_POLL_STEP_MS steps. */
	elapsed = 0;
	step = KILL_POLL_STEP_MS;
	while (elapsed < timeout_ms) {
		ret = waitpid(pid, &status, WNOHANG);
		if (ret > 0) {
			/*
			 * Launch failures are reaped HERE — the
			 * compositor's DESTROY beats the monitor's
			 * SIGCHLD sweep — so this is the only place
			 * the SESSION_EXIT_* strings can reach a log
			 * on the flow that needs them.
			 */
			if (WIFEXITED(status) &&
			    WEXITSTATUS(status) != 0) {
				const char	*es;

				es = session_exit_str(WEXITSTATUS(status));
				warnx("session child %d exited %d%s%s",
				    (int)pid, WEXITSTATUS(status),
				    es != NULL ? ": " : "",
				    es != NULL ? es : "");
			} else if (WIFSIGNALED(status)) {
				warnx("session child %d killed by "
				    "signal %d", (int)pid,
				    WTERMSIG(status));
			}
			return (0);
		}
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

/* cgroup.kill is asynchronous: how long rmdir may wait for it. */
#define CGROUP_RMDIR_TRIES	50
#define CGROUP_RMDIR_STEP_MS	10

int
session_cleanup(const char *name)
{
	char	path[SESSION_PATH_MAX], kpath[SESSION_PATH_MAX];
	int	i;

	if (name == NULL || name[0] == '\0')
		return (-1);

	if (strlen(name) >= SESSION_NAME_MAX)
		return (-1);

	if (validate_session_name(name) != 0)
		return (-1);

	if (snprintf_safe(path, sizeof(path), SESSION_CGROUP_ROOT "/%s",
	    name) != 0)
		return (-1);

	/*
	 * Whatever the session left running goes first: cgroup.kill
	 * takes every process in the group, so a namespace that
	 * outlived its host pid dies here.  The write can fail two
	 * ways that look alike — no cgroup directory at all, or a
	 * kernel too old for cgroup.kill — so no early return on
	 * ENOENT: the rmdir below is the arbiter, and rmdir of a
	 * missing directory already reports clean.
	 */
	if (snprintf_safe(kpath, sizeof(kpath),
	    SESSION_CGROUP_ROOT "/%s/cgroup.kill", name) != 0)
		return (-1);
	(void)cgroup_write(kpath, "1");

	/*
	 * Remove the per-session cgroup directory.  The kill above is
	 * asynchronous; EBUSY means the group is still emptying, so
	 * give it a bounded moment.
	 */
	for (i = 0; i < CGROUP_RMDIR_TRIES; i++) {
		if (rmdir(path) == 0 || errno == ENOENT)
			return (0);
		if (errno != EBUSY)
			return (-1);
		(void)poll(NULL, 0, CGROUP_RMDIR_STEP_MS);
	}
	return (-1);
}
