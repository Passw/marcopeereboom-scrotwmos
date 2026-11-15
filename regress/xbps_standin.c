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
 * xbps_standin -- the root's own xbps-install, as test_appliance lays it
 * in a world root for swmtool add, which runs it in its sandbox:
 *
 *   xbps_standin -Syu [-R <url>] -R /.swmrepo [<pkg> ...]
 *   xbps_standin -Sy [-R <url>] -R /.swmrepo <pkg> ...
 *	(update's essentials: install alone)
 *	(no pkg: swmtool update-root; /.swmrepo: the worlds' repo, bound in)
 *
 * Static, so it runs in a root with no libc of its own.  First it holds
 * the sandbox to what it must be, and says which check fails: / is the
 * root (its fill's /mark), and nothing of rescue is there -- no /swmdata,
 * no /efi, nothing in /.old_root or /sys; /proc is its pid namespace's
 * (its parent pid 1, a few pids in all), read-only, and shows its
 * processes alone (no sysrq-trigger, sys or bus); its session is its
 * parent's, with no terminal; chroot and mount are refused (EPERM);
 * /dev is null, zero, random and urandom and the fd links, no block
 * device; the resolver takes no write.  Then, by its first package:
 * fail-now exits 3; leave-now leaves a child asleep in the root and
 * exits 3; wait-now
 * writes /xready and waits for /xgo (the test's, by /proc/<pid>/root),
 * then is done; any other appends its words after -Syu to /added, and
 * -Sy's after "-Sy ".
 * A root with /broke (the test's): that run removes it and exits 3.
 * "xbps: done" or "xbps: broke" to stdout.
 */

#include <sys/mount.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
no(const char *what)
{
	printf("standin: %s\n", what);
	exit(9);
}

/* Is dir absent or empty? */
static int
empty(const char *dir)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if ((d = opendir(dir)) == NULL)
		return (errno == ENOENT);
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			n++;
	(void)closedir(d);
	return (n == 0);
}

/* The pids in /proc, or -1. */
static int
pids(void)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if ((d = opendir("/proc")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] >= '0' && de->d_name[0] <= '9')
			n++;
	(void)closedir(d);
	return (n);
}

/* Its controlling terminal (/proc/self/stat's tty_nr), or -1. */
static long
tty_nr(void)
{
	char	 b[512], *s;
	long	 t = -1;
	FILE	*f;

	if ((f = fopen("/proc/self/stat", "r")) == NULL)
		return (-1);
	if (fgets(b, sizeof(b), f) != NULL && (s = strrchr(b, ')')) != NULL)
		(void)sscanf(s + 1, " %*c %*d %*d %*d %ld", &t);
	(void)fclose(f);
	return (t);
}

static void
check(void)
{
	static const char *const	chr[] = { "/dev/null", "/dev/zero",
	    "/dev/random", "/dev/urandom" };
	static const char *const	lnk[][2] = { { "/dev/fd",
	    "/proc/self/fd" }, { "/dev/stdin", "/proc/self/fd/0" },
	    { "/dev/stdout", "/proc/self/fd/1" },
	    { "/dev/stderr", "/proc/self/fd/2" } };
	struct dirent	*de;
	struct stat	 sb;
	DIR		*d;
	char		 p[300], l[64];
	ssize_t		 n;
	int		 fd;
	size_t		 i;

	if (stat("/mark", &sb) != 0)
		no("/ is not the root");
	if (!empty("/swmdata") || !empty("/efi") || !empty("/.old_root") ||
	    !empty("/sys"))
		no("rescue's in sight");
	if (getppid() != 1 || pids() < 1 || pids() > 3)
		no("not a pid namespace of its own");
	if (stat("/proc/sysrq-trigger", &sb) == 0 ||
	    stat("/proc/sys", &sb) == 0 || stat("/proc/bus", &sb) == 0 ||
	    stat("/proc/self/status", &sb) != 0)
		no("/proc shows more than its processes");
	if (open("/proc/self/comm", O_WRONLY) >= 0 || errno != EROFS ||
	    (fd = open("/proc/self/status", O_RDONLY)) < 0 ||
	    read(fd, p, sizeof(p)) <= 0 || close(fd) != 0)
		no("/proc takes a write, or does not read");
	if (getsid(0) != getppid() || open("/dev/tty", O_RDWR) >= 0 ||
	    tty_nr() != 0)
		no("a session or a terminal not its own");
	if (open("/etc/resolv.conf", O_WRONLY) >= 0)
		no("the resolver takes a write");
	if (chroot("/") == 0 || errno != EPERM)
		no("chroot is not refused");
	if (mount("none", "/", "tmpfs", 0, NULL) == 0 || errno != EPERM)
		no("mount is not refused");
	for (i = 0; i < 4; i++) {
		if (stat(chr[i], &sb) != 0 || !S_ISCHR(sb.st_mode))
			no("a /dev node is missing");
		if ((n = readlink(lnk[i][0], l, sizeof(l) - 1)) < 0 ||
		    (l[n] = '\0', strcmp(l, lnk[i][1])) != 0)
			no("a /dev link is missing");
	}
	if ((d = opendir("/dev")) == NULL)
		no("no /dev");
	while ((de = readdir(d)) != NULL) {
		(void)snprintf(p, sizeof(p), "/dev/%s", de->d_name);
		if (lstat(p, &sb) == 0 && S_ISBLK(sb.st_mode))
			no("a block device in /dev");
	}
	(void)closedir(d);
}

int
main(int argc, char **argv)
{
	FILE	*f;
	int	 i;

	if (argc < 2 || (strcmp(argv[1], "-Syu") != 0 &&
	    strcmp(argv[1], "-Sy") != 0))
		no("not -Syu or -Sy");
	check();
	/*
	 * The repos: the worlds' one bound in, its index read through it,
	 * and read-only: no write reaches the release.
	 */
	for (i = 2; i + 1 < argc && strcmp(argv[i], "-R") == 0; i += 2) {
		if (strcmp(argv[i + 1], "/.swmrepo") != 0)
			continue;
		if (access("/.swmrepo/x86_64-repodata", R_OK) != 0)
			no("the worlds' repo is not in the jail");
		if (open("/.swmrepo/w", O_WRONLY | O_CREAT, 0644) >= 0 ||
		    errno != EROFS)
			no("the worlds' repo takes a write");
	}
	if (unlink("/broke") == 0) {
		printf("xbps: broke\n");
		return (3);
	}
	if (i < argc && strcmp(argv[i], "fail-now") == 0) {
		printf("xbps: broke\n");
		return (3);
	}
	if (i < argc && strcmp(argv[i], "leave-now") == 0) {
		if (fork() == 0) {
			(void)sleep(30);
			_exit(0);
		}
		printf("xbps: broke\n");
		return (3);
	}
	if (i < argc && strcmp(argv[i], "wait-now") == 0) {
		if ((f = fopen("/xready", "w")) == NULL)
			no("no /xready");
		(void)fclose(f);
		for (i = 0; i < 300 && access("/xgo", F_OK) != 0; i++)
			(void)usleep(100000);
		(void)unlink("/xready");
		(void)unlink("/xgo");
		printf("xbps: done\n");
		return (0);
	}
	if ((f = fopen("/added", "a")) == NULL)
		no("no /added");
	/* Its words, a line; no words (every package), an empty one. */
	if (strcmp(argv[1], "-Sy") == 0)
		fputs("-Sy ", f);
	for (i = 2; i < argc; i++)
		fprintf(f, "%s%s", argv[i], i + 1 < argc ? " " : "");
	fputc('\n', f);
	if (fclose(f) != 0)
		no("/added not written");
	printf("xbps: done\n");
	return (0);
}
