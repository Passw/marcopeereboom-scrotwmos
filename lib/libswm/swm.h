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

#ifndef _SWM_H_
#define _SWM_H_

/* The product, as every backend says it. */
#define SWM_NAME	"scrotwmos"

/*
 * libswm — platform-agnostic tiling window manager library.
 *
 * This header defines the public types and the interface between
 * libswm and platform backends.  It contains no I/O, no syscalls,
 * and no platform headers.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Forward declarations. */
struct swm_color;
struct swm_win;
struct swm_workspace;
struct swm_region;
struct swm_screen;
struct swm_ctx;

/* --- Geometry ------------------------------------------------------------ */

struct swm_geometry {
	int32_t		x;
	int32_t		y;
	uint32_t	w;
	uint32_t	h;
	uint16_t	r;	/* RandR rotation. */
};

#define X(r)		((r)->g.x)
#define Y(r)		((r)->g.y)
#define WIDTH(r)	((r)->g.w)
#define HEIGHT(r)	((r)->g.h)
#define ROTATION(rr)	((rr)->g.r)
#define MAX_X(r)	(X(r) + WIDTH(r))
#define MAX_Y(r)	(Y(r) + HEIGHT(r))

#define SWAPXY(g) do {					\
	int32_t _tmp;					\
	_tmp = (g)->x; (g)->x = (g)->y; (g)->y = _tmp;	\
	_tmp = (g)->w; (g)->w = (g)->h; (g)->h = _tmp;	\
} while (0)

/* --- Size hints ---------------------------------------------------------- */

/*
 * Platform-agnostic size hints.  Replaces xcb_size_hints_t.
 * Field names match ICCCM semantics.
 */
#define SWM_SH_US_POSITION	(1 << 0)
#define SWM_SH_US_SIZE		(1 << 1)
#define SWM_SH_P_POSITION	(1 << 2)
#define SWM_SH_P_SIZE		(1 << 3)
#define SWM_SH_P_MIN_SIZE	(1 << 4)
#define SWM_SH_P_MAX_SIZE	(1 << 5)
#define SWM_SH_P_RESIZE_INC	(1 << 6)
#define SWM_SH_P_ASPECT		(1 << 7)
#define SWM_SH_BASE_SIZE	(1 << 8)
#define SWM_SH_P_WIN_GRAVITY	(1 << 9)

struct swm_size_hints {
	uint32_t	flags;
	int32_t		x, y;
	int32_t		width, height;
	int32_t		min_width, min_height;
	int32_t		max_width, max_height;
	int32_t		width_inc, height_inc;
	int32_t		min_aspect_num, min_aspect_den;
	int32_t		max_aspect_num, max_aspect_den;
	int32_t		base_width, base_height;
	uint32_t	win_gravity;
};

#define SH_POS(w)	((w)->sh.flags & SWM_SH_P_POSITION)
#define SH_UPOS(w)	((w)->sh.flags & SWM_SH_US_POSITION)
#define SH_MIN(w)	((w)->sh.flags & SWM_SH_P_MIN_SIZE)
#define SH_MIN_W(w)	((w)->sh.min_width)
#define SH_MIN_H(w)	((w)->sh.min_height)
#define SH_MAX(w)	((w)->sh.flags & SWM_SH_P_MAX_SIZE)
#define SH_MAX_W(w)	((w)->sh.max_width)
#define SH_MAX_H(w)	((w)->sh.max_height)
#define SH_INC(w)	((w)->sh.flags & SWM_SH_P_RESIZE_INC)
#define SH_INC_W(w)	((w)->sh.width_inc)
#define SH_INC_H(w)	((w)->sh.height_inc)
#define SH_GRAVITY(w)	((w)->sh.flags & SWM_SH_P_WIN_GRAVITY)

/* --- Win gravity --------------------------------------------------------- */

/*
 * Same numeric values as XCB_GRAVITY_* so the X11 backend
 * can assign directly without translation.
 */
#define SWM_GRAVITY_FORGET	0
#define SWM_GRAVITY_NORTH_WEST	1
#define SWM_GRAVITY_NORTH	2
#define SWM_GRAVITY_NORTH_EAST	3
#define SWM_GRAVITY_WEST	4
#define SWM_GRAVITY_CENTER	5
#define SWM_GRAVITY_EAST	6
#define SWM_GRAVITY_SOUTH_WEST	7
#define SWM_GRAVITY_SOUTH	8
#define SWM_GRAVITY_SOUTH_EAST	9
#define SWM_GRAVITY_STATIC	10

/* --- Window state flags (replaces EWMH_F_*) ------------------------------ */

#define SWM_F_MAXIMIZED_VERT	(1 << 0)
#define SWM_F_MAXIMIZED_HORZ	(1 << 1)
#define SWM_F_SKIP_TASKBAR	(1 << 2)
#define SWM_F_SKIP_PAGER	(1 << 3)
#define SWM_F_HIDDEN		(1 << 4)
#define SWM_F_FULLSCREEN	(1 << 5)
#define SWM_F_ABOVE		(1 << 6)
#define SWM_F_BELOW		(1 << 7)
#define SWM_F_DEMANDS_ATTENTION	(1 << 8)
#define SWM_F_FOCUSED		(1 << 9)
#define SWM_F_MANUAL		(1 << 10)

#define SWM_F_MAXIMIZED		(SWM_F_MAXIMIZED_VERT | SWM_F_MAXIMIZED_HORZ)
#define SWM_F_UNTILED		(SWM_F_ABOVE | SWM_F_FULLSCREEN | SWM_F_MAXIMIZED)

/* Window state test macros. */
#define MAXIMIZED_VERT(w)	((w)->ewmh_flags & SWM_F_MAXIMIZED_VERT)
#define MAXIMIZED_HORZ(w)	((w)->ewmh_flags & SWM_F_MAXIMIZED_HORZ)
#define SKIP_TASKBAR(w)		((w)->ewmh_flags & SWM_F_SKIP_TASKBAR)
#define SKIP_PAGER(w)		((w)->ewmh_flags & SWM_F_SKIP_PAGER)
#define HIDDEN(w)		((w)->ewmh_flags & SWM_F_HIDDEN)
#define FULLSCREEN(w)		((w)->ewmh_flags & SWM_F_FULLSCREEN)
#define ABOVE(w)		((w)->ewmh_flags & SWM_F_ABOVE)
#define BELOW(w)		((w)->ewmh_flags & SWM_F_BELOW)
#define DEMANDS_ATTENTION(w)	((w)->ewmh_flags & SWM_F_DEMANDS_ATTENTION)
#define FOCUSED(w)		((w)->ewmh_flags & SWM_F_FOCUSED)
#define MANUAL(w)		((w)->ewmh_flags & SWM_F_MANUAL)
#define MAXIMIZED(w)		((w)->ewmh_flags & SWM_F_MAXIMIZED)

/* --- Window type flags (replaces EWMH_WINDOW_TYPE_*) --------------------- */

#define SWM_WT_DESKTOP		(1 << 0)
#define SWM_WT_DOCK		(1 << 1)
#define SWM_WT_TOOLBAR		(1 << 2)
#define SWM_WT_MENU		(1 << 3)
#define SWM_WT_UTILITY		(1 << 4)
#define SWM_WT_SPLASH		(1 << 5)
#define SWM_WT_DIALOG		(1 << 6)
#define SWM_WT_DROPDOWN_MENU	(1 << 7)
#define SWM_WT_POPUP_MENU	(1 << 8)
#define SWM_WT_TOOLTIP		(1 << 9)
#define SWM_WT_NOTIFICATION	(1 << 10)
#define SWM_WT_COMBO		(1 << 11)
#define SWM_WT_DND		(1 << 12)
#define SWM_WT_NORMAL		(1 << 13)

/* Window type test macros. */
#define WINDESKTOP(w)		((w)->type & SWM_WT_DESKTOP)
#define WINDOCK(w)		((w)->type & SWM_WT_DOCK)
#define WINTOOLBAR(w)		((w)->type & SWM_WT_TOOLBAR)
#define WINUTILITY(w)		((w)->type & SWM_WT_UTILITY)
#define WINSPLASH(w)		((w)->type & SWM_WT_SPLASH)
#define WINDIALOG(w)		((w)->type & SWM_WT_DIALOG)
#define WINNOTIFY(w)		((w)->type & SWM_WT_NOTIFICATION)

/* --- Quirk flags --------------------------------------------------------- */

#define SWM_Q_FLOAT		(1 << 0)
#define SWM_Q_TRANSSZ		(1 << 1)
#define SWM_Q_ANYWHERE		(1 << 2)
#define SWM_Q_XTERM_FONTADJ	(1 << 3)
#define SWM_Q_FULLSCREEN	(1 << 4)
#define SWM_Q_FOCUSPREV		(1 << 5)
#define SWM_Q_NOFOCUSONMAP	(1 << 6)
#define SWM_Q_FOCUSONMAP_SINGLE	(1 << 7)
#define SWM_Q_OBEYAPPFOCUSREQ	(1 << 8)
#define SWM_Q_IGNOREPID		(1 << 9)
#define SWM_Q_IGNORESPAWNWS	(1 << 10)
#define SWM_Q_NOFOCUSCYCLE	(1 << 11)
#define SWM_Q_MINIMALBORDER	(1 << 12)
#define SWM_Q_MAXIMIZE		(1 << 13)
#define SWM_Q_BELOW		(1 << 14)
#define SWM_Q_ICONIFY		(1 << 15)
#define SWM_Q_IGNOREURGENT	(1 << 16)
#define SWM_Q_NOFOCUSPOINTER	(1 << 17)
#define SWM_Q_NOTILE		(1 << 18)

/* --- Layer enum ---------------------------------------------------------- */

enum swm_layer {
	SWM_LAYER_REGION,
	SWM_LAYER_DESKTOP,
	SWM_LAYER_BELOW,
	SWM_LAYER_TILED,
	SWM_LAYER_DOCK,
	SWM_LAYER_BAR,
	SWM_LAYER_ABOVE,
	SWM_LAYER_MAXIMIZED,
	SWM_LAYER_FULLSCREEN,
	SWM_LAYER_RAISED,
	SWM_LAYER_INVALID
};

/* --- Focus / stacking constants ------------------------------------------ */

#define SWM_FOCUS_TYPE_STARTUP		(1 << 0)
#define SWM_FOCUS_TYPE_BORDER		(1 << 1)
#define SWM_FOCUS_TYPE_LAYOUT		(1 << 2)
#define SWM_FOCUS_TYPE_MAP		(1 << 3)
#define SWM_FOCUS_TYPE_UNMAP		(1 << 4)
#define SWM_FOCUS_TYPE_ICONIFY		(1 << 5)
#define SWM_FOCUS_TYPE_UNICONIFY	(1 << 6)
#define SWM_FOCUS_TYPE_CONFIGURE	(1 << 7)
#define SWM_FOCUS_TYPE_MOVE		(1 << 8)
#define SWM_FOCUS_TYPE_WORKSPACE	(1 << 9)
#define SWM_FOCUS_TYPE_ALL		((1 << 10) - 1)

#define SWM_FOCUS_MODE_DEFAULT	(SWM_FOCUS_TYPE_BORDER)
#define SWM_FOCUS_MODE_FOLLOW	(SWM_FOCUS_TYPE_ALL)
#define SWM_FOCUS_MODE_MANUAL	(0)

#define SWM_STACK_TOP		(0)
#define SWM_STACK_BOTTOM	(1)
#define SWM_STACK_ABOVE		(2)
#define SWM_STACK_BELOW		(3)
#define SWM_STACK_PRIOR		(4)

enum swm_unfocus {
	SWM_UNFOCUS_NONE,
	SWM_UNFOCUS_RESTORE,
	SWM_UNFOCUS_ICONIFY,
	SWM_UNFOCUS_FLOAT,
	SWM_UNFOCUS_BELOW,
	SWM_UNFOCUS_QUICK_BELOW
};

/* --- Count flags --------------------------------------------------------- */

#define SWM_COUNT_TILED		(1 << 0)
#define SWM_COUNT_FLOATING	(1 << 1)
#define SWM_COUNT_ICONIC	(1 << 2)
#define SWM_COUNT_DESKTOP	(1 << 3)
#define SWM_COUNT_NORMAL	(SWM_COUNT_TILED | SWM_COUNT_FLOATING |	\
    SWM_COUNT_DESKTOP)
#define SWM_COUNT_ALL		(SWM_COUNT_NORMAL | SWM_COUNT_ICONIC)

/* --- Constrain window flags ---------------------------------------------- */

#define SWM_CW_RESIZABLE	(0x01)
#define SWM_CW_SOFTBOUNDARY	(0x02)
#define SWM_CW_HARDBOUNDARY	(0x04)
#define SWM_CW_RIGHT		(0x10)
#define SWM_CW_LEFT		(0x20)
#define SWM_CW_BOTTOM		(0x40)
#define SWM_CW_TOP		(0x80)
#define SWM_CW_ALLSIDES	(0xf0)

/* --- Workspace indicator flags ------------------------------------------- */

#define SWM_WSI_LISTCURRENT	(0x001)
#define SWM_WSI_LISTACTIVE	(0x002)
#define SWM_WSI_LISTEMPTY	(0x004)
#define SWM_WSI_LISTNAMED	(0x008)
#define SWM_WSI_LISTURGENT	(0x010)
#define SWM_WSI_LISTALL		(0x0ff)
#define SWM_WSI_HIDECURRENT	(0x100)
#define SWM_WSI_MARKCURRENT	(0x200)
#define SWM_WSI_MARKURGENT	(0x400)
#define SWM_WSI_MARKACTIVE	(0x800)
#define SWM_WSI_MARKEMPTY	(0x1000)
#define SWM_WSI_PRINTNAMES	(0x2000)
#define SWM_WSI_NOINDEXES	(0x4000)
#define SWM_WSI_DEFAULT		(SWM_WSI_LISTCURRENT | SWM_WSI_LISTACTIVE | \
    SWM_WSI_MARKCURRENT | SWM_WSI_PRINTNAMES)

/* --- Layout flags -------------------------------------------------------- */

#define SWM_L_FOCUSPREV		(1 << 0)
#define SWM_L_MAPONFOCUS	(1 << 1)
#define SWM_L_NOTILE		(1 << 2)

/* --- Layout identifiers -------------------------------------------------- */

enum {
	SWM_V_STACK,
	SWM_H_STACK,
	SWM_MAX_STACK,
	SWM_FLOATING_STACK,
	SWM_STACK_COUNT
};

/* --- Action argument IDs ------------------------------------------------- */

#define SWM_ARG_ID_FOCUSNEXT		(0)
#define SWM_ARG_ID_FOCUSPREV		(1)
#define SWM_ARG_ID_FOCUSMAIN		(2)
#define SWM_ARG_ID_FOCUSURGENT		(3)
#define SWM_ARG_ID_FOCUSPRIOR		(4)
#define SWM_ARG_ID_FOCUSFREE		(5)
#define SWM_ARG_ID_SWAPNEXT		(10)
#define SWM_ARG_ID_SWAPPREV		(11)
#define SWM_ARG_ID_SWAPMAIN		(12)
#define SWM_ARG_ID_MASTERSHRINK		(20)
#define SWM_ARG_ID_MASTERGROW		(21)
#define SWM_ARG_ID_MASTERADD		(22)
#define SWM_ARG_ID_MASTERDEL		(23)
#define SWM_ARG_ID_FLIPLAYOUT		(24)
#define SWM_ARG_ID_CENTERLAYOUT		(25)
#define SWM_ARG_ID_STACKRESET		(30)
#define SWM_ARG_ID_STACKINIT		(31)
#define SWM_ARG_ID_STACKBALANCE		(32)
#define SWM_ARG_ID_CYCLEWS_UP		(40)
#define SWM_ARG_ID_CYCLEWS_DOWN		(41)
#define SWM_ARG_ID_CYCLERG_UP		(42)
#define SWM_ARG_ID_CYCLERG_DOWN		(43)
#define SWM_ARG_ID_CYCLEWS_UP_ALL	(44)
#define SWM_ARG_ID_CYCLEWS_DOWN_ALL	(45)
#define SWM_ARG_ID_CYCLEWS_MOVE_UP	(46)
#define SWM_ARG_ID_CYCLEWS_MOVE_DOWN	(47)
#define SWM_ARG_ID_STACKINC		(50)
#define SWM_ARG_ID_STACKDEC		(51)
#define SWM_ARG_ID_CYCLE_LAYOUT		(60)
#define SWM_ARG_ID_LAYOUT_VERTICAL	(61)
#define SWM_ARG_ID_LAYOUT_HORIZONTAL	(62)
#define SWM_ARG_ID_LAYOUT_MAX		(63)
#define SWM_ARG_ID_PRIOR_LAYOUT		(64)
#define SWM_ARG_ID_LAYOUT_FLOATING	(65)
#define SWM_ARG_ID_DONTCENTER		(70)
#define SWM_ARG_ID_CENTER		(71)
#define SWM_ARG_ID_KILLWINDOW		(80)
#define SWM_ARG_ID_DELETEWINDOW		(81)
#define SWM_ARG_ID_WIDTHGROW		(90)
#define SWM_ARG_ID_WIDTHSHRINK		(91)
#define SWM_ARG_ID_HEIGHTGROW		(92)
#define SWM_ARG_ID_HEIGHTSHRINK		(93)
#define SWM_ARG_ID_MOVEUP		(100)
#define SWM_ARG_ID_MOVEDOWN		(101)
#define SWM_ARG_ID_MOVELEFT		(102)
#define SWM_ARG_ID_MOVERIGHT		(103)
#define SWM_ARG_ID_BAR_TOGGLE		(110)
#define SWM_ARG_ID_BAR_TOGGLE_WS	(111)
#define SWM_ARG_ID_CYCLERG_MOVE_UP	(112)
#define SWM_ARG_ID_CYCLERG_MOVE_DOWN	(113)
#define SWM_ARG_ID_WS_EMPTY		(120)
#define SWM_ARG_ID_WS_EMPTY_MOVE	(121)
#define SWM_ARG_ID_RESTARTOFDAY		(130)

/* --- Action IDs ---------------------------------------------------------- */

enum swm_actionid {
	FN_FOCUS_FREE,
	FN_FREE_TOGGLE,
	FN_BAR_TOGGLE,
	FN_BAR_TOGGLE_WS,
	FN_BUTTON2,
	FN_CENTER_LAYOUT,
	FN_CYCLE_LAYOUT,
	FN_FLIP_LAYOUT,
	FN_FLOAT_TOGGLE,
	FN_BELOW_TOGGLE,
	FN_FOCUS,
	FN_FOCUS_MAIN,
	FN_FOCUS_NEXT,
	FN_FOCUS_PREV,
	FN_FOCUS_PRIOR,
	FN_FOCUS_URGENT,
	FN_FULLSCREEN_TOGGLE,
	FN_MAXIMIZE_TOGGLE,
	FN_HEIGHT_GROW,
	FN_HEIGHT_SHRINK,
	FN_ICONIFY,
	FN_LAYOUT_VERTICAL,
	FN_LAYOUT_HORIZONTAL,
	FN_LAYOUT_MAX,
	FN_LAYOUT_FLOATING,
	FN_MASTER_SHRINK,
	FN_MASTER_GROW,
	FN_MASTER_ADD,
	FN_MASTER_DEL,
	FN_MOVE,
	FN_MOVE_DOWN,
	FN_MOVE_LEFT,
	FN_MOVE_RIGHT,
	FN_MOVE_UP,
	FN_MVRG_N,
	KF_MVRG_NEXT,
	KF_MVRG_PREV,
	FN_MVWS_N,
	FN_NAME_WORKSPACE,
	FN_PANEL_N,
	FN_POWEROFF,
	FN_PRIOR_LAYOUT,
	FN_QUIT,
	FN_RAISE,
	FN_RAISE_TOGGLE,
	FN_RELOAD,
	FN_RESIZE,
	FN_RESIZE_CENTERED,
	FN_RESTART,
	FN_RESTART_OF_DAY,
	FN_RG_N,
	FN_RG_MOVE_NEXT,
	FN_RG_MOVE_PREV,
	FN_RG_NEXT,
	FN_RG_PREV,
	FN_SCREEN_NEXT,
	FN_SCREEN_PREV,
	FN_SEARCH_WIN,
	FN_SEARCH_WORKSPACE,
	FN_SPAWN_CUSTOM,
	FN_STACK_BALANCE,
	FN_STACK_INC,
	FN_STACK_DEC,
	FN_STACK_RESET,
	FN_SWAP_MAIN,
	FN_SWAP_NEXT,
	FN_SWAP_PREV,
	FN_UNICONIFY,
	FN_UNICONIFY_QUICK,
	FN_VERSION,
	FN_WIDTH_GROW,
	FN_WIDTH_SHRINK,
	FN_WIND_DEL,
	FN_WIND_KILL,
	FN_WS_N,
	FN_WS_EMPTY,
	FN_WS_EMPTY_MOVE,
	FN_WS_NEXT,
	FN_WS_NEXT_ALL,
	FN_WS_NEXT_MOVE,
	FN_WS_PREV,
	FN_WS_PREV_ALL,
	FN_WS_PREV_MOVE,
	FN_WS_PRIOR,
	FN_DEBUG_TOGGLE,
	FN_DUMPWINS,
	/* ALWAYS last: */
	FN_INVALID
};

#define FN_F_NOREPLAY		(0x1)

/* --- Modifier masks ------------------------------------------------------ */

/*
 * Same numeric values as XCB_MOD_MASK_* so the X11 backend can
 * assign directly without translation.
 */
#define SWM_MOD_SHIFT		(1)
#define SWM_MOD_LOCK		(2)
#define SWM_MOD_CONTROL		(4)
#define SWM_MOD_1		(8)	/* Alt / Meta */
#define SWM_MOD_2		(16)
#define SWM_MOD_3		(32)
#define SWM_MOD_4		(64)	/* Super */
#define SWM_MOD_5		(128)
#define SWM_MOD_ANY		(32768)

#define SWM_MOD_DEFAULT		SWM_MOD_1

/* --- Button indices ------------------------------------------------------ */

/*
 * Same numeric values as XCB_BUTTON_INDEX_*.
 */
#define SWM_BUTTON_ANY		(0)
#define SWM_BUTTON_1		(1)
#define SWM_BUTTON_2		(2)
#define SWM_BUTTON_3		(3)
#define SWM_BUTTON_4		(4)
#define SWM_BUTTON_5		(5)

/* --- Keysym values ------------------------------------------------------- */

/*
 * Standard keysym values used in default bindings.  Same numeric values
 * as X11/keysymdef.h and xkbcommon-keysyms.h — these are a universal
 * standard across X11 and Wayland.
 */
#define SWM_NO_SYMBOL		(0)

/* TTY function keys */
#define SWM_XK_Tab		0xff09
#define SWM_XK_Return		0xff0d
#define SWM_XK_Delete		0xffff

/* Cursor motion */
#define SWM_XK_Left		0xff51
#define SWM_XK_Up		0xff52
#define SWM_XK_Right		0xff53
#define SWM_XK_Down		0xff54

/* Keypad */
#define SWM_XK_KP_Home		0xff95
#define SWM_XK_KP_Left		0xff96
#define SWM_XK_KP_Up		0xff97
#define SWM_XK_KP_Right	0xff98
#define SWM_XK_KP_Down		0xff99
#define SWM_XK_KP_Prior	0xff9a
#define SWM_XK_KP_Next		0xff9b
#define SWM_XK_KP_End		0xff9c
#define SWM_XK_KP_Begin	0xff9d

/* Function keys */
#define SWM_XK_F1		0xffbe
#define SWM_XK_F2		0xffbf
#define SWM_XK_F3		0xffc0
#define SWM_XK_F4		0xffc1
#define SWM_XK_F5		0xffc2
#define SWM_XK_F6		0xffc3
#define SWM_XK_F7		0xffc4
#define SWM_XK_F8		0xffc5
#define SWM_XK_F9		0xffc6
#define SWM_XK_F10		0xffc7
#define SWM_XK_F11		0xffc8
#define SWM_XK_F12		0xffc9

/* Latin-1 */
#define SWM_XK_space		0x0020
#define SWM_XK_comma		0x002c
#define SWM_XK_minus		0x002d
#define SWM_XK_period		0x002e
#define SWM_XK_slash		0x002f
#define SWM_XK_0		0x0030
#define SWM_XK_1		0x0031
#define SWM_XK_2		0x0032
#define SWM_XK_3		0x0033
#define SWM_XK_4		0x0034
#define SWM_XK_5		0x0035
#define SWM_XK_6		0x0036
#define SWM_XK_7		0x0037
#define SWM_XK_8		0x0038
#define SWM_XK_9		0x0039
#define SWM_XK_equal		0x003d
#define SWM_XK_bracketleft	0x005b
#define SWM_XK_backslash	0x005c
#define SWM_XK_bracketright	0x005d
#define SWM_XK_grave		0x0060
#define SWM_XK_a		0x0061
#define SWM_XK_b		0x0062
#define SWM_XK_d		0x0064
#define SWM_XK_e		0x0065
#define SWM_XK_f		0x0066
#define SWM_XK_h		0x0068
#define SWM_XK_i		0x0069
#define SWM_XK_j		0x006a
#define SWM_XK_k		0x006b
#define SWM_XK_l		0x006c
#define SWM_XK_m		0x006d
#define SWM_XK_p		0x0070
#define SWM_XK_q		0x0071
#define SWM_XK_r		0x0072
#define SWM_XK_s		0x0073
#define SWM_XK_t		0x0074
#define SWM_XK_u		0x0075
#define SWM_XK_v		0x0076
#define SWM_XK_w		0x0077
#define SWM_XK_x		0x0078

/* --- Assignment operation types ------------------------------------------ */

#define SWM_ASOP_BASIC		(1 << 0)
#define SWM_ASOP_ADD		(1 << 1)
#define SWM_ASOP_SUBTRACT	(1 << 2)

/* --- Rotation ------------------------------------------------------------ */

/*
 * Same numeric values as XCB_RANDR_ROTATION_* so the X11 backend
 * can assign directly.
 */
#define SWM_ROTATION_0		(1)
#define SWM_ROTATION_90		(2)
#define SWM_ROTATION_180	(4)
#define SWM_ROTATION_270	(8)
#define SWM_ROTATION_DEFAULT	(SWM_ROTATION_0)
#define SWM_ROTATION_VERT	(SWM_ROTATION_0 | SWM_ROTATION_180)

/* --- Uniconify order ----------------------------------------------------- */

enum {
	SWM_ORDER_WORKSPACE,
	SWM_ORDER_EARLIEST,
	SWM_ORDER_LATEST,
};

/* --- Misc constants ------------------------------------------------------ */

#define SWM_BAR_MAX		(1024)
#define SWM_BAR_JUSTIFY_LEFT	(0)
#define SWM_BAR_JUSTIFY_CENTER	(1)
#define SWM_BAR_JUSTIFY_RIGHT	(2)

#define SWM_WS_MAX		(100)	/* hard limit */

#define SWM_MOVE_STEPS		(50)
#define SWM_RESIZE_STEPS	(50)

#define SWM_MAX_FONT_STEPS	(3)

#define SWM_WIN_UNFOCUS		(1 << 0)
#define SWM_WIN_NOUNMAP		(1 << 1)

#define SWM_V_SLICE		(32)
#define SWM_H_SLICE		(32)
#define SWM_FANCY_MAXLEN	(8)

#define LENGTH(x)		(int)(sizeof (x) / sizeof (x)[0])
#define YESNO(x)		((x) ? "yes" : "no")

/* --- Backend ops (grows as extraction reveals needs) --------------------- */

/*
 * What libswm asks of the backend as it changes state; a NULL op is one
 * the backend has no need of.
 */
struct swm_backend_ops {
	/* A window's stacking layer may have changed (swm-x11 caches it). */
	void	(*update_win_layer)(struct swm_win *);
	/*
	 * workspace_limit or a workspace's name changed: swm-x11 publishes
	 * the count and the names (EWMH), which spectrwm's handlers for
	 * the two keys publish.
	 */
	void	(*update_workspaces)(struct swm_screen *);
	/*
	 * A color name, from the backend's own database (swm-x11: the
	 * server's); without the op libswm's table answers.  Nonzero when
	 * the name is unknown.
	 */
	int	(*color_lookup)(struct swm_screen *, const char *,
		    struct swm_color *);
	/* The screen's pixel for a color; nonzero when it has none. */
	int	(*color_pixel)(struct swm_screen *, struct swm_color *);
	/*
	 * A color slot as the backend's menu program takes it on its
	 * command line (swm-wl: RRGGBB for wmenu), malloc'd; without the
	 * op, rgb:rrrr/gggg/bbbb.  And the bar's font the same way; without
	 * the op, bar_fonts as configured.
	 */
	char	*(*spawn_color)(struct swm_screen *, int);
	char	*(*spawn_font)(void);
};

/* --- Public API ---------------------------------------------------------- */

struct swm_ctx	*swm_init(struct swm_backend_ops *ops, void *backend_ctx,
		    const char *config_path);
void		 swm_shutdown(struct swm_ctx *ctx);
int		 swm_reload_config(struct swm_ctx *ctx, const char *config_path);

/* --- The keys the root monitor reads before the fork -------------------- */

struct stat;

/* dom0_net, the appliance dom0's network. */
#define DOM0_NET_NONE	0	/* no address, no DHCP */
#define DOM0_NET_DHCP	1	/* the monitor takes the lease */

/* A dom0_net value: DOM0_NET_NONE, DOM0_NET_DHCP, or -1. */
int		 dom0_net_parse(const char *value);

/*
 * One key from the config file at path, before the full parse, for the
 * root monitor, read by the full parse's own lexer (conf_lex): its value
 * into val (len bytes), matched without case, the last assignment
 * winning.  1 when the key is there, with the file read in *st unless st
 * is NULL; 0 when not, or the file cannot be read; -1, said and val
 * empty, when the file does not lex, or the key's line has a selector,
 * an operator other than '=', or a value too long for val -- the full
 * parse refuses those too.  Other keys are not judged here: a config the
 * full parse alone refuses makes the compositor exit PRIVSEP_EXIT_CONFIG.
 */
int		 conf_early(const char *path, const char *key, char *val,
		    size_t len, struct stat *st);

/* Every '=' line early to each(key, selector, value): 0, or -1 (unread). */
int		 conf_early_each(const char *path, int (*each)(const char *,
		    const char *, const char *, void *), void *arg);

/* A boolean key, early: on only when it is there and conf_atoi's 1. */
int		 conf_early_bool(const char *path, const char *key);

/*
 * PID 1's decision on the dom0's network, from the config at path:
 * fatal, when the removed key dhcp is there at all, dom0_net is not none
 * or dhcp, or either cannot be read -- the full parse refuses that
 * config, so PID 1 says why and powers off before the fork; else dhcp,
 * when the monitor takes the lease.
 */
struct dom0_net_early {
	const char	*fatal;		/* why; NULL: none */
	int		 dhcp;
};
void		 dom0_net_early(const char *path, struct dom0_net_early *d);

#endif /* _SWM_H_ */
