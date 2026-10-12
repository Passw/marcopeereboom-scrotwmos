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
 * ns_verifier — namespace security invariant checker.
 *
 * Runs inside a session namespace (launched via session_launch instead
 * of scrotwmd).  Checks all security properties and writes results
 * as plain text lines to the bus fd:
 *
 *   PASS: <check name>
 *   FAIL: <check name>: <reason>
 *
 * Exits 0 if all checks pass, 1 if any fail.
 *
 * Usage: ns_verifier -f <bus_fd>
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/capability.h>

static int	bus_fd;
static int	fail_count;

static void
report(const char *status, const char *name, const char *detail)
{
	int	n;
	char	buf[512];

	if (detail != NULL && detail[0] != '\0')
		n = snprintf(buf, sizeof(buf), "%s: %s: %s\n",
		    status, name, detail);
	else
		n = snprintf(buf, sizeof(buf), "%s: %s\n",
		    status, name);

	if (n > 0 && (size_t)n < sizeof(buf))
		(void)write(bus_fd, buf, (size_t)n);
}

static void
pass(const char *name)
{
	report("PASS", name, NULL);
}

static void
fail(const char *name, const char *detail)
{
	report("FAIL", name, detail);
	fail_count++;
}

/* ------------------------------------------------------------------ */
/* Checks                                                              */
/* ------------------------------------------------------------------ */

/*
 * PR_SET_NO_NEW_PRIVS must be active.
 */
static void
check_no_new_privs(void)
{
	int	rv;

	rv = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
	if (rv == 1)
		pass("NO_NEW_PRIVS");
	else
		fail("NO_NEW_PRIVS", "prctl(PR_GET_NO_NEW_PRIVS) != 1");
}

/*
 * All capability sets (effective, permitted, inheritable) and the
 * bounding set must be empty.
 */
static void
check_caps_dropped(void)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	data[2];
	int				cap;
	char				detail[64];

	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	hdr.pid = 0;

	if (syscall(SYS_capget, &hdr, data) != 0) {
		fail("caps_dropped", "capget failed");
		return;
	}

	if (data[0].effective != 0 || data[1].effective != 0) {
		fail("caps_dropped", "effective caps not empty");
		return;
	}
	if (data[0].permitted != 0 || data[1].permitted != 0) {
		fail("caps_dropped", "permitted caps not empty");
		return;
	}
	if (data[0].inheritable != 0 || data[1].inheritable != 0) {
		fail("caps_dropped", "inheritable caps not empty");
		return;
	}

	/* Verify bounding set is empty. */
	for (cap = 0; cap <= 63; cap++) {
		if (prctl(PR_CAPBSET_READ, (unsigned long)cap, 0, 0, 0) > 0) {
			snprintf(detail, sizeof(detail),
			    "bounding cap %d still set", cap);
			fail("caps_dropped", detail);
			return;
		}
	}

	pass("caps_dropped");
}

/*
 * Only bus_fd and stdin/stdout/stderr should be open.
 * Anything else is a leaked fd.
 */
static void
check_fd_cleanup(void)
{
	DIR		*dir;
	struct dirent	*de;
	int		 fd, leaked;
	char		 detail[256];

	dir = opendir("/proc/self/fd");
	if (dir == NULL) {
		fail("fd_cleanup", "cannot open /proc/self/fd");
		return;
	}

	leaked = 0;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		fd = atoi(de->d_name);
		/* Allow 0,1,2 (stdio), bus_fd, and the dirfd for opendir. */
		if (fd <= 2 || fd == bus_fd || fd == dirfd(dir))
			continue;
		snprintf(detail, sizeof(detail),
		    "unexpected fd %d open", fd);
		fail("fd_cleanup", detail);
		leaked++;
	}
	closedir(dir);

	if (leaked == 0)
		pass("fd_cleanup");
}

/*
 * Rootfs should be mounted read-only.
 */
static void
check_rootfs_readonly(void)
{
	int	fd;

	fd = open("/test_ro_check", O_CREAT | O_WRONLY, 0644);
	if (fd >= 0) {
		close(fd);
		(void)unlink("/test_ro_check");
		fail("rootfs_readonly", "can create files on /");
		return;
	}

	if (errno == EROFS)
		pass("rootfs_readonly");
	else
		fail("rootfs_readonly", "unexpected errno on create");
}

/*
 * The old root must be unmounted.  A store root carries its .old_root
 * and the launcher only detaches it there (an rmdir is "/"'s alone), so
 * /.old_root is absent, or a directory that is no mount and holds
 * nothing.
 */
static void
check_old_root_gone(void)
{
	struct statx	 sx;
	struct dirent	*de;
	DIR		*d;
	int		 entries = 0;

	if (statx(AT_FDCWD, "/.old_root", AT_SYMLINK_NOFOLLOW, 0, &sx) != 0) {
		if (errno == ENOENT)
			pass("old_root_gone");
		else
			fail("old_root_gone", "cannot statx /.old_root");
		return;
	}
	if (!S_ISDIR(sx.stx_mode)) {
		fail("old_root_gone", "/.old_root is not a directory");
		return;
	}
	if ((sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) == 0) {
		fail("old_root_gone",
		    "no STATX_ATTR_MOUNT_ROOT from the kernel");
		return;
	}
	if ((sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0) {
		fail("old_root_gone", "/.old_root is still a mount");
		return;
	}
	if ((d = opendir("/.old_root")) == NULL) {
		fail("old_root_gone", "cannot open /.old_root");
		return;
	}
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			entries++;
	(void)closedir(d);
	if (entries != 0)
		fail("old_root_gone", "/.old_root is not empty");
	else
		pass("old_root_gone");
}

/*
 * Hostname must match the session name.
 */
static void
check_hostname(const char *expected)
{
	char	hostname[256];
	char	detail[512];

	if (gethostname(hostname, sizeof(hostname)) != 0) {
		fail("hostname", "gethostname failed");
		return;
	}

	if (strcmp(hostname, expected) == 0)
		pass("hostname");
	else {
		snprintf(detail, sizeof(detail),
		    "expected '%s', got '%s'", expected, hostname);
		fail("hostname", detail);
	}
}

/*
 * /dev must be a tmpfs with MS_NOEXEC.
 * Parse /proc/self/mountinfo to check.
 */
static void
check_dev_noexec(void)
{
	FILE	*f;
	int	 found;
	char	 line[1024];

	f = fopen("/proc/self/mountinfo", "r");
	if (f == NULL) {
		fail("dev_noexec", "cannot open /proc/self/mountinfo");
		return;
	}

	found = 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		/*
		 * mountinfo format: fields separated by spaces.
		 * Field 5 is the mount point, field 6 is the options.
		 * We look for mount point "/dev" (not /dev/pts etc.)
		 * with "noexec" in the options.
		 */
		char	*mp, *opts, *save;
		int	 i;

		/* Skip to field 5 (mount point). */
		save = line;
		for (i = 0; i < 4; i++) {
			save = strchr(save, ' ');
			if (save == NULL)
				break;
			save++;
		}
		if (save == NULL)
			continue;

		mp = save;
		opts = strchr(mp, ' ');
		if (opts == NULL)
			continue;
		*opts = '\0';

		/* We only want exactly "/dev", not "/dev/pts" etc. */
		if (strcmp(mp, "/dev") != 0)
			continue;

		/* Field 6 (after mount point) contains mount options. */
		opts++;
		if (strstr(opts, "noexec") != NULL) {
			found = 1;
			break;
		}

		/*
		 * /dev found but no noexec — check the per-mount
		 * options at the beginning of the line too.
		 * mountinfo field 6 (options before separator "-")
		 * contains stuff like "rw,nosuid,noexec".
		 */
		break;
	}
	fclose(f);

	if (found)
		pass("dev_noexec");
	else
		fail("dev_noexec", "/dev not mounted with noexec");
}

/*
 * Check that /proc/self/mountinfo shows MS_NOSUID and MS_NODEV
 * on all bind mounts (everything except /, /proc, /tmp, /dev*).
 */
static void
check_mount_flags(void)
{
	FILE	*f;
	int	 bad;
	char	 line[1024];

	f = fopen("/proc/self/mountinfo", "r");
	if (f == NULL) {
		fail("mount_flags", "cannot open /proc/self/mountinfo");
		return;
	}

	bad = 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		char	*mp, *opts, *save;
		int	 i;

		save = line;
		for (i = 0; i < 4; i++) {
			save = strchr(save, ' ');
			if (save == NULL)
				break;
			save++;
		}
		if (save == NULL)
			continue;

		mp = save;
		opts = strchr(mp, ' ');
		if (opts == NULL)
			continue;
		*opts = '\0';
		opts++;

		/* Skip known system mounts. */
		if (strcmp(mp, "/") == 0 ||
		    strcmp(mp, "/proc") == 0 ||
		    strcmp(mp, "/tmp") == 0 ||
		    strncmp(mp, "/dev", 4) == 0)
			continue;

		/*
		 * Everything else is a user bind mount.
		 * Must have both nosuid and nodev in options.
		 */
		if (strstr(opts, "nosuid") == NULL ||
		    strstr(opts, "nodev") == NULL) {
			char	detail[128];

			snprintf(detail, sizeof(detail),
			    "%.100s missing nosuid/nodev", mp);
			fail("mount_flags", detail);
			bad++;
		}
	}
	fclose(f);

	if (bad == 0)
		pass("mount_flags");
}

/*
 * PID namespace check.  The reaper is PID 1; we are its child,
 * so getppid() must return 1.
 */
static void
check_pid_namespace(void)
{
	if (getppid() == 1) {
		pass("pid_namespace");
	} else {
		char	detail[64];

		snprintf(detail, sizeof(detail), "ppid=%d, expected 1",
		    (int)getppid());
		fail("pid_namespace", detail);
	}
}

/*
 * A browser's own sandbox (chromium's zygote, firefox's content
 * process) creates a nested user namespace inside the container and
 * then chroots the renderer into an empty directory.  Both steps are
 * probed at startup; the browser runs UNSANDBOXED, or refuses to
 * start, when either fails.  The seccomp app filter has to allow
 * unshare (it once blocked it while allowing the clone form of the
 * same thing, so the probe got EPERM and the sandbox was dropped) and
 * chroot (firefox printed "Sandbox: chroot: EPERM" and chromium's
 * ChrootToSafeEmptyDir trapped without it).  chroot(2) needs
 * CAP_SYS_CHROOT, which the process holds only inside the userns it
 * just made -- so the two must be tested together, in that order,
 * exactly as a browser does.  Do it in a child so the verifier's own
 * namespaces and root are untouched; the child's exit status is 0 on
 * success or the failing step's errno, negated for chroot to tell the
 * two apart.  A seccomp EPERM here is the regression this guards.
 */
static void
check_nested_userns(void)
{
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0) {
		fail("nested_userns", "fork failed");
		return;
	}
	if (pid == 0) {
		/*
		 * Exit status is 8 bits, and namespace/chroot errnos are all
		 * small, so encode the failing step by base: bare errno for
		 * unshare, 100+errno for chroot.
		 */
		if (unshare(CLONE_NEWUSER) != 0)
			_exit(errno);
		/* Root of a fresh userns: chroot to cwd exercises the call. */
		if (chroot(".") != 0)
			_exit(100 + errno);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) < 0) {
		fail("nested_userns", "waitpid failed");
		return;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		pass("nested_userns");
	} else if (WIFEXITED(status) && WEXITSTATUS(status) >= 100) {
		char	detail[64];

		snprintf(detail, sizeof(detail), "chroot: %s",
		    strerror(WEXITSTATUS(status) - 100));
		fail("nested_userns", detail);
	} else if (WIFEXITED(status)) {
		char	detail[64];

		snprintf(detail, sizeof(detail),
		    "unshare(CLONE_NEWUSER): %s",
		    strerror(WEXITSTATUS(status)));
		fail("nested_userns", detail);
	} else {
		fail("nested_userns", "child killed by signal");
	}
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(int argc, char *argv[])
{
	char	*endptr;
	long	 lval;
	int	 ch;

	bus_fd = -1;
	while ((ch = getopt(argc, argv, "f:")) != -1) {
		switch (ch) {
		case 'f':
			errno = 0;
			lval = strtol(optarg, &endptr, 10);
			if (*optarg == '\0' || *endptr != '\0')
				return (1);
			if (errno == ERANGE || lval < 0 || lval > INT_MAX)
				return (1);
			bus_fd = (int)lval;
			break;
		default:
			return (1);
		}
	}

	if (bus_fd < 0)
		return (1);

	check_no_new_privs();
	check_caps_dropped();
	check_fd_cleanup();
	check_rootfs_readonly();
	check_old_root_gone();
	check_hostname("nstest");
	check_dev_noexec();
	check_mount_flags();
	check_pid_namespace();
	check_nested_userns();

	/* Write summary. */
	{
		int	n;
		char	summary[64];

		n = snprintf(summary, sizeof(summary),
		    "DONE: %d failures\n", fail_count);
		if (n > 0 && (size_t)n < sizeof(summary))
			(void)write(bus_fd, summary, (size_t)n);
	}

	return (fail_count > 0 ? 1 : 0);
}
