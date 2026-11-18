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
 * A tree's sum (ct_tree_sum) and an image's (CT_SUM beside it): each
 * entry's path below the top, its type, mode, owner, group, its xattrs
 * (security.capability, the POSIX ACLs, any other) and, by type, a
 * file's size and content's sha256, a link's target, a device's number;
 * a hard link's entry the first path of its file too.  The entries
 * sorted by path, the sum the sha256 of each path and its entry's
 * sha256 in turn.  The order the file system lists them in, and the
 * times, change nothing.  Walked by walk_beneath: no link followed.
 */

#include "installer/ct.h"
#include "lib/libsession/beneath.h"

#include <sys/sysmacros.h>
#include <sys/xattr.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SUM_XATTR_MAX	65536	/* XATTR_SIZE_MAX, a list's or a value's */

struct sum_entry {
	char	*path;
	dev_t	 dev;
	ino_t	 ino;
	int	 links;		/* a file with more than one name */
	uint8_t	 d[SHA256_LEN];
};

struct sum_walk {
	struct sum_entry	*e;
	size_t			 n, max;
	char			 b[SUM_XATTR_MAX];
};

/*
 * name in dirfd's content into c: the file lstat found (sb), read to
 * its size, no more, no less.  0, or -1 with errno.
 */
static int
sum_content(int dirfd, const char *name, const struct stat *sb,
    struct sha256_ctx *c, char *b)
{
	struct stat	st;
	off_t		got = 0;
	ssize_t		r;
	int		fd, saved;

	if ((fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (-1);
	if (fstat(fd, &st) != 0 || st.st_dev != sb->st_dev ||
	    st.st_ino != sb->st_ino) {
		(void)close(fd);
		errno = ESTALE;
		return (-1);
	}
	for (;;) {
		if ((r = read(fd, b, SUM_XATTR_MAX)) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			break;
		sha256_update(c, b, (size_t)r);
		got += r;
	}
	saved = errno;
	(void)close(fd);
	if (r < 0) {
		errno = saved;
		return (-1);
	}
	if (got != sb->st_size) {
		errno = ESTALE;
		return (-1);
	}
	return (0);
}

/* qsort's for xattr names. */
static int
str_cmp(const void *a, const void *b)
{
	return (strcmp(*(char *const *)a, *(char *const *)b));
}

/*
 * name in dirfd's xattrs into c: their names sorted, each name and its
 * value.  Through /proc/self/fd/<dirfd>/name, no link followed at its
 * end, as shift_beneath reads the ACLs.  0, or -1 with errno.
 */
static int
sum_xattrs(int dirfd, const char *name, struct sha256_ctx *c, char *b)
{
	char		 p[PATH_MAX], list[SUM_XATTR_MAX], *v[512];
	ssize_t		 n, r;
	size_t		 k = 0, i;
	char		*s;

	if (dirfd == AT_FDCWD)
		(void)snprintf(p, sizeof(p), "%s", name);
	else
		(void)snprintf(p, sizeof(p), "/proc/self/fd/%d/%s", dirfd,
		    name);
	if ((n = llistxattr(p, list, sizeof(list))) < 0)
		return (errno == ENOTSUP ? 0 : -1);
	for (s = list; s < list + n; s += strlen(s) + 1) {
		if (k == sizeof(v) / sizeof(v[0])) {
			errno = E2BIG;
			return (-1);
		}
		v[k++] = s;
	}
	qsort(v, k, sizeof(v[0]), str_cmp);
	sha256_update(c, &k, sizeof(k));
	for (i = 0; i < k; i++) {
		if ((r = lgetxattr(p, v[i], b, SUM_XATTR_MAX)) < 0)
			return (-1);
		sha256_update(c, v[i], strlen(v[i]) + 1);
		sha256_update(c, &r, sizeof(r));
		sha256_update(c, b, (size_t)r);
	}
	return (0);
}

/* walk_beneath's for each entry: its path and its sha256 kept. */
static int
sum_one(int dirfd, const char *name, const char *path,
    const struct stat *sb, void *arg)
{
	struct sum_walk		*w = arg;
	struct sum_entry	*t;
	struct sha256_ctx	 c, cc;
	uint8_t			 d[SHA256_LEN];
	char			 h[96];
	ssize_t			 r;

	sha256_init(&c);
	(void)snprintf(h, sizeof(h), "%o %u %u", (unsigned)sb->st_mode,
	    (unsigned)sb->st_uid, (unsigned)sb->st_gid);
	sha256_update(&c, h, strlen(h) + 1);
	if (sum_xattrs(dirfd, name, &c, w->b) != 0)
		return (-1);
	if (S_ISREG(sb->st_mode)) {
		(void)snprintf(h, sizeof(h), "%lld", (long long)sb->st_size);
		sha256_update(&c, h, strlen(h) + 1);
		sha256_init(&cc);
		if (sum_content(dirfd, name, sb, &cc, w->b) != 0)
			return (-1);
		sha256_final(&cc, d);
		sha256_update(&c, d, sizeof(d));
	} else if (S_ISLNK(sb->st_mode)) {
		if ((r = readlinkat(dirfd, name, w->b, SUM_XATTR_MAX)) < 0)
			return (-1);
		sha256_update(&c, w->b, (size_t)r);
	} else if (S_ISCHR(sb->st_mode) || S_ISBLK(sb->st_mode)) {
		(void)snprintf(h, sizeof(h), "%u:%u", major(sb->st_rdev),
		    minor(sb->st_rdev));
		sha256_update(&c, h, strlen(h) + 1);
	}
	if (w->n == w->max) {
		if ((t = reallocarray(w->e, w->max * 2 + 256,
		    sizeof(*t))) == NULL)
			return (-1);
		w->e = t;
		w->max = w->max * 2 + 256;
	}
	t = &w->e[w->n];
	if ((t->path = strdup(path)) == NULL)
		return (-1);
	t->dev = sb->st_dev;
	t->ino = sb->st_ino;
	t->links = sb->st_nlink > 1 && !S_ISDIR(sb->st_mode);
	sha256_final(&c, t->d);
	w->n++;
	return (0);
}

static int
path_cmp(const void *a, const void *b)
{
	return (strcmp(((const struct sum_entry *)a)->path,
	    ((const struct sum_entry *)b)->path));
}

int
ct_tree_sum(int dirfd, const char *name, char hex[SHA256_HEX])
{
	struct sum_walk		*w;
	struct sha256_ctx	 c;
	uint8_t			 d[SHA256_LEN];
	size_t			 i, j;
	int			 saved, rc;

	if ((w = calloc(1, sizeof(*w))) == NULL)
		return (-1);
	rc = walk_beneath(dirfd, name, sum_one, sum_one, w);
	saved = errno;
	if (rc == 0) {
		qsort(w->e, w->n, sizeof(*w->e), path_cmp);
		sha256_init(&c);
		for (i = 0; i < w->n; i++) {
			sha256_update(&c, w->e[i].path,
			    strlen(w->e[i].path) + 1);
			sha256_update(&c, w->e[i].d, sizeof(w->e[i].d));
			if (!w->e[i].links)
				continue;
			/* A hard link: its file's first path, sorted. */
			for (j = 0; j < w->n; j++)
				if (w->e[j].links &&
				    w->e[j].dev == w->e[i].dev &&
				    w->e[j].ino == w->e[i].ino)
					break;
			sha256_update(&c, w->e[j].path,
			    strlen(w->e[j].path) + 1);
		}
		sha256_final(&c, d);
		sha256_tohex(d, hex);
	}
	for (i = 0; i < w->n; i++)
		free(w->e[i].path);
	free(w->e);
	free(w);
	errno = saved;
	return (rc);
}

int
ct_sum_seal(int dfd, const char *name, int tfd, const char *tree,
    int pending)
{
	char	hex[SHA256_HEX], sum[PATH_MAX];
	int	fd, rc;

	(void)snprintf(sum, sizeof(sum), "%s" CT_SUM "%s", name,
	    pending ? CT_SUM_NEW : "");
	if (ct_tree_sum(tfd, tree, hex) != 0)
		return (-1);
	hex[SHA256_HEX - 1] = '\n';
	if ((unlinkat(dfd, sum, 0) != 0 && errno != ENOENT) ||
	    (fd = openat(dfd, sum, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0444)) < 0)
		return (-1);
	rc = write(fd, hex, SHA256_HEX) == SHA256_HEX ? 0 : -1;
	if (close(fd) != 0)
		rc = -1;
	return (rc);
}

int
ct_sum_place(int dfd, const char *name)
{
	char	from[PATH_MAX], to[PATH_MAX];

	(void)snprintf(from, sizeof(from), "%s" CT_SUM CT_SUM_NEW, name);
	(void)snprintf(to, sizeof(to), "%s" CT_SUM, name);
	return (renameat(dfd, from, dfd, to));
}

int
ct_sum_read(int dfd, const char *name, char hex[SHA256_HEX])
{
	struct stat	st;
	char		sum[PATH_MAX];
	ssize_t		r;
	int		fd;

	(void)snprintf(sum, sizeof(sum), "%s" CT_SUM, name);
	if ((fd = openat(dfd, sum, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 1 : -1);
	r = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ?
	    read(fd, hex, SHA256_HEX) : -1;
	(void)close(fd);
	if (r != SHA256_HEX || hex[SHA256_HEX - 1] != '\n') {
		errno = EINVAL;
		return (-1);
	}
	hex[SHA256_HEX - 1] = '\0';
	return (0);
}

int
ct_sum_check(int dfd, const char *name, int tfd, const char *tree)
{
	char	want[SHA256_HEX], got[SHA256_HEX];
	int	r;

	if ((r = ct_sum_read(dfd, name, want)) != 0)
		return (r == 1 ? CT_SUM_NONE : -1);
	if (ct_tree_sum(tfd, tree, got) != 0)
		return (-1);
	return (strcmp(want, got) == 0 ? CT_SUM_OK : CT_SUM_BAD);
}
