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
 * The screen's scene executor (screen_draw.h).
 */

#include "bin/scrotwmd/screen_draw.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/dmabuf.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>

/* A shared-memory source: its memfd mapped read-only, its window in it. */
struct scr_shm {
	struct wlr_buffer	 base;
	void			*map;
	size_t			 len;
	size_t			 off, stride;
	uint32_t		 format;
};

static void
scr_shm_destroy(struct wlr_buffer *wb)
{
	struct scr_shm	*b = wl_container_of(wb, b, base);

	wlr_buffer_finish(wb);
	(void)munmap(b->map, b->len);
	free(b);
}

static bool
scr_shm_begin(struct wlr_buffer *wb, uint32_t flags, void **data,
    uint32_t *format, size_t *stride)
{
	struct scr_shm	*b = wl_container_of(wb, b, base);

	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE)
		return (false);
	*data = (char *)b->map + b->off;
	*format = b->format;
	*stride = b->stride;
	return (true);
}

static void
scr_shm_end(struct wlr_buffer *wb)
{
	(void)wb;
}

static const struct wlr_buffer_impl scr_shm_impl = {
	.destroy = scr_shm_destroy,
	.begin_data_ptr_access = scr_shm_begin,
	.end_data_ptr_access = scr_shm_end,
};

void
scr_init(struct scr *s, struct wlr_renderer *r)
{
	memset(s, 0, sizeof(*s));
	s->r = r;
}

static void
scr_src_free(struct scr_src *e)
{
	if (e->tex != NULL)
		wlr_texture_destroy(e->tex);
	if (e->buf != NULL)
		wlr_buffer_drop(e->buf);
	memset(e, 0, sizeof(*e));
}

void
scr_fini(struct scr *s)
{
	size_t	i;

	for (i = 0; i < SCR_SRC_MAX; i++)
		if (s->src[i].id != 0)
			scr_src_free(&s->src[i]);
}

static struct scr_src *
scr_find(struct scr *s, uint64_t id)
{
	size_t	i;

	for (i = 0; i < SCR_SRC_MAX; i++)
		if (s->src[i].id != 0 && s->src[i].id == id)
			return (&s->src[i]);
	return (NULL);
}

/*
 * A dma-buf source: every plane in the one fd.  The texture keeps its
 * own copy of the fd while it needs one (wlr_texture_from_dmabuf).
 */
static const char *
scr_src_dmabuf(struct scr *s, struct scr_src *e, const struct bus_src_add *sa,
    int fd)
{
	struct wlr_dmabuf_attributes	a;
	uint64_t			i;

	memset(&a, 0, sizeof(a));
	a.width = (int32_t)sa->width;
	a.height = (int32_t)sa->height;
	a.format = (uint32_t)sa->format;
	a.modifier = sa->modifier;
	a.n_planes = (int)sa->planes;
	for (i = 0; i < sa->planes; i++) {
		if (sa->offset[i] > UINT32_MAX || sa->stride[i] > UINT32_MAX)
			return ("a plane past 32 bits");
		a.offset[i] = (uint32_t)sa->offset[i];
		a.stride[i] = (uint32_t)sa->stride[i];
		a.fd[i] = fd;
	}
	if ((e->tex = wlr_texture_from_dmabuf(s->r, &a)) == NULL)
		return ("the renderer imports no such dma-buf");
	return (NULL);
}

/*
 * A shared-memory source: the memfd opened read-only, never one that
 * can write, its window inside the file, mapped read-only.
 */
static const char *
scr_src_shm(struct scr *s, struct scr_src *e, const struct bus_src_add *sa,
    int fd)
{
	struct scr_shm	*b;
	struct stat	 st;
	uint64_t	 end;
	int		 fl;

	if ((fl = fcntl(fd, F_GETFL)) == -1 || (fl & O_ACCMODE) != O_RDONLY)
		return ("a memfd that can write");
	if (sa->stride[0] > (UINT64_MAX - sa->offset[0]) / sa->height)
		return ("a window past 64 bits");
	end = sa->offset[0] + sa->stride[0] * sa->height;
	if (fstat(fd, &st) == -1 || st.st_size < 0 ||
	    end > (uint64_t)st.st_size || end > SIZE_MAX)
		return ("a window past its memfd");
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return ("no memory");
	b->len = (size_t)end;
	b->off = (size_t)sa->offset[0];
	b->stride = (size_t)sa->stride[0];
	b->format = (uint32_t)sa->format;
	b->map = mmap(NULL, b->len, PROT_READ, MAP_SHARED, fd, 0);
	if (b->map == MAP_FAILED) {
		free(b);
		return ("its memfd does not map");
	}
	wlr_buffer_init(&b->base, &scr_shm_impl, (int)sa->width,
	    (int)sa->height);
	e->buf = &b->base;
	if ((e->tex = wlr_texture_from_buffer(s->r, e->buf)) == NULL)
		return ("the renderer takes no such pixels");
	return (NULL);
}

const char *
scr_src_add(struct scr *s, const struct bus_src_add *sa, int fd)
{
	struct scr_src	*e = NULL;
	const char	*why = NULL;
	size_t		 i;

	if (fd < 0)
		return ("no descriptor");
	if (bus_msg_validate_src_add(sa) != 0)
		why = "invalid";
	else if (scr_find(s, sa->id) != NULL)
		why = "an id held";
	for (i = 0; why == NULL && e == NULL && i < SCR_SRC_MAX; i++)
		if (s->src[i].id == 0)
			e = &s->src[i];
	if (why == NULL && e == NULL)
		why = "more sources than SCR_SRC_MAX";
	if (why == NULL) {
		why = sa->kind == BUS_SRC_SHM ? scr_src_shm(s, e, sa, fd) :
		    scr_src_dmabuf(s, e, sa, fd);
		if (why != NULL)
			scr_src_free(e);
	}
	(void)close(fd);
	if (why != NULL)
		return (why);
	e->id = (uint32_t)sa->id;
	e->shm = sa->kind == BUS_SRC_SHM;
	e->width = (uint32_t)sa->width;
	e->height = (uint32_t)sa->height;
	return (NULL);
}

const char *
scr_src_drop(struct scr *s, const struct bus_src_drop *sd)
{
	struct scr_src	*e;

	if (bus_msg_validate_src_drop(sd) != 0)
		return ("invalid");
	if ((e = scr_find(s, sd->id)) == NULL)
		return ("an id not held");
	scr_src_free(e);
	return (NULL);
}

void
scr_frame_init(struct scr_frame *f, uint64_t w, uint64_t h)
{
	f->width = w;
	f->height = h;
	f->in_seq = f->in_n = 0;
	f->in_bad = 0;
	f->seq = f->n = 0;
	f->whole = 1;
	wlr_damage_ring_init(&f->ring);
}

void
scr_frame_fini(struct scr_frame *f)
{
	wlr_damage_ring_finish(&f->ring);
}

const char *
scr_items(struct scr_frame *f, const struct bus_scene_items *si)
{
	if (bus_msg_validate_scene_items(si, f->width, f->height) != 0)
		return ("invalid");
	if (si->seq != f->in_seq) {
		f->in_seq = si->seq;
		f->in_n = 0;
		f->in_bad = 0;
	}
	if (f->in_bad)
		return ("of a frame refused");
	if (si->first != f->in_n) {
		f->in_bad = 1;
		return ("out of order");
	}
	memcpy(&f->in[f->in_n], si->item, si->n * sizeof(si->item[0]));
	f->in_n += si->n;
	return (NULL);
}

/* Each source item's id held and its box inside the source. */
static const char *
scr_items_ok(struct scr *s, const struct bus_scene_item *it, uint64_t n)
{
	struct scr_src	*e;
	uint64_t	 i;

	for (i = 0; i < n; i++) {
		if (it[i].kind != BUS_ITEM_SRC)
			continue;
		if ((e = scr_find(s, it[i].id)) == NULL)
			return ("an id not held");
		if (it[i].sx + it[i].sw > e->width ||
		    it[i].sy + it[i].sh > e->height)
			return ("a box outside its source");
	}
	return (NULL);
}

static void
scr_add_whole(struct scr_frame *f)
{
	struct wlr_box	box = { 0, 0, (int)f->width, (int)f->height };

	wlr_damage_ring_add_box(&f->ring, &box);
}

const char *
scr_scene(struct scr *s, struct scr_frame *f, const struct bus_scene *sc)
{
	struct wlr_box	 box;
	const char	*why = NULL;
	uint64_t	 i;

	if (bus_msg_validate_scene(sc, f->width, f->height) != 0)
		why = "invalid";
	else if ((f->in_seq != 0 && f->in_seq != sc->seq) || f->in_bad ||
	    f->in_n != sc->items)
		why = "its items did not all come, in order";
	else
		why = scr_items_ok(s, f->in, sc->items);
	f->in_seq = f->in_n = 0;
	f->in_bad = 0;
	if (why != NULL) {
		f->whole = 1;
		return (why);
	}
	memcpy(f->item, f->in, sc->items * sizeof(f->item[0]));
	f->n = sc->items;
	f->seq = sc->seq;
	if (f->whole || sc->n == 0)
		scr_add_whole(f);
	for (i = 0; !f->whole && i < sc->n; i++) {
		box.x = (int)sc->damage[i].x;
		box.y = (int)sc->damage[i].y;
		box.width = (int)sc->damage[i].w;
		box.height = (int)sc->damage[i].h;
		wlr_damage_ring_add_box(&f->ring, &box);
	}
	f->whole = 0;
	return (NULL);
}

/*
 * The pixels of the item's source under changed: changed within the
 * item's box, taken back into the source.  The render pass draws a
 * source pixel where the box transform of the item's transform's
 * inverse puts it (wlroots' scene inverts a buffer's transform to draw
 * it), so the item's own transform takes the box back; then its scale
 * undone, and a pixel more each side for the filter.
 */
void
scr_item_damage(const struct bus_scene_item *it,
    const pixman_region32_t *changed, pixman_region32_t *d)
{
	enum wl_output_transform tr = (enum wl_output_transform)it->transform;
	int			 tw = (int)it->w, th = (int)it->h;

	pixman_region32_clear(d);
	pixman_region32_union_rect(d, d, (int)it->x, (int)it->y,
	    (unsigned)it->w, (unsigned)it->h);
	pixman_region32_intersect(d, d, changed);
	if (!pixman_region32_not_empty(d))
		return;
	pixman_region32_translate(d, -(int)it->x, -(int)it->y);
	wlr_region_transform(d, d, tr, (int)it->w, (int)it->h);
	if (tr & WL_OUTPUT_TRANSFORM_90) {
		tw = (int)it->h;
		th = (int)it->w;
	}
	wlr_region_scale_xy(d, d, (float)it->sw / (float)tw,
	    (float)it->sh / (float)th);
	pixman_region32_translate(d, (int)it->sx, (int)it->sy);
	wlr_region_expand(d, d, 1);
	pixman_region32_intersect_rect(d, d, (int)it->sx, (int)it->sy,
	    (unsigned)it->sw, (unsigned)it->sh);
}

/*
 * A shared-memory source's pixels under changed uploaded.  A renderer
 * that updates no texture (pixman reads the memory itself) takes a new
 * one.
 */
static void
scr_upload(struct scr *s, const struct bus_scene_item *it,
    const pixman_region32_t *changed)
{
	struct scr_src		*e = scr_find(s, it->id);
	struct wlr_texture	*t;
	pixman_region32_t	 d;

	if (e == NULL || !e->shm)
		return;
	pixman_region32_init(&d);
	scr_item_damage(it, changed, &d);
	if (pixman_region32_not_empty(&d) &&
	    !wlr_texture_update_from_buffer(e->tex, e->buf, &d)) {
		if ((t = wlr_texture_from_buffer(s->r, e->buf)) != NULL) {
			wlr_texture_destroy(e->tex);
			e->tex = t;
		} else
			wlr_log(WLR_ERROR, "screen: source %u not uploaded",
			    e->id);
	}
	pixman_region32_fini(&d);
}

static void
scr_item(struct scr *s, struct wlr_render_pass *p,
    const struct bus_scene_item *it, const pixman_region32_t *clip)
{
	struct wlr_box			 box;
	enum wlr_render_blend_mode	 blend;
	float				 a = (float)it->alpha / 65535.0f;

	box.x = (int)it->x;
	box.y = (int)it->y;
	box.width = (int)it->w;
	box.height = (int)it->h;
	blend = it->opaque ? WLR_RENDER_BLEND_MODE_NONE :
	    WLR_RENDER_BLEND_MODE_PREMULTIPLIED;
	if (it->kind == BUS_ITEM_RECT) {
		wlr_render_pass_add_rect(p, &(struct wlr_render_rect_options){
			.box = box,
			.color = {
				.r = (float)(it->color >> 48 & 0xffff) / 65535.0f * a,
				.g = (float)(it->color >> 32 & 0xffff) / 65535.0f * a,
				.b = (float)(it->color >> 16 & 0xffff) / 65535.0f * a,
				.a = (float)(it->color & 0xffff) / 65535.0f * a,
			},
			.clip = clip,
			.blend_mode = blend,
		});
		return;
	}
	wlr_render_pass_add_texture(p, &(struct wlr_render_texture_options){
		.texture = scr_find(s, it->id)->tex,
		.src_box = {
			.x = (double)it->sx,
			.y = (double)it->sy,
			.width = (double)it->sw,
			.height = (double)it->sh,
		},
		.dst_box = box,
		.alpha = &a,
		.clip = clip,
		.transform = (enum wl_output_transform)it->transform,
		.filter_mode = it->filter ? WLR_SCALE_FILTER_NEAREST :
		    WLR_SCALE_FILTER_BILINEAR,
		.blend_mode = blend,
	});
}

const char *
scr_draw(struct scr *s, struct scr_frame *f, struct wlr_buffer *dst,
    pixman_region32_t *changed)
{
	struct wlr_render_pass	*p;
	pixman_region32_t	 age;
	const char		*why;
	uint64_t		 i;

	if ((uint64_t)dst->width != f->width ||
	    (uint64_t)dst->height != f->height)
		why = "a buffer not of the frame's size";
	else
		why = scr_items_ok(s, f->item, f->n);
	if (why != NULL) {
		scr_add_whole(f);
		return (why);
	}
	pixman_region32_copy(changed, &f->ring.current);
	for (i = 0; i < f->n; i++)
		if (f->item[i].kind == BUS_ITEM_SRC)
			scr_upload(s, &f->item[i], changed);
	pixman_region32_init(&age);
	wlr_damage_ring_rotate_buffer(&f->ring, dst, &age);
	if ((p = wlr_renderer_begin_buffer_pass(s->r, dst, NULL)) == NULL) {
		why = "no render pass";
		goto out;
	}
	/* What no item covers is black. */
	wlr_render_pass_add_rect(p, &(struct wlr_render_rect_options){
		.box = { 0, 0, (int)f->width, (int)f->height },
		.color = { 0, 0, 0, 1 },
		.clip = &age,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	for (i = 0; i < f->n; i++)
		scr_item(s, p, &f->item[i], &age);
	if (!wlr_render_pass_submit(p))
		why = "the render pass failed";
out:
	if (why != NULL)
		scr_add_whole(f);
	pixman_region32_fini(&age);
	return (why);
}
