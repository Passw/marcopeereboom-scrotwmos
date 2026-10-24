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
 * test_wl_scene -- the desktop tree walked into SCENE (bin/swm-wl/
 * wl_scene.c, doc/design-gfx-all-vm.md, decision 4).  The witness is
 * wlroots itself: a tree drawn by its own scene on a headless output, on
 * the pixman renderer, and the same tree's items drawn by the screen's
 * executor (bin/scrotwmd/screen_draw.c) give the same pixels, for an
 * output placed in the layout, scaled, turned and flipped, and for
 * buffers cropped, scaled, turned and clipped at the output's edge.
 * Then the items themselves: an item under an opaque one left out; more
 * than the frame holds said; and the damage: none for the same frame, a
 * moved rectangle's two boxes, a source's own damage in the frame, the
 * whole for the first frame, the extents for more than SCENE carries.
 */


#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#include "bin/scrotwmd/screen_draw.h"
#include "bin/swm-wl/wl_scene.h"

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

/* A buffer in memory, its pixels the test's, XRGB or ARGB. */
struct tbuf {
	struct wlr_buffer	 base;
	uint32_t		*px;
	uint32_t		 format;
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
	*format = b->format;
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
tbuf_new(int w, int h, uint32_t format)
{
	struct tbuf	*b;

	if ((b = calloc(1, sizeof(*b))) == NULL ||
	    (b->px = calloc((size_t)w * (size_t)h, 4)) == NULL)
		abort();
	b->format = format;
	wlr_buffer_init(&b->base, &tbuf_impl, w, h);
	return (b);
}

/* Four quadrants of four colors, a line at each edge: every turn shows. */
static struct tbuf *
pattern(int w, int h)
{
	struct tbuf	*b = tbuf_new(w, h, DRM_FORMAT_XRGB8888);
	int		 x, y;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			b->px[y * w + x] = x == 0 ? 0xffffffff :
			    y == 0 ? 0xff808080 :
			    x < w / 2 ? (y < h / 2 ? 0xffff0000 : 0xff00ff00) :
			    (y < h / 2 ? 0xff0000ff : 0xffffff00);
	return (b);
}

/*
 * The test's sources: each buffer node is given an id at its first
 * frame, and the screen, if any, a shared-memory source of the
 * buffer's pixels.
 */
struct srcs {
	struct scr		*scr;
	struct wlr_buffer	*buf[64];
	int			 n;
	struct wlr_buffer	*damaged;	/* its damage said once */
	pixman_box32_t		 dmg;
};

static uint32_t
src_of(struct wlr_scene_buffer *sb, pixman_region32_t *damage, void *arg)
{
	struct srcs		*s = arg;
	struct bus_src_add	 sa;
	struct tbuf		*b;
	char			 path[64];
	size_t			 len;
	void			*m;
	int			 fd, ro, i;

	for (i = 0; i < s->n; i++)
		if (s->buf[i] == sb->buffer)
			break;
	if (s->damaged == sb->buffer) {
		pixman_region32_union_rect(damage, damage, s->dmg.x1,
		    s->dmg.y1, (unsigned)(s->dmg.x2 - s->dmg.x1),
		    (unsigned)(s->dmg.y2 - s->dmg.y1));
		s->damaged = NULL;
	}
	if (i < s->n)
		return ((uint32_t)i + 1);
	if (s->n == 64)
		return (0);
	if (s->scr == NULL) {
		s->buf[s->n++] = sb->buffer;
		return ((uint32_t)s->n);
	}
	b = wl_container_of(sb->buffer, b, base);
	len = (size_t)b->base.width * (size_t)b->base.height * 4;
	if ((fd = memfd_create("src", MFD_CLOEXEC)) < 0 ||
	    ftruncate(fd, (off_t)len) != 0 ||
	    (m = mmap(NULL, len, PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED)
		abort();
	memcpy(m, b->px, len);
	(void)munmap(m, len);
	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	if ((ro = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		abort();
	(void)close(fd);
	memset(&sa, 0, sizeof(sa));
	sa.id = (uint64_t)s->n + 1;
	sa.kind = BUS_SRC_SHM;
	sa.width = (uint64_t)b->base.width;
	sa.height = (uint64_t)b->base.height;
	sa.format = b->format == DRM_FORMAT_ARGB8888 ? BUS_BUF_ARGB8888 :
	    BUS_BUF_XRGB8888;
	sa.planes = 1;
	sa.stride[0] = (uint64_t)b->base.width * 4;
	if (scr_src_add(s->scr, &sa, ro) != NULL)
		abort();
	s->buf[s->n++] = sb->buffer;
	return ((uint32_t)s->n);
}

struct rig {
	struct wl_display	*dpy;
	struct wlr_backend	*backend;
	struct wlr_renderer	*r;
	struct wlr_allocator	*alloc;
	struct wlr_output	*out;
	struct wlr_scene	*scene;
	struct wlr_scene_output	*so;
	struct scr		 scr;
	struct srcs		 srcs;
};

static void
rig_output(struct rig *g, struct scene_view *v)
{
	struct wlr_output_state	st;

	wlr_output_state_init(&st);
	wlr_output_state_set_enabled(&st, true);
	wlr_output_state_set_custom_mode(&st, v->width, v->height, 0);
	wlr_output_state_set_scale(&st, v->scale);
	wlr_output_state_set_transform(&st, v->transform);
	if (!wlr_output_commit_state(g->out, &st))
		abort();
	wlr_output_state_finish(&st);
	wlr_scene_output_set_position(g->so, v->lx, v->ly);
}

/*
 * The tree on view, by wlroots' scene and by the screen from its items:
 * the count of pixels that differ by more than tol in any channel.
 */
static int
compare(struct rig *g, struct scene_view *v, int tol, size_t *nitems)
{
	struct wlr_output_state	 st;
	struct bus_scene_item	 it[BUS_SCENE_ITEMS_MAX];
	const void		*wit[BUS_SCENE_ITEMS_MAX];
	struct bus_scene_items	 si;
	struct bus_scene	 sc;
	struct scr_frame	 f;
	struct tbuf		*mine;
	pixman_region32_t	 sd;
	void			*data;
	uint32_t		 fmt, a, b;
	size_t			 stride, n, i, k;
	int			 over, x, y, c, bad = 0;

	rig_output(g, v);
	wlr_output_state_init(&st);
	if (!wlr_scene_output_build_state(g->so, &st, NULL) ||
	    st.buffer == NULL)
		abort();
	pixman_region32_init(&sd);
	n = scene_items(&g->scene->tree, v, src_of, &g->srcs, it, wit,
	    BUS_SCENE_ITEMS_MAX, &over, &sd);
	pixman_region32_fini(&sd);
	*nitems = n;
	scr_frame_init(&f, (uint64_t)v->width, (uint64_t)v->height);
	for (i = 0; i < n; i += k) {
		k = n - i < BUS_SCENE_CHUNK ? n - i : BUS_SCENE_CHUNK;
		memset(&si, 0, sizeof(si));
		si.output = 1;
		si.seq = 1;
		si.first = i;
		si.n = k;
		memcpy(si.item, &it[i], k * sizeof(it[0]));
		if (scr_items(&f, &si) != NULL)
			abort();
	}
	memset(&sc, 0, sizeof(sc));
	sc.output = 1;
	sc.seq = 1;
	sc.items = n;
	if (scr_scene(&g->scr, &f, &sc) != NULL) {
		printf("    the screen refused the SCENE\n");
		bad = -1;
		goto out;
	}
	mine = tbuf_new(v->width, v->height, DRM_FORMAT_XRGB8888);
	{
		pixman_region32_t	chg;

		pixman_region32_init(&chg);
		if (scr_draw(&g->scr, &f, &mine->base, &chg) != NULL)
			abort();
		pixman_region32_fini(&chg);
	}
	if (!wlr_buffer_begin_data_ptr_access(st.buffer,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride))
		abort();
	for (y = 0; y < v->height; y++)
		for (x = 0; x < v->width; x++) {
			a = ((uint32_t *)((char *)data + y * stride))[x];
			b = mine->px[y * v->width + x];
			for (c = 0; c < 24; c += 8)
				if (abs((int)(a >> c & 0xff) -
				    (int)(b >> c & 0xff)) > tol) {
					if (bad++ == 0)
						printf("    first at %d,%d: "
						    "wlroots %06x, screen "
						    "%06x\n", x, y,
						    a & 0xffffff,
						    b & 0xffffff);
					break;
				}
		}
	wlr_buffer_end_data_ptr_access(st.buffer);
	wlr_buffer_drop(&mine->base);
out:
	scr_frame_fini(&f);
	wlr_output_state_finish(&st);
	return (bad);
}

static struct wlr_scene_buffer *
add_buffer(struct wlr_scene_tree *t, struct tbuf *b, int x, int y)
{
	struct wlr_scene_buffer	*sb;

	if ((sb = wlr_scene_buffer_create(t, &b->base)) == NULL)
		abort();
	wlr_buffer_drop(&b->base);
	wlr_scene_node_set_position(&sb->node, x, y);
	wlr_scene_buffer_set_filter_mode(sb, WLR_SCALE_FILTER_NEAREST);
	return (sb);
}

static void
test_pixels(struct rig *g)
{
	static const struct {
		const char		*what;
		int			 lx, ly, w, h;
		float			 scale;
		enum wl_output_transform t;
	} views[] = {
		{ "an output at the layout's origin", 0, 0, 200, 160, 1,
		  WL_OUTPUT_TRANSFORM_NORMAL },
		{ "an output placed at 40, 30 in the layout", 40, 30, 200,
		  160, 1, WL_OUTPUT_TRANSFORM_NORMAL },
		{ "an output scaled 2", 0, 0, 200, 160, 2,
		  WL_OUTPUT_TRANSFORM_NORMAL },
		{ "an output turned 90", 0, 0, 160, 200, 1,
		  WL_OUTPUT_TRANSFORM_90 },
		{ "an output turned 180", 10, 0, 200, 160, 1,
		  WL_OUTPUT_TRANSFORM_180 },
		{ "an output turned 270 and scaled 2", 0, 0, 160, 200, 2,
		  WL_OUTPUT_TRANSFORM_270 },
		{ "an output flipped", 0, 0, 200, 160, 1,
		  WL_OUTPUT_TRANSFORM_FLIPPED },
		{ "an output flipped and turned 90", 0, 0, 160, 200, 1,
		  WL_OUTPUT_TRANSFORM_FLIPPED_90 },
	};
	struct wlr_scene_tree	*desk;
	struct wlr_scene_buffer	*sb;
	struct scene_view	 v;
	char			 what[160];
	size_t			 i, n;
	int			 bad;
	float			 white[4] = { 1, 1, 1, 1 };
	float			 teal[4] = { 0, 0.5f, 0.5f, 1 };

	desk = wlr_scene_tree_create(&g->scene->tree);
	(void)wlr_scene_rect_create(desk, 300, 300, teal);
	/* A plain buffer, half off the left: clipped at the edge. */
	(void)add_buffer(desk, pattern(64, 48), -20, 10);
	/* A buffer cropped and scaled up. */
	sb = add_buffer(desk, pattern(40, 40), 60, 20);
	wlr_scene_buffer_set_source_box(sb,
	    &(struct wlr_fbox){ 4, 8, 20, 16 });
	wlr_scene_buffer_set_dest_size(sb, 60, 48);
	/* A buffer turned 90, past the bottom right corner. */
	sb = add_buffer(desk, pattern(32, 24), 170, 140);
	wlr_scene_buffer_set_transform(sb, WL_OUTPUT_TRANSFORM_90);
	/* A rectangle over a buffer, in a tree of its own, moved. */
	{
		struct wlr_scene_tree	*sub = wlr_scene_tree_create(desk);

		wlr_scene_node_set_position(&sub->node, 100, 90);
		(void)wlr_scene_rect_create(sub, 30, 12, white);
		(void)add_buffer(sub, pattern(16, 16), 8, 20);
	}
	for (i = 0; i < sizeof(views) / sizeof(views[0]); i++) {
		v.lx = views[i].lx;
		v.ly = views[i].ly;
		v.width = views[i].w;
		v.height = views[i].h;
		v.scale = views[i].scale;
		v.transform = views[i].t;
		bad = compare(g, &v, 1, &n);
		(void)snprintf(what, sizeof(what), "%s: the screen draws "
		    "its %zu items as wlroots draws the tree (%d pixels "
		    "differ)", views[i].what, n, bad);
		check(bad == 0 && n > 0, what);
	}
	/* Half opacity: the same, within rounding. */
	sb = add_buffer(desk, pattern(50, 50), 120, 30);
	wlr_scene_buffer_set_opacity(sb, 0.5f);
	v = (struct scene_view){ 0, 0, 200, 160, 1,
	    WL_OUTPUT_TRANSFORM_NORMAL };
	bad = compare(g, &v, 2, &n);
	check(bad == 0, "a buffer at half opacity: within rounding");
	wlr_scene_node_destroy(&desk->node);
}

/* Items, no pixels: a callback that names every buffer 7. */
static uint32_t
src_seven(struct wlr_scene_buffer *sb, pixman_region32_t *damage, void *arg)
{
	(void)sb;
	(void)damage;
	(void)arg;
	return (7);
}

static void
test_items(struct rig *g)
{
	struct wlr_scene_tree	*desk;
	struct bus_scene_item	 it[BUS_SCENE_ITEMS_MAX];
	const void		*wit[BUS_SCENE_ITEMS_MAX];
	struct scene_view	 v = { 0, 0, 100, 100, 1,
	    WL_OUTPUT_TRANSFORM_NORMAL };
	pixman_region32_t	 sd;
	size_t			 n;
	int			 over, i;
	float			 red[4] = { 1, 0, 0, 1 };
	float			 half[4] = { 0.5f, 0, 0, 0.5f };

	pixman_region32_init(&sd);
	desk = wlr_scene_tree_create(&g->scene->tree);
	(void)wlr_scene_rect_create(desk, 10, 10, red);
	(void)wlr_scene_rect_create(desk, 20, 20, red);
	n = scene_items(desk, &v, src_seven, NULL, it, wit, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	check(n == 1 && it[0].w == 20 && !over,
	    "a rectangle under an opaque one is left out");
	(void)wlr_scene_rect_create(desk, 40, 40, half);
	n = scene_items(desk, &v, src_seven, NULL, it, wit, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	check(n == 2 && it[1].w == 40 && !it[1].opaque &&
	    it[1].color == (32768ULL << 48 | 32768ULL),
	    "one under a translucent one stays; the color premultiplied");
	(void)wlr_scene_rect_create(desk, 10, 10, red);
	n = scene_items(desk, &v, src_seven, NULL, it, wit, 2, &over, &sd);
	check(n <= 2 && over, "more items than the frame holds: said");
	wlr_scene_node_destroy(&desk->node);

	desk = wlr_scene_tree_create(&g->scene->tree);
	wlr_scene_node_set_enabled(
	    &wlr_scene_rect_create(desk, 10, 10, red)->node, false);
	(void)wlr_scene_rect_create(desk, 10, 10, red);
	wlr_scene_node_set_position(
	    &wlr_scene_rect_create(desk, 10, 10, red)->node, 200, 0);
	n = scene_items(desk, &v, src_seven, NULL, it, wit, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	check(n == 1, "a disabled node and one off the output: left out");
	for (i = 0; i < 300; i++)
		wlr_scene_node_set_position(&wlr_scene_rect_create(desk, 1, 1,
		    half)->node, i % 100, i / 100);
	n = scene_items(desk, &v, src_seven, NULL, it, wit, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	check(n == BUS_SCENE_ITEMS_MAX && over,
	    "300 items: the frame's 256, the rest said");
	wlr_scene_node_destroy(&desk->node);
	pixman_region32_fini(&sd);
}

static void
test_damage(struct rig *g)
{
	struct wlr_scene_tree	*desk;
	struct wlr_scene_rect	*r;
	struct wlr_scene_buffer	*sb;
	struct bus_scene_item	 a[BUS_SCENE_ITEMS_MAX], b[BUS_SCENE_ITEMS_MAX];
	const void		*wa[BUS_SCENE_ITEMS_MAX], *wb[BUS_SCENE_ITEMS_MAX];
	struct bus_buf_rect	 d[BUS_SCENE_DAMAGE];
	struct scene_view	 v = { 0, 0, 200, 200, 1,
	    WL_OUTPUT_TRANSFORM_NORMAL };
	struct srcs		 none;
	pixman_region32_t	 sd;
	struct tbuf		*nx;
	size_t			 na, nb;
	int			 over, nd, i;
	float			 red[4] = { 1, 0, 0, 1 };

	/* Ids alone: the screen is not drawn here. */
	memset(&none, 0, sizeof(none));
	pixman_region32_init(&sd);
	desk = wlr_scene_tree_create(&g->scene->tree);
	r = wlr_scene_rect_create(desk, 10, 10, red);
	sb = add_buffer(desk, pattern(40, 40), 100, 100);
	wlr_scene_buffer_set_dest_size(sb, 80, 80);
	na = scene_items(desk, &v, src_of, &none, a, wa, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	check(scene_damage(NULL, NULL, 0, a, wa, na, &sd, &v, d) == 0,
	    "the first frame: the whole");
	nb = scene_items(desk, &v, src_of, &none, b, wb, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	check(scene_damage(a, wa, na, b, wb, nb, &sd, &v, d) == -1,
	    "the same frame again: nothing changed, no SCENE");
	wlr_scene_node_set_position(&r->node, 50, 0);
	nb = scene_items(desk, &v, src_of, &none, b, wb, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	nd = scene_damage(a, wa, na, b, wb, nb, &sd, &v, d);
	check(nd == 2 && d[0].x == 0 && d[0].w == 10 && d[1].x == 50 &&
	    d[1].w == 10 && d[0].h == 10,
	    "a rectangle moved: its old box and its new");
	memcpy(a, b, sizeof(b));
	memcpy(wa, wb, sizeof(wb));
	na = nb;
	/* The buffer's own damage, 4,4 8x8 in it: 8,8 16x16 in the frame. */
	none.damaged = sb->buffer;
	none.dmg = (pixman_box32_t){ 4, 4, 12, 12 };
	nb = scene_items(desk, &v, src_of, &none, b, wb, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	nd = scene_damage(a, wa, na, b, wb, nb, &sd, &v, d);
	check(nd == 1 && d[0].x == 108 && d[0].y == 108 && d[0].w >= 16 &&
	    d[0].w <= 18 && d[0].h >= 16 && d[0].h <= 18,
	    "a source's own damage, scaled into its item");
	/*
	 * A swapchain's next buffer in the same node: another source, the
	 * same item, and only its damage changed, 0,0 4x4 in it.
	 */
	memcpy(a, b, sizeof(b));
	memcpy(wa, wb, sizeof(wb));
	na = nb;
	nx = pattern(40, 40);
	none.damaged = &nx->base;
	none.dmg = (pixman_box32_t){ 0, 0, 4, 4 };
	wlr_scene_buffer_set_buffer(sb, &nx->base);
	wlr_buffer_drop(&nx->base);
	nb = scene_items(desk, &v, src_of, &none, b, wb, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	nd = scene_damage(a, wa, na, b, wb, nb, &sd, &v, d);
	check(nd == 1 && d[0].x == 100 && d[0].y == 100 && d[0].w <= 10 &&
	    d[0].h <= 10 && b[1].id != a[1].id,
	    "a swapchain's next buffer: its own damage, not its whole box");
	memcpy(a, b, sizeof(b));
	memcpy(wa, wb, sizeof(wb));
	na = nb;
	for (i = 0; i < 40; i++)
		wlr_scene_node_set_position(&wlr_scene_rect_create(desk, 1, 1,
		    red)->node, i * 4, 190);
	nb = scene_items(desk, &v, src_of, &none, b, wb, BUS_SCENE_ITEMS_MAX,
	    &over, &sd);
	nd = scene_damage(a, wa, na, b, wb, nb, &sd, &v, d);
	check(nd == 1 && d[0].x == 0 && d[0].y == 190 && d[0].w == 157,
	    "40 boxes changed: their extents, as SCENE carries 32");
	wlr_scene_node_destroy(&desk->node);
	pixman_region32_fini(&sd);
}

/* wlroots' frame of the scene on view, its pixels copied out. */
static uint32_t *
shot(struct rig *g, struct scene_view *v)
{
	struct wlr_output_state	 st;
	uint32_t		*px, fmt;
	void			*data;
	size_t			 stride;
	int			 y;

	rig_output(g, v);
	wlr_output_state_init(&st);
	/* A frame whole: the scene draws only its damage otherwise. */
	wlr_damage_ring_add_whole(&g->so->damage_ring);
	if (!wlr_scene_output_build_state(g->so, &st, NULL) ||
	    st.buffer == NULL ||
	    (px = calloc((size_t)v->width * (size_t)v->height, 4)) == NULL ||
	    !wlr_buffer_begin_data_ptr_access(st.buffer,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride))
		abort();
	for (y = 0; y < v->height; y++)
		memcpy(px + y * v->width, (char *)data + y * stride,
		    (size_t)v->width * 4);
	wlr_buffer_end_data_ptr_access(st.buffer);
	wlr_output_state_finish(&st);
	return (px);
}

/*
 * A source's damage under a turned and scaled output, on a buffer turned
 * and cropped: every pixel wlroots draws differently after the change is
 * in the damage the items say.
 */
static void
test_damage_turned(struct rig *g)
{
	/* The buffer's turn and the output's: the item's is neither. */
	static const enum wl_output_transform ts[][2] = {
		{ WL_OUTPUT_TRANSFORM_NORMAL, WL_OUTPUT_TRANSFORM_90 },
		{ WL_OUTPUT_TRANSFORM_90, WL_OUTPUT_TRANSFORM_NORMAL },
		{ WL_OUTPUT_TRANSFORM_FLIPPED_90, WL_OUTPUT_TRANSFORM_180 },
		{ WL_OUTPUT_TRANSFORM_270, WL_OUTPUT_TRANSFORM_FLIPPED },
	};
	struct wlr_scene_tree	*desk;
	struct wlr_scene_buffer	*sb;
	struct bus_scene_item	 it[BUS_SCENE_ITEMS_MAX];
	const void		*wit[BUS_SCENE_ITEMS_MAX];
	struct scene_view	 v;
	struct srcs		 ids;
	struct tbuf		*b;
	pixman_region32_t	 sd, chg;
	uint32_t		*before, *after;
	size_t			 i;
	pixman_box32_t		*e;
	int			 over, x, y, out = 0, seen = 0, wide = 0;
	int			 n0, area;

	for (i = 0; i < sizeof(ts) / sizeof(ts[0]); i++) {
		memset(&ids, 0, sizeof(ids));
		pixman_region32_init(&sd);
		desk = wlr_scene_tree_create(&g->scene->tree);
		b = pattern(48, 40);
		sb = add_buffer(desk, b, 10, 20);
		wlr_buffer_lock(&b->base);
		wlr_scene_buffer_set_transform(sb, ts[i][0]);
		wlr_scene_buffer_set_source_box(sb,
		    &(struct wlr_fbox){ 2, 4, 40, 32 });
		wlr_scene_buffer_set_dest_size(sb, 64, 80);
		v = (struct scene_view){ 0, 0, 160, 200, 2, ts[i][1] };
		(void)scene_items(desk, &v, src_of, &ids, it, wit,
		    BUS_SCENE_ITEMS_MAX, &over, &sd);
		before = shot(g, &v);
		/* Texels 6..14 by 8..12 change; the buffer says so. */
		for (y = 8; y < 12; y++)
			for (x = 6; x < 14; x++)
				b->px[y * 48 + x] = 0xff00ffff;
		pixman_region32_init_rect(&chg, 6, 8, 8, 4);
		wlr_scene_buffer_set_buffer_with_damage(sb, &b->base, &chg);
		pixman_region32_fini(&chg);
		after = shot(g, &v);
		ids.damaged = sb->buffer;
		ids.dmg = (pixman_box32_t){ 6, 8, 14, 12 };
		(void)scene_items(desk, &v, src_of, &ids, it, wit,
		    BUS_SCENE_ITEMS_MAX, &over, &sd);
		n0 = seen;
		for (y = 0; y < v.height; y++)
			for (x = 0; x < v.width; x++) {
				if (before[y * v.width + x] ==
				    after[y * v.width + x])
					continue;
				seen++;
				if (!pixman_region32_contains_point(&sd, x, y,
				    NULL))
					out++;
			}
		/* Its box no more than about what changed, never the item. */
		e = pixman_region32_extents(&sd);
		area = (e->x2 - e->x1) * (e->y2 - e->y1);
		if (area > 2 * (seen - n0) + 200)
			wide++;
		free(before);
		free(after);
		wlr_buffer_unlock(&b->base);
		wlr_scene_node_destroy(&desk->node);
		pixman_region32_fini(&sd);
	}
	check(seen > 0 && out == 0 && wide == 0, "a source's damage, turned, "
	    "cropped and scaled into its item, holds every pixel that "
	    "changed, and little more");
}

int
main(void)
{
	struct rig	g;

	wlr_log_init(WLR_SILENT, NULL);
	/* The scene composites, never scans out: its shots are drawn. */
	(void)setenv("WLR_SCENE_DISABLE_DIRECT_SCANOUT", "1", 1);
	memset(&g, 0, sizeof(g));
	if ((g.dpy = wl_display_create()) == NULL ||
	    (g.backend = wlr_headless_backend_create(
	    wl_display_get_event_loop(g.dpy))) == NULL ||
	    (g.r = wlr_pixman_renderer_create()) == NULL ||
	    (g.alloc = wlr_allocator_autocreate(g.backend, g.r)) == NULL ||
	    (g.out = wlr_headless_add_output(g.backend, 200, 160)) == NULL ||
	    !wlr_output_init_render(g.out, g.alloc, g.r) ||
	    !wlr_backend_start(g.backend) ||
	    (g.scene = wlr_scene_create()) == NULL ||
	    (g.so = wlr_scene_output_create(g.scene, g.out)) == NULL) {
		printf("no headless output on pixman here\n");
		return (1);
	}

	scr_init(&g.scr, g.r);
	g.srcs.scr = &g.scr;
	test_pixels(&g);
	test_items(&g);
	test_damage(&g);
	test_damage_turned(&g);
	scr_fini(&g.scr);
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures != 0);
}
