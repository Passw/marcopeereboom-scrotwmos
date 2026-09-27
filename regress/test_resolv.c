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
 * test_resolv -- a switch client's resolver bound over its volume's
 * resolv.conf (kernel/resolv.c, 3c), as its PID 1 binds it, in a mount
 * namespace of the test's own over a scratch root: a tmpfs /run, and an
 * /etc as the volume left it.  A regular file is covered: its content the
 * gateway's line, the same inode as /run's copy, the mount read-only,
 * nosuid, nodev, noexec as mountinfo says.  Each thing the volume could
 * put there instead -- a link, a linked /etc, a FIFO, a directory,
 * nothing, a file on another device -- is left alone, with no mount made;
 * so is a /run that is not a tmpfs, and one that has the file already.
 * Needs root (mounts); as a user, one row: nothing to bind with no root.
 * FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* unshare(2), O_PATH */

#include "kernel/resolv.h"

#include <sys/mount.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures;
static int	tests;
static int	skips;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define GW	0x64400009U	/* 100.64.0.9, a gateway */

static char	top[64];	/* the scratch root's parent */
static char	last_why[128];	/* left_alone's reason */
static int	nroot;

/* The count of mounts over the file at path, from mountinfo. */
static int
mounts_at(const char *path)
{
	FILE	*f;
	char	 line[1024], mp[PATH_MAX];
	int	 n = 0;

	if ((f = fopen("/proc/self/mountinfo", "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%*s %*s %*s %*s %4095s", mp) == 1 &&
		    strcmp(mp, path) == 0)
			n++;
	(void)fclose(f);
	return (n);
}

/* Whether the comma list opts holds the word w. */
static int
has_opt(const char *opts, const char *w)
{
	size_t	n = strlen(w);
	const char *p;

	for (p = opts; (p = strstr(p, w)) != NULL; p += n)
		if ((p == opts || p[-1] == ',') && (p[n] == ',' || p[n] == '\0'))
			return (1);
	return (0);
}

/* The mount options of the last mount at path, from mountinfo. */
static int
mount_opts(const char *path, char *opts, size_t len)
{
	FILE	*f;
	char	 line[1024], mp[PATH_MAX], o[256];
	int	 found = 0;

	if ((f = fopen("/proc/self/mountinfo", "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%*s %*s %*s %*s %4095s %255s", mp, o) == 2 &&
		    strcmp(mp, path) == 0) {
			(void)snprintf(opts, len, "%s", o);
			found = 1;
		}
	(void)fclose(f);
	return (found ? 0 : -1);
}

/* A scratch root's run/: */
#define RUN_TMPFS	1	/* a tmpfs mounted there, as PID 1's */
#define RUN_RAMFS	0	/* a ramfs, which is not a tmpfs */
#define RUN_PLAIN	2	/* a directory of the root's own */
#define RUN_LINK	3	/* a link to a tmpfs elsewhere */

/*
 * A fresh scratch root under top, its run/ as run says.  Its path in root,
 * a descriptor on it, or -1.
 */
static int
scratch(char *root, size_t len, int run)
{
	char	p[PATH_MAX], q[PATH_MAX];

	(void)snprintf(root, len, "%s/r%d", top, nroot++);
	(void)snprintf(p, sizeof(p), "%s/run", root);
	(void)snprintf(q, sizeof(q), "%s/tmp", root);
	if (mkdir(root, 0755) != 0)
		return (-1);
	switch (run) {
	case RUN_LINK:
		if (mkdir(q, 0755) != 0 || mount("tmpfs", q, "tmpfs", 0,
		    "mode=0755") != 0 || symlink("tmp", p) != 0)
			return (-1);
		break;
	case RUN_PLAIN:
		if (mkdir(p, 0755) != 0)
			return (-1);
		break;
	default:
		if (mkdir(p, 0755) != 0 || mount(run == RUN_TMPFS ? "tmpfs" :
		    "ramfs", p, run == RUN_TMPFS ? "tmpfs" : "ramfs", 0,
		    "mode=0755") != 0)
			return (-1);
		break;
	}
	return (open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
}

/* root/etc/resolv.conf, a regular file of the volume's. */
static int
volume_file(const char *root)
{
	char	p[PATH_MAX];
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/etc", root);
	if (mkdir(p, 0755) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644)) == -1)
		return (-1);
	(void)write(fd, "nameserver 1.1.1.1\n", 19);
	return (close(fd));
}

/* Whether resolv_bind at root leaves etc/resolv.conf as it was. */
static int
left_alone(int rfd, const char *root)
{
	char	why[128], p[PATH_MAX];
	int	before, r;

	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	before = mounts_at(p);
	r = resolv_bind(rfd, GW, why, sizeof(why));
	fprintf(stderr, "    (%s)\n", why);
	(void)snprintf(last_why, sizeof(last_why), "%s", why);
	return (r == 1 && mounts_at(p) == before);
}

static void
test_bound(void)
{
	struct stat	a, b;
	char		root[128], p[PATH_MAX], q[PATH_MAX], buf[64];
	char		why[128], opts[256];
	ssize_t		n;
	int		rfd, fd;

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	CHECK(rfd != -1 && volume_file(root) == 0 &&
	    resolv_bind(rfd, GW, why, sizeof(why)) == 0,
	    "a regular file of the volume: bound");
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	(void)snprintf(q, sizeof(q), "%s/run/resolv.conf", root);
	memset(buf, 0, sizeof(buf));
	fd = open(p, O_RDONLY | O_CLOEXEC);
	n = fd == -1 ? -1 : read(fd, buf, sizeof(buf) - 1);
	if (fd != -1)
		(void)close(fd);
	CHECK(n > 0 && strcmp(buf, "nameserver 100.64.0.9\n") == 0,
	    "bound: it names the gateway");
	CHECK(stat(p, &a) == 0 && stat(q, &b) == 0 && a.st_ino == b.st_ino &&
	    a.st_dev == b.st_dev, "bound: /run's file, not the volume's");
	errno = 0;
	CHECK(open(p, O_WRONLY | O_CLOEXEC) == -1 && errno == EROFS,
	    "bound: read-only");
	CHECK(mount_opts(p, opts, sizeof(opts)) == 0 &&
	    has_opt(opts, "ro") && has_opt(opts, "nosuid") &&
	    has_opt(opts, "nodev") && has_opt(opts, "noexec"),
	    "bound: ro, nosuid, nodev, noexec in mountinfo");
	CHECK(stat(q, &b) == 0 && (b.st_mode & 07777) == 0444,
	    "bound: its source is 0444");
	if (rfd != -1)
		(void)close(rfd);
}

static void
test_left_alone(void)
{
	char	root[128], p[PATH_MAX], q[PATH_MAX];
	int	rfd;

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	(void)snprintf(q, sizeof(q), "%s/elsewhere", root);
	CHECK(rfd != -1 && mkdir(p, 0755) == 0 && mkdir(q, 0755) == 0 &&
	    snprintf(q, sizeof(q), "%s/elsewhere/r", root) > 0 &&
	    close(open(q, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    symlink("../elsewhere/r", p) == 0 && left_alone(rfd, root) &&
	    strstr(last_why, "not a regular file") != NULL &&
	    mounts_at(q) == 0,
	    "a link at resolv.conf, to a real file: left alone, not followed");
	if (rfd != -1)
		(void)close(rfd);

	/* An absolute link: to the root's own file, if it were followed. */
	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	(void)snprintf(q, sizeof(q), "%s/target", root);
	CHECK(rfd != -1 && mkdir(p, 0755) == 0 &&
	    close(open(q, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    symlink(q, p) == 0 && left_alone(rfd, root) &&
	    strstr(last_why, "not a regular file") != NULL &&
	    mounts_at(q) == 0,
	    "an absolute link at resolv.conf: left alone, not followed");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(q, sizeof(q), "%s/real", root);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	CHECK(rfd != -1 && mkdir(q, 0755) == 0 && symlink("real", p) == 0 &&
	    snprintf(q, sizeof(q), "%s/real/resolv.conf", root) > 0 &&
	    close(open(q, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    left_alone(rfd, root) && mounts_at(q) == 0,
	    "/etc a link: left alone, nothing followed");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	CHECK(rfd != -1 && mkdir(p, 0755) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    mkfifo(p, 0644) == 0 && left_alone(rfd, root),
	    "a FIFO at resolv.conf: left alone, never opened to read");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	CHECK(rfd != -1 && mkdir(p, 0755) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    mkdir(p, 0755) == 0 && left_alone(rfd, root),
	    "a directory at resolv.conf: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	CHECK(rfd != -1 && mkdir(p, 0755) == 0 && left_alone(rfd, root),
	    "no resolv.conf: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	CHECK(rfd != -1 && left_alone(rfd, root), "no /etc: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* etc on a tmpfs of its own: another device than the root's. */
	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	CHECK(rfd != -1 && mkdir(p, 0755) == 0 &&
	    mount("tmpfs", p, "tmpfs", 0, "mode=0755") == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    close(open(p, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    left_alone(rfd, root), "resolv.conf on another device: left alone");
	if (rfd != -1)
		(void)close(rfd);
}

static void
test_run(void)
{
	char	root[128], p[PATH_MAX], why[128];
	int	rfd, before;

	static const struct {
		int		 run;
		const char	*name;
	} t[] = {
		{ RUN_RAMFS, "/run not a tmpfs: failed, nothing bound" },
		{ RUN_PLAIN, "/run the root's own directory, no mount: failed" },
		{ RUN_LINK, "/run a link to a tmpfs: failed, not followed" },
	};
	size_t	i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		rfd = scratch(root, sizeof(root), t[i].run);
		(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
		CHECK(rfd != -1 && volume_file(root) == 0 &&
		    (before = mounts_at(p)) >= 0 &&
		    resolv_bind(rfd, GW, why, sizeof(why)) == -1 &&
		    mounts_at(p) == before, t[i].name);
		if (rfd != -1)
			(void)close(rfd);
	}

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/run/resolv.conf", root);
	CHECK(rfd != -1 && volume_file(root) == 0 &&
	    close(open(p, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    resolv_bind(rfd, GW, why, sizeof(why)) == -1,
	    "/run/resolv.conf already there: failed, never an old one taken");
	if (rfd != -1)
		(void)close(rfd);
}

int
main(void)
{
	const char	*strict = getenv("FAIL_ON_SKIP");
	char		 why[128];

	if (geteuid() != 0) {
		CHECK(resolv_bind(-1, GW, why, sizeof(why)) == 1,
		    "no root: nothing to bind");
		fprintf(stderr, "  skip: not root; the binds not run\n");
		skips++;
		goto done;
	}
	(void)snprintf(top, sizeof(top), "/tmp/resolv.XXXXXX");
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mkdtemp(top) == NULL) {
		fprintf(stderr, "  skip: no mount namespace\n");
		skips++;
		goto done;
	}
	/* The scratch roots on a tmpfs of their own, gone with the ns. */
	if (mount("tmpfs", top, "tmpfs", 0, "mode=0755") != 0) {
		fprintf(stderr, "  skip: no tmpfs\n");
		skips++;
		goto done;
	}
	test_bound();
	test_left_alone();
	test_run();
	(void)umount2(top, MNT_DETACH);
	(void)rmdir(top);
done:
	fprintf(stderr, "--- %d/%d passed, %d skipped ---\n",
	    tests - failures, tests, skips);
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (failures != 0);
}
