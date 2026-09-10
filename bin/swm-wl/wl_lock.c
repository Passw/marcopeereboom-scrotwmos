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
 * ext-session-lock-v1 support for the scrotwmos Wayland backend.
 *
 * Handles screen locking via the ext-session-lock-v1 protocol (used by
 * swaylock, waylock, etc.).  When a lock client connects:
 *
 * 1. All normal scene trees (tile, fullscreen, bar, layer shells) are hidden.
 * 2. A dedicated lock_tree (topmost layer) is enabled.
 * 3. Black fallback rects cover all outputs immediately (before send_locked).
 * 4. Lock surfaces are created for each output and rendered in the
 *    lock_tree, hiding the fallback rects on map.
 * 5. All keyboard and pointer input is routed exclusively to the
 *    lock surface; no compositor keybindings are processed.
 *
 * Safety invariant: the compositor never unlocks on its own.  If the
 * lock client crashes (destroy without explicit unlock), the fallback
 * rects re-enable and the session stays locked.
 */

#include "wl.h"

#include <err.h>
#include <stdlib.h>
#include <string.h>

/* --- Module state -------------------------------------------------------- */

struct wlr_scene_tree			*lock_tree;

static struct wlr_session_lock_manager_v1 *lock_mgr;
static struct wlr_session_lock_v1	*current_lock;
static bool				 locked;

static struct wl_listener		 new_lock_listener;
static struct wl_listener		 mgr_destroy_listener;
static struct wl_listener		 lock_unlock_listener;
static struct wl_listener		 lock_new_surface_listener;
static struct wl_listener		 lock_destroy_listener;

struct lock_output {
	struct wlr_output		*output;	/* output we cover */
	struct wlr_session_lock_surface_v1 *lock_surface;
	struct wlr_scene_tree		*scene_tree;
	struct wlr_scene_rect		*fallback_rect;
	struct wl_listener		 surface_map;
	struct wl_listener		 surface_destroy;
	struct wl_listener		 output_destroy;
	struct wl_list			 link;
};

static struct wl_list			 lock_outputs;

/* Solid black for lock fallback. */
static const float			 black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

/* --- Forward declarations ------------------------------------------------ */

static void	lock_output_destroy_handler(struct wl_listener *, void *);

/* --- Helpers ------------------------------------------------------------- */

bool
session_locked(void)
{
	return (locked);
}

/*
 * Hide normal compositor trees; show lock layer.
 * Must hide ALL scene layers below lock_tree: tile, fullscreen,
 * all four layer-shell trees, and the bar (via bar_toggle or
 * direct node disable).
 */
static void
lock_hide_normal(void)
{
	int	i;

	wlr_scene_node_set_enabled(&tile_tree->node, false);
	wlr_scene_node_set_enabled(&fullscreen_tree->node, false);
	wlr_scene_node_set_enabled(&or_tree->node, false);
	for (i = 0; i < 4; i++)
		wlr_scene_node_set_enabled(&layer_trees[i]->node, false);
	bar_lock_hide();
	wlr_scene_node_set_enabled(&lock_tree->node, true);

	end_interactive();
	deactivate_constraint();
	deactivate_kb_shortcuts_inhibitor();

	/*
	 * Clear keyboard focus so keystrokes between lock activation
	 * and lock surface map do not reach the previously focused
	 * application window.
	 */
	wlr_seat_keyboard_notify_clear_focus(seat);
}

/*
 * Restore normal compositor trees; hide lock layer.
 */
static void
lock_show_normal(void)
{
	int	i;

	wlr_scene_node_set_enabled(&tile_tree->node, true);
	wlr_scene_node_set_enabled(&fullscreen_tree->node, true);
	wlr_scene_node_set_enabled(&or_tree->node, true);
	for (i = 0; i < 4; i++)
		wlr_scene_node_set_enabled(&layer_trees[i]->node, true);
	bar_lock_show();
	wlr_scene_node_set_enabled(&lock_tree->node, false);
}

/*
 * Find a lock_output by its wlr_output.
 * Uses the direct output pointer, not lock_surface->output,
 * so hotplug lock_outputs (with lock_surface == NULL) are found.
 */
static struct lock_output *
lock_output_find(struct wlr_output *output)
{
	struct lock_output	*lo;

	wl_list_for_each(lo, &lock_outputs, link) {
		if (lo->output == output)
			return (lo);
	}
	return (NULL);
}

/*
 * Destroy a single lock_output and clean up its listeners.
 */
static void
lock_output_destroy(struct lock_output *lo)
{
	wl_list_remove(&lo->surface_map.link);
	wl_list_remove(&lo->surface_destroy.link);
	wl_list_remove(&lo->output_destroy.link);
	wl_list_remove(&lo->link);

	if (lo->scene_tree != NULL)
		wlr_scene_node_destroy(&lo->scene_tree->node);

	free(lo);
}

/*
 * Destroy all lock_outputs.
 */
static void
lock_outputs_destroy_all(void)
{
	struct lock_output	*lo, *tmp;

	wl_list_for_each_safe(lo, tmp, &lock_outputs, link)
		lock_output_destroy(lo);
}

/*
 * Remove the per-lock event listeners if they are wired.
 * Safe to call even when no lock is active (lists are init'd).
 */
static void
lock_remove_per_lock_listeners(void)
{
	wl_list_remove(&lock_unlock_listener.link);
	wl_list_remove(&lock_new_surface_listener.link);
	wl_list_remove(&lock_destroy_listener.link);
	wl_list_init(&lock_unlock_listener.link);
	wl_list_init(&lock_new_surface_listener.link);
	wl_list_init(&lock_destroy_listener.link);
}

/*
 * Create a solid black fallback rect covering the output.
 * Used when the lock client crashes.  Stays enabled (visible)
 * until the lock surface maps and hides it.
 */
static void
lock_create_fallback(struct lock_output *lo, uint32_t w, uint32_t h)
{
	if (lo->fallback_rect != NULL)
		return;

	lo->fallback_rect = wlr_scene_rect_create(lo->scene_tree,
	    (int)w, (int)h, black);
	if (lo->fallback_rect == NULL)
		warnx("lock_create_fallback: wlr_scene_rect_create failed");
}

/*
 * Create fallback-covered lock_outputs for all connected outputs.
 * Called from new_lock_handler before send_locked to ensure all
 * outputs are covered by solid black before the client is told
 * the session is locked.
 */
static void
lock_cover_all_outputs(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;
	struct wl_region	*wr;

	TAILQ_FOREACH(r, &s->rl, entry) {
		struct lock_output	*lo;
		struct wlr_box		 box;
		int			 w, h;

		wr = WL_REGION(r);
		if (wr->output == NULL)
			continue;

		/* Skip if already covered. */
		if (lock_output_find(wr->output) != NULL)
			continue;

		lo = calloc(1, sizeof(*lo));
		if (lo == NULL)
			err(1, "calloc lock_output");

		lo->output = wr->output;
		lo->lock_surface = NULL;

		lo->scene_tree = wlr_scene_tree_create(lock_tree);
		if (lo->scene_tree == NULL) {
			warnx("lock_cover_all_outputs: "
			    "wlr_scene_tree_create failed");
			free(lo);
			continue;
		}

		wlr_output_layout_get_box(output_layout, wr->output, &box);
		wlr_scene_node_set_position(&lo->scene_tree->node,
		    box.x, box.y);

		wlr_output_effective_resolution(wr->output, &w, &h);
		lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);

		/* Listeners: no lock surface yet. */
		wl_list_init(&lo->surface_map.link);
		wl_list_init(&lo->surface_destroy.link);

		lo->output_destroy.notify = lock_output_destroy_handler;
		wl_signal_add(&wr->output->events.destroy,
		    &lo->output_destroy);

		wl_list_insert(&lock_outputs, &lo->link);
	}
}

/* --- Lock surface listeners ---------------------------------------------- */

static void
lock_surface_map_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;
	struct wlr_keyboard	*kb;

	(void)data;
	lo = wl_container_of(listener, lo, surface_map);

	/*
	 * The lock surface is now mapped.  Hide the fallback rect
	 * so the real lock surface shows through.
	 */
	if (lo->fallback_rect != NULL)
		wlr_scene_node_set_enabled(&lo->fallback_rect->node, false);

	/*
	 * Route keyboard input to the lock surface so password
	 * keystrokes reach the lock client, not the previously
	 * focused window.
	 */
	kb = wlr_seat_get_keyboard(seat);
	if (kb != NULL)
		wlr_seat_keyboard_notify_enter(seat,
		    lo->lock_surface->surface,
		    kb->keycodes, kb->num_keycodes, &kb->modifiers);
}

/*
 * A surface for the keyboard to go to while the screen is locked, or
 * NULL when nothing is locked or nothing has mapped yet.
 *
 * The lock surface takes the keyboard when it maps, but only if a
 * keyboard exists at that moment -- and one need not.  A headless
 * compositor has none until a virtual keyboard connects, and a real
 * one can be locked before a hotplugged keyboard arrives.  Whoever
 * finds a keyboard later has to know where it belongs, and while the
 * screen is locked that is here and nowhere else.
 */
struct wlr_surface *
lock_focus_surface(void)
{
	struct lock_output	*lo;

	if (!locked)
		return (NULL);

	wl_list_for_each(lo, &lock_outputs, link)
		if (lo->lock_surface != NULL &&
		    lo->lock_surface->surface != NULL &&
		    lo->lock_surface->surface->mapped)
			return (lo->lock_surface->surface);

	return (NULL);
}

static void
lock_surface_destroy_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;

	(void)data;
	lo = wl_container_of(listener, lo, surface_destroy);

	if (locked) {
		struct wlr_box	box;
		int		w, h;

		/*
		 * Lock surface destroyed while still locked (client
		 * crash).  The subsurface tree may self-destruct when
		 * the underlying wlr_surface is destroyed (resource
		 * destruction order is not guaranteed on client crash),
		 * so do NOT access scene_tree or fallback_rect from the
		 * old subsurface tree.  Create a fresh plain tree with
		 * a new fallback rect.
		 */
		lo->lock_surface = NULL;
		lo->scene_tree = NULL;
		lo->fallback_rect = NULL;
		wl_list_remove(&lo->surface_map.link);
		wl_list_remove(&lo->surface_destroy.link);
		wl_list_init(&lo->surface_map.link);
		wl_list_init(&lo->surface_destroy.link);

		lo->scene_tree = wlr_scene_tree_create(lock_tree);
		if (lo->scene_tree != NULL && lo->output != NULL) {
			wlr_output_layout_get_box(output_layout,
			    lo->output, &box);
			wlr_scene_node_set_position(&lo->scene_tree->node,
			    box.x, box.y);
			wlr_output_effective_resolution(lo->output, &w, &h);
			lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);
		}
		return;
	}

	lock_output_destroy(lo);
}

static void
lock_output_destroy_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;

	(void)data;
	lo = wl_container_of(listener, lo, output_destroy);

	lock_output_destroy(lo);
}

/* --- Lock new_surface handler -------------------------------------------- */

static void
lock_new_surface_handler(struct wl_listener *listener, void *data)
{
	struct wlr_session_lock_surface_v1 *lock_surface = data;
	struct lock_output	*lo;
	int			 w, h;

	(void)listener;

	/*
	 * Check if we already have a lock_output for this output
	 * (pre-created in lock_cover_all_outputs or via hotplug).
	 * If so, re-use it; otherwise allocate a new one.
	 */
	lo = lock_output_find(lock_surface->output);
	if (lo != NULL) {
		struct wlr_scene_tree	*new_tree;

		/*
		 * Re-use existing lock_output.  Create the new subsurface
		 * tree BEFORE destroying the old one so that if creation
		 * fails, the old tree (with its fallback rect) stays in
		 * place keeping the output covered.
		 */
		lo->lock_surface = lock_surface;
		new_tree = wlr_scene_subsurface_tree_create(lock_tree,
		    lock_surface->surface);
		if (new_tree == NULL) {
			warnx("lock: wlr_scene_subsurface_tree_create failed");
			/* Keep old scene_tree + fallback rect in place. */
			return;
		}

		if (lo->scene_tree != NULL)
			wlr_scene_node_destroy(&lo->scene_tree->node);

		lo->scene_tree = new_tree;
		lo->fallback_rect = NULL;
	} else {
		lo = calloc(1, sizeof(*lo));
		if (lo == NULL)
			err(1, "calloc lock_output");

		lo->output = lock_surface->output;
		lo->lock_surface = lock_surface;

		lo->scene_tree = wlr_scene_subsurface_tree_create(lock_tree,
		    lock_surface->surface);
		if (lo->scene_tree == NULL) {
			warnx("lock: wlr_scene_subsurface_tree_create failed");
			free(lo);
			return;
		}

		/*
		 * Initialize listener links so the common wl_list_remove
		 * calls below are safe (calloc zeros prev/next to NULL,
		 * which wl_list_remove would dereference).
		 */
		wl_list_init(&lo->surface_map.link);
		wl_list_init(&lo->surface_destroy.link);
		wl_list_init(&lo->output_destroy.link);

		wl_list_insert(&lock_outputs, &lo->link);
	}

	/* Position scene tree at the output's layout position. */
	{
		struct wlr_box	box;

		wlr_output_layout_get_box(output_layout,
		    lock_surface->output, &box);
		wlr_scene_node_set_position(&lo->scene_tree->node,
		    box.x, box.y);
	}

	/* Create a fallback rect in case the lock client crashes. */
	wlr_output_effective_resolution(lock_surface->output, &w, &h);
	lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);

	/*
	 * Fallback rect stays enabled (visible) until the lock surface
	 * maps.  The map handler hides it.  This ensures the output is
	 * always covered: if the client crashes before map, the fallback
	 * is still visible.
	 */

	/* Wire listeners (remove stale ones from hotplug pre-creation). */
	wl_list_remove(&lo->surface_map.link);
	wl_list_remove(&lo->surface_destroy.link);

	lo->surface_map.notify = lock_surface_map_handler;
	wl_signal_add(&lock_surface->surface->events.map, &lo->surface_map);

	lo->surface_destroy.notify = lock_surface_destroy_handler;
	wl_signal_add(&lock_surface->events.destroy, &lo->surface_destroy);

	/*
	 * Re-wire output_destroy if this was a fresh allocation
	 * (hotplug case already has it wired).
	 */
	wl_list_remove(&lo->output_destroy.link);
	lo->output_destroy.notify = lock_output_destroy_handler;
	wl_signal_add(&lock_surface->output->events.destroy,
	    &lo->output_destroy);

	/* Configure the lock surface to cover the output. */
	wlr_session_lock_surface_v1_configure(lock_surface,
	    (uint32_t)w, (uint32_t)h);
}

/* --- Lock unlock / destroy handlers -------------------------------------- */

static void
lock_unlock_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	locked = false;
	lock_outputs_destroy_all();

	lock_show_normal();

	lock_remove_per_lock_listeners();

	wlr_session_lock_v1_destroy(current_lock);
	current_lock = NULL;

	/* Restore normal stacking and focus. */
	do_stack();

	/* Restore keyboard focus to the previously focused window. */
	if (wscr.base.focus != NULL)
		focus_view(WL_WIN(wscr.base.focus));
}

static void
lock_destroy_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	lock_remove_per_lock_listeners();

	current_lock = NULL;

	/*
	 * Lock client crashed without calling unlock.
	 * Stay locked.  The fallback rects in each lock_output remain
	 * visible.  Show them now in case the lock surface was mapped.
	 */
	if (locked) {
		struct lock_output	*lo;

		warnx("lock client destroyed without unlock; staying locked");
		wl_list_for_each(lo, &lock_outputs, link) {
			if (lo->fallback_rect != NULL)
				wlr_scene_node_set_enabled(
				    &lo->fallback_rect->node, true);
		}
	}
}

/* --- Lock new_lock handler ----------------------------------------------- */

static void
new_lock_handler(struct wl_listener *listener, void *data)
{
	struct wlr_session_lock_v1	*lock = data;

	(void)listener;

	/* Reject if already locked. */
	if (current_lock != NULL) {
		wlr_session_lock_v1_destroy(lock);
		return;
	}

	current_lock = lock;
	locked = true;

	lock_hide_normal();

	/*
	 * Create black fallback rects for all connected outputs
	 * BEFORE telling the client the session is locked.
	 * This satisfies the protocol requirement that all outputs
	 * are covered before send_locked.
	 */
	lock_cover_all_outputs();

	/* Wire lock event listeners. */
	lock_unlock_listener.notify = lock_unlock_handler;
	wl_signal_add(&lock->events.unlock, &lock_unlock_listener);

	lock_new_surface_listener.notify = lock_new_surface_handler;
	wl_signal_add(&lock->events.new_surface, &lock_new_surface_listener);

	lock_destroy_listener.notify = lock_destroy_handler;
	wl_signal_add(&lock->events.destroy, &lock_destroy_listener);

	/* Tell the client the session is locked. */
	wlr_session_lock_v1_send_locked(lock);
}

/* --- Lock manager destroy ------------------------------------------------ */

static void
mgr_destroy_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	wl_list_remove(&new_lock_listener.link);
	wl_list_remove(&mgr_destroy_listener.link);
	wl_list_init(&new_lock_listener.link);
	wl_list_init(&mgr_destroy_listener.link);

	lock_mgr = NULL;
}

/* --- Public API ---------------------------------------------------------- */

/*
 * Initialize the session lock manager.
 * Called from main() after scene graph setup.
 */
void
lock_setup(struct wl_display *dpy)
{
	wl_list_init(&lock_outputs);
	wl_list_init(&lock_unlock_listener.link);
	wl_list_init(&lock_new_surface_listener.link);
	wl_list_init(&lock_destroy_listener.link);

	lock_mgr = wlr_session_lock_manager_v1_create(dpy);
	if (lock_mgr == NULL)
		errx(1, "wlr_session_lock_manager_v1_create failed");

	new_lock_listener.notify = new_lock_handler;
	wl_signal_add(&lock_mgr->events.new_lock, &new_lock_listener);

	mgr_destroy_listener.notify = mgr_destroy_handler;
	wl_signal_add(&lock_mgr->events.destroy, &mgr_destroy_listener);
}

/*
 * Cleanup session lock state.
 * Called from main() during shutdown.
 */
void
lock_cleanup(void)
{
	lock_outputs_destroy_all();

	/* Remove per-lock listeners if a lock is active. */
	lock_remove_per_lock_listeners();

	if (lock_mgr != NULL) {
		wl_list_remove(&new_lock_listener.link);
		wl_list_remove(&mgr_destroy_listener.link);
	}

	current_lock = NULL;
	locked = false;
}

/*
 * Handle output hotplug while locked: create a fallback-covered lock
 * output for the new display.  The lock client should notice the new
 * output and create a lock surface via new_surface; until then, the
 * fallback rect covers the output in solid black.
 */
void
lock_new_output(struct wlr_output *output)
{
	struct lock_output	*lo;
	int			 w, h;
	struct wlr_box		 box;

	if (!locked || current_lock == NULL)
		return;

	/* Already have a lock_output for this output. */
	if (lock_output_find(output) != NULL)
		return;

	lo = calloc(1, sizeof(*lo));
	if (lo == NULL)
		err(1, "calloc lock_output");

	lo->output = output;
	lo->lock_surface = NULL;
	lo->scene_tree = wlr_scene_tree_create(lock_tree);
	if (lo->scene_tree == NULL) {
		warnx("lock_new_output: wlr_scene_tree_create failed");
		free(lo);
		return;
	}

	wlr_output_layout_get_box(output_layout, output, &box);
	wlr_scene_node_set_position(&lo->scene_tree->node, box.x, box.y);

	wlr_output_effective_resolution(output, &w, &h);
	lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);

	/* No lock surface yet; initialize listeners to safe empty state. */
	wl_list_init(&lo->surface_map.link);
	wl_list_init(&lo->surface_destroy.link);

	lo->output_destroy.notify = lock_output_destroy_handler;
	wl_signal_add(&output->events.destroy, &lo->output_destroy);

	wl_list_insert(&lock_outputs, &lo->link);
}
