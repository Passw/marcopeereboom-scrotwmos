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
 * Focus policy — pure data structure operations.
 *
 * All functions here operate on the in-memory TAILQ/RB structures.
 * The backend calls update_focus() after these to issue platform
 * set_input_focus / draw_frame / etc.
 */

#include "lib/libswm/swm_internal.h"


/* --- Focus queries ------------------------------------------------------- */

/*
 * Get the window that should have focus on a given workspace.
 * Returns ws->focus if visible, otherwise falls back to the
 * most-recently-used unrelated window.
 */
struct swm_win *
get_ws_focus(struct swm_workspace *ws)
{
	struct swm_win		*winfocus = NULL;

	if (ws == NULL)
		return (NULL);

	if (ws->focus && !HIDDEN(ws->focus))
		winfocus = ws->focus;
	else
		winfocus = get_ws_focus_prev(ws);

	return (winfocus);
}

/*
 * Find the most-recently-used window on this workspace that is
 * not hidden and not related to the current focus.
 */
struct swm_win *
get_ws_focus_prev(struct swm_workspace *ws)
{
	struct swm_win	*w;

	TAILQ_FOREACH(w, &ws->s->fl, focus_entry)
		if (w->ws == ws && !HIDDEN(w) && w != ws->focus &&
		    !win_related(w, ws->focus))
			break;
	return (w);
}

/* Next entry after the current focus in the screen MRU list. */
struct swm_win *
get_focus_prev(struct swm_screen *s)
{
	if (s->focus)
		return (TAILQ_NEXT(s->focus, focus_entry));
	else
		return (TAILQ_FIRST(&s->fl));
}

/*
 * Follow the focus_redirect chain from win->main.
 * This handles transient windows that redirect focus to a child.
 */
struct swm_win *
get_focus_magic(struct swm_win *win)
{
	struct swm_win	*winfocus = NULL;
	int		i, wincount;

	DNPRINTF(SWM_D_FOCUS, "win %#lx\n", WINID(win));
	if (win == NULL)
		return (win);

	winfocus = win->main;

	if (winfocus->focus_redirect == NULL)
		return (winfocus);

	/* Put limit just in case a redirect loop exists. */
	wincount = count_win(winfocus->ws, SWM_COUNT_NORMAL);
	for (i = 0; i < wincount; ++i) {
		if (winfocus->focus_redirect == NULL)
			break;

		if (HIDDEN(winfocus->focus_redirect))
			break;

		/*
		 * In spectrwm, validate_win() checks if the window
		 * still exists via XCB.  In the pure data model, windows
		 * are always valid while in the list — the backend removes
		 * them when destroyed.  Skip the check.
		 */

		winfocus = winfocus->focus_redirect;
	}

	return (winfocus);
}

/*
 * The modal shown on ws, the most recently focused first: NULL for
 * none.  An iconified one is not shown.
 */
struct swm_win *
ws_modal(struct swm_workspace *ws)
{
	struct swm_win	*w;

	if (ws == NULL)
		return (NULL);
	TAILQ_FOREACH(w, &ws->s->fl, focus_entry)
		if (w->ws == ws && w->mapped && !HIDDEN(w) && win_modal(w))
			return (w);
	return (NULL);
}

/*
 * The window focus-follows-pointer focuses, the pointer on w: w, or,
 * while a modal is shown on w's workspace, that modal.  The pointer
 * on the modal's parent or on another window there leaves the modal
 * the focus; a modal on another workspace does not count.
 */
struct swm_win *
pointer_focus_win(struct swm_win *w)
{
	struct swm_win	*m;

	if (w == NULL || (m = ws_modal(w->ws)) == NULL)
		return (w);
	return (m);
}

/*
 * Determine which window should get focus when 'win' goes away
 * (unmapped, closed, transferred to another workspace).
 *
 * Follows the focus_close policy from config.
 */
struct swm_win *
get_focus_other(struct swm_win *win)
{
	struct swm_win		*w, *winfocus = NULL;
	struct swm_win_list	*wl = NULL;
	struct swm_workspace	*ws = NULL;

	if (!(win && win->ws))
		goto done;

	ws = win->ws;
	wl = &ws->winlist;

	DNPRINTF(SWM_D_FOCUS, "win %#lx, focus: %#lx, focus_prev: %#lx, "
	    "focus_close: %d, focus_close_wrap: %d, focus_default: %d\n",
	    WINID(win), WINID(ws->focus), WINID(get_ws_focus_prev(ws)),
	    focus_close, focus_close_wrap, focus_default);

	if (ws->focus == NULL) {
		/* Fallback to default. */
		if (focus_default == SWM_STACK_TOP) {
			TAILQ_FOREACH_REVERSE(winfocus, wl, swm_win_list,
			    entry)
				if (!HIDDEN(winfocus) && winfocus != win)
					break;
		} else {
			TAILQ_FOREACH(winfocus, wl, entry)
				if (!HIDDEN(winfocus) && winfocus != win)
					break;
		}

		goto done;
	}

	if (ws->focus != win && !HIDDEN(ws->focus)) {
		winfocus = ws->focus;
		goto done;
	}

	/* FOCUSPREV quirk: try previously focused window. */
	if (win->quirks & SWM_Q_FOCUSPREV) {
		winfocus = get_ws_focus_prev(ws);
		if (winfocus)
			goto done;
	}

	if (ws->focus == win && win_transient(win)) {
		w = win->parent;
		if (w && w != win && w->ws == ws && !HIDDEN(w)) {
			winfocus = w;
			goto done;
		}
	}

	if (ws->cur_layout->flags & SWM_L_FOCUSPREV) {
		winfocus = get_ws_focus_prev(ws);
		if (winfocus)
			goto done;
	}

	switch (focus_close) {
	case SWM_STACK_BOTTOM:
		TAILQ_FOREACH(winfocus, wl, entry)
			if (!HIDDEN(winfocus) && winfocus != win)
				break;
		break;
	case SWM_STACK_TOP:
		TAILQ_FOREACH_REVERSE(winfocus, wl, swm_win_list, entry)
			if (!HIDDEN(winfocus) && winfocus != win)
				break;
		break;
	case SWM_STACK_ABOVE:
		winfocus = TAILQ_NEXT(win, entry);
		while (winfocus && HIDDEN(winfocus))
			winfocus = TAILQ_NEXT(winfocus, entry);

		if (winfocus == NULL) {
			if (focus_close_wrap) {
				TAILQ_FOREACH(winfocus, wl, entry)
					if (!HIDDEN(winfocus) &&
					    winfocus != win)
						break;
			} else {
				TAILQ_FOREACH_REVERSE(winfocus, wl,
				    swm_win_list, entry)
					if (!HIDDEN(winfocus) &&
					    winfocus != win)
						break;
			}
		}
		break;
	case SWM_STACK_PRIOR:
		winfocus = get_ws_focus_prev(ws);
		break;
	case SWM_STACK_BELOW:
		winfocus = TAILQ_PREV(win, swm_win_list, entry);
		while (winfocus && HIDDEN(winfocus))
			winfocus = TAILQ_PREV(winfocus, swm_win_list, entry);

		if (winfocus == NULL) {
			if (focus_close_wrap) {
				TAILQ_FOREACH_REVERSE(winfocus, wl,
				    swm_win_list, entry)
					if (!HIDDEN(winfocus) &&
					    winfocus != win)
						break;
			} else {
				TAILQ_FOREACH(winfocus, wl, entry)
					if (!HIDDEN(winfocus) &&
					    winfocus != win)
						break;
			}
		}
		break;
	}
done:
	DNPRINTF(SWM_D_FOCUS, "winfocus: %#lx\n", WINID(winfocus));
	return (winfocus);
}

/*
 * The window focus moves to from cur, next or back along ws's list,
 * around: a main window shown, none that quirks out of the cycle.  With
 * no cur, the first (or last) shown.  NULL, or cur, for nowhere to go.
 * A cur on another list (a free window) walks its own first, then ws's.
 */
struct swm_win *
win_cycle(struct swm_workspace *ws, struct swm_win *cur, bool next)
{
	struct swm_win	*w;
	int		 i, n;

	if (cur == NULL) {
		w = next ? TAILQ_FIRST(&ws->winlist) :
		    TAILQ_LAST(&ws->winlist, swm_win_list);
		while (w != NULL && HIDDEN(w))
			w = next ? TAILQ_NEXT(w, entry) :
			    TAILQ_PREV(w, swm_win_list, entry);
		return (w);
	}
	n = count_win(ws, SWM_COUNT_ALL);
	if (cur->ws != NULL && cur->ws != ws)
		n += count_win(cur->ws, SWM_COUNT_ALL);
	w = cur->main;
	for (i = 0; i < n; i++) {
		w = next ? TAILQ_NEXT(w, entry) :
		    TAILQ_PREV(w, swm_win_list, entry);
		if (w == NULL)
			w = next ? TAILQ_FIRST(&ws->winlist) :
			    TAILQ_LAST(&ws->winlist, swm_win_list);
		if (w == NULL)
			break;
		if (HIDDEN(w) || !win_main(w))
			continue;
		if (w->quirks & SWM_Q_NOFOCUSCYCLE)
			continue;
		break;
	}
	return (w);
}

/*
 * The next urgent window after cur, on through every workspace from
 * the one of index d, the root's (idx -1) among them, around to cur.
 * NULL: none.
 */
struct swm_win *
win_urgent_next(struct swm_screen *s, struct swm_win *cur, int d)
{
	struct swm_workspace	*ws;
	struct swm_win		*head = cur, *found = NULL;
	int			 i;

	for (i = 0; i <= workspace_limit + 1; i++) {
		if (head == NULL) {
			ws = workspace_lookup(s,
			    (d + i + 1) % (workspace_limit + 1) - 1);
			if (ws != NULL)
				head = TAILQ_FIRST(&ws->winlist);
		}
		while (head != NULL) {
			if (head == cur) {
				if (i > 0) {
					found = NULL;
					break;
				}
			} else if (win_urgent(head)) {
				found = head;
				break;
			}
			head = TAILQ_NEXT(head, entry);
		}
		if (found != NULL)
			break;
	}
	return (found);
}

/* --- Focus setters ------------------------------------------------------- */

/*
 * Set screen-level focus: move 'win' to head of the MRU list
 * and update ws->focus.  Pure data structure operation — the
 * backend calls update_focus() afterward for platform effects.
 */
void
set_focus(struct swm_screen *s, struct swm_win *win)
{
	DNPRINTF(SWM_D_FOCUS, "screen:%d win:%#lx\n", s->idx, WINID(win));

	if (win == NULL) {
		s->focus = NULL;
		return;
	}

	if (win->s != s)
		return;

	TAILQ_REMOVE(&s->fl, win, focus_entry);
	TAILQ_INSERT_HEAD(&s->fl, win, focus_entry);

	set_ws_focus(win->ws, win);
	s->focus = win;
}

/*
 * Place 'win' at the second position in the MRU list (just after
 * the current head), or at head if no workspace focus.
 */
void
set_focus_prev(struct swm_win *win)
{
	struct swm_win		*w;

	DNPRINTF(SWM_D_FOCUS, "win: %#lx\n", WINID(win));
	if (win == NULL || win->ws == NULL)
		return;

	if (win->ws->focus) {
		w = TAILQ_FIRST(&win->s->fl);
		if (win != w) {
			TAILQ_REMOVE(&win->s->fl, win, focus_entry);
			TAILQ_INSERT_AFTER(&win->s->fl, w, win, focus_entry);
		}
	} else {
		TAILQ_REMOVE(&win->s->fl, win, focus_entry);
		TAILQ_INSERT_HEAD(&win->s->fl, win, focus_entry);
	}
}

/*
 * Set workspace-level focus.  Updates ws->focus, clears focus_raise,
 * and maintains the focus_redirect chain for transients.
 */
void
set_ws_focus(struct swm_workspace *ws, struct swm_win *win)
{
	struct swm_win	*w;

	if (ws == NULL || win == NULL)
		return;

	DNPRINTF(SWM_D_FOCUS, "screen:%d ws:%d win:%#lx\n", ws->s->idx,
	    ws->idx, WINID(win));

	/* The window's own workspace, as spectrwm's set_ws_focus. */
	if (win->ws == NULL)
		return;
	if ((w = win->ws->focus) != win) {
		win->ws->focus = win;
		win->ws->focus_raise = NULL;
		/*
		 * The old focus's layer, and an always-raised new one's, once
		 * the focus is the new one's: win_raised reads it.
		 */
		if (w != NULL)
			update_win_layer(w);
		if (win->ws->always_raise)
			update_win_layer(win);
	}
	set_focus_redirect(win);
}

/*
 * Set focus_redirect along the transient parent chain so that
 * focus can be restored to the right transient child later.
 */
void
set_focus_redirect(struct swm_win *win)
{
	struct swm_win	*w;
	int		i;

	if (win == NULL || win->parent == NULL || win_noinput(win))
		return;

	/* Walk transient chain upward, setting redirects. */
	w = win;
	for (i = 0; w && w->parent && i < win->s->managed_count; i++) {
		/* Transient loop shouldn't occur. */
		if (w->parent == win)
			break;
		w->parent->focus_redirect = w;
		w = w->parent;
	}

	win->focus_redirect = NULL; /* Clear any redirect from this window. */
}
