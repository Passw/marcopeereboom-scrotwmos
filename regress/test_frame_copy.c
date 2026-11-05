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
 * test_frame_copy -- copy mode's read that never waits
 * (bin/scrotwmd/frame_copy.c; doc/design-vfio-copyout.md, "Tests")
 * with no GL and no wlroots: the GL glue is a fake that keeps a PBO per
 * slot in memory, writes each band's rows there with the frame's own
 * mark, and says when a fence signals.  The damage as bands; the whole
 * frame when owed; the damage kept across frames not read and cleared by
 * a read; the ring of two in issue order; a sync file and a GL sync
 * object, flushed after it is made; a fence that ends in error, a reset
 * and a map that fails drop every slot and send nothing; the window and
 * the frame held in 64 bits; the bytes counted copied; the copy line at
 * 600; a fence that never signals, said at 1 s and never waited on.
 */

#include "bin/scrotwmd/frame_copy.h"
#include "tally.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define W	64
#define H	48
#define WIN	(64 * 48 * 4)

/* The fake GPU and the fake window. */
static struct {
	uint8_t		pbo[FC_SLOTS][W * H * 4];
	uint8_t		win[2 * WIN];	/* room for two frames */
	uint64_t	room;		/* what target says: 0 is WIN */
	uint8_t		mark;		/* the frame being read */
	int		native;		/* fences are sync files */
	int		signaled[FC_SLOTS];	/* by slot's PBO */
	int		flushed;	/* a flush since the last fence */
	int		need_flush;	/* a fence signals only if flushed */
	int		ready_err;	/* ready says lost */
	int		map_null;
	int		begun;		/* begin without end */
	int		order_bad;	/* a flush not right after a fence */
	int		last;		/* 1 fence, 2 flush, 0 other */
	int		sends;
	uint32_t	sent_w, sent_h;
	uint64_t	sent_off;
	int		releases;
	char		said[8][256];
	int		nsaid;
	uint64_t	now;
	int		fd_next;
	void		*sync_slot[FC_SLOTS];
} g;

static int
f_begin(void *arg, int slot, uint32_t w, uint32_t h)
{
	(void)arg;
	g.begun = 1;
	g.last = 0;
	g.signaled[slot] = 0;
	return (w <= W && h <= H ? 0 : -1);
}

static void
f_read(void *arg, int slot, uint32_t w, const struct fc_band *b)
{
	(void)arg;
	memset(g.pbo[slot] + (size_t)b->y * w * 4, g.mark,
	    (size_t)b->h * w * 4);
	g.last = 0;
}

static int
f_fence(void *arg, int *fd, void **sync)
{
	(void)arg;
	if (g.native) {
		*fd = 100 + g.fd_next++;
		*sync = NULL;
	} else {
		*fd = -1;
		*sync = &g;
	}
	g.flushed = 0;
	g.last = 1;
	return (0);
}

static void
f_flush(void *arg)
{
	(void)arg;
	if (g.last != 1)
		g.order_bad = 1;
	g.flushed = 1;
	g.last = 2;
}

static void
f_end(void *arg)
{
	(void)arg;
	g.begun = 0;
}

/* Which slot s is: its place in the fake's ring. */
static struct frame_copy	fc;

static int
slot_of(const struct fc_slot *s)
{
	return ((int)(s - fc.slot));
}

static int
f_ready(void *arg, const struct fc_slot *s)
{
	(void)arg;
	if (g.ready_err)
		return (-1);
	if (g.need_flush && s->fd < 0 && !g.flushed)
		return (0);
	return (g.signaled[slot_of(s)]);
}

static const void *
f_map(void *arg, int slot, size_t off, size_t len)
{
	(void)arg;
	(void)len;
	if (g.map_null)
		return (NULL);
	return (g.pbo[slot] + off);
}

static void
f_unmap(void *arg, int slot)
{
	(void)arg;
	(void)slot;
}

static void
f_release(void *arg, struct fc_slot *s)
{
	(void)arg;
	(void)s;
	g.releases++;
}

static void *
f_target(void *arg, uint32_t w, uint32_t h, uint64_t *len)
{
	(void)arg;
	*len = g.room != 0 ? g.room : WIN;
	return ((uint64_t)w * h * 4 <= WIN ? g.win : NULL);
}

static void
f_send(void *arg, uint32_t w, uint32_t h, uint64_t off)
{
	(void)arg;
	g.sends++;
	g.sent_w = w;
	g.sent_h = h;
	g.sent_off = off;
}

static void
f_say(void *arg, const char *line)
{
	(void)arg;
	if (g.nsaid < 8)
		(void)snprintf(g.said[g.nsaid++], sizeof(g.said[0]), "%s",
		    line);
}

static uint64_t
f_now(void *arg)
{
	(void)arg;
	return (g.now);
}

static const struct fc_ops	ops = {
	f_begin, f_read, f_fence, f_flush, f_end, f_ready, f_map, f_unmap,
	f_release, f_target, f_send, f_say, f_now
};

static void
reset(int native)
{
	memset(&g, 0, sizeof(g));
	g.native = native;
	g.now = 1000;
	fc_init(&fc, &ops, NULL);
}

/* Rows y0..y1-1 of the window's half all of mark. */
static int
half_rows(int half, uint32_t y0, uint32_t y1, uint8_t mark)
{
	const uint8_t	*f = g.win + (size_t)half * WIN;
	size_t		 i;

	for (i = (size_t)y0 * W * 4; i < (size_t)y1 * W * 4; i++)
		if (f[i] != mark)
			return (0);
	return (1);
}

/* Rows y0..y1-1 of the window, one frame at 0, all of mark. */
static int
rows_are(uint32_t y0, uint32_t y1, uint8_t mark)
{
	return (half_rows(0, y0, y1, mark));
}

static void
test_bands(void)
{
	struct fc_band	b[FC_BANDS];
	struct fc_rect	r[17];
	size_t		n, i;

	reset(1);
	(void)fc_take(&fc, H, b);	/* the first whole read taken */
	r[0] = (struct fc_rect){ 3, 5, 10, 4 };
	fc_damage(&fc, r, 1, 0, H);
	n = fc_take(&fc, H, b);
	tally_check(n == 1 && b[0].y == 5 && b[0].h == 4,
	    "bands: one rect, its rows full width");
	r[0] = (struct fc_rect){ 0, 5, 1, 4 };
	r[1] = (struct fc_rect){ 0, 9, 1, 2 };
	fc_damage(&fc, r, 2, 0, H);
	n = fc_take(&fc, H, b);
	tally_check(n == 1 && b[0].y == 5 && b[0].h == 6,
	    "bands: two that touch merge");
	r[0] = (struct fc_rect){ 0, 5, 1, 10 };
	r[1] = (struct fc_rect){ 0, 8, 1, 3 };
	r[2] = (struct fc_rect){ 0, 20, 1, 2 };
	fc_damage(&fc, r, 3, 0, H);
	n = fc_take(&fc, H, b);
	tally_check(n == 2 && b[0].y == 5 && b[0].h == 10 && b[1].y == 20 &&
	    b[1].h == 2, "bands: overlapping merge, apart kept apart, in "
	    "order");
	for (i = 0; i < 17; i++)
		r[i] = (struct fc_rect){ 0, (int32_t)(i * 2), 1, 1 };
	fc_damage(&fc, r, 17, 0, H);
	n = fc_take(&fc, H, b);
	tally_check(n == 1 && b[0].y == 0 && b[0].h == 33,
	    "bands: 17 rects apart become one band, their extents");
	r[0] = (struct fc_rect){ 0, 0, 1, 1 };
	r[1] = (struct fc_rect){ 0, H - 1, 1, 5 };
	r[2] = (struct fc_rect){ 0, -3, 1, 2 };
	fc_damage(&fc, r, 3, 0, H);
	n = fc_take(&fc, H, b);
	tally_check(n == 2 && b[0].y == 0 && b[0].h == 1 && b[1].y == H - 1 &&
	    b[1].h == 1, "bands: the first row and the last row, clipped to "
	    "the frame");
	fc_damage(&fc, r, 0, 0, H);
	n = fc_take(&fc, H, b);
	tally_check(n == 1 && b[0].y == 0 && b[0].h == H,
	    "bands: a state with no damage reads whole");
	n = fc_take(&fc, H, b);
	tally_check(n == 0, "bands: taken, the damage cleared");
}

/* One frame: damage of rows y0..y1-1 marked m, then its read issued. */
static int
frame(uint8_t m, int32_t y0, int32_t y1)
{
	struct fc_rect	r = { 0, y0, W, y1 - y0 };

	fc_damage(&fc, &r, 1, 0, H);
	g.mark = m;
	return (fc_issue(&fc, W, H, g.now, WIN));
}

static void
test_whole_and_kept(void)
{
	struct fc_band	b[FC_BANDS];

	reset(1);
	tally_check(frame(1, 4, 6) == 0 && fc.slot[0].nb == 1 &&
	    fc.slot[0].b[0].h == H, "whole: the first frame is read whole");
	g.signaled[0] = 1;
	tally_check(fc_poll(&fc) == 1 && g.sends == 1 && rows_are(0, H, 1),
	    "whole: copied, FRAME_DAMAGE sent after the copy");
	tally_check(frame(2, 4, 6) == 0 && fc.slot[1].nb == 1 &&
	    fc.slot[1].b[0].y == 4 && fc.slot[1].b[0].h == 2,
	    "kept: the next reads its bands alone");
	g.signaled[1] = 1;
	tally_check(fc_poll(&fc) == 1 && rows_are(0, 4, 1) && rows_are(4, 6,
	    2) &&
	    rows_are(6, H, 1), "kept: only the bands' rows copied");

	/* A new size, OUTPUT_SIZE and a loss drop the slots, read whole. */
	g.mark = 3;
	(void)frame(3, 0, 1);
	fc_drop(&fc);
	tally_check(fc.n == 0 && fc_take(&fc, H, b) == 1 && b[0].h == H,
	    "whole: OUTPUT_SIZE or a loss drops every slot, reads whole");
	fc_whole(&fc);
	tally_check(fc_take(&fc, H, b) == 1 && b[0].h == H,
	    "whole: a BUF_FORMATS reads whole");
	tally_check(frame(3, 0, 1) == 0 && fc_issue(&fc, W / 2, H, 0,
	    WIN) == 0 &&
	    fc.n == 1 && fc.slot[fc.head].b[0].h == H,
	    "whole: a new size drops the slots out and reads whole");

	/* Damage kept across a frame not read, cleared by a read. */
	reset(1);
	(void)frame(1, 0, H);
	(void)frame(2, 0, 1);
	tally_check(frame(3, 10, 12) == 1 && fc.st.not_read == 1,
	    "two slots: the third frame not read");
	g.signaled[0] = g.signaled[1] = 1;
	tally_check(fc_poll(&fc) == 2 && g.sends == 2,
	    "two slots: both copied in one turn, in issue order");
	tally_check(frame(4, 20, 21) == 0 && fc.slot[fc.head].nb == 2 &&
	    fc.slot[fc.head].b[0].y == 10 && fc.slot[fc.head].b[1].y == 20,
	    "kept: the frame not read is in the next read");
	g.signaled[fc.head] = 1;
	(void)fc_poll(&fc);
	/* A frame built with no mapped window, or not committed: no issue. */
	fc_damage(&fc, &(struct fc_rect){ 0, 30, W, 2 }, 1, 0, H);
	tally_check(frame(5, 40, 41) == 0 && fc.slot[fc.head].nb == 2 &&
	    fc.slot[fc.head].b[0].y == 30, "kept: a frame not issued (no "
	    "window, a failed commit) adds its damage to the next read");
	g.signaled[fc.head] = 1;
	(void)fc_poll(&fc);
	tally_check(fc_issue(&fc, 4096, 4096, 0, WIN) == 1 &&
	    fc_issue(&fc, 0x40000000U, 0x40000000U, 0, WIN) == 1,
	    "window: a frame larger than the window not read, in 64 bits");
	(void)frame(6, 2, 3);
	tally_check(fc.slot[fc.head].nb == 1 && fc.slot[fc.head].b[0].y == 2,
	    "window: its damage kept for the next frame that fits");
}

static void
test_fences(void)
{
	reset(0);
	g.need_flush = 1;
	(void)frame(1, 0, H);
	tally_check(fc_watch_fd(&fc) == -1 && fc_wants_timer(&fc) &&
	    !g.order_bad && g.flushed && !g.begun,
	    "gl sync: flushed right after its fence, the state put back, the "
	    "2 ms timer wanted");
	g.signaled[0] = 1;
	tally_check(fc_poll(&fc) == 1 && g.sends == 1,
	    "gl sync: a fence that signals only once flushed: copied");
	tally_check(!fc_wants_timer(&fc),
	    "gl sync: none out, no timer: an idle "
	    "session's last frame copied by the timer alone");

	reset(1);
	(void)frame(1, 0, H);
	tally_check(fc_watch_fd(&fc) == 100 && !fc_wants_timer(&fc) &&
	    !g.flushed,
	    "sync file: watched, no flush, no timer");
	tally_check(fc_poll(&fc) == 0 && g.sends == 0,
	    "sync file: not signaled, nothing copied, nothing waited on");

	/* An error, a reset, a map that fails: all dropped, nothing sent. */
	reset(1);
	(void)frame(1, 0, H);
	(void)frame(2, 0, 1);
	g.signaled[0] = g.signaled[1] = 1;
	g.ready_err = 1;
	tally_check(fc_poll(&fc) == 0 && g.sends == 0 && fc.n == 0 &&
	    g.releases == 2 && fc.whole, "lost: a fence ended in error or a "
	    "reset: every slot dropped, no FRAME_DAMAGE, the next read whole");
	reset(1);
	(void)frame(1, 0, H);
	g.signaled[0] = 1;
	g.map_null = 1;
	tally_check(fc_poll(&fc) == 0 && g.sends == 0 && fc.n == 0 && fc.whole,
	    "lost: a map that fails: dropped, nothing sent, read whole");

	/* A fence that never signals: no wait, later frames not read. */
	reset(1);
	(void)frame(1, 0, H);
	(void)frame(2, 0, 1);
	tally_check(frame(3, 0, 1) == 1 && frame(4, 0, 1) == 1 &&
	    fc.st.not_read == 2, "late: every later frame not read");
	g.now += FC_LATE_US - 1;
	(void)fc_poll(&fc);
	tally_check(g.nsaid == 0, "late: nothing said before 1 s");
	g.now += 1;
	(void)fc_poll(&fc);
	(void)fc_poll(&fc);
	tally_check(g.nsaid == 1 && strcmp(g.said[0],
	    "copy-out: a read 1 s late") == 0, "late: said once at 1 s");
}

/* One frame read and copied at once: its rows y0..y1-1 marked m. */
static int
shown(uint8_t m, int32_t y0, int32_t y1)
{
	if (frame(m, y0, y1) != 0)
		return (0);
	g.signaled[fc.head] = 1;
	return (fc_poll(&fc) == 1);
}

/*
 * Room for two frames (doc/design-vfio-copyout.md, decision 16): they
 * alternate, so the frame last sent is never written; each copy brings
 * first the rows the other half changed since, then its own.
 */
static void
test_halves(void)
{
	uint64_t	b0;

	reset(1);
	g.room = 2 * WIN;
	tally_check(shown(1, 0, H) && g.sent_off == 0 &&
	    half_rows(0, 0, H, 1), "halves: the first frame whole at 0");
	b0 = fc.st.bytes;
	tally_check(shown(2, 5, 7) && g.sent_off == WIN &&
	    half_rows(1, 0, 5, 1) && half_rows(1, 5, 7, 2) &&
	    half_rows(1, 7, H, 1) && half_rows(0, 0, H, 1) &&
	    fc.st.bytes - b0 == (uint64_t)H * W * 4, "halves: the second "
	    "at one frame on, the rows it did not change from the first, its "
	    "own from the read; the first untouched");
	b0 = fc.st.bytes;
	tally_check(shown(3, 20, 21) && g.sent_off == 0 &&
	    half_rows(0, 5, 7, 2) && half_rows(0, 20, 21, 3) &&
	    half_rows(0, 0, 5, 1) && half_rows(1, 20, 21, 1) &&
	    fc.st.bytes - b0 == (uint64_t)3 * W * 4, "halves: the third "
	    "at 0 again, the second's rows brought over, then its own: "
	    "three rows copied");
	b0 = fc.st.bytes;
	g.mark = 4;
	fc_whole(&fc);
	tally_check(fc_issue(&fc, W, H, g.now, WIN) == 0 &&
	    (g.signaled[fc.head] = 1, fc_poll(&fc) == 1) &&
	    g.sent_off == WIN && half_rows(1, 0, H, 4) &&
	    fc.st.bytes - b0 == (uint64_t)H * W * 4, "halves: a whole frame "
	    "brings nothing over: its own rows alone");
	fc_drop(&fc);
	tally_check(shown(5, 0, 1) && g.sent_off == 0 && half_rows(0, 0, H, 5),
	    "halves: after a drop, whole again at 0");
	g.room = WIN;
	tally_check(shown(6, 0, 1) && g.sent_off == 0 && shown(7, 2, 3) &&
	    g.sent_off == 0, "halves: room for one frame: every frame at 0");
}

static void
test_bytes_and_line(void)
{
	int	i, ok = 1;

	reset(1);
	(void)frame(1, 0, H);
	g.signaled[0] = 1;
	(void)fc_poll(&fc);
	fc_damage(&fc, &(struct fc_rect){ 0, 2, W, 1 }, 1, 0, H);
	(void)frame(2, 40, 41);
	g.signaled[fc.head] = 1;
	(void)fc_poll(&fc);
	tally_check(fc.st.bytes == (uint64_t)(H + 2) * W * 4,
	    "bytes: the rows copied counted, not the 38 rows between mapped");
	reset(1);
	for (i = 0; i < 600; i++) {
		if (frame((uint8_t)i, 0, 1) != 0)
			ok = 0;
		g.signaled[fc.head] = 1;
		g.now += 16000;
		if (fc_poll(&fc) != 1)
			ok = 0;
		if (i < 599 && g.nsaid != 0)
			ok = 0;
	}
	tally_check(ok && g.nsaid == 1 && strncmp(g.said[0],
	    "copy-out: 600 frames,"
	    " issue p99 ", 32) == 0 && strstr(g.said[0], ", fence native") !=
	    NULL && fc.st.ncopy == 0, "line: once at 600 copies, the "
	    "samples started again");
	fprintf(stderr, "    %s\n", g.said[0]);
}

int
main(void)
{
	tally_plan(38);
	fprintf(stderr, "=== frame_copy ===\n");
	test_bands();
	test_whole_and_kept();
	test_fences();
	test_halves();
	test_bytes_and_line();
	return (tally_done());
}
