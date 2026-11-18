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

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>

#include <linux/openat2.h>

#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "beneath.h"

int
openat_beneath(int dirfd, const char *rel, int flags, mode_t mode,
    uint64_t resolve)
{
	struct open_how	how;

	memset(&how, 0, sizeof(how));
	how.flags = (uint64_t)(flags | O_CLOEXEC);
	how.mode = mode;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS | resolve;
	return ((int)syscall(SYS_openat2, dirfd, rel, &how, sizeof(how)));
}

int
mkdir_beneath(int dirfd, const char *path, mode_t mode)
{
	char	buf[PATH_MAX], *c, *next;
	int	fd, sub, saved;

	if (path[0] == '\0' || strlen(path) >= sizeof(buf)) {
		errno = path[0] == '\0' ? EINVAL : ENAMETOOLONG;
		return (-1);
	}
	memcpy(buf, path, strlen(path) + 1);
	/* O_PATH: a directory searched, never read (a 0711 one too). */
	if (path[0] == '/')
		fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	else
		fd = openat(dirfd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return (-1);
	for (c = buf; c != NULL; c = next) {
		if ((next = strchr(c, '/')) != NULL)
			*next++ = '\0';
		if (c[0] == '\0' || strcmp(c, ".") == 0)
			continue;
		if (strcmp(c, "..") == 0) {
			errno = EINVAL;
			break;
		}
		if ((mkdirat(fd, c, mode) != 0 && errno != EEXIST) ||
		    (sub = openat_beneath(fd, c, O_PATH | O_DIRECTORY, 0,
		    0)) < 0)
			break;
		(void)close(fd);
		fd = sub;
	}
	saved = errno;
	(void)close(fd);
	errno = saved;
	return (c == NULL ? 0 : -1);
}

DIR *
opendir_at(int dirfd)
{
	DIR	*d;
	int	 fd;

	if ((fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (NULL);
	if ((d = fdopendir(fd)) == NULL)
		(void)close(fd);
	return (d);
}

/*
 * A walk's way down: each directory it is in below the first, by its
 * name in its parent, its stat as first seen (the identity the way up
 * checks), where its parent's read resumes, and how long the path was
 * before it.  On the heap: a walk holds one directory open, however
 * deep the tree.
 */
struct level {
	char		name[NAME_MAX + 1];
	struct stat	sb;
	long		off;
	size_t		plen;
};

/* A walk's path below its top, grown as it goes down. */
struct wpath {
	char	*b;
	size_t	 len, max;
};

/*
 * p's path at its length at, then name, a slash between when the path
 * is not empty.  The new length, or 0 with errno (ENOMEM).
 */
static size_t
wpath_put(struct wpath *p, size_t at, const char *name)
{
	size_t	n = strlen(name), want = at + (at != 0) + n + 1;
	char	*t;

	if (want > p->max) {
		if ((t = realloc(p->b, want * 2)) == NULL)
			return (0);
		p->b = t;
		p->max = want * 2;
	}
	if (at != 0)
		p->b[at++] = '/';
	memcpy(p->b + at, name, n + 1);
	return (p->len = at + n);
}

/*
 * fd's parent, by "..", checked to be the directory the walk came down
 * from (want, its stat): fd closed either way.  The parent's fd, or -1
 * with errno.
 */
static int
walk_up(int fd, const struct stat *want)
{
	struct stat	st;
	int		up, saved;

	up = openat(fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	saved = errno;
	(void)close(fd);
	if (up < 0) {
		errno = saved;
		return (-1);
	}
	if (fstat(up, &st) != 0 || st.st_dev != want->st_dev ||
	    st.st_ino != want->st_ino) {
		(void)close(up);
		errno = ESTALE;
		return (-1);
	}
	return (up);
}

int
walk_beneath(int dirfd, const char *name, walk_fn file, walk_fn dir,
    void *arg)
{
	struct level	*l = NULL, *t;
	struct wpath	 p = { NULL, 0, 0 };
	struct dirent	*de;
	struct stat	 sb, st;
	DIR		*d;
	size_t		 n = 0, max = 0, here;
	long		 off = 0;
	int		 fd, sub, down, saved, rerr, rc = -1;

	if (fstatat(dirfd, name, &sb, AT_SYMLINK_NOFOLLOW) != 0)
		return (-1);
	if (!S_ISDIR(sb.st_mode))
		return (file(dirfd, name, "", &sb, arg));
	if ((fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	if (wpath_put(&p, 0, "") != 0 || p.b == NULL) {
		(void)close(fd);
		return (-1);
	}
	for (;;) {
		if ((sub = dup(fd)) < 0 || (d = fdopendir(sub)) == NULL) {
			if (sub >= 0)
				(void)close(sub);
			break;
		}
		seekdir(d, off);
		down = 0;
		here = p.len;
		for (;;) {
			errno = 0;
			if ((de = readdir(d)) == NULL)
				break;
			if (strcmp(de->d_name, ".") == 0 ||
			    strcmp(de->d_name, "..") == 0)
				continue;
			if (fstatat(fd, de->d_name, &st,
			    AT_SYMLINK_NOFOLLOW) != 0)
				break;
			if (!S_ISDIR(st.st_mode)) {
				if (wpath_put(&p, here, de->d_name) == 0 ||
				    file(fd, de->d_name, p.b, &st, arg) != 0)
					break;
				p.b[p.len = here] = '\0';
				continue;
			}
			if (n == max) {
				if ((t = reallocarray(l, max * 2 + 16,
				    sizeof(*l))) == NULL)
					break;
				l = t;
				max = max * 2 + 16;
			}
			(void)strlcpy(l[n].name, de->d_name,
			    sizeof(l[n].name));
			l[n].sb = st;
			l[n].plen = here;
			l[n++].off = telldir(d);
			down = 1;
			break;
		}
		/* NULL with errno set: the read failed, not the end. */
		rerr = de == NULL ? errno : -1;
		saved = errno;
		(void)closedir(d);
		errno = saved;
		if (down) {
			t = &l[n - 1];
			if (wpath_put(&p, here, t->name) == 0)
				break;
			if ((sub = openat(fd, t->name, O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW | O_CLOEXEC)) < 0)
				break;
			if (fstat(sub, &st) != 0 || st.st_dev != t->sb.st_dev ||
			    st.st_ino != t->sb.st_ino) {
				(void)close(sub);
				errno = ESTALE;
				break;
			}
			(void)close(fd);
			fd = sub;
			off = 0;
			continue;
		}
		if (rerr != 0)
			break;
		/* This directory done: its parent's walk goes on. */
		if (n == 0) {
			(void)close(fd);
			fd = -1;
			rc = dir(dirfd, name, "", &sb, arg);
			break;
		}
		t = &l[--n];
		if ((fd = walk_up(fd, n > 0 ? &l[n - 1].sb : &sb)) < 0 ||
		    dir(fd, t->name, p.b, &t->sb, arg) != 0)
			break;
		p.b[p.len = t->plen] = '\0';
		off = t->off;
	}
	saved = errno;
	if (fd >= 0)
		(void)close(fd);
	free(l);
	free(p.b);
	errno = saved;
	return (rc);
}

/* walk's for remove_beneath: a file unlinked, a directory removed. */
static int
rm_file(int dirfd, const char *name, const char *path,
    const struct stat *sb, void *arg)
{
	(void)path;
	(void)sb;
	(void)arg;
	return (unlinkat(dirfd, name, 0));
}

static int
rm_dir(int dirfd, const char *name, const char *path,
    const struct stat *sb, void *arg)
{
	(void)path;
	(void)sb;
	(void)arg;
	return (unlinkat(dirfd, name, AT_REMOVEDIR));
}

int
remove_beneath(int dirfd, const char *name)
{
	if (unlinkat(dirfd, name, 0) == 0 || errno == ENOENT)
		return (0);
	if (errno != EISDIR && errno != EPERM)
		return (-1);
	return (walk_beneath(dirfd, name, rm_file, rm_dir, NULL));
}

/* A POSIX ACL's xattr (linux/posix_acl_xattr.h): a version, entries. */
#define SHIFT_ACL_VERSION	2
#define SHIFT_ACL_USER		0x02
#define SHIFT_ACL_GROUP		0x08
#define SHIFT_ACL_MAX		65536	/* XATTR_SIZE_MAX */

struct shift_acl_entry {
	uint16_t	tag;
	uint16_t	perm;
	uint32_t	id;
};

/*
 * name's POSIX ACLs, its access and its default one, each named user's
 * and group's id moved as its owner's are; one outside its range stops
 * it, ERANGE.  Through /proc/self/fd/<dirfd>/name, no link followed at
 * its end.  0, or -1 with errno.
 */
static int
shift_acl(int dirfd, const char *name, const struct shift *r)
{
	static const char *const	attr[2] = { "system.posix_acl_access",
	    "system.posix_acl_default" };
	struct shift_acl_entry		e;
	unsigned char			b[SHIFT_ACL_MAX];
	char				p[PATH_MAX];
	unsigned long			id, from, to;
	uint32_t			v;
	ssize_t				n, at;
	int				i;

	(void)snprintf(p, sizeof(p), "/proc/self/fd/%d/%s", dirfd, name);
	for (i = 0; i < 2; i++) {
		if ((n = lgetxattr(p, attr[i], b, sizeof(b))) < 0) {
			if (errno == ENODATA || errno == EOPNOTSUPP)
				continue;
			return (-1);
		}
		memcpy(&v, b, sizeof(v));
		if (n < (ssize_t)sizeof(v) || le32toh(v) != SHIFT_ACL_VERSION ||
		    (n - (ssize_t)sizeof(v)) % (ssize_t)sizeof(e) != 0) {
			errno = EINVAL;
			return (-1);
		}
		for (at = sizeof(v); at < n; at += sizeof(e)) {
			memcpy(&e, b + at, sizeof(e));
			if (le16toh(e.tag) == SHIFT_ACL_USER) {
				from = r->uf;
				to = r->ut;
			} else if (le16toh(e.tag) == SHIFT_ACL_GROUP) {
				from = r->gf;
				to = r->gt;
			} else
				continue;
			if ((id = le32toh(e.id)) - from >= r->n) {
				errno = ERANGE;
				return (-1);
			}
			e.id = htole32((uint32_t)(id - from + to));
			memcpy(b + at, &e, sizeof(e));
		}
		if (lsetxattr(p, attr[i], b, (size_t)n, 0) != 0)
			return (-1);
	}
	return (0);
}

/*
 * One entry of shift_beneath's: name in dirfd, as lstat found it (sb),
 * its owner moved from [r->uf, r->uf + n) to [r->ut, ...), its group
 * from [r->gf, ...) to [r->gt, ...), its ACLs' ids with them.  A
 * hard link met again, its ids moved already, is passed.  chown drops a
 * file's setuid and setgid bits: they are put back, on the file opened
 * by name with no link followed.
 */
static int
shift_one(int dirfd, const char *name, const struct stat *sb,
    const struct shift *r)
{
	unsigned long	n = r->n;
	struct stat	st;
	int		fd, rc;

	if (sb->st_nlink > 1 && !S_ISDIR(sb->st_mode) &&
	    sb->st_uid - r->ut < n && sb->st_gid - r->gt < n)
		return (0);
	if (sb->st_uid - r->uf >= n || sb->st_gid - r->gf >= n) {
		errno = ERANGE;
		return (-1);
	}
	if (fchownat(dirfd, name, (uid_t)(sb->st_uid - r->uf + r->ut),
	    (gid_t)(sb->st_gid - r->gf + r->gt), AT_SYMLINK_NOFOLLOW) != 0)
		return (-1);
	if (!S_ISLNK(sb->st_mode) && shift_acl(dirfd, name, r) != 0)
		return (-1);
	if (!S_ISREG(sb->st_mode) || (sb->st_mode & (S_ISUID | S_ISGID)) == 0)
		return (0);
	if ((fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (-1);
	rc = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    fchmod(fd, sb->st_mode & 07777) == 0 ? 0 : -1;
	(void)close(fd);
	return (rc);
}

/* walk's for shift_beneath: each entry, a directory after its own. */
static int
shift_at(int dirfd, const char *name, const char *path,
    const struct stat *sb, void *arg)
{
	(void)path;
	return (shift_one(dirfd, name, sb, arg));
}

int
shift_beneath(int dirfd, const char *name, const struct shift *r)
{
	return (walk_beneath(dirfd, name, shift_at, shift_at,
	    (void *)(uintptr_t)r));
}
