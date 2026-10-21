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
 * test_vm_d0 -- the stand-in for dom0's reading of the page's strips and
 * its count of the frames it showed (regress/vm_d0_strip.c), on fake
 * windows drawn as regress/vm_d0.html draws them: the page the whole
 * frame, a tile on the right, cells of a width that is not whole, a
 * stride past the row, no strip, a cell no reader can trust; then the
 * record: frames shown twice, a torn one, an unread one, one out of the
 * range, and the record emptied.
 */

#include "vm_d0.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RED	0xff0000U
#define BLUE	0x0000ffU
#define WHITE	0xffffffU
#define BLACK	0x000000U
#define OTHER	0x336699U	/* what is not the page */
#define STRIP_H	12		/* the page's strip, in rows */

static int	failures, tests;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

static void
fill(uint8_t *win, uint64_t stride, uint64_t x0, uint64_t y0, uint64_t w,
    uint64_t h, uint32_t px)
{
	uint64_t	x, y;

	for (y = y0; y < y0 + h; y++)
		for (x = x0; x < x0 + w; x++)
			memcpy(win + y * stride + x * 4, &px, sizeof(px));
}

/* The page's strip of v, pw wide at x0, rows y0 on, cells as CSS cuts. */
static void
strip(uint8_t *win, uint64_t stride, uint64_t x0, uint64_t y0, uint64_t pw,
    uint32_t v)
{
	uint64_t	a, b;
	uint32_t	px;
	int		i;

	for (i = 0; i < 24; i++) {
		a = x0 + pw * (uint64_t)i / 24;
		b = x0 + pw * (uint64_t)(i + 1) / 24;
		if (i == 0)
			px = RED;
		else if (i == 1)
			px = BLUE;
		else
			px = (v >> (i - 2)) & 1 ? WHITE : BLACK;
		fill(win, stride, a, y0, b - a, STRIP_H, px);
	}
}

static uint8_t *
frame(uint64_t w, uint64_t h, uint64_t stride)
{
	uint8_t	*win;

	if ((win = calloc(h, stride)) == NULL) {
		perror("calloc");
		exit(1);
	}
	fill(win, stride, 0, 0, w, h, OTHER);
	return (win);
}

static void
strips(void)
{
	uint8_t	*win;
	int	 top, bot;

	printf("\n-- the strips --\n");
	win = frame(1920, 200, 1920 * 4);
	strip(win, 1920 * 4, 0, 30, 1920, 0x2a5a5);
	strip(win, 1920 * 4, 0, 200 - STRIP_H, 1920, 0x2a5a6);
	top = bot = -1;
	check(d0_strip(win, 1920, 200, 1920 * 4, 1, &top) == 0x2a5a5 &&
	    top == 30, "the page whole: the top strip below a bar, its row");
	check(d0_strip(win, 1920, 200, 1920 * 4, 0, &bot) == 0x2a5a6 &&
	    bot == 199, "the page whole: the bottom strip, its row");
	strip(win, 1920 * 4, 0, 30, 1920, 0x3fffff);
	check(d0_strip(win, 1920, 200, 1920 * 4, 1, &top) == 0x3fffff,
	    "every bit one, at the row kept");
	strip(win, 1920 * 4, 0, 30, 1920, 0);
	check(d0_strip(win, 1920, 200, 1920 * 4, 1, &top) == 0,
	    "every bit zero");
	fill(win, 1920 * 4, 0, 0, 1920, 200, OTHER);
	top = -1;
	check(d0_strip(win, 1920, 200, 1920 * 4, 1, &top) == -1 && top == -1,
	    "no strip: -1, no row");
	strip(win, 1920 * 4, 0, 0, 1920, 5);
	fill(win, 1920 * 4, 1920 * 7 / 24 + 30, 0, 20, STRIP_H, 0x808080);
	check(d0_strip(win, 1920, 200, 1920 * 4, 1, &top) == -1,
	    "a cell neither white nor black: -1");
	free(win);

	/* A tile on the right, cells of a width that is not whole. */
	win = frame(3840, 100, 3840 * 4 + 256);
	strip(win, 3840 * 4 + 256, 1913, 0, 1927, 0x12345);
	top = -1;
	check(d0_strip(win, 3840, 100, 3840 * 4 + 256, 1, &top) == 0x12345,
	    "a tile at x 1913, 1927 wide, a stride past the row");
	free(win);

	/* Cells too narrow, or a strip cut off by the frame's edge. */
	win = frame(96, 20, 96 * 4);
	strip(win, 96 * 4, 0, 0, 48, 7);
	top = -1;
	check(d0_strip(win, 96, 20, 96 * 4, 1, &top) == -1,
	    "cells 2 pixels wide: no strip");
	free(win);
	win = frame(960, 20, 960 * 4);
	/* The red and blue cells 40 wide at 480: 24 cells need 960. */
	fill(win, 960 * 4, 480, 0, 40, STRIP_H, RED);
	fill(win, 960 * 4, 520, 0, 40, STRIP_H, BLUE);
	fill(win, 960 * 4, 560, 0, 400, STRIP_H, BLACK);
	top = -1;
	check(d0_strip(win, 960, 20, 960 * 4, 1, &top) == -1,
	    "a strip running off the frame's right edge: -1");
	free(win);
}

static void
record(void)
{
	static const struct d0_rec	r[] = {
		{ 10, 10, 2000, 0 },	/* shown */
		{ 10, 10, 2000, 1 },	/* the same frame again */
		{ 11, 12, 3000, 0 },	/* torn */
		{ 12, -1, 3000, 0 },	/* the bottom unread */
		{ 20, 20, 9000, 0 },	/* past the range */
		{ -1, -1, 9000, 0 },	/* the top unread */
	};
	struct d0_sum	s;
	size_t		i;

	printf("\n-- the record --\n");
	d0_rec_reset();
	for (i = 0; i < sizeof(r) / sizeof(r[0]); i++)
		(void)d0_rec_add(&r[i]);
	check(d0_rec_sum(10, 12, 1000, &s) == 0 && s.uploads == 4 &&
	    s.shown == 3, "counters 10 to 12: four uploads, three shown");
	check(s.torn == 1 && s.unread == 1 && s.missed == 1,
	    "one torn, one unread, one period missed");
	check(s.fps > 1.99 && s.fps < 2.01,
	    "fps: (shown - 1) over the span, as the page counts");
	check(s.up_mean > 2.49 && s.up_mean < 2.51 && s.up_p99 > 2.99 &&
	    s.up_p99 < 3.01, "the uploads' mean and p99, in ms");
	check(d0_rec_sum(30, 40, 1000, &s) == 0 && s.uploads == 0 &&
	    s.shown == 0 && s.fps == 0, "a range with nothing: zeros");
	d0_rec_reset();
	check(d0_rec_sum(0, 100, 1000, &s) == 0 && s.uploads == 0,
	    "reset: the record empty");
}

int
main(void)
{
	strips();
	record();
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures != 0);
}
