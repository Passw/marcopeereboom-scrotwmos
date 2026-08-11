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
 * Wayland backend status bar.
 *
 * Renders a solid-color rectangle as the bar background using the wlroots
 * scene graph API.  Text rendering is deferred to a future pass; for now
 * the bar reserves screen space so swm_stack() tiles windows correctly.
 *
 * swm_stack() already adjusts the tiling geometry for bar_height when
 * bar_enabled && ws->bar_enabled, so this file only manages the visual
 * rect and its position/visibility.
 */

#include "wl.h"

/* Bar background default color: dark gray, fully opaque. */
#define BAR_COLOR_R	0.1f
#define BAR_COLOR_G	0.1f
#define BAR_COLOR_B	0.1f
#define BAR_COLOR_A	1.0f

/* Default bar height when libswm hasn't set one yet. */
#define BAR_HEIGHT_DEFAULT	24

/* --- Static state -------------------------------------------------------- */

static struct wlr_scene_rect	*bar_rect;
static struct wlr_scene_tree	*bar_tree;

/* --- Internal helpers ---------------------------------------------------- */

/*
 * Reposition and resize the bar rect to match the current output geometry.
 */
static void
bar_reposition(void)
{
	extern bool	bar_at_bottom;
	extern int	bar_height;
	struct swm_region	*r;
	int			 y;

	if (bar_rect == NULL)
		return;

	r = wscr.base.r;
	if (r == NULL)
		return;

	wlr_scene_rect_set_size(bar_rect, WIDTH(r), bar_height);

	if (bar_at_bottom)
		y = Y(r) + HEIGHT(r) - bar_height;
	else
		y = Y(r);

	wlr_scene_node_set_position(&bar_tree->node, X(r), y);
}

/* --- Public API ---------------------------------------------------------- */

void
bar_setup(struct wlr_scene_tree *root)
{
	extern bool	bar_enabled;
	extern int	bar_height;
	float		color[4];

	/* Set bar_height if libswm left it at zero. */
	if (bar_height == 0)
		bar_height = BAR_HEIGHT_DEFAULT;

	/* Create a scene subtree for the bar so it layers above tiles. */
	bar_tree = wlr_scene_tree_create(root);
	if (bar_tree == NULL)
		errx(1, "bar_setup: wlr_scene_tree_create");

	color[0] = BAR_COLOR_R;
	color[1] = BAR_COLOR_G;
	color[2] = BAR_COLOR_B;
	color[3] = BAR_COLOR_A;

	bar_rect = wlr_scene_rect_create(bar_tree, 1, bar_height, color);
	if (bar_rect == NULL)
		errx(1, "bar_setup: wlr_scene_rect_create");

	wlr_scene_node_raise_to_top(&bar_tree->node);

	bar_reposition();

	if (!bar_enabled)
		wlr_scene_node_set_enabled(&bar_tree->node, false);
}

void
bar_update(void)
{
	extern bool	bar_enabled;

	if (bar_rect == NULL)
		return;

	if (!bar_enabled) {
		wlr_scene_node_set_enabled(&bar_tree->node, false);
		return;
	}

	wlr_scene_node_set_enabled(&bar_tree->node, true);
	bar_reposition();
}

void
bar_toggle(void)
{
	extern bool	bar_enabled;

	bar_enabled = !bar_enabled;
	bar_update();

	/* Retile windows to reclaim or yield bar space. */
	do_stack();
}

void
bar_cleanup(void)
{
	if (bar_tree != NULL) {
		wlr_scene_node_destroy(&bar_tree->node);
		bar_tree = NULL;
		bar_rect = NULL;
	}
}
