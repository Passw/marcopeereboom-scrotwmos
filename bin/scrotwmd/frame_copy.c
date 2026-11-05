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
 * Copy mode's read that never waits (frame_copy.h).  The kept damage is
 * full-width bands, sorted and merged as they come; a read takes them
 * all.  The ring keeps its slots in issue order: a slot is copied only
 * after every slot issued before it, and only once its own fence has
 * signaled.  Every bound is checked in 64 bits.
 */

#include "bin/scrotwmd/frame_copy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
fc_init(struct frame_copy *fc, const struct fc_ops *ops, void *arg)
{
	memset(fc, 0, sizeof(*fc));
	fc->ops = ops;
	fc->arg = arg;
	fc->whole = 1;		/* the first frame is read whole */
	fc->prev_whole = 1;	/* and neither half holds one yet */
}

/* Rows y0 to y1 - 1 into the kept bands: merged, in order, at most 16. */
static void
keep_rows(struct frame_copy *fc, uint32_t y0, uint32_t y1)
{
	struct fc_band	*k = fc->kept;
	size_t		 i, j;

	for (i = 0; i < fc->nkept && k[i].y + k[i].h < y0; i++)
		;
	/* Merge every band that touches y0..y1 into one. */
	for (j = i; j < fc->nkept && k[j].y <= y1; j++) {
		if (k[j].y < y0)
			y0 = k[j].y;
		if (k[j].y + k[j].h > y1)
			y1 = k[j].y + k[j].h;
	}
	if (j == i && fc->nkept == FC_BANDS) {
		/* A seventeenth: one band, the extents. */
		if (k[0].y < y0)
			y0 = k[0].y;
		if (k[fc->nkept - 1].y + k[fc->nkept - 1].h > y1)
			y1 = k[fc->nkept - 1].y + k[fc->nkept - 1].h;
		k[0].y = y0;
		k[0].h = y1 - y0;
		fc->nkept = 1;
		return;
	}
	memmove(&k[i + 1], &k[j], (fc->nkept - j) * sizeof(*k));
	fc->nkept = fc->nkept - (j - i) + 1;
	k[i].y = y0;
	k[i].h = y1 - y0;
}

void
fc_damage(struct frame_copy *fc, const struct fc_rect *r, size_t n,
    int whole, uint32_t fh)
{
	int64_t	y0, y1;
	size_t	i;

	if (whole || n == 0) {
		fc->whole = 1;
		return;
	}
	for (i = 0; i < n; i++) {
		y0 = r[i].y;
		y1 = (int64_t)r[i].y + r[i].h;
		if (y0 < 0)
			y0 = 0;
		if (y1 > (int64_t)fh)
			y1 = fh;
		if (r[i].w > 0 && y1 > y0)
			keep_rows(fc, (uint32_t)y0, (uint32_t)y1);
	}
}

void
fc_whole(struct frame_copy *fc)
{
	fc->whole = 1;
}

size_t
fc_take(struct frame_copy *fc, uint32_t fh, struct fc_band out[FC_BANDS])
{
	size_t	i, n = 0;

	if (fc->whole && fh > 0) {
		out[0].y = 0;
		out[0].h = fh;
		n = 1;
	} else if (!fc->whole) {
		for (i = 0; i < fc->nkept; i++) {
			if (fc->kept[i].y >= fh)
				break;
			out[n] = fc->kept[i];
			if ((uint64_t)out[n].y + out[n].h > fh)
				out[n].h = fh - out[n].y;
			n++;
		}
	}
	fc->whole = 0;
	fc->nkept = 0;
	return (n);
}

/* The oldest slot out of the ring, its fence released. */
static void
pop(struct frame_copy *fc)
{
	fc->ops->release(fc->arg, &fc->slot[fc->head]);
	memset(&fc->slot[fc->head], 0, sizeof(fc->slot[fc->head]));
	fc->slot[fc->head].fd = -1;
	fc->head = (fc->head + 1) % FC_SLOTS;
	fc->n--;
}

void
fc_drop(struct frame_copy *fc)
{
	while (fc->n > 0)
		pop(fc);
	fc->head = 0;
	fc->whole = 1;
	fc->nkept = 0;
	fc->half = 0;
	fc->prev_whole = 1;
}

int
fc_issue(struct frame_copy *fc, uint32_t w, uint32_t h, uint64_t built_us,
    uint64_t window)
{
	const struct fc_ops	*o = fc->ops;
	struct fc_slot		*s;
	uint64_t		 t0, t1;
	size_t			 i;
	int			 k;

	if (w == 0 || h == 0 || (uint64_t)w * FC_BPP * h > window) {
		fc->st.not_read++;
		return (1);		/* its damage kept */
	}
	if (w != fc->w || h != fc->h) {
		fc_drop(fc);		/* a new size: whole, slots dropped */
		fc->w = w;
		fc->h = h;
	}
	if (fc->n == FC_SLOTS) {
		fc->st.not_read++;
		return (1);
	}
	k = (int)((fc->head + fc->n) % FC_SLOTS);
	s = &fc->slot[k];
	memset(s, 0, sizeof(*s));
	s->fd = -1;
	if ((s->nb = fc_take(fc, h, s->b)) == 0)
		return (1);		/* nothing changed since the last */
	s->w = w;
	s->h = h;
	s->built_us = built_us;
	t0 = o->now(fc->arg);
	if (o->begin(fc->arg, k, w, h) != 0) {
		o->end(fc->arg);
		fc->whole = 1;
		fc->st.not_read++;
		return (1);
	}
	for (i = 0; i < s->nb; i++)
		o->read(fc->arg, k, w, &s->b[i]);
	if (o->fence(fc->arg, &s->fd, &s->sync) != 0) {
		o->end(fc->arg);
		s->fd = -1;
		fc->whole = 1;
		fc->st.not_read++;
		return (1);
	}
	/* A GL sync object: flushed, so the GPU has the work at all. */
	if (s->fd < 0)
		o->flush(fc->arg);
	o->end(fc->arg);
	t1 = o->now(fc->arg);
	s->issued_us = t1;
	fc->native = s->fd >= 0;
	fc->st.issue[fc->st.nissue++ % FC_LINE_EVERY] = (uint32_t)(t1 - t0);
	fc->n++;
	return (0);
}

static int
cmp_u32(const void *a, const void *b)
{
	uint32_t	x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x < y ? -1 : x > y);
}

/* The p99 of the first n samples of v, in us; max with p 100. */
static double
pct(const uint32_t *v, size_t n, int p)
{
	static uint32_t	t[FC_LINE_EVERY];
	size_t		i;

	if (n == 0)
		return (0);
	if (n > FC_LINE_EVERY)
		n = FC_LINE_EVERY;
	memcpy(t, v, n * sizeof(*t));
	qsort(t, n, sizeof(*t), cmp_u32);
	i = p >= 100 ? n - 1 : (n * (size_t)p + 99) / 100 - 1;
	return (t[i]);
}

/* Every FC_LINE_EVERY copies, the copy line; the samples start again. */
static void
copy_line(struct frame_copy *fc)
{
	struct fc_stats	*st = &fc->st;
	char		 line[512];
	size_t		 n = st->ncopy;
	double		 mean = (double)st->copy_us / (double)n;

	(void)snprintf(line, sizeof(line), "copy-out: %zu frames, issue p99 "
	    "%.2f ms, copy mean %.2f ms p99 %.2f ms %.1f GB/s, turn p99 %.1f "
	    "ms max %.1f ms, bytes mean %llu, lag p99 %.1f ms, age p99 %.1f "
	    "ms, not read %llu, fence %s", n,
	    pct(st->issue, st->nissue, 99) / 1000, mean / 1000,
	    pct(st->copy, n, 99) / 1000,
	    st->copy_us > 0 ? (double)st->bytes / (double)st->copy_us / 1000 :
	    0, pct(st->turn, st->nturn, 99) / 1000,
	    pct(st->turn, st->nturn, 100) / 1000,
	    (unsigned long long)(st->bytes / n), pct(st->lag, n, 99) / 1000,
	    pct(st->age, n, 99) / 1000, (unsigned long long)st->not_read,
	    fc->native ? "native" : "gl");
	fc->ops->say(fc->arg, line);
	memset(st, 0, sizeof(*st));
}

/*
 * Into cur, from other, the rows of p (np bands) that no band of c (nc,
 * in order) covers, stride bytes a row: what the half written now lacks
 * that this frame does not bring.  The bytes copied.
 */
static uint64_t
copy_owed(uint8_t *cur, const uint8_t *other, uint64_t stride,
    const struct fc_band *p, size_t np, const struct fc_band *c, size_t nc)
{
	uint64_t	bytes = 0, y, e, from;
	size_t		i, j;

	for (i = 0; i < np; i++) {
		y = p[i].y;
		e = (uint64_t)p[i].y + p[i].h;
		for (j = 0; j < nc && y < e; j++) {
			if ((uint64_t)c[j].y + c[j].h <= y)
				continue;
			if (c[j].y >= e)
				break;
			if (c[j].y > y) {
				memcpy(cur + y * stride, other + y * stride,
				    (size_t)((c[j].y - y) * stride));
				bytes += (c[j].y - y) * stride;
			}
			from = (uint64_t)c[j].y + c[j].h;
			if (from > y)
				y = from;
		}
		if (y < e) {
			memcpy(cur + y * stride, other + y * stride,
			    (size_t)((e - y) * stride));
			bytes += (e - y) * stride;
		}
	}
	return (bytes);
}

/*
 * The oldest slot copied into the window and sent.  1 copied; 0 its
 * window gone (said by the glue), the frame not sent; -1 lost.
 */
static int
copy_one(struct frame_copy *fc)
{
	const struct fc_ops	*o = fc->ops;
	struct fc_slot		*s = &fc->slot[fc->head];
	const struct fc_band	*first = &s->b[0], *last = &s->b[s->nb - 1];
	const uint8_t		*src;
	uint8_t			*dst;
	uint64_t		 stride = (uint64_t)s->w * FC_BPP, t0, t1;
	uint64_t		 off, len, room, frame, at = 0, bytes = 0;
	struct fc_band		 all;
	size_t			 i;

	if ((uint64_t)last->y + last->h > s->h)
		return (-1);	/* never past the frame (rule 7) */
	off = (uint64_t)first->y * stride;
	len = ((uint64_t)last->y + last->h) * stride - off;
	if ((dst = o->target(fc->arg, s->w, s->h, &room)) == NULL) {
		pop(fc);
		fc->whole = 1;
		return (0);
	}
	frame = (uint64_t)s->h * stride;
	t0 = o->now(fc->arg);
	if ((src = o->map(fc->arg, (int)fc->head, (size_t)off,
	    (size_t)len)) == NULL)
		return (-1);
	if (room / 2 >= frame) {
		/* The older half: first what the newer changed since. */
		at = fc->half * frame;
		all.y = 0;
		all.h = s->h;
		bytes = copy_owed(dst + at, dst + (fc->half ^ 1) * frame,
		    stride, fc->prev_whole ? &all : fc->prev,
		    fc->prev_whole ? 1 : fc->nprev, s->b, s->nb);
		dst += at;
		memcpy(fc->prev, s->b, s->nb * sizeof(s->b[0]));
		fc->nprev = s->nb;
		fc->prev_whole = 0;
		fc->half ^= 1;
	} else {
		fc->half = 0;		/* one frame: the halves start again */
		fc->prev_whole = 1;
	}
	for (i = 0; i < s->nb; i++) {
		memcpy(dst + (uint64_t)s->b[i].y * stride,
		    src + (uint64_t)s->b[i].y * stride - off,
		    (size_t)((uint64_t)s->b[i].h * stride));
		bytes += (uint64_t)s->b[i].h * stride;
	}
	o->unmap(fc->arg, (int)fc->head);
	t1 = o->now(fc->arg);
	o->send(fc->arg, s->w, s->h, at);
	i = fc->st.ncopy % FC_LINE_EVERY;
	fc->st.copy[i] = (uint32_t)(t1 - t0);
	fc->st.lag[i] = (uint32_t)(t0 - s->issued_us);
	fc->st.age[i] = (uint32_t)(o->now(fc->arg) - s->built_us);
	fc->st.copy_us += t1 - t0;
	fc->st.bytes += bytes;
	fc->st.ncopy++;
	pop(fc);
	return (1);
}

int
fc_poll(struct frame_copy *fc)
{
	const struct fc_ops	*o = fc->ops;
	struct fc_slot		*s;
	uint64_t		 t0 = o->now(fc->arg), now;
	int			 r, copies = 0;

	while (fc->n > 0) {
		s = &fc->slot[fc->head];
		if ((r = o->ready(fc->arg, s)) == 0) {
			now = o->now(fc->arg);
			if (!s->late_said && now - s->issued_us >= FC_LATE_US) {
				o->say(fc->arg, "copy-out: a read 1 s late");
				s->late_said = 1;
			}
			break;
		}
		if (r < 0 || (r = copy_one(fc)) < 0) {
			/* Lost: nothing out is copied; the next read whole. */
			fc_drop(fc);
			break;
		}
		copies += r;
	}
	/* The turn that copied, then the line at each FC_LINE_EVERY. */
	if (copies > 0) {
		fc->st.turn[fc->st.nturn++ % FC_LINE_EVERY] =
		    (uint32_t)(o->now(fc->arg) - t0);
		if (fc->st.ncopy >= FC_LINE_EVERY)
			copy_line(fc);
	}
	return (copies);
}

int
fc_watch_fd(const struct frame_copy *fc)
{
	return (fc->n > 0 ? fc->slot[fc->head].fd : -1);
}

int
fc_wants_timer(const struct frame_copy *fc)
{
	return (fc->n > 0 && fc->slot[fc->head].fd < 0);
}
