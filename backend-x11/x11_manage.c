/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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
 * Window lifecycle management for the X11 backend.
 *
 * This file contains the 13 core window management functions plus the
 * static helpers they depend on.  Functions are adapted from spectrwm.c
 * with the following type mapping:
 *
 *   spectrwm                   libswm / x11 backend
 *   --------                   --------------------
 *   struct ws_win              struct x11_win (embeds struct swm_win)
 *   win->id                    X11_WIN(win)->id
 *   win->frame                 X11_WIN(win)->frame
 *   win->transient_for         X11_WIN(win)->transient_for
 *   win->st                    X11_WIN(win)->st
 *   win->ch                    X11_WIN(win)->ch
 *   win->hints                 X11_WIN(win)->hints
 *   win->strut                 X11_WIN(win)->strut
 *   win->sh  (xcb_size_hints)  X11_WIN(win)->xcb_sh  (raw XCB)
 *                               + win->sh  (swm_size_hints, platform-agnostic)
 *   screens[i].foo             screens[i].base.foo  (swm_screen fields)
 *   screens[i].root            screens[i].root      (x11_screen fields)
 *   win->s->root               X11_SCREEN(win->s)->root
 *   EWMH_F_*                   SWM_F_*  (same values)
 *   struct workspace           struct swm_workspace
 *   workspace_tree             swm_workspace_tree
 */

#include "x11.h"

#include <errno.h>
#include <limits.h>

/* --- Config externs (migrate to swm_config access once the config
 * context is threaded through; see the transitional-extern pattern note
 * in x11_stacking.c's update_region_mapping()) ----------------------------- */

extern int		border_width;
extern int		workspace_limit;
extern bool		max_layout_maximize;
extern int		boundary_width;
extern int		spawn_position;
extern unsigned int	focus_mode;
extern int		maximized_unfocus;
extern int		fullscreen_unfocus;
extern bool		click_to_raise;

/* --- Forward declarations: functions not yet in x11.h -------------------- */

/* get_top_level_window() and find_screen_by_root() are only used within
 * this file (event-window resolution during manage_window()/grab_windows()),
 * so they stay static with file-local prototypes rather than growing an
 * x11.h declaration. */
static xcb_window_t	 get_top_level_window(xcb_window_t);
static struct swm_screen *find_screen_by_root(xcb_window_t);

/* find_main_window() is defined below (transient-chain resolution) but
 * kill_refs() -- earlier in this file -- needs it too; matches spectrwm.c
 * kill_refs()'s "w->main = find_main_window(w)" (spectrwm.c:6740). */
static struct swm_win	*find_main_window(struct swm_win *);

/* focus_window_region, region_under, get_pointer_region, etc.:
 * defined later in this file, prototyped in x11.h. */

/* =========================================================================
 * Static helpers
 * ========================================================================= */

/* --- Size hints translation ---------------------------------------------- */

/*
 * Translate XCB size hints to platform-agnostic swm_size_hints.
 * The flag bits intentionally use the same numeric values
 * (SWM_SH_* == XCB_ICCCM_SIZE_HINT_*), so flags copy directly.
 */
static void
xcb_sh_to_swm_sh(xcb_size_hints_t *xcb, struct swm_size_hints *sh)
{
	memset(sh, 0, sizeof(*sh));

	sh->flags = xcb->flags;
#ifdef HAVE_XCB_UTIL
	sh->x = xcb->x;
	sh->y = xcb->y;
	sh->width = xcb->width;
	sh->height = xcb->height;
	sh->min_width = xcb->min_width;
	sh->min_height = xcb->min_height;
	sh->max_width = xcb->max_width;
	sh->max_height = xcb->max_height;
	sh->width_inc = xcb->width_inc;
	sh->height_inc = xcb->height_inc;
	sh->min_aspect_num = xcb->min_aspect_num;
	sh->min_aspect_den = xcb->min_aspect_den;
	sh->max_aspect_num = xcb->max_aspect_num;
	sh->max_aspect_den = xcb->max_aspect_den;
	sh->base_width = xcb->base_width;
	sh->base_height = xcb->base_height;
	sh->win_gravity = xcb->win_gravity;
#endif
}

/* --- Trivial predicates -------------------------------------------------- */

bool
win_reparented(struct swm_win *win)
{
	return (X11_WIN(win)->frame != XCB_WINDOW_NONE);
}

uint8_t
win_gravity_from_sh(struct swm_win *win)
{
	if (SH_GRAVITY(win))
		return (win->sh.win_gravity);
	else
		return (XCB_GRAVITY_NORTH_WEST);
}

static bool
accepts_focus(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);

#ifdef HAVE_XCB_UTIL
	return (!(xw->hints.flags & XCB_ICCCM_WM_HINT_INPUT) ||
	    xw->hints.input);
#else
	(void)xw;
	return (true);
#endif
}

static bool
win_globallyactive(struct swm_win *win)
{
	return (!accepts_focus(win) && win->take_focus);
}

/* --- Color lookup -------------------------------------------------------- */

static struct swm_color *
getcolor(struct swm_screen *s, int c, int i)
{
	struct x11_screen	*xs = X11_SCREEN(s);

	if (c >= 0 && c < SWM_S_COLOR_MAX &&
	    xs->c[c].colors != NULL &&
	    i < xs->c[c].count && xs->c[c].colors[i])
		return (xs->c[c].colors[i]);

	/* Try fallbacks. */
	switch (c) {
	case SWM_S_COLOR_BAR_UNFOCUS:
	case SWM_S_COLOR_BAR_FREE:
		c = SWM_S_COLOR_BAR;
		break;
	case SWM_S_COLOR_BAR_SELECTED:
		c = SWM_S_COLOR_BAR_BORDER;
		break;
	case SWM_S_COLOR_BAR_FONT_UNFOCUS:
	case SWM_S_COLOR_BAR_FONT_FREE:
		c = SWM_S_COLOR_BAR_FONT;
		break;
	case SWM_S_COLOR_BAR_FONT_SELECTED:
		c = SWM_S_COLOR_BAR;
		break;
	case SWM_S_COLOR_FOCUS_MAXIMIZED:
		c = SWM_S_COLOR_FOCUS;
		break;
	case SWM_S_COLOR_UNFOCUS_MAXIMIZED:
		c = SWM_S_COLOR_UNFOCUS;
		break;
	case SWM_S_COLOR_URGENT_MAXIMIZED:
		c = SWM_S_COLOR_URGENT;
		if (i >= xs->c[c].count || xs->c[c].colors[i] == NULL)
			c = SWM_S_COLOR_UNFOCUS;
		break;
	case SWM_S_COLOR_FOCUS_MAXIMIZED_FREE:
		c = SWM_S_COLOR_FOCUS_FREE;
		break;
	case SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE:
		c = SWM_S_COLOR_UNFOCUS_FREE;
		break;
	case SWM_S_COLOR_URGENT_MAXIMIZED_FREE:
		c = SWM_S_COLOR_URGENT_FREE;
		if (i >= xs->c[c].count || xs->c[c].colors[i] == NULL)
			c = SWM_S_COLOR_UNFOCUS_FREE;
		break;
	case SWM_S_COLOR_URGENT:
		c = SWM_S_COLOR_UNFOCUS;
		break;
	case SWM_S_COLOR_URGENT_FREE:
		c = SWM_S_COLOR_UNFOCUS_FREE;
		break;
	default:
		DNPRINTF(SWM_D_BAR, "no fallback [%d][%d]\n", c, i);
		return (NULL);
	}

	if (c >= 0 && c < SWM_S_COLOR_MAX &&
	    xs->c[c].colors != NULL &&
	    i < xs->c[c].count && xs->c[c].colors[i])
		return (xs->c[c].colors[i]);

	DNPRINTF(SWM_D_BAR, "missing fallback [%d][%d]\n", c, i);
	return (NULL);
}

uint32_t
getcolorpixel(struct swm_screen *s, int c, int i)
{
	struct swm_color	*color;

	color = getcolor(s, c, i);
	if (color)
		return (color->pixel);

	return (0);
}

XftColor *
getcolorxft(struct swm_screen *s, int c, int i)
{
	struct swm_color	*color;

	color = getcolor(s, c, i);
	if (color)
		return (&color->xft_color);

	DNPRINTF(SWM_D_BAR, "invalid color index\n");

	return (NULL);
}

/* --- XCB queries --------------------------------------------------------- */

static xcb_window_t
get_top_level_window(xcb_window_t id)
{
	xcb_query_tree_reply_t	*qtr = NULL;
	xcb_window_t		cwin = id;

	DNPRINTF(SWM_D_MISC, "id: %#x\n", id);

	if (id == XCB_WINDOW_NONE)
		return (XCB_WINDOW_NONE);

	while (cwin != XCB_WINDOW_NONE) {
		qtr = xcb_query_tree_reply(conn,
		    xcb_query_tree(conn, cwin), NULL);
		if (qtr == NULL) {
			DNPRINTF(SWM_D_MISC, "query failed\n");
			return (XCB_WINDOW_NONE);
		}

		if (qtr->parent == qtr->root) {
			free(qtr);
			break;
		}

		cwin = qtr->parent;
		free(qtr);
	}

	DNPRINTF(SWM_D_MISC, "result: %#x\n", cwin);
	return (cwin);
}

xcb_window_t
get_input_focus(void)
{
	xcb_window_t			id = XCB_WINDOW_NONE;
	xcb_get_input_focus_reply_t	*gifr;

	gifr = xcb_get_input_focus_reply(conn,
	    xcb_get_input_focus(conn), NULL);
	if (gifr) {
		if (gifr->focus != XCB_INPUT_FOCUS_POINTER_ROOT)
			id = gifr->focus;
		free(gifr);
	}

	return (id);
}

void
set_input_focus(xcb_window_t winid, bool force)
{
	if (force) {
		/*
		 * CurrentTime, matching spectrwm: a force assertion
		 * must always win.  Stamping the stale event_time here
		 * made the server silently discard region/fallback
		 * focus whenever a client had focused with a newer
		 * timestamp — X focus then lingered on the client's
		 * choice (Firefox's main window) while the WM believed
		 * otherwise.
		 */
		DNPRINTF(SWM_D_FOCUS, "SetInputFocus: %#x, revert-to: "
		    "PointerRoot, time: CurrentTime (force)\n", winid);
		xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, winid,
		    XCB_CURRENT_TIME);
	} else {
		DNPRINTF(SWM_D_FOCUS, "SetInputFocus: %#x, revert-to: "
		    "PointerRoot, time: %#x\n", winid, event_time);
		xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, winid,
		    event_time);
	}
}

/* --- WM_STATE property --------------------------------------------------- */

uint32_t
get_win_state(xcb_window_t w)
{
	xcb_get_property_reply_t	*r;
	xcb_get_property_cookie_t	c;
	uint32_t			result = 0;

	c = xcb_get_property(conn, 0, w, a_state, a_state, 0L, 2L);
	r = xcb_get_property_reply(conn, c, NULL);
	if (r) {
		if (r->type == a_state && r->format == 32 && r->length == 2)
			result = *((uint32_t *)xcb_get_property_value(r));
		free(r);
	}

	return (result);
}

void
set_win_state(struct swm_win *win, uint32_t state)
{
	struct x11_win	*xw = X11_WIN(win);
	uint32_t	data[2] = { state, XCB_WINDOW_NONE };

	DNPRINTF(SWM_D_EVENT, "win %#x, state: %u\n",
	    (unsigned)xw->id, state);

	if (xw->id == XCB_WINDOW_NONE)
		return;

	win->state = state;
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, xw->id, a_state,
	    a_state, 32, 2, data);
}

/* --- Client message ------------------------------------------------------ */

void
client_msg(struct swm_win *win, xcb_atom_t a, xcb_timestamp_t t)
{
	struct x11_win			*xw = X11_WIN(win);
	xcb_client_message_event_t	ev;

	if (win == NULL)
		return;

	DNPRINTF(SWM_D_EVENT, "win %#x, atom: %u, time: %#x\n",
	    (unsigned)xw->id, a, t);

	memset(&ev, 0, sizeof(ev));
	ev.response_type = XCB_CLIENT_MESSAGE;
	ev.window = xw->id;
	ev.type = a_prot;
	ev.format = 32;
	ev.data.data32[0] = a;
	ev.data.data32[1] = t;

	xcb_send_event(conn, 0, xw->id,
	    XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
}

/* --- Synthetic ConfigureNotify ------------------------------------------- */

void
config_win(struct swm_win *win, xcb_configure_request_event_t *ev)
{
	struct x11_win			*xw;
	xcb_configure_notify_event_t	ce;

	if (win == NULL)
		return;

	xw = X11_WIN(win);

	memset(&ce, 0, sizeof(ce));
	ce.response_type = XCB_CONFIGURE_NOTIFY;
	ce.x = X(win);
	ce.y = Y(win);
	ce.width = WIDTH(win);
	ce.height = HEIGHT(win);
	ce.border_width = 0;
	ce.override_redirect = 0;

	if (ev == NULL) {
		/* EWMH */
		ce.event = xw->id;
		ce.window = xw->id;
		ce.above_sibling = XCB_WINDOW_NONE;
	} else {
		/* normal */
		ce.event = ev->window;
		ce.window = ev->window;

		/* Make response appear more WM_SIZE_HINTS-compliant. */
		if (win->sh.flags) {
			DNPRINTF(SWM_D_MISC, "hints: win %#x, sh.flags: "
			    "%u, min: %d x %d, max: %d x %d, "
			    "inc: %d x %d\n", (unsigned)xw->id,
			    win->sh.flags, SH_MIN_W(win), SH_MIN_H(win),
			    SH_MAX_W(win), SH_MAX_H(win),
			    SH_INC_W(win), SH_INC_H(win));
		}

		/* min size */
		if (SH_MIN(win)) {
			if (SH_MIN_W(win) > 0 &&
			    ce.width < SH_MIN_W(win))
				ce.width = SH_MIN_W(win);
			if (SH_MIN_H(win) > 0 &&
			    ce.height < SH_MIN_H(win))
				ce.height = SH_MIN_H(win);
		}

		/* max size */
		if (SH_MAX(win)) {
			if (SH_MAX_W(win) > 0 &&
			    ce.width > SH_MAX_W(win))
				ce.width = SH_MAX_W(win);
			if (SH_MAX_H(win) > 0 &&
			    ce.height > SH_MAX_H(win))
				ce.height = SH_MAX_H(win);
		}

		/* resize increment */
		if (SH_INC(win)) {
			int base_w = 0, base_h = 0;

			if (win->sh.flags & SWM_SH_BASE_SIZE) {
				base_w = win->sh.base_width;
				base_h = win->sh.base_height;
			} else if (SH_MIN(win)) {
				base_w = SH_MIN_W(win);
				base_h = SH_MIN_H(win);
			}
			if (SH_INC_W(win) > 1 &&
			    ce.width > SH_INC_W(win))
				ce.width -= (ce.width - base_w) %
				    SH_INC_W(win);
			if (SH_INC_H(win) > 1 &&
			    ce.height > SH_INC_H(win))
				ce.height -= (ce.height - base_h) %
				    SH_INC_H(win);
		}

		/* Adjust x and y for requested border_width. */
		ce.x += ev->border_width;
		ce.y += ev->border_width;
	}

	DNPRINTF(SWM_D_MISC, "win %#x, (x,y) w x h: (%d,%d) %d x %d\n",
	    (unsigned)xw->id, ce.x, ce.y, ce.width, ce.height);
	xcb_send_event(conn, 0, xw->id, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
	    (const char *)&ce);
}

/* --- Window lookup (internal) -------------------------------------------- */

struct swm_win *
find_win(xcb_window_t id)
{
	struct swm_win	*win;
	int		i;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	for (i = 0; i < num_screens; i++)
		TAILQ_FOREACH(win, &screens[i].base.managed, manage_entry)
			if (id == X11_WIN(win)->id ||
			    id == X11_WIN(win)->frame)
				return (win);

	return (NULL);
}

static struct swm_region *
find_region_by_id(xcb_window_t id)
{
	struct swm_region	*r;
	int			i;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	for (i = 0; i < num_screens; i++)
		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			if (((struct x11_region *)r)->id == id)
				return (r);

	return (NULL);
}

static struct swm_screen *
find_screen_by_root(xcb_window_t id)
{
	int	i;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	for (i = 0; i < num_screens; i++)
		if (screens[i].root == id)
			return (&screens[i].base);

	return (NULL);
}

static bool
find_bar_id(xcb_window_t id)
{
	/* find_bar() (below, prototyped in x11.h) walks every region's
	 * x11_bar looking for a matching window id. */
	return (find_bar(id) != NULL);
}

/* --- Validation ---------------------------------------------------------- */

int
validate_win(struct swm_win *testwin)
{
	struct swm_win	*win;
	int		i;

	if (testwin == NULL)
		return (0);

	for (i = 0; i < num_screens; i++)
		TAILQ_FOREACH(win, &screens[i].base.managed, manage_entry)
			if (win == testwin)
				return (0);
	return (1);
}

static int
validate_ws(struct swm_workspace *testws)
{
	struct swm_workspace	*ws;
	int			i;

	for (i = 0; i < num_screens; i++)
		RB_FOREACH(ws, swm_workspace_tree,
		    &screens[i].base.workspaces)
			if (ws == testws)
				return (0);
	return (1);
}

/* --- Reference cleanup --------------------------------------------------- */

void
kill_refs(struct swm_win *win)
{
	struct swm_workspace	*ws;
	struct swm_win		*w;
	int			i;

	if (win == NULL)
		return;

	for (i = 0; i < num_screens; i++) {
		if (screens[i].base.focus == win)
			screens[i].base.focus = NULL;

		RB_FOREACH(ws, swm_workspace_tree,
		    &screens[i].base.workspaces) {
			if (win == ws->focus)
				ws->focus = NULL;
			if (win == ws->focus_raise)
				ws->focus_raise = NULL;
		}
		TAILQ_FOREACH(w, &screens[i].base.managed, manage_entry) {
			if (win == w->focus_redirect)
				w->focus_redirect = NULL;
			if (win == w->parent) {
				w->parent = NULL;
				w->main = w;
			}
			if (win == w->main)
				w->main = find_main_window(w);
		}
	}
}

/* --- Free window --------------------------------------------------------- */

static void
free_window(struct swm_win *win)
{
	struct x11_win	*xw;

	DNPRINTF(SWM_D_MISC, "win %#lx\n", WINID(win));

	if (win == NULL)
		return;

	xw = X11_WIN(win);

#ifdef HAVE_XCB_UTIL
	xcb_icccm_get_wm_class_reply_wipe(&xw->ch);
#endif

	free(win->class_name);
	free(win->instance_name);
	free(win->win_name);

	/* Poison before free() so any lingering dangling pointer to this
	 * x11_win reads obviously-garbage values instead of stale-but-
	 * plausible ones; keep for the life of the backend, not a
	 * temporary debugging aid. */
	memset(xw, 0xff, sizeof(*xw));
	free(xw);

	DNPRINTF(SWM_D_MISC, "done\n");
}

/* --- Frame focus state --------------------------------------------------- */

void
set_frame_focused(struct swm_win *win, bool focused)
{
	uint32_t	newf;

	if (win == NULL)
		return;

	if (focused)
		newf = win->ewmh_flags | SWM_F_FOCUSED;
	else
		newf = win->ewmh_flags & ~SWM_F_FOCUSED;

	if (ewmh_apply_flags(win, newf))
		ewmh_update_wm_state(win);
}

static void
clear_attention(struct swm_win *win)
{
	if (!DEMANDS_ATTENTION(win))
		return;

	win->ewmh_flags &= ~SWM_F_DEMANDS_ATTENTION;
	ewmh_update_wm_state(win);
}

/* --- Focus input --------------------------------------------------------- */

void
focus_win_input(struct swm_win *win, bool force_input)
{
	struct x11_win	*xw = X11_WIN(win);

	/* Set input focus if no input hint, or indicated by hint. */
	if (accepts_focus(win))
		set_input_focus(xw->id, force_input);
	else
		set_input_focus(xw->frame, false);

	/* Tell app it can adjust focus to a specific window. */
	if (win->take_focus)
		client_msg(win, a_takefocus, event_time);
}

/*
 * Re-assert input focus with a current timestamp.  Reverting a
 * client's own SetInputFocus (GTK focus juggling around dialogs)
 * needs a time newer than the client's, or the server discards the
 * request — and FocusIn events carry no timestamp to refresh
 * event_time from.
 */
void
focus_win_input_now(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);

	if (accepts_focus(win))
		xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT,
		    xw->id, XCB_CURRENT_TIME);
	else
		xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT,
		    xw->frame, XCB_CURRENT_TIME);

	if (win->take_focus)
		client_msg(win, a_takefocus, XCB_CURRENT_TIME);
}

/* --- Unfocus ------------------------------------------------------------- */

void
unfocus_win(struct swm_win *win)
{
	DNPRINTF(SWM_D_FOCUS, "win %#lx\n", WINID(win));

	if (win == NULL)
		return;

	if (!win->mapped) {
		DNPRINTF(SWM_D_FOCUS, "unmapped\n");
		return;
	}

	if (validate_win(win)) {
		DNPRINTF(SWM_D_FOCUS, "invalid win\n");
		kill_refs(win);
		return;
	}

	if (win->s->focus == win)
		win->s->focus = NULL;

	if (win->ws) {
		bool	raise = false;

		if (validate_ws(win->ws)) {
			DNPRINTF(SWM_D_FOCUS, "invalid ws\n");
			return;
		}

		raise = win->ws->always_raise;

		if (win->ws->focus == win) {
			win->ws->focus = NULL;
			if (win->ws->focus_raise == win) {
				win->ws->focus_raise = NULL;
				raise = true;
			}
		}

		if (validate_win(win->ws->focus)) {
			kill_refs(win->ws->focus);
			win->ws->focus = NULL;
		}

		if (raise) {
			update_win_layer(win);
			refresh_stack(win->s);
			update_stacking(win->s);
		}
	}

	/* Update border width */
	if (win->bordered && (win->quirks & SWM_Q_MINIMALBORDER) &&
	    win_floating(win)) {
		win->bordered = false;
		update_gravity(win);
		X(win) += border_width;
		Y(win) += border_width;
		update_window(win);
	}

	set_frame_focused(win, false);
	draw_frame(win);
	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/* --- Unparent ------------------------------------------------------------ */

static void
unparent_window(struct swm_win *win)
{
	struct x11_win		*xw = X11_WIN(win);
	struct x11_screen	*xs = X11_SCREEN(win->s);

	if (!win_reparented(win))
		return;

	if (xw->id != XCB_WINDOW_NONE) {
		xcb_reparent_window(conn, xw->id, xs->root,
		    X(win), Y(win));

		if (win->mapped) {
			/* Remap will occur. */
			win->unmapping++;
			win->mapping++;
		}

		xcb_change_save_set(conn, XCB_SET_MODE_DELETE, xw->id);
	}

	if (xw->debug != XCB_WINDOW_NONE) {
		xcb_destroy_window(conn, xw->debug);
		xw->debug = XCB_WINDOW_NONE;
	}

	xcb_destroy_window(conn, xw->frame);
	xw->frame = XCB_WINDOW_NONE;
}

/* --- Transient chain resolution ------------------------------------------ */

static struct swm_win *
find_main_window(struct swm_win *win)
{
	struct swm_win	*w;
	int		i;

	if (win == NULL || win->parent == NULL)
		return (win);

	/* Resolve TRANSIENT_FOR as far as possible. */
	w = win;
	for (i = 0; w && w->parent && i < win->s->managed_count; i++) {
		w = w->parent;
		if (w == win)
			/* Transient loop; shouldn't occur. */
			break;
	}

	if (w == NULL)
		w = win;

	DNPRINTF(SWM_D_MISC, "win %#lx, count: %d, main: %#lx\n",
	    WINID(win), win->s->managed_count, WINID(w));

	return (w);
}

void
update_win_refs(struct swm_win *win)
{
	struct swm_workspace	*ws;
	struct swm_win		*w;
	struct x11_win		*xw = X11_WIN(win);

	RB_FOREACH(ws, swm_workspace_tree, &win->s->workspaces)
		TAILQ_FOREACH(w, &ws->winlist, entry)
			if (X11_WIN(w)->transient_for == xw->id)
				w->parent = win;

	RB_FOREACH(ws, swm_workspace_tree, &win->s->workspaces)
		TAILQ_FOREACH(w, &ws->winlist, entry)
			w->main = find_main_window(w);
}

/* --- Layer helper -------------------------------------------------------- */

void
update_win_layer_related(struct swm_win *win)
{
	struct swm_win	*w;

	update_win_layer(win->main);
	TAILQ_FOREACH(w, &win->ws->winlist, entry)
		if (win_related(w, win))
			update_win_layer(w);
}

/* --- WM_HINTS ------------------------------------------------------------ */

void
get_wm_hints(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);

#ifdef HAVE_XCB_UTIL
	xcb_icccm_get_wm_hints_reply(conn,
	    xcb_icccm_get_wm_hints(conn, xw->id),
	    &xw->hints, NULL);

	/* Copy relevant fields to swm_win. */
	win->accepts_focus = !(xw->hints.flags & XCB_ICCCM_WM_HINT_INPUT) ||
	    xw->hints.input;
	win->urgent = (xcb_icccm_wm_hints_get_urgency(&xw->hints) != 0);
#else
	(void)xw;
	win->accepts_focus = true;
	win->urgent = false;
#endif
}

/* --- WM_TRANSIENT_FOR ---------------------------------------------------- */

bool
get_wm_transient_for(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);
	xcb_window_t	trans;

	DNPRINTF(SWM_D_MISC, "win %#lx\n", WINID(win));

#ifdef HAVE_XCB_UTIL
	if (xcb_icccm_get_wm_transient_for_reply(conn,
	    xcb_icccm_get_wm_transient_for(conn, xw->id), &trans, NULL)) {
		if (xw->transient_for != trans) {
			xw->transient_for = trans;
			win->parent = find_window(xw->transient_for);
			if (win->parent == win)
				win->parent = NULL;
			DNPRINTF(SWM_D_PROP, "transient_for: %#x, "
			    "parent: %#lx\n", trans, WINID(win->parent));
			return (true);
		}
	}
#else
	(void)xw;
	(void)trans;
#endif

	return (false);
}

/* --- Set region (focus tracking) ----------------------------------------- */

void
set_region(struct swm_region *r)
{
	struct swm_region	*rf;
	int			vals[2];

	if (r == NULL)
		return;

	if (rg_root(r))
		return;

	rf = r->s->r_focus;
	if (rf && rf == r)
		return;

	if (rf != NULL && rf != r && (X(rf) != X(r) || Y(rf) != Y(r) ||
	    WIDTH(rf) != WIDTH(r) || HEIGHT(rf) != HEIGHT(r))) {
		/* Set _NET_DESKTOP_GEOMETRY. */
		vals[0] = WIDTH(r);
		vals[1] = HEIGHT(r);
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
		    X11_SCREEN(r->s)->root,
		    ewmh[_NET_DESKTOP_GEOMETRY].atom, XCB_ATOM_CARDINAL,
		    32, 2, &vals);
	}

	r->s->r_focus = r;

	/* Update the focus window frame on the now unfocused region. */
	if (rf && rf->ws->focus)
		draw_frame(rf->ws->focus);

	ewmh_update_current_desktop(r->s);
}

/* =========================================================================
 * Public functions (prototyped in x11.h)
 * ========================================================================= */

/* --- Window lookup ------------------------------------------------------- */

struct swm_win *
find_window(xcb_window_t id)
{
	struct swm_win	*win = NULL;
	xcb_window_t	tid;

	DNPRINTF(SWM_D_MISC, "id: %#x\n", id);

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	win = find_win(id);
	if (win == NULL) {
		/* Might be a subwindow of a managed window. */
		if ((tid = get_top_level_window(id)) == XCB_WINDOW_NONE)
			return (NULL);
		win = find_win(tid);
	}

	return (win);
}

struct swm_win *
find_frame(xcb_window_t id)
{
	struct swm_win	*win;
	int		i;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	for (i = 0; i < num_screens; i++)
		TAILQ_FOREACH(win, &screens[i].base.managed, manage_entry)
			if (id == X11_WIN(win)->frame)
				return (win);

	return (NULL);
}

/* --- Window name --------------------------------------------------------- */

char *
get_win_name(xcb_window_t win)
{
	char				*name = NULL;
	xcb_get_property_cookie_t	c;
	xcb_get_property_reply_t	*r;

	/* First try _NET_WM_NAME for UTF-8. */
	c = xcb_get_property(conn, 0, win, ewmh[_NET_WM_NAME].atom,
	    XCB_GET_PROPERTY_TYPE_ANY, 0, UINT_MAX);
	r = xcb_get_property_reply(conn, c, NULL);
	if (r && r->type == XCB_NONE) {
		free(r);
		/* Use WM_NAME instead; no UTF-8. */
		c = xcb_get_property(conn, 0, win, XCB_ATOM_WM_NAME,
		    XCB_GET_PROPERTY_TYPE_ANY, 0, UINT_MAX);
		r = xcb_get_property_reply(conn, c, NULL);
	}

	if (r && r->type != XCB_NONE && r->length > 0)
		name = strndup(xcb_get_property_value(r),
		    xcb_get_property_value_length(r));
	else
		name = strdup("");

	if (name == NULL)
		err(1, "get_win_name: strdup");

	free(r);

	return (name);
}

/* --- WM_PROTOCOLS -------------------------------------------------------- */

void
get_wm_protocols(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);

#ifdef HAVE_XCB_UTIL
	int				i;
	xcb_icccm_get_wm_protocols_reply_t	wpr;

	win->take_focus = false;
	win->can_delete = false;

	if (xcb_icccm_get_wm_protocols_reply(conn,
	    xcb_icccm_get_wm_protocols(conn, xw->id, a_prot),
	    &wpr, NULL)) {
		for (i = 0; i < (int)wpr.atoms_len; i++) {
			if (wpr.atoms[i] == a_takefocus)
				win->take_focus = true;
			if (wpr.atoms[i] == a_delete)
				win->can_delete = true;
		}
		xcb_icccm_get_wm_protocols_reply_wipe(&wpr);
	}
#else
	(void)xw;
#endif
}

/* --- WM_NORMAL_HINTS ----------------------------------------------------- */

void
get_wm_normal_hints(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);

#ifdef HAVE_XCB_UTIL
	xcb_icccm_get_wm_normal_hints_reply(conn,
	    xcb_icccm_get_wm_normal_hints(conn, xw->id),
	    &xw->xcb_sh, NULL);

	/* Translate to platform-agnostic size hints. */
	xcb_sh_to_swm_sh(&xw->xcb_sh, &win->sh);
#else
	(void)xw;
	memset(&win->sh, 0, sizeof(win->sh));
#endif
}

/* --- Stacking layer ------------------------------------------------------ */

void
update_win_layer(struct swm_win *win)
{
	struct x11_win	*xw = X11_WIN(win);
	enum swm_layer	layer;

	/*
	 * libswm's win_layer() evaluates the main window's state, so
	 * a transient always shares its main's layer — no cached
	 * st->layer clamp and no main-before-descendants ordering
	 * requirement.
	 */
	layer = win_layer(win);

	DNPRINTF(SWM_D_MISC, "win %#x, layer %d->%d\n",
	    (unsigned)xw->id, xw->st->layer, layer);
	xw->st->layer = layer;
}

/* --- Border drawing ------------------------------------------------------ */

void
draw_frame(struct swm_win *win)
{
	struct x11_win		*xw;
	struct x11_screen	*xs;
	xcb_point_t		points[5];
	uint32_t		gcv[2];

	if (win == NULL || border_width == 0)
		return;

	xw = X11_WIN(win);
	xs = X11_SCREEN(win->s);

	if (!win_reparented(win)) {
		DNPRINTF(SWM_D_EVENT, "win %#x not reparented\n",
		    (unsigned)xw->id);
		return;
	}

	if (!win->bordered) {
		DNPRINTF(SWM_D_EVENT, "win %#x frame disabled\n",
		    (unsigned)xw->id);
	}

	if (FOCUSED(win)) {
		if (win_free(win))
			gcv[0] = getcolorpixel(win->s, (MAXIMIZED(win) ?
			    SWM_S_COLOR_FOCUS_MAXIMIZED_FREE :
			    SWM_S_COLOR_FOCUS_FREE), 0);
		else
			gcv[0] = getcolorpixel(win->s, (MAXIMIZED(win) ?
			    SWM_S_COLOR_FOCUS_MAXIMIZED :
			    SWM_S_COLOR_FOCUS), 0);
	} else if (win_urgent(win)) {
		if (win_free(win))
			gcv[0] = getcolorpixel(win->s, (MAXIMIZED(win) ?
			    SWM_S_COLOR_URGENT_MAXIMIZED_FREE :
			    SWM_S_COLOR_URGENT_FREE), 0);
		else
			gcv[0] = getcolorpixel(win->s, (MAXIMIZED(win) ?
			    SWM_S_COLOR_URGENT_MAXIMIZED :
			    SWM_S_COLOR_URGENT), 0);
	} else {
		if (win_free(win))
			gcv[0] = getcolorpixel(win->s, (MAXIMIZED(win) ?
			    SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE :
			    SWM_S_COLOR_UNFOCUS_FREE), 0);
		else
			gcv[0] = getcolorpixel(win->s, (MAXIMIZED(win) ?
			    SWM_S_COLOR_UNFOCUS_MAXIMIZED :
			    SWM_S_COLOR_UNFOCUS), 0);
	}

	points[0].x = points[0].y = border_width / 2;
	points[1].x = border_width + WIDTH(win) + points[0].x;
	points[1].y = points[0].y;
	points[2].x = points[1].x;
	points[2].y = border_width + HEIGHT(win) + points[0].y;
	points[3].x = points[0].x;
	points[3].y = points[2].y;
	points[4] = points[0];
	gcv[1] = border_width;

	xcb_change_gc(conn, xs->gc,
	    XCB_GC_FOREGROUND | XCB_GC_LINE_WIDTH, gcv);
	xcb_poly_line(conn, XCB_COORD_MODE_ORIGIN, xw->frame, xs->gc,
	    5, points);
}

/* --- Update window geometry ---------------------------------------------- */

void
update_window(struct swm_win *win)
{
	struct x11_win	*xw;
	uint16_t	mask;
	uint32_t	wc[5];

	xw = X11_WIN(win);

	if (!win_reparented(win)) {
		DNPRINTF(SWM_D_EVENT, "skip win %#x; not reparented\n",
		    (unsigned)xw->id);
		return;
	}

	mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
	    XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
	    XCB_CONFIG_WINDOW_BORDER_WIDTH;

	/* Reconfigure frame. */
	if (win->bordered) {
		wc[0] = X(win) - border_width;
		wc[1] = Y(win) - border_width;
		wc[2] = WIDTH(win) + 2 * border_width;
		wc[3] = HEIGHT(win) + 2 * border_width;
	} else {
		wc[0] = X(win);
		wc[1] = Y(win);
		wc[2] = WIDTH(win);
		wc[3] = HEIGHT(win);
	}

	wc[4] = 0;

	DNPRINTF(SWM_D_EVENT, "win %#x (f:%#x), (x,y) w x h: (%d,%d) "
	    "%d x %d, bordered: %s\n", (unsigned)xw->id,
	    (unsigned)xw->frame, wc[0], wc[1], wc[2], wc[3],
	    YESNO(win->bordered));

	xcb_configure_window(conn, xw->frame, mask, wc);

	/* Reconfigure client window. */
	wc[0] = wc[1] = win_border(win);
	wc[2] = WIDTH(win);
	wc[3] = HEIGHT(win);

	DNPRINTF(SWM_D_EVENT, "win %#x, (x,y) w x h: (%d,%d) %d x %d, "
	    "bordered: %s\n", (unsigned)xw->id, wc[0], wc[1], wc[2], wc[3],
	    YESNO(win->bordered));
	xcb_configure_window(conn, xw->id, mask, wc);

	/*
	 * ICCCM 4.2.3 send a synthetic ConfigureNotify to the window with
	 * its geometry in root coordinates.
	 */
	config_win(win, NULL);
}

/* --- Update focus -------------------------------------------------------- */

void
update_focus(struct swm_screen *s)
{
	struct swm_win				*win, *cfw = NULL, *pfw;
	struct x11_screen			*xs;
	xcb_get_window_attributes_reply_t	*war = NULL;
	xcb_window_t				cfid;
	bool					hasinputfocus;

	if (s == NULL)
		return;

	xs = X11_SCREEN(s);

	/* 1. Check if a managed window has focus right now. */
	cfid = get_input_focus();
	cfw = find_window(cfid);

	/* 2. Get currently set focus, if any. */
	if (s->focus)
		win = s->focus;
	else if (s->r_focus)
		win = get_focus_magic(get_ws_focus(s->r_focus->ws));
	else
		win = NULL;

	DNPRINTF(SWM_D_FOCUS, "win: %#lx, cfw: %#lx, sfocus: %#lx\n",
	    WINID(win), WINID(cfw), WINID(s->focus));

	/* Skip reenter from override-redirect. */
	if (cfw == NULL && cfid != XCB_WINDOW_NONE) {
		war = xcb_get_window_attributes_reply(conn,
		    xcb_get_window_attributes(conn, cfid), NULL);
		if (war && war->override_redirect && (win == NULL ||
		    X11_WIN(win)->id == xs->active_window)) {
			DNPRINTF(SWM_D_FOCUS, "skip refocus from "
			    "override_redirect.\n");
			free(war);
			return;
		}
		free(war);
	}

	hasinputfocus = win_related(win, cfw) && win_globallyactive(cfw);

	/* 3. Handle current focus. */
	if (cfw && cfw != win && !hasinputfocus) {
		if (cfw->mapped && win_reparented(cfw) && (win == NULL ||
		    (cfw->ws != win->ws && !ws_root(cfw->ws) &&
		     !ws_root(win->ws))))
			draw_frame(cfw);
		else
			unfocus_win(cfw);
	}

	/* 4. Set current focus and unfocus existing focus. */
	if (s->focus != win) {
		if (s->focus && s->focus != cfw)
			unfocus_win(s->focus);
		set_focus(s, win);
	}

	if (win && DEMANDS_ATTENTION(win))
		clear_attention(win);

	/* 5. Set input focus. */
	if (win == NULL || !hasinputfocus) {
		if (win && win->mapped) {
			focus_win_input(((win_noinput(win) &&
			    win_transient(win)) ? win->main : win), false);
			set_region(win->ws->r);
		} else
			set_input_focus((s->r_focus ?
			    ((struct x11_region *)s->r_focus)->id :
			    xs->swmwin), true);
	}

	/* 6. Update borders. */
	pfw = get_focus_prev(s);
	if (pfw) {
		set_frame_focused(pfw, false);
		draw_frame(pfw);
	}

	if (win) {
		set_frame_focused(win, true);
		draw_frame(win);
	}

	bar_update();
	ewmh_update_active_window(s);
}

/* --- Reparent window ----------------------------------------------------- */

void
reparent_window(struct swm_win *win)
{
	struct x11_win		*xw = X11_WIN(win);
	struct x11_screen	*xs = X11_SCREEN(win->s);
	xcb_screen_t		*xscr;
	xcb_void_cookie_t	c;
	xcb_generic_error_t	*error;
	uint32_t		wa[3];

	if (win_reparented(win)) {
		DNPRINTF(SWM_D_MISC, "win %#x already reparented.\n",
		    (unsigned)xw->id);
		return;
	}

	xw->frame = xcb_generate_id(conn);

	DNPRINTF(SWM_D_MISC, "win %#x (f:%#x)\n",
	    (unsigned)xw->id, (unsigned)xw->frame);

	if ((xscr = get_screen(win->s->idx)) == NULL)
		errx(1, "ERROR: unable to get screen %d.", win->s->idx);
	wa[0] = (xs->depth == 32) ? 0xFF000000u : xscr->black_pixel;
	wa[1] = XCB_EVENT_MASK_BUTTON_PRESS |
	    XCB_EVENT_MASK_BUTTON_RELEASE |
	    XCB_EVENT_MASK_ENTER_WINDOW |
	    XCB_EVENT_MASK_LEAVE_WINDOW |
	    XCB_EVENT_MASK_EXPOSURE |
	    XCB_EVENT_MASK_STRUCTURE_NOTIFY |
	    XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
	    XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
	    XCB_EVENT_MASK_FOCUS_CHANGE;
	wa[2] = xs->colormap;

	xcb_create_window(conn, xs->depth, xw->frame, xs->root,
	    X(win), Y(win), WIDTH(win), HEIGHT(win), 0,
	    XCB_WINDOW_CLASS_INPUT_OUTPUT, xs->visual,
	    XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, wa);

	c = xcb_reparent_window_checked(conn, xw->id, xw->frame, 0, 0);
	if ((error = xcb_request_check(conn, c))) {
		DNPRINTF(SWM_D_MISC, "error:\n");
		event_error(error);
		free(error);

		/* Abort. */
		xcb_destroy_window(conn, xw->frame);
		xw->frame = XCB_WINDOW_NONE;
		unmanage_window(win);
		/* NOTE: reparent_window() is void in x11.h, so callers can't
		 * detect this failure directly -- but the window is already
		 * unmanaged above, which is the observable effect callers
		 * actually need. */
		return;
	}

	if (win->mapped) {
		xcb_map_window(conn, xw->frame);
		/* Remap will occur. */
		win->unmapping++;
		win->mapping++;
	}

	xcb_change_save_set(conn, XCB_SET_MODE_INSERT, xw->id);
	if (!xinput2_raw)
		grab_buttons_win(xw->id);
}

/* --- PID / workspace-override lookups ------------------------------------ */

/*
 * SWM_PROPLEN: max bytes read back for the string-valued _SWM_PID/_SWM_WS
 * properties.  Matches spectrwm.c's SWM_PROPLEN (spectrwm.c:283).
 */
#define SWM_PROPLEN		(16)

/*
 * find_pid: look up a previously-spawned PID in pidlist, returning the
 * pid_e entry (which records the workspace the process was spawned onto)
 * or NULL if untracked.  Extracted from spectrwm.c find_pid() (~line 3393).
 */
static struct pid_e *
find_pid(pid_t pid)
{
	struct pid_e	*p;

	DNPRINTF(SWM_D_MISC, "pid: %d\n", pid);

	if (pid == 0)
		return (NULL);

	TAILQ_FOREACH(p, &pidlist, entry)
		if (p->pid == pid)
			return (p);

	return (NULL);
}

/*
 * window_get_pid: read the PID that owns a window, preferring the
 * standard _NET_WM_PID (CARDINAL) property and falling back to the
 * spectrwm-specific _SWM_PID (STRING) property some launchers set.
 * Extracted from spectrwm.c window_get_pid() (~line 15169).
 */
static pid_t
window_get_pid(xcb_window_t id)
{
	pid_t				ret = 0;
	long				l;
	char				*endptr, *val;
	xcb_get_property_reply_t	*pr;

	pr = xcb_get_property_reply(conn, xcb_get_property(conn, 0, id,
	    a_net_wm_pid, XCB_ATOM_CARDINAL, 0, 1), NULL);
	if (pr && pr->type == XCB_ATOM_CARDINAL && pr->format == 32 &&
	    xcb_get_property_value_length(pr) >= (int)sizeof(uint32_t)) {
		ret = (pid_t)*((uint32_t *)xcb_get_property_value(pr));
	} else {
		free(pr);
		pr = xcb_get_property_reply(conn, xcb_get_property(conn, 0,
		    id, a_swm_pid, XCB_ATOM_STRING, 0, SWM_PROPLEN), NULL);
		if (pr && pr->type == XCB_ATOM_STRING && pr->format == 8 &&
		    xcb_get_property_value_length(pr) > 0) {
			val = strndup(xcb_get_property_value(pr),
			    (size_t)xcb_get_property_value_length(pr));
			if (val) {
				errno = 0;
				l = strtol(val, &endptr, 10);
				if (endptr != val && *endptr == '\0' &&
				    errno == 0 && l > 0 && l <= INT32_MAX)
					ret = (pid_t)l;
				free(val);
			}
		}
	}
	free(pr);

	DNPRINTF(SWM_D_PROP, "pid: %d\n", ret);
	return (ret);
}

/*
 * get_swm_ws: read the client-set _SWM_WS string property (used by
 * launchers to request a workspace before the window is mapped).
 * Extracted from spectrwm.c get_swm_ws() (~line 15197).
 */
static int
get_swm_ws(xcb_window_t id)
{
	xcb_get_property_reply_t	*gpr;
	int				ws_idx = -2;
	long				l;
	char				*endptr, *val;

	gpr = xcb_get_property_reply(conn, xcb_get_property(conn, 0, id,
	    a_swm_ws, XCB_ATOM_STRING, 0, SWM_PROPLEN), NULL);
	if (gpr && gpr->type == XCB_ATOM_STRING && gpr->format == 8 &&
	    xcb_get_property_value_length(gpr) > 0) {
		val = strndup(xcb_get_property_value(gpr),
		    (size_t)xcb_get_property_value_length(gpr));
		if (val) {
			errno = 0;
			l = strtol(val, &endptr, 10);
			if (endptr != val && *endptr == '\0' && errno == 0 &&
			    l >= -1 && l < workspace_limit)
				ws_idx = (int)l;
			free(val);
		}
	}
	free(gpr);

	DNPRINTF(SWM_D_PROP, "_SWM_WS: %d\n", ws_idx);
	return (ws_idx);
}

/*
 * get_ws_id: resolve a window's requested workspace, preferring an
 * already-set _NET_WM_DESKTOP (e.g. on restart) and otherwise falling
 * back to the client-set _SWM_WS property unless SWM_Q_IGNORESPAWNWS is
 * set.  Returns -2 (no preference), -1 (all desktops), or a workspace
 * index.  Extracted from spectrwm.c get_ws_id() (~line 15217).
 */
static int
get_ws_id(struct swm_win *win)
{
	xcb_get_property_reply_t	*gpr;
	xcb_window_t			id;
	int				wsid = -2;
	uint32_t			val;

	if (win == NULL)
		return (-2);

	id = X11_WIN(win)->id;

	gpr = xcb_get_property_reply(conn, xcb_get_property(conn, 0, id,
	    ewmh[_NET_WM_DESKTOP].atom, XCB_ATOM_CARDINAL, 0, 1), NULL);
	if (gpr && gpr->type == XCB_ATOM_CARDINAL && gpr->format == 32) {
		val = *((uint32_t *)xcb_get_property_value(gpr));
		DNPRINTF(SWM_D_PROP, "get _NET_WM_DESKTOP: %#x\n", val);
		wsid = (val == 0xffffffff ? -1 : (int)val);
	}
	free(gpr);

	if (wsid == -2 && !(win->quirks & SWM_Q_IGNORESPAWNWS))
		wsid = get_swm_ws(id);

	if (wsid >= workspace_limit || wsid < -2)
		wsid = -2;

	DNPRINTF(SWM_D_PROP, "win %#x, wsid: %d\n", id, wsid);

	return (wsid);
}

/* --- Manage window ------------------------------------------------------- */

struct swm_win *
manage_window(xcb_window_t id, struct swm_screen *s_hint, bool mapping)
{
	struct swm_win				*win = NULL, *w;
	struct x11_win				*xw;
	struct swm_screen			*s;
	struct swm_workspace			*ws;
	struct pid_e				*p;
	xcb_get_geometry_reply_t		*gr;
	xcb_get_window_attributes_reply_t	*war = NULL;
	xcb_window_t				wid;
	uint32_t				wa[1], new_flags;
	int					ws_idx, force_ws = -2;
	char					*name;

	/* Already managed? */
	if ((win = find_win(id))) {
		DNPRINTF(SWM_D_MISC, "skip; win %#x already managed\n",
		    (unsigned)X11_WIN(win)->id);
		return (win);
	}

	/* Ensure it isn't one of our windows or root. */
	if (find_bar_id(id)) {
		DNPRINTF(SWM_D_MISC, "skip; win %#x is region bar\n", id);
		goto out;
	}

	if (find_region_by_id(id)) {
		DNPRINTF(SWM_D_MISC, "skip; win %#x is region window\n", id);
		goto out;
	}

	if (find_screen_by_root(id)) {
		DNPRINTF(SWM_D_MISC, "skip; win %#x is root window\n", id);
		goto out;
	}

	/* Check whether the window is top-level or a subwindow. */
	if ((wid = get_top_level_window(id)) == XCB_WINDOW_NONE) {
		DNPRINTF(SWM_D_MISC, "skip; win %#x unable to get top-level "
		    "window\n", id);
		goto out;
	}

	if (id != wid) {
		if ((win = find_win(wid))) {
			DNPRINTF(SWM_D_MISC, "skip; %#x is subwindow of "
			    "managed win %#x\n", id,
			    (unsigned)X11_WIN(win)->id);
			return (win);
		} else {
			DNPRINTF(SWM_D_MISC, "skip; win %#x is not "
			    "top-level\n", id);
			goto out;
		}
	}

	war = xcb_get_window_attributes_reply(conn,
	    xcb_get_window_attributes(conn, id), NULL);
	if (war == NULL) {
		DNPRINTF(SWM_D_EVENT, "skip; window lost\n");
		goto out;
	}

	if (war->override_redirect) {
		DNPRINTF(SWM_D_EVENT, "skip; override_redirect\n");
		goto out;
	}

	if (!mapping && war->map_state == XCB_MAP_STATE_UNMAPPED &&
	    get_win_state(id) == XCB_ICCCM_WM_STATE_WITHDRAWN) {
		DNPRINTF(SWM_D_EVENT, "skip; window withdrawn\n");
		goto out;
	}

	/* Try to get initial window geometry. */
	gr = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, id), NULL);
	if (gr == NULL) {
		DNPRINTF(SWM_D_MISC, "get geometry failed\n");
		goto out;
	}

	/* Create and initialize x11_win object. */
	if ((xw = calloc(1, sizeof(*xw))) == NULL)
		err(1, "manage_window: calloc");

	win = SWM_WIN(xw);

	if ((xw->st = calloc(1, sizeof(*xw->st))) == NULL)
		err(1, "manage_window: st calloc");

	/* Find the screen this window belongs to. */
	if (s_hint)
		s = s_hint;
	else {
		s = find_screen_by_root(gr->root);
		if (s == NULL) {
			DNPRINTF(SWM_D_EVENT, "screen not found for %#x\n",
			    gr->root);
			free(xw->st);
			free(xw);
			win = NULL;
			free(gr);
			goto out;
		}
	}

	xw->st->s = win->s = s;	/* this never changes */
	xw->st->type = STACKABLE_WIN;
	xw->st->win = win;

	xw->id = id;
	win->handle = (uint64_t)id;	/* opaque handle for debug output */
	/* Ignore window border if there is one. */
	WIDTH(win) = gr->width;
	HEIGHT(win) = gr->height;
	X(win) = gr->x + gr->border_width;
	Y(win) = gr->y + gr->border_width;
	win->g_float = win->g;		/* Window is initially floating. */
	win->g_floatref_root = true;
	win->g_float_xy_valid = false;
	win->bordered = false;
	win->maxstackmax = max_layout_maximize;
	win->mapped = (war->map_state != XCB_MAP_STATE_UNMAPPED);
	win->mapping = 0;
	win->unmapping = 0;
	xw->strut = NULL;
	win->main = win;
	win->parent = NULL;

	xw->frame = XCB_WINDOW_NONE;
	xw->transient_for = XCB_WINDOW_NONE;
	xw->debug = XCB_WINDOW_NONE;

	free(gr);

	/* Select which X events to monitor and set border pixel color. */
	wa[0] = XCB_EVENT_MASK_ENTER_WINDOW |
	    XCB_EVENT_MASK_PROPERTY_CHANGE |
	    XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	xcb_change_window_attributes(conn, xw->id, XCB_CW_EVENT_MASK, wa);

	/* Get WM_SIZE_HINTS. */
	get_wm_normal_hints(win);
	win->gravity = win_gravity_from_sh(win);
	update_gravity(win);

	/* Get WM_HINTS. */
	get_wm_hints(win);

	/* Get WM_TRANSIENT_FOR / update parent. */
	if (get_wm_transient_for(win))
		win->main = find_main_window(win);

	/* Only updates other wins (not in list yet). */
	update_win_refs(win);

	/* Redirect focus from any parent windows. */
	set_focus_redirect(win);

	get_wm_protocols(win);
	ewmh_get_window_type(win);
	ewmh_get_strut(win);

	/* Must be after getting WM_HINTS and WM_PROTOCOLS. */
	DNPRINTF(SWM_D_FOCUS, "accepts_focus: %s, take_focus: %s\n",
	    YESNO(win->accepts_focus), YESNO(win->take_focus));

	/* Determine initial quirks via WM_CLASS. */
#ifdef HAVE_XCB_UTIL
	xcb_icccm_get_wm_class_reply(conn,
	    xcb_icccm_get_wm_class(conn, xw->id),
	    &xw->ch, NULL);

	win->class_name = strdupsafe(xw->ch.class_name);
	win->instance_name = strdupsafe(xw->ch.instance_name);
#else
	win->class_name = strdup("");
	win->instance_name = strdup("");
#endif

	name = get_win_name(xw->id);
	win->win_name = name;	/* manage_window owns the allocation */

	DNPRINTF(SWM_D_CLASS, "class: %s, instance: %s, name: %s, "
	    "type: %u\n", win->class_name ? win->class_name : "",
	    win->instance_name ? win->instance_name : "",
	    name ? name : "", win->type);

	/* Match quirks by class/instance/name regex. */
	{
		struct swm_quirk	*qp;
		const char		*class, *instance;

		class = win->class_name ? win->class_name : "";
		instance = win->instance_name ? win->instance_name : "";

		TAILQ_FOREACH(qp, &quirks, entry) {
			if (regexec(&qp->regex_class, class, 0, NULL, 0) == 0 &&
			    regexec(&qp->regex_instance, instance, 0,
			    NULL, 0) == 0 &&
			    regexec(&qp->regex_name, name ? name : "", 0,
			    NULL, 0) == 0 &&
			    (qp->type == 0 || win->type & qp->type)) {
				DNPRINTF(SWM_D_CLASS, "matched quirk: "
				    "%s:%s:%s:%u mode: %u, mask: %#x, "
				    "ws: %d\n", qp->class, qp->instance,
				    qp->name, qp->type, qp->mode,
				    qp->quirk, qp->ws);
				switch (qp->mode) {
				case SWM_ASOP_ADD:
					win->quirks |= qp->quirk;
					break;
				case SWM_ASOP_SUBTRACT:
					win->quirks &= ~qp->quirk;
					break;
				case SWM_ASOP_BASIC:
				default:
					win->quirks = qp->quirk;
					break;
				}

				if (qp->ws == -2)
					continue;

				if (qp->ws >= -1 &&
				    qp->ws < workspace_limit) {
					if (qp->mode == SWM_ASOP_SUBTRACT) {
						if (qp->ws == force_ws)
							force_ws = -2;
					} else
						force_ws = qp->ws;
				} else if (qp->ws == -3)
					force_ws = -2;
			}
		}

		/* Reset font sizes (brute force; no default keybinding). */
		if (win->quirks & SWM_Q_XTERM_FONTADJ) {
			int	fi;
			for (fi = 0; fi < SWM_MAX_FONT_STEPS; fi++)
				fake_keypress(win, XK_KP_Subtract,
				    XCB_MOD_MASK_SHIFT);
			for (fi = 0; fi < SWM_MAX_FONT_STEPS; fi++)
				fake_keypress(win, XK_KP_Add,
				    XCB_MOD_MASK_SHIFT);
		}

	}

	/* --- Workspace assignment --- */
	/*
	 * Priority order, matching spectrwm.c manage_window() (~line 15550):
	 * inherit from the transient parent; else PID-based placement via
	 * find_pid()/window_get_pid() (autorun "ws[n]:" and the spawn-time
	 * pidlist); else a client-set _SWM_WS property via get_ws_id(); else
	 * the focused region's workspace; else workspace 0.  A quirk-forced
	 * workspace (force_ws, from the SWM_ASOP_* matching above) always
	 * wins last.
	 */
	if (!win_main(win) && win->main->ws) {
		win->ws = win->main->ws;
	} else if (!(win->quirks & SWM_Q_IGNOREPID) &&
	    (p = find_pid(window_get_pid(xw->id))) != NULL) {
		win->ws = get_workspace(s, p->ws);
		TAILQ_REMOVE(&pidlist, p, entry);
		free(p);
	} else if ((ws_idx = get_ws_id(win)) != -2 && !win_transient(win)) {
		/* _SWM_WS is set; use that. */
		win->ws = get_workspace(s, ws_idx);
	} else if (s->r_focus && s->r_focus->ws) {
		win->ws = s->r_focus->ws;
	} else {
		ws = get_workspace(s, 0);
		win->ws = ws ? ws : s->r->ws;
	}

	if (force_ws != -2)
		win->ws = get_workspace(s, force_ws);

	if (win->ws == NULL)
		win->ws = s->r->ws;	/* Failsafe. */

	/* WS must be valid before adding to managed list. */
	TAILQ_INSERT_TAIL(&s->managed, win, manage_entry);
	s->managed_count++;

	/* Set the _NET_WM_DESKTOP atom. */
	DNPRINTF(SWM_D_PROP, "set _NET_WM_DESKTOP: %d\n", win->ws->idx);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, xw->id,
	    ewmh[_NET_WM_DESKTOP].atom, XCB_ATOM_CARDINAL, 32, 1,
	    &win->ws->idx);

	/* Remove any _SWM_WS now that we set _NET_WM_DESKTOP. */
	xcb_delete_property(conn, xw->id, a_swm_ws);

	/* Initial position was specified by the program/user. */
	if ((SH_POS(win) && (win->quirks & SWM_Q_ANYWHERE ||
	    WINDOCK(win) || WINDESKTOP(win) ||
	    ws_floating(win->ws))) || SH_UPOS(win))
		win->g_float_xy_valid = true;

	if (win->ws->r) {
		/* On MapRequest, update the reference point. */
		if (mapping) {
			win->g_floatref = win->ws->r->g;
			win->g_floatref_root = false;
		}
		contain_window(win, get_boundary(win),
		    boundary_width, SWM_CW_ALLSIDES |
		    SWM_CW_HARDBOUNDARY);
		update_window(win);
	}

	/* Figure out where to insert in the workspace list.
	 * Default to tail (SWM_STACK_TOP). */
	if (win->parent && win->ws == win->parent->ws)
		TAILQ_INSERT_AFTER(&win->parent->ws->winlist, win->parent,
		    win, entry);
	else if (!win_main(win) && win->ws == win->main->ws)
		TAILQ_INSERT_AFTER(&win->main->ws->winlist, win->main,
		    win, entry);
	else if (win->ws->focus && spawn_position == SWM_STACK_ABOVE)
		TAILQ_INSERT_AFTER(&win->ws->winlist, win->ws->focus,
		    win, entry);
	else if (win->ws->focus && spawn_position == SWM_STACK_BELOW)
		TAILQ_INSERT_BEFORE(win->ws->focus, win, entry);
	else
		TAILQ_INSERT_TAIL(&win->ws->winlist, win, entry);

	/* The most recent focus, after current focus. */
	if (s->focus && (w = TAILQ_FIRST(&s->fl)))
		TAILQ_INSERT_AFTER(&s->fl, w, win, focus_entry);
	else
		TAILQ_INSERT_HEAD(&s->fl, win, focus_entry);

	/* Same for the priority queue. */
	if (s->focus && (w = TAILQ_FIRST(&s->priority)))
		TAILQ_INSERT_AFTER(&s->priority, w, win, priority_entry);
	else
		TAILQ_INSERT_HEAD(&s->priority, win, priority_entry);

	ewmh_update_client_list(s);
	ewmh_update_client_list_stacking(s);

	/* Get/apply initial _NET_WM_STATE. */
	ewmh_get_wm_state(win);

	/* Apply quirks. */
	new_flags = win->ewmh_flags & ~SWM_F_FOCUSED;

	if (win->quirks & SWM_Q_FLOAT)
		new_flags |= SWM_F_ABOVE;

	if (win->quirks & SWM_Q_BELOW)
		new_flags |= SWM_F_BELOW;

	if (win->quirks & SWM_Q_ICONIFY)
		new_flags |= SWM_F_HIDDEN;

	if (win->quirks & SWM_Q_ANYWHERE)
		new_flags |= SWM_F_MANUAL;

	if (win->quirks & SWM_Q_MAXIMIZE ||
	    (win->maxstackmax && ws_maxstack(win->ws)))
		new_flags |= SWM_F_MAXIMIZED;

	ewmh_apply_flags(win, new_flags);
	ewmh_update_wm_state(win);

	/* Set initial _NET_WM_ALLOWED_ACTIONS. */
	ewmh_update_actions(win);

	update_win_layer_related(win);

	reparent_window(win);

	/* Check if reparent succeeded (frame should be set). */
	if (xw->frame != XCB_WINDOW_NONE) {
		refresh_stack(s);
		update_stacking(s);

		if (win->ws->r && !HIDDEN(win)) {
			if (!map_window(win))
				set_win_state(win,
				    XCB_ICCCM_WM_STATE_NORMAL);
		} else {
			if (!unmap_window(win))
				set_win_state(win,
				    XCB_ICCCM_WM_STATE_ICONIC);
		}

		update_window(win);

		DNPRINTF(SWM_D_MISC, "done. win %#x, (x,y) w x h: "
		    "(%d,%d) %d x %d, ws: %d, iconic: %s, "
		    "transient: %#x\n", (unsigned)xw->id, X(win), Y(win),
		    WIDTH(win), HEIGHT(win), win->ws->idx,
		    YESNO(HIDDEN(win)), (unsigned)xw->transient_for);
	} else {
		/* Failed to reparent; window was unmanaged inside
		 * reparent_window().  Return NULL. */
		win = NULL;
	}
out:
	free(war);
	return (win);
}

/* --- Unmanage window ----------------------------------------------------- */

void
unmanage_window(struct swm_win *win)
{
	struct x11_win	*xw;

	if (win == NULL)
		return;

	xw = X11_WIN(win);
	DNPRINTF(SWM_D_MISC, "win %#x (f:%#x)\n",
	    (unsigned)xw->id, (unsigned)xw->frame);

	kill_refs(win);
	unparent_window(win);
	set_win_state(win, XCB_ICCCM_WM_STATE_WITHDRAWN);

	TAILQ_REMOVE(&win->ws->winlist, win, entry);
	TAILQ_REMOVE(&win->s->fl, win, focus_entry);
	TAILQ_REMOVE(&win->s->priority, win, priority_entry);
	TAILQ_REMOVE(&win->s->managed, win, manage_entry);
	win->s->managed_count--;

	if (HIDDEN(win))
		TAILQ_REMOVE(&win->s->iconified, win, iconify_entry);

	if (xw->strut) {
		SLIST_REMOVE(&X11_SCREEN(win->s)->struts, xw->strut,
		    swm_strut, entry);
		free(xw->strut);
		xw->strut = NULL;
	}

	free_stackable(xw->st);
	ewmh_update_client_list(win->s);
	ewmh_update_client_list_stacking(win->s);
	free_window(win);
}

/* --- Grab windows (startup scan) ----------------------------------------- */

void
grab_windows(void)
{
	struct swm_workspace		*ws;
	struct swm_win			*w;
	xcb_query_tree_cookie_t		qtc;
	xcb_query_tree_reply_t		*qtr;
	xcb_get_property_reply_t	*pr;
	xcb_window_t			*wins = NULL, *cwins = NULL;
	int				i, j, k, n, no;

	DNPRINTF(SWM_D_INIT, "begin\n");
	for (i = 0; i < num_screens; i++) {
		qtc = xcb_query_tree(conn, screens[i].root);
		qtr = xcb_query_tree_reply(conn, qtc, NULL);
		if (qtr == NULL)
			continue;
		wins = xcb_query_tree_children(qtr);
		no = xcb_query_tree_children_length(qtr);

		/* Try to sort windows according to _NET_CLIENT_LIST. */
		pr = xcb_get_property_reply(conn, xcb_get_property(conn, 0,
		    screens[i].root, ewmh[_NET_CLIENT_LIST].atom,
		    XCB_ATOM_WINDOW, 0, UINT32_MAX), NULL);
		if (pr != NULL) {
			cwins = xcb_get_property_value(pr);
			n = xcb_get_property_value_length(pr) /
			    sizeof(xcb_atom_t);

			for (j = 0; j < n; ++j) {
				for (k = j; k < no; ++k) {
					if (wins[k] == cwins[j]) {
						/* Swap wins j and k. */
						wins[k] = wins[j];
						wins[j] = cwins[j];
					}
				}
			}

			free(pr);
		}

		/* Manage windows from bottom to top. */
		for (j = 0; j < no; j++)
			manage_window(wins[j], &screens[i].base, false);

		free(qtr);

		/* Set initial focus state based on manage order and EWMH. */
		DNPRINTF(SWM_D_INIT, "set initial focus state\n");
		RB_FOREACH(ws, swm_workspace_tree,
		    &screens[i].base.workspaces) {

			/* Prepare previous focus queue. */
			TAILQ_FOREACH(w, &ws->winlist, entry)
				set_focus(w->s, w);

			/* 1. Fullscreen */
			TAILQ_FOREACH_REVERSE(w, &ws->winlist,
			    swm_win_list, entry)
				if (!HIDDEN(w) && FULLSCREEN(w))
					break;
			/* 2. Maximized */
			if (w == NULL)
				TAILQ_FOREACH_REVERSE(w, &ws->winlist,
				    swm_win_list, entry)
					if (!HIDDEN(w) && MAXIMIZED(w))
						break;
			/* 3. Default */
			if (w == NULL)
				w = get_main_window(ws);

			if (w == NULL)
				continue;

			set_focus(w->s, w);

			DNPRINTF(SWM_D_INIT, "ws %d: focus: %#lx\n",
			    ws->idx, WINID(ws->focus));
		}
	}
	DNPRINTF(SWM_D_INIT, "done\n");
}

/* =========================================================================
 * Focus, region, and window-priority management
 *
 * Extracted from spectrwm.c: get_region, prioritize_window (+ static
 * helpers win_descendant, append_descendants), follow_pointer (+ static
 * helper get_pointer_region), get_pointer_win, get_current_region,
 * unmap_workspace, get_main_window, uniconify_win, apply_unfocus,
 * focus_win, focus_follow, focus_region, focus_window.
 * ========================================================================= */

/* --- Window ordering (priority queue) ------------------------------------ */

static bool
win_descendant(struct swm_win *w1, struct swm_win *w2)
{
	struct swm_win	*p;
	int		depth = 0;

	if (w1 == NULL || w2 == NULL)
		return (false);

	for (p = w2; p != NULL; p = p->parent) {
		if (p == w1)
			return (true);
		if (++depth > w1->s->managed_count)
			return (false);
	}
	return (false);
}

void
append_descendants(struct swm_win *parent, struct swm_win_list *ordered,
    struct swm_win_list *unordered, struct swm_win *win, int depth,
    int maxdepth)
{
	struct swm_win		*w, *tmpw;
	struct swm_win_list	children;

	if (depth > maxdepth)
		return;

	TAILQ_INIT(&children);

	TAILQ_FOREACH_SAFE(w, unordered, priority_entry, tmpw)
		if (w->parent == parent) {
			TAILQ_REMOVE(unordered, w, priority_entry);
			TAILQ_INSERT_TAIL(&children, w, priority_entry);
		}

	TAILQ_FOREACH(w, &children, priority_entry)
		if (win_descendant(w, win)) {
			TAILQ_REMOVE(&children, w, priority_entry);
			append_descendants(w, ordered, unordered, win,
			    depth + 1, maxdepth);
			break;
		}

	while (!TAILQ_EMPTY(&children)) {
		w = TAILQ_FIRST(&children);
		TAILQ_REMOVE(&children, w, priority_entry);
		append_descendants(w, ordered, unordered, win, depth + 1,
		    maxdepth);
	}

	TAILQ_INSERT_TAIL(ordered, parent, priority_entry);
}

/* --- Region lookup / focus helpers --------------------------------------- */

struct swm_region *
region_under(struct swm_screen *s, int x, int y)
{
	struct swm_region	*r;

	if (s == NULL)
		return (NULL);

	TAILQ_FOREACH(r, &s->rl, entry)
		if (X(r) <= x && x < X(r) + (int32_t)WIDTH(r) &&
		    Y(r) <= y && y < Y(r) + (int32_t)HEIGHT(r))
			break;

	return (r);
}

struct swm_region *
find_region(xcb_window_t id)
{
	struct swm_region	*r;
	int			i, ns;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	ns = get_screen_count();
	for (i = 0; i < ns; i++)
		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			if (X11_REGION(r)->id == id)
				return (r);

	return (NULL);
}

struct x11_bar *
find_bar(xcb_window_t id)
{
	struct swm_region	*r;
	int			i, ns;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	ns = get_screen_count();
	for (i = 0; i < ns; i++)
		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			if (X11_REGION(r)->bar &&
			    X11_REGION(r)->bar->id == id)
				return (X11_REGION(r)->bar);

	return (NULL);
}

struct swm_region *
get_pointer_region(struct swm_screen *s)
{
	struct swm_region		*r = NULL;
	struct swm_win			*w;
	xcb_query_pointer_reply_t	*qpr;

	if (s == NULL)
		return (NULL);

	qpr = xcb_query_pointer_reply(conn,
	    xcb_query_pointer(conn, X11_SCREEN(s)->root), NULL);
	if (qpr) {
		w = find_window(qpr->child);
		if (w && !win_free(w) && w->ws->r) {
			pointer_window = qpr->child;
			r = w->ws->r;
		} else {
			DNPRINTF(SWM_D_MISC, "pointer: (%d,%d)\n",
			    qpr->root_x, qpr->root_y);
			r = region_under(s, qpr->root_x, qpr->root_y);
		}
		free(qpr);
	}

	return (r);
}

void
focus_window_region(xcb_window_t id)
{
	struct swm_region		*r;
	struct x11_bar			*b;
	xcb_get_geometry_reply_t	*gr;

	DNPRINTF(SWM_D_FOCUS, "id: %#x\n", id);

	r = find_region(id);
	if (r == NULL && (b = find_bar(id)))
		r = b->r;
	if (r == NULL) {
		gr = xcb_get_geometry_reply(conn,
		    xcb_get_geometry(conn, id), NULL);
		if (gr == NULL) {
			DNPRINTF(SWM_D_MISC, "get geometry failed\n");
			return;
		}
		r = get_pointer_region(find_screen(gr->root));
		free(gr);
	}
	focus_region(r);
}

void
click_focus(struct swm_screen *s, xcb_window_t id, int x, int y)
{
	struct swm_region	*r, *rr;
	struct x11_bar		*bar;
	struct swm_win		*win, *w;

	win = find_window(id);
	if (win) {
		if (win->quirks & SWM_Q_NOFOCUSPOINTER) {
			DNPRINTF(SWM_D_EVENT, "ignore; NOFOCUSPOINTER\n");
			return;
		}

		if (win_free(win))
			set_region(region_under(s, x, y));
		else if (apply_unfocus(s->r->ws, NULL)) {
			refresh_stack(s);
			update_stacking(s);
			stack(s->r);
			update_mapping(s);
		}

		w = get_focus_magic(win);
		if (w != win && w == win->ws->focus &&
		    win->focus_redirect == win)
			win->focus_redirect = NULL;
		focus_win(s, win);
		if (click_to_raise && !win_prioritized(win)) {
			prioritize_window(win);
			refresh_stack(win->s);
			update_stacking(win->s);
		}
	} else {
		/* Not a managed window, figure out region. */
		r = find_region(id);
		if (r == NULL) {
			bar = find_bar(id);
			if (bar)
				r = bar->r;

			/* Fallback to pointer location. */
			if (r == NULL)
				r = region_under(s, x, y);
		}

		/* If region is empty, set default focus. */
		if (r && TAILQ_EMPTY(&r->ws->winlist) &&
		    !win_free(s->focus)) {
			w = find_window(get_input_focus());
			if (w) {
				rr = w->ws->r;
				if (rr && rr != r)
					unfocus_win(rr->ws->focus);
			}

			set_input_focus(X11_REGION(r)->id, false);
			bar_draw(X11_REGION(r)->bar);
		}

		if (r != s->r_focus && !win_free(s->focus))
			focus_region(r);
	}
}

/*
 * get_win_input_model_label — classify a window's ICCCM input model for
 * the debug overlay (debug_refresh()).  Extracted from spectrwm.c:16214.
 */
const char *
get_win_input_model_label(struct swm_win *win)
{
	const char	*inputmodel;
	/*
	 *	Input Model		Input Field	WM_TAKE_FOCUS
	 *	No Input		False		Absent
	 *	Passive			True		Absent
	 *	Locally Active		True		Present
	 *	Globally Active		False		Present
	 */

	if (win->accepts_focus)
		inputmodel = win->take_focus ? "Locally Active" : "Passive";
	else
		inputmodel = win->take_focus ? "Globally Active" : "No Input";

	return (inputmodel);
}

