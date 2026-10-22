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

#ifndef _SCREEN_DRAW_H_
#define _SCREEN_DRAW_H_

/*
 * The screen's scene executor (doc/design-gfx-all-vm.md,
 * decision 4): the sources dom0 names, each one texture, and each
 * output's frame, its SCENE_ITEMS gathered in order and drawn at its
 * SCENE with wlroots' render pass.  No bus and no GPU of its own: the
 * screen (screen.c) reads the messages and owns the buffers drawn into;
 * test_screen_draw runs it on wlroots' pixman renderer.
 *
 * Every message is checked whole before anything is kept: its fields
 * (bus_msg_validate_*), then what it names against what is held.  A
 * SCENE whose items did not all come, in order, under its sequence
 * number, or that names an id not held or a box outside its source, is
 * refused whole: the last good SCENE stays, and the next one taken is
 * drawn whole, for its damage is against the one refused.  Each frame
 * buffer is drawn only where it changed since it was last drawn
 * (wlr_damage_ring: its buffer age).
 *
 * A rectangle's color is RGBA, 16 bits each, red highest, already
 * multiplied by its alpha, as wlroots' scene draws a rectangle.
 */

#include <stdint.h>

#include <pixman.h>
#include <wlr/types/wlr_damage_ring.h>

#include "lib/libbus/bus_msg.h"

struct wlr_buffer;
struct wlr_renderer;
struct wlr_texture;

/* The sources the screen holds (the design's SCENE_SRC_MAX). */
#define SCR_SRC_MAX	256

struct scr_src {
	uint32_t		 id;	/* 0: free */
	int			 shm;	/* shared memory: uploaded at its damage */
	uint32_t		 width, height;
	struct wlr_buffer	*buf;	/* shared memory's, mapped read-only */
	struct wlr_texture	*tex;
};

struct scr {
	struct wlr_renderer	*r;
	struct scr_src		 src[SCR_SRC_MAX];
};

/* One output's frame. */
struct scr_frame {
	uint64_t		 width, height;
	/* The SCENE_ITEMS gathered: seq 0, none; bad, one refused. */
	uint64_t		 in_seq, in_n;
	int			 in_bad;
	struct bus_scene_item	 in[BUS_SCENE_ITEMS_MAX];
	/* The last good SCENE: seq 0, none yet. */
	uint64_t		 seq, n;
	struct bus_scene_item	 item[BUS_SCENE_ITEMS_MAX];
	int			 whole;	/* the next SCENE taken is whole */
	struct wlr_damage_ring	 ring;
};

void		 scr_init(struct scr *s, struct wlr_renderer *r);
void		 scr_fini(struct scr *s);
/*
 * SRC_ADD sa, fd its dma-buf or its memfd opened read-only, taken
 * either way: NULL, held; else why not.
 */
const char	*scr_src_add(struct scr *s, const struct bus_src_add *sa,
		    int fd);
const char	*scr_src_drop(struct scr *s, const struct bus_src_drop *sd);

/* A frame of w by h, nothing to draw yet; and its end. */
void		 scr_frame_init(struct scr_frame *f, uint64_t w, uint64_t h);
void		 scr_frame_fini(struct scr_frame *f);
/* SCENE_ITEMS gathered: NULL; else why it was not. */
const char	*scr_items(struct scr_frame *f,
		    const struct bus_scene_items *si);
/* SCENE: NULL, the frame's last good SCENE now; else why not. */
const char	*scr_scene(struct scr *s, struct scr_frame *f,
		    const struct bus_scene *sc);
/*
 * The last good SCENE drawn into dst, of the frame's size, where it
 * changed since dst was last drawn; changed, initialised, is set to
 * what changed since the frame was last drawn at all.  NULL, drawn;
 * else why not, and every buffer is drawn whole next.
 */
const char	*scr_draw(struct scr *s, struct scr_frame *f,
		    struct wlr_buffer *dst, pixman_region32_t *changed);
/*
 * What of an item's source box a shared-memory source uploads when
 * changed, in the frame, changed: into d, initialised.
 */
void		 scr_item_damage(const struct bus_scene_item *it,
		    const pixman_region32_t *changed, pixman_region32_t *d);

#endif /* _SCREEN_DRAW_H_ */
