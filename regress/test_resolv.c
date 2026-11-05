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
 * nosuid, nodev, noexec as mountinfo says.  A link is followed once, as
 * data, inside the root: to a regular file of the volume, that file bound
 * over; under run/, the file made there, each directory new, the modes
 * whatever the umask -- each read back through the link as the guest
 * reads it (RESOLVE_IN_ROOT), as root and as nobody.  Each thing the
 * volume could put there instead -- a linked /etc, a link to a link or
 * through one, a FIFO, a directory, nothing, a file on another device, a
 * link into a directory already made -- is left alone, with no mount and
 * no file made; a /run that is not a tmpfs, or has the file already,
 * fails.  The fold (resolv_fold) is a table.  Needs root (mounts); as a
 * user, the table and one row: nothing to bind with no root.
 * FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* unshare(2), O_PATH */

#include "kernel/resolv.h"
#include "tally.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <linux/openat2.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	skips;

#define GW	0x64400009U	/* 100.64.0.9, a gateway */

static char	top[64];	/* the scratch root's parent */
static char	last_why[128];	/* rbind's why */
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
#define RUN_RO		4	/* a tmpfs, read-only */
#define RUN_FULL	5	/* a tmpfs of one page, full */

/* A file at path with body, or -1. */
static int
file_at(const char *path, const char *body)
{
	int	fd;
	ssize_t	n = (ssize_t)strlen(body);

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0644)) == -1)
		return (-1);
	if (write(fd, body, (size_t)n) != n) {
		(void)close(fd);
		return (-1);
	}
	return (close(fd));
}

/*
 * A fresh scratch root under top, its run/ as run says.  Its path in root,
 * a descriptor on it, or -1.
 */
static int
scratch(char *root, size_t len, int run)
{
	char	p[PATH_MAX], q[PATH_MAX], fill[4097];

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
	case RUN_RO:
		if (mkdir(p, 0755) != 0 || mount("tmpfs", p, "tmpfs",
		    MS_RDONLY, "mode=0755") != 0)
			return (-1);
		break;
	case RUN_FULL:
		memset(fill, 'f', sizeof(fill) - 1);
		fill[sizeof(fill) - 1] = '\0';
		if (mkdir(p, 0755) != 0 || mount("tmpfs", p, "tmpfs", 0,
		    "mode=0755,size=4k") != 0 ||
		    snprintf(p, sizeof(p), "%s/run/fill", root) < 0 ||
		    file_at(p, fill) != 0)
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

/*
 * resolv_bind under umask 077, as a PID 1 could run it: the modes it sets
 * must not be the umask's.  Its why in last_why.
 */
static int
rbind(int rfd)
{
	mode_t	old;
	int	r;

	old = umask(077);
	r = resolv_bind(rfd, GW, last_why, sizeof(last_why));
	(void)umask(old);
	fprintf(stderr, "    (%d %s)\n", r, last_why);
	return (r);
}

/* Whether resolv_bind at root leaves etc/resolv.conf as it was. */
static int
left_alone(int rfd, const char *root)
{
	char	p[PATH_MAX];
	int	before;

	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	before = mounts_at(p);
	return (rbind(rfd) == 1 && mounts_at(p) == before);
}

/* path under rfd, read as the guest reads it: rfd its root. */
static int
read_in(int rfd, const char *path, char *buf, size_t len)
{
	struct open_how	how;
	ssize_t		n;
	int		fd;

	memset(&how, 0, sizeof(how));
	how.flags = O_RDONLY | O_CLOEXEC;
	how.resolve = RESOLVE_IN_ROOT;
	if ((fd = (int)syscall(SYS_openat2, rfd, path, &how,
	    sizeof(how))) == -1)
		return (-1);
	n = read(fd, buf, len - 1);
	(void)close(fd);
	if (n < 0)
		return (-1);
	buf[n] = '\0';
	return (0);
}

/* Whether etc/resolv.conf under rfd names the gateway. */
static int
names_gw(int rfd)
{
	char	buf[64];

	return (read_in(rfd, "etc/resolv.conf", buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "nameserver 100.64.0.9\n") == 0);
}

/* The same, read as nobody (65534): the file is the session uid's too. */
static int
names_gw_nobody(int rfd)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == -1)
		return (0);
	if (pid == 0) {
		if (setgroups(0, NULL) != 0 || setresgid(65534, 65534,
		    65534) != 0 || setresuid(65534, 65534, 65534) != 0)
			_exit(2);
		_exit(names_gw(rfd) ? 0 : 1);
	}
	return (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

/* Whether path is a mode, owned by root. */
static int
mode_is(const char *path, mode_t mode, mode_t type)
{
	struct stat	st;

	return (lstat(path, &st) == 0 && (st.st_mode & S_IFMT) == type &&
	    (st.st_mode & 07777) == mode && st.st_uid == 0);
}

/* Whether path does not exist. */
static int
absent(const char *path)
{
	struct stat	st;

	return (lstat(path, &st) == -1 && errno == ENOENT);
}

/* Whether path holds body. */
static int
holds(const char *path, const char *body)
{
	char	buf[64];
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n < 0)
		return (0);
	buf[n] = '\0';
	return (strcmp(buf, body) == 0);
}

/*
 * A scratch root, run/ as run says, with etc/ and etc/resolv.conf a link
 * to target.  Its path in root, a descriptor on it, or -1.
 */
static int
linked(char *root, size_t len, int run, const char *target)
{
	char	p[PATH_MAX];
	int	rfd;

	if ((rfd = scratch(root, len, run)) == -1)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	if (mkdir(p, 0755) != 0)
		goto bad;
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	if (symlink(target, p) != 0)
		goto bad;
	return (rfd);
bad:
	(void)close(rfd);
	return (-1);
}

static void
test_bound(void)
{
	struct stat	a, b;
	char		root[128], p[PATH_MAX], q[PATH_MAX], buf[64];
	char		opts[256];
	ssize_t		n;
	int		rfd, fd;

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	tally_check(rfd != -1 && volume_file(root) == 0 &&
	    rbind(rfd) == 0,
	    "a regular file of the volume: bound");
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	(void)snprintf(q, sizeof(q), "%s/run/resolv.conf", root);
	memset(buf, 0, sizeof(buf));
	fd = open(p, O_RDONLY | O_CLOEXEC);
	n = fd == -1 ? -1 : read(fd, buf, sizeof(buf) - 1);
	if (fd != -1)
		(void)close(fd);
	tally_check(n > 0 && strcmp(buf, "nameserver 100.64.0.9\n") == 0,
	    "bound: it names the gateway");
	tally_check(stat(p, &a) == 0 && stat(q, &b) == 0 &&
	    a.st_ino == b.st_ino &&
	    a.st_dev == b.st_dev, "bound: /run's file, not the volume's");
	errno = 0;
	tally_check(open(p, O_WRONLY | O_CLOEXEC) == -1 && errno == EROFS,
	    "bound: read-only");
	tally_check(mount_opts(p, opts, sizeof(opts)) == 0 &&
	    has_opt(opts, "ro") && has_opt(opts, "nosuid") &&
	    has_opt(opts, "nodev") && has_opt(opts, "noexec"),
	    "bound: ro, nosuid, nodev, noexec in mountinfo");
	tally_check(stat(q, &b) == 0 && (b.st_mode & 07777) == 0444,
	    "bound: its source is 0444");
	if (rfd != -1)
		(void)close(rfd);
}

/*
 * The empty file a fill makes, a mount point (swmtool fill root): bound
 * as any regular file is -- a byol nat VM's dns0 lands there.
 */
static void
test_bound_empty(void)
{
	char	root[128], p[PATH_MAX];
	int	rfd, fd = -1;

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	if (rfd != -1 && mkdir(p, 0755) == 0) {
		(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
		fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	}
	tally_check(fd != -1 && close(fd) == 0 && rbind(rfd) == 0 &&
	    names_gw(rfd), "an empty file of the volume: bound, the gateway");
	if (rfd != -1)
		(void)close(rfd);
}

static void
test_left_alone(void)
{
	char	root[128], p[PATH_MAX], q[PATH_MAX];
	int	rfd;

	/*
	 * An absolute link naming the host's path to a real file: folded
	 * inside the root, where no such path is -- the host's file is never
	 * reached.
	 */
	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	(void)snprintf(q, sizeof(q), "%s/target", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 &&
	    close(open(q, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    symlink(q, p) == 0 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to nothing on the volume") == 0 &&
	    mounts_at(q) == 0,
	    "a link to the host's path of a file: folded in the root, left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(q, sizeof(q), "%s/real", root);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	tally_check(rfd != -1 && mkdir(q, 0755) == 0 && symlink("real",
	    p) == 0 &&
	    snprintf(q, sizeof(q), "%s/real/resolv.conf", root) > 0 &&
	    close(open(q, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    left_alone(rfd, root) && mounts_at(q) == 0,
	    "/etc a link: left alone, nothing followed");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    mkfifo(p, 0644) == 0 && left_alone(rfd, root),
	    "a FIFO at resolv.conf: left alone, never opened to read");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    mkdir(p, 0755) == 0 && left_alone(rfd, root),
	    "a directory at resolv.conf: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 && left_alone(rfd, root),
	    "no resolv.conf: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	tally_check(rfd != -1 && left_alone(rfd, root), "no /etc: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* etc on a tmpfs of its own: another device than the root's. */
	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/etc", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 &&
	    mount("tmpfs", p, "tmpfs", 0, "mode=0755") == 0 &&
	    snprintf(p, sizeof(p), "%s/etc/resolv.conf", root) > 0 &&
	    close(open(p, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    left_alone(rfd, root) && strcmp(last_why, "not a regular file of the volume") == 0,
	    "resolv.conf on another device: left alone");
	if (rfd != -1)
		(void)close(rfd);
}

static void
test_run(void)
{
	char	root[128], p[PATH_MAX];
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
		tally_check(rfd != -1 && volume_file(root) == 0 &&
		    (before = mounts_at(p)) >= 0 &&
		    rbind(rfd) == -1 &&
		    mounts_at(p) == before, "%s", t[i].name);
		if (rfd != -1)
			(void)close(rfd);
	}

	rfd = scratch(root, sizeof(root), RUN_TMPFS);
	(void)snprintf(p, sizeof(p), "%s/run/resolv.conf", root);
	tally_check(rfd != -1 && volume_file(root) == 0 &&
	    close(open(p, O_WRONLY | O_CREAT, 0644)) == 0 &&
	    rbind(rfd) == -1,
	    "/run/resolv.conf already there: failed, never an old one taken");
	if (rfd != -1)
		(void)close(rfd);
}

static void
test_fold(void)
{
	static const struct {
		const char	*target;
		size_t		 len;
		const char	*want;		/* NULL: names no file */
	} t[] = {
		{ "../run/systemd/resolve/stub-resolv.conf", PATH_MAX,
		    "run/systemd/resolve/stub-resolv.conf" },
		{ "resolv.real", PATH_MAX, "etc/resolv.real" },
		{ "/run/x/resolv.conf", PATH_MAX, "run/x/resolv.conf" },
		{ "../../../../etc/real", PATH_MAX, "etc/real" },
		{ "/../x", PATH_MAX, "x" },
		{ "a//./b", PATH_MAX, "etc/a/b" },
		{ "/./x/../y", PATH_MAX, NULL },
		{ "../run/a/../resolv.conf", PATH_MAX, NULL },
		{ "nothere/../real", PATH_MAX, NULL },
		{ "../etc/../x", PATH_MAX, NULL },
		{ "../../x", PATH_MAX, "x" },
		{ "/../../run/x", PATH_MAX, "run/x" },
		{ "../run", PATH_MAX, "run" },
		{ "", PATH_MAX, NULL },
		{ "/", PATH_MAX, NULL },
		{ "x/", PATH_MAX, NULL },
		{ "../run/", PATH_MAX, NULL },
		{ ".", PATH_MAX, NULL },
		{ "..", PATH_MAX, NULL },
		{ "x/..", PATH_MAX, NULL },
		{ "x/.", PATH_MAX, NULL },
		{ "/..", PATH_MAX, NULL },
		{ "abc", 8, "etc/abc" },
		{ "abcd", 8, NULL },
		{ "x", 3, NULL },
		{ "/x", 2, "x" },
		{ "/x", 1, NULL },
		{ "/x", 0, NULL },
	};
	char	path[PATH_MAX], name[128];
	size_t	i;
	int	r;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(path, 'Z', sizeof(path));
		r = resolv_fold(t[i].target, path, t[i].len);
		(void)snprintf(name, sizeof(name), "fold \"%s\" (%zu): %s",
		    t[i].target, t[i].len, t[i].want ? t[i].want : "none");
		tally_check(t[i].want == NULL ? r == -1 : r == 0 &&
		    strcmp(path, t[i].want) == 0, "%s", name);
	}
}

/* A link to a regular file of the volume: that file bound over. */
static void
test_link_bound(void)
{
	char	root[128], p[PATH_MAX], q[PATH_MAX], d[PATH_MAX];
	char	opts[256];
	int	rfd;

	/*
	 * A bare sibling, resolvconf's layout; a decoy of the same name at the
	 * root, where a link followed from / and not etc/ would land.
	 */
	rfd = linked(root, sizeof(root), RUN_TMPFS, "resolv.real");
	(void)snprintf(q, sizeof(q), "%s/etc/resolv.real", root);
	(void)snprintf(d, sizeof(d), "%s/resolv.real", root);
	tally_check(rfd != -1 && file_at(q, "nameserver 1.1.1.1\n") == 0 &&
	    file_at(d, "decoy\n") == 0 && rbind(rfd) == 0 &&
	    strcmp(last_why, "bound") == 0,
	    "a link to a sibling: 0, bound");
	tally_check(names_gw(rfd),
	    "bound: the link, read in the root, names the "
	    "gateway");
	tally_check(names_gw_nobody(rfd), "bound: nobody reads it too");
	tally_check(mounts_at(q) == 1 && mounts_at(d) == 0 && holds(d,
	    "decoy\n"),
	    "bound: over the sibling, never the root's decoy");
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	tally_check(mounts_at(p) == 0, "bound: nothing mounted at the link");
	errno = 0;
	tally_check(open(q, O_WRONLY | O_CLOEXEC) == -1 && errno == EROFS &&
	    mount_opts(q, opts, sizeof(opts)) == 0 && has_opt(opts, "ro") &&
	    has_opt(opts, "nosuid") && has_opt(opts, "nodev") &&
	    has_opt(opts, "noexec"),
	    "bound: the target read-only, nosuid, nodev, noexec");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "../elsewhere/r");
	(void)snprintf(q, sizeof(q), "%s/elsewhere", root);
	tally_check(rfd != -1 && mkdir(q, 0755) == 0 &&
	    snprintf(q, sizeof(q), "%s/elsewhere/r", root) > 0 &&
	    file_at(q, "x\n") == 0 && rbind(rfd) == 0 && mounts_at(q) == 1 &&
	    names_gw(rfd), "a link up and over: bound over its target");
	if (rfd != -1)
		(void)close(rfd);

	/* ".." past the root stays at the root, as RESOLVE_IN_ROOT walks. */
	rfd = linked(root, sizeof(root), RUN_TMPFS, "../../../../etc/real");
	(void)snprintf(q, sizeof(q), "%s/etc/real", root);
	tally_check(rfd != -1 && file_at(q, "x\n") == 0 && rbind(rfd) == 0 &&
	    mounts_at(q) == 1 && names_gw(rfd),
	    "a link past the root: folded at it, bound over etc/real");
	if (rfd != -1)
		(void)close(rfd);
}

/* A link under run/: the file made on PID 1's tmpfs. */
static void
test_link_made(void)
{
	char	root[128], p[PATH_MAX], q[PATH_MAX];
	int	rfd;

	rfd = linked(root, sizeof(root), RUN_TMPFS,
	    "../run/systemd/resolve/stub-resolv.conf");
	tally_check(rfd != -1 && rbind(rfd) == 0 && strcmp(last_why,
	    "made") == 0,
	    "systemd-resolved's link: 0, made");
	tally_check(names_gw(rfd),
	    "made: the link, read in the root, names the "
	    "gateway");
	tally_check(names_gw_nobody(rfd), "made: nobody reads it too");
	(void)snprintf(p, sizeof(p), "%s/run/systemd", root);
	(void)snprintf(q, sizeof(q), "%s/run/systemd/resolve", root);
	tally_check(mode_is(p, 0755, S_IFDIR) && mode_is(q, 0755, S_IFDIR),
	    "made: each directory root's, 0755 under umask 077");
	(void)snprintf(q, sizeof(q), "%s/run/systemd/resolve/stub-resolv.conf",
	    root);
	tally_check(mode_is(q, 0444, S_IFREG),
	    "made: the file root's, 0444 under "
	    "umask 077");
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", root);
	tally_check(mounts_at(p) == 0 && mounts_at(q) == 0,
	    "made: nothing mounted");
	tally_check(rfd != -1 && rbind(rfd) == 1 &&
	    strstr(last_why, "directory already made") != NULL &&
	    holds(q, "nameserver 100.64.0.9\n"),
	    "made twice: the second left alone, the first as it was");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/run/x/resolv.conf");
	tally_check(rfd != -1 && rbind(rfd) == 0 && names_gw(rfd),
	    "an absolute link under /run: made");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/run/resolv.conf");
	tally_check(rfd != -1 && rbind(rfd) == 0 && names_gw(rfd),
	    "a link to /run/resolv.conf, none there: made");
	if (rfd != -1)
		(void)close(rfd);

	/* O_EXCL: a file already at the name is never taken or written. */
	rfd = linked(root, sizeof(root), RUN_TMPFS, "/run/resolv.conf");
	(void)snprintf(q, sizeof(q), "%s/run/resolv.conf", root);
	tally_check(rfd != -1 && file_at(q, "old\n") == 0 && rbind(rfd) == 1 &&
	    strstr(last_why, "file already made") != NULL &&
	    holds(q, "old\n"),
	    "a link to a file already on /run: left alone, the file as it was");
	if (rfd != -1)
		(void)close(rfd);

	/* A directory PID 1 or anyone made is never written into. */
	rfd = linked(root, sizeof(root), RUN_TMPFS,
	    "../run/systemd/resolve/stub-resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/run/systemd", root);
	(void)snprintf(q, sizeof(q), "%s/run/systemd/resolve", root);
	tally_check(rfd != -1 && mkdir(p, 0700) == 0 && rbind(rfd) == 1 &&
	    strstr(last_why, "directory already made") != NULL && absent(q),
	    "run/systemd already made: left alone, nothing made in it");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS,
	    "../run/systemd/resolve/stub-resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/run/systemd", root);
	(void)snprintf(q, sizeof(q), "%s/run/else", root);
	tally_check(rfd != -1 && mkdir(q, 0755) == 0 && symlink("else",
	    p) == 0 &&
	    rbind(rfd) == 1 && strstr(last_why, "directory already made") !=
	    NULL && snprintf(q, sizeof(q), "%s/run/else/resolve", root) > 0 &&
	    absent(q), "run/systemd a link: left alone, never followed");
	if (rfd != -1)
		(void)close(rfd);
}

/* A link into a /run not PID 1's tmpfs: failed, nothing made anywhere. */
static void
test_link_run(void)
{
	static const struct {
		int		 run;
		const char	*left;		/* what must not be made */
		const char	*name;
	} t[] = {
		{ RUN_RAMFS, "run/systemd", "a link into a ramfs /run: failed, "
		    "nothing made" },
		{ RUN_PLAIN, "run/systemd", "a link into the root's own /run: "
		    "failed, nothing made" },
		{ RUN_LINK, "tmp/systemd", "a link into a linked /run: failed, "
		    "nothing made" },
	};
	char	root[128], p[PATH_MAX];
	size_t	i;
	int	rfd;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		rfd = linked(root, sizeof(root), t[i].run,
		    "../run/systemd/resolve/stub-resolv.conf");
		(void)snprintf(p, sizeof(p), "%s/%s", root, t[i].left);
		tally_check(rfd != -1 && rbind(rfd) == -1 &&
		    strcmp(last_why, "no /run of its own") == 0 && absent(p),
		    "%s", t[i].name);
		if (rfd != -1)
			(void)close(rfd);
	}

	/*
	 * PID 1's tmpfs, but no room: failed, no file left (directories past
	 * the first one made are left, empty).
	 */
	rfd = linked(root, sizeof(root), RUN_RO,
	    "../run/systemd/resolve/stub-resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/run/systemd", root);
	tally_check(rfd != -1 && rbind(rfd) == -1 &&
	    strcmp(last_why, "a directory of the link's") == 0 && absent(p),
	    "a link into a read-only /run: failed, no directory made");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_RO, "/run/resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/run/resolv.conf", root);
	tally_check(rfd != -1 && rbind(rfd) == -1 &&
	    strcmp(last_why, "the link's file") == 0 && absent(p),
	    "a link to a file on a read-only /run: failed, none made");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_FULL, "/run/resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/run/resolv.conf", root);
	tally_check(rfd != -1 && rbind(rfd) == -1 &&
	    strcmp(last_why, "the link's file") == 0 && absent(p),
	    "a link to a file on a full /run: failed, no empty file left");
	if (rfd != -1)
		(void)close(rfd);

	rfd = scratch(root, sizeof(root), RUN_FULL);
	(void)snprintf(p, sizeof(p), "%s/run/resolv.conf", root);
	tally_check(rfd != -1 && volume_file(root) == 0 && rbind(rfd) == -1 &&
	    strcmp(last_why, "no /run/resolv.conf of its own") == 0 &&
	    absent(p), "a regular file, /run full: failed, no empty source left");
	if (rfd != -1)
		(void)close(rfd);
}

/* A link to anything else: left alone, nothing mounted or made. */
static void
test_link_left(void)
{
	char	root[128], p[PATH_MAX], q[PATH_MAX], big[PATH_MAX];
	size_t	i;
	int	rfd;

	rfd = linked(root, sizeof(root), RUN_TMPFS, "resolv.l2");
	(void)snprintf(p, sizeof(p), "%s/etc/resolv.l2", root);
	(void)snprintf(q, sizeof(q), "%s/etc/resolv.real", root);
	tally_check(rfd != -1 && symlink("resolv.real", p) == 0 &&
	    file_at(q, "x\n") == 0 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to a link, or through one") == 0 && mounts_at(q) == 0,
	    "a link to a link: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/d/resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/real", root);
	(void)snprintf(q, sizeof(q), "%s/real/resolv.conf", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 && file_at(q,
	    "x\n") == 0 &&
	    snprintf(p, sizeof(p), "%s/d", root) > 0 &&
	    symlink("real", p) == 0 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to a link, or through one") == 0 && mounts_at(q) == 0,
	    "a link through a linked directory: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "resolv.conf");
	tally_check(rfd != -1 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to a link, or through one") == 0,
	    "a link to itself: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/nothing");
	tally_check(rfd != -1 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to nothing on the volume") == 0,
	    "a link to nothing outside /run: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/dir");
	(void)snprintf(p, sizeof(p), "%s/dir", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 && left_alone(rfd, root) &&
	    strcmp(last_why, "not a regular file of the volume") == 0 && mounts_at(p) == 0,
	    "a link to a directory: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/fifo");
	(void)snprintf(p, sizeof(p), "%s/fifo", root);
	tally_check(rfd != -1 && mkfifo(p, 0644) == 0 && left_alone(rfd,
	    root) &&
	    strcmp(last_why, "not a regular file of the volume") == 0,
	    "a link to a FIFO: left alone, never opened to read");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "/mnt/f");
	(void)snprintf(p, sizeof(p), "%s/mnt", root);
	(void)snprintf(q, sizeof(q), "%s/mnt/f", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 &&
	    mount("tmpfs", p, "tmpfs", 0, "mode=0755") == 0 &&
	    file_at(q, "x\n") == 0 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to another device") == 0 &&
	    mounts_at(q) == 0, "a link to another device: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* To no file: run itself, a directory, or past what a path holds. */
	rfd = linked(root, sizeof(root), RUN_TMPFS, "../run");
	tally_check(rfd != -1 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to no file") == 0,
	    "a link to ../run: left alone");
	if (rfd != -1)
		(void)close(rfd);

	rfd = linked(root, sizeof(root), RUN_TMPFS, "../run/");
	tally_check(rfd != -1 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to no file") == 0,
	    "a link to ../run/: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* A ".." after a name of the link's: never folded as text. */
	rfd = linked(root, sizeof(root), RUN_TMPFS, "../run/a/../resolv.conf");
	(void)snprintf(p, sizeof(p), "%s/run/a", root);
	(void)snprintf(q, sizeof(q), "%s/run/resolv.conf", root);
	tally_check(rfd != -1 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to no file") == 0 && absent(p) &&
	    absent(q), "a link up from a name of its own: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* A mount of the volume's own device: NO_XDEV, not st_dev, refuses. */
	rfd = linked(root, sizeof(root), RUN_TMPFS, "/bnd/f");
	(void)snprintf(p, sizeof(p), "%s/src", root);
	(void)snprintf(q, sizeof(q), "%s/bnd", root);
	tally_check(rfd != -1 && mkdir(p, 0755) == 0 && mkdir(q, 0755) == 0 &&
	    mount(p, q, NULL, MS_BIND, NULL) == 0 &&
	    snprintf(q, sizeof(q), "%s/bnd/f", root) > 0 &&
	    file_at(q, "x\n") == 0 && left_alone(rfd, root) &&
	    strcmp(last_why, "a link to another device") == 0 &&
	    mounts_at(q) == 0, "a link through a bind of the volume: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* The longest a link holds, PATH_MAX - 1: too long to fold. */
	for (i = 0; i + 2 < PATH_MAX - 1; i += 2)
		memcpy(big + i, "a/", 2);
	big[i++] = 'a';
	big[i] = '\0';
	rfd = linked(root, sizeof(root), RUN_TMPFS, big);
	tally_check(rfd != -1 && strlen(big) == PATH_MAX - 1 &&
	    left_alone(rfd, root) && strcmp(last_why, "a link to no file") == 0,
	    "a link of PATH_MAX - 1 bytes, too long to fold: left alone");
	if (rfd != -1)
		(void)close(rfd);

	/* PATH_MAX - 1 bytes that fold short: read whole, or not bound. */
	big[0] = '/';
	for (i = 1; i + 2 < PATH_MAX - 2; i += 2)
		memcpy(big + i, "./", 2);
	memcpy(big + i, "xy", sizeof("xy"));
	rfd = linked(root, sizeof(root), RUN_TMPFS, big);
	(void)snprintf(q, sizeof(q), "%s/xy", root);
	tally_check(rfd != -1 && strlen(big) == PATH_MAX - 1 &&
	    file_at(q, "x\n") == 0 && rbind(rfd) == 0 && names_gw(rfd),
	    "a link of PATH_MAX - 1 bytes, folding short: read whole, bound");
	if (rfd != -1)
		(void)close(rfd);
}

int
main(void)
{
	const char	*strict = getenv("FAIL_ON_SKIP");
	char		 why[128];

	tally_unplanned();
	test_fold();
	if (geteuid() != 0) {
		tally_check(resolv_bind(-1, GW, why, sizeof(why)) == 1,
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
	test_bound_empty();
	test_left_alone();
	test_run();
	test_link_bound();
	test_link_made();
	test_link_run();
	test_link_left();
	(void)umount2(top, MNT_DETACH);
	(void)rmdir(top);
done:
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (tally_done());
}
