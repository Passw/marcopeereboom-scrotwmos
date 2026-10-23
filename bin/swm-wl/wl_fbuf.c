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

#include "bin/swm-wl/wl_fbuf.h"

#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/vfs.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <i915_drm.h>

#define FBUF_DMA_BUF_MAGIC	0x444d4142	/* include/uapi/linux/magic.h */
#define FBUF_FDINFO_MAX		4096		/* the bytes of fdinfo read */
#define FBUF_EXP_NAME		"exp_name:\t"
#define FBUF_COUNT		"count:\t"
#define FBUF_ROUND		(2ULL << 20)	/* anv's large page, 2 MiB */
#define FBUF_PAGE		4096ULL		/* GEM_CREATE rounds up to it */

/*
 * Check 2: the first line of fd's info that begins "exp_name:\t", its
 * whole field equal to driver.  The holder names the buffer with any
 * bytes, newlines too, but that line comes after exp_name
 * (drivers/dma-buf/dma-buf.c), and only the first match counts.
 */
static int
fbuf_exporter(int fd, const char *driver, const char *fdinfo)
{
	char	 path[64], buf[FBUF_FDINFO_MAX + 1], *p, *e;
	ssize_t	 n;
	int	 f, ok = 0;

	if (snprintf(path, sizeof(path), "%s/%d", fdinfo, fd) >=
	    (int)sizeof(path) || (f = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(f, buf, FBUF_FDINFO_MAX);
	(void)close(f);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	for (p = buf; p != NULL && *p != '\0'; p = e != NULL ? e + 1 : NULL) {
		e = strchr(p, '\n');
		if (strncmp(p, FBUF_EXP_NAME, sizeof(FBUF_EXP_NAME) - 1) != 0)
			continue;
		p += sizeof(FBUF_EXP_NAME) - 1;
		ok = e != NULL && (size_t)(e - p) == strlen(driver) &&
		    strncmp(p, driver, (size_t)(e - p)) == 0;
		break;
	}
	return (ok);
}

/*
 * The first line of fd's info that begins "count:\t": the dma-buf's file
 * count, every fd and import of it in any process (a holder's name
 * comes after it, drivers/dma-buf/dma-buf.c).  -1: none read.
 */
int
fbuf_count(int fd, const char *fdinfo)
{
	char	 path[64], buf[FBUF_FDINFO_MAX + 1], *p, *e;
	ssize_t	 n;
	long	 v;
	int	 f;

	if (snprintf(path, sizeof(path), "%s/%d", fdinfo, fd) >=
	    (int)sizeof(path) || (f = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = read(f, buf, FBUF_FDINFO_MAX);
	(void)close(f);
	if (n <= 0)
		return (-1);
	buf[n] = '\0';
	for (p = buf; p != NULL && *p != '\0'; p = e != NULL ? e + 1 : NULL) {
		e = strchr(p, '\n');
		if (strncmp(p, FBUF_COUNT, sizeof(FBUF_COUNT) - 1) != 0)
			continue;
		errno = 0;
		v = strtol(p + sizeof(FBUF_COUNT) - 1, &p, 10);
		if (errno != 0 || p != e || v < 1 || v > INT_MAX)
			return (-1);
		return ((int)v);
	}
	return (-1);
}

int
fbuf_check(int fd, const struct bus_buf_add *ba,
    const struct fbuf_epoch *ep, const char *driver, const char *fdinfo,
    const char **why)
{
	const struct fbuf_layout	*l = NULL;
	struct statfs			 sf;
	off_t				 end;
	uint64_t			 i, max;

	/* 1: a dma-buf. */
	if (fd < 0 || fstatfs(fd, &sf) != 0 ||
	    (uint64_t)sf.f_type != FBUF_DMA_BUF_MAGIC) {
		*why = "not a dma-buf";
		return (-1);
	}
	/* 2: the display GPU's driver exported it. */
	if (!fbuf_exporter(fd, driver, fdinfo)) {
		*why = "not the display GPU's buffer";
		return (-1);
	}
	/* 3: XRGB8888, a modifier offered in this epoch. */
	for (i = 0; i < ep->n && i < BUS_BUF_MODIFIERS && l == NULL; i++)
		if (ep->l[i].modifier == ba->modifier)
			l = &ep->l[i];
	if (ba->format != BUS_BUF_XRGB8888 || l == NULL) {
		*why = "a format or modifier not offered";
		return (-1);
	}
	/* 4: the epoch's size. */
	if (ba->width != ep->width || ba->height != ep->height) {
		*why = "not the epoch's size";
		return (-1);
	}
	/*
	 * 5: dom0's own layout for the modifier, and the dma-buf as large
	 * as the layout's size, so every plane lies inside it: what dom0's
	 * sampler reads is bounded here, not by iris.  And no larger than
	 * that size and a third, rounded up to 2 MiB, the most the
	 * allocators round up (iris a quarter, then to 2 MiB; anv to 2 MiB
	 * when that adds at most a third): dom0 binds all of an import in
	 * its own address space, and a VM could name a 1 GiB blob for a
	 * frame of 8 MiB.
	 */
	if (ba->planes != l->planes) {
		*why = "not dom0's layout";
		return (-1);
	}
	for (i = 0; i < ba->planes && i < BUS_BUF_PLANES; i++)
		if (ba->offset[i] != l->offset[i] ||
		    ba->stride[i] != l->stride[i]) {
			*why = "not dom0's layout";
			return (-1);
		}
	if (l->size == 0 || (end = lseek(fd, 0, SEEK_END)) < 0 ||
	    (uint64_t)end < l->size) {
		*why = "smaller than its layout";
		return (-1);
	}
	max = l->size + (l->size + 2) / 3;
	max = (max + FBUF_ROUND - 1) & ~(FBUF_ROUND - 1);
	if ((uint64_t)end > max) {
		*why = "larger than its layout";
		return (-1);
	}
	return (0);
}

/* A modifier's tile: its width in bytes and its height in rows. */
static const struct {
	uint64_t	modifier;
	uint64_t	width, height;
} fbuf_tiles[] = {
	{ DRM_FORMAT_MOD_LINEAR,	256,	1 },
	{ I915_FORMAT_MOD_X_TILED,	512,	8 },
	{ I915_FORMAT_MOD_Y_TILED,	128,	32 },
	{ I915_FORMAT_MOD_4_TILED,	128,	32 },
};

int
fbuf_layout_of(uint64_t w, uint64_t h, uint64_t m, struct fbuf_layout *l)
{
	uint64_t	tw, th;
	size_t		i;

	for (i = 0; i < sizeof(fbuf_tiles) / sizeof(fbuf_tiles[0]); i++)
		if (fbuf_tiles[i].modifier == m)
			break;
	if (i == sizeof(fbuf_tiles) / sizeof(fbuf_tiles[0]) || w == 0 ||
	    h == 0 || w > FBUF_SIDE || h > FBUF_SIDE)
		return (-1);
	tw = fbuf_tiles[i].width;
	th = fbuf_tiles[i].height;
	memset(l, 0, sizeof(*l));
	l->modifier = m;
	l->planes = 1;
	l->stride[0] = (w * 4 + tw - 1) / tw * tw;
	l->size = l->stride[0] * ((h + th - 1) / th * th);
	l->size = (l->size + FBUF_PAGE - 1) & ~(FBUF_PAGE - 1);
	return (0);
}

/* An ioctl again while a signal or the GPU's own wait cut it short. */
static int
fbuf_ioctl(int fd, unsigned long req, void *arg)
{
	int	rv;

	do
		rv = ioctl(fd, req, arg);
	while (rv == -1 && (errno == EINTR || errno == EAGAIN));
	return (rv);
}

int
fbuf_make(int fd, const struct fbuf_layout *l)
{
	struct drm_i915_gem_create	c;
	struct drm_prime_handle		p;
	struct drm_gem_close		g;

	memset(&c, 0, sizeof(c));
	c.size = l->size;
	if (l->size == 0 || fbuf_ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &c) != 0)
		return (-1);
	memset(&p, 0, sizeof(p));
	p.handle = c.handle;
	p.flags = DRM_CLOEXEC | DRM_RDWR;
	if (fbuf_ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) != 0)
		p.fd = -1;
	/* The dma-buf holds the object; the handle is not needed. */
	memset(&g, 0, sizeof(g));
	g.handle = c.handle;
	(void)fbuf_ioctl(fd, DRM_IOCTL_GEM_CLOSE, &g);
	return (p.fd);
}

int
fbuf_rate(struct fbuf_bucket *b, uint64_t now_ms)
{
	const uint64_t	full = FBUF_RATE * 1000;

	if (!b->primed) {
		b->primed = 1;
		b->tokens = full;
		b->ms = now_ms;
	} else if (now_ms > b->ms) {
		/* FBUF_RATE a second: FBUF_RATE thousandths a ms. */
		b->tokens += (now_ms - b->ms) * FBUF_RATE;
		if (b->tokens > full)
			b->tokens = full;
		b->ms = now_ms;
	}
	if (b->tokens < 1000)
		return (0);
	b->tokens -= 1000;
	return (1);
}

void
fbuf_init(struct fbuf_sess *fs, const struct fbuf_ops *ops, uint64_t epoch)
{
	memset(fs, 0, sizeof(*fs));
	fs->ops = ops;
	fs->epoch = epoch;
}

static struct fbuf_slot *
fbuf_find(struct fbuf_sess *fs, uint64_t serial)
{
	size_t	i;

	for (i = 0; i < FBUF_SLOTS; i++)
		if (fs->s[i].serial != 0 && fs->s[i].serial == serial)
			return (&fs->s[i]);
	return (NULL);
}

static struct fbuf_slot *
fbuf_in(struct fbuf_sess *fs, int state)
{
	size_t	i;

	for (i = 0; i < FBUF_SLOTS; i++)
		if (fs->s[i].serial != 0 && fs->s[i].state == state)
			return (&fs->s[i]);
	return (NULL);
}

/* The session is owed a release of serial, once. */
static void
fbuf_owe(struct fbuf_sess *fs, uint64_t serial)
{
	size_t	i;

	for (i = 0; i < fs->nowed; i++)
		if (fs->owed[i] == serial)
			return;
	if (fs->nowed < BUS_BUF_LIVE)
		fs->owed[fs->nowed++] = serial;
}

/* The slot's buffer goes: its lock dropped, its watch, then freed. */
static void
fbuf_free(struct fbuf_sess *fs, struct fbuf_slot *s)
{
	size_t	i;

	if (s->state == FBUF_PENDING)
		fs->ops->unwatch(s->h);
	if (s->state == FBUF_PENDING || s->state == FBUF_SHOWN)
		fs->ops->unlock(s->h);
	fs->ops->freed(s->h);
	/* A freed serial is owed nothing: the set holds live ones only. */
	for (i = 0; i < fs->nowed; i++)
		if (fs->owed[i] == s->serial) {
			fs->owed[i] = fs->owed[--fs->nowed];
			break;
		}
	memset(s, 0, sizeof(*s));
}

/*
 * The slot leaves pending or shown, not to be shown again by dom0: its
 * lock dropped, and a release owed, or freed when the session removed it
 * or it is of an old epoch.
 */
static void
fbuf_leave(struct fbuf_sess *fs, struct fbuf_slot *s)
{
	if (s->removed || s->epoch != fs->epoch) {
		fbuf_free(fs, s);
		return;
	}
	if (s->state == FBUF_PENDING)
		fs->ops->unwatch(s->h);
	fs->ops->unlock(s->h);
	s->state = FBUF_ADDED;
	fbuf_owe(fs, s->serial);
}

/* The damage of one more frame joins the union; past 16, its extents. */
static void
fbuf_damage(struct fbuf_sess *fs, const struct bus_buf_rect *r, size_t n)
{
	uint64_t	x0, y0, x1, y1;
	size_t		i;

	if (fs->whole)
		return;
	if (n == 0) {
		fs->whole = 1;
		fs->ndmg = 0;
		return;
	}
	for (i = 0; i < n && fs->ndmg < BUS_BUF_DAMAGE; i++)
		fs->dmg[fs->ndmg++] = r[i];
	if (i == n)
		return;
	/* Past 16 rects: the extents of all of them. */
	x0 = y0 = UINT64_MAX;
	x1 = y1 = 0;
	for (i = 0; i < fs->ndmg; i++) {
		x0 = fs->dmg[i].x < x0 ? fs->dmg[i].x : x0;
		y0 = fs->dmg[i].y < y0 ? fs->dmg[i].y : y0;
		x1 = fs->dmg[i].x + fs->dmg[i].w > x1 ?
		    fs->dmg[i].x + fs->dmg[i].w : x1;
		y1 = fs->dmg[i].y + fs->dmg[i].h > y1 ?
		    fs->dmg[i].y + fs->dmg[i].h : y1;
	}
	for (i = 0; i < n; i++) {
		x0 = r[i].x < x0 ? r[i].x : x0;
		y0 = r[i].y < y0 ? r[i].y : y0;
		x1 = r[i].x + r[i].w > x1 ? r[i].x + r[i].w : x1;
		y1 = r[i].y + r[i].h > y1 ? r[i].y + r[i].h : y1;
	}
	fs->dmg[0].x = x0;
	fs->dmg[0].y = y0;
	fs->dmg[0].w = x1 - x0;
	fs->dmg[0].h = y1 - y0;
	fs->ndmg = 1;
}

/*
 * s, pending, is shown: its watch dropped when it was watched, the union
 * applied and cleared, the one shown before it leaves.
 */
static void
fbuf_show(struct fbuf_sess *fs, struct fbuf_slot *s, int watched)
{
	struct fbuf_slot	*old;
	size_t			 i;

	if (watched)
		fs->ops->unwatch(s->h);
	s->state = FBUF_SHOWN;
	fs->ops->show(s->h, fs->dmg, fs->whole ? 0 : fs->ndmg);
	fs->ndmg = 0;
	fs->whole = 0;
	for (i = 0; i < FBUF_SLOTS; i++) {
		old = &fs->s[i];
		if (old != s && old->serial != 0 && old->state == FBUF_SHOWN)
			fbuf_leave(fs, old);
	}
}

int
fbuf_admit(struct fbuf_sess *fs, uint64_t serial)
{
	size_t	i, live = 0;

	fs->admitted = 0;
	if (serial == 0 || serial <= fs->last)
		return (-1);
	fs->last = serial;
	/* Live: this epoch's, not removed; an old shown one is not. */
	for (i = 0; i < FBUF_SLOTS; i++)
		if (fs->s[i].serial != 0 && !fs->s[i].removed &&
		    fs->s[i].epoch == fs->epoch)
			live++;
	if (live >= BUS_BUF_LIVE)
		return (-1);
	fs->admitted = serial;
	return (0);
}

int
fbuf_add(struct fbuf_sess *fs, uint64_t serial, uint64_t width,
    uint64_t height, void *h)
{
	struct fbuf_slot	*slot = NULL;
	size_t			 i;

	if (serial == 0 || serial != fs->admitted)
		return (-1);
	fs->admitted = 0;
	/*
	 * At most one shown buffer is removed or of an old epoch, so with
	 * fewer than BUS_BUF_LIVE live a slot is free.
	 */
	for (i = 0; i < FBUF_SLOTS && slot == NULL; i++)
		if (fs->s[i].serial == 0)
			slot = &fs->s[i];
	if (slot == NULL)
		return (-1);
	slot->serial = serial;
	slot->epoch = fs->epoch;
	slot->width = width;
	slot->height = height;
	slot->state = FBUF_ADDED;
	slot->removed = 0;
	slot->h = h;
	return (0);
}

int
fbuf_frame(struct fbuf_sess *fs, uint64_t serial,
    const struct bus_buf_rect *r, size_t n, int ready)
{
	struct fbuf_slot	*s, *p;

	if ((s = fbuf_find(fs, serial)) == NULL || s->removed ||
	    s->epoch != fs->epoch)
		return (-1);
	fbuf_damage(fs, r, n);
	if (s->state == FBUF_PENDING)
		return (0);		/* its damage joins; no new lock */
	/* A pending other: released unshown. */
	if ((p = fbuf_in(fs, FBUF_PENDING)) != NULL && p != s)
		fbuf_leave(fs, p);
	if (s->state == FBUF_SHOWN) {
		/* Damaged again: no poll, no state change. */
		fs->ops->show(s->h, fs->dmg, fs->whole ? 0 : fs->ndmg);
		fs->ndmg = 0;
		fs->whole = 0;
		return (0);
	}
	fs->ops->lock(s->h);
	s->state = FBUF_PENDING;
	if (ready)
		fbuf_show(fs, s, 0);
	else
		fs->ops->watch(s->h);
	return (0);
}

void
fbuf_ready(struct fbuf_sess *fs, void *h)
{
	struct fbuf_slot	*s = fbuf_in(fs, FBUF_PENDING);

	if (s != NULL && s->h == h)
		fbuf_show(fs, s, 1);
}

int
fbuf_remove(struct fbuf_sess *fs, uint64_t serial)
{
	struct fbuf_slot	*s;

	if ((s = fbuf_find(fs, serial)) == NULL || s->removed)
		return (-1);
	if (s->state == FBUF_SHOWN)
		s->removed = 1;		/* freed when replaced */
	else
		fbuf_free(fs, s);
	return (0);
}

void
fbuf_epoch(struct fbuf_sess *fs, uint64_t epoch, uint64_t n)
{
	size_t	i;

	fs->epoch = epoch;
	fs->admitted = 0;
	for (i = 0; i < FBUF_SLOTS; i++)
		if (fs->s[i].serial != 0 &&
		    (n == 0 || fs->s[i].state != FBUF_SHOWN))
			fbuf_free(fs, &fs->s[i]);
	fs->nowed = 0;
	/* The epoch's first frame is a new buffer: shown whole. */
	fs->ndmg = 0;
	fs->whole = n > 0;
}

void
fbuf_renderer(struct fbuf_sess *fs)
{
	struct fbuf_slot	*s = fbuf_in(fs, FBUF_SHOWN);

	if (s != NULL)
		fs->ops->show(s->h, NULL, 0);
}

void
fbuf_copied(struct fbuf_sess *fs)
{
	size_t	i;

	for (i = 0; i < FBUF_SLOTS; i++)
		if (fs->s[i].serial != 0 && (fs->s[i].state == FBUF_PENDING ||
		    fs->s[i].state == FBUF_SHOWN))
			fbuf_leave(fs, &fs->s[i]);
	fs->ndmg = 0;
	fs->whole = 1;
}

void *
fbuf_get(struct fbuf_sess *fs, uint64_t serial)
{
	struct fbuf_slot	*s = fbuf_find(fs, serial);

	if (s == NULL || s->removed || s->epoch != fs->epoch)
		return (NULL);
	return (s->h);
}

void
fbuf_gone(struct fbuf_sess *fs)
{
	size_t	i;

	for (i = 0; i < FBUF_SLOTS; i++)
		if (fs->s[i].serial != 0)
			fbuf_free(fs, &fs->s[i]);
	fs->nowed = 0;
	for (i = 0; i < fs->ngiven; i++)
		(void)close(fs->given[i].fd);
	fs->ngiven = 0;
}

/* An owed serial whose buffer something still holds: kept owed. */
static int
fbuf_owed_busy(struct fbuf_sess *fs, uint64_t serial)
{
	struct fbuf_slot	*s = fbuf_find(fs, serial);

	return (s != NULL && fs->ops->busy(s->h));
}

size_t
fbuf_owed_ready(struct fbuf_sess *fs)
{
	size_t	i, n = 0;

	for (i = 0; i < fs->nowed; i++)
		n += !fbuf_owed_busy(fs, fs->owed[i]);
	return (n);
}

int
fbuf_take_owed(struct fbuf_sess *fs, struct bus_buf_release *rl)
{
	size_t	i = 0;

	memset(rl, 0, sizeof(*rl));
	while (i < fs->nowed) {
		if (fbuf_owed_busy(fs, fs->owed[i])) {
			i++;
			continue;
		}
		rl->serial[rl->n++] = fs->owed[i];
		fs->owed[i] = fs->owed[--fs->nowed];
	}
	return (rl->n > 0);
}

int
fbuf_give(struct fbuf_sess *fs, uint64_t serial, int fd)
{
	if (fs->ngiven == FBUF_GIVEN)
		return (-1);
	fs->given[fs->ngiven].serial = serial;
	fs->given[fs->ngiven++].fd = fd;
	return (0);
}

size_t
fbuf_live(struct fbuf_sess *fs, const char *fdinfo)
{
	size_t	i = 0, live = 0;

	while (i < fs->ngiven) {
		/* dom0 holds it, or the session does: fd and import its own. */
		if (fbuf_find(fs, fs->given[i].serial) != NULL ||
		    fbuf_count(fs->given[i].fd, fdinfo) != 1) {
			live++;
			i++;
			continue;
		}
		(void)close(fs->given[i].fd);
		fs->given[i] = fs->given[--fs->ngiven];
	}
	return (live);
}
