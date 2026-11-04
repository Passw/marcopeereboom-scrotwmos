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
 * test_backup_place -- the backup VM's work in a place, on the host
 * (bin/swm-backup/place.c, doc/design-timemachine-place.md, "Tests"): the
 * wire's names and headers; the probe; the lock; the sweep; a small file
 * put, got, listed and unlinked; the fit rule; a whole copy and then a
 * delta, their runs from points_ranges, each read back byte for byte the
 * point with its holes, the first copy as it was; a name taken; runs that
 * lie; publishing by link.  In a scratch directory beside this binary;
 * the clones need reflink there, or SKIP.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* fallocate, SEEK_DATA */
#endif

#include "bin/swm-backup/place.h"
#include "lib/libsession/mon_points.h"

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <linux/falloc.h>	/* FALLOC_FL_PUNCH_HOLE */
#include <linux/fs.h>		/* FICLONE */

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tally.h"

/* Copies' names: BACKUP_COPY_NAME hex digits, as keys_copy_name's. */
#define C1	"c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1"
#define C2	"c2c2c2c2c2c2c2c2c2c2c2c2c2c2c2c2"
#define C3	"c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3"
#define C7	"c7c7c7c7c7c7c7c7c7c7c7c7c7c7c7c7"
#define C8	"c8c8c8c8c8c8c8c8c8c8c8c8c8c8c8c8"
#define C9	"c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9"

static int	no_part(void);

/*
 * A place whose file system refuses O_DIRECT, while refuse_direct: every
 * openat of place.c here, the rest as the kernel answers.
 */
static int	refuse_direct;

int
openat(int at, const char *path, int flags, ...)
{
	va_list	ap;
	int	mode = 0;

	if (flags & (O_CREAT | O_TMPFILE)) {
		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
	}
	if (refuse_direct && (flags & O_DIRECT)) {
		errno = EINVAL;
		return (-1);
	}
	return ((int)syscall(SYS_openat, at, path, flags, mode));
}

/*
 * A place whose server does not answer for one name, while stat_fail
 * names it: fstatat of it fails EIO, every other as the kernel answers.
 */
static const char	*stat_fail;

int
fstatat(int at, const char *path, struct stat *st, int flags)
{
	if (stat_fail != NULL && strcmp(path, stat_fail) == 0) {
		errno = EIO;
		return (-1);
	}
	return ((int)syscall(SYS_newfstatat, at, path, st, flags));
}

/*
 * A listing the place cuts short, while readdir_fail: readdir answers
 * that many entries, then fails EIO.
 */
static int	readdir_fail;

struct dirent *
readdir(DIR *d)
{
	static struct dirent	*(*real)(DIR *);

	if (readdir_fail > 0 && --readdir_fail == 0) {
		errno = EIO;
		return (NULL);
	}
	if (real == NULL)
		*(void **)&real = dlsym(RTLD_NEXT, "readdir");
	return (real(d));
}

#define BLK	4096
#define MIB	(1024 * 1024)
#define SIZE	(4 * MIB)
#define RMAX	16

static int	dfd = -1;

static int
fill(int fd, off_t off, size_t len, int c)
{
	static char	buf[BLK];
	size_t		n;

	memset(buf, c, sizeof(buf));
	for (n = 0; n < len; n += BLK)
		if (pwrite(fd, buf, BLK, off + (off_t)n) != BLK)
			return (-1);
	return (fdatasync(fd));
}

/* 1 when the files a and b of dfd hold the same bytes, size and all. */
static int
same(int a, const char *b)
{
	static char	x[BLK], y[BLK];
	struct stat	sa, sb;
	off_t		off;
	int		fb, ok = 1;

	if ((fb = openat(dfd, b, O_RDONLY)) < 0)
		return (0);
	if (fstat(a, &sa) != 0 || fstat(fb, &sb) != 0 ||
	    sa.st_size != sb.st_size)
		ok = 0;
	for (off = 0; ok && off < sa.st_size; off += BLK)
		if (pread(a, x, BLK, off) != BLK ||
		    pread(fb, y, BLK, off) != BLK || memcmp(x, y, BLK) != 0)
			ok = 0;
	(void)close(fb);
	return (ok);
}

/* The first data at or after off in name, or -1. */
static off_t
data_at(const char *name, off_t off)
{
	off_t	d;
	int	fd;

	if ((fd = openat(dfd, name, O_RDONLY)) < 0)
		return (-1);
	d = lseek(fd, off, SEEK_DATA);
	(void)close(fd);
	return (d);
}

static int
there(const char *name)
{
	struct stat	st;

	return (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0);
}

/* points_ranges' runs as the wire's. */
struct runs {
	size_t			n;
	struct backup_range	r[RMAX];
};

static int
runs_add(void *arg, uint64_t off, uint64_t len, int data)
{
	struct runs	*s = arg;

	if (s->n == RMAX)
		return (-1);
	memset(&s->r[s->n], 0, sizeof(s->r[s->n]));
	s->r[s->n].off = off;
	s->r[s->n].len = len;
	s->r[s->n++].data = (uint32_t)data;
	return (0);
}

static void
copy_set(struct backup_copy *c, const char *name, const char *base,
    size_t n, size_t manlen)
{
	memset(c, 0, sizeof(*c));
	(void)snprintf(c->name, sizeof(c->name), "%s", name);
	(void)snprintf(c->base, sizeof(c->base), "%s", base);
	c->size = SIZE;
	c->nranges = (uint32_t)n;
	c->manlen = (uint32_t)manlen;
}

static void
test_wire(void)
{
	struct backup_hdr	h;
	char			long_name[BACKUP_NAME_MAX + 1];

	tally_check(backup_name_ok("0a1b.m") && backup_name_ok("h0") &&
	    !backup_name_ok("") && !backup_name_ok(".x") &&
	    !backup_name_ok("..") && !backup_name_ok("a/b") &&
	    !backup_name_ok("A"), "wire: a place name, [0-9a-z.] only");
	memset(long_name, 'a', sizeof(long_name));
	tally_check(!backup_name_ok(long_name),
	    "wire: a name with no NUL inside");
	backup_hdr_set(&h, BACKUP_REPLY, sizeof(struct backup_reply) + 5);
	tally_check(backup_reply_ok(&h, 5) && !backup_reply_ok(&h, 4) &&
	    !backup_hdr_ok(&h, BACKUP_COPY), "wire: a reply, held to its max");
	h.len = sizeof(struct backup_reply) - 1;
	tally_check(!backup_reply_ok(&h, 100),
	    "wire: a reply shorter than its part");
	backup_hdr_set(&h, BACKUP_COPY, BACKUP_PAYLOAD_MAX + 1);
	tally_check(!backup_hdr_ok(&h, BACKUP_COPY),
	    "wire: a payload past the max");
}

static void
test_small(void)
{
	char	buf[256];
	size_t	len;
	int	fd, l1, l2;

	tally_check(place_put(dfd, "h0", "header", 6) == BACKUP_OK &&
	    place_get(dfd, "h0", buf, sizeof(buf), &len) == BACKUP_OK &&
	    len == 6 && memcmp(buf, "header", 6) == 0 && !there("h0.part"),
	    "small: put, then got, no .part left");
	tally_check(place_put(dfd, "h0", "two", 3) == BACKUP_OK &&
	    place_get(dfd, "h0", buf, sizeof(buf), &len) == BACKUP_OK &&
	    len == 3, "small: put again, replaced whole");
	tally_check(place_get(dfd, "h0", buf, 2, &len) == BACKUP_IO,
	    "small: a file longer than the caller takes, refused");
	tally_check(place_get(dfd, "nope", buf, sizeof(buf), &len) ==
	    BACKUP_ENOENT, "small: no such name");
	tally_check(place_get(dfd, "../x", buf, sizeof(buf),
	    &len) == BACKUP_BAD &&
	    place_put(dfd, "a/b", "x", 1) == BACKUP_BAD,
	    "small: a name with a slash, refused");
	fd = openat(dfd, "Upper", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	tally_check(place_list(dfd, buf, sizeof(buf), &len) == BACKUP_OK &&
	    memmem(buf, len, "h0", 3) != NULL &&
	    memmem(buf, len, "Upper", 6) == NULL,
	    "small: listed, a name not the place's left out");
	(void)unlinkat(dfd, "Upper", 0);
	tally_check(place_unlink(dfd, "h0") == BACKUP_OK &&
	    place_unlink(dfd, "h0") == BACKUP_ENOENT, "small: unlinked");

	{
		static const char *const	ours[] = { "h0.part", "h1.part",
					    "probe.part", "probe3.part",
					    C1 ".0123abcd.part",
					    C1 ".0123abcd.m.part" };
		static const char *const	theirs[] = { "old.part",
					    "notes.part", C1 ".part",
					    C1 ".0123ABCD.part", "x." C1
					    ".0123abcd.part" };
		size_t				i;
		int				ok = 1;

		for (i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
			(void)close(openat(dfd, ours[i], O_CREAT | O_WRONLY,
			    0600));
		for (i = 0; i < sizeof(theirs) / sizeof(theirs[0]); i++)
			(void)close(openat(dfd, theirs[i], O_CREAT | O_WRONLY,
			    0600));
		fd = openat(dfd, "keep", O_CREAT | O_WRONLY, 0600);
		(void)close(fd);
		place_sweep(dfd);
		for (i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
			ok = ok && !there(ours[i]);
		tally_check(ok && there("keep"), "sweep: the agent's own .part "
		    "files gone, a file kept");
		ok = 1;
		for (i = 0; i < sizeof(theirs) / sizeof(theirs[0]); i++) {
			ok = ok && there(theirs[i]);
			(void)unlinkat(dfd, theirs[i], 0);
		}
		tally_check(ok,
		    "sweep: a .part not the agent's (the owner's own "
		    "in the place's directory) kept");
	}
	(void)unlinkat(dfd, "keep", 0);

	l1 = place_lock(dfd);
	l2 = place_lock(dfd);
	tally_check(l1 >= 0 && l2 < 0, "lock: one writer, the second refused");
	if (l1 >= 0)
		(void)close(l1);
	l2 = place_lock(dfd);
	tally_check(l2 >= 0, "lock: free once the first is gone");
	if (l2 >= 0)
		(void)close(l2);

	tally_check(place_fits(10, 100, 100) && !place_fits(10, 14, 100) &&
	    !place_fits(200, 100, 1000) && place_fits(1, 70ULL << 30,
	    10ULL << 40) && !place_fits(1, 63ULL << 30, 10ULL << 40),
	    "fit: the smaller of 5%% and 64 GiB kept free");
}

/* A file of the place made, empty. */
static void
touch(const char *name)
{
	(void)close(openat(dfd, name, O_CREAT | O_WRONLY, 0600));
}

/*
 * A half of a copy whose stat fails EIO: neither half swept, the listing
 * failed; an orphan, its other half ENOENT, still swept.  A readdir
 * that fails part way: the listing failed.
 */
static void
test_stat_errors(void)
{
	char	lst[256];
	size_t	ll;

	touch(C8);
	touch(C8 ".m");
	touch(C9);
	stat_fail = C8 ".m";
	place_sweep(dfd);
	stat_fail = NULL;
	tally_check(there(C8) && there(C8 ".m"),
	    "sweep: a manifest's stat EIO, "
	    "its copy's data kept");
	stat_fail = C8;
	place_sweep(dfd);
	stat_fail = NULL;
	tally_check(there(C8) && there(C8 ".m") && !there(C9), "sweep: a data "
	    "file's stat EIO, its manifest kept; an orphan swept");
	stat_fail = C8 ".m";
	tally_check(place_copies(dfd, lst, sizeof(lst), &ll) == BACKUP_IO,
	    "copies: a half's stat EIO, the listing failed");
	stat_fail = NULL;
	tally_check(place_copies(dfd, lst, sizeof(lst), &ll) == BACKUP_OK &&
	    ll == BACKUP_COPY_NAME + 1 && strcmp(lst, C8) == 0,
	    "copies: answered, the copy listed");
	readdir_fail = 2;
	tally_check(place_copies(dfd, lst, sizeof(lst), &ll) == BACKUP_IO,
	    "copies: readdir failed mid-listing, IO, not a shorter list");
	readdir_fail = 2;
	tally_check(place_list(dfd, lst, sizeof(lst), &ll) == BACKUP_IO,
	    "list: readdir failed mid-listing, IO, not a shorter list");
	readdir_fail = 0;
	(void)unlinkat(dfd, C8, 0);
	(void)unlinkat(dfd, C8 ".m", 0);
}

/*
 * The place's directory below the mount: made only with make, a leading
 * "/" the mount's root, never through "..", never through a link.
 */
static void
test_open(void)
{
	struct stat	st, sm;
	int		fd;

	tally_check((fd = place_open(dfd, "pa/pb", 0)) < 0 && errno == ENOENT &&
	    !there("pa"), "open: a path not there, not made");
	tally_check((fd = place_open(dfd, "pa/pb", 1)) >= 0 && fstat(fd,
	    &st) == 0 &&
	    S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700 &&
	    there("pa/pb"), "open: made, each part, mode 0700");
	if (fd >= 0)
		(void)close(fd);
	tally_check((fd = place_open(dfd, "/pa//pb/", 0)) >= 0 && fstat(fd,
	    &sm) == 0 && sm.st_ino == st.st_ino, "open: a leading \"/\" the "
	    "mount's root, slashes doubled");
	if (fd >= 0)
		(void)close(fd);
	tally_check((fd = place_open(dfd, "/", 0)) >= 0 && fstat(fd,
	    &sm) == 0 &&
	    fstat(dfd, &st) == 0 && sm.st_ino == st.st_ino &&
	    (close(fd), (fd = place_open(dfd, "", 0)) >= 0),
	    "open: \"/\" and \"\" the mount itself");
	if (fd >= 0)
		(void)close(fd);
	tally_check(place_open(dfd, "..", 1) < 0 && place_open(dfd, "pa/../pa",
	    0) < 0 && place_open(dfd, "pa/../px", 1) < 0 && !there("px"),
	    "open: \"..\" refused, made or not");
	/* The share's: the last part alone made, never its parent. */
	tally_check(place_open(dfd, "pq/share", PLACE_MAKE_LEAF) < 0 &&
	    !there("pq") &&
	    place_make_mode(BACKUP_MOUNT_LEAF) == PLACE_MAKE_LEAF &&
	    place_make_mode(BACKUP_MOUNT_MAKE) == PLACE_MAKE_ALL &&
	    place_make_mode(0) == PLACE_MAKE_NONE,
	    "open: leaf, its parent not there: nothing made");
	tally_check((fd = place_open(dfd, "pa/share", PLACE_MAKE_LEAF)) >=
	    0 && fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0700 &&
	    there("pa/share"), "open: leaf, made in its parent, mode 0700");
	if (fd >= 0)
		(void)close(fd);
	(void)unlinkat(dfd, "pa/share", AT_REMOVEDIR);
	(void)symlinkat("pa", dfd, "pl");
	tally_check(place_open(dfd, "pl/pb", 0) < 0 && place_open(dfd, "pl/pc",
	    1) < 0 && !there("pa/pc") && place_open(dfd, "pl", 1) < 0,
	    "open: a link refused, nothing made through it");
	(void)unlinkat(dfd, "pl", 0);
	(void)unlinkat(dfd, "pa/pb", AT_REMOVEDIR);
	(void)unlinkat(dfd, "pa", AT_REMOVEDIR);
}

/*
 * A FIFO where a file of the place is read (h0, a base, a copy read
 * back): IO at once, never an open that waits for a writer.  The alarm
 * fails the test on a hang.
 */
static void
test_fifo(void)
{
	struct backup_copy	c;
	char			buf[64], part[BACKUP_PART_LEN];
	uint64_t		w;
	uint32_t		got;
	size_t			len;
	int			src;

	if (mkfifoat(dfd, "h0", 0600) != 0 || mkfifoat(dfd, C7, 0600) != 0) {
		tally_fail("fifo: mkfifoat: %s", strerror(errno));
		return;
	}
	(void)alarm(10);
	tally_check(place_get(dfd, "h0", buf, sizeof(buf), &len) == BACKUP_IO,
	    "fifo: GET of a FIFO, IO at once");
	tally_check(place_read(dfd, "h0", 0, 512, 0, buf, &got) == BACKUP_IO,
	    "fifo: READ of a FIFO, IO at once");
	src = openat(dfd, "point2", O_CREAT | O_RDWR, 0600);
	copy_set(&c, C3, C7, 0, 0);
	tally_check(src >= 0 && ftruncate(src, SIZE) == 0 && place_write(dfd,
	    src,
	    &c, NULL, "", part, &w) == BACKUP_IO && !there(C3) && no_part(),
	    "fifo: a base that is a FIFO, IO at once, nothing left");
	(void)alarm(0);
	if (src >= 0)
		(void)close(src);
	(void)unlinkat(dfd, "point2", 0);
	(void)unlinkat(dfd, "h0", 0);
	(void)unlinkat(dfd, C7, 0);
}

/* 1 when no file of the place ends in ".part". */
static int
no_part(void)
{
	char	buf[4096];
	size_t	len, i, n;

	if (place_list(dfd, buf, sizeof(buf), &len) != BACKUP_OK)
		return (0);
	for (i = 0; i < len; i += n + 1) {
		n = strlen(buf + i);
		if (n > 5 && strcmp(buf + i + n - 5, ".part") == 0)
			return (0);
	}
	return (1);
}

/* A copy written and published, as the backup VM's COPY and PUBLISH. */
static int
copy(int pt, const struct backup_copy *c, const struct backup_range *r,
    const char *man, int linkpub, uint64_t *w)
{
	char	part[BACKUP_PART_LEN];
	int	rv;

	if ((rv = place_write(dfd, pt, c, r, man, part, w)) != BACKUP_OK)
		return (rv);
	return (place_publish(dfd, c->name, part, linkpub));
}

static void
test_copies(void)
{
	struct backup_copy	c;
	struct backup_range	bad;
	struct runs		s;
	char			m[8], part[BACKUP_PART_LEN], lst[256];
	static char		rb[MIB];
	size_t			ml, ll;
	unsigned int		p;
	uint32_t		got;
	uint64_t		w;
	int			pt, anchor, fd, rc;

	p = place_probe(dfd);
	tally_check((p & BACKUP_P_NEED) == BACKUP_P_NEED &&
	    !there("probe.part"),
	    "probe: holes, a punch, SEEK_DATA and a link, nothing left");
	if ((p & BACKUP_P_CLONE) == 0) {
		tally_skip_note(25, "copies: no reflink here");
		return;
	}

	/* The point: data at 0 and at 2 MiB, a hole between and after. */
	pt = openat(dfd, "point", O_CREAT | O_RDWR, 0600);
	tally_check(pt >= 0 && ftruncate(pt, SIZE) == 0 && fill(pt, 0,
	    64 * 1024,
	    'a') == 0 && fill(pt, 2 * MIB, BLK, 'b') == 0, "copies: the rig");
	memset(&s, 0, sizeof(s));
	tally_check(points_ranges(-1, pt, runs_add, &s) == 0 && s.n == 2,
	    "copies: a whole copy's runs, two");
	copy_set(&c, C1, "", s.n, 4);
	tally_check(place_write(dfd, pt, &c, s.r, "man1", part,
	    &w) == BACKUP_OK &&
	    strlen(part) == 8 && !there(C1) && !there(C1 ".m") && !no_part(),
	    "copies: written, nothing published, its .part files there");
	tally_check(place_publish(dfd, C1, part, 0) == BACKUP_OK &&
	    w == 64 * 1024 + BLK && same(pt, C1) && no_part(),
	    "copies: published whole, the point byte for byte, no .part left");
	tally_check(data_at(C1, 64 * 1024) == 2 * MIB,
	    "copies: the hole between kept");
	tally_check(place_get(dfd, C1 ".m", m, sizeof(m), &ml) == BACKUP_OK &&
	    ml == 4 && memcmp(m, "man1", 4) == 0,
	    "copies: its manifest beside it");
	tally_check(place_read(dfd, C1, 0, MIB, 1, rb, &got) == BACKUP_OK &&
	    got == MIB && rb[0] == 'a' && rb[64 * 1024 - 1] == 'a' &&
	    rb[64 * 1024] == 0 && rb[MIB - 1] == 0,
	    "read: a chunk back, O_DIRECT, the hole as zeros");
	tally_check(place_read(dfd, C1, SIZE - BLK, MIB, 0, rb,
	    &got) == BACKUP_OK &&
	    got == BLK, "read: past the end, only what is there");
	tally_check(place_read(dfd, C1, 1, 512, 1, rb, &got) == BACKUP_BAD,
	    "read: O_DIRECT off a sector, refused");
	refuse_direct = 1;
	tally_check(place_read(dfd, C1, 0, MIB, 1, rb, &got) == BACKUP_IO,
	    "read: a place that refuses O_DIRECT, IO: never a buffered read "
	    "(this guest's cache) answering for the place");
	refuse_direct = 0;

	/* The anchor: a clone of the point as copied, then the point moves. */
	anchor = openat(dfd, "anchor", O_CREAT | O_RDWR, 0600);
	tally_check(anchor >= 0 && ioctl(anchor, FICLONE, pt) == 0 &&
	    fill(pt, 32 * 1024, BLK, 'x') == 0 &&
	    fallocate(pt, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
	    2 * MIB, BLK) == 0, "copies: a block written, one punched");
	memset(&s, 0, sizeof(s));
	tally_check(points_ranges(anchor, pt, runs_add, &s) == 0 && s.n == 2 &&
	    s.r[0].data && !s.r[1].data, "copies: a delta's runs, a write and "
	    "a punch");
	copy_set(&c, C2, C1, s.n, 4);
	rc = copy(pt, &c, s.r, "man2", 0, &w);
	tally_check(rc == BACKUP_OK && w <= 64 * 1024 && same(pt, C2),
	    "copies: the delta, the point byte for byte");
	/* Past the copy-on-write preallocation around the block written. */
	tally_check(data_at(C2, MIB) == -1, "copies: the delta's punch kept");
	tally_check(same(anchor, C1), "copies: the first copy as it was");

	tally_check(place_write(dfd, pt, &c, s.r, "man2", part,
	    &w) == BACKUP_OK &&
	    place_publish(dfd, C2, part, 0) == BACKUP_EXISTS && no_part() &&
	    same(pt, C2), "copies: a name taken, EXISTS, nothing left");
	tally_check(place_write(dfd, pt, &c, s.r, "man2", part,
	    &w) == BACKUP_OK &&
	    (place_abort(dfd, C2, part), no_part()),
	    "copies: a copy written, abandoned, nothing left");
	copy_set(&c, C3, C1, 1, 0);
	memset(&bad, 0, sizeof(bad));
	bad.off = SIZE - BLK;
	bad.len = 2 * BLK;
	bad.data = 1;
	tally_check(copy(pt, &c, &bad, "", 0, &w) == BACKUP_BAD && !there(C3) &&
	    no_part(), "copies: a run past the point's end, refused");
	copy_set(&c, C3, C1, 0, 0);
	c.size = SIZE + BLK;
	tally_check(copy(pt, &c, NULL, "", 0, &w) == BACKUP_BAD,
	    "copies: a size not the point's, refused");
	copy_set(&c, C3, C9, 0, 0);
	tally_check(copy(pt, &c, NULL, "", 0, &w) == BACKUP_ENOENT && no_part(),
	    "copies: no such base");
	copy_set(&c, "c3", C1, 0, 0);
	tally_check(copy(pt, &c, NULL, "", 0, &w) == BACKUP_BAD,
	    "copies: a name not a copy's, refused");
	copy_set(&c, C3, C2, 0, 4);
	tally_check(copy(pt, &c, NULL, "man3", 1, &w) == BACKUP_OK &&
	    same(pt, C3) && there(C3 ".m") && no_part(),
	    "copies: published by link, as on NFS and SMB");
	tally_check(copy(pt, &c, NULL, "man3", 1, &w) == BACKUP_EXISTS &&
	    no_part(),
	    "copies: by link, a name taken, EXISTS");

	/* Orphans: a copy's data with no manifest, a manifest with none. */
	fd = openat(dfd, C9, O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	fd = openat(dfd, C8 ".m", O_CREAT | O_WRONLY, 0600);
	(void)close(fd);
	tally_check(place_copies(dfd, lst, sizeof(lst), &ll) == BACKUP_OK &&
	    ll == 3 * (BACKUP_COPY_NAME + 1) && memmem(lst, ll, C9,
	    sizeof(C9)) == NULL, "copies: listed, three, no orphan among them");
	place_sweep(dfd);
	tally_check(!there(C9) && !there(C8 ".m") && there(C1) &&
	    there(C1 ".m") &&
	    there(C3), "sweep: the orphans gone, every copy kept");

	(void)close(anchor);
	(void)close(pt);
	(void)unlinkat(dfd, "anchor", 0);
	(void)unlinkat(dfd, "point", 0);
}

int
main(int argc, char **argv)
{
	char		d[PATH_MAX], b[PATH_MAX];
	const char	*names[] = { C1, C1 ".m", C2, C2 ".m", C3, C3 ".m",
	    "lock" };
	size_t		i;

	(void)argc;
	printf("a backup place's work:\n");
	tally_plan(60);
	(void)snprintf(b, sizeof(b), "%s", argv[0]);
	(void)snprintf(d, sizeof(d), "%s/backup-place.XXXXXX", dirname(b));
	if (mkdtemp(d) == NULL || (dfd = open(d, O_RDONLY | O_DIRECTORY)) <
	    0) {
		perror("scratch dir");
		return (1);
	}
	test_wire();
	test_small();
	test_stat_errors();
	test_fifo();
	test_open();
	test_copies();
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		(void)unlinkat(dfd, names[i], 0);
	(void)close(dfd);
	if (rmdir(d) != 0)
		perror(d);
	/* FAIL_ON_SKIP=1 (check-root): a skip is a failure. */
	return (tally_done());
}
