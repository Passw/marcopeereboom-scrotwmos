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

#ifndef _X11_H_
#define _X11_H_

/*
 * X11/XCB backend for libswm.
 *
 * This header defines the platform-specific types that extend the
 * libswm abstractions.  The key pattern: x11_win embeds struct swm_win
 * as its first member, so (struct swm_win *) and (struct x11_win *)
 * are interchangeable via C guaranteed initial-member layout.
 */

#include "swm_internal.h"

#include <signal.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xlib-xcb.h>
#include <X11/Xutil.h>
#ifdef HAVE_XFT
#include <X11/Xft/Xft.h>
#else
typedef struct _XftFont XftFont;
typedef struct { unsigned long pixel; } XftColor;
#endif
#include <xcb/xcb.h>
#include <xcb/randr.h>

/*
 * xcb-util headers — these require the xcb-util-* devel packages.
 * The backend stubs compile without them; the full extraction needs
 * them installed.
 */
#ifdef HAVE_XCB_UTIL
#include <xcb/xcb_atom.h>
#include <xcb/xcb_aux.h>
#include <xcb/xcb_event.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcb_keysyms.h>
#ifdef XCB_XINPUT
#include <xcb/xinput.h>
#endif
#else
/* Stub types for compilation without xcb-util-* devel packages. */
typedef uint32_t	xcb_keysym_t;
typedef struct { int _dummy; } xcb_key_symbols_t;
typedef struct { uint32_t flags; } xcb_size_hints_t;
typedef struct { char *class_name; char *instance_name; } xcb_icccm_get_wm_class_reply_t;
typedef struct { uint32_t flags; } xcb_icccm_wm_hints_t;
/* Stubs for xcb_aux. */
static inline void xcb_aux_sync(xcb_connection_t *c) { xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL); }
static inline int xcb_refresh_keyboard_mapping(void *s, void *e) { (void)s; (void)e; return 0; }
#endif

/* --- Stacking ------------------------------------------------------------ */

enum stackable_type {
	STACKABLE_WIN,
	STACKABLE_BAR,
	STACKABLE_REGION,
	STACKABLE_INVALID
};

struct swm_stackable {
	SLIST_ENTRY(swm_stackable)	entry;
	enum stackable_type		type;
	union {
		struct swm_win		*win;
		struct x11_bar		*bar;
		struct swm_region	*region;
	};
	enum swm_layer			layer;
	struct swm_screen		*s;
};
SLIST_HEAD(swm_stack_list, swm_stackable);

/* --- Bar ----------------------------------------------------------------- */

struct x11_bar {
	struct swm_stackable	*st;
	xcb_window_t		id;
	struct swm_geometry	g;
	struct swm_region	*r;
	bool			disabled;
	xcb_pixmap_t		buffer;
};

/* --- Strut --------------------------------------------------------------- */

struct swm_strut {
	SLIST_ENTRY(swm_strut)	entry;
	struct swm_win		*win;
	/* _NET_WM_STRUT_PARTIAL: CARDINAL[12]/32 */
	uint32_t		left;
	uint32_t		right;
	uint32_t		top;
	uint32_t		bottom;
	uint32_t		left_start_y;
	uint32_t		left_end_y;
	uint32_t		right_start_y;
	uint32_t		right_end_y;
	uint32_t		top_start_x;
	uint32_t		top_end_x;
	uint32_t		bottom_start_x;
	uint32_t		bottom_end_x;
};
SLIST_HEAD(swm_strut_list, swm_strut);

/* --- Color --------------------------------------------------------------- */

/* SWM_S_COLOR_* enum is in swm_internal.h (shared with libswm config). */

struct swm_color {
	uint16_t	r;
	uint16_t	g;
	uint16_t	b;
	uint16_t	a;
	uint16_t	r_orig;
	uint16_t	g_orig;
	uint16_t	b_orig;
	uint32_t	pixel;
	XftColor	xft_color;
	bool		manual;
};

/* --- Extended X11 screen ------------------------------------------------- */

/*
 * x11_screen extends swm_screen with XCB-specific fields.
 * swm_screen is embedded as the first member ("base"), so
 * (struct swm_screen *) and (struct x11_screen *) are
 * interchangeable via X11_SCREEN() / &xs->base.
 */
#define SWM_RATE_DEFAULT	(60)

struct x11_screen {
	/* libswm base screen (idx, regions, workspaces, focus, etc.) */
	struct swm_screen	base;

	/* X11-specific */
	xcb_window_t		root;
	xcb_window_t		active_window;
	xcb_window_t		swmwin;

	struct swm_stack_list	stack;
	struct swm_strut_list	struts;

	struct {
		struct swm_color	**colors;
		int			count;
	} c[SWM_S_COLOR_MAX];

	uint8_t			depth;
	xcb_timestamp_t		rate;
	xcb_visualid_t		visual;
	Visual			*xvisual;
	xcb_colormap_t		colormap;
	xcb_gcontext_t		gc;
	XftFont			**bar_xftfonts;
};

/* --- Extended X11 region --------------------------------------------------
 *
 * x11_region embeds swm_region as its first member, same pattern as
 * x11_screen/x11_win.  struct swm_region (libswm) only carries fields
 * that are meaningful across backends (geometry, workspace links,
 * has_bar flag); the invisible input-only window used to detect
 * pointer events on empty regions and the stacking-order entry are
 * XCB-specific and live here instead.
 *
 * Regions are allocated as struct x11_region by setup_screens() (root
 * region) and new_region() (both in x11_randr.c).  Everywhere else keeps
 * passing around struct swm_region * (TAILQ_ENTRY(swm_region) etc. operate
 * on the base struct); code reaches for the XCB extras via X11_REGION().
 */
struct x11_region {
	struct swm_region	base;		/* MUST be first */

	xcb_window_t		id;		/* invisible input-only window */
	struct swm_stackable	*st;		/* stacking-order entry */
	struct x11_bar		*bar;		/* status bar (NULL if none) */
};

/* --- Extended X11 window ------------------------------------------------- */

/*
 * x11_win embeds swm_win as its first member.
 * Cast from (struct swm_win *) to (struct x11_win *) is safe per
 * C standard guaranteed layout for initial members.
 */
struct x11_win {
	struct swm_win		w;		/* MUST be first */

	/* XCB window handles */
	xcb_window_t		id;		/* client window */
	xcb_window_t		frame;		/* reparent frame */
	xcb_window_t		transient_for;	/* WM_TRANSIENT_FOR */
	xcb_visualid_t		visual;
	xcb_window_t		debug;		/* debug overlay */

	/* XCB property caches */
	xcb_size_hints_t	xcb_sh;		/* raw XCB size hints */
	xcb_icccm_get_wm_class_reply_t	ch;	/* WM_CLASS */
	xcb_icccm_wm_hints_t	hints;		/* WM_HINTS */

	/* Stacking */
	struct swm_stackable	*st;
	struct swm_strut	*strut;
};

/* --- EWMH ---------------------------------------------------------------- */

enum {
	_NET_ACTIVE_WINDOW,
	_NET_CLIENT_LIST,
	_NET_CLIENT_LIST_STACKING,
	_NET_CLOSE_WINDOW,
	_NET_CURRENT_DESKTOP,
	_NET_DESKTOP_GEOMETRY,
	_NET_DESKTOP_NAMES,
	_NET_DESKTOP_VIEWPORT,
	_NET_MOVERESIZE_WINDOW,
	_NET_NUMBER_OF_DESKTOPS,
	_NET_REQUEST_FRAME_EXTENTS,
	_NET_RESTACK_WINDOW,
	_NET_WM_ACTION_MOVE,
	_NET_WM_ACTION_RESIZE,
	_NET_WM_ACTION_MINIMIZE,
	_NET_WM_ACTION_MAXIMIZE_HORZ,
	_NET_WM_ACTION_MAXIMIZE_VERT,
	_NET_WM_ACTION_FULLSCREEN,
	_NET_WM_ACTION_CHANGE_DESKTOP,
	_NET_WM_ACTION_CLOSE,
	_NET_WM_ACTION_ABOVE,
	_NET_WM_ACTION_BELOW,
	_NET_WM_ALLOWED_ACTIONS,
	_NET_WM_DESKTOP,
	_NET_WM_FULL_PLACEMENT,
	_NET_WM_MOVERESIZE,
	_NET_WM_NAME,
	_NET_WM_STATE,
	_NET_WM_STATE_MAXIMIZED_VERT,
	_NET_WM_STATE_MAXIMIZED_HORZ,
	_NET_WM_STATE_SKIP_TASKBAR,
	_NET_WM_STATE_SKIP_PAGER,
	_NET_WM_STATE_HIDDEN,
	_NET_WM_STATE_FULLSCREEN,
	_NET_WM_STATE_ABOVE,
	_NET_WM_STATE_BELOW,
	_NET_WM_STATE_DEMANDS_ATTENTION,
	_NET_WM_STATE_FOCUSED,
	_NET_WM_STRUT,
	_NET_WM_STRUT_PARTIAL,
	_NET_WM_WINDOW_TYPE,
	_NET_WM_WINDOW_TYPE_DESKTOP,
	_NET_WM_WINDOW_TYPE_DOCK,
	_NET_WM_WINDOW_TYPE_TOOLBAR,
	_NET_WM_WINDOW_TYPE_MENU,
	_NET_WM_WINDOW_TYPE_UTILITY,
	_NET_WM_WINDOW_TYPE_SPLASH,
	_NET_WM_WINDOW_TYPE_DIALOG,
	_NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
	_NET_WM_WINDOW_TYPE_POPUP_MENU,
	_NET_WM_WINDOW_TYPE_TOOLTIP,
	_NET_WM_WINDOW_TYPE_NOTIFICATION,
	_NET_WM_WINDOW_TYPE_COMBO,
	_NET_WM_WINDOW_TYPE_DND,
	_NET_WM_WINDOW_TYPE_NORMAL,
	_NET_WORKAREA,
	_SWM_WM_STATE_MANUAL,
	SWM_EWMH_HINT_MAX
};

struct ewmh_hint {
	char		*name;
	xcb_atom_t	atom;
};

/* --- PID tracking -------------------------------------------------------- */

struct pid_e {
	TAILQ_ENTRY(pid_e)	entry;
	pid_t			pid;
	int			ws;
};
TAILQ_HEAD(pid_list, pid_e);

/* --- Search (dmenu integration) ------------------------------------------ */

struct search_window {
	TAILQ_ENTRY(search_window)	entry;
	int				idx;
	struct swm_win			*win;
	xcb_gcontext_t			gc;
	xcb_window_t			indicator;
};
TAILQ_HEAD(search_winlist, search_window);

enum {
	SWM_SEARCH_NONE,
	SWM_SEARCH_UNICONIFY,
	SWM_SEARCH_NAME_WORKSPACE,
	SWM_SEARCH_SEARCH_WORKSPACE,
	SWM_SEARCH_SEARCH_WINDOW
};

/* --- Globals ------------------------------------------------------------- */

extern Display			*display;
extern xcb_connection_t		*conn;
extern xcb_key_symbols_t	*syms;

extern xcb_atom_t		a_state;
extern xcb_atom_t		a_change_state;
extern xcb_atom_t		a_prot;
extern xcb_atom_t		a_delete;
extern xcb_atom_t		a_net_frame_extents;
extern xcb_atom_t		a_net_wm_check;
extern xcb_atom_t		a_net_wm_pid;
extern xcb_atom_t		a_net_supported;
extern xcb_atom_t		a_takefocus;
extern xcb_atom_t		a_utf8_string;
extern xcb_atom_t		a_swm_pid;
extern xcb_atom_t		a_swm_ws;

extern xcb_timestamp_t		event_time;
extern xcb_window_t		pointer_window;
extern unsigned int		numlockmask;

/*
 * active_binding: the struct swm_binding currently being dispatched by
 * keypress()/buttonpress() (x11_hid.c).  spectrwm.c's action functions
 * took struct binding * directly as an argument; this backend's
 * action_func_t (x11_hid.c) dropped that parameter in favor of the
 * resolved binding number, so interactive handlers that still need the
 * originating binding -- move_win()/resize_win()'s mouse-grab loops,
 * which read bp->type/bp->value to recognize the release that ends the
 * grab -- read it from here instead.  Only valid while a keypress()/
 * buttonpress() dispatch (and anything it calls synchronously) is on
 * the stack.
 */
extern struct swm_binding	*active_binding;

extern volatile sig_atomic_t	running;
extern volatile sig_atomic_t	restart_wm;
extern volatile sig_atomic_t	reload_conf;

extern bool			randr_support;
extern bool			randr_scan;
extern int			randr_eventbase;
extern bool			xinput2_support;
extern int			xinput2_opcode;
extern bool			xinput2_raw;

extern int			outputs;
extern int			num_screens;
extern struct x11_screen	*screens;

extern struct ewmh_hint		ewmh[];
extern struct pid_list		pidlist;
extern struct search_winlist	search_wl;
extern struct swm_region	*search_r;

extern uint32_t			cancel_key;
extern uint32_t			cancel_keycode;
extern bool			bar_version;

extern char			**start_argv;
extern char			*conf_file;
extern bool			conf_file_user;

/* Config globals — kept as globals in the backend (matching spectrwm)
 * rather than routed through ctx->cfg on every access.  Defined in main.c,
 * set by x11_conf.c's conf_load(). */
extern bool			bar_enabled;
extern int			bar_height;
extern bool			bar_at_bottom;
extern int			bar_border_width;
extern int			border_width;
extern char			*bar_format;
extern char			*bar_fonts;
extern char			*bar_fontname_pua;
extern char			bar_ext[];
extern bool			bar_extra;
extern char			*bar_argv[];
extern char			*clock_format;
extern int			workspace_limit;

extern char			*focus_mark_none;
extern char			*focus_mark_normal;
extern char			*focus_mark_floating;
extern char			*focus_mark_free;
extern char			*focus_mark_maximized;

extern char			*workspace_mark_current;
extern char			*workspace_mark_current_suffix;
extern char			*workspace_mark_urgent;
extern char			*workspace_mark_urgent_suffix;
extern char			*workspace_mark_active;
extern char			*workspace_mark_active_suffix;
extern char			*workspace_mark_empty;
extern char			*workspace_mark_empty_suffix;

extern char			*stack_mark_floating;
extern char			*stack_mark_max;
extern char			*stack_mark_vertical;
extern char			*stack_mark_vertical_flip;
extern char			*stack_mark_vertical_center;
extern char			*stack_mark_vertical_center_flip;
extern char			*stack_mark_horizontal;
extern char			*stack_mark_horizontal_flip;
extern char			*stack_mark_horizontal_center;
extern char			*stack_mark_horizontal_center_flip;

extern struct swm_layout	layouts[];
extern struct swm_layout	*layout_order[];

extern bool			debug_enabled;
extern int			search_resp_action;
extern pid_t			searchpid;
extern int			select_list_pipe[2];
extern int			select_resp_pipe[2];
extern bool			bar_font_legacy;
extern XFontSetExtents		*bar_fs_extents;
extern struct swm_ctx		*ctx;

/* --- Backend function prototypes ----------------------------------------- */

/* x11_ewmh.c */
xcb_atom_t	get_atom_from_string(const char *);
void		ewmh_setup(struct swm_screen *);
void		ewmh_update_desktops(struct swm_screen *);
void		ewmh_update_client_list(struct swm_screen *);
void		ewmh_update_client_list_stacking(struct swm_screen *);
void		ewmh_update_current_desktop(struct swm_screen *);
void		ewmh_update_desktop_names(struct swm_screen *);
void		ewmh_get_desktop_names(struct swm_screen *);
void		ewmh_get_wm_state(struct swm_win *);
uint32_t	ewmh_apply_flags(struct swm_win *, uint32_t);
void		ewmh_update_wm_state(struct swm_win *);
void		ewmh_update_actions(struct swm_win *);
void		ewmh_get_window_type(struct swm_win *);
void		ewmh_update_win_state(struct swm_win *, xcb_atom_t, int);
void		ewmh_update_struts(struct swm_screen *);
void		ewmh_update_active_window(struct swm_screen *);
void		ewmh_update_workarea(struct swm_screen *);
void		ewmh_get_strut(struct swm_win *);
uint32_t	ewmh_change_wm_state(struct swm_win *, xcb_atom_t, long);

/* x11_manage.c */
bool		 win_reparented(struct swm_win *);
void		 set_win_state(struct swm_win *, uint32_t);
struct swm_win	*find_win(xcb_window_t);
struct swm_win	*find_window(xcb_window_t);
struct swm_win	*find_frame(xcb_window_t);
struct swm_win	*manage_window(xcb_window_t, struct swm_screen *, bool);
void		 config_win(struct swm_win *, xcb_configure_request_event_t *);
void		 unmanage_window(struct swm_win *);
void		 grab_windows(void);
void		 reparent_window(struct swm_win *);
void		 update_window(struct swm_win *);
void		 update_win_layer(struct swm_win *);
void		 update_win_layer_related(struct swm_win *);
void		 draw_frame(struct swm_win *);
void		 update_focus(struct swm_screen *);
char		*get_win_name(xcb_window_t);
void		 get_wm_protocols(struct swm_win *);
void		 get_wm_normal_hints(struct swm_win *);
void		 focus_win_input(struct swm_win *, bool);
void		 get_wm_hints(struct swm_win *);
bool		 get_wm_transient_for(struct swm_win *);
void		 update_win_refs(struct swm_win *);
uint8_t		 win_gravity_from_sh(struct swm_win *);
void		 client_msg(struct swm_win *, xcb_atom_t, xcb_timestamp_t);
uint32_t	 get_win_state(xcb_window_t);
void		 set_frame_focused(struct swm_win *, bool);
void		 set_region(struct swm_region *);
void		 unfocus_win(struct swm_win *);
int		 validate_win(struct swm_win *);
void		 focus_win(struct swm_screen *, struct swm_win *);
void		 focus_region(struct swm_region *);
void		 focus_window(xcb_window_t);
void		 focus_follow(struct swm_screen *, struct swm_region *,
		     struct swm_win *);
int		 apply_unfocus(struct swm_workspace *, struct swm_win *);
struct swm_region *get_current_region(struct swm_screen *);
struct swm_region *get_region(struct swm_screen *, int);
struct swm_win	*get_main_window(struct swm_workspace *);
struct swm_win	*get_pointer_win(struct swm_screen *);
bool		 follow_pointer(struct swm_screen *, unsigned int);
void		 prioritize_window(struct swm_win *);
void		 unmap_workspace(struct swm_workspace *);
void		 uniconify_win(struct swm_win *);
void		 rotatews(struct swm_workspace *, uint16_t);
void		 stack(struct swm_region *);
void		 move_win(struct swm_win *, struct swm_binding *, int);
void		 resize_win(struct swm_win *, struct swm_binding *, int);
void		 spawn_custom(struct swm_screen *, union swm_arg *,
		     const char *);
void		 spawn_select(struct swm_region *, union swm_arg *,
		     const char *, pid_t *);
void		 print_win_geom(xcb_window_t);
void		 setup_colors(struct swm_screen *);
void		 update_debug(struct swm_screen *);
void		 debug_refresh(struct swm_win *);
const char	*get_wm_state_label(uint32_t);
void		 click_focus(struct swm_screen *, xcb_window_t, int, int);
struct swm_region *find_region(xcb_window_t);
struct x11_bar	*find_bar(xcb_window_t);
struct swm_region *region_under(struct swm_screen *, int, int);
struct swm_region *get_pointer_region(struct swm_screen *);
void		 focus_window_region(xcb_window_t);
uint32_t	 getcolorpixel(struct swm_screen *, int, int);
XftColor	*getcolorxft(struct swm_screen *, int, int);
xcb_window_t	 get_input_focus(void);
void		 set_input_focus(xcb_window_t, bool);
void		 kill_refs(struct swm_win *);
void		 append_descendants(struct swm_win *, struct swm_win_list *,
		     struct swm_win_list *, struct swm_win *, int, int);
const char	*get_win_input_model_label(struct swm_win *);

/* x11_bar.c */
void		 bar_setup(struct swm_region *);
void		 bar_cleanup(struct swm_region *);
void		 bar_draw(struct x11_bar *);
void		 bar_update(void);
void		 bar_extra_setup(void);
void		 bar_extra_stop(void);
int		 bar_extra_update(void);

/* x11_hid.c */
void		 fake_keypress(struct swm_win *, xcb_keysym_t, uint16_t);
void		 grabkeys(struct swm_screen *);
void		 grabbuttons(struct swm_screen *);
void		 updatenumlockmask(void);
uint32_t	 get_string_keysym(const char *);
bool		 button_has_binding(uint32_t);
void		 grab_buttons_win(xcb_window_t);
void		 center_pointer(struct swm_region *);
void		 setup_xinput2(struct swm_screen *);
bool		 keybindreleased(struct swm_binding *,
		     xcb_key_release_event_t *);
void		 keypress(xcb_key_press_event_t *);
void		 keyrelease(xcb_key_release_event_t *);
void		 buttonpress(xcb_button_press_event_t *);
void		 buttonrelease(xcb_button_release_event_t *);

/* x11_stacking.c */
void		 refresh_stack(struct swm_screen *);
void		 update_stacking(struct swm_screen *);
void		 update_mapping(struct swm_screen *);
struct swm_stackable *new_stackable(struct swm_screen *);
void		 free_stackable(struct swm_stackable *);
enum swm_layer	 win_layer(struct swm_win *);
bool		 map_window(struct swm_win *);
bool		 unmap_window(struct swm_win *);
void		 print_stacking(struct swm_screen *);
void		 clear_stack(struct swm_screen *);

/* x11_randr.c */
int		 get_screen_count(void);
xcb_screen_t	*get_screen(int);
struct swm_screen *find_screen(xcb_window_t);
void		 kill_refs_region(struct swm_region *);
void		 new_region(struct swm_screen *, int16_t, int16_t, uint16_t,
		     uint16_t, uint16_t);
void		 scan_randr(struct swm_screen *);
void		 screenchange(xcb_randr_screen_change_notify_event_t *);
void		 setup_extensions(void);
void		 setup_screens(void);

/* x11_action.c */
void		 switchws(struct swm_screen *, struct swm_workspace *,
		     bool, bool);
void		 cyclews(struct swm_screen *, union swm_arg *, int);
void		 priorws(struct swm_screen *, union swm_arg *, int);
void		 emptyws(struct swm_screen *, union swm_arg *, int);
void		 focus(struct swm_screen *, union swm_arg *, int);
void		 focus_pointer(struct swm_screen *, union swm_arg *, int);
void		 swapwin(struct swm_screen *, union swm_arg *, int);
void		 move(struct swm_screen *, union swm_arg *, int);
void		 resize(struct swm_screen *, union swm_arg *, int);
void		 floating_toggle(struct swm_screen *, union swm_arg *, int);
void		 free_toggle(struct swm_screen *, union swm_arg *, int);
void		 below_toggle(struct swm_screen *, union swm_arg *, int);
void		 fullscreen_toggle(struct swm_screen *, union swm_arg *, int);
void		 maximize_toggle(struct swm_screen *, union swm_arg *, int);
void		 raise_focus(struct swm_screen *, union swm_arg *, int);
void		 raise_toggle(struct swm_screen *, union swm_arg *, int);
void		 iconify(struct swm_screen *, union swm_arg *, int);
void		 uniconify(struct swm_screen *, union swm_arg *, int);
void		 uniconify_quick(struct swm_screen *, union swm_arg *, int);
void		 wkill(struct swm_screen *, union swm_arg *, int);
void		 send_to_ws(struct swm_screen *, union swm_arg *, int);
void		 send_to_rg(struct swm_screen *, union swm_arg *, int);
void		 send_to_rg_relative(struct swm_screen *, union swm_arg *, int);
void		 focusrg(struct swm_screen *, union swm_arg *, int);
void		 cyclerg(struct swm_screen *, union swm_arg *, int);
void		 switchlayout(struct swm_screen *, union swm_arg *, int);
void		 stack_config(struct swm_screen *, union swm_arg *, int);
void		 bar_toggle(struct swm_screen *, union swm_arg *, int);
void		 name_workspace(struct swm_screen *, union swm_arg *, int);
void		 search_win(struct swm_screen *, union swm_arg *, int);
void		 search_win_cleanup(void);
void		 search_workspace(struct swm_screen *, union swm_arg *, int);
void		 version(struct swm_screen *, union swm_arg *, int);
void		 pressbutton(struct swm_screen *, union swm_arg *, int);
void		 debug_toggle(struct swm_screen *, union swm_arg *, int);
void		 dumpwins(struct swm_screen *, union swm_arg *, int);
void		 transfer_win(struct swm_win *, struct swm_workspace *);
void		 win_to_ws(struct swm_win *, struct swm_workspace *, uint32_t);
void		 moveresize_win(struct swm_win *, xcb_client_message_event_t *);

/* main.c */
void		 flush(void);
void		 event_error(xcb_generic_error_t *);
xcb_generic_event_t *get_next_event(bool);
void		 put_back_event(xcb_generic_event_t *);
int		 spawn_expand(struct swm_screen *, struct spawn_prog *,
		     int, char ***);
void		 event_handle(xcb_generic_event_t *);
void		 clientmessage(xcb_client_message_event_t *);
void		 update_bars(struct swm_screen *);
void		 update_layout(struct swm_screen *);
void		 refresh_strut(struct swm_screen *);
void		 spawn(int, union swm_arg *, unsigned int);
void		 quit(struct swm_screen *, union swm_arg *, int);
void		 restart(struct swm_screen *, union swm_arg *, int);
void		 reload(struct swm_screen *, union swm_arg *, int);
int		 conf_load(const char *);
char		*scan_config(void);

/* x11_conf.c helpers */
void		 setscreencolor(struct swm_screen *, const char *, int, int);
void		 freecolortype(struct swm_screen *, int);

/* Backend config handlers (resolve libswm extern refs) */
int		 setconfcolor(uint8_t, const char *, const char *, int, char **);
int		 setconfcolorlist(uint8_t, const char *, const char *, int,
		     char **);
int		 setconfregion(uint8_t, const char *, const char *, int, char **);
int		 setautorun(uint8_t, const char *, const char *, int, char **);
int		 setlayout(uint8_t, const char *, const char *, int, char **);
int		 setkeymapping(uint8_t, const char *, const char *, int, char **);
int		 setconfcancelkey(uint8_t, const char *, const char *, int,
		     char **);

/* --- Utility macros ------------------------------------------------------ */

/* Convert between swm_win and x11_win. */
#define X11_WIN(w)	((struct x11_win *)(w))
#define SWM_WIN(xw)	(&(xw)->w)

/* Convert between swm_screen and x11_screen. */
#define X11_SCREEN(s)	((struct x11_screen *)(s))

/* Convert between swm_region and x11_region. */
#define X11_REGION(r)	((struct x11_region *)(r))

#endif /* _X11_H_ */
