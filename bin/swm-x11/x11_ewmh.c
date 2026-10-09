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
 * EWMH/ICCCM support for the X11 backend.
 *
 * Extracted from spectrwm.c.  Functions keep their spectrwm.c names and
 * behavior; only types were translated per the libswm/x11 split
 * (struct ws_win -> struct swm_win, X11-only win/screen fields routed
 * through X11_WIN()/X11_SCREEN(), EWMH_F_* -> SWM_F_*, etc.).
 *
 * Public API (declared in x11.h):
 *
 *   get_atom_from_string()            intern an atom by name
 *   ewmh_setup()                      intern all EWMH atoms, set root props
 *   ewmh_get_window_type()            read _NET_WM_WINDOW_TYPE -> win->type
 *   ewmh_update_actions()             write _NET_WM_ALLOWED_ACTIONS
 *   ewmh_apply_flags()                apply new ewmh_flags, return changed mask
 *   ewmh_update_wm_state()            write _NET_WM_STATE from win->ewmh_flags
 *   ewmh_update_win_state()           toggle/add/remove one _NET_WM_STATE atom
 *   ewmh_get_wm_state()               read _NET_WM_STATE -> win->ewmh_flags
 *   ewmh_update_struts()              re-read struts for all managed windows
 *   ewmh_update_desktop_names()       write _NET_DESKTOP_NAMES
 *   ewmh_update_client_list()         write _NET_CLIENT_LIST
 *   ewmh_update_client_list_stacking() write _NET_CLIENT_LIST_STACKING
 *   ewmh_update_current_desktop()     write _NET_CURRENT_DESKTOP
 *   ewmh_update_desktops()            write _NET_NUMBER_OF_DESKTOPS
 *
 * Non-static but not yet in x11.h (needed by other backend modules):
 *
 *   ewmh_update_active_window()       write _NET_ACTIVE_WINDOW
 *   ewmh_update_workarea()            write _NET_WORKAREA
 *
 * Static helpers (internal to this file):
 *
 *   ewmh_change_wm_state()            map one _NET_WM_STATE atom + action
 *   print_strut()                     debug-print a struct swm_strut
 *   ewmh_get_strut()                  read _NET_WM_STRUT{,_PARTIAL} for one win
 *   ewmh_get_desktop_names()          read _NET_DESKTOP_NAMES -> ws->name
 *   ewmh_update_desktop_viewports()   write _NET_DESKTOP_VIEWPORT
 */

#include "x11.h"

/* --- External dependencies not yet extracted ----------------------------- */

/*
 * Defined in libswm/swm.c as a plain global (like spectrwm.c's), but not
 * yet declared in any shared header.
 */
extern int		workspace_limit;

/*
 * Used throughout spectrwm.c's action code, not just here; belongs in
 * x11_action.c (or similar) once that module is extracted. Needed by
 * ewmh_update_current_desktop(). Not yet declared anywhere.
 */
struct swm_region	*get_current_region(struct swm_screen *);

/*
 * Window (un)map bookkeeping; belongs in x11_manage.c once extracted.
 * Needed by ewmh_apply_flags(). Not yet declared anywhere.
 */
bool			 unmap_window(struct swm_win *);

/*
 * load_float_geom/store_float_geom are now non-static in libswm/layout.c,
 * prototyped in swm_internal.h (included via x11.h → swm_internal.h).
 */

/* --- Forward declarations (defined later in this file) -------------------
 *
 * ewmh_get_desktop_names() is also called from main.c's propertynotify()
 * (a pager changed _NET_DESKTOP_NAMES), so it is non-static and prototyped
 * in x11.h.
 */

static void	ewmh_update_desktop_viewports(struct swm_screen *);

/* --- _NET_WM_STATE client-message actions --------------------------------
 *
 * Not provided by any xcb-util header; spectrwm.c defines these itself.
 */
#define _NET_WM_STATE_REMOVE	0    /* remove/unset property */
#define _NET_WM_STATE_ADD	1    /* add/set property */
#define _NET_WM_STATE_TOGGLE	2    /* toggle property */

/* --- Action/state property sizing ----------------------------------------- */

#define SWM_EWMH_ACTION_COUNT_MAX	(11)

/* --- _NET_WM_WINDOW_TYPE atom -> SWM_WT_* flag table ----------------------- */

#define EWMH_WINDOW_TYPE_COUNT		(14)

struct ewmh_window_type {
	const char	*name;
	int		id;
	uint32_t	flag;
};

static const struct ewmh_window_type ewmh_window_types[EWMH_WINDOW_TYPE_COUNT] = {
	{"DESKTOP", _NET_WM_WINDOW_TYPE_DESKTOP, SWM_WT_DESKTOP},
	{"DOCK", _NET_WM_WINDOW_TYPE_DOCK, SWM_WT_DOCK},
	{"TOOLBAR", _NET_WM_WINDOW_TYPE_TOOLBAR, SWM_WT_TOOLBAR},
	{"MENU", _NET_WM_WINDOW_TYPE_MENU, SWM_WT_MENU},
	{"UTILITY", _NET_WM_WINDOW_TYPE_UTILITY, SWM_WT_UTILITY},
	{"SPLASH", _NET_WM_WINDOW_TYPE_SPLASH, SWM_WT_SPLASH},
	{"DIALOG", _NET_WM_WINDOW_TYPE_DIALOG, SWM_WT_DIALOG},
	{"DROPDOWN_MENU", _NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
	    SWM_WT_DROPDOWN_MENU},
	{"POPUP_MENU", _NET_WM_WINDOW_TYPE_POPUP_MENU, SWM_WT_POPUP_MENU},
	{"TOOLTIP", _NET_WM_WINDOW_TYPE_TOOLTIP, SWM_WT_TOOLTIP},
	{"NOTIFICATION", _NET_WM_WINDOW_TYPE_NOTIFICATION,
	    SWM_WT_NOTIFICATION},
	{"COMBO", _NET_WM_WINDOW_TYPE_COMBO, SWM_WT_COMBO},
	{"DND", _NET_WM_WINDOW_TYPE_DND, SWM_WT_DND},
	{"NORMAL", _NET_WM_WINDOW_TYPE_NORMAL, SWM_WT_NORMAL},
};

/* --- Atom lookup ----------------------------------------------------------- */

xcb_atom_t
get_atom_from_string(const char *str)
{
	xcb_intern_atom_cookie_t	c;
	xcb_intern_atom_reply_t		*r;
	xcb_atom_t			atom;

	c = xcb_intern_atom(conn, 0, strlen(str), str);
	r = xcb_intern_atom_reply(conn, c, NULL);
	if (r) {
		atom = r->atom;
		free(r);
		return (atom);
	}
	return (XCB_ATOM_NONE);
}

/* --- Setup ------------------------------------------------------------------ */

/*
 * Intern all EWMH atoms and set root window properties for a single screen.
 *
 * spectrwm.c's setup_ewmh() was a void(void) function that iterated all
 * screens internally.  The libswm split has the caller iterate screens and
 * call ewmh_setup() once per screen.  Atom interning is connection-global
 * (idempotent), so a static flag avoids redundant round-trips.
 */
void
ewmh_setup(struct swm_screen *s)
{
	static bool			atoms_interned = false;
	xcb_window_t			root, swmwin;
	int				i;

	/* Atom interning is connection-global; do it once. */
	if (!atoms_interned) {
		for (i = 0; i < SWM_EWMH_HINT_MAX; i++)
			ewmh[i].atom = get_atom_from_string(ewmh[i].name);
		atoms_interned = true;
	}

	root = X11_SCREEN(s)->root;
	swmwin = X11_SCREEN(s)->swmwin;

	/* Set up _NET_SUPPORTING_WM_CHECK. */
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
	    swmwin, ewmh[_NET_WM_NAME].atom, a_utf8_string,
	    8, strlen("scrotwmos"), "scrotwmos");
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root,
	    a_net_wm_check, XCB_ATOM_WINDOW, 32, 1, &swmwin);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, swmwin,
	    a_net_wm_check, XCB_ATOM_WINDOW, 32, 1, &swmwin);

	{
		uint32_t	pid = getpid();
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
		    swmwin, a_net_wm_pid, XCB_ATOM_CARDINAL, 32, 1, &pid);
	}

	/* Report supported atoms. */
	xcb_delete_property(conn, root, a_net_supported);
	for (i = 0; i < SWM_EWMH_HINT_MAX; i++)
		xcb_change_property(conn, XCB_PROP_MODE_APPEND, root,
		    a_net_supported, XCB_ATOM_ATOM, 32, 1,
		    &ewmh[i].atom);

	ewmh_update_desktops(s);
	ewmh_get_desktop_names(s);
	ewmh_update_desktop_viewports(s);
}

/* --- Window type ------------------------------------------------------------ */

void
ewmh_get_window_type(struct swm_win *win)
{
	xcb_get_property_reply_t	*r;
	xcb_get_property_cookie_t	c;
	xcb_atom_t			*type;
	int				i, j, n;

	c = xcb_get_property(conn, 0, X11_WIN(win)->id,
	    ewmh[_NET_WM_WINDOW_TYPE].atom, XCB_ATOM_ATOM, 0, UINT32_MAX);
	r = xcb_get_property_reply(conn, c, NULL);
	if (r == NULL)
		return;

	type = xcb_get_property_value(r);
	n = xcb_get_property_value_length(r) / sizeof(xcb_atom_t);

	win->type = 0;
	for (i = 0; i < n; i++)
		for (j = 0; j < EWMH_WINDOW_TYPE_COUNT; j++)
			if (type[i] == ewmh[ewmh_window_types[j].id].atom)
				win->type |= ewmh_window_types[j].flag;
	free(r);
}

/* --- Allowed actions --------------------------------------------------------- */

void
ewmh_update_actions(struct swm_win *win)
{
	xcb_atom_t		action[SWM_EWMH_ACTION_COUNT_MAX];
	int			n = 0;

	if (win == NULL)
		return;

	if (win_floating(win) && !FULLSCREEN(win) && !MAXIMIZED(win)) {
		action[n++] = ewmh[_NET_WM_ACTION_MOVE].atom;
		action[n++] = ewmh[_NET_WM_ACTION_RESIZE].atom;
	}

	action[n++] = ewmh[_NET_WM_ACTION_MINIMIZE].atom;
	action[n++] = ewmh[_NET_WM_ACTION_MAXIMIZE_HORZ].atom;
	action[n++] = ewmh[_NET_WM_ACTION_MAXIMIZE_VERT].atom;
	action[n++] = ewmh[_NET_WM_ACTION_FULLSCREEN].atom;
	action[n++] = ewmh[_NET_WM_ACTION_CHANGE_DESKTOP].atom;
	action[n++] = ewmh[_NET_WM_ACTION_CLOSE].atom;

	if (!win_notile(win))
		action[n++] = ewmh[_NET_WM_ACTION_ABOVE].atom;

	action[n++] = ewmh[_NET_WM_ACTION_BELOW].atom;

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_WIN(win)->id,
	    ewmh[_NET_WM_ALLOWED_ACTIONS].atom, XCB_ATOM_ATOM, 32, n, action);
}

/* --- WM state ---------------------------------------------------------------- */

/*
 * Map a single _NET_WM_STATE atom + action to a flag change.
 * Returns the set of flags that actually changed.
 */
uint32_t
ewmh_change_wm_state(struct swm_win *win, xcb_atom_t state, long action)
{
	uint32_t		flag = 0;
	uint32_t		new_flags;
	uint32_t		ret = 0;

	DNPRINTF(SWM_D_PROP, "win %#lx state:%u action:%ld\n",
	    WINID(win), state, action);

	if (win == NULL)
		goto out;

	if (state == ewmh[_NET_WM_STATE_MAXIMIZED_VERT].atom ||
	    state == ewmh[_NET_WM_STATE_MAXIMIZED_HORZ].atom)
		flag = SWM_F_MAXIMIZED;
	else if (state == ewmh[_NET_WM_STATE_SKIP_TASKBAR].atom)
		flag = SWM_F_SKIP_TASKBAR;
	else if (state == ewmh[_NET_WM_STATE_SKIP_PAGER].atom)
		flag = SWM_F_SKIP_PAGER;
	else if (state == ewmh[_NET_WM_STATE_HIDDEN].atom)
		flag = SWM_F_HIDDEN;
	else if (state == ewmh[_NET_WM_STATE_FULLSCREEN].atom)
		flag = SWM_F_FULLSCREEN;
	else if (state == ewmh[_NET_WM_STATE_ABOVE].atom)
		flag = SWM_F_ABOVE;
	else if (state == ewmh[_NET_WM_STATE_BELOW].atom)
		flag = SWM_F_BELOW;
	else if (state == ewmh[_NET_WM_STATE_DEMANDS_ATTENTION].atom)
		flag = SWM_F_DEMANDS_ATTENTION;
	else if (state == ewmh[_NET_WM_STATE_FOCUSED].atom)
		flag = SWM_F_FOCUSED;
	else if (state == ewmh[_SWM_WM_STATE_MANUAL].atom)
		flag = SWM_F_MANUAL;

	/* Disallow unfloating transients. */
	if (win_transient(win) && flag == SWM_F_ABOVE)
		goto out;

	new_flags = win->ewmh_flags;

	switch (action) {
	case _NET_WM_STATE_REMOVE:
		new_flags &= ~flag;
		break;
	case _NET_WM_STATE_ADD:
		new_flags |= flag;
		break;
	case _NET_WM_STATE_TOGGLE:
		new_flags ^= flag;
		break;
	}

	ret = ewmh_apply_flags(win, new_flags);
out:
	DNPRINTF(SWM_D_PROP, "done\n");
	return (ret);
}

uint32_t
ewmh_apply_flags(struct swm_win *win, uint32_t pending)
{
	uint32_t		changed;

	changed = win->ewmh_flags ^ pending;
	if (changed == 0)
		return (changed);

	DNPRINTF(SWM_D_PROP, "pending: %u\n", pending);

	win->ewmh_flags = pending;

	if (changed & SWM_F_HIDDEN) {
		if (HIDDEN(win)) {
			TAILQ_INSERT_HEAD(&win->s->iconified, win,
			    iconify_entry);
			unmap_window(win);
		} else {
			TAILQ_REMOVE(&win->s->iconified, win, iconify_entry);
			/* Reload floating geometry in case region changed. */
			if (win_floating(win))
				load_float_geom(win);
		}
	}

	if (changed & SWM_F_ABOVE || changed & SWM_F_BELOW) {
		if (ABOVE(win) || BELOW(win))
			load_float_geom(win);
		else if (!MAXIMIZED(win))
			store_float_geom(win);
	}

	if (changed & SWM_F_DEMANDS_ATTENTION)
		draw_frame(win);

	if (changed & SWM_F_MAXIMIZED) {
		/* VERT and/or HORZ changed. */
		if (ABOVE(win) || BELOW(win)) {
			if (!MAXIMIZED(win))
				load_float_geom(win);
			else
				store_float_geom(win);
		}

		draw_frame(win);
	}

	if (changed & SWM_F_FULLSCREEN) {
		if (!FULLSCREEN(win))
			load_float_geom(win);

		win->ewmh_flags &= ~SWM_F_MAXIMIZED;
	}

	DNPRINTF(SWM_D_PROP, "changed: %#x\n", changed);
	return (changed);
}

void
ewmh_update_wm_state(struct swm_win *win)
{
	xcb_atom_t		vals[SWM_EWMH_ACTION_COUNT_MAX + 4]; /* headroom */
	int			n = 0;

	if (MAXIMIZED_VERT(win))
		vals[n++] = ewmh[_NET_WM_STATE_MAXIMIZED_VERT].atom;
	if (MAXIMIZED_HORZ(win))
		vals[n++] = ewmh[_NET_WM_STATE_MAXIMIZED_HORZ].atom;
	if (SKIP_TASKBAR(win))
		vals[n++] = ewmh[_NET_WM_STATE_SKIP_TASKBAR].atom;
	if (SKIP_PAGER(win))
		vals[n++] = ewmh[_NET_WM_STATE_SKIP_PAGER].atom;
	if (HIDDEN(win))
		vals[n++] = ewmh[_NET_WM_STATE_HIDDEN].atom;
	if (FULLSCREEN(win))
		vals[n++] = ewmh[_NET_WM_STATE_FULLSCREEN].atom;
	if (ABOVE(win))
		vals[n++] = ewmh[_NET_WM_STATE_ABOVE].atom;
	if (BELOW(win))
		vals[n++] = ewmh[_NET_WM_STATE_BELOW].atom;
	if (DEMANDS_ATTENTION(win))
		vals[n++] = ewmh[_NET_WM_STATE_DEMANDS_ATTENTION].atom;
	if (FOCUSED(win))
		vals[n++] = ewmh[_NET_WM_STATE_FOCUSED].atom;
	if (MANUAL(win))
		vals[n++] = ewmh[_SWM_WM_STATE_MANUAL].atom;

	if (n > 0)
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
		    X11_WIN(win)->id, ewmh[_NET_WM_STATE].atom, XCB_ATOM_ATOM,
		    32, n, vals);
	else
		xcb_delete_property(conn, X11_WIN(win)->id,
		    ewmh[_NET_WM_STATE].atom);
}

/*
 * Handle a _NET_WM_STATE toggle/add/remove for a single atom.
 *
 * Applies the flag change via ewmh_change_wm_state(), then writes the
 * updated _NET_WM_STATE and _NET_WM_ALLOWED_ACTIONS properties.
 *
 * The full _NET_WM_STATE client-message handler in the event loop may
 * call ewmh_change_wm_state() directly for the two-atom case and the
 * follow/stacking/layout side effects that accompany it.
 */
void
ewmh_update_win_state(struct swm_win *win, xcb_atom_t state, int action)
{
	uint32_t		changed;

	changed = ewmh_change_wm_state(win, state, (long)action);

	if (changed) {
		ewmh_update_wm_state(win);
		ewmh_update_actions(win);
	}
}

/* --- Struts ------------------------------------------------------------------ */

static void
print_strut(struct swm_strut *st)
{
	if (st == NULL)
		return;

	DNPRINTF(SWM_D_MISC, "win %#x left:%u right:%u top:%u bottom:%u "
	    "left_start_y:%u left_end_y:%u right_start_y:%u right_end_y:%u "
	    "top_start_x:%u top_end_x:%u bottom_start_x:%u bottom_end_x:%u\n",
	    X11_WIN(st->win)->id, st->left, st->right, st->top, st->bottom,
	    st->left_start_y, st->left_end_y, st->right_start_y, st->right_end_y,
	    st->top_start_x, st->top_end_x, st->bottom_start_x,
	    st->bottom_end_x);
}

void
ewmh_get_strut(struct swm_win *win)
{
	xcb_get_property_cookie_t	c;
	xcb_get_property_reply_t	*r;
	struct swm_strut		*srt = NULL;
	uint32_t			*pv;

	if (win == NULL)
		return;

	if (X11_WIN(win)->strut) {
		SLIST_REMOVE(&X11_SCREEN(win->s)->struts, X11_WIN(win)->strut,
		    swm_strut, entry);
		free(X11_WIN(win)->strut);
		X11_WIN(win)->strut = NULL;
	}

	/* _NET_WM_STRUT_PARTIAL: CARDINAL[12]/32 */
	c = xcb_get_property(conn, 0, X11_WIN(win)->id,
	    ewmh[_NET_WM_STRUT_PARTIAL].atom, XCB_ATOM_CARDINAL, 0, 12);
	r = xcb_get_property_reply(conn, c, NULL);
	if (r && r->format == 32 && r->length == 12) {
		if ((srt = calloc(1, sizeof(*srt))) == NULL)
			err(1, "ewmh_get_strut: calloc");

		pv = xcb_get_property_value(r);
		srt->left = pv[0];
		srt->right = pv[1];
		srt->top = pv[2];
		srt->bottom = pv[3];
		srt->left_start_y = pv[4];
		srt->left_end_y = pv[5];
		srt->right_start_y = pv[6];
		srt->right_end_y = pv[7];
		srt->top_start_x = pv[8];
		srt->top_end_x = pv[9];
		srt->bottom_start_x = pv[10];
		srt->bottom_end_x = pv[11];
		srt->win = win;

		if (swm_debug)
			print_strut(srt);
	} else {
		free(r);
		/* _NET_WM_STRUT: CARDINAL[4]/32 */
		c = xcb_get_property(conn, 0, X11_WIN(win)->id,
		    ewmh[_NET_WM_STRUT].atom, XCB_ATOM_CARDINAL, 0, 4);
		r = xcb_get_property_reply(conn, c, NULL);
		if (r && r->format == 32 && r->length == 4) {
			if ((srt = calloc(1, sizeof(*srt))) == NULL)
				err(1, "ewmh_get_strut: calloc");

			pv = xcb_get_property_value(r);
			srt->left = pv[0];
			srt->right = pv[1];
			srt->top = pv[2];
			srt->bottom = pv[3];
			srt->win = win;

			if (swm_debug)
				print_strut(srt);
		}
	}

	if (srt) {
		X11_WIN(win)->strut = srt;
		SLIST_INSERT_HEAD(&X11_SCREEN(win->s)->struts, srt, entry);
	}

	free(r);
}

/*
 * Re-read _NET_WM_STRUT_PARTIAL / _NET_WM_STRUT for every managed window
 * on the given screen.  This refreshes the per-screen strut list so that
 * a subsequent geometry recalculation (apply_struts / refresh_strut in the
 * layout path) uses up-to-date data.
 */
void
ewmh_update_struts(struct swm_screen *s)
{
	struct swm_win		*w;

	TAILQ_FOREACH(w, &s->managed, manage_entry)
		ewmh_get_strut(w);
}

/* --- Read WM state ----------------------------------------------------------- */

void
ewmh_get_wm_state(struct swm_win *win)
{
	xcb_atom_t			*states;
	xcb_get_property_cookie_t	c;
	xcb_get_property_reply_t	*r;
	int				i, n;

	if (win == NULL)
		return;

	win->ewmh_flags = 0;

	c = xcb_get_property(conn, 0, X11_WIN(win)->id, ewmh[_NET_WM_STATE].atom,
	    XCB_ATOM_ATOM, 0, UINT32_MAX);
	r = xcb_get_property_reply(conn, c, NULL);
	if (r == NULL)
		return;

	states = xcb_get_property_value(r);
	n = xcb_get_property_value_length(r) / sizeof(xcb_atom_t);

	for (i = 0; i < n; i++)
		ewmh_change_wm_state(win, states[i], _NET_WM_STATE_ADD);

	free(r);
}

/* --- Active window ------------------------------------------------------------ */

void
ewmh_update_active_window(struct swm_screen *s)
{
	xcb_window_t		awid;

	if (s->focus)
		awid = X11_WIN(s->focus)->id;
	else
		awid = XCB_WINDOW_NONE;

	if (awid != X11_SCREEN(s)->active_window) {
		DNPRINTF(SWM_D_FOCUS, "root:%#x win:%#x prev:%#x\n",
		    X11_SCREEN(s)->root, awid, X11_SCREEN(s)->active_window);
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
		    X11_SCREEN(s)->root, ewmh[_NET_ACTIVE_WINDOW].atom,
		    XCB_ATOM_WINDOW, 32, 1, &awid);
		X11_SCREEN(s)->active_window = awid;
	}
}

/* --- Desktops ------------------------------------------------------------------ */

void
ewmh_update_desktop_names(struct swm_screen *s)
{
	struct swm_workspace	*ws;
	char			*name_list = NULL, *p;
	int			i;
	size_t			len = 0, tot = 0;

	for (i = 0; i < workspace_limit; ++i) {
		if ((ws = workspace_lookup(s, i)))
			if (ws->name)
				len += strlen(ws->name);
		++len;
	}

	if ((name_list = calloc(len, sizeof(*name_list))) == NULL)
		err(1, "update_desktop_names: calloc");

	p = name_list;
	for (i = 0; i < workspace_limit; ++i) {
		if ((ws = workspace_lookup(s, i)) && ws->name) {
			len = strlen(ws->name);
			memcpy(p, ws->name, len);
		} else
			len = 0;

		p += len + 1;
		tot += len + 1;
	}

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_DESKTOP_NAMES].atom, a_utf8_string, 8, tot, name_list);

	free(name_list);
}

void
ewmh_get_desktop_names(struct swm_screen *s)
{
	struct swm_workspace		*ws;
	xcb_get_property_reply_t	*gpr;
	xcb_get_property_cookie_t	gpc;
	int				i, n, k;
	char				*names = NULL;

	for (i = 0; i < workspace_limit; ++i) {
		if ((ws = workspace_lookup(s, i))) {
			free(ws->name);
			ws->name = NULL;
		}
	}

	gpc = xcb_get_property(conn, 0, X11_SCREEN(s)->root,
	    ewmh[_NET_DESKTOP_NAMES].atom, a_utf8_string, 0, UINT32_MAX);
	gpr = xcb_get_property_reply(conn, gpc, NULL);
	if (gpr == NULL)
		return;

	names = xcb_get_property_value(gpr);
	n = xcb_get_property_value_length(gpr);

	for (i = 0, k = 0; i < n; ++i) {
		if (*(names + i) != '\0') {
			if ((ws = get_workspace(s, k))) {
				ws->name = strdup(names + i);
				if (ws->name == NULL)
					err(1, "ewmh_get_desktop_names: strdup");
			}
			i += strlen(names + i);
		}
		++k;
	}
	free(gpr);
}

void
ewmh_update_client_list(struct swm_screen *s)
{
	struct swm_win		*w;
	xcb_window_t		*wins;
	int			i;

	DNPRINTF(SWM_D_PROP, "win count: %d\n", s->managed_count);

	if (s->managed_count == 0) {
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
		    X11_SCREEN(s)->root, ewmh[_NET_CLIENT_LIST].atom,
		    XCB_ATOM_WINDOW, 32, 0, NULL);
		return;
	}

	wins = calloc(s->managed_count, sizeof(*wins));
	if (wins == NULL)
		err(1, "ewmh_update_client_list: calloc");

	/* EWMH: _NET_CLIENT_LIST in initial mapping order. */
	i = 0;
	TAILQ_FOREACH(w, &s->managed, manage_entry)
		wins[i++] = X11_WIN(w)->id;

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_CLIENT_LIST].atom, XCB_ATOM_WINDOW, 32, s->managed_count,
	    wins);
	free(wins);
}

void
ewmh_update_client_list_stacking(struct swm_screen *s)
{
	struct swm_stackable	*st;
	xcb_window_t		*wins;
	int			i;

	DNPRINTF(SWM_D_PROP, "win count: %d\n", s->managed_count);

	if (s->managed_count == 0) {
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
		    X11_SCREEN(s)->root,
		    ewmh[_NET_CLIENT_LIST_STACKING].atom,
		    XCB_ATOM_WINDOW, 32, 0, NULL);
		return;
	}

	wins = calloc(s->managed_count, sizeof(*wins));
	if (wins == NULL)
		err(1, "ewmh_update_client_list_stacking: calloc");

	/* EWMH: _NET_CLIENT_LIST_STACKING in bottom-to-top order. */
	i = 0;
	SLIST_FOREACH(st, &X11_SCREEN(s)->stack, entry)
		if (st->type == STACKABLE_WIN)
			wins[i++] = X11_WIN(st->win)->id;

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_CLIENT_LIST_STACKING].atom, XCB_ATOM_WINDOW, 32, i,
	    wins);
	free(wins);
}

void
ewmh_update_current_desktop(struct swm_screen *s)
{
	struct swm_region	*r;
	uint32_t		val;

	if ((r = get_current_region(s)) == NULL)
		return;

	val = r->ws->idx;

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_CURRENT_DESKTOP].atom, XCB_ATOM_CARDINAL, 32, 1, &val);
}

void
ewmh_update_desktops(struct swm_screen *s)
{
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_NUMBER_OF_DESKTOPS].atom, XCB_ATOM_CARDINAL, 32, 1,
	    &workspace_limit);
}

static void
ewmh_update_desktop_viewports(struct swm_screen *s)
{
	uint32_t	*vals;

	/*
	 * EWMH requires one (x,y) pair per desktop.  All viewports are
	 * (0,0) since regions never extend beyond root.
	 */
	if ((vals = calloc(workspace_limit * 2, sizeof(*vals))) == NULL)
		err(1, "ewmh_update_desktop_viewports: calloc");

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_DESKTOP_VIEWPORT].atom, XCB_ATOM_CARDINAL, 32,
	    workspace_limit * 2, vals);
	free(vals);
}

/*
 * libswm's op: a config key changed the workspaces' count or names.  Each
 * desktop has its name and its viewport, so all three go out together.
 */
void
ewmh_update_workspaces(struct swm_screen *s)
{
	ewmh_update_desktops(s);
	ewmh_update_desktop_names(s);
	ewmh_update_desktop_viewports(s);
}

void
ewmh_update_workarea(struct swm_screen *s)
{
	int			i;
	uint32_t		*vals;

	if ((vals = calloc(workspace_limit * 4, sizeof(*vals))) == NULL)
		err(1, "ewmh_update_workarea: calloc");

	DNPRINTF(SWM_D_MISC, "usable: x:%u y:%u w:%d h:%d\n", s->r->g_usable.x,
	    s->r->g_usable.y, s->r->g_usable.w, s->r->g_usable.h);

	/* The usable area of root applies to all desktops. */
	for (i = 0; i < workspace_limit; ++i) {
		vals[i * 4] = s->r->g_usable.x;
		vals[i * 4 + 1] = s->r->g_usable.y;
		vals[i * 4 + 2] = s->r->g_usable.w;
		vals[i * 4 + 3] = s->r->g_usable.h;
	}

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, X11_SCREEN(s)->root,
	    ewmh[_NET_WORKAREA].atom, XCB_ATOM_CARDINAL, 32,
	    workspace_limit * 4, vals);

	free(vals);
}
