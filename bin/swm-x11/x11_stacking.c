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
 * Window stacking order management for the X11 backend.
 *
 * Extracted from spectrwm.c (function -- original line):
 *
 * - st_window_id()             2023   window/frame id for a stackable
 * - print_stackable()          3091   debug: dump one stackable
 * - print_stacking()           3124   debug: dump full stack
 * - new_stackable()             --    synthesized: spectrwm.c open-coded
 *                                     `calloc(sizeof(struct swm_stackable))`
 *                                     at 3 call sites (bar_setup(),
 *                                     manage_window(), new_region()); x11.h
 *                                     wants a single constructor instead
 * - free_stackable()            5565
 * - clear_stack()               5920
 * - refresh_stack()             5928
 * - update_stackable()          6015   xcb_configure_window() one stackable
 * - map_window()                6033   xcb_map_window() + WM_STATE
 * - unmap_window()               6062   xcb_unmap_window() + WM_STATE
 * - update_stacking()           9080
 * - update_region_mapping()     9094   map/unmap one region's windows
 * - update_mapping()            9123
 *
 * Not extracted here:
 *
 * - win_layer() (spectrwm.c:5984, the pure half of update_win_layer())
 *   lives in libswm/win.c so both backends share one layer policy:
 *   transients take their main window's layer.
 * - update_win_layer() / update_win_layer_related() (spectrwm.c:5984,
 *   5971) are reserved for x11_manage.c by that file's own header
 *   comment and by x11.h; update_win_layer() calls libswm's
 *   win_layer() and assigns win->st->layer.
 * - raise_window() does not exist anywhere in spectrwm.c under that
 *   name.  The nearest concepts are win_raised() (predicate, already
 *   ported to libswm/win.c) and the ws->focus_raise assignment done by
 *   raise_focus()/raise_toggle(), which x11.h reserves for x11_action.c.
 * - adjust_font() and fake_keypress() are not stacking functions: they
 *   implement the xterm "shrink font as the window shrinks" quirk via
 *   synthetic KeyPress/KeyRelease events, unrelated to stack order or
 *   mapping.  Neither is extracted here.
 *
 * Known gaps (pre-existing in x11.h / swm_internal.h, not introduced by
 * this extraction; the ones with a mechanical workaround are flagged
 * inline below):
 *
 * 1. struct swm_region carries no `st` (stacking back-pointer) or `id`
 *    (region input window) field -- spectrwm.c's swm_region had both.
 *    refresh_stack()'s SWM_LAYER_REGION case and the STACKABLE_REGION
 *    arms of st_window_id()/print_stackable() need them.  Closing this
 *    needs either fields added directly to swm_region or a small
 *    x11-specific region extension, mirroring how x11_win/x11_screen
 *    extend swm_win/swm_screen.
 * 2. REGION_BAR() in x11.h recovers a struct x11_bar * from a
 *    struct swm_region * via container_of-style pointer arithmetic
 *    against x11_bar's `r` member -- but that member is declared
 *    `struct swm_region *r` (a pointer), not an embedded struct, so the
 *    offset math cannot actually recover the enclosing x11_bar.  Used
 *    as-is below (bar lookups in refresh_stack() and
 *    update_region_mapping()) since redesigning it is outside this
 *    file's scope.
 * 3. (Resolved) set_win_state() and win_reparented() now live in
 *    x11_manage.c (non-static) with prototypes in x11.h; this file
 *    calls them directly.
 * 4. (Resolved) update_debug(), called at the end of spectrwm.c's
 *    update_stacking() to refresh the debug overlay, now has an x11.h
 *    prototype and lives in x11_action.c; update_stacking() below calls
 *    it directly.
 * 5. maximize_hide_bar, maximize_hide_other and fullscreen_hide_other
 *    are config globals not yet threaded through ctx->cfg.  Referenced
 *    below via function-local `extern` declarations, matching the
 *    transitional pattern already established in libswm/win.c
 *    (win_below(), win_border()) and libswm/layout.c.
 *
 * These functions own the swm_stack_list (the `stack` SLIST in
 * x11_screen) and talk to the server via xcb_configure_window(),
 * xcb_map_window() and xcb_unmap_window().
 */

#include "x11.h"

/* --- Static prototypes --------------------------------------------------- */

static xcb_window_t	 st_window_id(struct swm_stackable *);
static void		 print_stackable(struct swm_stackable *);
/* print_stacking is non-static (called from x11_action.c) */
/* clear_stack: non-static (called from x11_randr.c) */
static void		 update_stackable(struct swm_stackable *,
			     struct swm_stackable *);
/* map_window/unmap_window: non-static (called from x11_action.c, x11_manage.c) */
static void		 update_region_mapping(struct swm_region *);

/* --- Helpers ------------------------------------------------------------- */

static xcb_window_t
st_window_id(struct swm_stackable *st)
{
	xcb_window_t	wid;

	switch (st->type) {
	case STACKABLE_WIN:
		wid = (win_reparented(st->win) ?
		    X11_WIN(st->win)->frame : X11_WIN(st->win)->id);
		break;
	case STACKABLE_BAR:
		wid = st->bar->id;
		break;
	case STACKABLE_REGION:
		wid = X11_REGION(st->region)->id;
		break;
	default:
		wid = XCB_WINDOW_NONE;
		break;
	}

	return (wid);
}

/* --- Debug --------------------------------------------------------------- */

static void
print_stackable(struct swm_stackable *st)
{
	struct swm_win		*w;
	struct x11_bar		*b;
	struct swm_region	*r;

	switch (st->type) {
	case STACKABLE_WIN:
		w = st->win;
		DPRINTF("l:%d win %#9x (f:%#x) mp:%d ws:%2i fs:%d mx:%d "
		    "ab:%d bl:%d ic:%d ra:%d\n", st->layer, X11_WIN(w)->id,
		    X11_WIN(w)->frame, w->mapped, w->ws->idx,
		    (FULLSCREEN(w) != 0), (MAXIMIZED(w) != 0),
		    (ABOVE(w) != 0), (BELOW(w) != 0), (HIDDEN(w) != 0),
		    win_raised(w));
		break;
	case STACKABLE_BAR:
		b = st->bar;
		DPRINTF("l:%d bar %#9x region:%d enabled:%d\n",
		    b->st->layer, b->id, get_region_index(b->r),
		    b->r->ws->bar_enabled);
		break;
	case STACKABLE_REGION:
		r = st->region;
		DPRINTF("l:%d rgn %#9x region:%d\n", st->layer,
		    X11_REGION(r)->id,
		    get_region_index(r));
		break;
	default:
		DPRINTF("invalid type:%d\n", st->type);
		break;
	}
}

void
print_stacking(struct swm_screen *s)
{
	struct swm_stackable	*st;

	DPRINTF("=== stacking order (bottom up) ===\n");
	SLIST_FOREACH(st, &X11_SCREEN(s)->stack, entry)
		print_stackable(st);
	DPRINTF("=================================\n");
}

/* --- Stackable lifecycle ------------------------------------------------- */

struct swm_stackable *
new_stackable(struct swm_screen *s)
{
	struct swm_stackable	*st;

	if ((st = calloc(1, sizeof(*st))) == NULL)
		err(1, "new_stackable: st calloc");

	/*
	 * Leave type/layer as the explicit INVALID sentinels rather than
	 * calloc()'s zeroed STACKABLE_WIN/SWM_LAYER_REGION; the caller
	 * (bar_setup(), manage_window(), new_region()) fills in type,
	 * layer and the union member once it knows what this stackable
	 * represents.
	 */
	st->type = STACKABLE_INVALID;
	st->layer = SWM_LAYER_INVALID;
	st->s = s;

	return (st);
}

void
free_stackable(struct swm_stackable *st)
{
	struct swm_stackable	*sst;

	if (st == NULL)
		return;

	SLIST_FOREACH(sst, &X11_SCREEN(st->s)->stack, entry)
		if (sst == st) {
			SLIST_REMOVE(&X11_SCREEN(st->s)->stack, st,
			    swm_stackable, entry);
			break;
		}
	free(st);
}

/* --- Stack order --------------------------------------------------------- */

void
clear_stack(struct swm_screen *s)
{
	while (!SLIST_EMPTY(&X11_SCREEN(s)->stack))
		SLIST_REMOVE_HEAD(&X11_SCREEN(s)->stack, entry);
}

/*
 * True when st is already in the screen's stack list.  Guards
 * refresh_stack()'s group emission: inserting the same stackable
 * twice would cycle the SLIST.
 */
static bool
stack_has(struct swm_screen *s, struct swm_stackable *st)
{
	struct swm_stackable	*it;

	SLIST_FOREACH(it, &X11_SCREEN(s)->stack, entry)
		if (it == st)
			return (true);
	return (false);
}

/* Updates current stacking order with all rules/priorities/etc. */
void
refresh_stack(struct swm_screen *s)
{
	struct swm_region	*r;
	struct swm_win		*w;
	enum swm_layer		layer;

	DNPRINTF(SWM_D_STACK, "rebuilding stack on screen %d\n", s->idx);

	/* Rebuild from scratch for now. */
	clear_stack(s);

	/* Start from the top. */
	for (layer = SWM_LAYER_INVALID; layer; layer--) {
		switch (layer - 1) {
		case SWM_LAYER_REGION:
			/* Region input windows. */
			TAILQ_FOREACH(r, &s->rl, entry)
				SLIST_INSERT_HEAD(&X11_SCREEN(s)->stack,
				    X11_REGION(r)->st, entry);
			break;
		case SWM_LAYER_BAR:
			/* Status bar windows. */
			TAILQ_FOREACH(r, &s->rl, entry)
				if (X11_REGION(r)->bar)
					SLIST_INSERT_HEAD(&X11_SCREEN(s)->stack,
					    X11_REGION(r)->bar->st, entry);
			break;
		case SWM_LAYER_TILED:
			/*
			 * Windows by recent focus, group slices at a
			 * time: transients share their main's layer
			 * (win_layer()) unless they carry an explicit
			 * state of their own, stack directly above
			 * their main, and among themselves by focus
			 * MRU.  The slice sits at its most recently
			 * focused member's position.  Insertion is
			 * top-first, so transients go in before their
			 * main and more recent siblings before older
			 * ones.
			 */
			TAILQ_FOREACH(w, &s->fl, focus_entry) {
				struct swm_win	*m, *t;

				if (X11_WIN(w)->st->layer != layer - 1)
					continue;
				if (stack_has(s, X11_WIN(w)->st))
					continue;
				m = (w->main != NULL) ? w->main : w;
				TAILQ_FOREACH(t, &s->fl, focus_entry)
					if (t->main == m && t != m &&
					    X11_WIN(t)->st->layer ==
					    layer - 1 &&
					    !stack_has(s, X11_WIN(t)->st))
						SLIST_INSERT_HEAD(
						    &X11_SCREEN(s)->stack,
						    X11_WIN(t)->st, entry);
				if (X11_WIN(m)->st->layer == layer - 1 &&
				    !stack_has(s, X11_WIN(m)->st))
					SLIST_INSERT_HEAD(
					    &X11_SCREEN(s)->stack,
					    X11_WIN(m)->st, entry);
			}
			break;
		default:
			/* Windows by priority. */
			TAILQ_FOREACH(w, &s->priority, priority_entry)
				if (X11_WIN(w)->st->layer == layer - 1)
					SLIST_INSERT_HEAD(&X11_SCREEN(s)->stack,
					    X11_WIN(w)->st, entry);
			break;
		}
	}
}

/*
 * The stacking layer comes from libswm's win_layer(), which evaluates
 * the main window's state so transients always share their main's
 * layer — a dialog never floats above an unrelated window that covers
 * its main.  x11_manage.c's update_win_layer() assigns win->st->layer
 * from it and propagates to related windows.
 */

static void
update_stackable(struct swm_stackable *st, struct swm_stackable *st_sib)
{
	uint32_t		val[2];

	if (st == NULL)
		return;

	val[0] = st_sib ? st_window_id(st_sib) : X11_SCREEN(st->s)->swmwin;
	val[1] = XCB_STACK_MODE_ABOVE;

	DNPRINTF(SWM_D_STACK, "win:%#x sibling:%#x\n",
	    st_window_id(st), val[0]);

	xcb_configure_window(conn, st_window_id(st),
	    XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, val);
}

void
update_stacking(struct swm_screen *s)
{
	struct swm_stackable	*st, *st_prev;

	/* Stack windows from bottom up. */
	st_prev = NULL;
	SLIST_FOREACH(st, &X11_SCREEN(s)->stack, entry) {
		update_stackable(st, st_prev);
		st_prev = st;
	}

	update_debug(s);
}

/* --- Mapping ------------------------------------------------------------- */

bool
map_window(struct swm_win *win)
{
	struct x11_win	*xw;

	if (win == NULL)
		return (false);
	xw = X11_WIN(win);

	DNPRINTF(SWM_D_EVENT, "win %#x, mapped: %s\n", xw->id,
	    YESNO(win->mapped));

	if (!win_reparented(win)) {
		DNPRINTF(SWM_D_EVENT, "skip win %#x; not reparented\n",
		    xw->id);
		return (false);
	}

	if (win->mapped)
		return (false);

	xcb_map_window(conn, xw->frame);
	xcb_map_window(conn, xw->id);
	if (xw->debug != XCB_WINDOW_NONE)
		xcb_map_window(conn, xw->debug);
	win->mapping += 2;
	win->mapped = true;
	set_win_state(win, XCB_ICCCM_WM_STATE_NORMAL);

	return (true);
}

bool
unmap_window(struct swm_win *win)
{
	struct x11_win	*xw;

	if (win == NULL)
		return (false);
	xw = X11_WIN(win);

	DNPRINTF(SWM_D_EVENT, "win %#x, mapped: %s\n", xw->id,
	    YESNO(win->mapped));

	if (!win_reparented(win)) {
		DNPRINTF(SWM_D_EVENT, "skip win %#x; not reparented\n",
		    xw->id);
		return (false);
	}

	if (!win->mapped)
		return (false);

	if (xw->debug != XCB_WINDOW_NONE)
		xcb_unmap_window(conn, xw->debug);
	xcb_unmap_window(conn, xw->id);
	xcb_unmap_window(conn, xw->frame);
	win->unmapping += 2;
	win->mapped = false;
	set_win_state(win, XCB_ICCCM_WM_STATE_ICONIC);

	return (true);
}

static void
update_region_mapping(struct swm_region *r)
{
	struct swm_win		*w, *wf;
	bool			mof;

	/*
	 * maximize_hide_bar, maximize_hide_other and fullscreen_hide_other
	 * are config globals; will become ctx->cfg.* once the config
	 * context is threaded through.  For now, reference extern globals
	 * to compile, matching libswm/win.c's win_below() and
	 * libswm/layout.c.  See known gap #5 in this file's header comment.
	 */
	extern bool	maximize_hide_bar;
	extern bool	maximize_hide_other;
	extern bool	fullscreen_hide_other;

	if (r == NULL || r->ws == NULL)
		return;

	wf = get_focus_magic(get_ws_focus(r->ws));
	if (X11_REGION(r)->bar)
		X11_REGION(r)->bar->disabled = (wf && ((MAXIMIZED(wf) &&
		    maximize_hide_bar && maximize_hide_other) ||
		    (FULLSCREEN(wf) && fullscreen_hide_other)) &&
		    !win_below(wf));
	mof = (ws_maponfocus(r->ws) || (wf && ((maximize_hide_other &&
	    MAXIMIZED(wf)) || (fullscreen_hide_other && FULLSCREEN(wf))) &&
	    !win_below(wf)));

	DNPRINTF(SWM_D_MISC, "r:%d ws:%d wf:%#lx mof:%#x\n",
	    get_region_index(r), r->ws->idx, WINID(wf), mof);

	/* Map first, then unmap. */
	TAILQ_FOREACH(w, &r->ws->winlist, entry)
		if (!HIDDEN(w) && (!mof || win_related(w, wf) || WINDOCK(w)))
			map_window(w);
	TAILQ_FOREACH(w, &r->ws->winlist, entry)
		if (HIDDEN(w) || (mof && !win_related(w, wf) && !WINDOCK(w)))
			unmap_window(w);
}

void
update_mapping(struct swm_screen *s)
{
	struct swm_region	*r;

	/* Update root and dynamic regions. */
	update_region_mapping(s->r);
	TAILQ_FOREACH(r, &s->rl, entry)
		update_region_mapping(r);
}
