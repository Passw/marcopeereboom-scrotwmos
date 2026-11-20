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
 * A home's local points: the pure rules (mon_points.h).  The hours are
 * UTC, so a change of zone or of summer time never makes two hours one
 * name.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* syncfs, SEEK_DATA */
#endif

#include "lib/libsession/mon_points.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/qz.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/fiemap.h>
#include <linux/fs.h>		/* FICLONE, FS_IOC_FIEMAP, RENAME_NOREPLACE */

/* 1970-01-05, the first Monday: weeks are counted from it. */
#define POINTS_MONDAY0		(4 * 24 * 3600)
#define POINTS_WEEK		(7 * 24 * 3600)
#define POINTS_DAY		(24 * 3600)

enum points_room
points_room(uint64_t avail, uint64_t total)
{
	/* In hundredths, without the product overflowing. */
	if (total == 0 || avail < total / 100 * POINTS_FULL_PCT)
		return (POINTS_ROOM_FULL);
	if (avail < total / 100 * POINTS_LOW_PCT)
		return (POINTS_ROOM_LOW);
	return (POINTS_ROOM_OK);
}

/* The day or week t is in, counted on from the epoch's own. */
static long long
points_bucket(time_t t, int weekly)
{
	long long	s = (long long)t;

	if (weekly) {
		s -= POINTS_MONDAY0;
		return (s >= 0 ? s / POINTS_WEEK : -((-s + POINTS_WEEK - 1) /
		    POINTS_WEEK));
	}
	return (s >= 0 ? s / POINTS_DAY : -((-s + POINTS_DAY - 1) /
	    POINTS_DAY));
}

size_t
points_keep(const time_t *t, size_t n, time_t now, int *keep)
{
	size_t	i, j, kept = 0;

	for (i = 0; i < n; i++) {
		int	weekly;

		if (t[i] > now - POINTS_HOURLY) {
			keep[i] = 1;
			kept++;
			continue;
		}
		/* The newest of its day (or week): none newer in it. */
		weekly = t[i] <= now - POINTS_DAILY;
		keep[i] = 1;
		for (j = 0; j < n && keep[i]; j++) {
			if (j == i || t[j] <= t[i] || t[j] > now -
			    POINTS_HOURLY || (t[j] <= now - POINTS_DAILY) !=
			    weekly)
				continue;
			if (points_bucket(t[j], weekly) ==
			    points_bucket(t[i], weekly))
				keep[i] = 0;
		}
		kept += (size_t)keep[i];
	}
	/* Weekly, past POINTS_WEEKS newer ones kept: the oldest go. */
	for (i = 0; i < n; i++) {
		size_t	newer = 0;

		if (!keep[i] || t[i] > now - POINTS_DAILY)
			continue;
		for (j = 0; j < n; j++)
			if (keep[j] && t[j] <= now - POINTS_DAILY &&
			    t[j] > t[i])
				newer++;
		if (newer >= POINTS_WEEKS) {
			keep[i] = 0;
			kept--;
		}
	}
	return (kept);
}

long
points_find(int store_fd, points_name_fn name, const void *arg,
    const char *label, time_t from, time_t to, struct points_found *found,
    size_t max)
{
	struct stat	st;
	char		hour[POINTS_HOUR_LEN + 1];
	size_t		n = 0;
	time_t		t;

	from -= from % 3600;
	for (t = to - to % 3600; t >= from && n < max; t -= 3600) {
		if (points_hour(t, hour) != 0 ||
		    name(arg, label, hour, found[n].name) != 0)
			return (-1);
		if (fstatat(store_fd, found[n].name, &st,
		    AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode)) {
			found[n].bytes = (uint64_t)st.st_blocks * 512;
			found[n++].hour = t;
		}
	}
	return ((long)n);
}

long
points_list(int dir_fd, time_t to, struct points_found *found, size_t max)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;
	time_t		 t;
	size_t		 n = 0, k;

	if (max == 0 || (d = opendir_at(dir_fd)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (points_hour_parse(de->d_name, &t) != 0 || t > to ||
		    (n == max && t <= found[n - 1].hour) ||
		    fstatat(dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) !=
		    0 || !S_ISREG(st.st_mode))
			continue;
		/* Newest first: in after the newer ones, the oldest out. */
		for (k = n < max ? n++ : max - 1; k > 0 &&
		    found[k - 1].hour < t; k--)
			found[k] = found[k - 1];
		found[k].hour = t;
		found[k].bytes = (uint64_t)st.st_blocks * 512;
		(void)strlcpy(found[k].name, de->d_name,
		    sizeof(found[k].name));
	}
	(void)closedir(d);
	return ((long)n);
}

long
points_move(int store_fd, int dir_fd, points_name_fn name, const void *arg,
    const char *label, const char *anchor, time_t from,
    struct points_found *found, size_t max)
{
	char	h[POINTS_HOUR_LEN + 1], an[POINTS_NAME_LEN + sizeof(".new")];
	time_t	to = points_top(time(NULL));
	long	n, i, moved = 0;

	do {
		if ((n = points_find(store_fd, name, arg, label, from, to,
		    found, max)) < 0)
			return (-1);
		for (i = 0; i < n; i++) {
			if (points_hour(found[i].hour, h) != 0)
				return (-1);
			/* One rename: in the store or in the directory. */
			if (syscall(SYS_renameat2, store_fd, found[i].name,
			    dir_fd, h, RENAME_NOREPLACE) == 0)
				moved++;
			else
				warn("points: a flat point not moved");
		}
		if (n > 0)
			to = found[n - 1].hour - 3600;
	} while (n == (long)max);
	if (anchor != NULL) {
		if (syscall(SYS_renameat2, store_fd, anchor, dir_fd,
		    POINTS_ANCHOR, RENAME_NOREPLACE) != 0 && errno != ENOENT)
			warn("points: the flat anchor not moved");
		(void)snprintf(an, sizeof(an), "%s.new", anchor);
		(void)unlinkat(store_fd, an, 0);
	}
	if (fsync(dir_fd) != 0 || fsync(store_fd) != 0)
		return (-1);
	return (moved);
}

time_t
points_top(time_t now)
{
	return ((time_t)((long long)now + POINTS_AHEAD + POINTS_HOURLY));
}

int
points_is_part(const char *name)
{
	size_t	len = strlen(name);

	return (len > 5 && strcmp(name + len - 5, ".part") == 0);
}

int
points_oldest(int store_fd, struct timespec *ts)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;

	if (fstat(store_fd, &st) != 0 || (d = opendir_at(store_fd)) == NULL)
		return (-1);
	*ts = st.st_mtim;
	while ((de = readdir(d)) != NULL) {
		if (points_is_part(de->d_name) ||
		    fstatat(store_fd, de->d_name, &st,
		    AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
			continue;
		if (st.st_mtim.tv_sec < ts->tv_sec ||
		    (st.st_mtim.tv_sec == ts->tv_sec &&
		    st.st_mtim.tv_nsec < ts->tv_nsec))
			*ts = st.st_mtim;
	}
	(void)closedir(d);
	return (0);
}

/*
 * One file's map as segments over [0, size): a hole (or unwritten,
 * read as zeros) or data at physical - logical, delta.  The extents are
 * fetched POINTS_FIEMAP_N at a time.
 */
#define POINTS_FIEMAP_N		256
struct points_map {
	int			 fd;
	uint64_t		 size, off;	/* the next segment's start */
	struct fiemap		*fm;
	uint32_t		 i;		/* the next extent in fm */
	int			 last, synced;
};

int
points_open_part(const char *point, char *out, size_t len)
{
	return ((size_t)snprintf(out, len, "%s.open.part", point) < len ? 0 :
	    -1);
}

int
points_clone(int sfd, const char *point)
{
	char	c[PATH_MAX];
	int	src, fd;

	if (points_open_part(point, c, sizeof(c)) != 0 ||
	    (src = openat_beneath(sfd, point, O_RDONLY, 0, 0)) < 0)
		return (-1);
	(void)unlinkat(sfd, c, 0);
	if ((fd = openat_beneath(sfd, c, O_RDWR | O_CREAT | O_EXCL, 0600,
	    0)) >= 0 && ioctl(fd, FICLONE, src) != 0) {
		(void)close(fd);
		fd = -1;
	}
	(void)close(src);
	(void)unlinkat(sfd, c, 0);
	return (fd);
}

int64_t
points_unshared(int fd)
{
	struct fiemap_extent	*e;
	struct fiemap		*fm;
	struct stat		 st;
	uint64_t		 off = 0, n = 0;
	uint32_t		 i;
	int			 last = 0;

	if (fstat(fd, &st) != 0 || (fm = calloc(1, sizeof(*fm) +
	    POINTS_FIEMAP_N * sizeof(fm->fm_extents[0]))) == NULL)
		return (-1);
	while (!last && off < (uint64_t)st.st_size) {
		memset(fm, 0, sizeof(*fm));
		fm->fm_start = off;
		fm->fm_length = (uint64_t)st.st_size - off;
		fm->fm_flags = FIEMAP_FLAG_SYNC;
		fm->fm_extent_count = POINTS_FIEMAP_N;
		if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0) {
			free(fm);
			return (-1);
		}
		if (fm->fm_mapped_extents == 0)
			break;
		for (i = 0; i < fm->fm_mapped_extents; i++) {
			e = &fm->fm_extents[i];
			if (!(e->fe_flags & FIEMAP_EXTENT_SHARED))
				n += e->fe_length;
			off = e->fe_logical + e->fe_length;
			if (e->fe_flags & FIEMAP_EXTENT_LAST)
				last = 1;
		}
	}
	free(fm);
	return ((int64_t)n);
}

static int
points_map_fetch(struct points_map *m)
{
	memset(m->fm, 0, sizeof(*m->fm));
	m->fm->fm_start = m->off;
	m->fm->fm_length = m->size - m->off;
	m->fm->fm_flags = m->synced ? 0 : FIEMAP_FLAG_SYNC;
	m->fm->fm_extent_count = POINTS_FIEMAP_N;
	if (ioctl(m->fd, FS_IOC_FIEMAP, m->fm) != 0)
		return (-1);
	m->synced = 1;
	m->i = 0;
	if (m->fm->fm_mapped_extents == 0)
		m->last = 1;
	return (0);
}

/*
 * The segment at m->off into *end, *data and *delta; 0, 1 when its place
 * is not known, or -1.
 */
static int
points_map_seg(struct points_map *m, uint64_t *end, int *data,
    int64_t *delta)
{
	struct fiemap_extent	*e;

	for (;;) {
		if (m->i >= m->fm->fm_mapped_extents) {
			if (m->last) {
				*end = m->size;		/* a hole to the end */
				*data = 0;
				return (0);
			}
			if (points_map_fetch(m) != 0)
				return (-1);
			continue;
		}
		e = &m->fm->fm_extents[m->i];
		if (e->fe_logical + e->fe_length <= m->off) {
			if (e->fe_flags & FIEMAP_EXTENT_LAST)
				m->last = 1;
			m->i++;
			continue;
		}
		/* Not where it is, or not yet: not known. */
		if (e->fe_flags & (FIEMAP_EXTENT_UNKNOWN |
		    FIEMAP_EXTENT_DELALLOC))
			return (1);
		if (e->fe_logical > m->off) {
			*end = e->fe_logical;
			*data = 0;
		} else {
			*end = e->fe_logical + e->fe_length;
			*data = !(e->fe_flags & FIEMAP_EXTENT_UNWRITTEN);
			*delta = (int64_t)(e->fe_physical - e->fe_logical);
		}
		if (*end > m->size)
			*end = m->size;
		return (0);
	}
}

/*
 * The map of fd's size bytes, zeroed by its caller, with its first
 * extents fetched; an empty file is at its end already (FIEMAP takes no
 * empty range).  0, or -1 with the map's extents still to free.
 */
static int
points_map_open(struct points_map *m, int fd, uint64_t size)
{
	m->fd = fd;
	m->size = size;
	if ((m->fm = calloc(1, sizeof(struct fiemap) +
	    POINTS_FIEMAP_N * sizeof(struct fiemap_extent))) == NULL)
		return (-1);
	if (size == 0)
		m->last = 1;
	else if (points_map_fetch(m) != 0)
		return (-1);
	return (0);
}

int
points_same(int a, int b)
{
	struct points_map	m[2];
	struct stat		st[2];
	uint64_t		end[2];
	int64_t			delta[2] = { 0, 0 };
	int			data[2], k, rv = -1;

	if (fstat(a, &st[0]) != 0 || fstat(b, &st[1]) != 0)
		return (-1);
	if (st[0].st_size != st[1].st_size)
		return (0);
	memset(m, 0, sizeof(m));
	for (k = 0; k < 2; k++)
		if (points_map_open(&m[k], k == 0 ? a : b,
		    (uint64_t)st[k].st_size) != 0)
			goto out;
	rv = 1;
	while (rv == 1 && m[0].off < m[0].size) {
		for (k = 0; k < 2; k++)
			if (points_map_seg(&m[k], &end[k], &data[k],
			    &delta[k]) != 0) {
				rv = 0;		/* not known: changed */
				goto out;
			}
		if (data[0] != data[1] || (data[0] && delta[0] != delta[1]))
			rv = 0;
		m[0].off = m[1].off = end[0] < end[1] ? end[0] : end[1];
	}
out:
	free(m[0].fm);
	free(m[1].fm);
	return (rv);
}

/* A copy's run, held while the next segment continues it. */
struct points_span {
	points_range_fn	 fn;
	void		*arg;
	uint64_t	 off, len;
	int		 data;
};

static int
points_span_flush(struct points_span *s)
{
	if (s->len != 0 && s->fn(s->arg, s->off, s->len, s->data) != 0)
		return (-1);
	s->len = 0;
	return (0);
}

static int
points_span_add(struct points_span *s, uint64_t off, uint64_t len, int data)
{
	if (s->len != 0 && s->data == data && s->off + s->len == off) {
		s->len += len;
		return (0);
	}
	if (points_span_flush(s) != 0)
		return (-1);
	s->off = off;
	s->len = len;
	s->data = data;
	return (0);
}

/* A whole copy: b's data, by SEEK_DATA and SEEK_HOLE. */
static int
points_ranges_whole(int b, uint64_t size, struct points_span *s)
{
	off_t	d, h;

	for (h = 0; (uint64_t)h < size; ) {
		if ((d = lseek(b, h, SEEK_DATA)) < 0)
			return (errno == ENXIO ? 0 : -1);
		if ((h = lseek(b, d, SEEK_HOLE)) < 0)
			return (-1);
		if ((uint64_t)h > size)
			h = (off_t)size;
		if (points_span_add(s, (uint64_t)d, (uint64_t)(h - d), 1) != 0)
			return (-1);
	}
	return (0);
}

int
points_ranges(int a, int b, points_range_fn fn, void *arg)
{
	struct points_map	m[2];
	struct points_span	s;
	struct stat		st[2];
	uint64_t		end[2], e;
	int64_t			delta[2] = { 0, 0 };
	int			data[2], k, r, rv = -1;

	memset(&s, 0, sizeof(s));
	s.fn = fn;
	s.arg = arg;
	if (fstat(b, &st[1]) != 0 || (a >= 0 && fstat(a, &st[0]) != 0))
		return (-1);
	if (a < 0)
		return (points_ranges_whole(b, (uint64_t)st[1].st_size,
		    &s) != 0 ? -1 : points_span_flush(&s));
	memset(m, 0, sizeof(m));
	for (k = 0; k < 2; k++)
		if (points_map_open(&m[k], k == 0 ? a : b,
		    (uint64_t)st[k].st_size) != 0)
			goto out;
	while (m[1].off < m[1].size) {
		if (m[0].off >= m[0].size) {
			end[0] = m[1].size;	/* past a's end: a hole */
			data[0] = 0;
		} else if ((r = points_map_seg(&m[0], &end[0], &data[0],
		    &delta[0])) != 0) {
			rv = r;
			goto out;
		}
		if ((r = points_map_seg(&m[1], &end[1], &data[1],
		    &delta[1])) != 0) {
			rv = r;
			goto out;
		}
		e = end[0] < end[1] ? end[0] : end[1];
		if ((data[1] && (!data[0] || delta[0] != delta[1])) ||
		    (!data[1] && data[0]))
			if (points_span_add(&s, m[1].off, e - m[1].off,
			    data[1]) != 0)
				goto out;
		m[0].off = m[1].off = e;
	}
	rv = points_span_flush(&s);
out:
	free(m[0].fm);
	free(m[1].fm);
	return (rv);
}

/*
 * 1 when the home is as its newest point: its file system synced first
 * (a write still in its page cache is not on the image, and the hour
 * would be called unchanged with it missing).  BLKFLSBUF on the mounted
 * device syncs the file system on it and writes nothing when it is
 * clean; a freeze would write its log each time, so no hour would be
 * unchanged.  Not synced, or no newest: 0, a point.
 */
static int
point_unchanged(const struct points_job *j)
{
	int	fd, same;

	if (j->dev_fd < 0 || ioctl(j->dev_fd, BLKFLSBUF, 0) != 0 ||
	    j->newest[0] == '\0' || (fd = openat(j->store_fd, j->newest,
	    O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (0);
	same = points_same(j->img_fd, fd);
	(void)close(fd);
	return (same == 1);
}

/*
 * The suspend's guard: a child of this one, in a session of its own and
 * its memory locked, that waits on this process's end (its pidfd) and
 * then resumes dm when it is still suspended.  A home's writes wait on
 * the resume; byol's root is the one ttd and this child live on, and
 * with both killed in the suspend nothing on it could run to resume it.
 * It keeps dm's control open (dmcrypt_control_fd) and closes the rest by
 * close_range: no path is walked while the root may be held.  This
 * child ends it after its own resume (point_guard_end), so a guard
 * never wakes into a later suspend; left: a kill of this child between
 * its resume and that end, with the guard stalled past a new suspend.
 * The guard says it is armed, one byte on a pipe, before the suspend.
 * Its pid, or -1 said: no guard, and no suspend.
 */
/* The guard ended and reaped: the suspend it kept is resumed, or never begun. */
static void
point_guard_end(pid_t guard)
{
	if (guard <= 0)
		return;
	(void)kill(guard, SIGKILL);
	(void)waitpid(guard, NULL, 0);
}

/*
 * Every descriptor past stdio closed but a and b, by close_range: no
 * path walked (closefrom reads /proc/self/fd).  0, or -1.
 */
static int
point_close_rest(int a, int b)
{
	unsigned int	lo = (unsigned int)(a < b ? a : b);
	unsigned int	hi = (unsigned int)(a < b ? b : a);

	if ((lo > 3 && syscall(SYS_close_range, 3U, lo - 1, 0) != 0) ||
	    (hi > lo + 1 && syscall(SYS_close_range, lo + 1, hi - 1, 0) !=
	    0) || syscall(SYS_close_range, hi + 1, ~0U, 0) != 0)
		return (-1);
	return (0);
}

static pid_t
point_guard(const char *dm)
{
	struct pollfd	pfd;
	pid_t		pid;
	int		fd, cfd, sv[2];
	char		b;

	if ((cfd = dmcrypt_control_fd()) < 0 ||
	    (fd = (int)syscall(SYS_pidfd_open, getpid(), 0)) < 0)
		return (-1);
	if (pipe2(sv, O_CLOEXEC) != 0) {
		warn("points: the guard's pipe");
		(void)close(fd);
		return (-1);
	}
	if ((pid = fork()) == 0) {
		/* Nothing of the point's but stdio, the pidfd and dm's. */
		(void)close(sv[0]);
		if (setsid() < 0 || mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
			_exit(1);
		/* Armed: its byte, then its pipe's end gone with the rest. */
		if (write(sv[1], "", 1) != 1 || point_close_rest(fd, cfd) != 0)
			_exit(1);
		pfd.fd = fd;
		pfd.events = POLLIN;
		while (poll(&pfd, 1, -1) < 0 && errno == EINTR)
			;
		if (dmcrypt_suspended(dm) == 1 && dmcrypt_resume(dm) == 0)
			warnx("points: %s resumed by the suspend's guard", dm);
		_exit(0);
	}
	(void)close(fd);
	(void)close(sv[1]);
	if (pid < 0 || read(sv[0], &b, 1) != 1) {
		warnx("points: %s: the suspend's guard did not arm", dm);
		(void)close(sv[0]);
		point_guard_end(pid);
		return (-1);
	}
	(void)close(sv[0]);
	return (pid);
}

/*
 * The point: the image cloned into <name>.part under the device's
 * suspend, resumed always, fsynced, renamed to name (replacing one
 * there only with replace: the power-down point, F11's n), the store
 * fsynced.  POINTS_TAKEN, _EXISTS, _NOREFLINK or _FAILED.
 */
static int
point_into(int sfd, const char *name, int img_fd, const char *dm, int replace)
{
	char	part[POINTS_NAME_LEN + sizeof(".part")];
	pid_t	guard = 0;
	int	fd, e = 0;

	(void)snprintf(part, sizeof(part), "%s.part", name);
	/*
	 * One a point killed before its rename left: no point runs beside
	 * this one (the host's one job slot), so it is a dead one's.
	 */
	(void)unlinkat(sfd, part, 0);
	if ((fd = openat(sfd, part, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0) {
		warn("points: %s", part);
		return (POINTS_FAILED);
	}
	if (dm[0] != '\0' && ((guard = point_guard(dm)) < 0 ||
	    dmcrypt_suspend(dm) != 0)) {
		warnx("points: %s: no guard, or not suspended", dm);
		point_guard_end(guard);
		(void)close(fd);
		(void)unlinkat(sfd, part, 0);
		return (POINTS_FAILED);
	}
	if (ioctl(fd, FICLONE, img_fd) != 0)
		e = errno;
	/* Always: the home's writes wait on this. */
	if (dm[0] != '\0' && dmcrypt_resume(dm) != 0 && e == 0)
		e = EIO;
	point_guard_end(guard);
	if (e == 0 && fsync(fd) != 0)
		e = errno;
	(void)close(fd);
	if (e == 0 && syscall(SYS_renameat2, sfd, part, sfd, name,
	    replace ? 0 : RENAME_NOREPLACE) != 0)
		e = errno;
	if (e != 0) {
		(void)unlinkat(sfd, part, 0);
		errno = e;
		if (e == EEXIST)
			return (POINTS_EXISTS);
		if (e == EOPNOTSUPP || e == EXDEV || e == EINVAL)
			return (POINTS_NOREFLINK);
		warn("points: %s", name);
		return (POINTS_FAILED);
	}
	if (fsync(sfd) != 0) {
		warn("points: the store's fsync");
		return (POINTS_FAILED);
	}
	return (POINTS_TAKEN);
}

static int
point_take(const struct points_job *j)
{
	return (point_into(j->store_fd, j->name, j->img_fd, j->dm,
	    j->replace));
}

int
points_last(int dfd, int img_fd, time_t hour)
{
	struct points_found	f[1];
	char			name[POINTS_HOUR_LEN + 1];
	long			n;
	int			fd, same = 0;

	if ((n = points_list(dfd, points_top(hour), f, 1)) < 0 ||
	    points_hour(hour, name) != 0)
		return (POINTS_FAILED);
	if (n == 1 && (fd = openat(dfd, f[0].name, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC)) >= 0) {
		same = points_same(img_fd, fd) == 1;
		(void)close(fd);
	}
	if (same)
		return (POINTS_UNCHANGED);
	return (point_into(dfd, name, img_fd, "", 1));
}

int
points_qz_mark(int dir_fd, const char *name)
{
	char	v[8];
	ssize_t	n;
	int	fd;

	if ((fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (POINTS_QZ_NONE);
	n = fgetxattr(fd, POINTS_QZ_XATTR, v, sizeof(v));
	(void)close(fd);
	if (n == 5 && memcmp(v, "clean", 5) == 0)
		return (POINTS_QZ_CLEAN);
	if (n == 5 && memcmp(v, "crash", 5) == 0)
		return (POINTS_QZ_NOFREEZE);
	return (POINTS_QZ_NONE);
}

/* The point's quiesce mark (POINTS_QZ_XATTR); none if it fails. */
static void
point_mark(const struct points_job *j, int clean)
{
	const char	*v = clean ? "clean" : "crash";
	int		 fd;

	if ((fd = openat(j->store_fd, j->name, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return;
	if (fsetxattr(fd, POINTS_QZ_XATTR, v, strlen(v), 0) != 0)
		warn("points: %s: its quiesce mark", j->name);
	(void)close(fd);
}

static int64_t
qz_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * One ask of the guest on fd: op sent under a nonce of its own, the
 * answer want with that nonce waited for wait_ms (another, a stale one,
 * dropped).  Its value (0 or 1), or -1: no answer.
 */
static int
qz_ask(int fd, uint8_t op, uint8_t want, int wait_ms)
{
	struct qz_msg	m, a;
	struct pollfd	pfd;
	int64_t		end = qz_now_ms() + wait_ms, left;

	memset(&m, 0, sizeof(m));
	m.op = op;
	if (getrandom(&m.nonce, sizeof(m.nonce), 0) != sizeof(m.nonce))
		return (-1);
	while (recv(fd, &a, sizeof(a), MSG_DONTWAIT) > 0)
		continue;	/* a hello, or an answer too late: stale */
	if (send(fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m))
		return (-1);
	while ((left = end - qz_now_ms()) > 0) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, (int)left) <= 0)
			continue;
		if (recv(fd, &a, sizeof(a), MSG_DONTWAIT) != (ssize_t)sizeof(a))
			return (-1);	/* the VMM gone */
		if (a.op == want && a.nonce == m.nonce)
			return (a.val != 0);
	}
	return (-1);
}

#define QZ_THAW_WAIT_MS	2000

int
points_run(const struct points_job *j)
{
	size_t	i;
	int	rc = POINTS_THINNED, qz = POINTS_QZ_NONE, frozen = -1;

	if (j->name[0] != '\0' && j->dm[0] != '\0' && point_unchanged(j))
		rc = POINTS_UNCHANGED;
	else if (j->name[0] != '\0' && j->dm[0] != '\0') {
		if (j->qz_fd > 0)
			frozen = qz_ask(j->qz_fd, QZ_FREEZE, QZ_FROZEN,
			    QZ_WAIT_MS);
		rc = point_take(j);
		/* Thawed always: a freeze that lands late is undone. */
		if (j->qz_fd > 0)
			qz = qz_ask(j->qz_fd, QZ_THAW, QZ_THAWED,
			    QZ_THAW_WAIT_MS) == 1 && frozen == 1 ?
			    POINTS_QZ_CLEAN : frozen == 1 ? POINTS_QZ_EARLY :
			    POINTS_QZ_NOFREEZE;
		if (rc == POINTS_TAKEN && qz != POINTS_QZ_NONE)
			point_mark(j, qz == POINTS_QZ_CLEAN);
	}
	for (i = 0; i < j->nthin && i < POINTS_MAX; i++)
		if (unlinkat(j->store_fd, j->thin[i], 0) != 0 &&
		    errno != ENOENT)
			warn("points: thin %s", j->thin[i]);
	/* XFS frees in the background: the room read next counts it. */
	if (j->nthin > 0 && syncfs(j->store_fd) != 0)
		warn("points: the store's syncfs");
	return (rc | qz << POINTS_QZ_SHIFT);
}
