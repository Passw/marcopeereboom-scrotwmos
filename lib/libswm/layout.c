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
 * Layout algorithms — the core tiling math.
 * Pure geometry computation.  No I/O, no platform calls.
 */

#include "lib/libswm/swm_internal.h"

uint32_t	swm_debug = 0;
time_t		time_started;

/* --- Geometry helpers ---------------------------------------------------- */

static bool
bounds_intersect(struct swm_geometry *b1, struct swm_geometry *b2)
{
	return (!(b1->x + (int32_t)b1->w < b2->x ||
	    b1->x > b2->x + (int32_t)b2->w ||
	    b1->y + (int32_t)b1->h < b2->y ||
	    b1->y > b2->y + (int32_t)b2->h));
}

struct swm_geometry
get_boundary(struct swm_win *win)
{
	if (win->ws->r)
		return (win->ws->r->g);
	if (win->ws->old_r)
		return (win->ws->old_r->g);

	/* Workspace not mapped, use screen geometry. */
	return (win->s->r->g);
}


/*
 * A monitor by its number, and a monitor's number.  Monitors are
 * numbered from 1 in the order they were added.  0 is the screen's
 * root region, which both backends keep outside the list: it covers
 * the whole screen, holds workspace -1, and is no monitor — so it
 * has a number to be reported by but cannot be asked for by one.  A
 * caller that wants it writes s->r.  The pair is the bindings'
 * arithmetic (rg_1 is the first monitor) and the bar's +R, so it
 * belongs here rather than in either backend.
 */
struct swm_region *
get_region(struct swm_screen *s, int index)
{
	struct swm_region	*r;
	int			 i;

	if (s == NULL || index <= 0)
		return (NULL);

	i = 1;
	TAILQ_FOREACH(r, &s->rl, entry) {
		if (i == index)
			return (r);
		i++;
	}

	return (NULL);
}

/*
 * Membership in the list is the question, not whether r is s->r.
 * Asking rg_root() first answered 0 for whichever monitor had the
 * focus on any backend that pointed s->r at it, which swm-wl did,
 * and left every monitor reporting the same number.
 */
int
get_region_index(struct swm_region *r)
{
	struct swm_region	*rr;
	int			 ridx;

	if (r == NULL)
		return (-1);

	ridx = 1;
	TAILQ_FOREACH(rr, &r->s->rl, entry) {
		if (rr == r)
			return (ridx);
		ridx++;
	}

	/* Not a monitor: the root region, or nothing this screen owns. */
	return (rg_root(r) ? 0 : -1);
}

/*
 * A region is about to be freed.  Two libswm fields can still be
 * pointing at it: the screen's focused region, and the last region a
 * workspace was laid out on, which swm_stack() below writes on every
 * pass.  get_boundary() reads old_r for a workspace that is on no
 * screen, which is exactly the state an unplugged monitor leaves
 * behind, so a stale one is read, not merely held.  The whole
 * workspace tree, because workspace -1 is in it and an index loop
 * from 0 is not.
 */
void
kill_refs_region(struct swm_region *r)
{
	struct swm_workspace	*ws;

	if (r == NULL)
		return;

	if (r->s->r_focus == r)
		r->s->r_focus = NULL;

	RB_FOREACH(ws, swm_workspace_tree, &r->s->workspaces)
		if (ws->old_r == r)
			ws->old_r = NULL;
}

/*
 * The top of win's transient chain, win itself with no parent.  The
 * walk ends at the managed count: a loop in the chain is not a reason
 * to spin.
 */
struct swm_win *
find_main_window(struct swm_win *win)
{
	struct swm_win	*w;
	int		i;

	if (win == NULL || win->parent == NULL)
		return (win);
	w = win;
	for (i = 0; w->parent != NULL && i < win->s->managed_count; i++) {
		w = w->parent;
		if (w == win)
			break;
	}
	return (w);
}

/*
 * Every pointer at win gone before it is: the screen's and each
 * workspace's focus, a redirect, a child's parent and main.  The
 * workspace tree, because workspace -1 is in it and an index loop
 * from 0 is not.
 */
void
kill_refs(struct swm_win *win)
{
	struct swm_workspace	*ws;
	struct swm_win		*w;

	if (win == NULL)
		return;
	if (win->s->focus == win)
		win->s->focus = NULL;
	RB_FOREACH(ws, swm_workspace_tree, &win->s->workspaces) {
		if (win == ws->focus)
			ws->focus = NULL;
		if (win == ws->focus_raise)
			ws->focus_raise = NULL;
	}
	TAILQ_FOREACH(w, &win->s->managed, manage_entry) {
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

/*
 * The monitor under a point, or NULL: both backends' focus follows the
 * pointer onto a region with no window under it, as spectrwm's does.
 */
struct swm_region *
region_under(struct swm_screen *s, int x, int y)
{
	struct swm_region	*r;

	if (s == NULL)
		return (NULL);

	TAILQ_FOREACH(r, &s->rl, entry)
		if (X(r) <= x && x < (int32_t)MAX_X(r) &&
		    Y(r) <= y && y < (int32_t)MAX_Y(r))
			break;

	return (r);
}

static void
constrain_window(struct swm_win *win, struct swm_geometry *b, uint32_t *opts)
{
	DNPRINTF(SWM_D_MISC, "win %#llx, (x,y) w x h: (%d,%d) %d x %d, "
	    "box: (x,y) w x h: (%d,%d) %d x %d, rt: %s, lt: %s, bt: %s, "
	    "tp: %s, allow resize: %s\n",
	    (unsigned long long)win->handle,
	    X(win), Y(win), WIDTH(win),
	    HEIGHT(win), b->x, b->y, b->w, b->h, YESNO(*opts & SWM_CW_RIGHT),
	    YESNO(*opts & SWM_CW_LEFT), YESNO(*opts & SWM_CW_BOTTOM),
	    YESNO(*opts & SWM_CW_TOP), YESNO(*opts & SWM_CW_RESIZABLE));

	if ((*opts & SWM_CW_RIGHT) && MAX_X(win) > b->x + b->w) {
		if (*opts & SWM_CW_RESIZABLE)
			WIDTH(win) = b->x + b->w - X(win);
		else
			X(win) = b->x + b->w - WIDTH(win);
	}

	if ((*opts & SWM_CW_LEFT) && X(win) < b->x) {
		if (*opts & SWM_CW_RESIZABLE) {
			if ((uint32_t)(b->x - X(win)) >= WIDTH(win))
				WIDTH(win) = 1;
			else
				WIDTH(win) -= (b->x - X(win));
		}

		X(win) = b->x;
	}

	if ((*opts & SWM_CW_BOTTOM) && MAX_Y(win) > b->y + b->h) {
		if (*opts & SWM_CW_RESIZABLE)
			HEIGHT(win) = b->y + b->h - Y(win);
		else
			Y(win) = b->y + b->h - HEIGHT(win);
	}

	if ((*opts & SWM_CW_TOP) && Y(win) < b->y) {
		if (*opts & SWM_CW_RESIZABLE) {
			if ((uint32_t)(b->y - Y(win)) >= HEIGHT(win))
				HEIGHT(win) = 1;
			else
				HEIGHT(win) -= (b->y - Y(win));
		}

		Y(win) = b->y;
	}

	if (*opts & SWM_CW_RESIZABLE) {
		if (WIDTH(win) < 1)
			WIDTH(win) = 1;
		if (HEIGHT(win) < 1)
			HEIGHT(win) = 1;
	}
}

bool
contain_window(struct swm_win *win, struct swm_geometry g, int bw,
    uint32_t opts)
{
	int		rt, lt, tp, bm;
	bool		contained = true;

	if (win == NULL)
		return (contained);

	if (!(opts & SWM_CW_SOFTBOUNDARY))
		bw = 0;

	rt = (opts & SWM_CW_RIGHT) ?
	    (int)(X(win) + (int32_t)WIDTH(win) - g.x - (int32_t)g.w) : bw;
	lt = (opts & SWM_CW_LEFT) ? (int)(g.x - X(win)) : bw;
	bm = (opts & SWM_CW_BOTTOM) ?
	    (int)(Y(win) + (int32_t)HEIGHT(win) - g.y - (int32_t)g.h) : bw;
	tp = (opts & SWM_CW_TOP) ? (int)(g.y - Y(win)) : bw;

	DNPRINTF(SWM_D_MISC, "win %#llx, rt: %d, lt: %d, bm: %d, tp: %d, "
	    "SOFTBOUNDARY: %s, HARDBOUNDARY: %s\n",
	    (unsigned long long)win->handle, rt, lt, bm, tp,
	    YESNO(opts & SWM_CW_SOFTBOUNDARY),
	    YESNO(opts & SWM_CW_HARDBOUNDARY));

	if (!(opts & SWM_CW_HARDBOUNDARY || opts & SWM_CW_SOFTBOUNDARY) ||
	    (bw != 0 && ((rt > bw) || (lt > bw) || (bm > bw) || (tp > bw)))) {
		g.x += 1 - WIDTH(win);
		g.y += 1 - HEIGHT(win);
		g.w += 2 * WIDTH(win) - 2;
		g.h += 2 * HEIGHT(win) - 2;
		contained = false;
	}

	constrain_window(win, &g, &opts);

	return (contained);
}

/* --- Gravity ------------------------------------------------------------- */

void
update_gravity(struct swm_win *win)
{
	switch (win->gravity) {
	case SWM_GRAVITY_NORTH_WEST:
		win->g_grav.x = win->g_grav.y = win_border(win);
		break;
	case SWM_GRAVITY_NORTH:
		win->g_grav.x = -win->g_float.w / 2;
		win->g_grav.y = win_border(win);
		break;
	case SWM_GRAVITY_NORTH_EAST:
		win->g_grav.x = -win->g_float.w - win_border(win);
		win->g_grav.y = win_border(win);
		break;
	case SWM_GRAVITY_WEST:
		win->g_grav.x = win_border(win);
		win->g_grav.y = -win->g_float.h / 2;
		break;
	case SWM_GRAVITY_CENTER:
		win->g_grav.x = -win->g_float.w / 2;
		win->g_grav.y = -win->g_float.h / 2;
		break;
	case SWM_GRAVITY_EAST:
		win->g_grav.x = -win->g_float.w - win_border(win);
		win->g_grav.y = -win->g_float.h / 2;
		break;
	case SWM_GRAVITY_SOUTH_WEST:
		win->g_grav.x = win_border(win);
		win->g_grav.y = -win->g_float.h - win_border(win);
		break;
	case SWM_GRAVITY_SOUTH:
		win->g_grav.x = -win->g_float.w / 2;
		win->g_grav.y = -win->g_float.h - win_border(win);
		break;
	case SWM_GRAVITY_SOUTH_EAST:
		win->g_grav.x = -win->g_float.w - win_border(win);
		win->g_grav.y = -win->g_float.h - win_border(win);
		break;
	case SWM_GRAVITY_STATIC:
	default:
		win->g_grav.x = win->g_grav.y = 0;
		break;
	}

	DNPRINTF(SWM_D_MISC, "win %#llx, g_grav (x,y): (%d,%d) gravity: %d\n",
	    (unsigned long long)win->handle,
	    win->g_grav.x, win->g_grav.y, win->gravity);
}

/* --- Float geometry ------------------------------------------------------ */

void
store_float_geom(struct swm_win *win)
{
	struct swm_region	*r;

	if (win == NULL)
		return;

	/* Exclude fullscreen/maximized/tiled. */
	if (FULLSCREEN(win) || MAXIMIZED(win) ||
	    (!win_notile(win) && !ABOVE(win) && !ws_floating(win->ws)))
		return;

	/* Retain window geometry and update reference coordinates. */
	win->g_float = win->g;
	win->g_float.x -= win->g_grav.x;
	win->g_float.y -= win->g_grav.y;

	r = (win_free(win) && win->s->r_focus) ? win->s->r_focus : win->ws->r;
	if (r) {
		win->g_floatref = r->g;
		win->g_floatref_root = false;
	}

	DNPRINTF(SWM_D_MISC, "win %#llx, g_float: (%d,%d) %d x %d, "
	    "g_floatref: (%d,%d) %d x %d\n",
	    (unsigned long long)win->handle,
	    win->g_float.x, win->g_float.y, win->g_float.w, win->g_float.h,
	    win->g_floatref.x, win->g_floatref.y, win->g_floatref.w,
	    win->g_floatref.h);
}

void
load_float_geom(struct swm_win *win)
{
	if (win == NULL)
		return;

	win->g = win->g_float;
	win->g.x += win->g_grav.x;
	win->g.y += win->g_grav.y;

	if (!win_free(win) && win->ws->r && !win->g_floatref_root) {
		/* Adjust position to current region. */
		X(win) += X(win->ws->r) - win->g_floatref.x;
		Y(win) += Y(win->ws->r) - win->g_floatref.y;
	}
	DNPRINTF(SWM_D_MISC, "win %#llx, g: (%d,%d) %d x %d, ref_root:%d\n",
	    (unsigned long long)win->handle,
	    X(win), Y(win), WIDTH(win), HEIGHT(win),
	    win->g_floatref_root);
}

/* --- Window count -------------------------------------------------------- */

int
count_win(struct swm_workspace *ws, int flags)
{
	struct swm_win	*win;
	int		 count = 0;

	TAILQ_FOREACH(win, &ws->winlist, entry) {
		if (!(flags & SWM_COUNT_ICONIC) && HIDDEN(win))
			continue;
		if (!(flags & SWM_COUNT_DESKTOP) && WINDESKTOP(win))
			continue;
		if (!(flags & SWM_COUNT_TILED) && !win_floating(win))
			continue;
		if (!(flags & SWM_COUNT_FLOATING) && win_floating(win))
			continue;
		count++;
	}

	return (count);
}

/* --- Stacker display ----------------------------------------------------- */

/* Forward declarations for function pointer comparison. */
static void	vertical_stack(struct swm_workspace *, struct swm_geometry *);
static void	horizontal_stack(struct swm_workspace *, struct swm_geometry *);
static void	floating_stack(struct swm_workspace *, struct swm_geometry *);

void
fancy_stacker(struct swm_workspace *ws)
{
	if (ws->cur_layout->l_stack == vertical_stack)
		snprintf(ws->stacker, ws->stacker_len,
		    ws->l_state.vertical_center ?
		    (ws->l_state.vertical_flip ? "(%d>%d)" : "(%d|%d)") :
		    (ws->l_state.vertical_flip ? "[%d>%d]" : "[%d|%d]"),
		    ws->l_state.vertical_mwin, ws->l_state.vertical_stacks);
	else if (ws->cur_layout->l_stack == horizontal_stack)
		snprintf(ws->stacker, ws->stacker_len,
		    ws->l_state.horizontal_center ?
		    (ws->l_state.horizontal_flip ? "(%dv%d)" : "(%d-%d)") :
		    (ws->l_state.horizontal_flip ? "[%dv%d]" : "[%d-%d]"),
		    ws->l_state.horizontal_mwin, ws->l_state.horizontal_stacks);
	else if (ws->cur_layout->l_stack == floating_stack)
		strlcpy(ws->stacker, "[ ~ ]", ws->stacker_len);
	else
		strlcpy(ws->stacker, "[   ]", ws->stacker_len);
}

void
plain_stacker(struct swm_workspace *ws)
{
	if (ws->cur_layout->l_stack == vertical_stack)
		strlcpy(ws->stacker, ws->l_state.vertical_center ?
		    (ws->l_state.vertical_flip ?
		    stack_mark_vertical_center_flip :
		    stack_mark_vertical_center) :
		    (ws->l_state.vertical_flip ?
		    stack_mark_vertical_flip : stack_mark_vertical),
		    ws->stacker_len);
	else if (ws->cur_layout->l_stack == horizontal_stack)
		strlcpy(ws->stacker, ws->l_state.horizontal_center ?
		    (ws->l_state.horizontal_flip ?
		    stack_mark_horizontal_center_flip :
		    stack_mark_horizontal_center) :
		    (ws->l_state.horizontal_flip ?
		    stack_mark_horizontal_flip :
		    stack_mark_horizontal), ws->stacker_len);
	else if (ws->cur_layout->l_stack == floating_stack)
		strlcpy(ws->stacker, stack_mark_floating, ws->stacker_len);
	else
		strlcpy(ws->stacker, stack_mark_max, ws->stacker_len);
}

/* --- Floater update ------------------------------------------------------ */

/*
 * update_floater: position a floating window.
 *
 * The XCB seam: at the end, the original spectrwm calls update_window(win)
 * to commit geometry to the display server.  In libswm, that call becomes
 * ops->apply_geometry().  For now, this function computes geometry only;
 * the caller is responsible for the ops callback.
 */
static void
update_floater(struct swm_win *win)
{
	struct swm_workspace	*ws;
	struct swm_region	*r, *rf;
	bool			bordered, fs;


	if (win == NULL)
		return;

	DNPRINTF(SWM_D_MISC, "win %#llx\n",
	    (unsigned long long)win->handle);

	ws = win->ws;

	if ((r = ws->r) == NULL)
		return;

	if (win_free(win)) {
		rf = region_under(win->s, X(win) + WIDTH(win) / 2,
		    Y(win) + HEIGHT(win) / 2);
		if (rf == NULL)
			rf = r->s->r_focus ? r->s->r_focus : r->s->r;
	} else
		rf = r;

	bordered = !WINDOCK(win) && !WINDESKTOP(win);

	if (FULLSCREEN(win)) {
		/* _NET_WM_FULLSCREEN: fullscreen without border. */
		win->g = rf->g;
		if (win->bordered) {
			win->bordered = false;
			update_gravity(win);
		}
	} else if (MAXIMIZED(win)) {
		/* Maximize: like a single stacked window. */
		win->g = rf->g_usable;

		if (bar_enabled && ws->bar_enabled && !maximize_hide_bar) {
			if (!bar_at_bottom)
				Y(win) += bar_height;
			HEIGHT(win) -= bar_height;
		} else if (disable_border) {
			bordered = false;
		}

		if (disable_border_always)
			bordered = false;

		if (bordered) {
			X(win) += border_width;
			Y(win) += border_width;
			WIDTH(win) = USUB(WIDTH(win), 2 * border_width);
			HEIGHT(win) = USUB(HEIGHT(win), 2 * border_width);
		}

		if (win->bordered != bordered) {
			win->bordered = bordered;
			update_gravity(win);
		}
	} else {
		/* Normal floating window. */
		if (rf != ws->old_r || ws_floating(ws) ||
		    win->quirks & SWM_Q_ANYWHERE)
			load_float_geom(win);

		fs = ((win->quirks & SWM_Q_FULLSCREEN) &&
		    WIDTH(win) >= WIDTH(rf) && HEIGHT(win) >= HEIGHT(rf));
		if (fs || ((!ws_focused(win->ws) || win->ws->focus != win) &&
		    (win->quirks & SWM_Q_MINIMALBORDER)))
			bordered = false;

		if (win->bordered != bordered) {
			win->bordered = bordered;
			update_gravity(win);
			load_float_geom(win);
		}

		/* Invalidate client position if out of region. */
		if (win->g_float_xy_valid &&
		    !bounds_intersect(&win->g, &r->g))
			win->g_float_xy_valid = false;

		if (!fs && !MANUAL(win) && !win->g_float_xy_valid) {
			if (win_transient(win) &&
			    (win->quirks & SWM_Q_TRANSSZ)) {
				/* Adjust size on TRANSSZ quirk. */
				WIDTH(win) = (double)WIDTH(rf) * dialog_ratio;
				HEIGHT(win) = (double)HEIGHT(rf) * dialog_ratio;
			}

			if (!(win->quirks & SWM_Q_ANYWHERE) && !WINDOCK(win)
			    && !WINDESKTOP(win)) {
				/*
				 * Floaters and transients are auto-centred
				 * unless manually moved, resized or ANYWHERE
				 * quirk is set.
				 */
				X(win) = X(rf) + (WIDTH(rf) - WIDTH(win)) / 2;
				Y(win) = Y(rf) + (HEIGHT(rf) - HEIGHT(win)) / 2;

				store_float_geom(win);
			}
		}
	}

	/* Ensure at least 1 pixel of the window is in the region. */
	contain_window(win, r->g, boundary_width, SWM_CW_ALLSIDES);
	/*
	 * The original calls update_window(win) here.
	 * In libswm this is deferred — the caller invokes
	 * ops->apply_geometry() after this function returns.
	 */
}

/* --- Column stacking ----------------------------------------------------- */

static struct swm_win *
stack_column(struct swm_geometry *g, struct swm_win *fwin, int count, bool rot)
{
	struct swm_win		*w;
	struct swm_geometry	cell;
	int			i, base, remain, hrem = 0, h_inc, h_base, boff;
	int			missing, htot, sh_remain;

	/* border_width is a config global */

	int	min_height = 1 + 2 * border_width;
	/* tile_gap is a config global */

	if (fwin == NULL || count <= 0)
		return (NULL);

	DNPRINTF(SWM_D_STACK, "g:(%d,%d)+%d+%d count:%d rot:%s\n", g->x, g->y,
	    g->w, g->h, count, YESNO(rot));

	htot = g->h - (count - 1) * tile_gap;
	if (htot < count * min_height)
		htot = count * min_height;

	base = htot / count;
	remain = htot % count;

	cell = *g;
	for (i = 0, w = fwin; w && i < count; w = TAILQ_NEXT(w, entry)) {
		if (!win_tiled(w))
			continue;

		cell.h = base + (i < remain ? 1 : 0);
		cell.w = g->w;

		/* Adjust for size hints */
		if (rot) {
			h_inc = w->sh.width_inc;
			h_base = w->sh.base_width;
		} else {
			h_inc = w->sh.height_inc;
			h_base = w->sh.base_height;
		}

		boff = w->bordered ? 2 * border_width : 0;
		if (h_inc > 1) {
			int avail = (int)cell.h - boff - h_base;
			if (avail > 0)
				sh_remain = avail % h_inc;
			else
				sh_remain = 0;
			missing = h_inc - sh_remain;
			if (missing <= hrem || i == 0) {
				hrem -= missing;
				cell.h += missing;
			} else {
				cell.h -= sh_remain;
				hrem += sh_remain;
			}
		}

		if (i == count - 1)
			cell.h = g->h - (cell.y - g->y);

		if (cell.h < (uint32_t)min_height)
			cell.h = (uint32_t)min_height;

		/* Apply the geometry to the window */
		w->g = cell;
		if (w->bordered) {
			X(w) += border_width;
			Y(w) += border_width;
			WIDTH(w) -= 2 * border_width;
			HEIGHT(w) -= 2 * border_width;
		}
		if (rot)
			SWAPXY(&w->g);
		cell.y += tile_gap + cell.h;
		i++;
	}

	return (w);
}

/* --- Master/stack layout ------------------------------------------------- */

static void
stack_master(struct swm_workspace *ws, struct swm_geometry *g, bool rot)
{
	struct swm_win		*w;
	struct swm_geometry	r_g = *g, m_g, s_g, s_g1, s_g2, c_g;
	int			stacks, split, mwin, mscale, winno, swinno;
	int			slice, remain, i, j, w_inc = 0, w_base = 0;
	bool			bordered, flip, center, center_autostack;

	/* config globals */

	DNPRINTF(SWM_D_STACK, "ws:%d g:(%d,%d)+%d+%d rot:%s\n", ws->idx, g->x,
	    g->y, g->w, g->h, YESNO(rot));

	winno = count_win(ws, SWM_COUNT_TILED);

	if (winno == 1 && ((disable_padding && !(bar_enabled &&
	    ws->bar_enabled)) || disable_padding_always)) {
		r_g.x -= region_padding;
		r_g.y -= region_padding;
		r_g.w += 2 * region_padding;
		r_g.h += 2 * region_padding;
	}

	/* Prepare stacking parameters. */
	if (rot) {
		mwin = ws->l_state.horizontal_mwin;
		mscale = ws->l_state.horizontal_msize;
		stacks = ws->l_state.horizontal_stacks;
		flip = ws->l_state.horizontal_flip;
		center = ws->l_state.horizontal_center;
		center_autostack = ws->l_state.horizontal_center_autostack;
		SWAPXY(&r_g);
		slice = r_g.w / SWM_H_SLICE;
	} else {
		mwin = ws->l_state.vertical_mwin;
		mscale = ws->l_state.vertical_msize;
		stacks = ws->l_state.vertical_stacks;
		flip = ws->l_state.vertical_flip;
		center = ws->l_state.vertical_center;
		center_autostack = ws->l_state.vertical_center_autostack;
		slice = r_g.w / SWM_V_SLICE;
	}

	s_g1 = s_g2 = m_g = r_g;

	if (center && stacks == 1 && mwin && center_autostack &&
	    !center_noautostack)
		stacks = 2;

	if (mwin > winno)
		mwin = winno;
	swinno = winno - mwin;
	if (swinno < stacks)
		stacks = swinno;

	DNPRINTF(SWM_D_STACK, "flip:%s center:%s center_autostack: %s, mwin:%d "
	    "mscale:%d stacks:%d slice:%d winno:%d swinno:%d\n", YESNO(flip),
	    YESNO(center), YESNO(center_autostack), mwin, mscale, stacks, slice,
	    winno, swinno);

	/* Add master area. */
	if (mwin) {
		/* Find first master window. */
		TAILQ_FOREACH(w, &ws->winlist, entry)
			if (win_tiled(w))
				break;

		/* SizeHints of the main window is used to adjust sizing. */
		if (rot) {
			w_inc = w->sh.height_inc;
			w_base = w->sh.base_height;
		} else {
			w_inc = w->sh.width_inc;
			w_base = w->sh.base_width;
		}
	}

	/* Add stack area(s). */
	if (stacks) {
		if (mwin) {
			m_g.w = slice * mscale;
			if (w_inc > 1 && w_inc < slice) {
				/* Adjust for requested size increment. */
				remain = (m_g.w - w_base) % w_inc;
				m_g.w -= remain;
			}

			if (center && !(center_adaptive && stacks == 1)) {
				m_g.x = r_g.x + r_g.w / 2 - m_g.w / 2;
				s_g1.x = m_g.x + m_g.w + tile_gap;
				s_g1.w = (r_g.w + r_g.x) - s_g1.x;
				s_g2.w = m_g.x - r_g.x - tile_gap;

				if (center_nowrap && stacks > 1) {
					s_g = s_g1;
					s_g1 = s_g2;
					s_g2 = s_g;
				}
				if (flip) {
					s_g = s_g1;
					s_g1 = s_g2;
					s_g2 = s_g;
				}
			} else {
				s_g1.w = USUB(s_g1.w, m_g.w + tile_gap);
				if (flip)
					m_g.x += s_g1.w + tile_gap;
				else
					s_g1.x += m_g.w + tile_gap;
			}
		}
	}

	if (mwin)
		DNPRINTF(SWM_D_STACK, "m_g:(%d,%d)+%d+%d\n", m_g.x, m_g.y,
		    m_g.w, m_g.h);
	if (stacks) {
		DNPRINTF(SWM_D_STACK, "s_g1:(%d,%d)+%d+%d\n", s_g1.x, s_g1.y,
		    s_g1.w, s_g1.h);
		if (center)
			DNPRINTF(SWM_D_STACK, "s_g2:(%d,%d)+%d+%d\n", s_g2.x,
			    s_g2.y, s_g2.w, s_g2.h);
	}

	/* Set borders before stacking. */
	bordered = (winno > 1 || !disable_border || (bar_enabled &&
	    ws->bar_enabled && !disable_border_always));
	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (!win_tiled(w))
			continue;

		if (bordered != w->bordered) {
			w->bordered = bordered;
			update_gravity(w);
		}
	}

	w = TAILQ_FIRST(&ws->winlist);
	/* Master area. */
	if (mwin)
		w = stack_column(&m_g, w, mwin, rot);
	/* Secondary area. */
	if (stacks) {
		split = stacks;
		if (center && mwin && stacks >= 2)
			split = stacks / 2;

		/* Prepare for first stacking area. */
		c_g = s_g = s_g1;
		c_g.w = USUB(s_g.w, (split - 1) * tile_gap) / split;
		remain = c_g.w ? USUB(s_g.w, (split - 1) * tile_gap) %
		    c_g.w : 0;

		for (i = 0, j = 0; i < stacks; i++, j++) {
			if (i == split) {
				c_g.w += remain;
				if (flip)
					c_g.x -= remain;
				j = 0;
				c_g = s_g = s_g2;
				c_g.w = USUB(s_g.w, (stacks - split - 1) *
				    tile_gap) / (stacks - split);
				remain = c_g.w ? USUB(s_g.w,
				    (stacks - split - 1) * tile_gap) %
				    c_g.w : 0;
			}
			if (flip)
				c_g.x = s_g.x + s_g.w - (j + 1 ) * c_g.w -
				    j * tile_gap;
			else
				c_g.x = s_g.x + j * (c_g.w + tile_gap);

			if (i == stacks - 1) {
				c_g.w += remain;
				if (flip)
					c_g.x -= remain;
			}
			w = stack_column(&c_g, w, ((swinno / stacks) +
			    (stacks - i <= swinno % stacks ? 1 : 0)), rot);
		}
	}

	/*
	 * Update windows.
	 *
	 * The original calls adjust_font(w) and update_window(w) here.
	 * In libswm:
	 *   - adjust_font logic stays (pure math on font_steps/size_boundary)
	 *     but the fake_keypress side effect becomes ops->adjust_font()
	 *   - update_window becomes ops->apply_geometry()
	 *
	 * For now, geometry is computed into win->g.  The backend caller
	 * walks the winlist and applies geometry after this returns.
	 */
	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (HIDDEN(w))
			continue;

		if (win_floating(w) || WINDESKTOP(w)) {
			update_floater(w);
			continue;
		}

		/* adjust_font + update_window deferred to backend */
	}

	DNPRINTF(SWM_D_STACK, "done\n");
}

/* --- Layout config ------------------------------------------------------- */

static void
config_master(struct swm_workspace *ws, int rot, int id)
{
	int		*msize, *mwin, *stacks, winno, slice;
	bool		*center, *flip, *center_autostack;

	/* config global */

	DNPRINTF(SWM_D_STACK, "ws: %d rot: %d id: %d\n", ws->idx, rot, id);

	if (rot) {
		msize = &ws->l_state.horizontal_msize;
		mwin = &ws->l_state.horizontal_mwin;
		stacks = &ws->l_state.horizontal_stacks;
		flip = &ws->l_state.horizontal_flip;
		center = &ws->l_state.horizontal_center;
		center_autostack = &ws->l_state.horizontal_center_autostack;
		slice = SWM_H_SLICE;
	} else {
		msize = &ws->l_state.vertical_msize;
		mwin = &ws->l_state.vertical_mwin;
		stacks = &ws->l_state.vertical_stacks;
		flip = &ws->l_state.vertical_flip;
		center = &ws->l_state.vertical_center;
		center_autostack = &ws->l_state.vertical_center_autostack;
		slice = SWM_V_SLICE;
	}

	switch (id) {
	case SWM_ARG_ID_STACKRESET:
	case SWM_ARG_ID_STACKINIT:
		*msize = slice / 2;
		*mwin = 1;
		*stacks = 1;
		*center_autostack = true;
		break;
	case SWM_ARG_ID_MASTERSHRINK:
		if (*msize > 1)
			(*msize)--;
		break;
	case SWM_ARG_ID_MASTERGROW:
		if (*msize < slice - 1)
			(*msize)++;
		break;
	case SWM_ARG_ID_MASTERADD:
		(*mwin)++;
		break;
	case SWM_ARG_ID_MASTERDEL:
		if (*mwin > 0)
			(*mwin)--;
		break;
	case SWM_ARG_ID_STACKBALANCE:
		winno = count_win(ws, SWM_COUNT_TILED);
		if (winno - *mwin < *stacks)
			*stacks = winno - *mwin;
		if (*stacks < 0)
			*stacks = 0;

		*msize = slice / (*stacks + 1);
		if (*center) {
			if (*stacks <= 1)
				*msize = (slice + 2) / 3;
			else
				*msize = (slice +
				    (*stacks - *stacks % 2 + 1) - 1) /
				    (*stacks - *stacks % 2 + 1);
		}
		break;
	case SWM_ARG_ID_STACKINC:
		if (*center && !center_noautostack && *stacks < 2) {
			*stacks = *center_autostack ? 3 : 1;
			*center_autostack = true;
		} else
			(*stacks)++;
		break;
	case SWM_ARG_ID_STACKDEC:
		if (*center && !center_noautostack && *stacks <= 3) {
			if (*stacks <= 2)
				*center_autostack = false;
			*stacks = 1;
		} else if (!*center && !center_noautostack && *stacks == 2) {
			*center_autostack = true;
			*stacks = 1;
		} else if (*stacks > 1)
			(*stacks)--;
		break;
	case SWM_ARG_ID_FLIPLAYOUT:
		*flip = !*flip;
		break;
	case SWM_ARG_ID_CENTERLAYOUT:
		*center = !*center;
		break;
	default:
		return;
	}
}

/* --- Layout entry points ------------------------------------------------- */

static void
vertical_config(struct swm_workspace *ws, int id)
{
	config_master(ws, 0, id);
}

static void
vertical_stack(struct swm_workspace *ws, struct swm_geometry *g)
{
	stack_master(ws, g, 0);
}

static void
horizontal_config(struct swm_workspace *ws, int id)
{
	config_master(ws, 1, id);
}

static void
horizontal_stack(struct swm_workspace *ws, struct swm_geometry *g)
{
	stack_master(ws, g, 1);
}

static void
floating_stack(struct swm_workspace *ws, struct swm_geometry *g)
{
	struct swm_win	*w;

	/* Suppress warning. */
	(void)g;

	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (HIDDEN(w))
			continue;

		update_floater(w);
	}
}

/*
 * The workspace's layout switched to new, the one before kept as its
 * prior.  Entering the max layout with max_layout_maximize, each tiled
 * window remembers whether it was maximized and takes the maximized it
 * had in max before; leaving, the other way round.  Each window whose
 * flags change gets them through apply, or assigned when apply is NULL.
 * Returns how many changed, or -1 for no switch: no layout, or the one
 * it is in.
 */
int
swm_switch_layout(struct swm_workspace *ws, struct swm_layout *new,
    void (*apply)(struct swm_win *, uint32_t))
{
	struct swm_win	*w;
	uint32_t	newf;
	int		count = 0;

	if (new == NULL || new == ws->cur_layout)
		return (-1);
	ws->prev_layout = ws->cur_layout;
	ws->cur_layout = new;
	if (!max_layout_maximize || ws_maxstack_prior(ws) == ws_maxstack(ws))
		return (0);
	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (win_notile(w) || WINDOCK(w) || WINDESKTOP(w))
			continue;
		newf = w->ewmh_flags;
		if (ws_maxstack(ws)) {
			w->normalmax = MAXIMIZED(w);
			if (!MAXIMIZED(w) && w->maxstackmax)
				newf |= SWM_F_MAXIMIZED;
		} else {
			w->maxstackmax = MAXIMIZED(w);
			if (MAXIMIZED(w) && !w->normalmax)
				newf &= ~SWM_F_MAXIMIZED;
		}
		if (newf == w->ewmh_flags)
			continue;
		if (apply != NULL)
			apply(w, newf);
		else
			w->ewmh_flags = newf;
		count++;
	}
	return (count);
}

/*
 * max_config: configure max layout.
 *
 * The original calls ewmh_apply_flags(), ewmh_update_wm_state(),
 * ewmh_update_actions(), and update_stacking() — all XCB.
 * In libswm, max_config only updates the in-memory state.
 * The EWMH side effects must be handled by the backend after
 * this returns.
 */
static void
max_config(struct swm_workspace *ws, int id)
{
	struct swm_win	*w;

	/* config global */

	DNPRINTF(SWM_D_STACK, "workspace: %d\n", ws->idx);

	if (id == SWM_ARG_ID_STACKRESET) {
		TAILQ_FOREACH(w, &ws->winlist, entry) {
			w->maxstackmax = max_layout_maximize;
			if (max_layout_maximize)
				w->ewmh_flags |= SWM_F_MAXIMIZED;
			else
				w->ewmh_flags &= ~SWM_F_MAXIMIZED;
			/*
			 * original calls ewmh_update_wm_state(w)
			 * and ewmh_update_actions(w) here.
			 * Backend must do this after.
			 */
		}
		/* original calls update_stacking(s) here. */
	}
}

static void
max_stack(struct swm_workspace *ws, struct swm_geometry *g)
{
	struct swm_geometry	r_g = *g;
	struct swm_win		*w;
	bool			bordered;

	/* config globals */

	DNPRINTF(SWM_D_STACK, "workspace: %d\n", ws->idx);

	if ((disable_padding && !(bar_enabled && ws->bar_enabled)) ||
	    disable_padding_always) {
		r_g.x -= region_padding;
		r_g.y -= region_padding;
		r_g.w += 2 * region_padding;
		r_g.h += 2 * region_padding;
	}

	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (HIDDEN(w))
			continue;

		if (win_floating(w)) {
			update_floater(w);
			continue;
		}

		/* Single tile. */
		bordered = (!disable_border || (bar_enabled &&
		    ws->bar_enabled && !disable_border_always));
		if (bordered != w->bordered || X(w) != r_g.x || Y(w) != r_g.y
		    || WIDTH(w) != r_g.w || HEIGHT(w) != r_g.h) {
			if (w->bordered != bordered) {
				w->bordered = bordered;
				update_gravity(w);
			}
			w->g = r_g;
			if (bordered) {
				X(w) += border_width;
				Y(w) += border_width;
				WIDTH(w) = USUB(WIDTH(w), 2 * border_width);
				HEIGHT(w) = USUB(HEIGHT(w), 2 * border_width);
			}

			/*
			 * original calls adjust_font(w) and
			 * update_window(w) here.  Deferred to backend.
			 */
		}
	}
}

/* --- Default layouts table ------------------------------------------------ */

struct swm_layout	layouts[SWM_STACK_COUNT] = {
	{ "vertical",	vertical_stack,		vertical_config,
	    0,						plain_stacker },
	{ "horizontal",	horizontal_stack,	horizontal_config,
	    0,						plain_stacker },
	{ "max",	max_stack,		max_config,
	    SWM_L_MAPONFOCUS | SWM_L_FOCUSPREV,		plain_stacker },
	{ "floating",	floating_stack,		NULL,
	    SWM_L_NOTILE,				plain_stacker },
};

/* --- Stack entry point --------------------------------------------------- */

void
swm_stack(struct swm_region *r)
{
	struct swm_geometry	g;

	if (r == NULL)
		return;

	DNPRINTF(SWM_D_STACK, "begin\n");

	/* Adjust stack area for region bar and padding. */
	g = r->g_usable;
	g.x += region_padding;
	g.y += region_padding;
	g.w = USUB(g.w, 2 * region_padding);
	g.h = USUB(g.h, 2 * region_padding);
	if (r->has_bar && bar_enabled && r->ws->bar_enabled) {
		if (!bar_at_bottom)
			g.y += bar_height;
		g.h -= bar_height;
	}

	DNPRINTF(SWM_D_STACK, "workspace: %d (screen: %d, region: %d), (x,y) "
	    "WxH: (%d,%d) %d x %d\n", r->ws->idx, r->s->idx,
	    get_region_index(r), g.x, g.y, g.w, g.h);

	r->ws->cur_layout->l_stack(r->ws, &g);
	r->ws->cur_layout->l_string(r->ws);
	/* save r so we can track region changes */
	r->ws->old_r = r;

	if (font_adjusted)
		font_adjusted--;

	DNPRINTF(SWM_D_STACK, "end\n");
}
