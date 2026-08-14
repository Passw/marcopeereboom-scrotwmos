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
 * Action handlers for the X11 backend.
 *
 * These are the functions that execute user-triggered actions
 * (keybindings/buttons).  Each interleaves libswm data-model
 * operations with XCB side effects (map/unmap, EWMH updates,
 * stacking, pointer warp, etc.).
 *
 * In spectrwm.c the original signatures are:
 *     void action(struct swm_screen *s, struct binding *bp, union arg *args);
 *
 * Here, the action dispatch (x11_hid.c) pre-populates args->id
 * from bp->num for pattern actions (ws_%d, rg_%d, mvrg_%d, mvws_%d),
 * so the handlers only receive (s, args, flags).
 *
 * switchws() is special: it takes a workspace pointer and two bool
 * arguments directly, because it is the internal workspace-switch
 * engine called from multiple places (cyclews, emptyws, etc.).
 */

#include "x11.h"

#include <errno.h>
#include <xcb/xtest.h>

#ifndef SWM_NAME
#define SWM_NAME	"scrotwmos"
#endif
#ifndef SWM_VERSION
#define SWM_VERSION	"0.1.0"
#endif

/* TAILQ_FOREACH_SAFE — not in all queue.h implementations. */
#ifndef TAILQ_FOREACH_SAFE
#define TAILQ_FOREACH_SAFE(var, head, field, tvar)			\
	for ((var) = TAILQ_FIRST(head);					\
	    (var) != NULL && ((tvar) = TAILQ_NEXT(var, field), 1);	\
	    (var) = (tvar))
#endif

/* ---- Config globals (not yet migrated to swm_config) ------------------- */

extern bool		bar_enabled;
extern int		bar_height;
extern bool		bar_at_bottom;
extern bool		bar_version;
extern char		bar_vertext[];
extern const char	*buildstr;
extern char		*bar_fonts;
extern int		region_padding;

extern bool		warp_focus;
extern bool		warp_pointer;
extern bool		workspace_clamp;
extern int		workspace_limit;
extern bool		workspace_autorotate;
extern bool		cycle_visible;
extern bool		cycle_empty;

extern bool		click_to_raise;
extern unsigned int	focus_mode;
extern int		focus_close;
extern bool		focus_close_wrap;
extern int		focus_default;
extern int		uniconify_order;

extern int		fullscreen_unfocus;
extern int		maximized_unfocus;
extern bool		max_layout_maximize;
extern bool		center_autobalance;

extern int		boundary_width;
extern int		snap_range;
extern int		move_step;
extern int		resize_step;

extern int		spawn_position;

/* ---- Globals from the X11 backend -------------------------------------- */

extern bool		debug_enabled;
extern int		search_resp_action;
extern pid_t		searchpid;
extern int		select_list_pipe[2];
extern int		select_resp_pipe[2];
extern bool		font_adjusted;

/* Layout table and order. */
extern struct swm_layout	layouts[];
extern struct swm_layout	*layout_order[];
extern int			layout_order_count;

/* ---- Forward declarations ----------------------------------------------- */

/*
 * Functions now declared in x11.h or swm_internal.h (non-static):
 *   flush, update_bars, update_layout, refresh_strut     (main.c)
 *   unmap_window, print_stacking                         (x11_stacking.c)
 *   set_frame_focused, unfocus_win, set_region,
 *     validate_win, update_win_layer_related,
 *     get_win_state, client_msg, kill_refs               (x11_manage.c)
 *   contain_window, get_boundary                         (libswm/layout.c)
 *   store_float_geom, load_float_geom                    (libswm/layout.c)
 *   region_under                                         (x11_manage.c)
 */

/* Internal forward declarations (defined later in this file).
 * transfer_win() and win_to_ws() are also called from main.c's
 * clientmessage()/propertynotify() (EWMH _NET_WM_DESKTOP and
 * WM_TRANSIENT_FOR handling), so they are non-static and prototyped
 * in x11.h. */

/* Functions not yet exported to x11.h. */
struct swm_region		*get_pointer_region(struct swm_screen *);
int				 spawn_expand(struct swm_screen *,
				    struct spawn_prog *, int, char ***);

/* Bar font rendering (defined in main.c, not yet in x11.h). */
extern bool			 bar_font_legacy;
extern XFontSet			 bar_fs;
extern XFontSetExtents		*bar_fs_extents;

#ifdef X_HAVE_UTF8_STRING
#define DRAWSTRING(x...)	Xutf8DrawString(x)
#define TEXTEXTENTS(x...)	Xutf8TextExtents(x)
#else
#define DRAWSTRING(x...)	XmbDrawString(x)
#define TEXTEXTENTS(x...)	XmbTextExtents(x)
#endif

/* Rotation lookup for rotatews(). */
#define SWM_MODE_VFLIP		(1 << 0)
#define SWM_MODE_HFLIP		(1 << 1)
#define SWM_MODE_NORMAL		(0)
#define SWM_MODE_LEFT		(SWM_MODE_VFLIP)
#define SWM_MODE_INVERTED	(SWM_MODE_VFLIP | SWM_MODE_HFLIP)
#define SWM_MODE_RIGHT		(SWM_MODE_HFLIP)

static struct rotation_mode {
	uint16_t	r;
	uint8_t		mode;
} rotation_map[] = {
	{ XCB_RANDR_ROTATION_ROTATE_0,		SWM_MODE_NORMAL },
	{ XCB_RANDR_ROTATION_ROTATE_90,		SWM_MODE_LEFT },
	{ XCB_RANDR_ROTATION_ROTATE_180,	SWM_MODE_INVERTED },
	{ XCB_RANDR_ROTATION_ROTATE_270,	SWM_MODE_RIGHT },
};

/* ---- Pointer-grab move/resize support ----------------------------------- */

/*
 * Cursor table, as main.c's cursors_load() sets it up.
 * Duplicated locally (same pattern as x11_randr.c) until centralized in
 * x11.h; the real cursors[] data lives in main.c.
 */
enum {
	XC_FLEUR,
	XC_BOTTOM_LEFT_CORNER,
	XC_BOTTOM_RIGHT_CORNER,
	XC_BOTTOM_SIDE,
	XC_LEFT_PTR,
	XC_LEFT_SIDE,
	XC_RIGHT_SIDE,
	XC_SIZING,
	XC_TOP_LEFT_CORNER,
	XC_TOP_RIGHT_CORNER,
	XC_TOP_SIDE,
	XC_MAX
};
struct cursors {
	char		*name;		/* Name used by Xcursor. */
	uint8_t		cf_char;	/* cursorfont index. */
	xcb_cursor_t	cid;
};
extern struct cursors	cursors[];

/* event_handle(), clientmessage(): prototyped in x11.h (main.c). */

/* Button/pointer grab event mask for move/resize (spectrwm.c ~line 278). */
#define BUTTONMASK		(XCB_EVENT_MASK_BUTTON_PRESS |		\
				    XCB_EVENT_MASK_BUTTON_RELEASE)
#define MOUSEMASK		(BUTTONMASK|XCB_EVENT_MASK_POINTER_MOTION)

/* Resize direction bits (spectrwm.c ~line 1184). */
#define SWM_SIZE_VFLIP		(0x1)
#define SWM_SIZE_HFLIP		(0x2)
#define SWM_SIZE_VERT		(0x4)
#define SWM_SIZE_HORZ		(0x8)

#define SWM_SIZE_TOP		(SWM_SIZE_VERT | SWM_SIZE_VFLIP)
#define SWM_SIZE_BOTTOM		(SWM_SIZE_VERT)
#define SWM_SIZE_RIGHT		(SWM_SIZE_HORZ)
#define SWM_SIZE_LEFT		(SWM_SIZE_HORZ | SWM_SIZE_HFLIP)
#define SWM_SIZE_TOPLEFT	(SWM_SIZE_TOP | SWM_SIZE_LEFT)
#define SWM_SIZE_TOPRIGHT	(SWM_SIZE_TOP | SWM_SIZE_RIGHT)
#define SWM_SIZE_BOTTOMLEFT	(SWM_SIZE_BOTTOM | SWM_SIZE_LEFT)
#define SWM_SIZE_BOTTOMRIGHT	(SWM_SIZE_BOTTOM | SWM_SIZE_RIGHT)

/*
 * _NET_WM_MOVERESIZE client-message semantics (EWMH spec).
 * Used by moveresize_win() to dispatch to move_win_pointer()/
 * resize_win_pointer().
 */
enum {
	EWMH_WM_MOVERESIZE_SIZE_TOPLEFT = 0,
	EWMH_WM_MOVERESIZE_SIZE_TOP = 1,
	EWMH_WM_MOVERESIZE_SIZE_TOPRIGHT = 2,
	EWMH_WM_MOVERESIZE_SIZE_RIGHT = 3,
	EWMH_WM_MOVERESIZE_SIZE_BOTTOMRIGHT = 4,
	EWMH_WM_MOVERESIZE_SIZE_BOTTOM = 5,
	EWMH_WM_MOVERESIZE_SIZE_BOTTOMLEFT = 6,
	EWMH_WM_MOVERESIZE_SIZE_LEFT = 7,
	EWMH_WM_MOVERESIZE_MOVE = 8,
	EWMH_WM_MOVERESIZE_SIZE_KEYBOARD = 9,
	EWMH_WM_MOVERESIZE_MOVE_KEYBOARD = 10,
	EWMH_WM_MOVERESIZE_CANCEL = 11,
};

/* ====================================================================== */
/*                       EXTRACTED HELPER FUNCTIONS                       */
/* ====================================================================== */

struct swm_region *
get_region(struct swm_screen *s, int index)
{
	struct swm_region	*r;
	int			 i;

	DNPRINTF(SWM_D_FOCUS, "id: %d\n", index);

	if (index == 0)
		return (s->r);

	r = TAILQ_FIRST(&s->rl);
	for (i = 0; r && i < index - 1; ++i)
		r = TAILQ_NEXT(r, entry);

	return (r);
}

const char *
get_wm_state_label(uint32_t state)
{
	const char *label;
	switch (state) {
	case XCB_ICCCM_WM_STATE_WITHDRAWN:
		label = "Withdrawn";
		break;
	case XCB_ICCCM_WM_STATE_NORMAL:
		label = "Normal";
		break;
	case XCB_ICCCM_WM_STATE_ICONIC:
		label = "Iconic";
		break;
	default:
		label = "Unknown";
	}

	return (label);
}

struct swm_region *
get_current_region(struct swm_screen *s)
{
	struct swm_region		*r;
	struct swm_win			*w;

	if (s == NULL)
		errx(1, "missing screen.");

	/* 1. Focused region */
	r = s->r_focus;
	if (r == NULL) {
		/* 2. Region of window with input focus. */
		w = find_window(get_input_focus());
		if (w && w->ws)
			r = w->ws->r;

		if (r == NULL) {
			/* 3. Region with pointer. */
			r = get_pointer_region(s);
			if (r == NULL)
				/* 4. Default. */
				r = TAILQ_FIRST(&s->rl);
		}
	}

	DNPRINTF(SWM_D_MISC, "idx: %d\n", get_region_index(r));

	return (r);
}

bool
follow_pointer(struct swm_screen *s, unsigned int type)
{
	bool	result;

	result = (follow_mode(type) && s->r_focus &&
	    !ws_maponfocus(s->r_focus->ws) &&
	    s->r_focus == get_pointer_region(s));
	DNPRINTF(SWM_D_FOCUS, "%s\n", YESNO(result));

	return (result);
}

struct swm_win *
get_pointer_win(struct swm_screen *s)
{
	struct swm_win			*win = NULL;
	xcb_query_pointer_reply_t	*qpr;

	qpr = xcb_query_pointer_reply(conn,
	    xcb_query_pointer(conn, X11_SCREEN(s)->root), NULL);
	if (qpr) {
		win = find_window(qpr->child);
		if (win)
			pointer_window = qpr->child;
		free(qpr);
	}

	return (win);
}

/* Return the 'main' window in specified workspace. */
struct swm_win *
get_main_window(struct swm_workspace *ws)
{
	struct swm_win		*mwin = NULL;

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

void
stack(struct swm_region *r)
{
	extern struct swm_ctx *ctx;
	struct swm_win	*w;

	swm_stack(ctx, r);

	/* swm_stack computed geometry into win->g; apply it to each window.
	 * libswm defers update_window/adjust_font to the backend. */
	if (r == NULL || r->ws == NULL)
		return;

	TAILQ_FOREACH(w, &r->ws->winlist, entry) {
		if (HIDDEN(w))
			continue;
		update_window(w);
	}
}

/* Apply unfocus conditions on windows in workspace unrelated to win. */
int
apply_unfocus(struct swm_workspace *ws, struct swm_win *win)
{
	struct swm_win		*w;
	int			count = 0;
	uint32_t		changed = 0;

	if (ws == NULL)
		goto out;

	DNPRINTF(SWM_D_MISC, "ws: %d\n", ws->idx);

	if (ws_maxstack(ws))
		goto out;

	if (maximized_unfocus == SWM_UNFOCUS_NONE &&
	    fullscreen_unfocus == SWM_UNFOCUS_NONE)
		goto out;

	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (win_related(w, win))
			continue;

		if (MAXIMIZED(w))
			switch (maximized_unfocus) {
			case SWM_UNFOCUS_RESTORE:
				changed |= ewmh_apply_flags(w,
				    w->ewmh_flags & ~SWM_F_MAXIMIZED);
				break;
			case SWM_UNFOCUS_ICONIFY:
				changed |= ewmh_apply_flags(w,
				    w->ewmh_flags | SWM_F_HIDDEN);
				break;
			case SWM_UNFOCUS_FLOAT:
				changed |= ewmh_apply_flags(w,
				    (w->ewmh_flags | SWM_F_ABOVE) &
				    ~SWM_F_MAXIMIZED);
				break;
			case SWM_UNFOCUS_BELOW:
				changed |= ewmh_apply_flags(w,
				    (w->ewmh_flags | SWM_F_BELOW));
				break;
			case SWM_UNFOCUS_QUICK_BELOW:
				changed = 1;
				break;
			default:
				break;
			}

		if (FULLSCREEN(w))
			switch (fullscreen_unfocus) {
			case SWM_UNFOCUS_RESTORE:
				changed |= ewmh_apply_flags(w,
				    w->ewmh_flags & ~SWM_F_FULLSCREEN);
				break;
			case SWM_UNFOCUS_ICONIFY:
				changed |= ewmh_apply_flags(w,
				    w->ewmh_flags | SWM_F_HIDDEN);
				break;
			case SWM_UNFOCUS_FLOAT:
				changed |= ewmh_apply_flags(w,
				    (w->ewmh_flags | SWM_F_ABOVE) &
				    ~SWM_F_FULLSCREEN);
				break;
			case SWM_UNFOCUS_BELOW:
				changed |= ewmh_apply_flags(w,
				    (w->ewmh_flags | SWM_F_BELOW));
				break;
			case SWM_UNFOCUS_QUICK_BELOW:
				changed = 1;
				break;
			default:
				break;
			}

		if (changed) {
			update_win_layer_related(w);
			ewmh_update_wm_state(w);
			ewmh_update_actions(w);
			changed = 0;
			++count;
		}
	}
out:
	return (count);
}

void
rotatews(struct swm_workspace *ws, uint16_t rot)
{
	int		i, j, d;
	uint8_t		mode = 0;

	if (ws->cur_layout != &layouts[SWM_V_STACK] &&
	    ws->cur_layout != &layouts[SWM_H_STACK])
		return;

	/* Get current mode. */
	mode = (ws->l_state.vertical_flip ? SWM_MODE_VFLIP : 0) |
	    (ws->l_state.horizontal_flip ? SWM_MODE_HFLIP : 0);

	/* Get offset to new rotation. */
	d = 0;
	for (i = 0; i < LENGTH(rotation_map); i++)
		if (rotation_map[i].r == ws->rotation) {
			for (j = 0; j < LENGTH(rotation_map); j++) {
				if (rotation_map[(i + j) %
				    LENGTH(rotation_map)].r == rot) {
					d = j;
					break;
				}
			}
			break;
		}

	/* Apply offset to current flip. */
	for (i = 0; i < LENGTH(rotation_map); i++)
		if (rotation_map[i].mode == mode) {
			mode = rotation_map[(i + d) %
			    LENGTH(rotation_map)].mode;
			break;
		}

	/* Swap layout if rotation axis changed. */
	if ((ws->rotation & SWM_ROTATION_VERT) !=
	    (rot & SWM_ROTATION_VERT))
		ws->cur_layout =
		    (ws->cur_layout == &layouts[SWM_V_STACK] ?
		    &layouts[SWM_H_STACK] : &layouts[SWM_V_STACK]);

	/* Set new mode. */
	ws->l_state.vertical_flip = (mode & SWM_MODE_VFLIP);
	ws->l_state.horizontal_flip = (mode & SWM_MODE_HFLIP);
	ws->rotation = rot;
}

void
prioritize_window(struct swm_win *win)
{
	struct swm_win		*w, *tmpw;
	struct swm_win_list	ordered, unordered;

	if (win == NULL)
		return;

	DNPRINTF(SWM_D_STACK, "win %#lx\n", WINID(win));

	/* Prioritize the window and related windows by hierarchy. */
	TAILQ_INIT(&unordered);
	TAILQ_INIT(&ordered);

	TAILQ_FOREACH_SAFE(w, &win->s->priority, priority_entry,
	    tmpw) {
		if (win_related(w, win)) {
			TAILQ_REMOVE(&win->s->priority, w,
			    priority_entry);
			if (!win_main(w))
				TAILQ_INSERT_TAIL(&unordered, w,
				    priority_entry);
		}
	}

	append_descendants(win->main, &ordered, &unordered, win, 0,
	    win->s->managed_count);

	/* Prepend to the priority queue. */
	TAILQ_CONCAT(&ordered, &win->s->priority, priority_entry);
	TAILQ_CONCAT(&win->s->priority, &ordered, priority_entry);
}

#define DEBUG_MAXROWS		(3)
void
debug_refresh(struct swm_win *win)
{
	struct swm_screen	*s;
	struct swm_stackable	*st;
	struct swm_win		*w;
#ifdef HAVE_XFT
	XftDraw			*draw;
	XGlyphInfo		info;
#endif
	GC			l_draw;
	XGCValues		l_gcv;
	XRectangle		l_ibox, l_lbox = {0, 0, 0, 0};
	xcb_rectangle_t		rect;
	uint32_t		wc[4], mask, width, height, gcv[1];
	int			widx, sidx, fidx, pidx, i, rows;
	size_t			len[DEBUG_MAXROWS];
	char			*str[DEBUG_MAXROWS];
	char			*buf, *sp, *b;

	if (debug_enabled) {
		s = win->s;

		/* Create debug window if it doesn't exist. */
		if (X11_WIN(win)->debug == XCB_WINDOW_NONE) {
			X11_WIN(win)->debug = xcb_generate_id(conn);
			wc[0] = getcolorpixel(s, SWM_S_COLOR_BAR, 0);
			wc[1] = getcolorpixel(s,
			    SWM_S_COLOR_BAR_BORDER, 0);
			wc[2] = X11_SCREEN(s)->colormap;

			xcb_create_window(conn,
			    X11_SCREEN(s)->depth,
			    X11_WIN(win)->debug,
			    X11_WIN(win)->frame, 0, 0, 10, 10, 1,
			    XCB_WINDOW_CLASS_INPUT_OUTPUT,
			    X11_SCREEN(s)->visual,
			    XCB_CW_BACK_PIXEL |
			    XCB_CW_BORDER_PIXEL |
			    XCB_CW_COLORMAP, wc);

			if (win->mapped)
				xcb_map_window(conn,
				    X11_WIN(win)->debug);
		}

		if (!win->mapped)
			return;

		/* Determine workspace window list index. */
		widx = 0;
		TAILQ_FOREACH(w, &win->ws->winlist, entry) {
			++widx;
			if (w == win)
				break;
		}

		/* Determine stacking index (bottom up). */
		sidx = 0;
		SLIST_FOREACH(st, &X11_SCREEN(s)->stack, entry) {
			++sidx;
			if (st->type == STACKABLE_WIN &&
			    st->win == win)
				break;
		}

		/* Determine recent focus index. */
		fidx = 0;
		TAILQ_FOREACH(w, &s->fl, focus_entry) {
			++fidx;
			if (w == win)
				break;
		}

		/* Determine priority index. */
		pidx = 0;
		TAILQ_FOREACH(w, &s->priority, priority_entry) {
			++pidx;
			if (w == win)
				break;
		}

		if (asprintf(&buf,
		    "%#x f:%#x m:%#lx p:%#lx\n"
		    "l:%d wl:%d st:%d fl:%d pr:%d\n"
		    "vi:%#x cm:%#x im:%s",
		    X11_WIN(win)->id, X11_WIN(win)->frame,
		    WINID(win->main), WINID(win->parent),
		    st->layer, widx, sidx, fidx, pidx,
		    X11_SCREEN(s)->visual,
		    X11_SCREEN(s)->colormap,
		    get_win_input_model_label(win)) == -1)
			return;

		/* Determine rows and window dimensions. */
		sp = buf;
		width = 1;
		rows = 0;
		while ((b = strsep(&sp, "\n"))) {
			if (*b == '\0')
				continue;

			str[rows] = b;
			len[rows] = strlen(b);

			if (bar_font_legacy) {
				TEXTEXTENTS(bar_fs, str[rows],
				    len[rows], &l_ibox, &l_lbox);
				if (l_lbox.width > (int)width)
					width = l_lbox.width;
			}
#ifdef HAVE_XFT
			else {
				XftTextExtentsUtf8(display,
				    X11_SCREEN(s)->bar_xftfonts[0],
				    (FcChar8 *)str[rows],
				    len[rows], &info);
				if (info.xOff > (int)width)
					width = info.xOff;
			}
#endif
			rows++;
			if (rows == DEBUG_MAXROWS)
				break;
		}

		if (bar_font_legacy)
			height =
			    bar_fs_extents->max_logical_extent.height;
#ifdef HAVE_XFT
		else
			height =
			    X11_SCREEN(s)->bar_xftfonts[0]->height;
#else
		else
			height = 16;	/* fallback */
#endif

		/* Add 1px pad. */
		width += 2;
		height += 2;

		mask = XCB_CONFIG_WINDOW_X |
		    XCB_CONFIG_WINDOW_Y |
		    XCB_CONFIG_WINDOW_WIDTH |
		    XCB_CONFIG_WINDOW_HEIGHT;
		wc[0] = wc[1] = win_border(win);

		/* Add 1px pad for window. */
		wc[2] = width + 2;
		wc[3] = height * rows + 2;

		xcb_configure_window(conn,
		    X11_WIN(win)->debug, mask, wc);

		/* Draw a filled rectangle to 'clear' window. */
		rect.x = 0;
		rect.y = 0;
		rect.width = wc[2];
		rect.height = wc[3];

		gcv[0] = getcolorpixel(s, SWM_S_COLOR_BAR, 0);
		xcb_change_gc(conn, X11_SCREEN(s)->gc,
		    XCB_GC_FOREGROUND, gcv);
		xcb_poly_fill_rectangle(conn,
		    X11_WIN(win)->debug,
		    X11_SCREEN(s)->gc, 1, &rect);

		/* Draw text. */
		if (bar_font_legacy) {
			l_gcv.graphics_exposures = 0;
			l_draw = XCreateGC(display,
			    X11_WIN(win)->debug, 0, &l_gcv);

			XSetForeground(display, l_draw,
			    getcolorpixel(s,
			    SWM_S_COLOR_BAR_FONT, 0));

			for (i = 0; i < rows; i++)
				DRAWSTRING(display,
				    X11_WIN(win)->debug,
				    bar_fs, l_draw, 2,
				    (height - l_lbox.height) / 2 -
				    l_lbox.y +
				    height * i + 1,
				    str[i], len[i]);

			XFreeGC(display, l_draw);
		}
#ifdef HAVE_XFT
		else {
			draw = XftDrawCreate(display,
			    X11_WIN(win)->debug,
			    X11_SCREEN(s)->xvisual,
			    X11_SCREEN(s)->colormap);

			for (i = 0; i < rows; i++)
				XftDrawStringUtf8(draw,
				    getcolorxft(s,
				    SWM_S_COLOR_BAR_FONT, 0),
				    X11_SCREEN(s)->bar_xftfonts[0],
				    2,
				    (height +
				    X11_SCREEN(s)->bar_xftfonts[0]
				    ->height) / 2 -
				    X11_SCREEN(s)->bar_xftfonts[0]
				    ->descent +
				    height * i + 1,
				    (FcChar8 *)str[i], len[i]);

			XftDrawDestroy(draw);
		}
#endif

		free(buf);
	} else if (X11_WIN(win)->debug != XCB_WINDOW_NONE) {
		xcb_destroy_window(conn, X11_WIN(win)->debug);
		X11_WIN(win)->debug = XCB_WINDOW_NONE;
	}
}

void
update_debug(struct swm_screen *s)
{
	struct swm_win		*w;

	if (swm_debug == 0)
		return;

	TAILQ_FOREACH(w, &s->managed, manage_entry)
		debug_refresh(w);
}

void
unmap_workspace(struct swm_workspace *ws)
{
	struct swm_win	*w;

	if (ws == NULL)
		return;

	TAILQ_FOREACH(w, &ws->winlist, entry) {
		unmap_window(w);
		set_frame_focused(w, false);
	}
}

/* Focus a window all in one go. */
void
focus_win(struct swm_screen *s, struct swm_win *win)
{
	DNPRINTF(SWM_D_FOCUS, "win %#lx\n", WINID(win));

	if (validate_win(win)) {
		kill_refs(win);
		win = NULL;
	}

	set_focus(s, win);

	if (win)
		update_win_layer_related(win);

	refresh_stack(s);
	update_stacking(s);
	update_mapping(s);
	update_focus(s);

	DNPRINTF(SWM_D_FOCUS, "done\n");
}

void
focus_window(xcb_window_t id)
{
	struct swm_win			*w;

	DNPRINTF(SWM_D_FOCUS, "id: %#x\n", id);

	if (id == XCB_WINDOW_NONE)
		return;

	if ((w = find_window(id))) {
		if (w->quirks & SWM_Q_NOFOCUSPOINTER) {
			DNPRINTF(SWM_D_EVENT,
			    "ignore; NOFOCUSPOINTER\n");
			return;
		}
		focus_win(w->s, get_focus_magic(w));
	} else
		focus_window_region(id);
}

/* Apply follow mode focus policy. */
void
focus_follow(struct swm_screen *s, struct swm_region *r,
    struct swm_win *win)
{
	struct swm_region	*rr;

	/* Try to focus pointer, otherwise window, otherwise region. */
	if (win && (validate_win(win) || win->ws->r != r))
		win = NULL;

	if (r && !ws_maponfocus(r->ws) &&
	    (rr = get_pointer_region(s)) &&
	    (rr == r || rr == s->r)) {
		if (pointer_window != XCB_WINDOW_NONE)
			focus_window(pointer_window);
		else if (r->ws->focus == NULL)
			focus_win(s, win ?
			    get_focus_magic(win) :
			    get_focus_magic(
			    get_ws_focus(r->ws)));
	} else if (win) {
		focus_win(s, get_focus_magic(win));
	} else if (r)
		focus_win(s,
		    get_focus_magic(get_ws_focus(r->ws)));

	xcb_flush(conn);
}

void
focus_region(struct swm_region *r)
{
	struct swm_win		*nfw;
	struct swm_region	*old_r;

	if (r == NULL)
		return;

	old_r = r->s->r_focus;
	set_region(r);

	nfw = get_focus_magic(get_ws_focus(r->ws));
	if (nfw) {
		focus_win(nfw->s, nfw);
	} else {
		/* New region is empty; manually unfocus win. */
		if (old_r && old_r != r) {
			unfocus_win(old_r->ws->focus);
			/* Clear bar since empty. */
			bar_draw(X11_REGION(old_r)->bar);
		}
		bar_draw(X11_REGION(r)->bar);

		set_input_focus(X11_REGION(r)->id, true);
		ewmh_update_active_window(r->s);
	}

	if (apply_unfocus(r->s->r->ws, NULL)) {
		refresh_stack(r->s);
		update_stacking(r->s);
		stack(r->s->r);
		update_mapping(r->s);
	}
}

/* Try to set window region based on coords or window center. */
void
regionize(struct swm_win *win, int x, int y)
{
	struct swm_region *r, *r_orig;

	if (win == NULL)
		return;

	r = region_under(win->s, x, y);
	if (r == NULL) {
		r = region_under(win->s,
		    X(win) + WIDTH(win) / 2,
		    Y(win) + HEIGHT(win) / 2);
		if (r == NULL)
			return;
	}

	/* Only change focused region with ws-free windows. */
	if (win_free(win)) {
		set_region(r);
		update_bars(r->s);
		return;
	}

	if (r != win->ws->r) {
		apply_unfocus(r->ws, NULL);
		win->g_float = win->g;
		update_gravity(win);
		/* Maintain original position. */
		win->g_float.x -= win->g_grav.x;
		win->g_float.y -= win->g_grav.y;
		win->g_floatref = r->g;
		win->g_floatref_root = false;

		if (!ws_floating(r->ws))
			win->ewmh_flags |= SWM_F_ABOVE;

		r_orig = win->ws->r;

		win_to_ws(win, r->ws, 0);
		set_region(r);

		update_win_layer_related(win);
		refresh_stack(win->s);
		update_stacking(win->s);

		/* Need to restack both regions. */
		stack(r_orig);
		stack(r);
		update_mapping(win->s);

		update_bars(r->s);
	}
}

void
unsnap_win(struct swm_win *win, bool inplace)
{
	uint32_t	newf;

	DNPRINTF(SWM_D_MISC, "win %#lx inplace: %s\n", WINID(win),
	    YESNO(inplace));

	if (inplace) {
		win->g_float = win->g;
		update_gravity(win);
		/* Maintain original position. */
		win->g_float.x -= win->g_grav.x;
		win->g_float.y -= win->g_grav.y;
		win->g_floatref = get_boundary(win);
		win->g_floatref_root = false;
	}

	newf = (win->ewmh_flags | SWM_F_MANUAL) &
	    ~SWM_F_MAXIMIZED;
	if (!(ws_floating(win->ws) ||
	    win->quirks & SWM_Q_NOTILE) ||
	    win_free(win))
		newf |= SWM_F_ABOVE;
	if (ewmh_apply_flags(win, newf)) {
		ewmh_update_wm_state(win);
		ewmh_update_actions(win);
		update_win_layer_related(win);

		refresh_stack(win->s);
		update_stacking(win->s);
		if (inplace) {
			stack(win->ws->r);
			update_mapping(win->s);
		}
	}
}

void
uniconify_win(struct swm_win *win)
{
	struct swm_screen	*s;
	bool			follow;

	if (win == NULL)
		return;

	s = win->s;

	ewmh_apply_flags(win, win->ewmh_flags & ~SWM_F_HIDDEN);
	ewmh_update_wm_state(win);

	set_focus_redirect(win);
	follow = follow_mode(SWM_FOCUS_TYPE_UNICONIFY);
	if (!follow)
		set_focus(s, get_focus_magic(win));

	apply_unfocus(win->ws, win);
	refresh_stack(s);
	update_stacking(s);
	refresh_strut(s);
	stack(win->ws->r);
	update_mapping(s);

	if (!follow) {
		update_focus(s);
		center_pointer(win->ws->r);
	}

	flush(); /* win can be freed. */
	if (follow)
		focus_follow(s, s->r_focus, win);

	if (validate_win(win) == 0) {
		draw_frame(win);
		debug_refresh(win);
	}
}

/*
 * move_win_pointer — interactive (mouse) window move.
 *
 * Grabs the pointer and keyboard cancel key, then runs its own XCB
 * event loop until the button/key that started the move is released
 * (or cancel_key / _NET_WM_MOVERESIZE CANCEL is seen).  Extracted from
 * spectrwm.c move_win_pointer() (~line 11412).
 */
static void
move_win_pointer(struct swm_win *win, struct swm_binding *bp, uint32_t x_root,
    uint32_t y_root)
{
	struct swm_geometry		g_orig, b;
	xcb_generic_event_t		*evt;
	xcb_motion_notify_event_t	*mne;
	xcb_button_press_event_t	*bpe;
	xcb_key_press_event_t		*kpe;
	xcb_client_message_event_t	*cme;
	xcb_timestamp_t			timestamp = 0, mintime;
	int				dx, dy;
	bool				focused, moving, snapped, inplace;

	{
		xcb_grab_pointer_cookie_t	pc;
		xcb_grab_pointer_reply_t	*pr;

		pc = xcb_grab_pointer(conn, 0, X11_WIN(win)->id, MOUSEMASK,
		    XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
		    XCB_WINDOW_NONE, cursors[XC_FLEUR].cid, XCB_CURRENT_TIME);
		pr = xcb_grab_pointer_reply(conn, pc, NULL);
		if (pr == NULL || pr->status != XCB_GRAB_STATUS_SUCCESS) {
			free(pr);
			return;
		}
		free(pr);
	}

	/* Release keyboard freeze if called via keybind. */
	if (bp->type == KEYBIND)
		xcb_allow_events(conn, XCB_ALLOW_ASYNC_KEYBOARD,
		     XCB_CURRENT_TIME);

	/* Offer another means of termination, as recommended by the spec. */
	xcb_grab_key(conn, 0, X11_WIN(win)->id, XCB_MOD_MASK_ANY,
	    cancel_keycode, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_SYNC);

	g_orig = win->g;
	b = get_boundary(win);
	inplace = (!win_floating(win) || MAXIMIZED(win));
	snapped = (snap_range && inplace);
	if (!snapped) {
		unsnap_win(win, inplace);
		regionize(win, x_root, y_root);
		contain_window(win, b, boundary_width,
		    SWM_CW_ALLSIDES | SWM_CW_SOFTBOUNDARY);
		update_window(win);
	}
	xcb_flush(conn);

	focused = win_focused(win);
	dx = x_root - X(win);
	dy = y_root - Y(win);
	mintime = 1000 / X11_SCREEN(win->s)->rate;
	moving = true;
	while (moving && (evt = get_next_event(true))) {
		switch (XCB_EVENT_RESPONSE_TYPE(evt)) {
		case XCB_BUTTON_RELEASE:
			bpe = (xcb_button_press_event_t *)evt;
			event_time = bpe->time;
			if (bp->type == BTNBIND && (bp->value == bpe->detail ||
			    bp->value == XCB_BUTTON_INDEX_ANY))
				moving = false;
			xcb_allow_events(conn, XCB_ALLOW_ASYNC_POINTER,
			    bpe->time);
			xcb_flush(conn);
			break;
		case XCB_KEY_RELEASE:
			kpe = (xcb_key_press_event_t *)evt;
			event_time = kpe->time;
			if (keybindreleased(bp, kpe))
				moving = false;
			xcb_allow_events(conn, XCB_ALLOW_ASYNC_KEYBOARD,
			    kpe->time);
			xcb_flush(conn);
			break;
		case XCB_MOTION_NOTIFY:
			mne = (xcb_motion_notify_event_t *)evt;
			event_time = mne->time;
			DNPRINTF(SWM_D_EVENT, "MOTION_NOTIFY: root: %#x time: "
			    "%#x, root_x: %d, root_y: %d\n", mne->root,
			    mne->time, mne->root_x, mne->root_y);
			X(win) = mne->root_x - dx;
			Y(win) = mne->root_y - dy;

			/* Don't sync faster than the current rate limit. */
			if ((mne->time - timestamp) > mintime) {
				timestamp = mne->time;

				if (snapped &&
				    !contain_window(win, g_orig, snap_range,
				    SWM_CW_ALLSIDES | SWM_CW_SOFTBOUNDARY)) {
					unsnap_win(win, inplace);
					snapped = false;
				} else {
					regionize(win, mne->root_x,
							mne->root_y);
					b = get_boundary(win);
					contain_window(win, b, boundary_width,
					    SWM_CW_ALLSIDES |
					    SWM_CW_SOFTBOUNDARY);
				}

				update_window(win);
				xcb_flush(conn);
			}
			break;
		case XCB_BUTTON_PRESS:
			bpe = (xcb_button_press_event_t *)evt;
			event_time = bpe->time;
			/* Thaw and ignore. */
			xcb_allow_events(conn, XCB_ALLOW_ASYNC_POINTER,
			    bpe->time);
			xcb_flush(conn);
			break;
		case XCB_KEY_PRESS:
			kpe = (xcb_key_press_event_t *)evt;
			event_time = kpe->time;
			/* Handle cancel_key. */
			if ((xcb_key_press_lookup_keysym(syms, kpe, 0)) ==
			    cancel_key)
				moving = false;

			/* Ignore. */
			xcb_allow_events(conn, XCB_ALLOW_ASYNC_KEYBOARD,
			    kpe->time);
			xcb_flush(conn);
			break;
		case XCB_CLIENT_MESSAGE:
			cme = (xcb_client_message_event_t *)evt;
			if (cme->type == ewmh[_NET_WM_MOVERESIZE].atom) {
				DNPRINTF(SWM_D_EVENT, "_NET_WM_MOVERESIZE\n");
				if (cme->data.data32[2] ==
				    EWMH_WM_MOVERESIZE_CANCEL)
					moving = false;
			} else
				clientmessage(cme);
			break;
		default:
			/* Window can be freed or lose focus here. */
			event_handle(evt);

			if (validate_win(win)) {
				DNPRINTF(SWM_D_EVENT, "invalid win\n");
				free(evt);
				goto out;
			}
			if (focused && !win_focused(win)) {
				DNPRINTF(SWM_D_EVENT, "win lost focus\n");
				free(evt);
				goto out;
			}
			break;
		}
		free(evt);
	}
	if (snapped) {
		contain_window(win, g_orig, snap_range, SWM_CW_ALLSIDES |
		    SWM_CW_SOFTBOUNDARY);
		update_window(win);
	} else if (timestamp) {
		b = get_boundary(win);
		contain_window(win, b, boundary_width,
		    SWM_CW_ALLSIDES | SWM_CW_SOFTBOUNDARY);
		update_window(win);
	}
	store_float_geom(win);
out:
	xcb_ungrab_key(conn, cancel_keycode, X11_WIN(win)->id,
	    XCB_MOD_MASK_ANY);
	xcb_ungrab_pointer(conn, XCB_CURRENT_TIME);
	xcb_flush(conn);
	DNPRINTF(SWM_D_EVENT, "done\n");
}

void
move_win(struct swm_win *win, struct swm_binding *bp, int opt)
{
	xcb_query_pointer_reply_t	*qpr = NULL;
	bool				step = false, inplace;

	if (win == NULL)
		return;

	if (FULLSCREEN(win) || WINDESKTOP(win) || WINDOCK(win))
		return;

	DNPRINTF(SWM_D_EVENT,
	    "win %#x, floating: %s, transient: %#x\n",
	    X11_WIN(win)->id, YESNO(ABOVE(win)),
	    X11_WIN(win)->transient_for);

	switch (opt) {
	case SWM_ARG_ID_MOVELEFT:
		X(win) -= (move_step - border_width);
		step = true;
		break;
	case SWM_ARG_ID_MOVERIGHT:
		X(win) += (move_step - border_width);
		step = true;
		break;
	case SWM_ARG_ID_MOVEUP:
		Y(win) -= (move_step - border_width);
		step = true;
		break;
	case SWM_ARG_ID_MOVEDOWN:
		Y(win) += (move_step - border_width);
		step = true;
		break;
	default:
		break;
	}
	if (step) {
		inplace = (!win_floating(win) || MAXIMIZED(win));
		unsnap_win(win, inplace);
		flush();

		/* It's possible for win to have been freed. */
		if (validate_win(win)) {
			DNPRINTF(SWM_D_EVENT, "invalid win.\n");
			goto out;
		}

		regionize(win, -1, -1);
		contain_window(win, get_boundary(win),
		    boundary_width, SWM_CW_ALLSIDES);
		update_window(win);
		store_float_geom(win);
		return;
	}

	/* get cursor offset from window root */
	qpr = xcb_query_pointer_reply(conn,
	    xcb_query_pointer(conn, X11_WIN(win)->id),
	    NULL);
	if (qpr == NULL)
		return;

	move_win_pointer(win, bp, qpr->root_x, qpr->root_y);
	free(qpr);
out:
	DNPRINTF(SWM_D_EVENT, "done\n");
}

/*
 * resize_win_pointer — interactive (mouse) window resize.
 *
 * Grabs the pointer (with an edge/corner-appropriate cursor) and runs
 * its own XCB event loop, resizing from the edge(s) selected by `dir`
 * until release/cancel.  Extracted from spectrwm.c resize_win_pointer()
 * (~line 11022).
 */
static void
resize_win_pointer(struct swm_win *win, struct swm_binding *bp,
    uint32_t x_root, uint32_t y_root, uint32_t dir, bool center)
{
	struct swm_geometry		g, b;
	xcb_cursor_t			cursor;
	xcb_generic_event_t		*evt;
	xcb_motion_notify_event_t	*mne;
	xcb_button_press_event_t	*bpe;
	xcb_key_press_event_t		*kpe;
	xcb_client_message_event_t	*cme;
	xcb_timestamp_t			timestamp = 0, mintime;
	int				dx, dy;
	bool				focused, resizing;
	bool				inplace = false;

	if (MAXIMIZED(win) || ws_floating(win->ws))
		inplace = true;
	else if (!(win_notile(win) || ABOVE(win)))
		return;

	if (center)
		cursor = cursors[XC_SIZING].cid;
	else
		switch (dir) {
		case SWM_SIZE_TOPLEFT:
			cursor = cursors[XC_TOP_LEFT_CORNER].cid;
			break;
		case SWM_SIZE_TOP:
			cursor = cursors[XC_TOP_SIDE].cid;
			break;
		case SWM_SIZE_TOPRIGHT:
			cursor = cursors[XC_TOP_RIGHT_CORNER].cid;
			break;
		case SWM_SIZE_RIGHT:
			cursor = cursors[XC_RIGHT_SIDE].cid;
			break;
		case SWM_SIZE_BOTTOMRIGHT:
			cursor = cursors[XC_BOTTOM_RIGHT_CORNER].cid;
			break;
		case SWM_SIZE_BOTTOM:
			cursor = cursors[XC_BOTTOM_SIDE].cid;
			break;
		case SWM_SIZE_BOTTOMLEFT:
			cursor = cursors[XC_BOTTOM_LEFT_CORNER].cid;
			break;
		case SWM_SIZE_LEFT:
			cursor = cursors[XC_LEFT_SIDE].cid;
			break;
		default:
			cursor = cursors[XC_SIZING].cid;
			break;
		}

	{
		xcb_grab_pointer_cookie_t	pc;
		xcb_grab_pointer_reply_t	*pr;

		pc = xcb_grab_pointer(conn, 0, X11_WIN(win)->id, MOUSEMASK,
		    XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_WINDOW_NONE,
		    cursor, XCB_CURRENT_TIME);
		pr = xcb_grab_pointer_reply(conn, pc, NULL);
		if (pr == NULL || pr->status != XCB_GRAB_STATUS_SUCCESS) {
			free(pr);
			return;
		}
		free(pr);
	}

	/* Release keyboard freeze if called via keybind. */
	if (bp->type == KEYBIND)
		xcb_allow_events(conn, XCB_ALLOW_ASYNC_KEYBOARD,
		    XCB_CURRENT_TIME);

	/* Offer another means of termination, as recommended by the spec. */
	xcb_grab_key(conn, 0, X11_WIN(win)->id, XCB_MOD_MASK_ANY,
	    cancel_keycode, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_SYNC);

	unsnap_win(win, inplace);
	xcb_flush(conn);

	focused = win_focused(win);
	mintime = 1000 / X11_SCREEN(win->s)->rate;
	g = win->g;
	resizing = true;
	while (resizing && (evt = get_next_event(true))) {
		switch (XCB_EVENT_RESPONSE_TYPE(evt)) {
		case XCB_BUTTON_RELEASE:
			bpe = (xcb_button_press_event_t *)evt;
			event_time = bpe->time;
			if (bp->type == BTNBIND && (bp->value == bpe->detail ||
			    bp->value == XCB_BUTTON_INDEX_ANY))
				resizing = false;
			break;
		case XCB_KEY_RELEASE:
			kpe = (xcb_key_press_event_t *)evt;
			event_time = kpe->time;
			if (keybindreleased(bp, kpe))
				resizing = false;
			break;
		case XCB_MOTION_NOTIFY:
			mne = (xcb_motion_notify_event_t *)evt;
			event_time = mne->time;
			DNPRINTF(SWM_D_EVENT, "MOTION_NOTIFY: root: %#x\n",
			    mne->root);

			/* cursor offset/delta from start of the operation */
			dx = mne->root_x - x_root;
			dy = mne->root_y - y_root;

			if (dir & SWM_SIZE_VERT) {
				if (dir & SWM_SIZE_VFLIP)
					dy = -dy;
				if (center) {
					if (g.h / 2 + dy < 1)
						dy = 1 - g.h / 2;
					Y(win) = g.y - dy;
					HEIGHT(win) = g.h + 2 * dy;
				} else {
					if (g.h + dy < 1)
						dy = 1 - g.h;
					if (dir & SWM_SIZE_VFLIP)
						Y(win) = g.y - dy;
					HEIGHT(win) = g.h + dy;
				}
			}
			if (dir & SWM_SIZE_HORZ) {
				if (dir & SWM_SIZE_HFLIP)
					dx = -dx;
				if (center) {
					if (g.w / 2 + dx < 1)
						dx = 1 - g.w / 2;
					X(win) = g.x - dx;
					WIDTH(win) = g.w + 2 * dx;
				} else {
					if (g.w + dx < 1)
						dx = 1 - g.w;
					if (dir & SWM_SIZE_HFLIP)
						X(win) = g.x - dx;
					WIDTH(win) = g.w + dx;
				}
			}
			update_gravity(win);

			/* Don't sync faster than the current rate limit. */
			if ((mne->time - timestamp) > mintime) {
				store_float_geom(win);
				timestamp = mne->time;
				regionize(win, mne->root_x, mne->root_y);

				b = get_boundary(win);
				contain_window(win, b, boundary_width,
				    SWM_CW_ALLSIDES | SWM_CW_RESIZABLE |
				    SWM_CW_HARDBOUNDARY | SWM_CW_SOFTBOUNDARY);
				update_window(win);
				xcb_flush(conn);
			}
			break;
		case XCB_BUTTON_PRESS:
			bpe = (xcb_button_press_event_t *)evt;
			event_time = bpe->time;
			/* Ignore. */
			DNPRINTF(SWM_D_EVENT, "BUTTON_PRESS ignored\n");
			xcb_allow_events(conn, XCB_ALLOW_ASYNC_POINTER,
			    bpe->time);
			xcb_flush(conn);
			break;
		case XCB_KEY_PRESS:
			kpe = (xcb_key_press_event_t *)evt;
			event_time = kpe->time;
			/* Handle cancel_key. */
			if ((xcb_key_press_lookup_keysym(syms, kpe, 0)) ==
			    cancel_key)
				resizing = false;

			/* Ignore. */
			DNPRINTF(SWM_D_EVENT, "KEY_PRESS ignored\n");
			xcb_allow_events(conn, XCB_ALLOW_ASYNC_KEYBOARD,
			    kpe->time);
			xcb_flush(conn);
			break;
		case XCB_CLIENT_MESSAGE:
			cme = (xcb_client_message_event_t *)evt;
			if (cme->type == ewmh[_NET_WM_MOVERESIZE].atom) {
				DNPRINTF(SWM_D_EVENT, "_NET_WM_MOVERESIZE\n");
				if (cme->data.data32[2] ==
				    EWMH_WM_MOVERESIZE_CANCEL)
					resizing = false;
			} else
				clientmessage(cme);
			break;
		default:
			/* Window can be freed or lose focus here. */
			event_handle(evt);

			if (validate_win(win)) {
				DNPRINTF(SWM_D_EVENT, "invalid win\n");
				free(evt);
				goto out;
			}
			if (focused && !win_focused(win)) {
				DNPRINTF(SWM_D_EVENT, "win lost focus\n");
				free(evt);
				goto out;
			}
			break;
		}
		free(evt);
	}
	if (timestamp) {
		contain_window(win, b, boundary_width, SWM_CW_ALLSIDES |
		    SWM_CW_RESIZABLE | SWM_CW_HARDBOUNDARY |
		    SWM_CW_SOFTBOUNDARY);
		update_window(win);
	}
	store_float_geom(win);
out:
	xcb_ungrab_key(conn, cancel_keycode, X11_WIN(win)->id,
	    XCB_MOD_MASK_ANY);
	xcb_ungrab_pointer(conn, XCB_CURRENT_TIME);
	xcb_flush(conn);
	DNPRINTF(SWM_D_EVENT, "done\n");
}

/*
 * moveresize_win — handle an EWMH _NET_WM_MOVERESIZE client message by
 * driving the interactive move_win_pointer()/resize_win_pointer() grab
 * loops.  Extracted from spectrwm.c moveresize_win() (~line 17523);
 * called from main.c's clientmessage().
 */
void
moveresize_win(struct swm_win *win, xcb_client_message_event_t *e)
{
	struct swm_binding	b;
	uint32_t		dir = 0;
	bool			move;

	/*
	 * _NET_WM_MOVERESIZE
	 * window = window to be moved or resized
	 * message_type = _NET_WM_MOVERESIZE
	 * format = 32
	 * data.l[0] = x_root
	 * data.l[1] = y_root
	 * data.l[2] = direction
	 * data.l[3] = button
	 * data.l[4] = source indication
	 */
	DNPRINTF(SWM_D_EVENT, "win %#lx, event win: %#x, x_root: %d, "
	    "y_root: %d, direction: %u, button: %#x\n", WINID(win), e->window,
	    e->data.data32[0], e->data.data32[1], e->data.data32[2],
	    e->data.data32[3]);

	move = false;
	switch (e->data.data32[2]) {
	case EWMH_WM_MOVERESIZE_SIZE_TOPLEFT:
		dir = SWM_SIZE_TOPLEFT;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_TOP:
		dir = SWM_SIZE_TOP;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_TOPRIGHT:
		dir = SWM_SIZE_TOPRIGHT;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_RIGHT:
		dir = SWM_SIZE_RIGHT;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_BOTTOMRIGHT:
		dir = SWM_SIZE_BOTTOMRIGHT;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_BOTTOM:
		dir = SWM_SIZE_BOTTOM;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_BOTTOMLEFT:
		dir = SWM_SIZE_BOTTOMLEFT;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_LEFT:
		dir = SWM_SIZE_LEFT;
		break;
	case EWMH_WM_MOVERESIZE_MOVE:
		move = true;
		break;
	case EWMH_WM_MOVERESIZE_SIZE_KEYBOARD:
	case EWMH_WM_MOVERESIZE_MOVE_KEYBOARD:
		DNPRINTF(SWM_D_EVENT, "ignore; keyboard move/resize.\n");
		return;
	case EWMH_WM_MOVERESIZE_CANCEL:
		DNPRINTF(SWM_D_EVENT, "ignore; cancel.\n");
		return;
	default:
		DNPRINTF(SWM_D_EVENT, "invalid direction.\n");
		return;
	}

	b.type = BTNBIND;
	b.value = e->data.data32[3];

	if (move)
		move_win_pointer(win, &b, e->data.data32[0], e->data.data32[1]);
	else
		resize_win_pointer(win, &b, e->data.data32[0],
		    e->data.data32[1], dir, false);
	DNPRINTF(SWM_D_EVENT, "done.\n");
}

void
resize_win(struct swm_win *win, struct swm_binding *bp,
    int opt)
{
	struct swm_geometry		b;
	xcb_query_pointer_reply_t	*xpr = NULL;
	uint32_t			dir;
	bool				inplace = false, step = false;

	if (win == NULL)
		return;

	if (FULLSCREEN(win) || WINDESKTOP(win) || WINDOCK(win))
		return;

	b = get_boundary(win);

	DNPRINTF(SWM_D_EVENT,
	    "win %#x, floating: %s, transient: %#x\n",
	    X11_WIN(win)->id, YESNO(ABOVE(win)),
	    X11_WIN(win)->transient_for);

	/* Override floating geometry for maximized windows. */
	if (MAXIMIZED(win) || ws_floating(win->ws)) {
		inplace = true;
	} else if (!(win_notile(win) || ABOVE(win)))
		return;

	switch (opt) {
	case SWM_ARG_ID_WIDTHSHRINK:
		if (WIDTH(win) > (uint32_t)resize_step)
			WIDTH(win) -= resize_step;
		else
			WIDTH(win) = 1;
		step = true;
		break;
	case SWM_ARG_ID_WIDTHGROW:
		WIDTH(win) += resize_step;
		step = true;
		break;
	case SWM_ARG_ID_HEIGHTSHRINK:
		if (HEIGHT(win) > (uint32_t)resize_step)
			HEIGHT(win) -= resize_step;
		else
			HEIGHT(win) = 1;
		step = true;
		break;
	case SWM_ARG_ID_HEIGHTGROW:
		HEIGHT(win) += resize_step;
		step = true;
		break;
	default:
		break;
	}
	if (step) {
		unsnap_win(win, inplace);
		flush();

		/* It's possible for win to have been freed. */
		if (validate_win(win)) {
			DNPRINTF(SWM_D_EVENT, "invalid win\n");
			return;
		}

		contain_window(win, b, boundary_width,
		    SWM_CW_ALLSIDES | SWM_CW_RESIZABLE |
		    SWM_CW_HARDBOUNDARY);
		update_window(win);
		store_float_geom(win);
		return;
	}

	contain_window(win, b, boundary_width,
	    SWM_CW_ALLSIDES | SWM_CW_RESIZABLE |
	    SWM_CW_SOFTBOUNDARY);
	update_window(win);

	/* get cursor offset from window root */
	xpr = xcb_query_pointer_reply(conn,
	    xcb_query_pointer(conn, X11_WIN(win)->id),
	    NULL);
	if (xpr == NULL)
		return;

	dir = SWM_SIZE_HORZ | SWM_SIZE_VERT;
	if (xpr->win_x < (int32_t)(WIDTH(win) / 2))
		dir |= SWM_SIZE_HFLIP;
	if (xpr->win_y < (int32_t)(HEIGHT(win) / 2))
		dir |= SWM_SIZE_VFLIP;

	resize_win_pointer(win, bp, xpr->root_x, xpr->root_y, dir,
	    (opt == SWM_ARG_ID_CENTER));
	free(xpr);
	DNPRINTF(SWM_D_EVENT, "done\n");
}

/*
 * spawn_custom — fork/exec a configured "program" entry (autorun/spawn
 * config directives), with $bar_color-style variable substitution done
 * by spawn_expand().  Extracted from spectrwm.c spawn_custom() (~line
 * 11825).
 */
void
spawn_custom(struct swm_screen *s, union swm_arg *args, const char *spawn_name)
{
	struct spawn_prog	*prog;
	struct swm_region	*r;
	union swm_arg		a;
	char			**real_args;
	unsigned int		flags;
	int			spawn_argc, i, wsid;

	(void)args;

	if (s == NULL)
		return;

	if ((prog = spawn_find(spawn_name)) == NULL) {
		warnx("spawn_custom: program %s not found", spawn_name);
		return;
	}

	r = get_current_region(s);
	wsid = r->ws->idx;

	if ((spawn_argc = spawn_expand(s, prog, wsid, &real_args)) < 0)
		return;

	a.argv = real_args;

	/*
	 * Matches spectrwm.c spawn_custom() (~line 11852): always close the
	 * child's stdin/stdout (SWM_SPAWN_CLOSE_FD), and export the target
	 * workspace as an env var (SWM_SPAWN_WS) unless the program's own
	 * flags asked to opt out via SWM_SPAWN_NOSPAWNWS.
	 */
	flags = prog->flags | SWM_SPAWN_CLOSE_FD;
	if (!(flags & SWM_SPAWN_NOSPAWNWS))
		flags |= SWM_SPAWN_WS;

	{
		pid_t	pid;

		pid = fork();
		if (pid == -1) {
			warn("spawn_custom: fork");
		} else if (pid == 0) {
			spawn(wsid, &a, flags);
		}
	}

	for (i = 0; i < spawn_argc; i++)
		free(real_args[i]);
	free(real_args);
}

void
spawn_select(struct swm_region *r, union swm_arg *args,
    const char *spawn_name, pid_t *pid)
{
	struct spawn_prog	*prog;
	union swm_arg		a;
	char			**real_args;
	int			i, spawn_argc;

	(void)args;

	if ((prog = spawn_find(spawn_name)) == NULL) {
		warnx("spawn_select: program %s not found",
		    spawn_name);
		return;
	}

	if ((spawn_argc = spawn_expand(r->s, prog,
	    r->ws->idx, &real_args)) < 0)
		return;
	a.argv = real_args;

	if (pipe(select_list_pipe) == -1)
		err(1, "pipe error");
	if (pipe(select_resp_pipe) == -1)
		err(1, "pipe error");

	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "could not disable SIGPIPE");
	switch (*pid = fork()) {
	case -1:
		warn("spawn_select: fork");
		close(select_list_pipe[0]);
		close(select_list_pipe[1]);
		close(select_resp_pipe[0]);
		close(select_resp_pipe[1]);
		return;
	case 0: /* child */
		if (dup2(select_list_pipe[0],
		    STDIN_FILENO) == -1) {
			warn("spawn_select: dup2");
			_exit(1);
		}
		if (dup2(select_resp_pipe[1],
		    STDOUT_FILENO) == -1) {
			warn("spawn_select: dup2");
			_exit(1);
		}
		close(select_list_pipe[1]);
		close(select_resp_pipe[0]);
		spawn(r->ws->idx, &a, 0);
		break;
	default: /* parent */
		close(select_list_pipe[0]);
		close(select_resp_pipe[1]);
		break;
	}

	for (i = 0; i < spawn_argc; i++)
		free(real_args[i]);
	free(real_args);
}
/* ====================================================================== */
/*                          WORKSPACE ACTIONS                             */
/* ====================================================================== */

/*
 * switchws — switch the active region's workspace.
 *
 * This is the internal workspace-switch engine (originally
 * switch_workspace() in spectrwm.c).  The thin action-handler
 * wrapper that looked up bp->num is gone; x11_hid.c resolves the
 * workspace and calls this directly.
 */
void
switchws(struct swm_screen *s, struct swm_workspace *ws, bool noclamp,
    bool follow)
{
	struct swm_region	*r, *other_r;
	struct swm_workspace	*old_ws;
	struct swm_win		*nfw;

	r = s->r_focus;
	if (r == NULL || ws == NULL)
		return;

	if (rg_root(r) || ws_root(ws))
		return;

	old_ws = r->ws;
	if (old_ws == ws) {
		if (win_free(s->focus)) {
			set_focus(s, get_focus_magic(get_ws_focus(ws)));
			apply_unfocus(s->r->ws, NULL);
			refresh_stack(s);
			update_stacking(s);
			update_mapping(s);
			update_focus(s);
			center_pointer(r);
			flush();
		}
		return;
	}

	DNPRINTF(SWM_D_WS, "screen[%d]:%dx%d+%d+%d: %d -> %d\n", s->idx,
	    WIDTH(r), HEIGHT(r), X(r), Y(r), (old_ws ? old_ws->idx : -2),
	    ws->idx);

	other_r = ws->r;
	if (other_r && workspace_clamp && !noclamp) {
		DNPRINTF(SWM_D_WS, "ws clamped.\n");
		if (warp_focus) {
			DNPRINTF(SWM_D_WS, "warping focus to region "
			    "with ws %d\n", ws->idx);
			focus_region(other_r);
			center_pointer(other_r);
			flush();
		}
		return;
	}

	if (other_r) {
		/* The other ws is visible in another region, exchange them. */
		other_r->ws_prior = ws;
		other_r->ws = old_ws;
		old_ws->r = other_r;

		if (workspace_autorotate)
			rotatews(old_ws, ROTATION(other_r));
	} else
		/* The other workspace is hidden, hide this one. */
		old_ws->r = NULL;

	if (workspace_autorotate)
		rotatews(ws, ROTATION(r));

	/* Attach new ws. */
	r->ws_prior = old_ws;
	r->ws = ws;
	ws->r = r;

	/* Prepare focus. */
	nfw = get_focus_magic(get_ws_focus(ws));
	set_focus(s, nfw);
	if (apply_unfocus(s->r->ws, NULL))
		stack(s->r);
	apply_unfocus(ws, nfw);
	refresh_stack(s);
	update_stacking(s);
	refresh_strut(s);
	update_layout(s);
	update_mapping(s);

	/* Unmap old windows. */
	if (old_ws->r == NULL)
		unmap_workspace(old_ws);

	bar_draw(X11_REGION(r)->bar);
	if (other_r)
		bar_draw(X11_REGION(other_r)->bar);

	ewmh_update_current_desktop(s);
	ewmh_update_desktops(s);	/* spectrwm's ewmh_update_number_of_desktops() */

	if (!follow)
		update_focus(s);

	center_pointer(r);
	flush();
	if (follow)
		focus_follow(s, r, NULL);

	DNPRINTF(SWM_D_WS, "done\n");
}

/*
 * cyclews — cycle through workspaces (next/prev/move).
 */
void
cyclews(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r, *rr;
	struct swm_workspace	*ws, *nws = NULL;
	struct swm_win		*winfocus;
	int			i;
	bool			allowempty = false, mv = false;

	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;
	ws = r->ws;
	winfocus = ws->focus;

	DNPRINTF(SWM_D_WS, "id: %d, screen[%d]:%dx%d+%d+%d, ws: %d\n",
	    args->id, s->idx, WIDTH(r), HEIGHT(r), X(r), Y(r), ws->idx);

	for (i = 0; i < workspace_limit; ++i) {
		switch (args->id) {
		case SWM_ARG_ID_CYCLEWS_MOVE_UP:
			mv = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_UP_ALL:
			allowempty = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_UP:
			nws = get_workspace(s, (ws->idx + i + 1) %
			    workspace_limit);
			break;
		case SWM_ARG_ID_CYCLEWS_MOVE_DOWN:
			mv = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_DOWN_ALL:
			allowempty = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_DOWN:
			nws = get_workspace(s, (workspace_limit +
			    ws->idx - i - 1) % workspace_limit);
			break;
		default:
			return;
		};

		if (nws == NULL)
			return;

		DNPRINTF(SWM_D_WS, "curws: %d, nws: %d, allowempty: %d, "
		    "mv: %d, cycle_visible: %d, cycle_empty: %d\n",
		    ws->idx, nws->idx, allowempty, mv,
		    cycle_visible, cycle_empty);

		if (!allowempty && !cycle_empty &&
		    TAILQ_EMPTY(&nws->winlist))
			continue;
		if (!cycle_visible && nws->r)
			continue;
		/* New workspace found. */
		break;
	}

	if (nws && nws != ws) {
		if (mv && winfocus) {
			/* Move window to new ws without unmapping. */
			win_to_ws(winfocus, nws, SWM_WIN_NOUNMAP);
			rr = nws->r;
			if (rr) {
				if (!workspace_clamp) {
					/* Swap workspaces. */
					r->ws_prior = ws;
					r->ws = nws;
					nws->r = r;

					rr->ws_prior = nws;
					rr->ws = ws;
					ws->r = rr;
				}
				/* else leave ws on other region. */
			} else {
				nws->r = r;
				r->ws = nws;
				r->ws_prior = ws;
				ws->r = NULL;
			}

			/* Hot set new focus. */
			prioritize_window(winfocus);
			draw_frame(get_ws_focus_prev(nws));

			if (nws->r != r)
				set_region(nws->r);

			apply_unfocus(nws, NULL);
			refresh_stack(r->s);
			update_stacking(s);

			if (rr)
				stack(rr);
			else
				unmap_workspace(ws);
			stack(r);
			update_mapping(s);

			bar_draw(X11_REGION(r)->bar);
			if (rr)
				bar_draw(X11_REGION(rr)->bar);

			ewmh_update_current_desktop(r->s);
			center_pointer(nws->r);
			flush();
		} else {
			switchws(s, nws, false,
			    follow_mode(SWM_FOCUS_TYPE_WORKSPACE));
		}
	}

	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/*
 * priorws — switch to prior workspace.
 */
void
priorws(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;

	(void)flags;
	(void)args;

	if ((r = get_current_region(s)) == NULL)
		return;

	DNPRINTF(SWM_D_WS, "id: %d, screen[%d]:%dx%d+%d+%d, ws: %d\n",
	    args->id, s->idx, WIDTH(r), HEIGHT(r), X(r), Y(r), r->ws->idx);

	if (r->ws_prior == NULL)
		return;

	switchws(s, r->ws_prior, false,
	    follow_mode(SWM_FOCUS_TYPE_WORKSPACE));
	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/*
 * emptyws — find and switch to an empty workspace.
 */
void
emptyws(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_workspace	*ws = NULL;
	struct swm_win		*win;
	int			i;

	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;

	DNPRINTF(SWM_D_WS, "id: %d, screen[%d]:%dx%d+%d+%d, ws: %d\n",
	    args->id, s->idx, WIDTH(r), HEIGHT(r), X(r), Y(r), r->ws->idx);

	/* Find first empty ws. */
	for (i = 0; i < workspace_limit; ++i) {
		ws = get_workspace(s, i);
		if (TAILQ_EMPTY(&ws->winlist))
			break;
	}
	if (i >= workspace_limit) {
		DNPRINTF(SWM_D_FOCUS, "no empty ws.\n");
		return;
	}

	switch (args->id) {
	case SWM_ARG_ID_WS_EMPTY_MOVE:
		win = s->focus;
		if (win == NULL || win_free(win))
			return;
		transfer_win(win, ws);
		/* FALLTHROUGH */
	case SWM_ARG_ID_WS_EMPTY:
		switchws(s, ws, false,
		    follow_mode(SWM_FOCUS_TYPE_WORKSPACE));
		break;
	default:
		DNPRINTF(SWM_D_FOCUS, "invalid id: %d\n", args->id);
	}

	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/* ====================================================================== */
/*                            FOCUS ACTIONS                               */
/* ====================================================================== */

/*
 * focus — focus next/prev/main/prior/urgent/free window.
 */
void
focus(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*head, *cur_focus = NULL, *winfocus = NULL;
	struct swm_win_list	*wl = NULL;
	struct swm_workspace	*ws, *cws, *wws;
	int			i, d, wincount;

	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;

	ws = r->ws;
	wl = &ws->winlist;

	cur_focus = s->focus;
	if (cur_focus == NULL)
		cur_focus = get_focus_magic(get_ws_focus(ws));

	DNPRINTF(SWM_D_FOCUS, "id: %d, cur_focus: %#lx\n", args->id,
	    WINID(cur_focus));

	/* Make sure an uniconified window has focus, if one exists. */
	if (cur_focus == NULL) {
		cur_focus = TAILQ_FIRST(wl);
		while (cur_focus != NULL && HIDDEN(cur_focus))
			cur_focus = TAILQ_NEXT(cur_focus, entry);

		DNPRINTF(SWM_D_FOCUS, "new cur_focus: %#lx\n",
		    WINID(cur_focus));
	}

	cws = cur_focus ? cur_focus->ws : NULL;

	switch (args->id) {
	case SWM_ARG_ID_FOCUSPREV:
		if (cur_focus == NULL)
			goto out;

		wincount = count_win(ws, SWM_COUNT_ALL) +
		    count_win(s->r->ws, SWM_COUNT_ALL);
		winfocus = cur_focus->main;
		for (i = 0; i < wincount; ++i) {
			winfocus = TAILQ_PREV(winfocus, swm_win_list, entry);
			if (winfocus == NULL) {
				winfocus = TAILQ_LAST(wl, swm_win_list);
				if (winfocus == NULL)
					break;
			}
			if (HIDDEN(winfocus) || !win_main(winfocus))
				continue;
			if (winfocus->quirks & SWM_Q_NOFOCUSCYCLE)
				continue;
			break;
		}
		break;
	case SWM_ARG_ID_FOCUSNEXT:
		if (cur_focus == NULL)
			goto out;

		wincount = count_win(ws, SWM_COUNT_ALL) +
		    count_win(s->r->ws, SWM_COUNT_ALL);
		winfocus = cur_focus->main;
		for (i = 0; i < wincount; ++i) {
			winfocus = TAILQ_NEXT(winfocus, entry);
			if (winfocus == NULL) {
				winfocus = TAILQ_FIRST(wl);
				if (winfocus == NULL)
					break;
			}
			if (HIDDEN(winfocus) || !win_main(winfocus))
				continue;
			if (winfocus->quirks & SWM_Q_NOFOCUSCYCLE)
				continue;
			break;
		}
		break;
	case SWM_ARG_ID_FOCUSMAIN:
		if (cur_focus == NULL)
			goto out;

		winfocus = get_main_window(ws);
		if (winfocus == cur_focus)
			winfocus = get_ws_focus_prev(ws);
		break;
	case SWM_ARG_ID_FOCUSPRIOR:
		if (cur_focus == NULL)
			goto out;

		winfocus = get_ws_focus_prev(ws);
		break;
	case SWM_ARG_ID_FOCUSURGENT:
		/* Search forward for the next urgent window. */
		winfocus = NULL;
		head = cur_focus;
		d = cws ? cws->idx : ws->idx;

		for (i = 0; i <= workspace_limit + 1; ++i) {
			if (head == NULL) {
				wws = workspace_lookup(s,
				    (d + i + 1) % (workspace_limit + 1) - 1);
				if (wws)
					head = TAILQ_FIRST(&wws->winlist);
			}

			while (head) {
				if (head == cur_focus) {
					if (i > 0) {
						winfocus = NULL;
						break;
					}
				} else if (win_urgent(head)) {
					winfocus = head;
					break;
				}

				head = TAILQ_NEXT(head, entry);
			}

			if (winfocus)
				break;
		}

		/* Switch ws if new focus is on a different ws. */
		if (winfocus && winfocus->ws != ws &&
		    !ws_root(winfocus->ws))
			switchws(s, winfocus->ws, false, false);
		break;
	case SWM_ARG_ID_FOCUSFREE:
		if (s->focus && win_free(s->focus)) {
			winfocus = get_focus_magic(get_ws_focus(ws));
		} else {
			winfocus = get_focus_magic(
			    get_ws_focus(s->r->ws));
			if (winfocus == NULL)
				winfocus = cur_focus;
		}
		break;
	default:
		goto out;
	}

	set_focus(s, get_focus_magic(winfocus));

	if (winfocus && winfocus->ws != cws)
		apply_unfocus(winfocus->ws, NULL);
	else if (winfocus == NULL) {
		apply_unfocus(s->r->ws, NULL);
	}
	apply_unfocus(cws, NULL);

	if (winfocus)
		update_win_layer_related(winfocus);
	refresh_stack(s);
	update_stacking(s);
	stack(r);
	stack(s->r);
	update_mapping(s);

	update_focus(s);
	center_pointer(winfocus ? winfocus->ws->r : r);
	flush();
out:
	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/*
 * focus_pointer — focus window under pointer.
 *
 * For button bindings the focus is already set by buttonpress(), so
 * calling this again is redundant but harmless.  For key bindings
 * this is the only way to move focus to the window under the cursor.
 */
void
focus_pointer(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win		*win;

	(void)args;
	(void)flags;

	win = get_pointer_win(s);
	if (win == NULL)
		return;
	if (click_to_raise && !win_prioritized(win))
		prioritize_window(win);
	focus_win(s, win);
	flush();
}

/* ====================================================================== */
/*                       WINDOW MANIPULATION ACTIONS                      */
/* ====================================================================== */

/*
 * swapwin — swap focused window with next/prev/main.
 */
void
swapwin(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*w, *sw, *pw;
	struct swm_win_list	*wl;

	(void)flags;

	if (s->focus && win_free(s->focus))
		return;

	if ((r = get_current_region(s)) == NULL)
		return;

	DNPRINTF(SWM_D_WS, "id: %d, screen[%d]:%dx%d+%d+%d, ws: %d\n",
	    args->id, s->idx, WIDTH(r), HEIGHT(r), X(r), Y(r), r->ws->idx);

	sw = r->ws->focus;
	if (sw == NULL || FULLSCREEN(sw))
		return;

	if (ws_maxstack(r->ws))
		return;

	if (apply_unfocus(r->ws, NULL) > 0)
		refresh_stack(r->s);

	wl = &sw->ws->winlist;

	switch (args->id) {
	case SWM_ARG_ID_SWAPPREV:
		w = sw = sw->main;
		/* Find prev 'main'. */
		while ((w = TAILQ_PREV(w, swm_win_list, entry)))
			if (!HIDDEN(w) && win_main(w))
				break;

		TAILQ_REMOVE(wl, sw, entry);
		if (w == NULL)
			TAILQ_INSERT_TAIL(wl, sw, entry);
		else
			TAILQ_INSERT_BEFORE(w, sw, entry);
		break;
	case SWM_ARG_ID_SWAPNEXT:
		w = sw = sw->main;
		/* Find next 'main'. */
		while ((w = TAILQ_NEXT(w, entry)))
			if (!HIDDEN(w) && win_main(w))
				break;

		TAILQ_REMOVE(wl, sw, entry);
		if (w == NULL)
			TAILQ_INSERT_HEAD(wl, sw, entry);
		else
			TAILQ_INSERT_AFTER(wl, w, sw, entry);
		break;
	case SWM_ARG_ID_SWAPMAIN:
		sw = sw->main;
		w = get_main_window(r->ws);
		if (w) {
			w = w->main;
			if (w == sw) {
				sw = get_ws_focus_prev(r->ws);
				if (sw)
					sw = sw->main;
			}
		}
		if (w == NULL || sw == NULL || w->ws != sw->ws)
			return;
		pw = w;
		while ((pw = TAILQ_PREV(pw, swm_win_list, entry)))
			if (pw != sw)
				break;
		set_focus_prev(w);
		TAILQ_REMOVE(wl, w, entry);
		TAILQ_INSERT_BEFORE(sw, w, entry);
		TAILQ_REMOVE(wl, sw, entry);
		if (pw)
			TAILQ_INSERT_AFTER(wl, pw, sw, entry);
		else
			TAILQ_INSERT_HEAD(wl, sw, entry);
		break;
	default:
		DNPRINTF(SWM_D_MOVE, "invalid id: %d\n", args->id);
		return;
	}

	ewmh_update_client_list(s);
	ewmh_update_client_list_stacking(s);

	update_stacking(s);
	stack(r);
	update_mapping(s);
	center_pointer(r);
	flush();

	DNPRINTF(SWM_D_MOVE, "done\n");
}

/*
 * move — interactive window move (mouse drag) or keyboard step.
 *
 * The mouse-grab event loop lives in move_win() / move_win_pointer(),
 * which are deep helpers with their own event dispatch, defined above
 * in this file.
 */
void
move(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win		*win = NULL;

	(void)flags;

	if (args->id) {
		/* Keyboard move uses the focus window. */
		win = s->focus;

		/* Disallow move_ on tiled. */
		if (win && !ABOVE(win) && !win_notile(win) &&
		    !ws_floating(win->ws))
			return;
	} else
		/* Mouse move uses the pointer window. */
		win = get_pointer_win(s);

	if (win == NULL)
		return;

	/*
	 * move_win()'s mouse-grab path (move_win_pointer) reads bp->type
	 * and bp->value to recognize the button/key release that ends the
	 * grab; the keyboard step-move path does not dereference bp at
	 * all.  active_binding is set by keypress()/buttonpress()
	 * (x11_hid.c) to the struct swm_binding that triggered this
	 * dispatch -- see x11.h for why it isn't threaded through as a
	 * regular parameter.
	 */
	move_win(win, active_binding, args->id);

	if (args->id)
		center_pointer(win->ws->r);

	flush();
}

/*
 * resize — interactive window resize (mouse drag) or keyboard step.
 */
void
resize(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win		*win = NULL;

	(void)flags;

	if (args->id != SWM_ARG_ID_DONTCENTER &&
	    args->id != SWM_ARG_ID_CENTER)
		/* Keyboard resize uses the focus window. */
		win = s->focus;
	else
		/* Mouse resize uses pointer window. */
		win = get_pointer_win(s);

	if (win == NULL)
		return;

	/*
	 * resize_win()'s mouse-grab path (resize_win_pointer) has the same
	 * bp->type/bp->value needs as move_win_pointer(); see move() above.
	 */
	resize_win(win, active_binding, args->id);

	if (args->id)
		center_pointer(win->ws->r);

	flush();
}

/*
 * floating_toggle — toggle floating state (ABOVE flag).
 */
void
floating_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*win;
	uint32_t		newf;
	bool			follow;

	(void)args;
	(void)flags;

	win = s->focus;
	DNPRINTF(SWM_D_MISC, "win %#lx\n", WINID(win));

	if (win == NULL)
		return;

	r = win->ws->r;

	if ((ws_floating(win->ws) && !ws_root(win->ws) && !BELOW(win)) ||
	    FULLSCREEN(win) || win_notile(win))
		return;

	if (MAXIMIZED(win) || BELOW(win))
		newf = (win->ewmh_flags & ~SWM_F_ABOVE);
	else
		newf = (win->ewmh_flags ^ SWM_F_ABOVE);
	newf &= ~(SWM_F_MAXIMIZED | SWM_F_BELOW);

	if (ws_maxstack(win->ws))
		win->maxstackmax = MAXIMIZED(win);
	else if (ws_root(win->ws)) {
		if ((r = get_current_region(s))) {
			if (!ws_floating(r->ws))
				newf &= ~SWM_F_ABOVE;
			win_to_ws(win, r->ws, SWM_WIN_NOUNMAP);
		}
	}

	ewmh_apply_flags(win, newf);
	ewmh_update_wm_state(win);
	ewmh_update_actions(win);
	update_win_layer_related(win);
	refresh_stack(s);
	update_stacking(s);
	stack(r);
	update_mapping(s);

	follow = follow_mode(SWM_FOCUS_TYPE_CONFIGURE);
	if (!follow && win_focused(win))
		focus_win(s, win);

	center_pointer(r);
	flush();
	if (follow)
		focus_follow(s, r, NULL);

	DNPRINTF(SWM_D_MISC, "done\n");
}

/*
 * free_toggle — toggle free (workspace-independent) state.
 */
void
free_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*win;
	struct swm_workspace	*nws;

	(void)args;
	(void)flags;

	win = s->focus;
	if (win == NULL)
		return;

	r = get_current_region(s);
	nws = (win_free(win) ? r->ws : s->r->ws);

	apply_unfocus(win->ws, win);

	if (!win_free(win)) {
		if (win_floating(win) && !FULLSCREEN(win) &&
		    !MAXIMIZED(win)) {
			win->g_float = win->g;
			update_gravity(win);
			/* Maintain original position. */
			win->g_float.x -= win->g_grav.x;
			win->g_float.y -= win->g_grav.y;
			win->g_floatref = nws->r->g;
			win->g_floatref_root = false;
		}
	}

	win_to_ws(win, nws, SWM_WIN_NOUNMAP);
	update_win_layer_related(win);
	refresh_stack(s);
	update_stacking(s);

	stack(r);
	if (nws->r != r)
		stack(nws->r);

	if (win_free(win))
		store_float_geom(win);

	update_mapping(s);
	draw_frame(win);
	bar_draw(X11_REGION(r)->bar);

	flush();
}

/*
 * below_toggle — toggle below state (BELOW flag).
 */
void
below_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win		*win;

	(void)args;
	(void)flags;

	win = s->focus;
	if (win == NULL)
		return;

	ewmh_apply_flags(win, win->ewmh_flags ^ SWM_F_BELOW);
	ewmh_update_wm_state(win);
	ewmh_update_actions(win);
	update_win_layer_related(win);

	refresh_stack(s);
	update_stacking(s);
	stack(win->ws->r);
	update_mapping(s);

	if (win->ws->focus == win)
		focus_win(s, win);

	center_pointer(win->ws->r);
	flush();
	DNPRINTF(SWM_D_MISC, "done\n");
}

/*
 * fullscreen_toggle — toggle fullscreen state.
 */
void
fullscreen_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win		*win;

	(void)args;
	(void)flags;

	win = s->focus;
	DNPRINTF(SWM_D_MISC, "win %#lx\n", WINID(win));

	if (win == NULL)
		return;

	if (WINDOCK(win) || WINDESKTOP(win))
		return;

	ewmh_apply_flags(win, win->ewmh_flags ^ SWM_F_FULLSCREEN);
	ewmh_update_wm_state(win);
	ewmh_update_actions(win);
	update_win_layer_related(win);

	refresh_stack(s);
	update_stacking(s);
	stack(win->ws->r);
	update_mapping(s);

	if (win == win->ws->focus)
		focus_win(s, win);

	center_pointer(win->ws->r);
	flush();
	DNPRINTF(SWM_D_MISC, "done\n");
}

/*
 * maximize_toggle — toggle maximized state.
 */
void
maximize_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*win;
	bool			follow;

	(void)args;
	(void)flags;

	win = s->focus;
	DNPRINTF(SWM_D_MISC, "win %#lx\n", WINID(win));

	if (win == NULL)
		return;

	if (FULLSCREEN(win) || WINDOCK(win) || WINDESKTOP(win))
		return;

	r = win->ws->r;

	ewmh_apply_flags(win, win->ewmh_flags ^ SWM_F_MAXIMIZED);
	ewmh_update_wm_state(win);
	ewmh_update_actions(win);

	if (ws_maxstack(win->ws))
		win->maxstackmax = MAXIMIZED(win);

	apply_unfocus(win->ws, win);
	update_win_layer_related(win);

	refresh_stack(s);
	update_stacking(s);
	stack(win->ws->r);
	update_mapping(s);

	follow = follow_pointer(s, SWM_FOCUS_TYPE_CONFIGURE);
	if (!follow && win_focused(win)) {
		focus_win(s, win);
		center_pointer(win->ws->r);
	}

	flush();
	if (follow_mode(SWM_FOCUS_TYPE_CONFIGURE))
		focus_follow(s, r, NULL);

	DNPRINTF(SWM_D_MISC, "done\n");
}

/*
 * raise_focus — raise focused window.
 */
void
raise_focus(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win	*win;

	(void)args;
	(void)flags;

	win = s->focus;
	if (win == NULL || win_raised(win))
		return;

	win->ws->focus_raise = win;
	update_win_layer(win);
	prioritize_window(win);
	refresh_stack(s);
	update_stacking(s);

	flush();
}

/*
 * raise_toggle — toggle always-raise on workspace.
 */
void
raise_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;

	(void)args;
	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;

	if (r->ws->focus && MAXIMIZED(r->ws->focus))
		return;

	r->ws->always_raise = !r->ws->always_raise;

	/* Update focused win stacking order. */
	if (r->ws->focus) {
		update_win_layer(r->ws->focus);
		refresh_stack(s);
		update_stacking(s);
	}

	flush();
}

/*
 * iconify — iconify (hide) the focused window.
 */
void
iconify(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*win, *nfw;
	bool			follow;

	(void)args;
	(void)flags;

	win = s->focus;
	if (win == NULL)
		return;

	nfw = get_focus_other(win);
	unfocus_win(win);
	ewmh_apply_flags(win, win->ewmh_flags | SWM_F_HIDDEN);
	ewmh_update_wm_state(win);

	if (nfw == NULL && win_free(win)) {
		if ((r = get_current_region(s)) == NULL)
			return;
		nfw = get_focus_magic(get_ws_focus(r->ws));
	}

	follow = follow_mode(SWM_FOCUS_TYPE_ICONIFY);
	if (!follow && nfw)
		set_focus(s, get_focus_magic(nfw));

	refresh_strut(s);
	stack(win->ws->r);
	update_mapping(s);
	if (!follow) {
		update_focus(s);
		center_pointer(nfw ? nfw->ws->r : win->ws->r);
	}

	flush(); /* win can be freed. */
	if (follow)
		focus_follow(s, s->r_focus, nfw);
}

/*
 * uniconify — uniconify via dmenu selection.
 */
void
uniconify(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*win;
	FILE			*lfile;
	char			*name;
	int			count = 0;

	(void)flags;

	DNPRINTF(SWM_D_MISC, "begin\n");

	if ((r = get_current_region(s)) == NULL)
		return;

	TAILQ_FOREACH(win, &s->iconified, iconify_entry)
		if (win_free(win) || win->ws == r->ws)
			count++;

	DNPRINTF(SWM_D_MISC, "count: %d\n", count);

	if (count == 0)
		return;

	search_r = r;
	search_resp_action = SWM_SEARCH_UNICONIFY;

	spawn_select(r, args, "search", &searchpid);

	if ((lfile = fdopen(select_list_pipe[1], "w")) == NULL) {
		close(select_list_pipe[1]);
		if (searchpid > 0)
			kill(searchpid, SIGTERM);
		searchpid = 0;
		search_resp_action = SWM_SEARCH_NONE;
		return;
	}

	switch (uniconify_order) {
	case SWM_ORDER_WORKSPACE:
		/* Current workspace wins. */
		TAILQ_FOREACH(win, &r->ws->winlist, entry)
			if (HIDDEN(win)) {
				name = get_win_name(X11_WIN(win)->id);
				fprintf(lfile, "%s.%u\n", name,
				    X11_WIN(win)->id);
				free(name);
			}
		/* Tack on 'free' wins. */
		TAILQ_FOREACH(win, &s->r->ws->winlist, entry)
			if (HIDDEN(win)) {
				name = get_win_name(X11_WIN(win)->id);
				fprintf(lfile, "%s.%u\n", name,
				    X11_WIN(win)->id);
				free(name);
			}
		break;
	case SWM_ORDER_EARLIEST:
		TAILQ_FOREACH_REVERSE(win, &s->iconified, swm_win_list,
		    iconify_entry)
			if (win_free(win) || win->ws == r->ws) {
				name = get_win_name(X11_WIN(win)->id);
				fprintf(lfile, "%s.%u\n", name,
				    X11_WIN(win)->id);
				free(name);
			}
		break;
	case SWM_ORDER_LATEST:
		TAILQ_FOREACH(win, &s->iconified, iconify_entry)
			if (win_free(win) || win->ws == r->ws) {
				name = get_win_name(X11_WIN(win)->id);
				fprintf(lfile, "%s.%u\n", name,
				    X11_WIN(win)->id);
				free(name);
			}
		break;
	default:
		DNPRINTF(SWM_D_MISC, "uniconify order invalid: %d\n",
		    uniconify_order);
		break;
	}

	fclose(lfile);
}

/*
 * uniconify_quick — uniconify most recently iconified window.
 */
void
uniconify_quick(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_workspace	*ws;
	struct swm_region	*r;
	struct swm_win		*win;

	(void)args;
	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;
	ws = r->ws;

	TAILQ_FOREACH(win, &s->iconified, iconify_entry)
		if (win_free(win) || win->ws == ws)
			break;

	if (win)
		uniconify_win(win);
}

/*
 * wkill — kill or delete window.
 */
void
wkill(struct swm_screen *s, union swm_arg *args, int flags)
{
	(void)flags;

	DNPRINTF(SWM_D_MISC, "win %#lx, id: %d\n", WINID(s->focus),
	    args->id);

	if (s->focus == NULL)
		return;

	if (args->id == SWM_ARG_ID_KILLWINDOW)
		xcb_kill_client(conn, X11_WIN(s->focus)->id);
	else
		if (s->focus->can_delete)
			client_msg(s->focus, a_delete, event_time);

	xcb_flush(conn);
}

/* ====================================================================== */
/*                          TRANSFER ACTIONS                              */
/* ====================================================================== */

/*
 * transfer_win — internal: move window to workspace, update focus.
 *
 * Not an action handler itself; called by send_to_ws/send_to_rg/emptyws.
 */
void
transfer_win(struct swm_win *win, struct swm_workspace *ws)
{
	struct swm_screen	*s;
	struct swm_workspace	*ows;
	bool			follow;

	s = win->s;
	ows = win->ws;

	DNPRINTF(SWM_D_MOVE, "win %#lx, id: %d\n", WINID(win), ws->idx);

	follow = follow_pointer(s, SWM_FOCUS_TYPE_MOVE);

	if (win_free(win))
		win->ewmh_flags |= SWM_F_ABOVE;

	win_to_ws(win, ws, SWM_WIN_UNFOCUS);
	apply_unfocus(ws, NULL);

	/* Set new focus on target ws. */
	if (!follow && ws_focused(ows)) {
		ws->focus = win;
		set_focus(s, ows->focus);
		draw_frame(get_ws_focus_prev(ws));
	}

	DNPRINTF(SWM_D_STACK, "focus: %#lx, focus_prev: %#lx, "
	    "first: %#lx, win: %#lx\n",
	    WINID(ows->focus), WINID(get_ws_focus_prev(ows)),
	    WINID(TAILQ_FIRST(&ows->winlist)), WINID(win));

	update_win_layer_related(win);
	refresh_stack(s);
	update_stacking(s);

	if (ows->r != ws->r) {
		refresh_strut(s);
		update_layout(s);
	}

	stack(ows->r);
	if (ws->r) {
		if (win_floating(win))
			load_float_geom(win);

		stack(ws->r);
	} else
		store_float_geom(win);

	update_mapping(s);

	if (!follow) {
		update_focus(s);
		center_pointer(ows->r);
	}

	flush();
	if (follow) {
		if (pointer_window != XCB_WINDOW_NONE)
			focus_window(pointer_window);
		else if (ows->focus == NULL && ws_focused(ows))
			focus_win(s,
			    get_focus_magic(get_ws_focus(ows)));
		xcb_flush(conn);
	}
}

/*
 * win_to_ws — internal: move window (and related transients)
 * between workspace winlists.
 */
void
win_to_ws(struct swm_win *win, struct swm_workspace *nws, uint32_t wflags)
{
	struct swm_win		*w, *tmpw;
	struct swm_workspace	*ws;
	uint32_t		wsid;
	bool			focused;

	if (win == NULL || nws == NULL)
		return;

	ws = win->ws;
	if (ws == nws)
		return;

	DNPRINTF(SWM_D_MOVE, "win %#lx, ws %d -> %d, focus: %#lx, "
	    "main: %#lx\n",
	    WINID(win), ws->idx, nws->idx, WINID(ws->focus),
	    WINID(win->main));

	wsid = (nws->idx >= 0 ? (uint32_t)(nws->idx) : 0xffffffff);

	/* Transfer main window and any related transients. */
	TAILQ_FOREACH_SAFE(w, &ws->winlist, entry, tmpw) {
		if (win_related(w, win)) {
			focused = (ws->focus == w);
			if (focused) {
				ws->focus = get_focus_other(w);

				if (wflags & SWM_WIN_UNFOCUS)
					unfocus_win(w);
			}

			/* Unmap if new ws is hidden. */
			if (!(wflags & SWM_WIN_NOUNMAP) && nws->r == NULL)
				unmap_window(w);

			/* Transfer. */
			TAILQ_REMOVE(&ws->winlist, w, entry);
			TAILQ_INSERT_TAIL(&nws->winlist, w, entry);
			w->ws = nws;

			if (focused)
				nws->focus = w;

			/* Cleanup references. */
			if (ws->focus == w)
				ws->focus = NULL;
			if (ws->focus_raise == w)
				ws->focus_raise = NULL;

			DNPRINTF(SWM_D_PROP, "win %#x, set property: "
			    "_NET_WM_DESKTOP: %d\n", X11_WIN(w)->id,
			    wsid);
			xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
			    X11_WIN(w)->id,
			    ewmh[_NET_WM_DESKTOP].atom,
			    XCB_ATOM_CARDINAL, 32, 1, &wsid);
		}
	}

	ewmh_update_client_list(win->s);
	ewmh_update_client_list_stacking(win->s);

	DNPRINTF(SWM_D_MOVE, "done\n");
}

/*
 * send_to_ws — send focused window to a specific workspace.
 *
 * The dispatch layer puts bp->num into args->id.
 */
void
send_to_ws(struct swm_screen *s, union swm_arg *args, int num)
{
	struct swm_workspace	*ws;
	struct swm_win		*win;

	(void)args;

	win = s->focus;
	if (win == NULL)
		return;

	ws = get_workspace(s, num - 1);
	if (ws == NULL || win->ws == ws)
		return;

	transfer_win(win, ws);
	DNPRINTF(SWM_D_MISC, "done\n");
}

/*
 * send_to_rg — send focused window to a specific region.
 *
 * The dispatch layer puts bp->num into args->id.
 */
void
send_to_rg(struct swm_screen *s, union swm_arg *args, int num)
{
	struct swm_region	*r;
	struct swm_win		*win;

	(void)args;

	DNPRINTF(SWM_D_FOCUS, "id: %d\n", num);

	win = s->focus;
	if (win == NULL)
		return;

	r = get_region(s, num);
	if (r == NULL)
		return;

	transfer_win(win, r->ws);
}

/*
 * send_to_rg_relative — send focused window to next/prev region.
 */
void
send_to_rg_relative(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_win		*win;
	struct swm_region	*r, *r_other;

	(void)flags;

	win = s->focus;
	if (win == NULL)
		return;

	if ((r = get_current_region(s)) == NULL)
		return;

	win = r->ws->focus;
	if (win == NULL)
		return;

	if (args->id == 1) {
		r_other = TAILQ_NEXT(r, entry);
		if (r_other == NULL)
			r_other = TAILQ_FIRST(&s->rl);
	} else {
		r_other = TAILQ_PREV(r, swm_region_list, entry);
		if (r_other == NULL)
			r_other = TAILQ_LAST(&s->rl, swm_region_list);
	}

	if (r_other == r)
		return;

	transfer_win(win, r_other->ws);
}

/* ====================================================================== */
/*                            REGION ACTIONS                              */
/* ====================================================================== */

/*
 * focusrg — focus a specific region by index.
 *
 * The dispatch layer puts bp->num into args->id.
 */
void
focusrg(struct swm_screen *s, union swm_arg *args, int num)
{
	struct swm_region	*r;

	(void)args;

	r = get_region(s, num);
	if (r == NULL || s->r_focus == r)
		return;

	focus_region(r);
	center_pointer(r);
	flush();
	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/*
 * cyclerg — cycle through regions (next/prev) or move-cycle.
 */
void
cyclerg(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r, *rr = NULL;
	int			nscreens;

	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;

	nscreens = get_screen_count();
	/* Do nothing if we don't have more than one screen. */
	if (!(nscreens > 1 || outputs > 1))
		return;

	DNPRINTF(SWM_D_FOCUS, "id: %d, region: %d\n", args->id,
	    get_region_index(r));

	switch (args->id) {
	case SWM_ARG_ID_CYCLERG_UP:
	case SWM_ARG_ID_CYCLERG_MOVE_UP:
		rr = TAILQ_NEXT(r, entry);
		if (rr == NULL)
			rr = TAILQ_FIRST(&s->rl);
		break;
	case SWM_ARG_ID_CYCLERG_DOWN:
	case SWM_ARG_ID_CYCLERG_MOVE_DOWN:
		rr = TAILQ_PREV(r, swm_region_list, entry);
		if (rr == NULL)
			rr = TAILQ_LAST(&s->rl, swm_region_list);
		break;
	default:
		return;
	};
	if (rr == NULL)
		return;

	switch (args->id) {
	case SWM_ARG_ID_CYCLERG_UP:
	case SWM_ARG_ID_CYCLERG_DOWN:
		focus_region(rr);
		center_pointer(rr);
		flush();
		break;
	case SWM_ARG_ID_CYCLERG_MOVE_UP:
	case SWM_ARG_ID_CYCLERG_MOVE_DOWN:
		switchws(s, rr->ws, true,
		    follow_mode(SWM_FOCUS_TYPE_WORKSPACE));
		break;
	default:
		return;
	};

	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/* ====================================================================== */
/*                           LAYOUT ACTIONS                               */
/* ====================================================================== */

/*
 * switchlayout — switch to next/prev/specific layout.
 */
void
switchlayout(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_layout	*new_layout = NULL;
	struct swm_region	*r;
	struct swm_workspace	*ws;
	struct swm_win		*w;
	uint32_t		changed = 0;
	int			i;

	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;
	ws = r->ws;

	DNPRINTF(SWM_D_EVENT, "workspace: %d\n", ws->idx);

	switch (args->id) {
	case SWM_ARG_ID_CYCLE_LAYOUT:
		for (i = 0; i < layout_order_count; i++)
			if (layout_order[i] == ws->cur_layout) {
				new_layout =
				    layout_order[(i + 1) %
				    layout_order_count];
				break;
			}

		if (new_layout == NULL)
			new_layout = layout_order[0];
		break;
	case SWM_ARG_ID_LAYOUT_VERTICAL:
		new_layout = &layouts[SWM_V_STACK];
		break;
	case SWM_ARG_ID_LAYOUT_HORIZONTAL:
		new_layout = &layouts[SWM_H_STACK];
		break;
	case SWM_ARG_ID_LAYOUT_MAX:
		new_layout = &layouts[SWM_MAX_STACK];
		break;
	case SWM_ARG_ID_LAYOUT_FLOATING:
		new_layout = &layouts[SWM_FLOATING_STACK];
		break;
	case SWM_ARG_ID_PRIOR_LAYOUT:
		if (ws->prev_layout)
			new_layout = ws->prev_layout;
		break;
	default:
		goto out;
	}

	if (new_layout == NULL || new_layout == ws->cur_layout)
		goto out;

	ws->prev_layout = ws->cur_layout;
	ws->cur_layout = new_layout;

	if (max_layout_maximize) {
		if (!ws_maxstack_prior(ws) && ws_maxstack(ws)) {
			/* Enter max layout. */
			TAILQ_FOREACH(w, &ws->winlist, entry) {
				if (win_notile(w) || WINDOCK(w) ||
				    WINDESKTOP(w))
					continue;
				w->normalmax = MAXIMIZED(w);
				if (!MAXIMIZED(w) && w->maxstackmax) {
					changed |= ewmh_apply_flags(w,
					    w->ewmh_flags |
					    SWM_F_MAXIMIZED);
					ewmh_update_wm_state(w);
					ewmh_update_actions(w);
				}
			}
		} else if (ws_maxstack_prior(ws) && !ws_maxstack(ws)) {
			/* Leave max layout. */
			TAILQ_FOREACH(w, &ws->winlist, entry) {
				if (win_notile(w) || WINDOCK(w) ||
				    WINDESKTOP(w))
					continue;
				w->maxstackmax = MAXIMIZED(w);
				if (MAXIMIZED(w) && !w->normalmax) {
					changed |= ewmh_apply_flags(w,
					    w->ewmh_flags &
					    ~SWM_F_MAXIMIZED);
					ewmh_update_wm_state(w);
					ewmh_update_actions(w);
				}
			}
		}
	}

	changed |= apply_unfocus(ws, NULL);
	if (changed || ws->prev_layout->flags & SWM_L_NOTILE ||
	    ws->cur_layout->flags & SWM_L_NOTILE) {
		TAILQ_FOREACH(w, &ws->winlist, entry)
			if (win_main(w))
				update_win_layer_related(w);
		refresh_stack(s);
		update_stacking(s);
	}

	stack(r);
	update_mapping(s);
	bar_draw(X11_REGION(r)->bar);

	focus_win(s, get_focus_magic(get_ws_focus(ws)));
	center_pointer(r);

	flush();
	if (follow_mode(SWM_FOCUS_TYPE_LAYOUT))
		focus_follow(s, r, NULL);
out:
	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/*
 * stack_config — configure stack (master grow/shrink/add/del, etc.).
 */
void
stack_config(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_workspace	*ws;

	(void)flags;

	if ((r = get_current_region(s)) == NULL)
		return;
	ws = r->ws;

	DNPRINTF(SWM_D_STACK, "id: %d workspace: %d\n", args->id,
	    ws->idx);

	if (apply_unfocus(ws, NULL) > 0) {
		refresh_stack(s);
		update_stacking(s);
		stack(r);
	}

	if (ws->cur_layout->l_config != NULL) {
		ws->cur_layout->l_config(ws, args->id);
		if (args->id == SWM_ARG_ID_CENTERLAYOUT &&
		    center_autobalance)
			ws->cur_layout->l_config(ws,
			    SWM_ARG_ID_STACKBALANCE);
	}

	if (args->id != SWM_ARG_ID_STACKINIT)
		stack(r);

	update_mapping(s);
	bar_draw(X11_REGION(r)->bar);

	center_pointer(r);
	flush();
}

/* ====================================================================== */
/*                          BAR / UI ACTIONS                              */
/* ====================================================================== */

/*
 * bar_toggle — toggle bar visibility.
 */
void
bar_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct x11_bar		*xb;
	int			i, nscreens;

	(void)flags;

	switch (args->id) {
	case SWM_ARG_ID_BAR_TOGGLE_WS:
		if ((r = get_current_region(s))) {
			/* Only change if master switch is enabled. */
			if (bar_enabled)
				r->ws->bar_enabled = !r->ws->bar_enabled;
			else
				bar_enabled = r->ws->bar_enabled = true;
			DNPRINTF(SWM_D_BAR, "ws%d->bar_enabled: %s\n",
			    r->ws->idx, YESNO(bar_enabled));
		}
		break;
	case SWM_ARG_ID_BAR_TOGGLE:
		bar_enabled = !bar_enabled;
		break;
	}

	DNPRINTF(SWM_D_BAR, "bar_enabled: %s\n", YESNO(bar_enabled));

	/* Update bars as necessary. */
	nscreens = get_screen_count();
	for (i = 0; i < nscreens; i++)
		TAILQ_FOREACH(r, &screens[i].base.rl, entry) {
			xb = X11_REGION(r)->bar;
			if (xb) {
				if (bar_enabled && r->ws->bar_enabled) {
					xcb_map_window(conn, xb->id);
					bar_draw(xb);
				} else
					xcb_unmap_window(conn, xb->id);
			}
			stack(r);
			update_mapping(&screens[i].base);
		}

	flush();
}

/*
 * name_workspace — interactive workspace naming via dmenu.
 */
void
name_workspace(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	FILE			*lfile;

	(void)flags;

	DNPRINTF(SWM_D_MISC, "begin\n");

	if ((r = get_current_region(s)) == NULL)
		return;

	search_r = r;
	search_resp_action = SWM_SEARCH_NAME_WORKSPACE;

	spawn_select(r, args, "name_workspace", &searchpid);

	if ((lfile = fdopen(select_list_pipe[1], "w")) == NULL) {
		close(select_list_pipe[1]);
		if (searchpid > 0)
			kill(searchpid, SIGTERM);
		searchpid = 0;
		search_resp_action = SWM_SEARCH_NONE;
		return;
	}

	fprintf(lfile, "%s", "");
	fclose(lfile);
}

/*
 * search_workspace — search workspaces via dmenu.
 */
void
search_workspace(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_workspace	*ws;
	int			i;
	FILE			*lfile;

	(void)flags;

	DNPRINTF(SWM_D_MISC, "begin\n");

	if ((r = get_current_region(s)) == NULL)
		return;

	search_r = r;
	search_resp_action = SWM_SEARCH_SEARCH_WORKSPACE;

	spawn_select(r, args, "search", &searchpid);

	if ((lfile = fdopen(select_list_pipe[1], "w")) == NULL) {
		close(select_list_pipe[1]);
		if (searchpid > 0)
			kill(searchpid, SIGTERM);
		searchpid = 0;
		search_resp_action = SWM_SEARCH_NONE;
		return;
	}

	for (i = 0; i < workspace_limit; ++i) {
		ws = workspace_lookup(s, i);

		fprintf(lfile, "%d%s%s\n", i + 1,
		    ((ws && ws->name) ? ":" : ""),
		    ((ws && ws->name) ? ws->name : ""));
	}

	fclose(lfile);
}

/*
 * search_win_cleanup — destroy and free all outstanding search
 * indicator windows.  Called once the dmenu response has been
 * processed (or if window creation fails partway through).
 * Extracted from spectrwm.c:9760.
 */
void
search_win_cleanup(void)
{
	struct search_window	*sw;

	while ((sw = TAILQ_FIRST(&search_wl)) != NULL) {
		xcb_destroy_window(conn, sw->indicator);
		TAILQ_REMOVE(&search_wl, sw, entry);
		free(sw);
	}
}

/*
 * create_search_win — create a small numbered indicator window in the
 * corner of a client's frame for search_win()'s dmenu-driven window
 * picker.  Returns 0 on success, 1 on failure (matching spectrwm.c so
 * callers can bail the same way).  Extracted from spectrwm.c:9773.
 */
static int
create_search_win(struct swm_win *win, int index)
{
	struct search_window	*sw = NULL;
	struct swm_screen	*s = win->s;
	xcb_window_t		w;
	uint32_t		wa[3];
	uint32_t		offset;
	int			width, height;
	char			str[11];
	size_t			len;
	GC			l_draw;
	XGCValues		l_gcv;
	XRectangle		l_ibox, l_lbox = {0, 0, 0, 0};
#ifdef HAVE_XFT
	XftDraw			*draw;
	XGlyphInfo		info;
#endif

	if ((sw = calloc(1, sizeof(struct search_window))) == NULL) {
		warn("create_search_win: calloc");
		return (1);
	}
	sw->idx = index;
	sw->win = win;

	snprintf(str, sizeof str, "%d", index);
	len = strlen(str);

	w = xcb_generate_id(conn);
	wa[0] = getcolorpixel(s, SWM_S_COLOR_FOCUS, 0);
	wa[1] = getcolorpixel(s, SWM_S_COLOR_UNFOCUS, 0);
	wa[2] = X11_SCREEN(s)->colormap;

	if (bar_font_legacy) {
		TEXTEXTENTS(bar_fs, str, len, &l_ibox, &l_lbox);
		width = l_lbox.width + 4;
		height = bar_fs_extents->max_logical_extent.height + 4;
	}
#ifdef HAVE_XFT
	else {
		XftTextExtentsUtf8(display, X11_SCREEN(s)->bar_xftfonts[0],
		    (FcChar8 *)str, len, &info);
		width = info.xOff + 4;
		height = X11_SCREEN(s)->bar_xftfonts[0]->height + 4;
	}
#else
	else {
		width = 8 * len + 4;
		height = 16;
	}
#endif

	offset = win_border(win);

	xcb_create_window(conn, X11_SCREEN(s)->depth, w,
	    X11_WIN(win)->frame, offset, offset, width, height, 1,
	    XCB_WINDOW_CLASS_INPUT_OUTPUT, X11_SCREEN(s)->visual,
	    XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_COLORMAP, wa);

	xcb_map_window(conn, w);

	sw->indicator = w;
	TAILQ_INSERT_TAIL(&search_wl, sw, entry);

	if (bar_font_legacy) {
		l_gcv.graphics_exposures = 0;
		l_draw = XCreateGC(display, w, 0, &l_gcv);

		XSetForeground(display, l_draw,
		    getcolorpixel(s, SWM_S_COLOR_BAR, 0));

		DRAWSTRING(display, w, bar_fs, l_draw, 2,
		    (bar_fs_extents->max_logical_extent.height -
		    l_lbox.height) / 2 - l_lbox.y + 2, str, len);

		XFreeGC(display, l_draw);
	}
#ifdef HAVE_XFT
	else {
		draw = XftDrawCreate(display, w, X11_SCREEN(s)->xvisual,
		    X11_SCREEN(s)->colormap);

		XftDrawStringUtf8(draw, getcolorxft(s, SWM_S_COLOR_BAR, 0),
		    X11_SCREEN(s)->bar_xftfonts[0], 2, height - 2 -
		    X11_SCREEN(s)->bar_xftfonts[0]->descent,
		    (FcChar8 *)str, len);

		XftDrawDestroy(draw);
	}
#endif

	DNPRINTF(SWM_D_MISC, "mapped win %#x\n", w);

	return (0);
}

/*
 * search_win — search windows via dmenu.
 */
void
search_win(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_region	*r;
	struct swm_win		*win = NULL;
	int			i;
	FILE			*lfile;
	char			*title;

	(void)flags;

	DNPRINTF(SWM_D_MISC, "begin\n");

	if ((r = get_current_region(s)) == NULL)
		return;

	search_r = r;
	search_resp_action = SWM_SEARCH_SEARCH_WINDOW;

	spawn_select(r, args, "search", &searchpid);

	if ((lfile = fdopen(select_list_pipe[1], "w")) == NULL) {
		close(select_list_pipe[1]);
		if (searchpid > 0)
			kill(searchpid, SIGTERM);
		searchpid = 0;
		search_resp_action = SWM_SEARCH_NONE;
		return;
	}

	i = 1;
	TAILQ_FOREACH(win, &r->ws->winlist, entry) {
		if (HIDDEN(win))
			continue;

		if (create_search_win(win, i)) {
			fclose(lfile);
			search_win_cleanup();
			return;
		}

		title = get_win_name(X11_WIN(win)->id);
		fprintf(lfile, "%d%s%s\n", i, (title ? ":" : ""),
		    (title ? title : ""));
		free(title);
		i++;
	}
	/* Tack on 'free' wins. */
	TAILQ_FOREACH(win, &s->r->ws->winlist, entry) {
		if (HIDDEN(win))
			continue;

		if (create_search_win(win, i)) {
			fclose(lfile);
			search_win_cleanup();
			return;
		}

		title = get_win_name(X11_WIN(win)->id);
		fprintf(lfile, "%d%s%s\n", i, (title ? ":" : ""),
		    (title ? title : ""));
		free(title);
		i++;
	}

	fclose(lfile);

	xcb_flush(conn);
}

/*
 * version — toggle version display in bar.
 */
void
version(struct swm_screen *s, union swm_arg *args, int flags)
{
	int		i, nscreens;

	(void)s;
	(void)args;
	(void)flags;

	bar_version = !bar_version;
	if (bar_version)
		snprintf(bar_vertext, SWM_BAR_MAX,
		    SWM_NAME " Version: %s Build: %s", SWM_VERSION, buildstr);
	else
		strlcpy(bar_vertext, "", SWM_BAR_MAX);

	nscreens = get_screen_count();
	for (i = 0; i < nscreens; i++)
		update_bars(&screens[i].base);
	xcb_flush(conn);
}

/*
 * pressbutton — simulate a button press/release.
 */
void
pressbutton(struct swm_screen *s, union swm_arg *args, int flags)
{
	(void)s;
	(void)flags;

	xcb_test_fake_input(conn, XCB_BUTTON_PRESS, args->id,
	    XCB_CURRENT_TIME, XCB_WINDOW_NONE, 0, 0, 0);
	xcb_test_fake_input(conn, XCB_BUTTON_RELEASE, args->id,
	    XCB_CURRENT_TIME, XCB_WINDOW_NONE, 0, 0, 0);
}

/*
 * debug_toggle — toggle debug overlay.
 */
void
debug_toggle(struct swm_screen *s, union swm_arg *args, int flags)
{
	int		nscreens, i;

	(void)s;
	(void)args;
	(void)flags;

	if (swm_debug == 0)
		return;

	debug_enabled = !debug_enabled;
	DNPRINTF(SWM_D_MISC, "debug_enabled: %s\n", YESNO(debug_enabled));

	nscreens = get_screen_count();
	for (i = 0; i < nscreens; i++)
		update_debug(&screens[i].base);

	xcb_flush(conn);
}

/*
 * dumpwins — dump window info for debugging.
 */
void
dumpwins(struct swm_screen *s, union swm_arg *args, int flags)
{
	struct swm_workspace			*ws;
	struct swm_win				*w;
	uint32_t				state;
	xcb_get_window_attributes_cookie_t	c;
	xcb_get_window_attributes_reply_t	*wa;
	int					i;

	(void)args;
	(void)flags;

	if (swm_debug == 0)
		return;

	DPRINTF("=== Screen %d Focus Information ===\n", s->idx);
	DPRINTF("r_focus:%d focus:%#lx\n",
	    get_region_index(s->r_focus), WINID(s->focus));
	RB_FOREACH(ws, swm_workspace_tree, &s->workspaces)
		DPRINTF("ws:%2d f:%#9lx pf:%#9lx ar:%d fr:%#lx\n", ws->idx,
		   WINID(ws->focus), WINID(get_ws_focus_prev(ws)),
		   ws->always_raise, WINID(ws->focus_raise));

	DPRINTF("=== Screen %d Managed Windows ===\n", s->idx);
	TAILQ_FOREACH(w, &s->managed, manage_entry) {
		state = get_win_state(X11_WIN(w)->id);
		c = xcb_get_window_attributes(conn, X11_WIN(w)->id);
		wa = xcb_get_window_attributes_reply(conn, c, NULL);
		if (wa) {
			DPRINTF("win %#9x (f:%#x) ws:%02d map_state:%d"
			    " state:%.3s transient_for:%#x main:%#9lx"
			    " parent:%#lx\n", X11_WIN(w)->id,
			    X11_WIN(w)->frame, w->ws->idx,
			    wa->map_state, get_wm_state_label(state),
			    X11_WIN(w)->transient_for,
			    WINID(w->main), WINID(w->parent));
			free(wa);
		} else
			DPRINTF("win %#x GetWindowAttributes failed.\n",
			    X11_WIN(w)->id);
	}
	DPRINTF("=== Screen %d Window Priority (high to low) ===\n", s->idx);
	i = 0;
	TAILQ_FOREACH(w, &s->priority, priority_entry)
		DPRINTF("%2d) win %#9x (f:%#x) st:%u\n", i++,
		    X11_WIN(w)->id, X11_WIN(w)->frame,
		    X11_WIN(w)->st->layer);
	print_stacking(s);
}
