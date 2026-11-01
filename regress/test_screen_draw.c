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
 * test_screen_draw -- the screen's scene executor (decision 4,
 * bin/scrotwmd/screen_draw.c) on wlroots' pixman renderer, sources in
 * shared memory: a SCENE of known sources and rectangles gives the
 * expected pixels, with each transform, opacity, filter mode and the
 * opaque flag; a source's new pixels are drawn at its damage; each
 * buffer is drawn only where it changed since it was last drawn (its
 * age); a SCENE that names an id not held, a box outside its source, or
 * items missing or out of order is refused whole, the last good frame
 * drawn again; the sources' bounds: a memfd that can write, a window
 * past its memfd, an id held, more than SCR_SRC_MAX.
 */

#include "bin/scrotwmd/screen_draw.h"
#include "tally.h"

#include <sys/mman.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include <wlr/util/transform.h>

#define XRGB	0x34325258
#define ARGB	0x34325241


/* A frame buffer in memory, XRGB8888, the renderer's to write. */
struct tbuf {
	struct wlr_buffer	 base;
	uint32_t		*px;
};

static void
tbuf_destroy(struct wlr_buffer *wb)
{
	struct tbuf	*b = wl_container_of(wb, b, base);

	wlr_buffer_finish(wb);
	free(b->px);
	free(b);
}

static bool
tbuf_begin(struct wlr_buffer *wb, uint32_t flags, void **data,
    uint32_t *format, size_t *stride)
{
	struct tbuf	*b = wl_container_of(wb, b, base);

	(void)flags;
	*data = b->px;
	*format = XRGB;
	*stride = (size_t)wb->width * 4;
	return (true);
}

static void
tbuf_end(struct wlr_buffer *wb)
{
	(void)wb;
}

static const struct wlr_buffer_impl tbuf_impl = {
	.destroy = tbuf_destroy,
	.begin_data_ptr_access = tbuf_begin,
	.end_data_ptr_access = tbuf_end,
};

static struct tbuf *
tbuf_new(int w, int h)
{
	struct tbuf	*b;

	if ((b = calloc(1, sizeof(*b))) == NULL ||
	    (b->px = calloc((size_t)w * (size_t)h, 4)) == NULL)
		abort();
	wlr_buffer_init(&b->base, &tbuf_impl, w, h);
	return (b);
}

static uint32_t
px(const struct tbuf *b, int x, int y)
{
	return (b->px[y * b->base.width + x] & 0xffffff);
}

/*
 * A shared-memory source of w by h, its pixels p, its window at off in
 * its memfd: SRC_ADD with the memfd opened again read-only.  The memfd
 * mapped for writing in *map, the test's to change; NULL, not kept.
 */
static const char *
src_add(struct scr *s, uint64_t id, int w, int h, uint64_t fmt,
    const uint32_t *p, uint64_t off, uint32_t **map)
{
	struct bus_src_add	 sa;
	char			 path[64];
	size_t			 len = (size_t)off + (size_t)w * (size_t)h * 4;
	uint32_t		*m;
	int			 fd, ro;

	if ((fd = memfd_create("src", MFD_CLOEXEC)) < 0 ||
	    ftruncate(fd, (off_t)len) != 0)
		abort();
	m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		abort();
	memcpy((char *)m + off, p, (size_t)w * (size_t)h * 4);
	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	if ((ro = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		abort();
	(void)close(fd);
	memset(&sa, 0, sizeof(sa));
	sa.id = id;
	sa.kind = BUS_SRC_SHM;
	sa.width = (uint64_t)w;
	sa.height = (uint64_t)h;
	sa.format = fmt;
	sa.planes = 1;
	sa.offset[0] = off;
	sa.stride[0] = (uint64_t)w * 4;
	if (map != NULL)
		*map = (uint32_t *)((char *)m + off);
	return (scr_src_add(s, &sa, ro));
}

static struct bus_scene_item
item_src(uint64_t id, int sw, int sh, int x, int y, int w, int h)
{
	struct bus_scene_item	it;

	memset(&it, 0, sizeof(it));
	it.kind = BUS_ITEM_SRC;
	it.id = id;
	it.sw = (uint64_t)sw;
	it.sh = (uint64_t)sh;
	it.x = (uint64_t)x;
	it.y = (uint64_t)y;
	it.w = (uint64_t)w;
	it.h = (uint64_t)h;
	it.alpha = 65535;
	it.filter = 1;
	return (it);
}

static struct bus_scene_item
item_rect(int x, int y, int w, int h, uint64_t color)
{
	struct bus_scene_item	it;

	memset(&it, 0, sizeof(it));
	it.kind = BUS_ITEM_RECT;
	it.x = (uint64_t)x;
	it.y = (uint64_t)y;
	it.w = (uint64_t)w;
	it.h = (uint64_t)h;
	it.alpha = 65535;
	it.color = color;
	return (it);
}

/* Opaque, red highest, 16 bits each. */
#define RED	0xffff00000000ffffULL
#define GREEN	0x0000ffff0000ffffULL
#define BLUE	0x00000000ffffffffULL

/*
 * A frame of n items, sent as SCENE_ITEMS of BUS_SCENE_CHUNK each, then
 * its SCENE with nd damage boxes (0: whole).
 */
static const char *
scene(struct scr *s, struct scr_frame *f, uint64_t seq,
    const struct bus_scene_item *it, uint64_t n, const struct wlr_box *d,
    uint64_t nd)
{
	struct bus_scene_items	si;
	struct bus_scene	sc;
	const char		*why;
	uint64_t		i, k;

	for (i = 0; i < n; i += k) {
		k = n - i < BUS_SCENE_CHUNK ? n - i : BUS_SCENE_CHUNK;
		memset(&si, 0, sizeof(si));
		si.output = 1;
		si.seq = seq;
		si.first = i;
		si.n = k;
		memcpy(si.item, &it[i], k * sizeof(it[0]));
		if ((why = scr_items(f, &si)) != NULL)
			return (why);
	}
	memset(&sc, 0, sizeof(sc));
	sc.output = 1;
	sc.seq = seq;
	sc.items = n;
	sc.n = nd;
	for (i = 0; i < nd; i++) {
		sc.damage[i].x = (uint64_t)d[i].x;
		sc.damage[i].y = (uint64_t)d[i].y;
		sc.damage[i].w = (uint64_t)d[i].width;
		sc.damage[i].h = (uint64_t)d[i].height;
	}
	return (scr_scene(s, f, &sc));
}

static const char *
draw(struct scr *s, struct scr_frame *f, struct tbuf *b)
{
	pixman_region32_t	 chg;
	const char		*why;

	pixman_region32_init(&chg);
	why = scr_draw(s, f, &b->base, &chg);
	pixman_region32_fini(&chg);
	return (why);
}

/* Two rectangles over black, the second over the first. */
static void
test_rects(struct scr *s)
{
	struct scr_frame	 f;
	struct tbuf		*b = tbuf_new(8, 8);
	struct bus_scene_item	 it[2];

	printf("rectangles\n");
	scr_frame_init(&f, 8, 8);
	it[0] = item_rect(0, 0, 4, 4, RED);
	it[1] = item_rect(2, 2, 4, 4, GREEN);
	tally_check(scene(s, &f, 1, it, 2, NULL, 0) == NULL, "a SCENE of two "
	    "rectangles taken");
	tally_check(draw(s, &f, b) == NULL, "drawn");
	tally_check(px(b, 0, 0) == 0xff0000 && px(b, 3, 1) == 0xff0000,
	    "the first rectangle red");
	tally_check(px(b, 2, 2) == 0x00ff00 && px(b, 5, 5) == 0x00ff00,
	    "the second over it, green");
	tally_check(px(b, 7, 7) == 0 && px(b, 6, 0) == 0,
	    "black where none is");
	wlr_buffer_drop(&b->base);
	scr_frame_fini(&f);
}

/*
 * Each transform: a source of four colors drawn 1:1 into a 2x2 box,
 * each pixel where wlroots' box transform of the inverse transform puts
 * it, as wlroots' scene draws a buffer.
 */
static void
test_transforms(struct scr *s)
{
	static const uint32_t	 p[4] = { 0xff0000, 0x00ff00, 0x0000ff,
				    0xffffff };
	struct scr_frame	 f;
	struct tbuf		*b = tbuf_new(2, 2);
	struct bus_scene_item	 it;
	struct wlr_box		 in, out;
	char			 what[64];
	int			 t, u, ok;

	printf("transforms\n");
	tally_check(src_add(s, 10, 2, 2, XRGB, p, 0, NULL) == NULL,
	    "a source of four colors held");
	scr_frame_init(&f, 2, 2);
	for (t = 0; t < 8; t++) {
		it = item_src(10, 2, 2, 0, 0, 2, 2);
		it.transform = (uint64_t)t;
		ok = scene(s, &f, (uint64_t)t + 1, &it, 1, NULL, 0) == NULL &&
		    draw(s, &f, b) == NULL;
		for (u = 0; ok && u < 4; u++) {
			in.x = u % 2;
			in.y = u / 2;
			in.width = in.height = 1;
			wlr_box_transform(&out, &in,
			    wlr_output_transform_invert(
			    (enum wl_output_transform)t), 2, 2);
			ok = px(b, out.x, out.y) == p[u];
		}
		(void)snprintf(what, sizeof(what), "transform %d: each pixel "
		    "where its inverse puts it", t);
		tally_check(ok, "%s", what);
	}
	scr_frame_fini(&f);
	wlr_buffer_drop(&b->base);
}

/*
 * What a shared-memory source uploads, each transform: an 8x4 source
 * drawn twice its size; a frame's damage over where one source pixel
 * was drawn takes back that pixel and its neighbours alone.
 */
static void
test_item_damage(void)
{
	struct bus_scene_item	 it;
	pixman_region32_t	 chg, d;
	pixman_box32_t		*e;
	struct wlr_box		 in, out;
	char			 what[64];
	int			 t, w, h;

	printf("a source's damage, each transform\n");
	pixman_region32_init(&chg);
	pixman_region32_init(&d);
	for (t = 0; t < 8; t++) {
		w = t & WL_OUTPUT_TRANSFORM_90 ? 8 : 16;
		h = t & WL_OUTPUT_TRANSFORM_90 ? 16 : 8;
		it = item_src(1, 8, 4, 3, 5, w, h);
		it.transform = (uint64_t)t;
		in.x = 5;
		in.y = 1;
		in.width = in.height = 1;
		wlr_box_transform(&out, &in, wlr_output_transform_invert(
		    (enum wl_output_transform)t), 8, 4);
		pixman_region32_clear(&chg);
		pixman_region32_union_rect(&chg, &chg, 3 + out.x * 2,
		    5 + out.y * 2, 2, 2);
		scr_item_damage(&it, &chg, &d);
		e = pixman_region32_extents(&d);
		(void)snprintf(what, sizeof(what), "transform %d: source "
		    "pixel (5, 1) and its neighbours alone", t);
		tally_check(pixman_region32_contains_point(&d, 5, 1, NULL) &&
		    e->x1 >= 4 && e->x2 <= 7 && e->y1 >= 0 && e->y2 <= 3, "%s", what);
	}
	pixman_region32_clear(&chg);
	pixman_region32_union_rect(&chg, &chg, 0, 0, 2, 2);
	it = item_src(1, 8, 4, 3, 5, 16, 8);
	scr_item_damage(&it, &chg, &d);
	tally_check(!pixman_region32_not_empty(&d), "damage outside the item: "
	    "nothing");
	pixman_region32_fini(&chg);
	pixman_region32_fini(&d);
}

/*
 * The opacity, the filter, the opaque flag, and a source box: half a
 * white source over black is grey; two pixels scaled to four, nearest,
 * repeat each; a half-transparent pixel over red blends, and with the
 * opaque flag replaces it; the right half of a source alone.
 */
static void
test_modes(struct scr *s)
{
	static const uint32_t	 white[1] = { 0xffffff };
	static const uint32_t	 two[2] = { 0xff0000, 0x0000ff };
	static const uint32_t	 half[1] = { 0x80404040 };
	struct scr_frame	 f;
	struct tbuf		*b = tbuf_new(4, 1);
	struct bus_scene_item	 it[2];
	uint32_t		 g;

	printf("opacity, filter, opaque, source box\n");
	scr_frame_init(&f, 4, 1);
	tally_check(src_add(s, 20, 1, 1, XRGB, white, 0, NULL) == NULL &&
	    src_add(s, 21, 2, 1, XRGB, two, 0, NULL) == NULL &&
	    src_add(s, 22, 1, 1, ARGB, half, 0, NULL) == NULL,
	    "three sources held");
	it[0] = item_src(20, 1, 1, 0, 0, 4, 1);
	it[0].alpha = 32768;
	tally_check(scene(s, &f, 1, it, 1, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL, "white at half opacity drawn");
	g = px(b, 1, 0);
	tally_check((g & 0xff) >= 0x7e && (g & 0xff) <= 0x81 &&
	    g == ((g & 0xff) * 0x010101), "grey, about half");
	it[0] = item_src(21, 2, 1, 0, 0, 4, 1);
	tally_check(scene(s, &f, 2, it, 1, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL && px(b, 0, 0) == 0xff0000 &&
	    px(b, 1, 0) == 0xff0000 && px(b, 2, 0) == 0x0000ff &&
	    px(b, 3, 0) == 0x0000ff, "nearest: each pixel twice");
	it[0].filter = 0;
	tally_check(scene(s, &f, 3, it, 1, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL && px(b, 1, 0) != 0xff0000 &&
	    px(b, 1, 0) != 0x0000ff, "bilinear: blended between them");
	it[0] = item_rect(0, 0, 4, 1, RED);
	it[1] = item_src(22, 1, 1, 0, 0, 4, 1);
	tally_check(scene(s, &f, 4, it, 2, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL, "half-transparent over red drawn");
	g = px(b, 0, 0);
	tally_check((g >> 16) >= 0xbe && (g >> 16) <= 0xc1 &&
	    (g & 0xffff) == 0x4040, "blended: red under it");
	it[1].opaque = 1;
	tally_check(scene(s, &f, 5, it, 2, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL && px(b, 0, 0) == 0x404040,
	    "opaque: the pixel alone, nothing under it");
	it[0] = item_src(21, 1, 1, 0, 0, 4, 1);
	it[0].sx = 1;
	tally_check(scene(s, &f, 6, it, 1, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL && px(b, 0, 0) == 0x0000ff &&
	    px(b, 3, 0) == 0x0000ff, "the source box: its right half alone");
	scr_frame_fini(&f);
	wlr_buffer_drop(&b->base);
}

/*
 * Buffer age: frame 1 whole into A and B; frame 2, its damage the left
 * column, into A; frame 3, its damage the right column, into B, which
 * missed frame 2: both columns redrawn in B.  A mark in B's middle,
 * where neither changed, stays.  A source's new pixels come at its
 * damage alone.
 */
static void
test_age(struct scr *s)
{
	uint32_t		 p[16];
	struct scr_frame	 f;
	struct tbuf		*a = tbuf_new(4, 4), *b = tbuf_new(4, 4);
	struct bus_scene_item	 it[3];
	struct wlr_box		 d;
	uint32_t		*m;
	int			 i;

	printf("damage by buffer age\n");
	for (i = 0; i < 16; i++)
		p[i] = 0x101010;
	tally_check(src_add(s, 30, 4, 4, XRGB, p, 4096, &m) == NULL,
	    "a source in a window of its memfd held");
	scr_frame_init(&f, 4, 4);
	it[0] = item_src(30, 4, 4, 0, 0, 4, 4);
	tally_check(scene(s, &f, 1, it, 1, NULL, 0) == NULL &&
	    draw(s, &f, a) == NULL && draw(s, &f, b) == NULL,
	    "frame 1 whole into A and B");
	tally_check(px(a, 1, 1) == 0x101010 && px(b, 1, 1) == 0x101010,
	    "the source's pixels in both");
	b->px[1 * 4 + 1] = 0xabcdef;
	b->px[2 * 4 + 2] = 0xabcdef;
	it[1] = item_rect(0, 0, 1, 4, RED);
	d.x = 0;
	d.y = 0;
	d.width = 1;
	d.height = 4;
	tally_check(scene(s, &f, 2, it, 2, &d, 1) == NULL &&
	    draw(s, &f, a) == NULL && px(a, 0, 0) == 0xff0000,
	    "frame 2 into A: its left column red");
	it[2] = item_rect(3, 0, 1, 4, GREEN);
	d.x = 3;
	tally_check(scene(s, &f, 3, it, 3, &d, 1) == NULL &&
	    draw(s, &f, b) == NULL, "frame 3 into B");
	tally_check(px(b, 0, 2) == 0xff0000 && px(b, 3, 2) == 0x00ff00,
	    "B: frame 2's damage and frame 3's both drawn");
	tally_check(px(b, 1, 1) == 0xabcdef && px(b, 2, 2) == 0xabcdef,
	    "B: where neither changed, not drawn");
	m[1 * 4 + 1] = 0x202020;
	m[1 * 4 + 2] = 0x303030;
	d.x = 1;
	d.y = 1;
	d.width = 1;
	d.height = 1;
	tally_check(scene(s, &f, 4, it, 3, &d, 1) == NULL &&
	    draw(s, &f, a) == NULL && px(a, 1, 1) == 0x202020,
	    "the source's new pixel drawn at its damage");
	scr_frame_fini(&f);
	wlr_buffer_drop(&a->base);
	wlr_buffer_drop(&b->base);
}

/*
 * Refusals: each SCENE below is refused whole, and the last good one is
 * drawn again; the next one taken is drawn whole.
 */
static void
test_refused(struct scr *s)
{
	struct bus_scene_items	 si;
	struct bus_scene	 sc;
	struct scr_frame	 f;
	struct tbuf		*b = tbuf_new(4, 4);
	struct bus_scene_item	 it[BUS_SCENE_CHUNK + 1];
	struct bus_src_drop	 sd;
	struct wlr_box		 d;
	int			 i;

	printf("refused SCENEs\n");
	scr_frame_init(&f, 4, 4);
	it[0] = item_rect(0, 0, 4, 4, RED);
	tally_check(scene(s, &f, 1, it, 1, NULL, 0) == NULL &&
	    draw(s, &f, b) == NULL && px(b, 1, 1) == 0xff0000,
	    "a good frame: red");
	it[0] = item_src(99, 1, 1, 0, 0, 4, 4);
	tally_check(scene(s, &f, 2, it, 1, NULL, 0) != NULL, "an id not held: "
	    "refused");
	it[0] = item_src(10, 3, 1, 0, 0, 4, 4);
	tally_check(scene(s, &f, 3, it, 1, NULL, 0) != NULL,
	    "a box outside its "
	    "source: refused");
	it[0] = item_rect(0, 0, 5, 4, GREEN);
	tally_check(scene(s, &f, 4, it, 1, NULL, 0) != NULL,
	    "a box outside the "
	    "frame: refused");
	tally_check(draw(s, &f, b) == NULL && px(b, 1, 1) == 0xff0000,
	    "the last good frame drawn again");
	for (i = 0; i <= BUS_SCENE_CHUNK; i++)
		it[i] = item_rect(0, 0, 4, 4, GREEN);
	memset(&si, 0, sizeof(si));
	si.output = 1;
	si.seq = 5;
	si.first = BUS_SCENE_CHUNK;
	si.n = 1;
	si.item[0] = it[0];
	tally_check(scr_items(&f, &si) != NULL, "items out of order: refused");
	si.first = 0;
	tally_check(scr_items(&f, &si) != NULL,
	    "the rest of that frame refused");
	memset(&sc, 0, sizeof(sc));
	sc.output = 1;
	sc.seq = 5;
	sc.items = 1;
	tally_check(scr_scene(s, &f, &sc) != NULL, "its SCENE refused");
	si.seq = 6;
	tally_check(scr_items(&f, &si) == NULL,
	    "a new frame's first item taken");
	sc.seq = 6;
	sc.items = 2;
	tally_check(scr_scene(s, &f, &sc) != NULL,
	    "a SCENE with an item missing: "
	    "refused");
	sc.seq = 7;
	sc.items = 0;
	si.seq = 8;
	tally_check(scr_items(&f, &si) == NULL && scr_scene(s, &f, &sc) != NULL,
	    "a SCENE of another frame's number: refused");
	b->px[0] = 0xabcdef;
	it[0] = item_rect(1, 1, 1, 1, BLUE);
	d.x = 1;
	d.y = 1;
	d.width = d.height = 1;
	tally_check(scene(s, &f, 9, it, 1, &d, 1) == NULL &&
	    draw(s, &f, b) == NULL && px(b, 0, 0) == 0 &&
	    px(b, 1, 1) == 0x0000ff, "after a refusal: drawn whole");
	sd.id = 10;
	it[0] = item_src(10, 2, 2, 0, 0, 4, 4);
	tally_check(scene(s, &f, 10, it, 1, NULL, 0) == NULL &&
	    scr_src_drop(s, &sd) == NULL && draw(s, &f, b) != NULL,
	    "a source dropped after its SCENE: that frame not drawn");
	tally_check(scr_src_drop(s, &sd) != NULL, "an id not held: no drop");
	scr_frame_fini(&f);
	wlr_buffer_drop(&b->base);
}

/* The sources' bounds. */
static void
test_sources(struct scr *s)
{
	static const uint32_t	 p[1] = { 0 };
	struct bus_src_add	 sa;
	struct bus_src_drop	 sd;
	int			 fd, i, ok;

	printf("sources\n");
	tally_check(src_add(s, 20, 1, 1, XRGB, p, 0, NULL) != NULL,
	    "an id held: "
	    "refused");
	memset(&sa, 0, sizeof(sa));
	sa.id = 40;
	sa.kind = BUS_SRC_SHM;
	sa.width = sa.height = 1;
	sa.format = XRGB;
	sa.planes = 1;
	sa.stride[0] = 4;
	if ((fd = memfd_create("rw", MFD_CLOEXEC)) < 0 || ftruncate(fd, 4))
		abort();
	tally_check(scr_src_add(s, &sa, fd) != NULL, "a memfd that can write: "
	    "refused");
	if ((fd = memfd_create("short", MFD_CLOEXEC)) < 0 ||
	    ftruncate(fd, 4) != 0)
		abort();
	{
		char	path[64];
		int	ro;

		(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		ro = open(path, O_RDONLY | O_CLOEXEC);
		(void)close(fd);
		sa.offset[0] = 1;
		tally_check(scr_src_add(s, &sa, ro) != NULL,
		    "a window past its "
		    "memfd: refused");
	}
	tally_check(scr_src_add(s, &sa, -1) != NULL, "no descriptor: refused");
	/* Sources 20, 21, 22, 30 are held. */
	for (i = 0, ok = 1; i < SCR_SRC_MAX - 4; i++)
		ok &= src_add(s, 100 + (uint64_t)i, 1, 1, XRGB, p, 0, NULL) ==
		    NULL;
	tally_check(ok, "sources up to SCR_SRC_MAX held");
	tally_check(src_add(s, 1000, 1, 1, XRGB, p, 0, NULL) != NULL,
	    "one more: "
	    "refused");
	sd.id = 100;
	tally_check(scr_src_drop(s, &sd) == NULL &&
	    src_add(s, 1000, 1, 1, XRGB, p, 0, NULL) == NULL,
	    "one dropped, one more held");
}

int
main(void)
{
	struct wlr_renderer	*r;
	struct scr		*s;

	tally_unplanned();
	wlr_log_init(WLR_SILENT, NULL);
	if ((r = wlr_pixman_renderer_create()) == NULL ||
	    (s = calloc(1, sizeof(*s))) == NULL) {
		printf("no pixman renderer\n");
		return (1);
	}
	scr_init(s, r);
	test_rects(s);
	test_transforms(s);
	test_item_damage();
	test_modes(s);
	test_age(s);
	test_refused(s);
	test_sources(s);
	scr_fini(s);
	wlr_renderer_destroy(r);
	free(s);
	return (tally_done());
}
