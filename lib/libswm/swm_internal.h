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

#ifndef _SWM_INTERNAL_H_
#define _SWM_INTERNAL_H_

/*
 * Internal header for libswm.  Backend code should not include this.
 */

#include "lib/libswm/swm.h"

#include <sys/types.h>	/* gid_t/uid_t/pid_t -- musl needs this explicitly */
#include <err.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include "lib/libcompat/closefrom.h"
#include <time.h>

/* BSD data structures. */
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__DragonFly__)
#include <sys/queue.h>
#include <sys/tree.h>
#else
#include "lib/libswm/compat/queue.h"
#include "lib/libswm/compat/tree.h"
#endif

/* STAILQ compat for OpenBSD (has SIMPLEQ, not STAILQ). */
#ifndef STAILQ_HEAD
#define STAILQ_HEAD			SIMPLEQ_HEAD
#define STAILQ_HEAD_INITIALIZER		SIMPLEQ_HEAD_INITIALIZER
#define STAILQ_ENTRY			SIMPLEQ_ENTRY
#define STAILQ_FIRST			SIMPLEQ_FIRST
#define STAILQ_END			SIMPLEQ_END
#define STAILQ_EMPTY			SIMPLEQ_EMPTY
#define STAILQ_NEXT			SIMPLEQ_NEXT
#define STAILQ_FOREACH			SIMPLEQ_FOREACH
#define STAILQ_FOREACH_SAFE		SIMPLEQ_FOREACH_SAFE
#define STAILQ_INIT			SIMPLEQ_INIT
#define STAILQ_INSERT_HEAD		SIMPLEQ_INSERT_HEAD
#define STAILQ_INSERT_TAIL		SIMPLEQ_INSERT_TAIL
#define STAILQ_INSERT_AFTER		SIMPLEQ_INSERT_AFTER
#define STAILQ_REMOVE_HEAD		SIMPLEQ_REMOVE_HEAD
#define STAILQ_REMOVE_AFTER		SIMPLEQ_REMOVE_AFTER
#define STAILQ_CONCAT			SIMPLEQ_CONCAT
#endif

/* --- Utility -------------------------------------------------------------- */

/* Unsigned subtract clamped to 0 (prevents uint32_t underflow). */
#define USUB(a, b)	((a) > (uint32_t)(b) ? (a) - (uint32_t)(b) : 0)

/* --- Debug ---------------------------------------------------------------- */

#define SWM_D_MISC		(0x00001)
#define SWM_D_EVENT		(0x00002)
#define SWM_D_WS		(0x00004)
#define SWM_D_FOCUS		(0x00008)
#define SWM_D_MOVE		(0x00010)
#define SWM_D_STACK		(0x00020)
#define SWM_D_MOUSE		(0x00040)
#define SWM_D_PROP		(0x00080)
#define SWM_D_CLASS		(0x00100)
#define SWM_D_KEY		(0x00200)
#define SWM_D_QUIRK		(0x00400)
#define SWM_D_SPAWN		(0x00800)
#define SWM_D_EVENTQ		(0x01000)
#define SWM_D_CONF		(0x02000)
#define SWM_D_BAR		(0x04000)
#define SWM_D_INIT		(0x08000)
#define SWM_D_ATOM		(0x10000)
#define SWM_D_ALL		(0x1ffff)

extern uint32_t		swm_debug;
extern time_t		time_started;

/* Wayland-specific config globals (defined in swm.c). */
extern float		wayland_scale;
extern int		wayland_cursor_size;
extern int		natural_scroll;
extern int		wayland_output_width;
extern int		wayland_output_height;
extern int		wayland_clipboard_sync;

#define DPRINTF(...) do {						\
	if (swm_debug)							\
		fprintf(stderr, __VA_ARGS__);				\
} while (0)
#define DNPRINTF(n, ...) do {						\
	if (swm_debug & (n)) {						\
		fprintf(stderr, "%ld %s: ",				\
		    (long)(time(NULL) - time_started), __func__);	\
		fprintf(stderr, __VA_ARGS__);				\
	}								\
} while (0)

/* --- Utility macros / helpers -------------------------------------------- */

#define ALLOCSTR(s, ...) do {						\
	if (s && asprintf(s, __VA_ARGS__) == -1)			\
		err(1, "%s: asprintf", __func__);			\
} while (0)

#define SWM_FUNCNAME_LEN	(32)
#define SWM_QUIRK_LEN		(64)
#define SWM_MODNAME_SIZE	(32)
#define SWM_Q_DELIM		"\n|+ \t"
#define SWM_KEY_WS		"\n+ \t"
#define SWM_CONF_DELIMLIST	","
#define SWM_CONF_WHITESPACE	" \t\n"

char		*cleanopt(char *);

static inline char *
strdupsafe(const char *str)
{
	if (str == NULL)
		return (NULL);
	else
		return (strdup(str));
}

static inline int
asopcheck(uint8_t asop, uint8_t allowed, char **emsg)
{
	if (!(asop & allowed)) {
		switch (asop) {
		case SWM_ASOP_ADD:
			ALLOCSTR(emsg, "'+=' cannot be used with this option");
			break;
		case SWM_ASOP_SUBTRACT:
			ALLOCSTR(emsg, "'-=' cannot be used with this option");
			break;
		case SWM_ASOP_BASIC:
			ALLOCSTR(emsg, "'=' cannot be used with this option");
			break;
		default:
			ALLOCSTR(emsg, "invalid assignment operator");
			break;
		}
		return (1);
	}
	return (0);
}

/* WINID: opaque handle for debug output. */
#define WINID(w)	((w) ? (unsigned long)(w)->handle : 0UL)

/* --- Color indices ------------------------------------------------------- */

enum {
	SWM_S_COLOR_BAR,
	SWM_S_COLOR_BAR_UNFOCUS,
	SWM_S_COLOR_BAR_FREE,
	SWM_S_COLOR_BAR_SELECTED,
	SWM_S_COLOR_BAR_BORDER,
	SWM_S_COLOR_BAR_BORDER_UNFOCUS,
	SWM_S_COLOR_BAR_BORDER_FREE,
	SWM_S_COLOR_BAR_FONT,
	SWM_S_COLOR_BAR_FONT_UNFOCUS,
	SWM_S_COLOR_BAR_FONT_FREE,
	SWM_S_COLOR_BAR_FONT_SELECTED,
	SWM_S_COLOR_FOCUS,
	SWM_S_COLOR_FOCUS_MAXIMIZED,
	SWM_S_COLOR_UNFOCUS,
	SWM_S_COLOR_UNFOCUS_MAXIMIZED,
	SWM_S_COLOR_URGENT,
	SWM_S_COLOR_URGENT_MAXIMIZED,
	SWM_S_COLOR_FOCUS_FREE,
	SWM_S_COLOR_FOCUS_MAXIMIZED_FREE,
	SWM_S_COLOR_UNFOCUS_FREE,
	SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE,
	SWM_S_COLOR_URGENT_FREE,
	SWM_S_COLOR_URGENT_MAXIMIZED_FREE,
	SWM_S_COLOR_MAX
};

/*
 * A color as the config gave it, 16 bits a channel as X has them; a is
 * 0xffff unless rgba: said otherwise.  pixel is the backend's for the
 * screen (color_pixel); swm-wl reads the channels.
 */
struct swm_color {
	uint16_t	r;
	uint16_t	g;
	uint16_t	b;
	uint16_t	a;
	uint32_t	pixel;
};

/* --- Session ------------------------------------------------------------- */

/* Session isolation modes. */
#define SWM_SESSION_NONE	0
#define SWM_SESSION_CONTAINER	1
#define SWM_SESSION_VM		2

/*
 * Session class (the tier).  Default is an ordinary session with a
 * private disk; a template updates a shared image under the monitor's
 * one-writer lock; a disposable is a shape, started on demand for the
 * session that lists it, once, and reaped.  The other tiers (pet,
 * native) are not implemented yet and are refused.
 */
#define SWM_SESSION_CLASS_NONE		0
#define SWM_SESSION_CLASS_TEMPLATE	1
#define SWM_SESSION_CLASS_DISPOSABLE	2

/*
 * What a VM takes a held GPU for, session_gpu (match SESSION_GPU_* in
 * session.h): none, its desktop drawn on it, or that and computing on it.
 */
#define SWM_SESSION_GPU_NONE		0
#define SWM_SESSION_GPU_GRAPHICS	1
#define SWM_SESSION_GPU_COMPUTE		2

/* What a session reaches, session_net (match SESSION_REACH_* in session.h). */
#define SWM_SESSION_NET_NONE		1
#define SWM_SESSION_NET_GUEST		2
#define SWM_SESSION_NET_LAN		3
#define SWM_SESSION_NET_FULL		4

#define SWM_SESSION_NAME_MAX	64

/*
 * The reserved session name meaning "the host": a workspace or the
 * session_default that names it spawns on the host, no daemon, no
 * isolation.  A user cannot name a real session this.
 */
#define SWM_SESSION_HOST_NAME	"host"
#define SWM_SESSION_MOUNTS_MAX	32
#define SWM_SESSION_ENV_MAX	32
#define SWM_SESSION_SHAPES_MAX	8

#define SWM_MOUNT_RO	1
#define SWM_MOUNT_RW	2

struct swm_session_mount {
	char	*src;
	char	*dst;
	int	 flags;		/* SWM_MOUNT_RO / SWM_MOUNT_RW */
};

struct swm_session {
	char			 name[SWM_SESSION_NAME_MAX];
	int			 defined;	/* set by session_*, not by
						   workspace_session */
	int			 host;		/* the reserved "host" session:
						   spawns here fork on the host,
						   no daemon, no isolation */
	uint32_t		 uid;		/* session_uid: the identity
						   configured for the session
						   (a vm's guest runs as it now;
						   a container's flip lands with
						   the share); 0 = unset
						   (refused for a container or
						   a vm) */
	int			 isolation;	/* SWM_SESSION_* */
	/*
	 * What the boot launched it as, after its session_uid checks: a
	 * spawn starts a session that is down again only as that, never
	 * as a reload has changed it.  A reload keeps these; no parse sets
	 * them.
	 */
	int			 booted;	/* the boot tried to launch it */
	int			 boot_isolation;
	uint32_t		 boot_uid;
	uint32_t		 color;		/* 0xAARRGGBB, 0 = use global */
	int			 net;		/* SWM_SESSION_NET_* */
	int			 share;		/* bind the shared dir at /share */
	int			 sclass;	/* SWM_SESSION_CLASS_* */
	int			 resume;	/* clear a crash-dirty template */
	int			 gpu;		/* SWM_SESSION_GPU_* */
	int			 jobs;		/* session_jobs: takes scrotwmctl's jobs */
	uint32_t		 timeout;	/* session_timeout, s; 0 none */
	char			*rootfs;
	char			*image;		/* encrypted session image */
	char			*home;		/* the world's home image */
	char			*daemon_path;
	/*
	 * A VM's files, by path: a kernel and initramfs to boot in
	 * place of the signed blob, and the disk the guest roots on.
	 * The launcher opens them; the VMM sees descriptors.
	 */
	char			*kernel;
	char			*initrd;
	char			*disk;
	struct swm_session_mount mounts[SWM_SESSION_MOUNTS_MAX];
	int			 nmounts;
	char			*envp[SWM_SESSION_ENV_MAX];
	int			 nenvp;
	char			*program;	/* a shape's job, a program[] name */
	char			*shapes[SWM_SESSION_SHAPES_MAX];
	int			 nshapes;	/* session_disposable lines */
	uint64_t		 vm_ram;	/* session_ram bytes; 0 = VMM default */
	int			 vm_vcpus;	/* session_vcpus; 0 = default */
	/* Cgroup v2 resource caps; 0 = controller default (no limit). */
	uint64_t		 cg_mem_max;	/* memory.max bytes */
	uint64_t		 cg_mem_high;	/* memory.high bytes */
	uint64_t		 cg_swap_max;	/* memory.swap.max bytes */
	uint32_t		 cg_pids_max;	/* pids.max count */
	uint32_t		 cg_cpu_weight;	/* cpu.weight 1-10000 */
	uint32_t		 cg_cpu_max;	/* cpu.max, percent of one
						 * CPU; 0 = no ceiling */
	TAILQ_ENTRY(swm_session) entry;
};
TAILQ_HEAD(swm_session_list, swm_session);

/*
 * A viewer line (scrotwmos.conf(5)): a file of type, as a session claims
 * it, opens in a start of shape.  type is a MIME type, a major type and
 * a star after its slash, or a star alone.
 */
#define SWM_VIEWERS_MAX		64
#define SWM_VIEWER_TYPE_MAX	128	/* BUS_OPEN_TYPE_MAX */
struct swm_viewer {
	char	*type;
	char	*shape;
};

/* Session config option flags — passed as configopt.flags to setconfsession. */
enum {
	SWM_S_SESSION_ISOLATION,
	SWM_S_SESSION_COLOR,
	SWM_S_SESSION_NET,
	SWM_S_SESSION_ROOTFS,
	SWM_S_SESSION_IMAGE,
	SWM_S_SESSION_HOME,
	SWM_S_SESSION_DAEMON,
	SWM_S_SESSION_ENV,
	SWM_S_SESSION_MOUNT,
	SWM_S_SESSION_MEM_MAX,
	SWM_S_SESSION_MEM_HIGH,
	SWM_S_SESSION_SWAP_MAX,
	SWM_S_SESSION_PIDS_MAX,
	SWM_S_SESSION_CPU_WEIGHT,
	SWM_S_SESSION_CPU_MAX,
	SWM_S_SESSION_KERNEL,
	SWM_S_SESSION_INITRD,
	SWM_S_SESSION_DISK,
	SWM_S_SESSION_UID,
	SWM_S_SESSION_SHARE,
	SWM_S_SESSION_CLASS,
	SWM_S_SESSION_RESUME,
	SWM_S_SESSION_GPU,
	SWM_S_SESSION_RAM,
	SWM_S_SESSION_VCPUS,
	SWM_S_SESSION_JOBS,
	SWM_S_SESSION_TIMEOUT,
	SWM_S_SESSION_PROGRAM,
	SWM_S_SESSION_DISPOSABLE
};

/* --- Spawn --------------------------------------------------------------- */

#define SWM_SPAWN_OPTIONAL	(1 << 0)
#define SWM_SPAWN_CLOSE_FD	(1 << 1)
#define SWM_SPAWN_XTERM_FONTADJ	(1 << 2)
#define SWM_SPAWN_WS		(1 << 3)
#define SWM_SPAWN_NOSPAWNWS	(1 << 5)

struct spawn_prog {
	TAILQ_ENTRY(spawn_prog)	entry;
	char			*name;
	int			argc;
	char			**argv;
	unsigned int		flags;
};
TAILQ_HEAD(spawn_list, spawn_prog);

/* --- Config option ------------------------------------------------------- */

struct config_option {
	const char	*name;
	int	(*func)(uint8_t, const char *, const char *, int, char **);
	int	flags;
};

/* --- Quirk --------------------------------------------------------------- */

struct swm_quirk {
	TAILQ_ENTRY(swm_quirk)	entry;
	char			*class;		/* WM_CLASS:class */
	char			*instance;	/* WM_CLASS:instance */
	char			*name;		/* WM_NAME */
	regex_t			regex_class;
	regex_t			regex_instance;
	regex_t			regex_name;
	uint32_t		type;
	uint8_t			mode;		/* Assignment mode (SWM_ASOP_*). */
	uint32_t		quirk;
	int			ws;		/* Initial workspace. */
};
TAILQ_HEAD(swm_quirk_list, swm_quirk);

/* --- Binding ------------------------------------------------------------- */

enum swm_binding_type {
	KEYBIND,
	BTNBIND
};

#define BINDING_F_REPLAY	(0x1)

struct swm_binding {
	RB_ENTRY(swm_binding)	entry;
	uint16_t		mod;		/* Modifier mask. */
	enum swm_binding_type	type;		/* Key or button. */
	uint32_t		value;		/* Keysym or button index. */
	enum swm_actionid	action;		/* Action identifier. */
	int			num;		/* Action argument. */
	uint32_t		flags;
	char			*spawn_name;
};
RB_HEAD(swm_binding_tree, swm_binding);
RB_PROTOTYPE(swm_binding_tree, swm_binding, entry, binding_cmp);

/* --- Action table -------------------------------------------------------- */

/*
 * Action names and default arguments.  The function pointer lives in the
 * backend; libswm only stores the name, flags, and default args for
 * config parsing and binding lookup.
 */
union swm_arg {
	int	id;
	char	**argv;
};

/*
 * An action: its config name, flags, default argument, and its line (F1's
 * and scrotwmos.conf(5)'s BINDINGS, the same words, at most
 * SWM_ACTION_DESC_MAX; an action numbered by its binding says "n" for
 * the number).
 */
#define SWM_ACTION_DESC_MAX	60
struct swm_action {
	char			name[SWM_FUNCNAME_LEN];
	uint32_t		flags;
	union swm_arg		args;
	const char		*desc;
};

/* --- Window type name table ---------------------------------------------- */

struct swm_window_type {
	const char	*name;
	uint32_t	flag;
};

/* --- Layout -------------------------------------------------------------- */

struct swm_layout {
	const char	*name;
	void		(*l_stack)(struct swm_workspace *,
			    struct swm_geometry *);
	void		(*l_config)(struct swm_workspace *, int);
	uint32_t	flags;
	void		(*l_string)(struct swm_workspace *);
};

/* --- List heads ---------------------------------------------------------- */

TAILQ_HEAD(swm_win_list, swm_win);
TAILQ_HEAD(swm_region_list, swm_region);

/* --- Window -------------------------------------------------------------- */

/*
 * Platform-agnostic window state.  Backend extends this struct by
 * embedding it as the first member of a larger platform-specific struct.
 * Cast from (struct swm_win *) to (struct x11_win *) is safe per C
 * guaranteed layout for initial members.
 */
struct swm_win {
	TAILQ_ENTRY(swm_win)	entry;		/* workspace winlist */
	TAILQ_ENTRY(swm_win)	manage_entry;	/* managed list */
	TAILQ_ENTRY(swm_win)	focus_entry;	/* focus queue (MRU) */
	TAILQ_ENTRY(swm_win)	priority_entry;	/* floating priority */
	TAILQ_ENTRY(swm_win)	iconify_entry;	/* iconified list */

	uint64_t		handle;		/* opaque, backend-assigned */
	struct swm_win		*main;		/* group leader (always valid) */
	struct swm_win		*parent;	/* transient parent (may be NULL) */
	struct swm_win		*focus_redirect;

	struct swm_geometry	g;		/* current geometry */
	struct swm_geometry	g_grav;		/* gravity reference */
	struct swm_geometry	g_float;	/* saved float geometry */
	struct swm_geometry	g_floatref;	/* float reference region */
	bool			g_floatref_root;
	bool			g_float_xy_valid;

	struct swm_size_hints	sh;		/* size hints */
	uint8_t			gravity;
	bool			mapped;
	uint32_t		mapping;
	uint32_t		unmapping;
	uint32_t		state;		/* ICCCM WM_STATE equivalent */
	bool			normalmax;
	bool			maxstackmax;
	bool			bordered;

	char			*class_name;	/* WM_CLASS class (backend-filled) */
	char			*instance_name;	/* WM_CLASS instance (backend-filled) */
	char			*win_name;	/* window title (backend-filled) */

	uint32_t		type;		/* SWM_WT_* flags */
	uint32_t		ewmh_flags;	/* SWM_F_* flags */
	uint32_t		quirks;		/* SWM_Q_* flags */

	int			font_size_boundary[SWM_MAX_FONT_STEPS];
	int			font_steps;
	int			last_inc;
	bool			accepts_focus;	/* ICCCM WM_HINTS.input */
	bool			urgent;		/* ICCCM WM_HINTS urgency (backend-set) */
	bool			can_delete;
	bool			take_focus;
	bool			modal;		/* X11 modal or transient */

	struct swm_workspace	*ws;		/* always valid */
	struct swm_screen	*s;		/* always valid, never changes */
};

/* --- Workspace ----------------------------------------------------------- */

struct swm_workspace {
	RB_ENTRY(swm_workspace)	entry;
	int			idx;
	char			*name;
	bool			always_raise;
	bool			bar_enabled;
	struct swm_layout	*cur_layout;
	struct swm_layout	*prev_layout;	/* may be NULL */
	struct swm_win		*focus;		/* may be NULL */
	struct swm_win		*focus_raise;	/* may be NULL */
	struct swm_screen	*s;		/* always valid, never changes */
	struct swm_session	*session;	/* NULL = default (no isolation) */
	struct swm_region	*r;		/* may be NULL */
	struct swm_region	*old_r;		/* may be NULL */
	struct swm_win_list	winlist;
	char			*stacker;
	size_t			stacker_len;
	uint16_t		rotation;	/* layout reference */

	/* stacker state */
	struct {
		int	horizontal_msize;
		int	horizontal_mwin;
		int	horizontal_stacks;
		bool	horizontal_flip;
		bool	horizontal_center;
		bool	horizontal_center_autostack;
		int	vertical_msize;
		int	vertical_mwin;
		int	vertical_stacks;
		bool	vertical_flip;
		bool	vertical_center;
		bool	vertical_center_autostack;
	} l_state;
};
RB_HEAD(swm_workspace_tree, swm_workspace);
RB_PROTOTYPE(swm_workspace_tree, swm_workspace, entry, workspace_cmp);

/* --- Region -------------------------------------------------------------- */

struct swm_region {
	TAILQ_ENTRY(swm_region)	entry;
	struct swm_geometry	g;
	struct swm_geometry	g_usable;
	struct swm_workspace	*ws;		/* current workspace */
	struct swm_workspace	*ws_prior;	/* prior workspace */
	struct swm_screen	*s;
	bool			has_bar;	/* the bar takes its height */
};

/* --- Screen -------------------------------------------------------------- */

struct swm_screen {
	int			idx;
	struct swm_region	*r;		/* root region, always valid */
	struct swm_region_list	rl;		/* additional regions */
	struct swm_region_list	orl;		/* old/unused regions */
	struct swm_region	*r_focus;	/* current active region */

	struct swm_workspace_tree	workspaces;
	struct swm_win_list	priority;	/* floating priority */
	struct swm_win		*focus;		/* currently focused window */
	struct swm_win_list	fl;		/* focus queue (MRU) */
	struct swm_win_list	managed;	/* all managed windows */
	int			managed_count;
	struct swm_win_list	iconified;
	struct swm_session_list	sessions;	/* configured sessions */
	struct swm_viewer	viewers[SWM_VIEWERS_MAX];
	int			nviewers;
	struct swm_session	*session_default; /* routes a workspace with no
						   workspace_session; NULL means
						   an unnamed workspace spawns
						   nothing */
	struct {
		struct swm_color	**colors;
		int			count;
	} c[SWM_S_COLOR_MAX];			/* color.c */
};

/* --- Context ------------------------------------------------------------- */

struct swm_ctx {
	/*
	 * Each backend's screens, by pointer: a backend's screen embeds
	 * struct swm_screen first and is bigger, so an array of them is
	 * not an array of struct swm_screen.
	 */
	struct swm_screen	**screens;
	int			num_screens;
};

/* --- Bar sections ---------------------------------------------------------
 *
 * A formatted bar string is split by bar_split_format() on "+|" markers
 * into one or more sections (weighted/justified/fit-to-text columns).
 * bar_replace() (see below) fills in each section's fmtrep from fmtsplit;
 * the backend's bar_parse_markup() then walks fmtrep, resolving +@bg=/
 * +@fg=/+@fn=/+@stp; markup into a list of text_fragments with resolved
 * font/color indices and pixel widths.  Splitting is pure string work and
 * lives here; turning fragments into pixels is backend-specific (XCB/Xft)
 * and lives in the backend's bar_print*() functions.
 */
#define SWM_TEXTFRAGS_MAX	(SWM_BAR_MAX / 4)
#define SWM_BAR_OFFSET		4	/* px between section edge and text */

struct text_fragment {
	char		*text;
	int		length;
	int		font;
	int		width;
	int		fg;
	int		bg;
};

struct bar_section {
	char			fmtrep[SWM_BAR_MAX * 2];
	char			fmtsplit[SWM_BAR_MAX * 2];
	struct text_fragment	frag[SWM_TEXTFRAGS_MAX];

	bool			fit_to_text;
	int			justify;
	int			weight;
	int			start;
	int			width;
	int			text_start;
	int			text_width;
	int			nfrags;

	/* Needed for legacy (XFontSet) rendering. */
	int			height;
	int			ypos;
};

/* --- Internal prototypes ------------------------------------------------- */

/* win.c — window predicates */
bool	win_transient(struct swm_win *);
bool	win_modal(struct swm_win *);
bool	win_free(struct swm_win *);
bool	win_floating(struct swm_win *);
bool	win_notile(struct swm_win *);
bool	win_tiled(struct swm_win *);
bool	win_focused(struct swm_win *);
bool	win_raised(struct swm_win *);
bool	win_below(struct swm_win *);
enum swm_layer	win_layer(struct swm_win *);
bool	win_main(struct swm_win *);
bool	win_related(struct swm_win *, struct swm_win *);
void	win_insert(struct swm_win *);
void	win_remove(struct swm_win *);
bool	win_mapped_ws(struct swm_win *);
int	win_border(struct swm_win *);
bool	win_prioritized(struct swm_win *);
void	win_iconified_each(struct swm_region *,
	    void (*)(struct swm_win *, void *), void *);
bool	ws_focused(struct swm_workspace *);
bool	ws_maponfocus(struct swm_workspace *);
bool	ws_maxstack(struct swm_workspace *);
bool	ws_maxstack_prior(struct swm_workspace *);
bool	ws_floating(struct swm_workspace *);
struct swm_win	*get_main_window(struct swm_workspace *);
int	swm_apply_unfocus(struct swm_workspace *, struct swm_win *,
	    void (*)(struct swm_win *, uint32_t));
uint32_t	ewmh_apply_flags(struct swm_win *, uint32_t);

/* bar_script.c */
/*
 * The bar script forked, the pipe end of its lines in bar_script_fd,
 * nonblocking and close-on-exec, for a backend's loop to watch; env
 * runs in the child before the exec, for a display the child is to see
 * (NULL: none).  The fd, a script already running's as it is, or -1
 * with nothing started: no bar_action, or a pipe or fork that failed.
 */
int	bar_script_start(void (*)(void));
extern int	bar_script_fd;
/*
 * The script's lines read, bar_ext its last complete one: 1 with
 * bar_ext changed, 0 with nothing to read yet, -1 with the script gone
 * (its end closed, or an error) and bar_ext cleared.
 */
int	bar_script_read(void);
/* The script ended: SIGTERM, its pipe closed, bar_ext cleared. */
void	bar_script_stop(void);
/* A reaper's word that pid is gone: the script's is not signaled again. */
void	bar_script_reaped(pid_t);

/* layout.c */
int	swm_switch_layout(struct swm_workspace *, struct swm_layout *,
	    void (*)(struct swm_win *, uint32_t));
struct swm_region *get_region(struct swm_screen *, int);
struct swm_region *region_under(struct swm_screen *, int, int);
void	kill_refs_region(struct swm_region *);
struct swm_win *find_main_window(struct swm_win *);
void	kill_refs(struct swm_win *);
int	get_region_index(struct swm_region *);
void	update_gravity(struct swm_win *);
int	count_win(struct swm_workspace *, int);
void	swm_stack(struct swm_region *);
void	store_float_geom(struct swm_win *);
void	load_float_geom(struct swm_win *);
struct swm_geometry	get_boundary(struct swm_win *);
bool	contain_window(struct swm_win *, struct swm_geometry, int, uint32_t);

/* rules.c */
int	parsequirks(const char *, uint32_t *, int *, char **);
void	quirk_insert(const char *, const char *, const char *,
	    uint32_t, uint8_t, uint32_t, int);
void	quirk_remove(struct swm_quirk *);
void	quirk_free(struct swm_quirk *);
int	win_match_quirks(struct swm_win *);
uint32_t	win_quirk_flags(const struct swm_win *, uint32_t);
int	win_apply_quirks(struct swm_win *);
bool	win_focus_on_map(struct swm_win *);
void	clear_quirks(void);
void	quirk_replace(struct swm_quirk *, const char *, const char *,
	    const char *, uint32_t, uint8_t, uint32_t, int);
void	setquirk(const char *, const char *, const char *,
	    uint32_t, uint8_t, uint32_t, int);
int	setconfquirk(uint8_t, const char *, const char *, int, char **);
void	setup_quirks(void);
int	regcompopt(regex_t *, const char *);
void	unescape_selector(char *);

/* keybind.c */
int		 binding_cmp(struct swm_binding *, struct swm_binding *);
struct swm_binding *binding_lookup(uint16_t, enum swm_binding_type, uint32_t);
int		 binding_action_is_structural(enum swm_actionid);
void		 binding_insert(uint16_t, enum swm_binding_type, uint32_t,
		    uint32_t, enum swm_actionid, int, const char *);
void		 binding_remove(struct swm_binding *);
void		 setbinding(uint16_t, enum swm_binding_type, uint32_t,
		    uint32_t, enum swm_actionid, int, const char *);
void		 update_modkey(uint16_t);
int		 parsebinding(const char *, uint16_t *,
		    enum swm_binding_type *, uint32_t *, uint32_t *,
		    char **);
int		 binding_chord(const struct swm_binding *, char *, size_t);
void		 setup_keybindings(void);
void		 setup_btnbindings(void);
void		 clear_bindings(void);
void		 clear_keybindings(void);
int		 setconfbinding(uint8_t, const char *, const char *, int,
		    char **);

/* focus.c */
struct swm_win	*get_ws_focus(struct swm_workspace *);
struct swm_win	*get_ws_focus_prev(struct swm_workspace *);
struct swm_win	*get_focus_prev(struct swm_screen *);
struct swm_win	*get_focus_magic(struct swm_win *);
struct swm_win	*get_focus_other(struct swm_win *);
struct swm_win	*ws_modal(struct swm_workspace *);
struct swm_win	*pointer_focus_win(struct swm_win *);
struct swm_win	*win_cycle(struct swm_workspace *, struct swm_win *, bool);
struct swm_win	*win_urgent_next(struct swm_screen *, struct swm_win *, int);
void		 set_focus(struct swm_screen *, struct swm_win *);
void		 set_focus_prev(struct swm_win *);
void		 set_ws_focus(struct swm_workspace *, struct swm_win *);
void		 set_focus_redirect(struct swm_win *);

/* workspace.c */
int		 workspace_cmp(struct swm_workspace *,
		    struct swm_workspace *);
struct swm_workspace *workspace_lookup(struct swm_screen *, int);
struct swm_workspace *workspace_insert(struct swm_screen *, int);
void		 workspace_remove(struct swm_workspace *);
struct swm_workspace *get_workspace(struct swm_screen *, int);
struct swm_workspace	*ws_cycle(struct swm_screen *, struct swm_workspace *,
			    int, bool *);

/* color.c */
int		 color_parse(struct swm_screen *, const char *,
		    struct swm_color *);
void		 setscreencolor(struct swm_screen *, const char *, int, int);
void		 freecolortype(struct swm_screen *, int);
struct swm_color *getcolor(struct swm_screen *, int, int);
char		*getcolorrgb(struct swm_screen *, int, int);
void		 setup_colors(struct swm_screen *);
void		 clear_colors(struct swm_screen *);

/* config.c */
/* A key's vocabulary: the config file's words and their values. */
struct conf_word {
	const char	*word;
	int		 value;
};
#define CONF_WORDS(t)	(t), sizeof(t) / sizeof((t)[0])
extern const struct conf_word conf_bar_justify[3], conf_focus_close[5],
    conf_focus_default[2], conf_fullscreen_unfocus[7],
    conf_maximized_unfocus[7], conf_spawn_position[4],
    conf_uniconify_order[3];
int		 conf_word_value(const struct conf_word *, size_t,
		    const char *, int *, char **);
const char	*conf_word_name(const struct conf_word *, size_t, int);
bool		 isxlfd(const char *);
char		*argsep(char **);
char		*expand_tilde(const char *);
char		*unescape_value(const char *);
void		 spawn_insert(const char *, const char *, unsigned int);
void		 spawn_remove(struct spawn_prog *);
void		 spawn_exec(char **, unsigned int) __attribute__((noreturn));
unsigned int	 spawn_child_flags(unsigned int);
void		 clear_spawns(void);
struct spawn_prog *spawn_find(const char *);
int		 spawn_expand(struct swm_region *, struct spawn_prog *,
		    char ***);
void		 setspawn(const char *, const char *, unsigned int);
int		 parse_workspace_indicator(const char *, uint32_t *, char **);
int		 setlayoutorder(const char *, char **);
void		 setup_defaults(struct swm_ctx *);
void		 spawn_env_apply(void);
void		 layout_order_reset(void);
int		 setconfvalue(uint8_t, const char *, const char *, int,
		    char **);
int		 setconfmodkey(uint8_t, const char *, const char *, int,
		    char **);
int		 setconffocusmode(uint8_t, const char *, const char *, int,
		    char **);
int		 setconfspawn(uint8_t, const char *, const char *, int,
		    char **);
int		 setconfspawnflags(uint8_t, const char *, const char *, int,
		    char **);

/* bar_fmt.c */
void		 bar_window_state(char *, size_t, struct swm_win *);
void		 bar_workspace_indicator(char *, size_t, struct swm_region *);
void		 bar_urgent(struct swm_screen *, char *, size_t);
void		 bar_fmt(const char *, char *, struct swm_region *, size_t);
void		 bar_fmt_expand(char *, size_t);
void		 bar_replace(char *, char *, struct swm_region *, size_t);
void		 bar_replace_action(char *, char *, struct swm_region *, size_t);
void		 bar_split_format(char *);
struct bar_section *bar_get_sections(int *);
void		 bar_expand_format(struct swm_region *);
void		 bar_layout_sections(int);
void		 bar_version_toggle(const char *, const char *, const char *);

enum bar_focus {
	BAR_FOCUS_FREE,
	BAR_FOCUS_NORMAL,
	BAR_FOCUS_UNFOCUSED,
};
enum bar_focus	 bar_focus_state(struct swm_region *);

/* Inline predicates */
/* Globals */
extern struct swm_action		actions[];
extern struct swm_binding_tree		bindings;
extern struct swm_quirk_list		quirks;
extern struct spawn_list		spawns;
extern unsigned int			spawn_flags;
extern char				**spawn_env;
extern int				nspawn_env;
extern struct config_option		configopt[];
extern const int			configopt_count;

/* swm.c's globals: the configuration conf_load and setup_defaults write. */
extern int		border_width;
extern int		region_padding;
extern int		tile_gap;
extern bool		disable_border;
extern bool		disable_border_always;
extern bool		disable_padding;
extern bool		disable_padding_always;
extern bool		allow_hotplug;
extern bool		guru_grab;
extern bool		boot_log;
extern int		dom0_net;
extern bool		bar_enabled;
extern int		bar_height;
extern bool		bar_at_bottom;
extern int		bar_border_width;
extern int		bar_padding_horizontal;
extern int		bar_padding_vertical;
extern int		bar_justify;
extern int		bar_workspace_limit;
extern bool		bar_action_expand;
extern bool		stack_enabled;
extern bool		clock_enabled;
extern bool		iconic_enabled;
extern bool		urgent_enabled;
extern bool		urgent_collapse;
extern bool		window_class_enabled;
extern bool		window_instance_enabled;
extern bool		window_name_enabled;
extern bool		center_adaptive;
extern bool		center_autobalance;
extern bool		center_noautostack;
extern bool		center_nowrap;
extern double		dialog_ratio;
extern bool		click_to_raise;
extern uint32_t	workspace_indicator;
extern int		workspace_limit;
extern gid_t		share_gid;
extern bool		workspace_autorotate;
extern bool		workspace_clamp;
extern unsigned int	focus_mode;
extern int		focus_close;
extern bool		focus_close_wrap;
extern int		focus_default;
extern int		spawn_position;
extern int		uniconify_order;
extern bool		warp_focus;
extern bool		warp_pointer;
extern int		fullscreen_unfocus;
extern bool		fullscreen_hide_other;
extern int		maximized_unfocus;
extern bool		maximize_hide_bar;
extern bool		maximize_hide_other;
extern bool		max_layout_maximize;
extern int		boundary_width;
extern int		snap_range;
extern int		term_width;
extern int		move_step;
extern int		resize_step;
extern bool		cycle_empty;
extern bool		cycle_visible;
extern bool		verbose_layout;
extern uint16_t	mod_key;
extern uint32_t	cancel_key;
extern char		*bar_format;
extern char		*share_dir;
extern char		*bar_fonts;
extern char		*bar_fontname_pua;
extern char		*clock_format;
extern char		*workspace_mark_current;
extern char		*workspace_mark_current_suffix;
extern char		*workspace_mark_urgent;
extern char		*workspace_mark_urgent_suffix;
extern char		*workspace_mark_active;
extern char		*workspace_mark_active_suffix;
extern char		*workspace_mark_empty;
extern char		*workspace_mark_empty_suffix;
extern char		*focus_mark_none;
extern char		*focus_mark_normal;
extern char		*focus_mark_floating;
extern char		*focus_mark_free;
extern char		*focus_mark_maximized;
extern char		*stack_mark_floating;
extern char		*stack_mark_max;
extern char		*stack_mark_vertical;
extern char		*stack_mark_vertical_flip;
extern char		*stack_mark_vertical_center;
extern char		*stack_mark_vertical_center_flip;
extern char		*stack_mark_horizontal;
extern char		*stack_mark_horizontal_flip;
extern char		*stack_mark_horizontal_center;
extern char		*stack_mark_horizontal_center_flip;
extern size_t		stack_mark_maxlen;
extern char		bar_ext[SWM_BAR_MAX];
extern char		bar_vertext[SWM_BAR_MAX];
extern char		*bar_argv[];
extern int		font_adjusted;
extern struct swm_layout	*layout_order[SWM_STACK_COUNT];
extern int			 layout_order_count;
extern struct swm_layout	layouts[SWM_STACK_COUNT];
extern struct swm_ctx		*ctx;

static inline bool
rg_root(struct swm_region *r)
{
	return (r && r->s->r == r);
}

static inline bool
ws_root(struct swm_workspace *ws)
{
	return (ws && ws->s->r->ws == ws);
}

static inline bool
follow_mode(unsigned int type)
{
	return (focus_mode & type);
}

static inline bool
win_noinput(struct swm_win *win)
{
	return (!win->accepts_focus && !win->take_focus);
}

static inline bool
win_urgent(struct swm_win *win)
{
	return (!(win->quirks & SWM_Q_IGNOREURGENT) &&
	    (win->urgent || DEMANDS_ATTENTION(win)));
}


int		conf_set(const char *, const char *, uint8_t, const char *,
		    char **);
int		conf_load(const char *);
int		conf_load_fp(FILE *, const char *);
char		*scan_config(void);

/*
 * Backend-provided callbacks.  Each backend (x11, wayland, web) and
 * test stubs must implement these.  Prototypes here so both callers
 * (config.c, keybind.c) and implementors compile with
 * -Wmissing-prototypes.
 */
uint32_t	get_string_keysym(const char *);
/*
 * The inverse: keysym ks's name ("Return", "j", "F1") into buf; 0, or -1 for
 * none (F1's chords, binding_chord).
 */
int		get_keysym_string(uint32_t, char *, size_t);
int		setconfcolor(uint8_t, const char *, const char *, int,
		    char **);
int		setconfcolorlist(uint8_t, const char *, const char *, int,
		    char **);
int		setconfregion(uint8_t, const char *, const char *, int,
		    char **);
int		setconfsession(uint8_t, const char *, const char *, int,
		    char **);
/* The key that ends a search, a grab: cancel_key's keysym. */
extern uint32_t	cancel_key;
/*
 * The autorun lines, each to spawn(ws, argv), once the backend can
 * spawn: swm-x11 right after the parse, swm-wl once its display is up.
 */
void		autorun_run(void (*)(int, char **));
/*
 * Has this process applied its configuration before?  Then a parse is a
 * reload or a restart, and the keys that act once (autorun, layout,
 * workspace names) keep what is running.  Each backend answers the way
 * it restarts: swm-x11 re-execs, so only its environment crosses, and it
 * reads the SWM_STARTED it set at its start (a reload in place finds it
 * set too); swm-wl reloads in place and never re-execs, so it keeps a
 * flag and never writes its environment.
 */
int		swm_started(void);

/*
 * The backend's: what libswm asks of the display as it changes state,
 * each defined by every program that links libswm.
 */
/* A window's stacking layer may have changed (swm-x11 caches it). */
void	update_win_layer(struct swm_win *);
/* A window iconified: off the screen; true when it was on it. */
bool	unmap_window(struct swm_win *);
/* A window's frame drawn again: its border's color is its state's. */
void	draw_frame(struct swm_win *);
/*
 * workspace_limit or a workspace's name changed: swm-x11 publishes the
 * count and the names (EWMH), which spectrwm's handlers for the two
 * keys publish.
 */
void	update_workspaces(struct swm_screen *);
/*
 * A color name, from the backend's own database (swm-x11: the
 * server's), or color_name_lookup's, libswm's table.  Nonzero when the
 * name is unknown.
 */
int	color_lookup(struct swm_screen *, const char *, struct swm_color *);
int	color_name_lookup(const char *, struct swm_color *);
/* The screen's pixel for a color; nonzero when it has none. */
int	color_pixel(struct swm_screen *, struct swm_color *);
/*
 * A color slot as the backend's menu program takes it on its command
 * line (swm-wl: RRGGBB for wmenu; getcolorrgb's rgb:rrrr/gggg/bbbb
 * otherwise), and the bar's font the same way (bar_fonts as configured
 * otherwise); malloc'd.
 */
char	*spawn_color(struct swm_screen *, int);
char	*spawn_font(void);

/* session_cfg.c — session config helpers. */
struct swm_session	*session_lookup(struct swm_screen *, const char *);
struct swm_session	*session_find_or_create(struct swm_screen *,
			    const char *, char **);
int			 setconfwssession(uint8_t, const char *, const char *,
			    int, char **);
int			 setconfviewer(uint8_t, const char *, const char *, int,
			    char **);
const char		*viewer_pick(struct swm_screen *, const char *type);
int			 setconfsessiondefault(uint8_t, const char *,
			    const char *, int, char **);
struct swm_session	*ws_spawn_session(struct swm_workspace *);
void			 session_cfg_init(struct swm_screen *);
void			 session_cfg_cleanup(struct swm_screen *);
void			 session_cfg_reload_reset(struct swm_screen *);

/*
 * Clip a window rect (*x,*y,*w,*h) to the [0,fw)x[0,fh) frame bounds,
 * in place.  Returns 1 if a non-empty overlap remains (the rect now
 * describes it), 0 if the rect lies entirely outside the frame.  Used
 * to slice a session's composited frame into per-window buffers: show
 * the part that fits rather than skip the whole window when geometry
 * and frame size disagree (e.g. a workspace/output/bar change the guest
 * has not repainted for yet).
 */
int			 swm_frame_clip(int *x, int *y, int *w, int *h,
			    int fw, int fh);

/* layout.c stacker functions — used as function pointers in layouts[]. */
void		fancy_stacker(struct swm_workspace *);
void		plain_stacker(struct swm_workspace *);

#endif /* _SWM_INTERNAL_H_ */
