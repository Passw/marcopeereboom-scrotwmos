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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* O_PATH */
#endif

#include "kernel/resolv.h"

#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>

#include <arpa/inet.h>

#include <linux/magic.h>	/* TMPFS_MAGIC */
#include <linux/mount.h>	/* the new mount API's flags, struct mount_attr */
#include <linux/openat2.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* A line for the log; r is returned. */
static int
said(int r, char *why, size_t len, const char *what)
{
	(void)strlcpy(why, what, len);
	return (r);
}

/*
 * root's run/: a tmpfs mounted there -- another device than the root's,
 * so PID 1's, not the volume's.  Its descriptor, or -1 (EXDEV when it is
 * the volume's).
 */
static int
run_open(int root)
{
	struct statfs	sfs;
	struct stat	st, rst;
	int		run;

	if ((run = openat(root, "run", O_PATH | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1)
		return (-1);
	if (fstatfs(run, &sfs) != 0 || sfs.f_type != TMPFS_MAGIC ||
	    fstat(run, &st) != 0 || fstat(root, &rst) != 0 ||
	    st.st_dev == rst.st_dev) {
		(void)close(run);
		errno = EXDEV;
		return (-1);
	}
	return (run);
}

/*
 * name made new in dir, 0444 whatever the umask, "nameserver <dns>"; on
 * a failure, none left there, and errno the failure's (EIO a short write).
 */
static int
line_make(int dir, const char *name, uint32_t dns)
{
	struct in_addr	in;
	char		line[32], a[INET_ADDRSTRLEN];
	int		fd, n, e;

	if ((fd = openat(dir, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0444)) == -1)
		return (-1);
	in.s_addr = htonl(dns);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	n = snprintf(line, sizeof(line), "nameserver %s\n", a);
	errno = EIO;
	if (fchmod(fd, 0444) != 0 || write(fd, line, (size_t)n) != n) {
		e = errno;
		(void)close(fd);
		(void)unlinkat(dir, name, 0);	/* ours: O_EXCL made it */
		errno = e;
		return (-1);
	}
	return (fd);
}

/*
 * The source, run/resolv.conf, made there -- never an old one taken.  Its
 * descriptor, or -1.
 */
static int
resolv_source(int root, uint32_t dns)
{
	int	run, fd;

	if ((run = run_open(root)) == -1)
		return (-1);
	fd = line_make(run, "resolv.conf", dns);
	(void)close(run);
	return (fd);
}

/*
 * tgt, a regular file on root's device, covered by the source: a clone of
 * it, by its descriptor, made read-only before it is attached, so it is
 * never writable where the volume's name points.  tgt is closed.
 */
static int
bind_over(int root, int tgt, uint32_t dns, char *why, size_t len)
{
	struct mount_attr	attr;
	struct stat		rst, tst;
	int			src, tree, r;

	if (fstat(tgt, &tst) != 0 || fstat(root, &rst) != 0 ||
	    !S_ISREG(tst.st_mode) || tst.st_dev != rst.st_dev) {
		(void)close(tgt);
		return (said(1, why, len, "not a regular file of the "
		    "volume"));
	}
	if ((src = resolv_source(root, dns)) == -1) {
		(void)close(tgt);
		return (said(-1, why, len, "no /run/resolv.conf of its own"));
	}
	tree = (int)syscall(SYS_open_tree, src, "", OPEN_TREE_CLONE |
	    OPEN_TREE_CLOEXEC | AT_EMPTY_PATH);
	(void)close(src);
	if (tree == -1) {
		(void)close(tgt);
		return (said(-1, why, len, "open_tree"));
	}
	memset(&attr, 0, sizeof(attr));
	attr.attr_set = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID |
	    MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC;
	r = (int)syscall(SYS_mount_setattr, tree, "", AT_EMPTY_PATH, &attr,
	    sizeof(attr));
	if (r == 0)
		r = (int)syscall(SYS_move_mount, tree, "", tgt, "",
		    MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH);
	(void)close(tree);
	(void)close(tgt);
	if (r != 0)
		return (said(-1, why, len, "the bind"));
	return (said(0, why, len, "bound"));
}

int
resolv_fold(const char *target, char *path, size_t len)
{
	const char	*p, *e;
	size_t		 n = 0, base = 0, c;
	int		 dir = 1;	/* the last name a directory's */

	if (len == 0 || ((c = strlen(target)) > 0 && target[c - 1] == '/'))
		return (-1);
	if (target[0] != '/') {
		if (len < sizeof("etc"))
			return (-1);
		memcpy(path, "etc", sizeof("etc"));
		n = base = sizeof("etc") - 1;
	}
	for (p = target; *p != '\0'; p = *e == '\0' ? e : e + 1) {
		if ((e = strchr(p, '/')) == NULL)
			e = p + strlen(p);
		c = (size_t)(e - p);
		dir = 1;
		if (c == 0 || (c == 1 && p[0] == '.'))
			continue;
		if (c == 2 && p[0] == '.' && p[1] == '.') {
			/*
			 * Up from etc/, or at the root: directories that are
			 * there.  Up from a name of the target's, the kernel
			 * walks that name, which need not be: refused.
			 */
			if (n > base)
				return (-1);
			n = base = 0;
			continue;
		}
		if (n + (n > 0) + c + 1 > len)
			return (-1);
		if (n > 0)
			path[n++] = '/';
		memcpy(path + n, p, c);
		n += c;
		dir = 0;
	}
	path[n] = '\0';
	return (dir ? -1 : 0);
}

/*
 * path under run/ (after "run/"): each directory made new below run/ --
 * one already there refused -- 0755 whatever the umask, and the file made
 * in the last.
 */
static int
run_make(int root, char *path, uint32_t dns, char *why, size_t len)
{
	char	*p, *s;
	int	 d, sub, fd, e;

	if ((d = run_open(root)) == -1)
		return (said(-1, why, len, "no /run of its own"));
	for (p = path; (s = strchr(p, '/')) != NULL; p = s + 1) {
		*s = '\0';
		if (mkdirat(d, p, 0755) != 0) {
			e = errno;
			(void)close(d);
			return (e == EEXIST ? said(1, why, len, "a link "
			    "through a directory already made") : said(-1, why,
			    len, "a directory of the link's"));
		}
		sub = openat(d, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC);
		(void)close(d);
		if (sub == -1 || fchmod(sub, 0755) != 0) {
			if (sub != -1)
				(void)close(sub);
			return (said(-1, why, len, "a directory of the link's"));
		}
		d = sub;
	}
	fd = line_make(d, p, dns);
	e = errno;
	(void)close(d);
	if (fd == -1)
		return (e == EEXIST ? said(1, why, len, "a link to a file "
		    "already made") : said(-1, why, len, "the link's file"));
	(void)close(fd);
	return (said(0, why, len, "made"));
}

/*
 * lnk, etc/resolv.conf opened as the link itself: its target read once,
 * as data, folded, and followed by rule -- under run/, made there;
 * elsewhere, bound over when a regular file of the volume that no link
 * leads to and no mount holds.
 */
static int
resolv_link(int root, int lnk, uint32_t dns, char *why, size_t len)
{
	struct open_how	how;
	char		target[PATH_MAX + 1], path[PATH_MAX];
	ssize_t		n;
	int		tgt;

	if ((n = readlinkat(lnk, "", target, sizeof(target))) == -1)
		return (said(-1, why, len, "the link unread"));
	if (n >= PATH_MAX)
		return (said(1, why, len, "a link too long"));
	target[n] = '\0';
	if (resolv_fold(target, path, sizeof(path)) != 0)
		return (said(1, why, len, "a link to no file"));
	if (strncmp(path, "run/", sizeof("run/") - 1) == 0)
		return (run_make(root, path + sizeof("run/") - 1, dns, why,
		    len));
	if (strcmp(path, "run") == 0)
		return (said(1, why, len, "a link to no file"));
	memset(&how, 0, sizeof(how));
	how.flags = O_PATH | O_CLOEXEC;	/* the last name a link: ELOOP */
	how.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS;
	if ((tgt = (int)syscall(SYS_openat2, root, path, &how,
	    sizeof(how))) == -1)
		return (said(1, why, len, errno == ELOOP ? "a link to a link, "
		    "or through one" : errno == EXDEV ? "a link to another "
		    "device" : errno == ENOENT ? "a link to nothing on the "
		    "volume" : "a link not followed"));
	return (bind_over(root, tgt, dns, why, len));
}

int
resolv_bind(int root, uint32_t dns, char *why, size_t len)
{
	struct stat	st;
	int		etc, tgt, r;

	/* The target first: nothing is made for a volume that has none. */
	if ((etc = openat(root, "etc", O_PATH | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1)
		return (said(1, why, len, "no /etc of its own (a link?)"));
	tgt = openat(etc, "resolv.conf", O_PATH | O_NOFOLLOW | O_CLOEXEC);
	(void)close(etc);
	if (tgt == -1)
		return (said(1, why, len, "no /etc/resolv.conf"));
	if (fstat(tgt, &st) == 0 && S_ISLNK(st.st_mode)) {
		r = resolv_link(root, tgt, dns, why, len);
		(void)close(tgt);
		return (r);
	}
	return (bind_over(root, tgt, dns, why, len));
}
