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
 * vm_d0_strip.c -- the stand-in's reading of the page's frame counters
 * and its record of the frames it showed (vm_d0.h), with no GL, so
 * test_vm_d0 holds it on fake windows.
 *
 * The page (regress/vm_d0.html) draws a strip at its top and one at its
 * bottom: 24 cells across its width, red, blue, then 22 bits, least
 * first, white for one and black for zero.  The page's window may be a
 * tile anywhere in the frame, so a row is a strip's when, from its first
 * red pixel, a red run then a blue run of about the same length follow;
 * the cell's width is half the two runs, and each bit is read at its
 * cell's middle.
 */

#include "vm_d0.h"

#include <stdlib.h>
#include <string.h>

#define D0_CELLS	24		/* sync, sync, 22 bits */
#define D0_BITS		(D0_CELLS - 2)
#define D0_SCAN		256		/* rows searched for a strip, each edge */
#define D0_MIN_CELL	4		/* a cell narrower is no strip */
#define D0_HI		0xa0		/* a channel on */
#define D0_LO		0x60		/* a channel off */

static struct d0_rec	*rec;
static size_t		 nrec, cap;

static uint32_t
px_at(const uint8_t *win, uint64_t stride, uint64_t x, uint64_t y)
{
	uint32_t	px;

	memcpy(&px, win + y * stride + x * 4, sizeof(px));
	return (px & 0xffffff);
}

/* Whether px is the color whose channels r, g, b are on (1) or off (0). */
static int
is(uint32_t px, int r, int g, int b)
{
	int	c[3] = { (int)(px >> 16) & 0xff, (int)(px >> 8) & 0xff,
		    (int)px & 0xff };
	int	want[3] = { r, g, b }, i;

	for (i = 0; i < 3; i++)
		if (want[i] ? c[i] < D0_HI : c[i] > D0_LO)
			return (0);
	return (1);
}

/* The counter in the strip at row y, or -1 when row y holds none. */
static int32_t
strip_at(const uint8_t *win, uint64_t w, uint64_t stride, uint64_t y)
{
	uint64_t	x0, x, red, blue, cw2;
	uint32_t	px;
	int32_t		v = 0;
	int		i;

	for (x0 = 0; x0 < w && !is(px_at(win, stride, x0, y), 1, 0, 0); x0++)
		;
	for (x = x0; x < w && is(px_at(win, stride, x, y), 1, 0, 0); x++)
		;
	red = x - x0;
	for (; x < w && is(px_at(win, stride, x, y), 0, 0, 1); x++)
		;
	blue = x - x0 - red;
	if (red < D0_MIN_CELL || blue < D0_MIN_CELL || red > 2 * blue ||
	    blue > 2 * red)
		return (-1);
	cw2 = red + blue;		/* two cells: the width, doubled */
	if (x0 + cw2 * D0_CELLS / 2 > w)
		return (-1);
	for (i = 0; i < D0_BITS; i++) {
		/* The middle of cell i + 2, in halves of a cell. */
		x = x0 + cw2 * (uint64_t)(2 * (i + 2) + 1) / 4;
		px = px_at(win, stride, x, y);
		if (is(px, 1, 1, 1))
			v |= (int32_t)1 << i;
		else if (!is(px, 0, 0, 0))
			return (-1);
	}
	return (v);
}

int32_t
d0_strip(const uint8_t *win, uint64_t w, uint64_t h, uint64_t stride,
    int top, int *row)
{
	uint64_t	i, y;
	int32_t		v;

	if (*row >= 0 && (uint64_t)*row < h &&
	    (v = strip_at(win, w, stride, (uint64_t)*row)) >= 0)
		return (v);
	for (i = 0; i < D0_SCAN && i < h; i++) {
		y = top ? i : h - 1 - i;
		if ((v = strip_at(win, w, stride, y)) >= 0) {
			*row = (int)y;
			return (v);
		}
	}
	return (-1);
}

void
d0_rec_reset(void)
{
	nrec = 0;
}

int
d0_rec_add(const struct d0_rec *r)
{
	struct d0_rec	*n;

	if (nrec == cap) {
		if (cap >= D0_REC_MAX ||
		    (n = reallocarray(rec, cap ? cap * 2 : 4096,
		    sizeof(*rec))) == NULL)
			return (-1);
		rec = n;
		cap = cap ? cap * 2 : 4096;
	}
	rec[nrec++] = *r;
	return (0);
}

static int
cmp_u32(const void *a, const void *b)
{
	uint32_t	x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x < y ? -1 : x > y);
}

int
d0_rec_sum(long c0, long c1, long span, struct d0_sum *s)
{
	uint32_t	*up;
	uint64_t	 sum = 0;
	size_t		 i;
	int32_t		 last = -1;

	memset(s, 0, sizeof(*s));
	if ((up = calloc(nrec + 1, sizeof(*up))) == NULL)
		return (-1);
	for (i = 0; i < nrec; i++) {
		if (rec[i].top < c0 || rec[i].top > c1)
			continue;
		s->uploads++;
		s->missed += rec[i].missed;
		if (rec[i].bot < 0)
			s->unread++;
		else if (rec[i].bot != rec[i].top)
			s->torn++;
		if (rec[i].top != last)
			s->shown++;
		last = rec[i].top;
		up[s->uploads - 1] = rec[i].up_us;
		sum += rec[i].up_us;
	}
	if (s->shown > 1 && span > 0)
		s->fps = (double)(s->shown - 1) * 1000 / (double)span;
	if (s->uploads > 0) {
		qsort(up, s->uploads, sizeof(*up), cmp_u32);
		s->up_mean = (double)sum / (double)s->uploads / 1000;
		s->up_p99 = (double)up[(s->uploads * 99 + 99) / 100 - 1] /
		    1000;
	}
	free(up);
	return (0);
}
