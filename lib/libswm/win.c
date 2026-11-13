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
 * Window and workspace predicates.
 * Pure logic — no I/O, no platform calls.
 */

#include "lib/libswm/swm_internal.h"

/* Is win on the free (root) workspace? */
bool
win_free(struct swm_win *win)
{
	return (win && win->ws == win->s->r->ws);
}

bool
win_transient(struct swm_win *win)
{
	return (win->parent != NULL);
}

/*
 * A modal: a transient (an xdg toplevel with a parent, a session's
 * surface with one) or a window its backend marks modal (an X11
 * _NET_WM_STATE_MODAL or WM_TRANSIENT_FOR window; swm-wl keeps no
 * parent for an X11 one).  A GTK file chooser is an xdg toplevel
 * with a parent; xdg-dialog-v1's modal flag is not asked, GTK 3
 * never sends it.
 */
bool
win_modal(struct swm_win *win)
{
	return (win_transient(win) || win->modal);
}

bool
win_notile(struct swm_win *win)
{
	return (win_transient(win) || win->quirks & SWM_Q_NOTILE);
}

bool
win_floating(struct swm_win *win)
{
	return (win_notile(win) || win->ewmh_flags & SWM_F_UNTILED ||
	    ws_floating(win->ws) || WINDOCK(win) || win_below(win));
}

bool
win_tiled(struct swm_win *win)
{
	return (!HIDDEN(win) && !win_floating(win) && !WINDESKTOP(win));
}

bool
win_focused(struct swm_win *win)
{
	return (win->s->focus == win);
}

bool
win_raised(struct swm_win *win)
{
	return (win->ws->focus_raise == win ||
	    (win->ws->always_raise && win->ws->focus == win));
}

bool
win_main(struct swm_win *win)
{
	return (win->main == win);
}

bool
win_related(struct swm_win *w1, struct swm_win *w2)
{
	return (w1 && w2 && w1->main == w2->main);
}

/*
 * win, its screen and workspace set, into their lists: the workspace's
 * after its parent or its main when they share it, else where
 * spawn_position puts it beside the focused window; the screen's
 * managed list; and its focus and priority queues behind the focused
 * window, else at their heads.
 */
void
win_insert(struct swm_win *win)
{
	struct swm_screen	*s = win->s;
	struct swm_workspace	*ws = win->ws;
	struct swm_win		*w;

	if (win->parent && ws == win->parent->ws)
		TAILQ_INSERT_AFTER(&ws->winlist, win->parent, win, entry);
	else if (!win_main(win) && ws == win->main->ws)
		TAILQ_INSERT_AFTER(&ws->winlist, win->main, win, entry);
	else if (ws->focus && spawn_position == SWM_STACK_ABOVE)
		TAILQ_INSERT_AFTER(&ws->winlist, ws->focus, win, entry);
	else if (ws->focus && spawn_position == SWM_STACK_BELOW)
		TAILQ_INSERT_BEFORE(ws->focus, win, entry);
	else
		TAILQ_INSERT_TAIL(&ws->winlist, win, entry);

	TAILQ_INSERT_TAIL(&s->managed, win, manage_entry);
	s->managed_count++;

	if (s->focus && (w = TAILQ_FIRST(&s->fl)))
		TAILQ_INSERT_AFTER(&s->fl, w, win, focus_entry);
	else
		TAILQ_INSERT_HEAD(&s->fl, win, focus_entry);
	if (s->focus && (w = TAILQ_FIRST(&s->priority)))
		TAILQ_INSERT_AFTER(&s->priority, w, win, priority_entry);
	else
		TAILQ_INSERT_HEAD(&s->priority, win, priority_entry);
}

/* win out of every list win_insert put it in, and the iconified list. */
void
win_remove(struct swm_win *win)
{
	struct swm_screen	*s = win->s;

	if (HIDDEN(win)) {
		TAILQ_REMOVE(&s->iconified, win, iconify_entry);
		win->ewmh_flags &= ~SWM_F_HIDDEN;
	}
	TAILQ_REMOVE(&win->ws->winlist, win, entry);
	TAILQ_REMOVE(&s->fl, win, focus_entry);
	TAILQ_REMOVE(&s->priority, win, priority_entry);
	TAILQ_REMOVE(&s->managed, win, manage_entry);
	s->managed_count--;
}

bool
win_prioritized(struct swm_win *win)
{
	return (TAILQ_FIRST(&win->s->priority) == win);
}

/*
 * Explicit per-window stacking state, or SWM_LAYER_INVALID when the
 * window has none.
 */
static enum swm_layer
win_layer_own(struct swm_win *win)
{
	if (win_raised(win))
		return (SWM_LAYER_RAISED);
	if (WINDESKTOP(win))
		return (SWM_LAYER_DESKTOP);
	if (win_below(win))
		return (SWM_LAYER_BELOW);
	if (FULLSCREEN(win))
		return (SWM_LAYER_FULLSCREEN);
	if (MAXIMIZED(win))
		return (SWM_LAYER_MAXIMIZED);
	if (WINDOCK(win))
		return (SWM_LAYER_DOCK);
	return (SWM_LAYER_INVALID);
}

/*
 * Stacking layer for a window.  Explicit per-window states (raised,
 * fullscreen, maximized, ...) always win.  A transient with no
 * explicit state of its own rides its main window's layer instead of
 * being promoted to ABOVE for merely being floating — a dialog must
 * never float above an unrelated window that covers its main.  The
 * transient hop is a single non-recursive step so a corrupt main
 * cycle can never recurse.
 */
enum swm_layer
win_layer(struct swm_win *win)
{
	enum swm_layer	l;

	l = win_layer_own(win);
	if (l != SWM_LAYER_INVALID)
		return (l);

	if (win->main != NULL && win->main != win) {
		win = win->main;
		l = win_layer_own(win);
		if (l != SWM_LAYER_INVALID)
			return (l);
	}

	if (win_floating(win))
		return (SWM_LAYER_ABOVE);
	return (SWM_LAYER_TILED);
}

bool
ws_focused(struct swm_workspace *ws)
{
	return (ws->r && ws->s->r_focus == ws->r);
}

/*
 * Mapped, or to be mapped with its workspace: not hidden, and its
 * workspace maps every window or this one is the focus's (spectrwm's).
 */
bool
win_mapped_ws(struct swm_win *win)
{
	return (win && (win->mapped || (!HIDDEN(win) &&
	    (!ws_maponfocus(win->ws) || win_related(win->ws->focus, win)))));
}

bool
ws_maponfocus(struct swm_workspace *ws)
{
	return (ws->cur_layout->flags & SWM_L_MAPONFOCUS);
}

bool
ws_floating(struct swm_workspace *ws)
{
	return (ws && ws->cur_layout->flags & SWM_L_NOTILE);
}

bool
win_below(struct swm_win *win)
{
	return (BELOW(win) || (((win_free(win) && !win_focused(win)) ||
	    !win_related(get_ws_focus(win->ws), win) || (ws_focused(win->ws) &&
	    win_free(win->s->focus))) && ((FULLSCREEN(win) &&
	    fullscreen_unfocus == SWM_UNFOCUS_QUICK_BELOW) || (MAXIMIZED(win) &&
	    maximized_unfocus == SWM_UNFOCUS_QUICK_BELOW))));
}

int
win_border(struct swm_win *win)
{
	return (win->bordered ? border_width : 0);
}

bool
ws_maxstack(struct swm_workspace *ws)
{
	return (ws->cur_layout == &layouts[SWM_MAX_STACK]);
}

bool
ws_maxstack_prior(struct swm_workspace *ws)
{

	return (ws->prev_layout == &layouts[SWM_MAX_STACK]);
}

/*
 * get_main_window: find the "main" window on a workspace.
 *
 * In non-max layouts, returns the first non-hidden, non-floating (tiled)
 * window.  Falls back to the first non-hidden main window (win_main()).
 * Returns NULL if the workspace is empty or all windows are hidden.
 */
struct swm_win *
get_main_window(struct swm_workspace *ws)
{
	struct swm_win	*mwin = NULL;

	if (ws == NULL)
		return (NULL);

	/* Use the first tiled window, unless layout is max. */
	if (!ws_maxstack(ws)) {
		TAILQ_FOREACH(mwin, &ws->winlist, entry) {
			if (HIDDEN(mwin))
				continue;
			if (!win_floating(mwin))
				break;
		}
	}

	/* Fallback to the first 'main' window. */
	if (mwin == NULL)
		TAILQ_FOREACH(mwin, &ws->winlist, entry)
			if (!HIDDEN(mwin) && win_main(mwin))
				break;

	return (mwin);
}

/*
 * win's EWMH state flags set to pending, and what follows from each
 * that changed: the iconified list and the backend's unmap, the float
 * geometry, the frame.  Returns the flags that changed.
 */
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

/*
 * The unfocus policy (maximized_unfocus, fullscreen_unfocus) on the
 * windows of ws not related to win.  Each window it changes gets its
 * new flags through apply, or ewmh_apply_flags when apply is NULL; a
 * quick_below counts as changed with its flags as they were, for the
 * restack.  Returns how many changed.
 */
int
swm_apply_unfocus(struct swm_workspace *ws, struct swm_win *win,
    void (*apply)(struct swm_win *, uint32_t))
{
	struct swm_win	*w;
	uint32_t	newf;
	int		count = 0;

	if (ws == NULL)
		return (0);

	if (ws_maxstack(ws))
		return (0);

	if (maximized_unfocus == SWM_UNFOCUS_NONE &&
	    fullscreen_unfocus == SWM_UNFOCUS_NONE)
		return (0);

	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (win_related(w, win))
			continue;

		newf = w->ewmh_flags;

		if (MAXIMIZED(w))
			switch (maximized_unfocus) {
			case SWM_UNFOCUS_RESTORE:
				newf &= ~SWM_F_MAXIMIZED;
				break;
			case SWM_UNFOCUS_ICONIFY:
				newf |= SWM_F_HIDDEN;
				break;
			case SWM_UNFOCUS_FLOAT:
				newf = (newf | SWM_F_ABOVE) &
				    ~SWM_F_MAXIMIZED;
				break;
			case SWM_UNFOCUS_BELOW:
				newf |= SWM_F_BELOW;
				break;
			case SWM_UNFOCUS_QUICK_BELOW:
				/* Stacking-only; no flag mutation. */
				break;
			default:
				break;
			}

		if (FULLSCREEN(w))
			switch (fullscreen_unfocus) {
			case SWM_UNFOCUS_RESTORE:
				newf &= ~SWM_F_FULLSCREEN;
				break;
			case SWM_UNFOCUS_ICONIFY:
				newf |= SWM_F_HIDDEN;
				break;
			case SWM_UNFOCUS_FLOAT:
				newf = (newf | SWM_F_ABOVE) &
				    ~SWM_F_FULLSCREEN;
				break;
			case SWM_UNFOCUS_BELOW:
				newf |= SWM_F_BELOW;
				break;
			case SWM_UNFOCUS_QUICK_BELOW:
				break;
			default:
				break;
			}

		if (newf != w->ewmh_flags || (MAXIMIZED(w) &&
		    maximized_unfocus == SWM_UNFOCUS_QUICK_BELOW) ||
		    (FULLSCREEN(w) &&
		    fullscreen_unfocus == SWM_UNFOCUS_QUICK_BELOW)) {
			if (apply != NULL)
				apply(w, newf);
			else
				ewmh_apply_flags(w, newf);
			count++;
		}
	}

	return (count);
}

/*
 * The iconified windows uniconify offers on region r, each to fn, in
 * uniconify_order: by workspace, r's own then the free ones; or by
 * when they were iconified, earliest or latest first, r's and free.
 */
void
win_iconified_each(struct swm_region *r,
    void (*fn)(struct swm_win *, void *), void *arg)
{
	struct swm_screen	*s = r->s;
	struct swm_win		*w;

	switch (uniconify_order) {
	case SWM_ORDER_WORKSPACE:
		TAILQ_FOREACH(w, &r->ws->winlist, entry)
			if (HIDDEN(w))
				fn(w, arg);
		TAILQ_FOREACH(w, &s->r->ws->winlist, entry)
			if (HIDDEN(w) && w->ws != r->ws)
				fn(w, arg);
		break;
	case SWM_ORDER_EARLIEST:
		TAILQ_FOREACH_REVERSE(w, &s->iconified, swm_win_list,
		    iconify_entry)
			if (win_free(w) || w->ws == r->ws)
				fn(w, arg);
		break;
	case SWM_ORDER_LATEST:
		TAILQ_FOREACH(w, &s->iconified, iconify_entry)
			if (win_free(w) || w->ws == r->ws)
				fn(w, arg);
		break;
	}
}
