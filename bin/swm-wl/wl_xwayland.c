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
 * XWayland support for the scrotwmos Wayland backend.
 *
 * Handles X11 clients running under XWayland: surface lifecycle,
 * geometry management, and integration with the libswm tiling engine.
 *
 * Required main.c changes for integration:
 *   1. Store wlr_compositor_create() return value in a local variable.
 *   2. Call xwayland_setup(wl_dpy, compositor) after seat creation.
 *   3. Call xwayland_cleanup() before wl_display_destroy().
 *   4. Make do_stack() and focus_view() non-static (prototypes in wl.h).
 *   5. Make do_stack() type-aware: check ww->is_xwayland and call
 *      wlr_xwayland_surface_configure() instead of wlr_xdg_toplevel_set_size
 *      + wlr_xdg_toplevel_set_tiled for XWayland windows.
 *   6. Make focus_view() type-aware: use wl_win_surface() for surface
 *      access, wlr_xwayland_surface_activate() for XWayland activation
 *      instead of wlr_xdg_toplevel_set_activated().
 *   7. Make action_close_win() type-aware: call
 *      wlr_xwayland_surface_close() for XWayland windows.
 */

#include "wl.h"

/* wl.h no longer pulls the X11 stack in (it is cordoned here); this is
 * the one file that includes it and defines the xwl_* ops. */
#include <wlr/xwayland.h>
#include <xcb/xcb.h>

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- Globals ------------------------------------------------------------- */

struct wlr_xwayland		*xwayland;

static struct wl_listener	 xwayland_ready_listener;
static struct wl_listener	 xwayland_new_surface_listener;

static uint64_t			 xw_next_handle = 0x80000000;

/* --- Forward declarations ------------------------------------------------ */

static void	xwayland_surface_associate(struct wl_listener *, void *);
static void	xwayland_surface_dissociate(struct wl_listener *, void *);
static void	xwayland_surface_destroy(struct wl_listener *, void *);
static void	xwayland_surface_map(struct wl_listener *, void *);
static void	xwayland_surface_unmap(struct wl_listener *, void *);
static void	xwayland_surface_request_configure(struct wl_listener *, void *);
static void	xwayland_surface_set_title(struct wl_listener *, void *);
static void	xwayland_surface_set_class(struct wl_listener *, void *);
static void	xwayland_surface_set_hints(struct wl_listener *, void *);
static void	xwayland_surface_set_override_redirect(struct wl_listener *,
		    void *);

/* --- Helpers ------------------------------------------------------------- */

/*
 * Map X11 _NET_WM_WINDOW_TYPE to SWM_WT_* flags.
 */
static uint32_t
xwayland_win_type(struct wlr_xwayland_surface *xsurface)
{
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG))
		return (SWM_WT_DIALOG);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY))
		return (SWM_WT_UTILITY);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR))
		return (SWM_WT_TOOLBAR);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH))
		return (SWM_WT_SPLASH);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK))
		return (SWM_WT_DOCK);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION))
		return (SWM_WT_NOTIFICATION);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DESKTOP))
		return (SWM_WT_DESKTOP);
	return (SWM_WT_NORMAL);
}

/*
 * Determine if an XWayland surface should float.
 * Dialogs, transients, override_redirect, modals, utilities, splashes,
 * toolbars, and fixed-size windows all float.
 */
static bool
xwayland_should_float(struct wlr_xwayland_surface *xsurface)
{
	if (xsurface->override_redirect)
		return (true);
	if (xsurface->parent != NULL)
		return (true);
	if (xsurface->modal)
		return (true);

	/* Fixed size: min == max. */
	if (xsurface->size_hints != NULL &&
	    (xsurface->size_hints->flags &
	    (XCB_ICCCM_SIZE_HINT_P_MIN_SIZE |
	    XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)) ==
	    (XCB_ICCCM_SIZE_HINT_P_MIN_SIZE |
	    XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
	    xsurface->size_hints->min_width ==
	    xsurface->size_hints->max_width &&
	    xsurface->size_hints->min_height ==
	    xsurface->size_hints->max_height)
		return (true);

	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG))
		return (true);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY))
		return (true);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH))
		return (true);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR))
		return (true);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK))
		return (true);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION))
		return (true);
	if (wlr_xwayland_surface_has_window_type(xsurface,
	    WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DESKTOP))
		return (true);

	return (false);
}

/*
 * Set ICCCM input model fields on the swm_win.
 */
static void
xwayland_set_input_model(struct wl_win *ww,
    struct wlr_xwayland_surface *xsurface)
{
	enum wlr_xwayland_icccm_input_model	model;

	model = wlr_xwayland_surface_icccm_input_model(xsurface);
	switch (model) {
	case WLR_ICCCM_INPUT_MODEL_NONE:
		ww->w.accepts_focus = false;
		ww->w.take_focus = false;
		break;
	case WLR_ICCCM_INPUT_MODEL_PASSIVE:
		ww->w.accepts_focus = true;
		ww->w.take_focus = false;
		break;
	case WLR_ICCCM_INPUT_MODEL_LOCAL:
		ww->w.accepts_focus = true;
		ww->w.take_focus = true;
		break;
	case WLR_ICCCM_INPUT_MODEL_GLOBAL:
		ww->w.accepts_focus = false;
		ww->w.take_focus = true;
		break;
	}
}

/* --- XWayland ready ------------------------------------------------------ */

static void
xwayland_ready_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	wlr_xwayland_set_seat(xwayland, seat);

	/*
	 * DISPLAY is not set here.  It is handed to each spawned child by
	 * spawn_export_display(), never written into the compositor's own
	 * env.
	 */
	warnx("XWayland ready on %s", xwayland->display_name);

	/* XWayland is accepting connections; run queued autorun commands. */
	run_deferred_autoruns();
}

/* --- Forward declarations for handlers registered below ------------------ */

static void	xwayland_surface_set_size_hints(struct wl_listener *, void *);
static void	xw_request_fullscreen_handler(struct wl_listener *, void *);
static void	xw_request_maximize_handler(struct wl_listener *, void *);
static void	xw_request_minimize_handler(struct wl_listener *, void *);
static void	xw_request_activate_handler(struct wl_listener *, void *);

/* --- New XWayland surface ------------------------------------------------ */

static void
xwayland_new_surface_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xwayland_surface	*xsurface = data;
	struct wl_win			*ww;

	(void)listener;

	ww = calloc(1, sizeof(*ww));
	if (ww == NULL)
		err(1, "calloc wl_win (xwayland)");
	ww->spawn_ws = -1;

	ww->xwayland_surface = xsurface;
	ww->is_xwayland = true;
	ww->w.handle = ++xw_next_handle;

	/* Surface lifecycle: associate binds the wlr_surface. */
	ww->associate.notify = xwayland_surface_associate;
	wl_signal_add(&xsurface->events.associate, &ww->associate);

	ww->dissociate.notify = xwayland_surface_dissociate;
	wl_signal_add(&xsurface->events.dissociate, &ww->dissociate);

	ww->destroy.notify = xwayland_surface_destroy;
	wl_signal_add(&xsurface->events.destroy, &ww->destroy);

	/* Configure requests can arrive before map. */
	ww->request_configure.notify = xwayland_surface_request_configure;
	wl_signal_add(&xsurface->events.request_configure,
	    &ww->request_configure);

	/* Property change notifications. */
	ww->set_title.notify = xwayland_surface_set_title;
	wl_signal_add(&xsurface->events.set_title, &ww->set_title);

	ww->set_class.notify = xwayland_surface_set_class;
	wl_signal_add(&xsurface->events.set_class, &ww->set_class);

	ww->set_hints.notify = xwayland_surface_set_hints;
	wl_signal_add(&xsurface->events.set_hints, &ww->set_hints);

	ww->set_size_hints.notify = xwayland_surface_set_size_hints;
	wl_signal_add(&xsurface->events.set_size_hints,
	    &ww->set_size_hints);

	ww->set_override_redirect.notify =
	    xwayland_surface_set_override_redirect;
	wl_signal_add(&xsurface->events.set_override_redirect,
	    &ww->set_override_redirect);

	/* EWMH state-change requests from X11 clients. */
	ww->xw_request_fullscreen.notify = xw_request_fullscreen_handler;
	wl_signal_add(&xsurface->events.request_fullscreen,
	    &ww->xw_request_fullscreen);

	ww->xw_request_maximize.notify = xw_request_maximize_handler;
	wl_signal_add(&xsurface->events.request_maximize,
	    &ww->xw_request_maximize);

	ww->xw_request_minimize.notify = xw_request_minimize_handler;
	wl_signal_add(&xsurface->events.request_minimize,
	    &ww->xw_request_minimize);

	ww->xw_request_activate.notify = xw_request_activate_handler;
	wl_signal_add(&xsurface->events.request_activate,
	    &ww->xw_request_activate);
}

/* --- Associate / dissociate ---------------------------------------------- */

/*
 * Associate: the wlr_surface is now valid.
 * Set up map/unmap listeners on the underlying wlr_surface.
 */
static void
xwayland_surface_associate(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, associate);

	ww->map.notify = xwayland_surface_map;
	wl_signal_add(&ww->xwayland_surface->surface->events.map, &ww->map);

	ww->unmap.notify = xwayland_surface_unmap;
	wl_signal_add(&ww->xwayland_surface->surface->events.unmap,
	    &ww->unmap);
}

/*
 * Dissociate: the wlr_surface is no longer valid.
 * Remove map/unmap listeners added in associate.
 */
static void
xwayland_surface_dissociate(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, dissociate);

	wl_list_remove(&ww->map.link);
	wl_list_remove(&ww->unmap.link);
}

/* --- Surface map --------------------------------------------------------- */

static void
xwayland_surface_map(struct wl_listener *listener, void *data)
{
	struct wl_win			*ww;
	struct wlr_xwayland_surface	*xsurface;
	struct swm_screen		*s = &wscr.base;
	struct swm_workspace		*ws;

	(void)data;
	ww = wl_container_of(listener, ww, map);
	xsurface = ww->xwayland_surface;

	ww->w.mapped = true;
	ww->w.main = &ww->w;
	ww->w.can_delete = true;

	/*
	 * Seed g from XWayland geometry; matches spectrwm's
	 * xcb_get_geometry in manage_window.
	 */
	ww->w.g.x = xsurface->x;
	ww->w.g.y = xsurface->y;
	ww->w.g.w = xsurface->width > 0 ? xsurface->width : 1;
	ww->w.g.h = xsurface->height > 0 ? xsurface->height : 1;
	ww->w.g_float = ww->w.g;
	ww->w.g_floatref_root = true;
	ww->w.g_float_xy_valid = false;

	/* ICCCM input model. */
	xwayland_set_input_model(ww, xsurface);

	/* Fill class/instance/title from X11 properties. */
	free(ww->w.class_name);
	ww->w.class_name = strdupsafe(xsurface->class);
	free(ww->w.instance_name);
	ww->w.instance_name = strdupsafe(xsurface->instance);
	free(ww->w.win_name);
	ww->w.win_name = strdupsafe(xsurface->title);

	/* Determine window type. */
	ww->w.type = xwayland_win_type(xsurface);

	/*
	 * Override-redirect windows are unmanaged.
	 * Show them at their requested position; do not tile.
	 */
	if (xsurface->override_redirect) {
		ww->scene_tree = wlr_scene_subsurface_tree_create(
		    or_tree, xsurface->surface);
		if (ww->scene_tree == NULL) {
			ww->w.mapped = false;
			return;
		}
		ww->scene_tree->node.data = ww;
		wlr_scene_node_set_position(&ww->scene_tree->node,
		    xsurface->x, xsurface->y);
		wlr_scene_node_set_enabled(&ww->scene_tree->node, true);
		wlr_scene_node_raise_to_top(&ww->scene_tree->node);

		if (!dom0_owns_input() &&
		    wlr_xwayland_surface_override_redirect_wants_focus(
		    xsurface)) {
			struct wlr_keyboard	*kb;

			deactivate_constraint();
			deactivate_kb_shortcuts_inhibitor();

			/*
			 * Deactivate the previously focused managed window
			 * so it does not retain focused border / activated
			 * state while the OR popup has keyboard focus.
			 */
			if (s->focus != NULL) {
				struct wl_win	*prev = WL_WIN(s->focus);

				if (prev->w.mapped) {
					if (prev->is_xwayland)
						wlr_xwayland_surface_activate(
						    prev->xwayland_surface,
						    false);
					else if (prev->toplevel != NULL &&
					    prev->toplevel->base != NULL &&
					    prev->toplevel->base->initialized)
						wlr_xdg_toplevel_set_activated(
						    prev->toplevel, false);
				}
				if (prev->scene_tree != NULL)
					border_update(prev, false);
			}

			wlr_xwayland_surface_activate(xsurface, true);
			kb = wlr_seat_get_keyboard(seat);
			if (kb != NULL)
				wlr_seat_keyboard_notify_enter(seat,
				    xsurface->surface, kb->keycodes,
				    kb->num_keycodes, &kb->modifiers);
		}
		/* OR windows skip do_stack(); recheck pointer here. */
		recheck_pointer_focus();
		return;
	}

	/* Match configured quirks by class/instance/name/type. */
	win_apply_quirks(&ww->w);

	/* Floating quirk for dialogs, transients, fixed-size. */
	if (xwayland_should_float(xsurface)) {
		ww->w.quirks |= SWM_Q_FLOAT;
		ww->w.ewmh_flags |= SWM_F_ABOVE;
	}

	if (s->r_focus == NULL || s->r_focus->ws == NULL) {
		warnx("xwayland surface mapped with no active output");
		ww->w.mapped = false;
		return;
	}

	ws = s->r_focus->ws;
	ww->w.ws = ws;
	ww->w.s = s;

	/* Insert into workspace winlist and managed list. */
	TAILQ_INSERT_TAIL(&ws->winlist, &ww->w, entry);
	TAILQ_INSERT_TAIL(&s->managed, &ww->w, manage_entry);
	s->managed_count++;

	/* Insert into focus MRU and priority lists. */
	if (s->focus != NULL) {
		struct swm_win	*fw = TAILQ_FIRST(&s->fl);
		if (fw != NULL)
			TAILQ_INSERT_AFTER(&s->fl, fw, &ww->w, focus_entry);
		else
			TAILQ_INSERT_HEAD(&s->fl, &ww->w, focus_entry);
		fw = TAILQ_FIRST(&s->priority);
		if (fw != NULL)
			TAILQ_INSERT_AFTER(&s->priority, fw, &ww->w,
			    priority_entry);
		else
			TAILQ_INSERT_HEAD(&s->priority, &ww->w,
			    priority_entry);
	} else {
		TAILQ_INSERT_HEAD(&s->fl, &ww->w, focus_entry);
		TAILQ_INSERT_HEAD(&s->priority, &ww->w, priority_entry);
	}

	/* Scene tree for the raw wlr_surface. */
	ww->scene_tree = wlr_scene_subsurface_tree_create(tile_tree,
	    xsurface->surface);
	if (ww->scene_tree == NULL) {
		TAILQ_REMOVE(&ws->winlist, &ww->w, entry);
		TAILQ_REMOVE(&s->fl, &ww->w, focus_entry);
		TAILQ_REMOVE(&s->priority, &ww->w, priority_entry);
		TAILQ_REMOVE(&s->managed, &ww->w, manage_entry);
		s->managed_count--;
		ww->w.ws = NULL;
		ww->w.mapped = false;
		do_stack();
		return;
	}
	ww->scene_tree->node.data = ww;
	border_create(ww);
	ftl_create_handle(ww);

	do_stack();
	if (!session_locked() && ww->w.accepts_focus &&
	    win_focus_on_map(&ww->w))
		focus_view(ww);

	/* SWM_Q_ICONIFY: minimize on map through the normal path. */
	if (ww->w.quirks & SWM_Q_ICONIFY)
		request_win_state(ww, WIN_REQ_MINIMIZE, true);
}

/* --- Surface unmap ------------------------------------------------------- */

static void
xwayland_surface_unmap(struct wl_listener *listener, void *data)
{
	struct wl_win		*ww;
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*next;

	(void)data;
	ww = wl_container_of(listener, ww, unmap);

	ww->w.mapped = false;

	ftl_destroy_handle(ww);

	/* Cancel interactive move/resize if this window is being grabbed. */
	if (grab_win == ww)
		end_interactive();

	/* Tear down scene tree (borders are children, so NULL them). */
	if (ww->scene_tree != NULL) {
		int	i;
		for (i = 0; i < 4; i++)
			ww->border[i] = NULL;
		wlr_scene_node_destroy(&ww->scene_tree->node);
		ww->scene_tree = NULL;
	}

	/*
	 * Reset cursor to default.  The exiting client may have set a
	 * custom cursor surface via request_set_cursor; that surface is
	 * destroyed with the client, leaving the cursor invisible.
	 */
	wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");

	/*
	 * Override-redirect: not in any lists.
	 * Restore keyboard to the previously focused managed window --
	 * never while locked: the keyboard is the lock screen's, and a
	 * tooltip closing under the lock would hand it, and the password
	 * typed next, to the window behind (as the map side, above, is
	 * gated the same way).  A dead end holds the seat the same way
	 * (dom0_owns_input).
	 */
	if (ww->w.ws == NULL) {
		if (!dom0_owns_input() && s->focus != NULL) {
			struct wl_win		*fw = WL_WIN(s->focus);
			struct wlr_keyboard	*kb;
			struct wlr_surface	*surf;

			kb = wlr_seat_get_keyboard(seat);
			surf = wl_win_surface(fw);
			if (kb != NULL && surf != NULL)
				wlr_seat_keyboard_notify_enter(seat,
				    surf, kb->keycodes,
				    kb->num_keycodes, &kb->modifiers);

			/* Reactivate constraint/relay on the managed window. */
			if (surf != NULL)
				relay_handle_focus_change(surf);
		}
		return;
	}

	kill_refs(&ww->w);

	/* Remove from iconified list if present. */
	if (HIDDEN(&ww->w)) {
		TAILQ_REMOVE(&s->iconified, &ww->w, iconify_entry);
		ww->w.ewmh_flags &= ~SWM_F_HIDDEN;
	}

	/* Focus the next window if this was focused. */
	if (s->focus == &ww->w) {
		next = get_focus_other(&ww->w);
		/*
		 * The window is about to be freed, so the seat must
		 * leave it whether or not the next one can take it.
		 */
		if (next == NULL || !focus_view(WL_WIN(next))) {
			ww->w.ws->focus = NULL;
			ww->w.ws->focus_raise = NULL;
			unfocus_current();
		}
	}

	TAILQ_REMOVE(&ww->w.ws->winlist, &ww->w, entry);
	TAILQ_REMOVE(&s->fl, &ww->w, focus_entry);
	TAILQ_REMOVE(&s->priority, &ww->w, priority_entry);
	TAILQ_REMOVE(&s->managed, &ww->w, manage_entry);
	s->managed_count--;

	ww->w.ws = NULL;

	do_stack();
}

/* --- Surface destroy ----------------------------------------------------- */

static void
xwayland_surface_destroy(struct wl_listener *listener, void *data)
{
	struct wl_win		*ww;
	struct swm_screen	*s = &wscr.base;

	(void)data;
	ww = wl_container_of(listener, ww, destroy);

	/* Cancel interactive grab if this window is being grabbed. */
	if (grab_win == ww)
		end_interactive();

	ftl_destroy_handle(ww);

	/*
	 * Handle destroy-without-prior-unmap (e.g., XWayland crash,
	 * compositor shutdown via xwayland_cleanup).
	 */
	if (ww->w.ws != NULL) {
		kill_refs(&ww->w);

		if (s->focus == &ww->w) {
			struct swm_win	*next;

			next = get_focus_other(&ww->w);
			/*
			 * The window is about to be freed, so the seat
			 * must leave it whether or not the next one can
			 * take it.
			 */
			if (next == NULL || !focus_view(WL_WIN(next))) {
				ww->w.ws->focus = NULL;
				ww->w.ws->focus_raise = NULL;
				unfocus_current();
			}
		}
		if (HIDDEN(&ww->w))
			TAILQ_REMOVE(&s->iconified, &ww->w, iconify_entry);
		TAILQ_REMOVE(&ww->w.ws->winlist, &ww->w, entry);
		TAILQ_REMOVE(&s->fl, &ww->w, focus_entry);
		TAILQ_REMOVE(&s->priority, &ww->w, priority_entry);
		TAILQ_REMOVE(&s->managed, &ww->w, manage_entry);
		s->managed_count--;
	}

	/* Destroy scene tree (borders are children). */
	if (ww->scene_tree != NULL) {
		int	i;
		for (i = 0; i < 4; i++)
			ww->border[i] = NULL;
		wlr_scene_node_destroy(&ww->scene_tree->node);
		ww->scene_tree = NULL;
	}

	wl_list_remove(&ww->associate.link);
	wl_list_remove(&ww->dissociate.link);
	wl_list_remove(&ww->destroy.link);
	wl_list_remove(&ww->request_configure.link);
	wl_list_remove(&ww->set_title.link);
	wl_list_remove(&ww->set_class.link);
	wl_list_remove(&ww->set_hints.link);
	wl_list_remove(&ww->set_size_hints.link);
	wl_list_remove(&ww->set_override_redirect.link);
	wl_list_remove(&ww->xw_request_fullscreen.link);
	wl_list_remove(&ww->xw_request_maximize.link);
	wl_list_remove(&ww->xw_request_minimize.link);
	wl_list_remove(&ww->xw_request_activate.link);

	kill_refs(&ww->w);

	free(ww->w.win_name);
	free(ww->w.class_name);
	free(ww->w.instance_name);
	free(ww);
}

/* --- Request configure --------------------------------------------------- */

static void
xwayland_surface_request_configure(struct wl_listener *listener, void *data)
{
	struct wl_win				*ww;
	struct wlr_xwayland_surface_configure_event *ev = data;

	ww = wl_container_of(listener, ww, request_configure);

	/*
	 * Unmanaged (OR) and floating windows: honor the request.
	 * Tiled windows: send back our computed geometry.
	 */
	if (ww->w.ws == NULL || (ww->w.quirks & SWM_Q_FLOAT) ||
	    win_floating(&ww->w)) {
		wlr_xwayland_surface_configure(ww->xwayland_surface,
		    ev->x, ev->y, ev->width, ev->height);
		if (ww->scene_tree != NULL)
			wlr_scene_node_set_position(&ww->scene_tree->node,
			    ev->x, ev->y);
	} else if (ww->w.g.w > 0 && ww->w.g.h > 0) {
		/* Tiled: deny and send back tiled geometry. */
		wlr_xwayland_surface_configure(ww->xwayland_surface,
		    ww->w.g.x, ww->w.g.y, ww->w.g.w, ww->w.g.h);
	} else {
		/* No geometry computed yet; allow initial size. */
		wlr_xwayland_surface_configure(ww->xwayland_surface,
		    ev->x, ev->y, ev->width, ev->height);
	}
}

/* --- Property changes ---------------------------------------------------- */

static void
xwayland_surface_set_title(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, set_title);

	free(ww->w.win_name);
	ww->w.win_name = strdupsafe(ww->xwayland_surface->title);
	ftl_update_title(ww);
	bar_update();
}

static void
xwayland_surface_set_class(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, set_class);

	free(ww->w.class_name);
	ww->w.class_name = strdupsafe(ww->xwayland_surface->class);
	free(ww->w.instance_name);
	ww->w.instance_name = strdupsafe(ww->xwayland_surface->instance);
	ftl_update_app_id(ww);
	bar_update();
}

/*
 * WM_HINTS changed: track ICCCM urgency (XUrgencyHint, bit 256) so
 * win_urgent() picks it up for the bar and focus_urgent.
 */
static void
xwayland_surface_set_hints(struct wl_listener *listener, void *data)
{
	struct wl_win			*ww;
	struct wlr_xwayland_surface	*xsurface;
	bool				 urgent;

	(void)data;
	ww = wl_container_of(listener, ww, set_hints);
	xsurface = ww->xwayland_surface;

	/* Refresh input model; WM_HINTS.input may have changed. */
	xwayland_set_input_model(ww, xsurface);

	urgent = xsurface->hints != NULL &&
	    (xsurface->hints->flags & XCB_ICCCM_WM_HINT_X_URGENCY) != 0;

	if (ww->w.urgent == urgent)
		return;

	ww->w.urgent = urgent;
	bar_update();
}

/* --- WM_NORMAL_HINTS (size hints) changed -------------------------------- */

static void
xwayland_surface_set_size_hints(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, set_size_hints);

	/* Re-evaluate float status: min == max means fixed-size. */
	if (ww->w.ws != NULL && xwayland_should_float(ww->xwayland_surface)) {
		ww->w.quirks |= SWM_Q_FLOAT;
		ww->w.ewmh_flags |= SWM_F_ABOVE;
	}

	do_stack();
}

/* --- XWayland EWMH request handlers -------------------------------------- */

/*
 * X11 client requests fullscreen via _NET_WM_STATE.
 */
static void
xw_request_fullscreen_handler(struct wl_listener *listener, void *data)
{
	struct wl_win		*ww;
	struct swm_screen	*s = &wscr.base;

	(void)data;
	ww = wl_container_of(listener, ww, xw_request_fullscreen);

	if (!ww->w.mapped || session_locked())
		return;

	if (s->focus != &ww->w)
		focus_view(ww);
	action_fullscreen_toggle();
}

/*
 * X11 client requests maximize via _NET_WM_STATE.
 */
static void
xw_request_maximize_handler(struct wl_listener *listener, void *data)
{
	struct wl_win		*ww;
	struct swm_screen	*s = &wscr.base;

	(void)data;
	ww = wl_container_of(listener, ww, xw_request_maximize);

	if (!ww->w.mapped || session_locked())
		return;

	if (s->focus != &ww->w)
		focus_view(ww);
	action_maximize_toggle();
}

/*
 * X11 client requests minimize (iconify) via _NET_WM_STATE or
 * WM_CHANGE_STATE ClientMessage.
 */
static void
xw_request_minimize_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xwayland_minimize_event	*ev = data;
	struct wl_win				*ww;
	struct swm_screen			*s = &wscr.base;
	struct swm_win				*next;

	ww = wl_container_of(listener, ww, xw_request_minimize);

	if (!ww->w.mapped || session_locked())
		return;

	if (ev->minimize && !HIDDEN(&ww->w)) {
		ww->w.ewmh_flags |= SWM_F_HIDDEN;
		if (ww->scene_tree != NULL)
			wlr_scene_node_set_enabled(
			    &ww->scene_tree->node, false);
		TAILQ_INSERT_TAIL(&s->iconified, &ww->w, iconify_entry);
		if (ww->ftl_handle != NULL)
			wlr_foreign_toplevel_handle_v1_set_minimized(
			    ww->ftl_handle, true);

		if (s->focus == &ww->w) {
			next = get_focus_other(&ww->w);
			if (next == NULL || !focus_view(WL_WIN(next)))
				unfocus_current();
		}
	} else if (!ev->minimize && HIDDEN(&ww->w)) {
		ww->w.ewmh_flags &= ~SWM_F_HIDDEN;
		TAILQ_REMOVE(&s->iconified, &ww->w, iconify_entry);
		if (ww->scene_tree != NULL)
			wlr_scene_node_set_enabled(
			    &ww->scene_tree->node, true);
		if (ww->ftl_handle != NULL)
			wlr_foreign_toplevel_handle_v1_set_minimized(
			    ww->ftl_handle, false);
		do_stack();
		focus_view(ww);
	}
}

/*
 * X11 client requests activation via _NET_ACTIVE_WINDOW.
 * Set demands-attention; do not steal focus.
 */
static void
xw_request_activate_handler(struct wl_listener *listener, void *data)
{
	struct wl_win		*ww;
	struct swm_screen	*s = &wscr.base;

	(void)data;
	ww = wl_container_of(listener, ww, xw_request_activate);

	if (!ww->w.mapped || session_locked())
		return;
	if (s->focus == &ww->w)
		return;

	/* SWM_Q_OBEYAPPFOCUSREQ: honor the request outright. */
	if (ww->w.quirks & SWM_Q_OBEYAPPFOCUSREQ) {
		if (HIDDEN(&ww->w))
			uniconify_win(&ww->w);
		focus_view(ww);
		return;
	}

	if (ww->w.quirks & SWM_Q_IGNOREURGENT)
		return;

	ww->w.ewmh_flags |= SWM_F_DEMANDS_ATTENTION;
	bar_update();
}

/* --- Override-redirect toggle -------------------------------------------- */

/*
 * Handle a client toggling override_redirect at runtime.
 * Java Swing and some GTK apps do this for combo-box popups.
 *
 * If transitioning managed → OR: remove from tiling lists, show unmanaged.
 * If transitioning OR → managed: insert into tiling, retile.
 */
static void
xwayland_surface_set_override_redirect(struct wl_listener *listener, void *data)
{
	struct wl_win			*ww;
	struct wlr_xwayland_surface	*xsurface;
	struct swm_screen		*s = &wscr.base;
	struct swm_win			*next;

	(void)data;
	ww = wl_container_of(listener, ww, set_override_redirect);
	xsurface = ww->xwayland_surface;

	/* Only care about mapped windows. */
	if (!ww->w.mapped)
		return;

	if (xsurface->override_redirect && ww->w.ws != NULL) {
		/*
		 * Managed → override-redirect.
		 * Remove from tiling and show unmanaged.
		 */
		ftl_destroy_handle(ww);
		ww->w.ewmh_flags &= ~(SWM_F_FULLSCREEN | SWM_F_MAXIMIZED);

		if (HIDDEN(&ww->w)) {
			TAILQ_REMOVE(&s->iconified, &ww->w, iconify_entry);
			ww->w.ewmh_flags &= ~SWM_F_HIDDEN;
		}

		if (s->focus == &ww->w) {
			next = get_focus_other(&ww->w);
			if (next == NULL || !focus_view(WL_WIN(next)))
				unfocus_current();
		}

		TAILQ_REMOVE(&ww->w.ws->winlist, &ww->w, entry);
		TAILQ_REMOVE(&s->fl, &ww->w, focus_entry);
		TAILQ_REMOVE(&s->priority, &ww->w, priority_entry);
		TAILQ_REMOVE(&s->managed, &ww->w, manage_entry);
		s->managed_count--;
		ww->w.ws = NULL;
		ww->w.s = NULL;

		/* Reparent scene tree to or_tree (above overlay, below lock). */
		if (ww->scene_tree != NULL) {
			wlr_scene_node_reparent(&ww->scene_tree->node,
			    or_tree);
			wlr_scene_node_set_position(&ww->scene_tree->node,
			    xsurface->x, xsurface->y);
			wlr_scene_node_raise_to_top(&ww->scene_tree->node);
		}

		/* Destroy borders on override-redirect windows. */
		{
			int	i;
			for (i = 0; i < 4; i++) {
				if (ww->border[i] != NULL) {
					wlr_scene_node_destroy(
					    &ww->border[i]->node);
					ww->border[i] = NULL;
				}
			}
		}

		do_stack();

	} else if (!xsurface->override_redirect && ww->w.ws == NULL) {
		/*
		 * Override-redirect → managed.
		 * Insert into tiling.
		 */
		struct swm_workspace	*ws;

		if (s->r_focus == NULL || s->r_focus->ws == NULL)
			return;

		ws = s->r_focus->ws;
		ww->w.ws = ws;
		ww->w.s = s;

		/* Refresh type, input model, and quirks from current state. */
		ww->w.type = xwayland_win_type(xsurface);
		xwayland_set_input_model(ww, xsurface);
		win_apply_quirks(&ww->w);
		if (xwayland_should_float(xsurface)) {
			ww->w.quirks |= SWM_Q_FLOAT;
			ww->w.ewmh_flags |= SWM_F_ABOVE;
		}

		TAILQ_INSERT_TAIL(&ws->winlist, &ww->w, entry);
		TAILQ_INSERT_TAIL(&s->managed, &ww->w, manage_entry);
		s->managed_count++;

		if (s->focus != NULL) {
			struct swm_win	*fw = TAILQ_FIRST(&s->fl);
			if (fw != NULL)
				TAILQ_INSERT_AFTER(&s->fl, fw, &ww->w,
				    focus_entry);
			else
				TAILQ_INSERT_HEAD(&s->fl, &ww->w,
				    focus_entry);
			fw = TAILQ_FIRST(&s->priority);
			if (fw != NULL)
				TAILQ_INSERT_AFTER(&s->priority, fw, &ww->w,
				    priority_entry);
			else
				TAILQ_INSERT_HEAD(&s->priority, &ww->w,
				    priority_entry);
		} else {
			TAILQ_INSERT_HEAD(&s->fl, &ww->w, focus_entry);
			TAILQ_INSERT_HEAD(&s->priority, &ww->w,
			    priority_entry);
		}

		/* Reparent scene tree to tile_tree. */
		if (ww->scene_tree != NULL) {
			int	i;
			wlr_scene_node_reparent(&ww->scene_tree->node,
			    tile_tree);
			/* Destroy old borders before creating new ones. */
			for (i = 0; i < 4; i++) {
				if (ww->border[i] != NULL) {
					wlr_scene_node_destroy(
					    &ww->border[i]->node);
					ww->border[i] = NULL;
				}
			}
			border_create(ww);
		}

		ftl_create_handle(ww);

		do_stack();
		if (ww->w.accepts_focus)
			focus_view(ww);
	}
}

/* --- Setup / cleanup ----------------------------------------------------- */

void
xwayland_setup(struct wl_display *display, struct wlr_compositor *compositor)
{
	xwayland = wlr_xwayland_create(display, compositor, false);
	if (xwayland == NULL) {
		warnx("failed to start XWayland");
		return;
	}

	xwayland_ready_listener.notify = xwayland_ready_handler;
	wl_signal_add(&xwayland->events.ready, &xwayland_ready_listener);

	xwayland_new_surface_listener.notify = xwayland_new_surface_handler;
	wl_signal_add(&xwayland->events.new_surface,
	    &xwayland_new_surface_listener);
}

void
xwayland_cleanup(void)
{
	if (xwayland != NULL) {
		wl_list_remove(&xwayland_ready_listener.link);
		wl_list_remove(&xwayland_new_surface_listener.link);
		wlr_xwayland_destroy(xwayland);
		xwayland = NULL;
	}
}

/* --- The cordoned XWayland window ops -------------------------------------
 *
 * main.c calls these (guarded by ww->is_xwayland) instead of touching
 * wlr_xwayland_* or xcb directly; wl_xwayland_stub.c provides no-op twins
 * for the dom0 build, which links no X11.  Declarations in wl.h.
 */
struct wlr_surface *
xwl_surface(struct wl_win *ww)
{
	if (ww->xwayland_surface == NULL)
		return (NULL);
	return (ww->xwayland_surface->surface);
}

void
xwl_activate(struct wl_win *ww, int activated)
{
	wlr_xwayland_surface_activate(ww->xwayland_surface, activated != 0);
}

void
xwl_configure(struct wl_win *ww, int x, int y, int w, int h)
{
	wlr_xwayland_surface_configure(ww->xwayland_surface, x, y, w, h);
}

void
xwl_close(struct wl_win *ww)
{
	wlr_xwayland_surface_close(ww->xwayland_surface);
}

void
xwl_kill(struct wl_win *ww)
{
	xcb_connection_t	*xcb_conn;

	xcb_conn = wlr_xwayland_get_xwm_connection(xwayland);
	if (xcb_conn != NULL) {
		xcb_kill_client(xcb_conn, ww->xwayland_surface->window_id);
		xcb_flush(xcb_conn);
	}
}

void
xwl_set_fullscreen(struct wl_win *ww, int on)
{
	wlr_xwayland_surface_set_fullscreen(ww->xwayland_surface, on != 0);
}

void
xwl_set_maximized(struct wl_win *ww, int on)
{
	wlr_xwayland_surface_set_maximized(ww->xwayland_surface,
	    on != 0, on != 0);
}

const char *
xwl_display_name(void)
{
	if (xwayland == NULL)
		return (NULL);
	return (xwayland->display_name);
}
