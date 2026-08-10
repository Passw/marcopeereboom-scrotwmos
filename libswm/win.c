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

#include "swm_internal.h"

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

bool
win_prioritized(struct swm_win *win)
{
	return (TAILQ_FIRST(&win->s->priority) == win);
}

bool
ws_focused(struct swm_workspace *ws)
{
	return (ws->r && ws->s->r_focus == ws->r);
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

/* --- Predicates that need the config context ----------------------------- */

/*
 * win_border() needs ctx->cfg.border_width.
 * win_below() needs ctx->cfg.fullscreen_unfocus, ctx->cfg.maximized_unfocus.
 * ws_maxstack() needs ctx->layouts[].
 *
 * For now these reference globals that will be replaced with ctx-> once
 * the context is threaded through.  Marked with for the migration.
 */

/* these need ctx threaded through */

bool
win_below(struct swm_win *win)
{
	/*
	 * fullscreen_unfocus and maximized_unfocus are config globals.
	 * They will become ctx->cfg.* once the config context is passed.
	 * For now, this function references extern globals to compile.
	 */
	extern int	fullscreen_unfocus;
	extern int	maximized_unfocus;

	return (BELOW(win) || (((win_free(win) && !win_focused(win)) ||
	    !win_related(get_ws_focus(win->ws), win) || (ws_focused(win->ws) &&
	    win_free(win->s->focus))) && ((FULLSCREEN(win) &&
	    fullscreen_unfocus == SWM_UNFOCUS_QUICK_BELOW) || (MAXIMIZED(win) &&
	    maximized_unfocus == SWM_UNFOCUS_QUICK_BELOW))));
}

int
win_border(struct swm_win *win)
{
	/* border_width is a config global; will become ctx->cfg.* */
	extern int	border_width;

	return (win->bordered ? border_width : 0);
}

bool
ws_maxstack(struct swm_workspace *ws)
{
	/* layouts[] is a context member; will become ctx->layouts[] */
	extern struct swm_layout	layouts[];

	return (ws->cur_layout == &layouts[SWM_MAX_STACK]);
}

bool
ws_maxstack_prior(struct swm_workspace *ws)
{
	extern struct swm_layout	layouts[];

	return (ws->prev_layout == &layouts[SWM_MAX_STACK]);
}
