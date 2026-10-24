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
 * wl_scene -- what dom0 sends the screen VM (doc/design-gfx-all-vm.md,
 * decision 4): an output's frame as the desktop tree's items, in render
 * order, each clipped to the output and in the frame's own pixels, after
 * the output's scale and transform, as wlroots' scene draws them
 * (types/scene/wlr_scene.c, scene_entry_render); and the frame's damage,
 * the boxes where its items differ from the last frame's, with each
 * source's own damage.  No wire, no state: the screen's link in
 * wl_session.c sends them.
 */

#ifndef _WL_SCENE_H_
#define _WL_SCENE_H_

#include <stddef.h>
#include <stdint.h>

#include <pixman.h>
#include <wayland-server-protocol.h>	/* enum wl_output_transform */

#include "lib/libbus/bus_msg.h"

struct wlr_scene_tree;
struct wlr_scene_buffer;

/* An output as wlroots' scene sees it when it draws one frame. */
struct scene_view {
	int			 lx, ly;	/* its box in the layout */
	int			 width, height;	/* the mode: the frame's */
	float			 scale;
	enum wl_output_transform transform;
};

/*
 * A buffer node's source id, nonzero, or 0 to leave it out; *damage, if
 * the source changed since the last frame, its own damage in buffer
 * coordinates, else left empty.
 */
typedef uint32_t (*scene_src_fn)(struct wlr_scene_buffer *,
	    pixman_region32_t *damage, void *);

/*
 * The items of tree on view, at most max, in item, each one's node in
 * who, and their count.  An item whose box is outside the view, one
 * under opaque items above it, and a buffer src gives 0 are left out.
 * *over is set when more items were there than max: the topmost are
 * left out.  *srcdmg is the sources' damage in frame pixels.
 */
size_t	scene_items(struct wlr_scene_tree *, const struct scene_view *,
	    scene_src_fn, void *, struct bus_scene_item *, const void **who,
	    size_t max, int *over, pixman_region32_t *srcdmg);

/*
 * The damage of a frame of n items after one of on items (old NULL: the
 * first, the whole), with srcdmg, the sources' own: at most
 * BUS_SCENE_DAMAGE boxes in out, their extents when more, and their
 * count; 0 is the whole frame, as SCENE's n says; -1, nothing changed.
 * An item of the same node in the same place whose source is another
 * buffer (a swapchain's next) is the same item: its source's damage
 * says what changed.
 */
int	scene_damage(const struct bus_scene_item *old, const void **owho,
	    size_t on, const struct bus_scene_item *item, const void **who,
	    size_t n, const pixman_region32_t *srcdmg,
	    const struct scene_view *, struct bus_buf_rect *out);

#endif /* _WL_SCENE_H_ */
