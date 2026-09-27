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

#include <errno.h>
#include <fcntl.h>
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
 * The source, "nameserver <dns>" in run/resolv.conf: made there, never an
 * old one taken, on a tmpfs mounted there -- another device than the
 * root's.  Its descriptor, or -1.
 */
static int
resolv_source(int root, uint32_t dns)
{
	struct statfs	sfs;
	struct stat	st, rst;
	struct in_addr	in;
	char		line[32], a[INET_ADDRSTRLEN];
	int		run, fd, n;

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
	fd = openat(run, "resolv.conf", O_RDWR | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0444);
	(void)close(run);
	if (fd == -1)
		return (-1);
	in.s_addr = htonl(dns);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	n = snprintf(line, sizeof(line), "nameserver %s\n", a);
	if (write(fd, line, (size_t)n) != n) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
resolv_bind(int root, uint32_t dns, char *why, size_t len)
{
	struct mount_attr	attr;
	struct stat		rst, tst;
	int			src, etc, tgt, tree, r;

	/* The target first: nothing is made for a volume that has none. */
	if ((etc = openat(root, "etc", O_PATH | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1)
		return (said(1, why, len, "no /etc of its own (a link?)"));
	tgt = openat(etc, "resolv.conf", O_PATH | O_NOFOLLOW | O_CLOEXEC);
	(void)close(etc);
	if (tgt == -1)
		return (said(1, why, len, "no /etc/resolv.conf"));
	if (fstat(tgt, &tst) != 0 || fstat(root, &rst) != 0 ||
	    !S_ISREG(tst.st_mode) || tst.st_dev != rst.st_dev) {
		(void)close(tgt);
		return (said(1, why, len, "/etc/resolv.conf is not a regular "
		    "file of the volume"));
	}
	if ((src = resolv_source(root, dns)) == -1) {
		(void)close(tgt);
		return (said(-1, why, len, "no /run/resolv.conf of its own"));
	}
	/*
	 * A clone of the source, by its descriptor, made read-only before
	 * it is attached, so it is never writable where the volume's name
	 * points.
	 */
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
