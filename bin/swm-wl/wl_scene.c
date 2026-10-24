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

/* A frame's items and damage for the screen VM: see wl_scene.h. */

#include "wl_scene.h"

#include <math.h>
#include <string.h>

#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

struct walk {
	const struct scene_view	*v;
	struct wlr_box		 frame;		/* 0, 0, the mode */
	struct wlr_box		 logical;	/* the view in the layout */
	int			 tw, th;	/* the frame before the transform */
	scene_src_fn		 src;
	void			*arg;
	struct bus_scene_item	*item;
	const void		**who;
	size_t			 n, max;
	int			 over;
	pixman_region32_t	*srcdmg;
};

/* wlroots' scale_length and scale_box (wlr_scene.c), the same rounding. */
static int
scale_length(int length, int offset, float scale)
{
	return ((int)(round((offset + length) * scale) -
	    round(offset * scale)));
}

/* A box in the layout to the frame's pixels: transform_output_box. */
static void
to_frame(const struct walk *w, struct wlr_box *b)
{
	b->x -= w->logical.x;
	b->y -= w->logical.y;
	b->width = scale_length(b->width, b->x, w->v->scale);
	b->height = scale_length(b->height, b->y, w->v->scale);
	b->x = (int)round(b->x * w->v->scale);
	b->y = (int)round(b->y * w->v->scale);
	wlr_box_transform(b, b, wlr_output_transform_invert(w->v->transform),
	    w->tw, w->th);
}

static int
format_opaque(struct wlr_buffer *b)
{
	struct wlr_dmabuf_attributes	 a;
	void				*p;
	uint32_t			 f;
	size_t				 stride;

	if (wlr_buffer_get_dmabuf(b, &a))
		f = a.format;
	else if (wlr_buffer_begin_data_ptr_access(b,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &p, &f, &stride))
		wlr_buffer_end_data_ptr_access(b);
	else
		return (0);
	return (f == DRM_FORMAT_XRGB8888 || f == DRM_FORMAT_XBGR8888);
}

static struct bus_scene_item *
next_item(struct walk *w, const void *node)
{
	struct bus_scene_item	*it;

	if (w->n == w->max) {
		w->over = 1;
		return (NULL);
	}
	w->who[w->n] = node;
	it = &w->item[w->n++];
	memset(it, 0, sizeof(*it));
	return (it);
}

static uint64_t
unit16(float f)
{
	if (f <= 0.0f)
		return (0);
	if (f >= 1.0f)
		return (65535);
	return ((uint64_t)lroundf(f * 65535.0f));
}

/*
 * A buffer's source box, after the clip of its box in the frame from
 * whole to clip: the clip's part of whole taken back through the item's
 * transform into the texture, as wlroots draws src into whole with it.
 * A render pass turns the texture by the inverse of what
 * wlr_fbox_transform does with the same transform (render/pixman/pass.c
 * rotates the image's sampling), so the way back is the transform
 * itself; the way in, its inverse.
 */
static void
clip_src(const struct wlr_box *whole, const struct wlr_box *clip,
    enum wl_output_transform t, struct wlr_fbox *src)
{
	struct wlr_fbox	r, tr;
	double		sw, sh;

	r.x = clip->x - whole->x;
	r.y = clip->y - whole->y;
	r.width = clip->width;
	r.height = clip->height;
	wlr_fbox_transform(&tr, &r, t, whole->width, whole->height);
	/* The texture's space after the inverse: whole, turned or not. */
	sw = (t & WL_OUTPUT_TRANSFORM_90) ? whole->height : whole->width;
	sh = (t & WL_OUTPUT_TRANSFORM_90) ? whole->width : whole->height;
	src->x += tr.x / sw * src->width;
	src->y += tr.y / sh * src->height;
	src->width = tr.width / sw * src->width;
	src->height = tr.height / sh * src->height;
}

static void
walk_rect(struct walk *w, struct wlr_scene_rect *r, int x, int y)
{
	struct bus_scene_item	*it;
	struct wlr_box		 b = { x, y, r->width, r->height };

	to_frame(w, &b);
	if (!wlr_box_intersection(&b, &b, &w->frame) ||
	    (it = next_item(w, r)) == NULL)
		return;
	it->kind = BUS_ITEM_RECT;
	it->x = (uint64_t)b.x;
	it->y = (uint64_t)b.y;
	it->w = (uint64_t)b.width;
	it->h = (uint64_t)b.height;
	it->alpha = 65535;
	/* wlroots' rectangle color is premultiplied; so is the screen's. */
	it->color = unit16(r->color[0]) << 48 | unit16(r->color[1]) << 32 |
	    unit16(r->color[2]) << 16 | unit16(r->color[3]);
	it->opaque = r->color[3] >= 1.0f;
}

static void
walk_buffer(struct walk *w, struct wlr_scene_buffer *sb, int x, int y)
{
	struct bus_scene_item		*it;
	struct wlr_box			 whole, b;
	struct wlr_fbox			 src;
	enum wl_output_transform	 t;
	pixman_region32_t		 dmg, opq;
	pixman_box32_t			*r;
	uint32_t			 id;
	int				 bw, bh, i, nr, opaque;

	if (sb->buffer == NULL)
		return;
	bw = sb->buffer->width;
	bh = sb->buffer->height;
	whole.x = x;
	whole.y = y;
	if (sb->dst_width > 0 && sb->dst_height > 0) {
		whole.width = sb->dst_width;
		whole.height = sb->dst_height;
	} else if (sb->transform & WL_OUTPUT_TRANSFORM_90) {
		whole.width = bh;
		whole.height = bw;
	} else {
		whole.width = bw;
		whole.height = bh;
	}
	/* scene_node_opaque_region: the buffer's own opacity first. */
	opaque = 0;
	if (sb->opacity >= 1.0f) {
		pixman_region32_init(&opq);
		pixman_region32_copy(&opq, &sb->opaque_region);
		opaque = format_opaque(sb->buffer) ||
		    pixman_region32_contains_rectangle(&opq,
		    &(pixman_box32_t){ 0, 0, whole.width, whole.height }) ==
		    PIXMAN_REGION_IN;
		pixman_region32_fini(&opq);
	}
	to_frame(w, &whole);
	if (!wlr_box_intersection(&b, &whole, &w->frame))
		return;
	pixman_region32_init(&dmg);
	if ((id = w->src(sb, &dmg, w->arg)) == 0 ||
	    (it = next_item(w, sb)) == NULL) {
		pixman_region32_fini(&dmg);
		return;
	}
	/* scene_entry_render's transform: the buffer's undone, the output's. */
	t = wlr_output_transform_compose(
	    wlr_output_transform_invert(sb->transform), w->v->transform);
	if (wlr_fbox_empty(&sb->src_box))
		src = (struct wlr_fbox){ 0, 0, bw, bh };
	else
		src = sb->src_box;
	/* The source's damage, scaled from its box into the item's. */
	r = pixman_region32_rectangles(&dmg, &nr);
	for (i = 0; i < nr; i++) {
		struct wlr_fbox	d = {
			(r[i].x1 - src.x) / src.width,
			(r[i].y1 - src.y) / src.height,
			(r[i].x2 - r[i].x1) / src.width,
			(r[i].y2 - r[i].y1) / src.height,
		};
		struct wlr_fbox	fd;
		double		ww, wh;

		ww = (t & WL_OUTPUT_TRANSFORM_90) ? whole.height : whole.width;
		wh = (t & WL_OUTPUT_TRANSFORM_90) ? whole.width : whole.height;
		d.x *= ww;
		d.y *= wh;
		d.width *= ww;
		d.height *= wh;
		wlr_fbox_transform(&fd, &d, wlr_output_transform_invert(t),
		    ww, wh);
		pixman_region32_union_rect(w->srcdmg, w->srcdmg,
		    whole.x + (int)floor(fd.x), whole.y + (int)floor(fd.y),
		    (unsigned)ceil(fd.width) + 1, (unsigned)ceil(fd.height) + 1);
	}
	pixman_region32_fini(&dmg);
	clip_src(&whole, &b, t, &src);
	it->kind = BUS_ITEM_SRC;
	it->id = id;
	it->sx = (uint64_t)floor(src.x);
	it->sy = (uint64_t)floor(src.y);
	it->sw = (uint64_t)ceil(src.x + src.width) - it->sx;
	it->sh = (uint64_t)ceil(src.y + src.height) - it->sy;
	if (it->sx + it->sw > (uint64_t)bw)
		it->sw = (uint64_t)bw - it->sx;
	if (it->sy + it->sh > (uint64_t)bh)
		it->sh = (uint64_t)bh - it->sy;
	it->x = (uint64_t)b.x;
	it->y = (uint64_t)b.y;
	it->w = (uint64_t)b.width;
	it->h = (uint64_t)b.height;
	it->transform = (uint64_t)t;
	it->alpha = unit16(sb->opacity);
	it->filter = sb->filter_mode == WLR_SCALE_FILTER_NEAREST;
	it->opaque = (uint64_t)opaque;
}

/* scene_nodes_in_box's walk: each enabled node, bottom to top. */
static void
walk_node(struct walk *w, struct wlr_scene_node *node, int x, int y)
{
	struct wlr_scene_node	*child;

	if (!node->enabled)
		return;
	x += node->x;
	y += node->y;
	switch (node->type) {
	case WLR_SCENE_NODE_TREE:
		wl_list_for_each(child,
		    &wlr_scene_tree_from_node(node)->children, link)
			walk_node(w, child, x, y);
		break;
	case WLR_SCENE_NODE_RECT:
		walk_rect(w, wlr_scene_rect_from_node(node), x, y);
		break;
	case WLR_SCENE_NODE_BUFFER:
		walk_buffer(w, wlr_scene_buffer_from_node(node), x, y);
		break;
	}
}

/* An item no part of which shows: under opaque items above it. */
static size_t
cull(struct bus_scene_item *item, const void **who, size_t n)
{
	pixman_region32_t	 opq;
	size_t			 i, k, keep[BUS_SCENE_ITEMS_MAX];

	pixman_region32_init(&opq);
	for (i = n, k = 0; i-- > 0;) {
		pixman_box32_t	b = { (int)item[i].x, (int)item[i].y,
		    (int)(item[i].x + item[i].w), (int)(item[i].y + item[i].h) };

		if (pixman_region32_contains_rectangle(&opq, &b) ==
		    PIXMAN_REGION_IN)
			continue;
		keep[k++] = i;
		if (item[i].opaque && item[i].alpha == 65535)
			pixman_region32_union_rect(&opq, &opq, b.x1, b.y1,
			    (unsigned)item[i].w, (unsigned)item[i].h);
	}
	pixman_region32_fini(&opq);
	for (i = 0; i < k; i++) {
		item[i] = item[keep[k - 1 - i]];
		who[i] = who[keep[k - 1 - i]];
	}
	return (k);
}

size_t
scene_items(struct wlr_scene_tree *tree, const struct scene_view *v,
    scene_src_fn src, void *arg, struct bus_scene_item *item,
    const void **who, size_t max, int *over, pixman_region32_t *srcdmg)
{
	struct walk	w;
	int		tx = 0, ty = 0;

	memset(&w, 0, sizeof(w));
	w.v = v;
	w.frame = (struct wlr_box){ 0, 0, v->width, v->height };
	w.tw = v->width;
	w.th = v->height;
	if (v->transform & WL_OUTPUT_TRANSFORM_90) {
		w.tw = v->height;
		w.th = v->width;
	}
	w.logical = (struct wlr_box){ v->lx, v->ly,
	    (int)(w.tw / v->scale), (int)(w.th / v->scale) };
	w.src = src;
	w.arg = arg;
	w.item = item;
	w.who = who;
	w.max = max > BUS_SCENE_ITEMS_MAX ? BUS_SCENE_ITEMS_MAX : max;
	w.srcdmg = srcdmg;
	pixman_region32_clear(srcdmg);
	/* The tree's own place in the layout counts, as the scene's. */
	(void)wlr_scene_node_coords(&tree->node, &tx, &ty);
	walk_node(&w, &tree->node, tx - tree->node.x, ty - tree->node.y);
	*over = w.over;
	pixman_region32_intersect_rect(srcdmg, srcdmg, 0, 0,
	    (unsigned)v->width, (unsigned)v->height);
	return (cull(item, who, w.n));
}

static void
item_box(const struct bus_scene_item *it, pixman_region32_t *r)
{
	pixman_region32_union_rect(r, r, (int)it->x, (int)it->y,
	    (unsigned)it->w, (unsigned)it->h);
}

/* Two items the same: a source's of the same node, any buffer. */
static int
same(const struct bus_scene_item *a, const void *wa,
    const struct bus_scene_item *b, const void *wb)
{
	struct bus_scene_item	x = *b;

	if (wa == wb && a->kind == BUS_ITEM_SRC && b->kind == BUS_ITEM_SRC)
		x.id = a->id;
	return (memcmp(a, &x, sizeof(x)) == 0);
}

int
scene_damage(const struct bus_scene_item *old, const void **owho, size_t on,
    const struct bus_scene_item *item, const void **who, size_t n,
    const pixman_region32_t *srcdmg, const struct scene_view *v,
    struct bus_buf_rect *out)
{
	pixman_region32_t	 d;
	pixman_box32_t		*r;
	size_t			 i, j;
	int			 k, nr;

	if (old == NULL)
		return (0);
	pixman_region32_init(&d);
	pixman_region32_copy(&d, srcdmg);
	/* An item in one frame and not, the same, in the other. */
	for (i = 0; i < n; i++) {
		for (j = 0; j < on; j++)
			if (same(&item[i], who[i], &old[j], owho[j]))
				break;
		if (j == on)
			item_box(&item[i], &d);
	}
	for (j = 0; j < on; j++) {
		for (i = 0; i < n; i++)
			if (same(&item[i], who[i], &old[j], owho[j]))
				break;
		if (i == n)
			item_box(&old[j], &d);
	}
	/* The same items in another order: each moved one's box. */
	for (i = 0, j = 0; i < n && j < on; i++, j++)
		if (!same(&item[i], who[i], &old[j], owho[j])) {
			item_box(&item[i], &d);
			item_box(&old[j], &d);
		}
	pixman_region32_intersect_rect(&d, &d, 0, 0, (unsigned)v->width,
	    (unsigned)v->height);
	if (!pixman_region32_not_empty(&d)) {
		pixman_region32_fini(&d);
		return (-1);
	}
	r = pixman_region32_rectangles(&d, &nr);
	if (nr > BUS_SCENE_DAMAGE) {
		r = pixman_region32_extents(&d);
		nr = 1;
	}
	for (k = 0; k < nr; k++) {
		out[k].x = (uint64_t)r[k].x1;
		out[k].y = (uint64_t)r[k].y1;
		out[k].w = (uint64_t)(r[k].x2 - r[k].x1);
		out[k].h = (uint64_t)(r[k].y2 - r[k].y1);
	}
	pixman_region32_fini(&d);
	return (nr);
}
