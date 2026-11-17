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
	if (path[0] == '/')
		fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	else
		fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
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
		    (sub = openat(fd, c, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0)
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

int
remove_beneath(int dirfd, const char *name)
{
	struct dirent	*de;
	DIR		*d;
	int		 fd, saved, rc = 0;

	if (unlinkat(dirfd, name, 0) == 0 || errno == ENOENT)
		return (0);
	if (errno != EISDIR && errno != EPERM)
		return (-1);
	if ((fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	if ((d = fdopendir(fd)) == NULL) {
		saved = errno;
		(void)close(fd);
		errno = saved;
		return (-1);
	}
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0 &&
		    remove_beneath(fd, de->d_name) != 0)
			rc = -1;
	saved = errno;
	(void)closedir(d);
	if (rc == 0 && unlinkat(dirfd, name, AT_REMOVEDIR) != 0)
		return (-1);
	errno = saved;
	return (rc);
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

int
shift_beneath(int dirfd, const char *name, const struct shift *r)
{
	struct dirent	*de;
	struct stat	 sb;
	DIR		*d;
	int		 fd, saved, rc = 0;

	if (fstatat(dirfd, name, &sb, AT_SYMLINK_NOFOLLOW) != 0)
		return (-1);
	if (!S_ISDIR(sb.st_mode))
		return (shift_one(dirfd, name, &sb, r));
	if ((fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	if ((d = fdopendir(fd)) == NULL) {
		saved = errno;
		(void)close(fd);
		errno = saved;
		return (-1);
	}
	while (rc == 0 && (de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			rc = shift_beneath(fd, de->d_name, r);
	saved = errno;
	(void)closedir(d);
	errno = saved;
	/* The directory after what is in it: its ids its range's to the end. */
	return (rc == 0 ? shift_one(dirfd, name, &sb, r) : -1);
}
