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
 * test_frame_give -- what a container's scrotwmd keeps of the buffers
 * dom0 gives at minor 7 (bin/scrotwmd/frame_give.c,
 * doc/design-dom0-buffers.md), each buffer a pipe here: a give taken
 * only of the epoch, its size and the modifier picked, res 0, a serial
 * above the last, at most four, its fd closed when refused; a buffer
 * wrapped once at a time, never while dom0 holds it, and again after its
 * wrap goes (a renderer lost and rebuilt); a new epoch closes the old
 * fds, and an old wrap's going touches none of the new; a frame that
 * found no buffer waits only while a give is to come or dom0 holds one.
 */

#include "bin/scrotwmd/frame_give.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int	failures, tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

#define Y_TILED	0x0100000000000002ULL

/* An epoch at 1920x1080 offering LINEAR and Y-tiled. */
static void
epoch(struct fgv *g, uint64_t e)
{
	struct bus_buf_formats	bf;

	memset(&bf, 0, sizeof(bf));
	bf.epoch = e;
	bf.width = 1920;
	bf.height = 1080;
	bf.rdev = 0xe280;
	bf.format = BUS_BUF_XRGB8888;
	bf.n = 2;
	bf.modifier[1] = Y_TILED;
	fgv_epoch(g, &bf);
}

static void
give(struct bus_buf_add *ba, uint64_t e, uint64_t serial)
{
	memset(ba, 0, sizeof(*ba));
	ba->epoch = e;
	ba->serial = serial;
	ba->width = 1920;
	ba->height = 1080;
	ba->format = BUS_BUF_XRGB8888;
	ba->modifier = Y_TILED;
	ba->planes = 1;
	ba->stride[0] = 7680;
}

/* The write end of a new pipe; its read end in *rd, EOF once it closes. */
static int
buffer(int *rd)
{
	int	pv[2];

	if (pipe(pv) != 0)
		return (-1);
	(void)fcntl(pv[0], F_SETFL, O_NONBLOCK);
	*rd = pv[0];
	return (pv[1]);
}

static int
closed(int rd)
{
	char	c;
	int	eof;

	eof = read(rd, &c, 1) == 0;
	(void)close(rd);
	return (eof);
}

static void
take(void)
{
	struct fgv		g;
	struct bus_buf_add	ba;
	int			rd[8], i, ok;

	printf("\n--- a give taken or refused ---\n");
	fgv_init(&g);
	epoch(&g, 3);
	give(&ba, 3, 10);
	check(fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]),
	    "nothing picked: refused, its fd closed");
	g.answered = g.picked = 1;
	g.modifier = Y_TILED;
	check(fgv_take(&g, &ba, -1) != NULL, "no fd: refused");

	ok = 1;
	give(&ba, 2, 10);
	ok &= fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]);
	give(&ba, 3, 10);
	ba.res = 7;
	ok &= fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]);
	give(&ba, 3, 10);
	ba.width = 1280;
	ok &= fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]);
	give(&ba, 3, 10);
	ba.modifier = 0;
	ok &= fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]);
	give(&ba, 3, 10);
	ba.planes = 0;
	ok &= fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]);
	check(ok, "an old epoch, a resource id, another size or modifier, "
	    "no planes: each refused, its fd closed");

	for (i = 0, ok = 1; i < FGV_BUFS; i++) {
		give(&ba, 3, 10 + (uint64_t)i);
		ok &= fgv_take(&g, &ba, buffer(&rd[i])) == NULL;
	}
	check(ok && g.last == 13, "four taken, serials 10 to 13");
	give(&ba, 3, 14);
	check(fgv_take(&g, &ba, buffer(&rd[4])) != NULL && closed(rd[4]),
	    "a fifth refused");

	epoch(&g, 4);
	g.answered = g.picked = 1;
	g.modifier = Y_TILED;
	for (i = 0, ok = 1; i < FGV_BUFS; i++)
		ok &= closed(rd[i]);
	check(ok, "a new epoch: the old fds closed");
	give(&ba, 4, 13);
	check(fgv_take(&g, &ba, buffer(&rd[0])) != NULL && closed(rd[0]),
	    "a serial not above the last, past the epoch: refused");
	give(&ba, 4, 14);
	check(fgv_take(&g, &ba, buffer(&rd[0])) == NULL, "above it: taken");
	epoch(&g, 5);
	(void)closed(rd[0]);
}

static void
wrap(void)
{
	struct fgv		 g;
	struct bus_buf_add	 ba;
	struct fgv_buf		*b[FGV_BUFS], *x;
	int			 rd[FGV_BUFS], i, ok;

	printf("\n--- wrapped, held, wrapped again ---\n");
	fgv_init(&g);
	epoch(&g, 1);
	g.answered = g.picked = 1;
	g.modifier = Y_TILED;
	check(fgv_waiting(&g), "none given yet: a frame waits");
	check(fgv_next(&g, 1920, 1080, Y_TILED) == NULL,
	    "none given: nothing to wrap");
	for (i = 0; i < FGV_BUFS; i++) {
		give(&ba, 1, 1 + (uint64_t)i);
		(void)fgv_take(&g, &ba, buffer(&rd[i]));
	}
	check(!fgv_waiting(&g), "four given, none held: nothing to wait "
	    "for");
	check(fgv_next(&g, 1280, 720, Y_TILED) == NULL &&
	    fgv_next(&g, 1920, 1080, 0) == NULL,
	    "another size or modifier: nothing");
	for (i = 0, ok = 1; i < FGV_BUFS; i++)
		ok &= (b[i] = fgv_next(&g, 1920, 1080, Y_TILED)) != NULL &&
		    b[i]->ba.serial == 1 + (uint64_t)i;
	check(ok && fgv_next(&g, 1920, 1080, Y_TILED) == NULL,
	    "each wrapped once, then none");

	/* Two framed; the renderer is lost: every wrap goes. */
	fgv_framed(&g, 1);
	fgv_framed(&g, 2);
	check(fgv_waiting(&g), "dom0 holds two: a frame waits");
	for (i = 0; i < FGV_BUFS; i++)
		fgv_unwrapped(&g, 1 + (uint64_t)i);
	x = fgv_next(&g, 1920, 1080, Y_TILED);
	ok = x != NULL && x->ba.serial == 3;
	x = fgv_next(&g, 1920, 1080, Y_TILED);
	ok &= x != NULL && x->ba.serial == 4;
	check(ok && fgv_next(&g, 1920, 1080, Y_TILED) == NULL,
	    "rewrapped: the same serials, never one dom0 holds");
	fgv_released(&g, 2);
	x = fgv_next(&g, 1920, 1080, Y_TILED);
	check(x != NULL && x->ba.serial == 2, "released: wrapped again");

	/* A new epoch: an old wrap's going touches nothing new. */
	epoch(&g, 2);
	g.answered = g.picked = 1;
	g.modifier = Y_TILED;
	for (i = 0, ok = 1; i < FGV_BUFS; i++)
		ok &= closed(rd[i]);
	check(ok, "a new epoch: the old fds closed, the wraps' own stay "
	    "theirs");
	give(&ba, 2, 5);
	(void)fgv_take(&g, &ba, buffer(&rd[0]));
	x = fgv_next(&g, 1920, 1080, Y_TILED);
	fgv_unwrapped(&g, 3);
	fgv_framed(&g, 4);
	check(x != NULL && x->wrapped && !x->dom0 &&
	    fgv_next(&g, 1920, 1080, Y_TILED) == NULL,
	    "old serials' wraps and frames: the new buffer untouched");
	epoch(&g, 3);
	(void)closed(rd[0]);
	check(!fgv_waiting(&g), "nothing picked: nothing waits");
}

int
main(void)
{
	printf("=== test_frame_give ===\n");
	take();
	wrap();
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures > 0);
}
