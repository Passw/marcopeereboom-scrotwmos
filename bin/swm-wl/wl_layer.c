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
 * wlr-layer-shell-v1 support for the scrotwmos Wayland backend.
 *
 * Handles layer shell surfaces (panels, notifications, wallpapers,
 * screen lockers) using the wlroots scene graph layer surface helper.
 *
 * Four layers in z-order (bottom to top):
 *   BACKGROUND (0) - wallpaper
 *   BOTTOM     (1) - panels below windows
 *   TOP        (2) - bars (waybar, yambar), notifications
 *   OVERLAY    (3) - screen lockers, on-screen keyboards
 *
 * The scene graph helper wlr_scene_layer_surface_v1_configure() handles
 * all anchoring, sizing, positioning, and exclusive zone computation.
 *
 * Layer surfaces are tracked in a linked list (layer_surface_list) rather
 * than via scene node data pointers.  This avoids type confusion with
 * wl_win_from_node() in main.c, which casts node.data to wl_win *.
 */

#include "wl.h"

#include "lib/libbus/bus_msg.h"

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- Layer scene trees (one per layer, created by main.c) ---------------- */

struct wlr_scene_tree	*layer_trees[4];

/*
 * A session's surfaces arrive over the bus, which carries the layer as
 * a number and cannot include this header.  The two enumerations are
 * the same one, so index layer_trees[] with either.
 */
_Static_assert(BUS_CREATE_LAYER_OF(
    BUS_CREATE_LAYER_SET(ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND)) == 0 &&
    BUS_CREATE_LAYER_OF(
    BUS_CREATE_LAYER_SET(ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM)) == 1 &&
    BUS_CREATE_LAYER_OF(
    BUS_CREATE_LAYER_SET(ZWLR_LAYER_SHELL_V1_LAYER_TOP)) == 2 &&
    BUS_CREATE_LAYER_OF(
    BUS_CREATE_LAYER_SET(ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)) == 3,
    "the bus layer numbers are the layer-shell protocol's own");

/* --- Layer shell global -------------------------------------------------- */

static struct wlr_layer_shell_v1	*layer_shell;
static struct wl_listener		 new_layer_surface_listener;

/* --- Per-surface state --------------------------------------------------- */

struct layer_surface {
	struct wlr_layer_surface_v1		*wlr_layer_surface;
	struct wlr_scene_layer_surface_v1	*scene_layer;

	struct wl_listener	commit;
	struct wl_listener	map;
	struct wl_listener	unmap;
	struct wl_listener	destroy;
	struct wl_listener	new_popup;

	bool			mapped;
	enum zwlr_layer_shell_v1_layer	current_layer;

	struct wl_list		link;	/* layer_surface_list */
};

/*
 * All layer surfaces, tracked in a linked list.
 * Used by layer_arrange() to iterate surfaces without relying on
 * scene node data pointers (which would conflict with wl_win node data).
 */
static struct wl_list	layer_surface_list;

/* --- Forward declarations ------------------------------------------------ */

static void	layer_surface_commit(struct wl_listener *, void *);
static void	layer_surface_map(struct wl_listener *, void *);
static void	layer_surface_unmap(struct wl_listener *, void *);
static void	layer_surface_destroy(struct wl_listener *, void *);
static void	layer_surface_new_popup(struct wl_listener *, void *);
static void	layer_arrange(struct wlr_output *);

/* --- Helpers ------------------------------------------------------------- */

/*
 * The output a layer surface with no output assigned (client passed
 * NULL) should land on: the focused region's output, so a launcher
 * (wmenu on MOD+p) opened from screen 2 appears on screen 2, not on
 * screen 1.  Falls back to the first output when there is no focus yet.
 */
static struct wlr_output *
first_output(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (s->r_focus != NULL && WL_REGION(s->r_focus)->output != NULL)
		return (WL_REGION(s->r_focus)->output);

	r = TAILQ_FIRST(&s->rl);
	if (r == NULL)
		return (NULL);

	return (WL_REGION(r)->output);
}

/*
 * Compute the full area and usable area for an output, then configure
 * all layer surfaces on that output in the correct order.  Updates the
 * usable area which is then applied to the region for tiling.
 *
 * Iterates the layer_surface_list grouped by layer (0-3) so exclusive
 * zones stack correctly: BACKGROUND, BOTTOM, TOP, OVERLAY.
 */
static void
layer_arrange(struct wlr_output *output)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r, *wr_iter;
	struct wlr_box		 full_area;
	struct wlr_box		 usable_area;
	struct layer_surface	*ls;
	int			 layer;

	if (output == NULL)
		return;

	/*
	 * Find the region backing this output; its g is the output's box
	 * in LAYOUT (global scene) coordinates, reliably set at region
	 * creation.  Layer-surface scene nodes are positioned in global
	 * coordinates, so a surface on a second output at layout x=1920
	 * must be configured against a box at x=1920 -- against (0,0) it
	 * renders at the layout origin and straddles the two screens.
	 */
	r = NULL;
	TAILQ_FOREACH(wr_iter, &s->rl, entry) {
		if (WL_REGION(wr_iter)->output == output) {
			r = wr_iter;
			break;
		}
	}
	if (r == NULL)
		return;

	full_area.x = r->g.x;
	full_area.y = r->g.y;
	full_area.width = (int)r->g.w;
	full_area.height = (int)r->g.h;
	usable_area = full_area;

	/*
	 * Configure all layer surfaces in layer order.
	 * wlr_scene_layer_surface_v1_configure() handles positioning,
	 * sizing based on anchors, and exclusive zone reservation.
	 * It updates usable_area in place.
	 */
	for (layer = 0; layer < 4; layer++) {
		wl_list_for_each(ls, &layer_surface_list, link) {
			if (ls->wlr_layer_surface->output != output)
				continue;
			if ((int)ls->current_layer != layer)
				continue;
			if (!ls->wlr_layer_surface->initialized)
				continue;

			wlr_scene_layer_surface_v1_configure(ls->scene_layer,
			    &full_area, &usable_area);
		}
	}

	/*
	 * usable_area is already in global coordinates (full_area came from
	 * the region's global geometry).  Clamp width/height to 0 before
	 * casting: exclusive zones can make the usable area negative.
	 */
	r->g_usable.x = usable_area.x;
	r->g_usable.y = usable_area.y;
	r->g_usable.w = usable_area.width > 0 ? (uint32_t)usable_area.width : 0;
	r->g_usable.h = usable_area.height > 0 ? (uint32_t)usable_area.height : 0;
}

/* --- Event handlers ------------------------------------------------------ */

/*
 * Handle surface commits.  On initial commit, configure the surface
 * using the scene graph helper.  On subsequent commits where the
 * surface needs reconfiguration, reconfigure and rearrange.
 */
static void
layer_surface_commit(struct wl_listener *listener, void *data)
{
	struct layer_surface		*ls;
	struct wlr_layer_surface_v1	*wlr_ls;
	enum zwlr_layer_shell_v1_layer	 new_layer;

	(void)data;

	ls = wl_container_of(listener, ls, commit);
	wlr_ls = ls->wlr_layer_surface;

	if (!wlr_ls->initialized)
		return;

	/*
	 * Check if the surface changed layers between commits.
	 * If so, reparent the scene tree to the correct layer.
	 */
	new_layer = wlr_ls->current.layer;
	if (new_layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
		new_layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;

	if (new_layer != ls->current_layer) {
		wlr_scene_node_reparent(&ls->scene_layer->tree->node,
		    layer_trees[new_layer]);
		ls->current_layer = new_layer;
	}

	/*
	 * Rearrange on the initial commit, before the first configure is
	 * acked, or when the commit changed the layer state: the
	 * wlr-layer-shell-v1 protocol lets a client change its size,
	 * anchors, margins or exclusive zone in any commit, and
	 * current.committed says which it did.  Not on a commit that only
	 * brought a new buffer: arranging sends a configure, and a client
	 * that draws on each configure (wmenu does) answers it with
	 * another commit, so a mapped surface configured on every commit
	 * never stops.  With a client that keeps its old buffers, each
	 * round holds one more descriptor in the compositor, until it
	 * reaches its fd limit, refuses the next wl_shm pool and the
	 * client dies of the protocol error.  Map and unmap arrange in
	 * their own handlers.
	 */
	if (wlr_ls->initial_commit || !wlr_ls->configured ||
	    wlr_ls->current.committed != 0) {
		layer_arrange(wlr_ls->output);
		do_stack();
	}
}

/*
 * Handle surface map: surface is now visible and ready for display.
 */
static void
layer_surface_map(struct wl_listener *listener, void *data)
{
	struct layer_surface		*ls;
	struct wlr_layer_surface_v1	*wlr_ls;

	(void)data;

	ls = wl_container_of(listener, ls, map);
	wlr_ls = ls->wlr_layer_surface;
	ls->mapped = true;

	/* Rearrange to account for exclusive zones. */
	layer_arrange(wlr_ls->output);
	do_stack();

	/*
	 * EXCLUSIVE: the keyboard to the surface that holds it now,
	 * this one unless one above it does (layer_give_keyboard).  Not
	 * while the dom0 owns the input: the lock surface, or a dead
	 * end, has the keyboard exclusively; seat_give_back gives it
	 * after.
	 */
	if (wlr_ls->current.keyboard_interactive ==
	    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE)
		(void)layer_give_keyboard();
}

/*
 * Handle surface unmap: surface is no longer visible.
 */
static void
layer_surface_unmap(struct wl_listener *listener, void *data)
{
	struct layer_surface		*ls;
	struct wlr_layer_surface_v1	*wlr_ls;

	(void)data;

	ls = wl_container_of(listener, ls, unmap);
	wlr_ls = ls->wlr_layer_surface;
	ls->mapped = false;

	/* Rearrange to release exclusive zones. */
	layer_arrange(wlr_ls->output);
	do_stack();

	/*
	 * An exclusive keyboard surface gone gives the seat back: to
	 * another that holds it, else to the focus, else to what the
	 * workspace shown now would focus -- it may have changed under
	 * the surface, and focus_view refused all of it meanwhile.
	 */
	if (wlr_ls->current.keyboard_interactive ==
	    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE)
		seat_give_back();
}

/*
 * Handle surface destruction: clean up listeners and free state.
 */
static void
layer_surface_destroy(struct wl_listener *listener, void *data)
{
	struct layer_surface	*ls;

	(void)data;

	ls = wl_container_of(listener, ls, destroy);

	wl_list_remove(&ls->commit.link);
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->unmap.link);
	wl_list_remove(&ls->destroy.link);
	wl_list_remove(&ls->new_popup.link);
	wl_list_remove(&ls->link);

	free(ls);
}

/*
 * Handle new popup on a layer surface.
 *
 * Popups inherit their parent scene tree via the XDG popup interface;
 * wlroots handles the scene graph integration automatically.
 */
static void
layer_surface_new_popup(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
}

/* --- New layer surface handler ------------------------------------------- */

static void
new_layer_surface_handler(struct wl_listener *listener, void *data)
{
	struct wlr_layer_surface_v1	*wlr_ls = data;
	struct layer_surface		*ls;
	struct wlr_scene_tree		*parent;
	enum zwlr_layer_shell_v1_layer	 layer;

	(void)listener;

	/* If no output specified, assign the first available output. */
	if (wlr_ls->output == NULL) {
		wlr_ls->output = first_output();
		if (wlr_ls->output == NULL) {
			warnx("layer_shell: no output available, "
			    "destroying surface");
			wlr_layer_surface_v1_destroy(wlr_ls);
			return;
		}
	}

	ls = calloc(1, sizeof(*ls));
	if (ls == NULL)
		err(1, "layer_shell: calloc");

	ls->wlr_layer_surface = wlr_ls;

	/* Select the scene tree for the requested layer. */
	layer = wlr_ls->pending.layer;
	if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
		layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
	parent = layer_trees[layer];
	ls->current_layer = layer;

	/*
	 * Create a scene layer surface node under the correct layer tree.
	 * This handles all sub-surface management automatically.
	 *
	 * Do NOT set scene node data on the layer surface tree.
	 * wl_win_from_node() in main.c casts node.data to wl_win *;
	 * setting it here would cause type confusion when the cursor
	 * lands on a layer surface.  Instead, we iterate the
	 * layer_surface_list in layer_arrange().
	 */
	ls->scene_layer = wlr_scene_layer_surface_v1_create(parent, wlr_ls);
	if (ls->scene_layer == NULL) {
		warnx("layer_shell: wlr_scene_layer_surface_v1_create failed");
		free(ls);
		wlr_layer_surface_v1_destroy(wlr_ls);
		return;
	}

	/* Wire up listeners. */
	ls->commit.notify = layer_surface_commit;
	wl_signal_add(&wlr_ls->surface->events.commit, &ls->commit);

	ls->map.notify = layer_surface_map;
	wl_signal_add(&wlr_ls->surface->events.map, &ls->map);

	ls->unmap.notify = layer_surface_unmap;
	wl_signal_add(&wlr_ls->surface->events.unmap, &ls->unmap);

	ls->destroy.notify = layer_surface_destroy;
	wl_signal_add(&wlr_ls->events.destroy, &ls->destroy);

	ls->new_popup.notify = layer_surface_new_popup;
	wl_signal_add(&wlr_ls->events.new_popup, &ls->new_popup);

	/* Add to our tracking list. */
	wl_list_insert(&layer_surface_list, &ls->link);

	/*
	 * Do NOT arrange here — the surface has not done its initial
	 * commit yet, so wlr_scene_layer_surface_v1_configure() will
	 * assert(!initialized).  The first commit triggers
	 * layer_surface_commit() which calls layer_arrange().
	 */
}

/* --- Public API ---------------------------------------------------------- */

void
layer_setup(struct wl_display *display)
{
	wl_list_init(&layer_surface_list);

	layer_shell = wlr_layer_shell_v1_create(display, 4);
	if (layer_shell == NULL)
		errx(1, "wlr_layer_shell_v1_create failed");

	new_layer_surface_listener.notify = new_layer_surface_handler;
	wl_signal_add(&layer_shell->events.new_surface,
	    &new_layer_surface_listener);
}

/*
 * The layer surface that holds the keyboard: the topmost mapped one that
 * asked for it exclusively, the newest on a tie (the list is newest
 * first).  Only on TOP and OVERLAY: below them the protocol makes
 * EXCLUSIVE the same as ON_DEMAND.  NULL when none, or while the dom0
 * owns the input.
 */
static struct layer_surface *
layer_kbd_owner(void)
{
	struct layer_surface	*ls, *top = NULL;

	if (dom0_owns_input())
		return (NULL);
	wl_list_for_each(ls, &layer_surface_list, link) {
		if (!ls->mapped ||
		    ls->current_layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP ||
		    ls->wlr_layer_surface->current.keyboard_interactive !=
		    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE)
			continue;
		if (top == NULL || ls->current_layer > top->current_layer)
			top = ls;
	}
	return (top);
}

/*
 * A layer surface holds the keyboard (a launcher, wmenu on MOD+p): no
 * window takes it until the surface unmaps.  A window that maps under
 * it, the pointer crossing one, a workspace switch: focus_view refuses
 * them all, as it does for a session's launcher (win_kbd_exclusive).
 */
bool
layer_holds_keyboard(void)
{
	return (layer_kbd_owner() != NULL);
}

/*
 * The keyboard back to the layer surface that holds it (layer_kbd_owner),
 * before any window, when the seat is given back (seat_give_back): a
 * launcher up when a band, the lock or a dead end came has it again
 * after, and one that mapped meanwhile (layer_surface_map refused it)
 * gets it.  1 when one took it; 0 when none, or while the dom0 still
 * owns the input.
 */
int
layer_give_keyboard(void)
{
	struct layer_surface	*top;
	struct wlr_keyboard	*kb;

	if ((top = layer_kbd_owner()) == NULL)
		return (0);
	/*
	 * Past any grab, as focus_view sets it: an open menu's grab
	 * ignores an enter (xdg_keyboard_grab_enter), and a launcher
	 * opened over another program's menu had no keys, while
	 * focus_view refused every window that could take them.
	 */
	if ((kb = wlr_seat_get_keyboard(seat)) != NULL)
		wlr_seat_keyboard_enter(seat,
		    top->wlr_layer_surface->surface, kb->keycodes,
		    kb->num_keycodes, &kb->modifiers);
	return (1);
}

/*
 * Close all layer surfaces bound to a dying output.
 * Called from output_destroy_handler in main.c BEFORE the output is freed.
 * Destroying the wlr_layer_surface triggers the destroy listener, which
 * removes the layer_surface from our list and frees it.
 */
void
layer_close_for_output(struct wlr_output *output)
{
	struct layer_surface	*ls, *tmp;

	wl_list_for_each_safe(ls, tmp, &layer_surface_list, link) {
		if (ls->wlr_layer_surface->output == output)
			wlr_layer_surface_v1_destroy(ls->wlr_layer_surface);
	}
}

void
layer_cleanup(void)
{
	struct layer_surface	*ls, *tmp;

	/* Destroy any surviving layer surfaces. */
	wl_list_for_each_safe(ls, tmp, &layer_surface_list, link) {
		wlr_layer_surface_v1_destroy(ls->wlr_layer_surface);
	}

	if (layer_shell != NULL) {
		wl_list_remove(&new_layer_surface_listener.link);
		layer_shell = NULL;
	}
}

void
layer_arrange_all(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	TAILQ_FOREACH(r, &s->rl, entry)
		layer_arrange(WL_REGION(r)->output);
}
