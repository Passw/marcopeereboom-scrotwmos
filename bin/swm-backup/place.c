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
 * place.c -- a backup place's work (place.h).  Nothing here trusts the
 * place more than a file system is trusted: a name is checked before it
 * is opened, no link is followed, and a file is read only up to the
 * length the caller can take.
 */

#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/falloc.h>	/* FALLOC_FL_PUNCH_HOLE */
#include <linux/fs.h>		/* FICLONE, RENAME_NOREPLACE */
#include <linux/openat2.h>	/* RESOLVE_* */

#include "place.h"

#define PROBE_SIZE	(2 << 20)
#define PROBE_BLK	4096
#define COPY_BUF	(1 << 20)
#define COPY_BEHIND	(32ULL << 20)	/* write-behind's window */
#define RESERVE_MAX	(64ULL << 30)
#define RESERVE_PCT	5

static int
code_of(int e)
{
	return (e == ENOSPC || e == EDQUOT ? BACKUP_FULL : BACKUP_IO);
}

/* name with sfx, into out; 0, or -1 when it is not a place name. */
static int
name_sfx(const char *name, const char *sfx, char *out, size_t len)
{
	if (!backup_name_ok(name) ||
	    snprintf(out, len, "%s%s", name, sfx) >= (int)len)
		return (-1);
	return (0);
}

static int	close_checked(int *, int);

/* A new file name, a stale one of the same name removed first. */
static int
create(int dfd, const char *name)
{
	int	fd;

	(void)unlinkat(dfd, name, 0);
	fd = openat(dfd, name, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW |
	    O_CLOEXEC, 0600);
	return (fd);
}

static int
write_all(int fd, const void *buf, size_t len, off_t off)
{
	const char	*p = buf;
	ssize_t		 n;

	while (len > 0) {
		if ((n = pwrite(fd, p, len, off)) < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		p += n;
		len -= (size_t)n;
		off += n;
	}
	return (0);
}

int
place_open(int mnt, const char *path, int make)
{
	struct open_how	 how;
	char		 c[NAME_MAX + 1];
	const char	*p = path, *e;
	size_t		 n;
	int		 fd, next;

	memset(&how, 0, sizeof(how));
	how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
	if ((fd = fcntl(mnt, F_DUPFD_CLOEXEC, 0)) < 0)
		return (-1);
	for (;;) {
		while (*p == '/')
			p++;
		if (*p == '\0')
			return (fd);
		e = strchrnul(p, '/');
		if ((n = (size_t)(e - p)) >= sizeof(c) ||
		    (n == 2 && p[0] == '.' && p[1] == '.')) {
			(void)close(fd);
			errno = EINVAL;
			return (-1);
		}
		memcpy(c, p, n);
		c[n] = '\0';
		/* A link there is EEXIST here, and refused by the open. */
		if (make && mkdirat(fd, c, 0700) != 0 && errno != EEXIST) {
			(void)close(fd);
			return (-1);
		}
		next = (int)syscall(SYS_openat2, fd, c, &how, sizeof(how));
		(void)close(fd);
		if ((fd = next) < 0)
			return (-1);
		p = e;
	}
}

unsigned int
place_probe(int dfd)
{
	static char	blk[PROBE_BLK];
	struct stat	st;
	unsigned int	p = 0;
	off_t		d;
	int		fd, c;

	memset(blk, 'p', sizeof(blk));
	if ((fd = create(dfd, "probe.part")) < 0)
		return (0);
	if (ftruncate(fd, PROBE_SIZE) == 0 &&
	    write_all(fd, blk, sizeof(blk), PROBE_SIZE / 2) == 0 &&
	    fsync(fd) == 0 && fstat(fd, &st) == 0 &&
	    st.st_blocks * 512 < PROBE_SIZE)
		p |= BACKUP_P_SPARSE;
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
	    PROBE_SIZE / 2, PROBE_BLK) == 0)
		p |= BACKUP_P_PUNCH;
	/* A file system with no SEEK_DATA says data at 0, for the size. */
	if (write_all(fd, blk, sizeof(blk), 64 * 1024) == 0 &&
	    fsync(fd) == 0 && (d = lseek(fd, 0, SEEK_DATA)) > 0 &&
	    d <= 64 * 1024)
		p |= BACKUP_P_SEEK;
	if (linkat(dfd, "probe.part", dfd, "probe2.part", 0) == 0) {
		p |= BACKUP_P_LINK;
		(void)unlinkat(dfd, "probe2.part", 0);
	}
	if ((c = create(dfd, "probe3.part")) >= 0) {
		if (ioctl(c, FICLONE, fd) == 0)
			p |= BACKUP_P_CLONE;
		(void)close(c);
		(void)unlinkat(dfd, "probe3.part", 0);
	}
	(void)close(fd);
	(void)unlinkat(dfd, "probe.part", 0);
	return (p);
}

int
place_held(int fd)
{
	struct flock	fl;

	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;		/* the whole file */
	return (fcntl(fd, F_OFD_SETLK, &fl) == 0);
}

int
place_lock(int dfd)
{
	int	fd;

	if ((fd = openat(dfd, "lock", O_CREAT | O_RDWR | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0)
		return (-1);
	if (!place_held(fd)) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * 1 when name is there, a regular file, no link followed; 0 when it is
 * not (no such name, or not a file); -1 when the place did not say (an
 * NFS server's EIO, a timeout), never taken for "not there".
 */
static int
there(int dfd, const char *name)
{
	struct stat	st;

	if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0)
		return (S_ISREG(st.st_mode));
	return (errno == ENOENT ? 0 : -1);
}

/* The place's directory for a listing, or NULL. */
static DIR *
dir_open(int dfd)
{
	DIR	*d;
	int	 fd;

	if ((fd = openat(dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (NULL);
	if ((d = fdopendir(fd)) == NULL)
		(void)close(fd);
	return (d);
}

/*
 * d's next entry into *de: 1, 0 at its end, -1 when readdir failed (a
 * listing cut short, never taken for the whole).
 */
static int
dir_next(DIR *d, struct dirent **de)
{
	errno = 0;
	if ((*de = readdir(d)) != NULL)
		return (1);
	return (errno == 0 ? 0 : -1);
}

/* name as a copy's data (base) or manifest (base and ".m"); else -1. */
static int
copy_of(const char *name, char base[BACKUP_COPY_NAME + 1], int *man)
{
	size_t	n = strlen(name);

	*man = n == BACKUP_COPY_NAME + 2 &&
	    strcmp(name + BACKUP_COPY_NAME, ".m") == 0;
	if (n != BACKUP_COPY_NAME && !*man)
		return (-1);
	memcpy(base, name, BACKUP_COPY_NAME);
	base[BACKUP_COPY_NAME] = '\0';
	return (backup_copy_name_ok(base) ? 0 : -1);
}

/*
 * A .part this agent writes: the probe's, a header's (h0, h1), a copy's
 * data or manifest (<copy>.<8 hex>.part, <copy>.<8 hex>.m.part).  Any
 * other .part in the place's directory is the owner's own: never swept.
 */
static int
ours_part(const char *n)
{
	static const char *const	fixed[] = { "probe.part", "probe2.part",
					    "probe3.part", "h0.part",
					    "h1.part" };
	char				name[BACKUP_COPY_NAME + 1];
	size_t				i, len = strlen(n);

	for (i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
		if (strcmp(n, fixed[i]) == 0)
			return (1);
	if (len != BACKUP_COPY_NAME + 1 + 8 + 5 &&
	    len != BACKUP_COPY_NAME + 1 + 8 + 7)
		return (0);
	memcpy(name, n, BACKUP_COPY_NAME);
	name[BACKUP_COPY_NAME] = '\0';
	if (!backup_copy_name_ok(name) || n[BACKUP_COPY_NAME] != '.')
		return (0);
	for (i = BACKUP_COPY_NAME + 1; i < BACKUP_COPY_NAME + 9; i++)
		if (!((n[i] >= '0' && n[i] <= '9') ||
		    (n[i] >= 'a' && n[i] <= 'f')))
			return (0);
	return (strcmp(n + BACKUP_COPY_NAME + 9, ".part") == 0 ||
	    strcmp(n + BACKUP_COPY_NAME + 9, ".m.part") == 0);
}

void
place_sweep(int dfd)
{
	struct dirent	*de;
	DIR		*d;
	char		 base[BACKUP_COPY_NAME + 1], other[BACKUP_NAME_MAX];
	size_t		 n;
	int		 man;

	if ((d = dir_open(dfd)) == NULL)
		return;
	while (dir_next(d, &de) == 1) {
		n = strlen(de->d_name);
		if (de->d_name[0] == '.')
			continue;
		if (n > 5 && strcmp(de->d_name + n - 5, ".part") == 0) {
			if (ours_part(de->d_name))
				(void)unlinkat(dfd, de->d_name, 0);
			continue;
		}
		/* An orphan: the other half of its copy surely not there. */
		if (copy_of(de->d_name, base, &man) != 0)
			continue;
		(void)snprintf(other, sizeof(other), "%s%s", base,
		    man ? "" : ".m");
		if (there(dfd, other) == 0)
			(void)unlinkat(dfd, de->d_name, 0);
	}
	(void)closedir(d);
	(void)fsync(dfd);
}

int
place_copies(int dfd, char *buf, size_t max, size_t *len)
{
	struct dirent	*de;
	DIR		*d;
	char		 base[BACKUP_COPY_NAME + 1], m[BACKUP_COPY_NAME + 3];
	int		 man, h, t, rv = BACKUP_OK;

	*len = 0;
	if ((d = dir_open(dfd)) == NULL)
		return (BACKUP_IO);
	while ((t = dir_next(d, &de)) == 1) {
		if (copy_of(de->d_name, base, &man) != 0 || man)
			continue;
		(void)snprintf(m, sizeof(m), "%s.m", base);
		/* A half the place did not answer for: no listing at all. */
		if ((h = there(dfd, de->d_name)) == 1)
			h = there(dfd, m);
		if (h < 0) {
			rv = BACKUP_IO;
			break;
		}
		if (h == 0)
			continue;
		if (*len + sizeof(base) > max) {
			rv = BACKUP_IO;
			break;
		}
		memcpy(buf + *len, base, sizeof(base));
		*len += sizeof(base);
	}
	if (t < 0)
		rv = BACKUP_IO;
	(void)closedir(d);
	return (rv);
}

int
place_room(int dfd, uint64_t *free, uint64_t *size)
{
	struct statvfs	sv;

	if (fstatvfs(dfd, &sv) != 0)
		return (BACKUP_IO);
	*free = (uint64_t)sv.f_bavail * sv.f_frsize;
	*size = (uint64_t)sv.f_blocks * sv.f_frsize;
	return (BACKUP_OK);
}

int
place_fits(uint64_t need, uint64_t free, uint64_t size)
{
	uint64_t	reserve = size / 100 * RESERVE_PCT;

	if (reserve > RESERVE_MAX)
		reserve = RESERVE_MAX;
	return (need <= free && free - need >= reserve);
}

/*
 * name of the place open to read, with flags, no link followed; only a
 * regular file.  O_NONBLOCK, so a FIFO's open does not wait for a writer
 * that never comes (on a regular file it means nothing).  The fd, or -1:
 * ENOENT for no such name, IO otherwise.
 */
static int
open_file(int dfd, const char *name, int flags, struct stat *st, int *code)
{
	int	fd;

	if ((fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC | flags)) < 0) {
		*code = errno == ENOENT ? BACKUP_ENOENT : BACKUP_IO;
		return (-1);
	}
	if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode)) {
		(void)close(fd);
		*code = BACKUP_IO;
		return (-1);
	}
	return (fd);
}

int
place_get(int dfd, const char *name, void *buf, size_t max, size_t *len)
{
	struct stat	st;
	ssize_t		n;
	size_t		got = 0;
	int		fd, rv = BACKUP_IO;

	*len = 0;
	if (!backup_name_ok(name))
		return (BACKUP_BAD);
	if ((fd = open_file(dfd, name, 0, &st, &rv)) < 0)
		return (rv);
	rv = BACKUP_IO;
	if ((uint64_t)st.st_size > max)
		goto out;
	while (got < (size_t)st.st_size) {
		n = pread(fd, (char *)buf + got, (size_t)st.st_size - got,
		    (off_t)got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			goto out;
		got += (size_t)n;
	}
	*len = got;
	rv = BACKUP_OK;
out:
	(void)close(fd);
	return (rv);
}

int
place_put(int dfd, const char *name, const void *buf, size_t len)
{
	char	part[BACKUP_NAME_MAX + 8];
	int	fd, rv;

	if (name_sfx(name, ".part", part, sizeof(part)) != 0)
		return (BACKUP_BAD);
	if ((fd = create(dfd, part)) < 0)
		return (code_of(errno));
	rv = write_all(fd, buf, len, 0) == 0 && fsync(fd) == 0 ? BACKUP_OK :
	    code_of(errno);
	/* A close can report a write the server lost: the file's error. */
	if ((rv = close_checked(&fd, rv)) != BACKUP_OK) {
		(void)unlinkat(dfd, part, 0);
		return (rv);
	}
	if (renameat(dfd, part, dfd, name) != 0) {
		rv = code_of(errno);
		(void)unlinkat(dfd, part, 0);
		return (rv);
	}
	return (fsync(dfd) == 0 ? BACKUP_OK : BACKUP_IO);
}

int
place_list(int dfd, char *buf, size_t max, size_t *len)
{
	struct dirent	*de;
	DIR		*d;
	size_t		 n;
	int		 t, rv = BACKUP_OK;

	*len = 0;
	if ((d = dir_open(dfd)) == NULL)
		return (BACKUP_IO);
	while ((t = dir_next(d, &de)) == 1) {
		n = strlen(de->d_name) + 1;
		if (n > BACKUP_NAME_MAX || !backup_name_ok(de->d_name))
			continue;
		if (*len + n > max) {
			rv = BACKUP_IO;		/* more than the reply holds */
			break;
		}
		memcpy(buf + *len, de->d_name, n);
		*len += n;
	}
	if (t < 0)
		rv = BACKUP_IO;
	(void)closedir(d);
	return (rv);
}

int
place_unlink(int dfd, const char *name)
{
	if (!backup_name_ok(name))
		return (BACKUP_BAD);
	if (unlinkat(dfd, name, 0) != 0)
		return (errno == ENOENT ? BACKUP_ENOENT : BACKUP_IO);
	return (BACKUP_OK);
}

/* part published as name: no replace, by rename or by link and unlink. */
static int
publish(int dfd, const char *part, const char *name, int linkpub)
{
	if (linkpub) {
		if (linkat(dfd, part, dfd, name, 0) != 0)
			return (errno == EEXIST ? BACKUP_EXISTS :
			    code_of(errno));
		(void)unlinkat(dfd, part, 0);
		return (BACKUP_OK);
	}
	if (syscall(SYS_renameat2, dfd, part, dfd, name, RENAME_NOREPLACE) != 0)
		return (errno == EEXIST ? BACKUP_EXISTS : code_of(errno));
	return (BACKUP_OK);
}

/*
 * Write-behind: each COPY_BEHIND written, an fdatasync, so the disk's
 * flush (the VMM's, of the host's cache too) is never more than a
 * window's bytes and a PROGRESS goes between them.  One fsync at the end
 * of the whole copy is a silence that grows with the dirty pages and the
 * place's speed, past the reply's limit.
 */
static uint64_t	behind;

static int
write_behind(int dst, uint64_t written)
{
	if (written - behind < COPY_BEHIND)
		return (0);
	behind = written;
	return (fdatasync(dst));
}

/* One run of the point into the copy: its bytes, or a punch. */
static int
run(int src, int dst, const struct backup_range *r, uint64_t *written)
{
	static char	buf[COPY_BUF];
	uint64_t	off = r->off, end = r->off + r->len;
	size_t		want;
	ssize_t		n;

	if (!r->data)
		return (fallocate(dst, FALLOC_FL_PUNCH_HOLE |
		    FALLOC_FL_KEEP_SIZE, (off_t)r->off, (off_t)r->len) == 0 ?
		    BACKUP_OK : code_of(errno));
	while (off < end) {
		want = end - off < sizeof(buf) ? (size_t)(end - off) :
		    sizeof(buf);
		if ((n = pread(src, buf, want, (off_t)off)) < 0 &&
		    errno == EINTR)
			continue;
		if (n <= 0)
			return (BACKUP_IO);
		if (write_all(dst, buf, (size_t)n, (off_t)off) != 0)
			return (code_of(errno));
		off += (uint64_t)n;
		*written += (uint64_t)n;
		if (write_behind(dst, *written) != 0)
			return (code_of(errno));
	}
	return (BACKUP_OK);
}

/* The .part names of name and part: its data's and its manifest's. */
static int
part_names(const char *name, const char *part, char d[BACKUP_NAME_MAX],
    char m[BACKUP_NAME_MAX])
{
	size_t	i;

	if (!backup_copy_name_ok(name) || strlen(part) != 8)
		return (-1);
	for (i = 0; i < 8; i++)
		if (!((part[i] >= '0' && part[i] <= '9') ||
		    (part[i] >= 'a' && part[i] <= 'f')))
			return (-1);
	(void)snprintf(d, BACKUP_NAME_MAX, "%s.%s.part", name, part);
	(void)snprintf(m, BACKUP_NAME_MAX, "%s.%s.m.part", name, part);
	return (0);
}

/* The fd closed, its error the copy's: a close can report a lost write. */
static int
close_checked(int *fd, int rv)
{
	int	c;

	if (*fd < 0)
		return (rv);
	c = close(*fd);
	*fd = -1;
	return (rv == BACKUP_OK && c != 0 ? code_of(errno) : rv);
}

int
place_write(int dfd, int src, const struct backup_copy *c,
    const struct backup_range *r, const void *man,
    char part[BACKUP_PART_LEN], uint64_t *written)
{
	struct stat	st;
	char		dp[BACKUP_NAME_MAX], mp[BACKUP_NAME_MAX];
	uint8_t		rnd[4];
	off_t		srcsize;
	uint32_t	i;
	int		fd = -1, mfd = -1, bfd, rv;

	*written = 0;
	behind = 0;
	memset(part, 0, BACKUP_PART_LEN);
	if (getentropy(rnd, sizeof(rnd)) != 0)
		return (BACKUP_IO);
	(void)snprintf(part, BACKUP_PART_LEN, "%02x%02x%02x%02x", rnd[0],
	    rnd[1], rnd[2], rnd[3]);
	if (part_names(c->name, part, dp, mp) != 0 ||
	    (c->base[0] != '\0' && !backup_copy_name_ok(c->base)))
		return (BACKUP_BAD);
	/* The point's disk is the point: its size, whole sectors. */
	if ((srcsize = lseek(src, 0, SEEK_END)) < 0 ||
	    (uint64_t)srcsize != c->size)
		return (BACKUP_BAD);
	for (i = 0; i < c->nranges; i++)
		if (r[i].len == 0 || r[i].off > c->size ||
		    r[i].len > c->size - r[i].off || r[i].zero != 0 ||
		    r[i].data > 1)
			return (BACKUP_BAD);
	if ((fd = create(dfd, dp)) < 0)
		return (code_of(errno));
	if (c->base[0] != '\0') {
		if ((bfd = open_file(dfd, c->base, 0, &st, &rv)) < 0)
			goto fail;
		rv = ioctl(fd, FICLONE, bfd) == 0 ? BACKUP_OK : BACKUP_IO;
		(void)close(bfd);
		if (rv != BACKUP_OK)
			goto fail;
	}
	if (ftruncate(fd, (off_t)c->size) != 0) {
		rv = code_of(errno);
		goto fail;
	}
	for (i = 0; i < c->nranges; i++)
		if ((rv = run(src, fd, &r[i], written)) != BACKUP_OK)
			goto fail;
	/* One fsync: after a failed one Linux has cleared the error. */
	rv = fsync(fd) == 0 ? BACKUP_OK : code_of(errno);
	if ((rv = close_checked(&fd, rv)) != BACKUP_OK)
		goto fail;
	if ((mfd = create(dfd, mp)) < 0) {
		rv = code_of(errno);
		goto fail;
	}
	rv = write_all(mfd, man, c->manlen, 0) == 0 && fsync(mfd) == 0 ?
	    BACKUP_OK : code_of(errno);
	if ((rv = close_checked(&mfd, rv)) != BACKUP_OK)
		goto fail;
	return (BACKUP_OK);
fail:
	if (fd >= 0)
		(void)close(fd);
	if (mfd >= 0)
		(void)close(mfd);
	(void)unlinkat(dfd, dp, 0);
	(void)unlinkat(dfd, mp, 0);
	return (rv);
}

int
place_publish(int dfd, const char *name, const char *part, int linkpub)
{
	char	dp[BACKUP_NAME_MAX], mp[BACKUP_NAME_MAX];
	char	mname[BACKUP_NAME_MAX];
	int	rv;

	if (part_names(name, part, dp, mp) != 0)
		return (BACKUP_BAD);
	(void)snprintf(mname, sizeof(mname), "%s.m", name);
	if ((rv = there(dfd, dp)) == 1)
		rv = there(dfd, mp);
	if (rv != 1)
		return (rv == 0 ? BACKUP_ENOENT : BACKUP_IO);
	if ((rv = publish(dfd, dp, name, linkpub)) != BACKUP_OK)
		goto fail;
	if ((rv = publish(dfd, mp, mname, linkpub)) != BACKUP_OK) {
		/* The data published alone is an orphan: gone now. */
		(void)unlinkat(dfd, name, 0);
		goto fail;
	}
	return (fsync(dfd) == 0 ? BACKUP_OK : BACKUP_IO);
fail:
	(void)unlinkat(dfd, dp, 0);
	(void)unlinkat(dfd, mp, 0);
	return (rv);
}

void
place_abort(int dfd, const char *name, const char *part)
{
	char	dp[BACKUP_NAME_MAX], mp[BACKUP_NAME_MAX];

	if (part_names(name, part, dp, mp) != 0)
		return;
	(void)unlinkat(dfd, dp, 0);
	(void)unlinkat(dfd, mp, 0);
}

int
place_read(int dfd, const char *name, uint64_t off, uint32_t len,
    int direct, void *buf, uint32_t *got)
{
	struct stat	st;
	ssize_t		n;
	int		fd = -1, rv = BACKUP_IO;

	*got = 0;
	if (!backup_name_ok(name) || len > BACKUP_READ_MAX ||
	    (direct && (off % 512 != 0 || len % 512 != 0)))
		return (BACKUP_BAD);
	/*
	 * Direct: O_DIRECT or nothing.  A buffered read in its place would
	 * be this guest's cache answering for the place: no check at all.
	 */
	if ((fd = open_file(dfd, name, direct ? O_DIRECT : 0, &st, &rv)) < 0)
		return (rv);
	rv = BACKUP_IO;
	/* Nothing of it from the cache: what is on the place, read now. */
	(void)posix_fadvise(fd, (off_t)off, (off_t)len, POSIX_FADV_DONTNEED);
	while (*got < len) {
		n = pread(fd, (char *)buf + *got, len - *got,
		    (off_t)(off + *got));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			goto out;
		if (n == 0)
			break;		/* the end of the file */
		*got += (uint32_t)n;
	}
	rv = BACKUP_OK;
out:
	(void)close(fd);
	return (rv);
}
