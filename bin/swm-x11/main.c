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
 * X11/XCB backend entry point for libswm.
 *
 * This file contains main(), the event loop, signal handling,
 * and the setup/teardown sequence.  It calls swm_init() to
 * initialize the platform-agnostic library and then drives
 * the XCB event loop.
 */

#include "x11.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <paths.h>
#include <locale.h>
#include <poll.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <X11/Xcursor/Xcursor.h>
#include <X11/cursorfont.h>

#ifdef HAVE_XCB_UTIL
#include <xcb/xcb_event.h>
#else
#define XCB_EVENT_RESPONSE_TYPE(e)	((e)->response_type & ~0x80)
#define XCB_EVENT_SENT(e)		(((e)->response_type & 0x80) != 0)
#endif

#ifndef SWM_NAME
#define SWM_NAME	"scrotwmos"
#endif
#ifndef SWM_VERSION
#error "SWM_VERSION: the Makefile sets it from release/VERSION"
#endif

#ifdef SWM_BUILDSTR
const char	*buildstr = SWM_BUILDSTR;
#else
const char	*buildstr = SWM_VERSION;
#endif

/* --- Font / bar macros --------------------------------------------------- */

#define SWM_BAR_FONTS		"-*-terminus-medium-*-*-*-12-*-*-*-*-*-*-*,"	\
				"-*-profont-*-*-*-*-12-*-*-*-*-*-*-*,"		\
				"-*-times-medium-r-*-*-12-*-*-*-*-*-*-*,"	\
				"-misc-fixed-medium-r-*-*-12-*-*-*-*-*-*-*,"	\
				"-*-*-*-r-*-*-*-*-*-*-*-*-*-*"
#define SWM_BAR_FONTS_FALLBACK	"-*-fixed-*-r-*-*-*-*-*-*-*-*-*-*,"		\
				"-*-*-*-*-*-r-*-*-*-*-*-*-*-*,"		\
				"-*-*-*-*-*-*-*-*-*-*-*-*-*-*"

#define SWM_TO_XRENDER_COLOR(sc, xrc) do {				\
	(xrc).red = (sc).r;						\
	(xrc).green = (sc).g;						\
	(xrc).blue = (sc).b;						\
	(xrc).alpha = (sc).a;						\
} while (0)

/* --- Globals ------------------------------------------------------------- */

Display			*display;
xcb_connection_t	*conn;
xcb_key_symbols_t	*syms = NULL;

xcb_atom_t		a_state;
xcb_atom_t		a_change_state;
xcb_atom_t		a_prot;
xcb_atom_t		a_delete;
xcb_atom_t		a_net_frame_extents;
xcb_atom_t		a_net_wm_check;
xcb_atom_t		a_net_wm_pid;
xcb_atom_t		a_net_supported;
xcb_atom_t		a_takefocus;
xcb_atom_t		a_utf8_string;
xcb_atom_t		a_swm_pid;
xcb_atom_t		a_swm_ws;

xcb_timestamp_t		event_time = 0;
xcb_window_t		pointer_window = XCB_WINDOW_NONE;
unsigned int		numlockmask = 0;

volatile sig_atomic_t	running = 1;
volatile sig_atomic_t	restart_wm = 0;
volatile sig_atomic_t	reload_conf = 0;

bool			randr_support = false;
bool			randr_scan = false;
int			randr_eventbase;
bool			xinput2_support = false;
int			xinput2_opcode;
bool			xinput2_raw = false;

int			outputs = 0;
int			num_screens = 0;
struct x11_screen	*screens;

struct ewmh_hint	ewmh[SWM_EWMH_HINT_MAX] = {
	/* must be in same order as in the enum */
	{"_NET_ACTIVE_WINDOW", XCB_ATOM_NONE},
	{"_NET_CLIENT_LIST", XCB_ATOM_NONE},
	{"_NET_CLIENT_LIST_STACKING", XCB_ATOM_NONE},
	{"_NET_CLOSE_WINDOW", XCB_ATOM_NONE},
	{"_NET_CURRENT_DESKTOP", XCB_ATOM_NONE},
	{"_NET_DESKTOP_GEOMETRY", XCB_ATOM_NONE},
	{"_NET_DESKTOP_NAMES", XCB_ATOM_NONE},
	{"_NET_DESKTOP_VIEWPORT", XCB_ATOM_NONE},
	{"_NET_MOVERESIZE_WINDOW", XCB_ATOM_NONE},
	{"_NET_NUMBER_OF_DESKTOPS", XCB_ATOM_NONE},
	{"_NET_REQUEST_FRAME_EXTENTS", XCB_ATOM_NONE},
	{"_NET_RESTACK_WINDOW", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_MOVE", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_RESIZE", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_MINIMIZE", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_MAXIMIZE_HORZ", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_MAXIMIZE_VERT", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_FULLSCREEN", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_CHANGE_DESKTOP", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_CLOSE", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_ABOVE", XCB_ATOM_NONE},
	{"_NET_WM_ACTION_BELOW", XCB_ATOM_NONE},
	{"_NET_WM_ALLOWED_ACTIONS", XCB_ATOM_NONE},
	{"_NET_WM_DESKTOP", XCB_ATOM_NONE},
	{"_NET_WM_FULL_PLACEMENT", XCB_ATOM_NONE},
	{"_NET_WM_MOVERESIZE", XCB_ATOM_NONE},
	{"_NET_WM_NAME", XCB_ATOM_NONE},
	{"_NET_WM_STATE", XCB_ATOM_NONE},
	{"_NET_WM_STATE_MAXIMIZED_VERT", XCB_ATOM_NONE},
	{"_NET_WM_STATE_MAXIMIZED_HORZ", XCB_ATOM_NONE},
	{"_NET_WM_STATE_SKIP_TASKBAR", XCB_ATOM_NONE},
	{"_NET_WM_STATE_SKIP_PAGER", XCB_ATOM_NONE},
	{"_NET_WM_STATE_HIDDEN", XCB_ATOM_NONE},
	{"_NET_WM_STATE_FULLSCREEN", XCB_ATOM_NONE},
	{"_NET_WM_STATE_ABOVE", XCB_ATOM_NONE},
	{"_NET_WM_STATE_BELOW", XCB_ATOM_NONE},
	{"_NET_WM_STATE_DEMANDS_ATTENTION", XCB_ATOM_NONE},
	{"_NET_WM_STATE_FOCUSED", XCB_ATOM_NONE},
	{"_NET_WM_STRUT", XCB_ATOM_NONE},
	{"_NET_WM_STRUT_PARTIAL", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_DESKTOP", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_DOCK", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_TOOLBAR", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_MENU", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_UTILITY", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_SPLASH", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_DIALOG", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_POPUP_MENU", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_TOOLTIP", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_NOTIFICATION", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_COMBO", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_DND", XCB_ATOM_NONE},
	{"_NET_WM_WINDOW_TYPE_NORMAL", XCB_ATOM_NONE},
	{"_NET_WORKAREA", XCB_ATOM_NONE},
	{"_SWM_WM_STATE_MANUAL", XCB_ATOM_NONE},
};

struct pid_list		pidlist = TAILQ_HEAD_INITIALIZER(pidlist);
struct search_winlist	search_wl = TAILQ_HEAD_INITIALIZER(search_wl);
struct swm_region	*search_r;

char			**start_argv;
char			*conf_file = NULL;
bool			conf_file_user = false;

/* Config globals live in libswm/swm.c — see extern decls in x11.h. */
bool			bar_extra = false;

/* Debug/search globals. */
bool			debug_enabled = false;
volatile sig_atomic_t	search_resp = 0;
int			search_resp_action = 0;
pid_t			searchpid = 0;
int			select_list_pipe[2];

/* --- Cursors ------------------------------------------------------------- */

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
	const char	*name;		/* Name used by Xcursor. */
	uint8_t		cf_char;	/* cursorfont index. */
	xcb_cursor_t	cid;
} cursors[XC_MAX] = {
	{"fleur", XC_fleur, XCB_CURSOR_NONE},
	{"bottom_left_corner", XC_bottom_left_corner, XCB_CURSOR_NONE},
	{"bottom_right_corner", XC_bottom_right_corner, XCB_CURSOR_NONE},
	{"bottom_side", XC_bottom_side, XCB_CURSOR_NONE},
	{"left_ptr", XC_left_ptr, XCB_CURSOR_NONE},
	{"left_side", XC_left_side, XCB_CURSOR_NONE},
	{"right_side", XC_right_side, XCB_CURSOR_NONE},
	{"sizing", XC_sizing, XCB_CURSOR_NONE},
	{"top_left_corner", XC_top_left_corner, XCB_CURSOR_NONE},
	{"top_right_corner", XC_top_right_corner, XCB_CURSOR_NONE},
	{"top_side", XC_top_side, XCB_CURSOR_NONE},
};

/* --- Bar runtime state --------------------------------------------------- */

/* These are needed by bar/font code; move to x11_bar.c later. */
char		**bar_fontnames = NULL;
int		num_xftfonts = 0;
int		font_pua_index = 0;
XFontSet	bar_fs = NULL;
bool		bar_font_legacy = false;
XFontSetExtents	*bar_fs_extents = NULL;

/* Defined in libswm/swm.c, needed by fontset_init/xft_init. */
extern int	bar_padding_vertical;
int		select_resp_pipe[2];
char		*startup_exception = NULL;

/* Bar section array — needed by bar_draw / bar_update. */
void		*bsect = NULL;

struct swm_ctx	*ctx;

/* What libswm asks of this backend as it changes state. */
static struct swm_backend_ops	x11_ops = {
	.update_win_layer = update_win_layer,
	.update_workspaces = ewmh_update_workspaces,
};

/* --- Signal handler ------------------------------------------------------ */

static void
sighdlr(int sig)
{
	int	saved_errno, status;
	pid_t	pid;

	saved_errno = errno;

	switch (sig) {
	case SIGCHLD:
		while ((pid = waitpid(WAIT_ANY, &status, WNOHANG)) != 0) {
			if (pid == -1) {
				if (errno == EINTR)
					continue;
				if (errno != ECHILD)
					warn("sighdlr: waitpid");
				break;
			}
			if (pid == searchpid)
				search_resp = 1;

			if (WIFEXITED(status)) {
				if (WEXITSTATUS(status) != 0)
					warnx("sighdlr: child exit "
					    "status: %d",
					    WEXITSTATUS(status));
			} else
				warnx("sighdlr: child is terminated "
				    "abnormally");
		}
		break;
	case SIGHUP:
		restart_wm = 1;
		break;
	case SIGINT:
	case SIGTERM:
	case SIGQUIT:
		running = 0;
		break;
	case SIGUSR1:
		reload_conf = 1;
		break;
	}

	errno = saved_errno;
}

/* --- X event helpers ----------------------------------------------------- */

/*
 * get_next_event: wrapper that handles xcb errors inline.
 * When blocking is true, waits for the next event (xcb_wait_for_event).
 * When false, polls without blocking (xcb_poll_for_event).
 */
/*
 * Event queue for put_back_event() — allows peeking at the next event
 * (e.g. for auto-repeat detection) and pushing it back.
 */
struct event {
	STAILQ_ENTRY(event)	entry;
	xcb_generic_event_t	*ev;
};
STAILQ_HEAD(event_list, event);
static struct event_list events = STAILQ_HEAD_INITIALIZER(events);

xcb_generic_event_t *
get_next_event(bool blocking)
{
	struct event		*ep;
	xcb_generic_event_t	*evt;

	/* Try queue first. */
	if ((ep = STAILQ_FIRST(&events))) {
		evt = ep->ev;
		STAILQ_REMOVE_HEAD(&events, entry);
		free(ep);
	} else if (blocking)
		evt = xcb_wait_for_event(conn);
	else
		evt = xcb_poll_for_event(conn);

	return (evt);
}

void
put_back_event(xcb_generic_event_t *evt)
{
	struct event	*ep;
	if ((ep = malloc(sizeof(*ep))) == NULL)
		err(1, "put_back_event: malloc");
	ep->ev = evt;
	STAILQ_INSERT_HEAD(&events, ep, entry);
}

void
flush(void)
{
	xcb_generic_event_t	*e;
	static bool		flushing = false;

	/* Ensure all pending requests have been processed. */
	xcb_aux_sync(conn);

	/* If called recursively via below loop, only sync. */
	if (flushing)
		return;

	flushing = true;
	while ((e = get_next_event(false))) {
		switch (XCB_EVENT_RESPONSE_TYPE(e)) {
		case XCB_ENTER_NOTIFY:
			event_time =
			    ((xcb_enter_notify_event_t *)e)->time;
			pointer_window =
			    ((xcb_enter_notify_event_t *)e)->event;
			DNPRINTF(SWM_D_EVENT, "flush: pointer_window: "
			    "%#x\n", pointer_window);
			break;
		case XCB_MOTION_NOTIFY:
			event_time =
			    ((xcb_motion_notify_event_t *)e)->time;
			break;
		default:
			event_handle(e);
		}
		free(e);
	}
	flushing = false;
}

/* --- Event dispatch ------------------------------------------------------ */

void
event_error(xcb_generic_error_t *e)
{
	(void)e;
	DNPRINTF(SWM_D_EVENT, "error %u from request %u, seq %u\n",
	    e->error_code, e->major_code, e->sequence);
}

/* Forward declarations for event handlers (in x11_manage.c, x11_hid.c, etc.) */
static void	motionnotify(xcb_motion_notify_event_t *);
static void	enternotify(xcb_enter_notify_event_t *);
static void	leavenotify(xcb_leave_notify_event_t *);
static void	focusin(xcb_focus_in_event_t *);
static void	focusout(xcb_focus_out_event_t *);
static void	expose(xcb_expose_event_t *);
static void	destroynotify(xcb_destroy_notify_event_t *);
static void	unmapnotify(xcb_unmap_notify_event_t *);
static void	mapnotify(xcb_map_notify_event_t *);
static void	maprequest(xcb_map_request_event_t *);
static void	reparentnotify(xcb_reparent_notify_event_t *);
static void	configurenotify(xcb_configure_notify_event_t *);
static void	configurerequest(xcb_configure_request_event_t *);
static void	propertynotify(xcb_property_notify_event_t *);
static void	mappingnotify(xcb_mapping_notify_event_t *);

void
clientmessage(xcb_client_message_event_t *);

void
event_handle(xcb_generic_event_t *evt)
{
	uint8_t	type = XCB_EVENT_RESPONSE_TYPE(evt);

	DNPRINTF(SWM_D_EVENT, "event type %d, seq %u\n",
	    type, evt->sequence);

	if (type <= XCB_MAPPING_NOTIFY) {
		switch (type) {
#define EVENT(type, callback) case type: callback((void *)evt); return
		EVENT(0, event_error);
		EVENT(XCB_KEY_PRESS, keypress);
		EVENT(XCB_KEY_RELEASE, keyrelease);
		EVENT(XCB_BUTTON_PRESS, buttonpress);
		EVENT(XCB_BUTTON_RELEASE, buttonrelease);
		EVENT(XCB_MOTION_NOTIFY, motionnotify);
		EVENT(XCB_ENTER_NOTIFY, enternotify);
		EVENT(XCB_LEAVE_NOTIFY, leavenotify);
		EVENT(XCB_FOCUS_IN, focusin);
		EVENT(XCB_FOCUS_OUT, focusout);
		EVENT(XCB_EXPOSE, expose);
		EVENT(XCB_DESTROY_NOTIFY, destroynotify);
		EVENT(XCB_UNMAP_NOTIFY, unmapnotify);
		EVENT(XCB_MAP_NOTIFY, mapnotify);
		EVENT(XCB_MAP_REQUEST, maprequest);
		EVENT(XCB_REPARENT_NOTIFY, reparentnotify);
		EVENT(XCB_CONFIGURE_NOTIFY, configurenotify);
		EVENT(XCB_CONFIGURE_REQUEST, configurerequest);
		EVENT(XCB_PROPERTY_NOTIFY, propertynotify);
		EVENT(XCB_CLIENT_MESSAGE, clientmessage);
		EVENT(XCB_MAPPING_NOTIFY, mappingnotify);
#undef EVENT
		}
	} else if (randr_support &&
	    (type - randr_eventbase) == XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
		screenchange((void *)evt);
	}
}

/* --- Setup helpers ------------------------------------------------------- */

static int
enable_wm(void)
{
	int			 nscr, i;
	xcb_screen_iterator_t	 iter;
	uint32_t		 val;
	xcb_void_cookie_t	 ck;
	xcb_generic_error_t	*error;

	nscr = get_screen_count();
	iter = xcb_setup_roots_iterator(xcb_get_setup(conn));
	for (i = 0; i < nscr; i++) {
		val = XCB_EVENT_MASK_ENTER_WINDOW |
		    XCB_EVENT_MASK_LEAVE_WINDOW |
		    XCB_EVENT_MASK_POINTER_MOTION |
		    XCB_EVENT_MASK_POINTER_MOTION_HINT |
		    XCB_EVENT_MASK_STRUCTURE_NOTIFY |
		    XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
		    XCB_EVENT_MASK_FOCUS_CHANGE |
		    XCB_EVENT_MASK_PROPERTY_CHANGE;

		ck = xcb_change_window_attributes_checked(conn,
		    iter.data->root, XCB_CW_EVENT_MASK, &val);
		if ((error = xcb_request_check(conn, ck))) {
			free(error);
			return (1);	/* Another WM is running. */
		}
		xcb_screen_next(&iter);
	}
	return (0);
}

/*
 * Forward declarations for the setup/teardown functions defined further
 * down in this file.
 *
 * setup_extensions() and setup_screens() have been extracted into
 * x11_randr.c and are declared (non-static) in x11.h — no local
 * forward declaration needed for them here.
 */
static void	setup_globals(void);
/* ewmh_setup() is in x11_ewmh.c (non-static, declared in x11.h) */
static void	setup_spawn(void);
static void	setup_marks(void);
static void	setup_fonts(void);
static void	validate_spawns(void);
static void	setup_focus(void);
static void	cursors_load(void);
static void	shutdown_cleanup(void);
/* update_bars, update_layout, refresh_strut: non-static (called from x11_action.c) */
static void	search_do_resp(void);

/* --- Usage --------------------------------------------------------------- */

static void
usage(void)
{
	fprintf(stderr,
	    "usage: swm-x11 [-c file] [-d] [-v]\n"
	    "        -c FILE        load configuration file\n"
	    "        -d             enable debug mode and logging to stderr\n"
	    "        -v             display version information and exit\n");
	exit(1);
}

/* --- main() -------------------------------------------------------------- */

int
main(int argc, char *argv[])
{
	struct pollfd		pfd[2];
	struct sigaction	sact;
	struct swm_region	*r;
	xcb_generic_event_t	*evt;
	xcb_mapping_notify_event_t *mne;
	int			ch, i, num_readable;
	bool			stdin_ready = false;

	while ((ch = getopt(argc, argv, "c:dhv")) != -1) {
		switch (ch) {
		case 'c':
			if ((conf_file = strdup(optarg)) == NULL)
				err(1, "strdup");
			conf_file_user = true;
			break;
		case 'd':
			swm_debug = SWM_D_ALL;
			break;
		case 'v':
			fprintf(stderr, SWM_NAME " %s Build: %s\n",
			    SWM_VERSION, buildstr);
			exit(1);
			break;
		default:
			usage();
		}
	}

	start_argv = argv;
	warnx("Welcome to " SWM_NAME " V%s Build: %s", SWM_VERSION, buildstr);
	if (setlocale(LC_CTYPE, "") == NULL || setlocale(LC_TIME, "") == NULL)
		warnx("no locale support");

	/* Signal handling. */
	memset(&sact, 0, sizeof(sact));
	sigemptyset(&sact.sa_mask);
	sact.sa_flags = 0;
	sact.sa_handler = sighdlr;
	sigaction(SIGINT, &sact, NULL);
	sigaction(SIGQUIT, &sact, NULL);
	sigaction(SIGTERM, &sact, NULL);
	sigaction(SIGHUP, &sact, NULL);
	sigaction(SIGUSR1, &sact, NULL);

	sact.sa_handler = sighdlr;
	sact.sa_flags = SA_NOCLDSTOP;
	sigaction(SIGCHLD, &sact, NULL);

	signal(SIGPIPE, SIG_IGN);

	/* Open X display and get XCB connection. */
	if ((display = XOpenDisplay(0)) == NULL)
		errx(1, "unable to open display");

	conn = XGetXCBConnection(display);
	if (xcb_connection_has_error(conn))
		errx(1, "unable to get XCB connection");

	XSetEventQueueOwner(display, XCBOwnsEventQueue);

	xcb_prefetch_extension_data(conn, &xcb_randr_id);

	xcb_grab_server(conn);
	xcb_aux_sync(conn);

	/* Flush the event queue. */
	while ((evt = get_next_event(false))) {
		switch (XCB_EVENT_RESPONSE_TYPE(evt)) {
		case XCB_MAPPING_NOTIFY:
			mne = (xcb_mapping_notify_event_t *)evt;
			if (mne->request == XCB_MAPPING_KEYBOARD)
				if (syms != NULL)
					xcb_refresh_keyboard_mapping(syms, mne);
			break;
		case 0:
			if (swm_debug & SWM_D_EVENT)
				event_handle(evt);
			break;
		}
		free(evt);
	}

	if (enable_wm())
		errx(1, "another window manager is currently running");

	cursors_load();
	XFlush(display);
	xcb_aux_sync(conn);

	/*
	 * Initialize libswm.
	 *
	 * swm_init() sets config defaults, installs default keybindings,
	 * button bindings, and quirks via the library.
	 */
	ctx = swm_init(&x11_ops, NULL, NULL);

	/* Backend-specific setup. */
	setup_globals();
	setup_extensions();
	setup_screens();
	/* Before the config, as spectrwm: its names are published to X. */
	for (i = 0; i < num_screens; i++)
		ewmh_setup(&screens[i].base);
	setup_spawn();

	/* Load config file. */
	if (conf_file == NULL)
		conf_file = scan_config();
	/*
	 * The same rule the Wayland backend starts under: a line that
	 * did not parse is a rule the operator wrote and this did not
	 * take, so nothing starts on half a configuration.  The parse
	 * stops at that line and says which it was.  A file that is
	 * simply absent is not an error and never gets here --
	 * scan_config returns NULL for one -- but a file named with -c
	 * and not there does, and that is the operator naming something
	 * that is not, which is the same mistake.
	 *
	 * On a restart it is not the same rule, because it is not the
	 * same act.  MOD+q is restart, and restart() has already
	 * unmapped every managed window before it re-execs; refusing
	 * here would leave a live X session with no window manager, no
	 * binding to start one, and every client unmapped -- and from
	 * an .xinitrc that runs the WM as the session leader, the
	 * server exits with us and takes the user's work.  Refusing a
	 * cold start costs a start.  Refusing a restart destroys a
	 * session that was working a moment ago.  So a restart comes
	 * up on what parsed and says why.
	 *
	 * SWM_RESTART answers it, and only it.  restart() sets it for
	 * both flavours and it is unset a few lines below, before any
	 * child could inherit it.  SWM_STARTED is not the question: it
	 * is exported to everything the session ever spawns, so a
	 * compositor a user starts from a terminal inside that session
	 * would read its own cold start as a restart and skip the
	 * refusal entirely.
	 */
	if (conf_file && conf_load(conf_file) != 0) {
		if (getenv("SWM_RESTART") == NULL)
			errx(1, "refusing to start on a configuration that "
			    "did not parse");
		warnx("the configuration did not parse; restarting on the "
		    "defaults and what parsed before the bad line");
	}

	setup_marks();
	setup_fonts();
	validate_spawns();

	if (getenv("SWM_STARTED") == NULL)
		setenv("SWM_STARTED", "YES", 1);

	if (getenv("SWM_RESTART"))
		unsetenv("SWM_RESTART");

	/* Setup bars on all regions. */
	for (i = 0; i < num_screens; i++)
		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			bar_setup(r);

#ifdef __OpenBSD__
	if (unveil("/", "rx") == -1)
		err(1, "unveil /");
	if (unveil(_PATH_DEVNULL, "rw") == -1)
		err(1, "unveil %s", _PATH_DEVNULL);
	if (unveil(NULL, NULL) == -1)
		err(1, "unveil lock");

	if (pledge("stdio rpath wpath proc exec", NULL) == -1)
		err(1, "pledge");
#endif

	/* Manage existing windows. */
	grab_windows();

	for (i = 0; i < num_screens; i++) {
		grabkeys(&screens[i].base);
		grabbuttons(&screens[i].base);
	}

	/* Stack all regions to trigger mapping. */
	for (i = 0; i < num_screens; i++) {
		refresh_stack(&screens[i].base);
		update_stacking(&screens[i].base);
		refresh_strut(&screens[i].base);
		update_layout(&screens[i].base);
		update_mapping(&screens[i].base);
	}

	xcb_ungrab_server(conn);
	flush();
	setup_focus();

	/* --- Event loop -------------------------------------------------- */

	memset(&pfd, 0, sizeof(pfd));
	pfd[0].fd = xcb_get_file_descriptor(conn);
	pfd[0].events = POLLIN;
	pfd[1].fd = STDIN_FILENO;
	pfd[1].events = POLLIN;

	while (running) {
		while ((evt = get_next_event(false))) {
			if (!running)
				goto done;
			event_handle(evt);
			free(evt);
		}

		if (xcb_connection_has_error(conn))
			goto done;

		if (search_resp) {
			search_do_resp();
			continue;
		}

		num_readable = poll(pfd, bar_extra ? 2 : 1, 1000);
		if (num_readable > 0) {
			if (pfd[0].revents & POLLHUP)
				goto done;

			if (bar_extra) {
				if (pfd[1].revents & POLLIN)
					stdin_ready = true;
				if (pfd[1].revents & POLLHUP)
					bar_extra = false;
			}
		} else if (num_readable == -1) {
			DNPRINTF(SWM_D_MISC, "poll: %s\n", strerror(errno));
		}

		if (restart_wm)
			restart(NULL, NULL, 0);
		if (reload_conf) {
			reload(NULL, NULL, 0);
			reload_conf = 0;
		}

		if (!running)
			goto done;

		if (stdin_ready) {
			stdin_ready = false;
			if (bar_extra_update() == 0)
				continue;
		}

		/* Update bars. */
		for (i = 0; i < num_screens; i++)
			update_bars(&screens[i].base);

		xcb_flush(conn);
	}
done:
	shutdown_cleanup();
	if (ctx != NULL)
		swm_shutdown(ctx);

	return (0);
}

/*
 * --- Event handlers --------------------------------------------------------
 *
 * Extracted from spectrwm.c.  Types adapted per the libswm/x11 split:
 * struct ws_win -> struct swm_win, win->id -> X11_WIN(win)->id,
 * win->frame -> X11_WIN(win)->frame, EWMH_F_* -> SWM_F_*, add_startup_
 * exception() -> warnx().
 */

static void
motionnotify(xcb_motion_notify_event_t *e)
{
	struct swm_screen	*s;
	struct swm_region	*r = NULL;
	struct swm_win		*win = NULL;

	event_time = e->time;

	DNPRINTF(SWM_D_FOCUS, "time: %#x, win (x,y): %#x (%d,%d), "
	    "detail: %u, root (x,y): %#x (%d,%d), child: %#x, "
	    "same_screen_focus: %s, state: %u\n", e->time, e->event,
	    e->event_x, e->event_y, e->detail, e->root, e->root_x, e->root_y,
	    e->child, YESNO(e->same_screen), e->state);

	if (follow_mode(SWM_FOCUS_TYPE_BORDER)) {
		if (pointer_window != XCB_WINDOW_NONE)
			win = get_focus_magic(find_window(pointer_window));
		if (win == NULL && e->event == e->root)
			win = find_win(e->child);
	}

	if (win && !(win->quirks & SWM_Q_NOFOCUSPOINTER))
		focus_win(win->s, win);
	else if (follow_mode(SWM_FOCUS_TYPE_BORDER)) {
		if (pointer_window != XCB_WINDOW_NONE)
			focus_window_region(pointer_window);
		else if ((s = find_screen(e->root)) != NULL) {
			TAILQ_FOREACH(r, &s->rl, entry)
				if (X(r) <= e->root_x &&
				    e->root_x < X(r) + (int32_t)WIDTH(r) &&
				    Y(r) <= e->root_y &&
				    e->root_y < Y(r) + (int32_t)HEIGHT(r))
					break;
			focus_region(r);
		}
	}
	xcb_flush(conn);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
enternotify(xcb_enter_notify_event_t *e)
{
	struct swm_win		*win = NULL;

	event_time = e->time;
	pointer_window = e->event;

	DNPRINTF(SWM_D_FOCUS, "time: %#x, win (x,y): %#x (%d,%d), mode: %u, "
	    "detail: %u, root (x,y): %#x (%d,%d), child: %#x, "
	    "same_screen_focus: %s, state: %u\n", e->time, e->event,
	    e->event_x, e->event_y, e->mode, e->detail, e->root, e->root_x,
	    e->root_y, e->child, YESNO(e->same_screen_focus), e->state);

	if (!follow_mode(SWM_FOCUS_TYPE_BORDER)) {
		DNPRINTF(SWM_D_EVENT, "ignore; manual focus\n");
		return;
	}

	if (e->event == e->root) {
		if (e->child == XCB_WINDOW_NONE &&
		    e->mode == XCB_NOTIFY_MODE_GRAB &&
		    e->detail == XCB_NOTIFY_DETAIL_INFERIOR) {
			DNPRINTF(SWM_D_EVENT, "ignore; grab inferior\n");
			return;
		}
	} else {
		/* Ignore enternotify within managed windows. */
		if (e->detail == XCB_NOTIFY_DETAIL_INFERIOR) {
			DNPRINTF(SWM_D_EVENT, "ignore; enter from inferior\n");
			return;
		}

		win = find_win(e->event);
		if (win && (win->quirks & SWM_Q_NOFOCUSPOINTER)) {
			DNPRINTF(SWM_D_EVENT, "ignore; NOFOCUSPOINTER\n");
			return;
		}

		/* Only handle enternotify on frame. */
		if (win && e->event != X11_WIN(win)->frame &&
		    e->detail == XCB_NOTIFY_DETAIL_ANCESTOR) {
			DNPRINTF(SWM_D_EVENT, "ignore; enter client from "
			    "ancestor\n");
			return;
		}
	}

	if (win && win_free(win)) {
		set_region(get_pointer_region(win->s));
		focus_win(win->s, get_focus_magic(win));
	} else
		focus_window(e->event);
	xcb_flush(conn);
	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
leavenotify(xcb_leave_notify_event_t *e)
{
	event_time = e->time;

	DNPRINTF(SWM_D_FOCUS, "time: %#x, win (x,y): %#x (%d,%d), mode: %u, "
	    "detail: %u, root (x,y): %#x (%d,%d), child: %#x, "
	    "same_screen_focus: %s, state: %u\n", e->time, e->event,
	    e->event_x, e->event_y, e->mode, e->detail, e->root, e->root_x,
	    e->root_y, e->child, YESNO(e->same_screen_focus), e->state);
}

static void
focusin(xcb_focus_in_event_t *e)
{
	struct swm_region	*r;
	struct swm_win		*win, *cfw;
	struct swm_screen	*s = NULL;

	DNPRINTF(SWM_D_EVENT, "win %#x, mode: %u, detail: %u\n",
	    e->event, e->mode, e->detail);

	if (e->detail == XCB_NOTIFY_DETAIL_POINTER ||
	    e->detail == XCB_NOTIFY_DETAIL_VIRTUAL)
		return;

	if (e->mode == XCB_NOTIFY_MODE_GRAB &&
	    e->detail == XCB_NOTIFY_DETAIL_INFERIOR)
		return;

	if (e->mode == XCB_NOTIFY_MODE_WHILE_GRABBED &&
	    e->detail == XCB_NOTIFY_DETAIL_NONLINEAR_VIRTUAL)
		return;

	/* Managed window. */
	if ((win = find_window(e->event))) {
		static xcb_window_t	revert_id = XCB_WINDOW_NONE;
		static int		revert_count;
		struct swm_win		*redirect;

		s = win->s;
		cfw = s->focus;

		/*
		 * A client may set input focus onto a main window
		 * whose transient currently holds focus — GTK juggles
		 * focus around its dialogs this way (Firefox).  The
		 * dialog keeps exclusive focus: re-assert it instead
		 * of accepting the switch.  spectrwm accepts here;
		 * deliberate improvement.  Requiring cfw == redirect
		 * keeps quirked (NOFOCUSONMAP) dialogs, steals made
		 * while an unrelated window was focused, and stale
		 * redirects out of the guard.  A client that fights
		 * the revert wins after a few rounds — a livelock
		 * with a hostile client is worse than losing focus.
		 */
		redirect = get_focus_magic(win);
		if (win_main(win) && redirect != NULL && redirect != win &&
		    cfw == redirect && redirect->mapped &&
		    !HIDDEN(redirect)) {
			/* Budget is per dialog, not per main. */
			if (X11_WIN(redirect)->id != revert_id) {
				revert_id = X11_WIN(redirect)->id;
				revert_count = 0;
			}
			if (revert_count++ < 8) {
				/*
				 * The client focused with a newer
				 * timestamp than our last event; the
				 * revert must carry XCB_CURRENT_TIME
				 * or the server discards it.
				 */
				focus_win(s, redirect);
				focus_win_input(((win_noinput(redirect) &&
				    win_transient(redirect)) ?
				    redirect->main : redirect), true);
				flush();
				DNPRINTF(SWM_D_EVENT,
				    "redirected to transient\n");
				return;
			}
		} else
			revert_id = XCB_WINDOW_NONE;

		/* Ignore if there is a current focus and its unrelated. */
		if (win->mapped && win != cfw &&
		    (cfw == NULL || win_related(win, cfw))) {
			set_focus(s, win);
			set_frame_focused(win, true);
			if (cfw) {
				set_frame_focused(cfw, false);
				draw_frame(cfw);
			}
			draw_frame(win);
			update_stacking(s);
			flush();
		}
	} else {
		/* Redirect focus if needed. */
		r = find_region(e->event);
		if (r)
			s = r->s;
		else
			s = find_screen(e->event);

		if (s && !follow_pointer(s, SWM_FOCUS_TYPE_BORDER)) {
			win = s->focus;
			if (win == NULL && s->r_focus)
				win = get_focus_magic(
				    get_ws_focus(s->r_focus->ws));
			if (win) {
				focus_win_input(win, false);
				set_focus(s, win);
				set_frame_focused(win, true);
				cfw = get_focus_prev(s);
				if (cfw) {
					set_frame_focused(cfw, false);
					draw_frame(cfw);
				}
				draw_frame(win);
				flush();
			}
		}
	}
	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
focusout(xcb_focus_out_event_t *e)
{
	DNPRINTF(SWM_D_EVENT, "win %#x, mode: %u, detail: %u\n",
	    e->event, e->mode, e->detail);
}

static void
expose(xcb_expose_event_t *e)
{
	struct swm_win	*w;
	struct x11_bar	*b;

	DNPRINTF(SWM_D_EVENT, "win %#x, count: %d\n", e->window, e->count);

	if (e->count > 0)
		return;

	if ((b = find_bar(e->window))) {
		bar_draw(b);
		xcb_flush(conn);
	} else if ((w = find_frame(e->window))) {
		draw_frame(w);
		debug_refresh(w);
		xcb_flush(conn);
	}

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
destroynotify(xcb_destroy_notify_event_t *e)
{
	struct swm_win		*win;
	struct swm_workspace	*ws;
	struct swm_screen	*s;
	bool			follow;

	DNPRINTF(SWM_D_EVENT, "win %#x\n", e->window);

	if ((win = find_win(e->window)) == NULL) {
		DNPRINTF(SWM_D_EVENT, "ignore; unmanaged.\n");
		return;
	}

	if (X11_WIN(win)->frame == e->window) {
		DNPRINTF(SWM_D_EVENT, "ignore; frame for win %#x\n",
		    X11_WIN(win)->id);
		X11_WIN(win)->frame = XCB_WINDOW_NONE;
		return;
	}

	s = win->s;
	ws = win->ws;
	X11_WIN(win)->id = XCB_WINDOW_NONE;

	follow = follow_pointer(s, SWM_FOCUS_TYPE_UNMAP);

	if (win == ws->focus)
		ws->focus = get_focus_magic(get_focus_other(win));

	unmanage_window(win);

	if (ws->r) {
		if (refresh_strut(s))
			update_layout(s);
		else
			stack(ws->r);
		update_mapping(s);

		if (!follow) {
			update_focus(s);
			center_pointer(ws->r);
		}
		bar_draw(X11_REGION(ws->r)->bar);

		flush(); /* win can be freed. */
		if (follow) {
			if (pointer_window != XCB_WINDOW_NONE)
				focus_window(pointer_window);
			else if (ws->focus == NULL)
				focus_win(s, get_focus_magic(get_ws_focus(ws)));
		}
	}
	xcb_flush(conn);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
unmapnotify(xcb_unmap_notify_event_t *e)
{
	struct swm_screen	*s;
	struct swm_win		*win, *nfw = NULL;
	struct swm_workspace	*ws;
	bool			follow;

	DNPRINTF(SWM_D_EVENT, "event: %#x, win %#x, from_configure: %u\n",
	    e->event, e->window, e->from_configure);

	if (e->event != e->window) {
		DNPRINTF(SWM_D_EVENT, "ignore; not event window.\n");
		return;
	}

	win = find_win(e->window);
	if (win == NULL || (X11_WIN(win)->id != e->window &&
	    X11_WIN(win)->frame != e->window)) {
		DNPRINTF(SWM_D_EVENT, "ignore; unmanaged.\n");
		return;
	}

	if (win->unmapping > 0) {
		DNPRINTF(SWM_D_EVENT, "ignore; unmapping %d\n", win->unmapping);
		win->unmapping--;
		return;
	}

	s = win->s;
	ws = win->ws;

	follow = follow_pointer(s, SWM_FOCUS_TYPE_UNMAP);

	if (X11_WIN(win)->frame == e->window) {
		DNPRINTF(SWM_D_EVENT, "unexpected unmap of frame; fixing.\n");

		if (win == ws->focus)
			nfw = win;

		xcb_map_window(conn, X11_WIN(win)->frame);
	} else {
		DNPRINTF(SWM_D_EVENT, "unexpected unmap; unmanaging.\n");

		if (win == ws->focus)
			nfw = get_focus_other(win);

		win->mapped = false;

		/* EWMH advises removal of _NET_WM_DESKTOP and _NET_WM_STATE. */
		xcb_delete_property(conn, X11_WIN(win)->id,
		    ewmh[_NET_WM_DESKTOP].atom);
		xcb_delete_property(conn, X11_WIN(win)->id,
		    ewmh[_NET_WM_STATE].atom);
		unmanage_window(win);
	}

	if (!follow && nfw)
		set_focus(s, get_focus_magic(nfw));

	refresh_stack(s);
	update_stacking(s);

	if (ws->r) {
		if (refresh_strut(s))
			update_layout(s);
		else
			stack(ws->r);
		update_mapping(s);

		if (!follow) {
			update_focus(s);
			center_pointer(ws->r);
		}
		bar_draw(X11_REGION(ws->r)->bar);

		flush(); /* win can be freed. */
		if (follow) {
			if (pointer_window != XCB_WINDOW_NONE)
				focus_window(pointer_window);
			else if (ws->focus == NULL && validate_win(nfw) == 0)
				focus_win(s, get_focus_magic(nfw));
		}
	}
	xcb_flush(conn);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
mapnotify(xcb_map_notify_event_t *e)
{
	struct swm_win		*win;

	/*
	 * spectrwm's own gate (spectrwm.c mapnotify): windows are managed
	 * on MapRequest.  Under SWM_D_EVENT the handler runs as spectrwm's
	 * does, manage_window and the debug count of pending maps.
	 */
	if (!(swm_debug & SWM_D_EVENT))
		return;

	DNPRINTF(SWM_D_EVENT, "event: %#x, win %#x, override_redirect: %u\n",
	    e->event, e->window, e->override_redirect);

	if (e->event != e->window) {
		DNPRINTF(SWM_D_EVENT, "not event window.\n");
		return;
	}

	if ((win = manage_window(e->window, NULL, false)) == NULL) {
		DNPRINTF(SWM_D_EVENT, "unmanaged.\n");
		return;
	}

	if (X11_WIN(win)->id != e->window && X11_WIN(win)->frame != e->window) {
		DNPRINTF(SWM_D_EVENT, "unknown window.\n");
		return;
	}

	if (win->mapping > 0) {
		DNPRINTF(SWM_D_EVENT, "mapping %d\n", win->mapping);
		win->mapping--;
		return;
	}
}

static void
maprequest(xcb_map_request_event_t *e)
{
	struct swm_screen	*s;
	struct swm_workspace	*ws;
	struct swm_win		*win, *w, *pfw = NULL;
	bool			follow, setfocus = false;

	DNPRINTF(SWM_D_EVENT, "win %#x, parent: %#x\n", e->window, e->parent);

	if ((win = manage_window(e->window, NULL, true)) == NULL)
		return;

	s = win->s;
	ws = win->ws;
	win->mapped = false;

	/*
	 * Asked once, as spectrwm does: each ask is a pointer round trip,
	 * and a flush between two of them can change the answer.
	 */
	follow = follow_pointer(s, SWM_FOCUS_TYPE_MAP);
	/* Set new focus unless a quirk says otherwise. */
	if (!follow && !(win->quirks & SWM_Q_NOFOCUSONMAP)) {
		w = NULL;
		if (win->quirks & SWM_Q_FOCUSONMAP_SINGLE) {
			TAILQ_FOREACH(w, &ws->winlist, entry) {
				if (w == win || (!w->mapped &&
				    !win_mapped_ws(w)))
					continue;
				if (w->class_name && win->class_name &&
				    strcmp(w->class_name,
				    win->class_name) == 0 &&
				    w->instance_name && win->instance_name &&
				    strcmp(w->instance_name,
				    win->instance_name) == 0)
					break;
			}
		}
		if (w == NULL)
			setfocus = true;
	}

	if (ewmh_apply_flags(win, win->ewmh_flags & ~SWM_F_HIDDEN))
		ewmh_update_wm_state(win);

	if (setfocus) {
		if (ws->r) {
			set_focus(s, get_focus_magic(win));
			pfw = get_focus_prev(s);
			if (pfw) {
				set_frame_focused(pfw, false);
				draw_frame(pfw);
				if (win->ws != pfw->ws)
					apply_unfocus(pfw->ws, NULL);
			}
		} else
			set_ws_focus(ws, get_focus_magic(win));
	}

	update_win_layer_related(win);
	prioritize_window(win);

	apply_unfocus(ws, win);
	refresh_stack(s);
	update_stacking(s);

	if (ws->r) {
		if (refresh_strut(s))
			update_layout(s);
		else {
			stack(ws->r);
			if (pfw && pfw->ws != ws)
				stack(pfw->ws->r);
		}
		update_mapping(s);

		if (!follow) {
			update_focus(s);
			center_pointer(ws->r);
		}

		flush(); /* win can be freed. */
		if (follow) {
			if (pointer_window != XCB_WINDOW_NONE)
				focus_window(pointer_window);
			else if (ws->focus == NULL &&
			    validate_win(win) == 0)
				focus_win(s, get_focus_magic(win));
		}
	}
	xcb_flush(conn);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
reparentnotify(xcb_reparent_notify_event_t *e)
{
	DNPRINTF(SWM_D_EVENT, "event: %#x, win %#x, parent: %#x, "
	    "(x,y): (%u,%u), override_redirect: %u\n", e->event, e->window,
	    e->parent, e->x, e->y, e->override_redirect);
}

/*
 * adjust_font: Send keystrokes to terminal to decrease/increase the font
 * size as the window size changes.
 * Extracted from spectrwm.c's adjust_font().
 */
static void
adjust_font(struct swm_win *win)
{
	extern int	term_width;
	extern int	font_adjusted;

	if (!(win->quirks & SWM_Q_XTERM_FONTADJ) ||
	    ABOVE(win) || win_notile(win))
		return;

	if (win->sh.width_inc && win->last_inc != win->sh.width_inc &&
	    (int)(WIDTH(win) / win->sh.width_inc) < term_width &&
	    win->font_steps < SWM_MAX_FONT_STEPS) {
		win->font_size_boundary[win->font_steps] =
		    (win->sh.width_inc * term_width) + win->sh.base_width;
		win->font_steps++;
		font_adjusted++;
		win->last_inc = win->sh.width_inc;
		fake_keypress(win, XK_KP_Subtract, XCB_MOD_MASK_SHIFT);
	} else if (win->font_steps && win->last_inc != win->sh.width_inc &&
	    WIDTH(win) > (uint32_t)win->font_size_boundary[win->font_steps - 1]) {
		win->font_steps--;
		font_adjusted++;
		win->last_inc = win->sh.width_inc;
		fake_keypress(win, XK_KP_Add, XCB_MOD_MASK_SHIFT);
	}
}

static void
configurenotify(xcb_configure_notify_event_t *e)
{
	extern int		font_adjusted;
	struct swm_win		*win;

	DNPRINTF(SWM_D_EVENT, "win %#x, event win: %#x, (x,y) WxH: (%d,%d) "
	    "%ux%u, border: %u, above_sibling: %#x, override_redirect: %s\n",
	    e->window, e->event, e->x, e->y, e->width, e->height,
	    e->border_width, e->above_sibling, YESNO(e->override_redirect));

	win = find_win(e->window);
	if (win) {
		adjust_font(win);
		if (font_adjusted && win->ws->r) {
			stack(win->ws->r);
			update_mapping(win->s);
			xcb_flush(conn);
		}
	}
	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
configurerequest(xcb_configure_request_event_t *e)
{
	struct swm_win		*win;
	struct swm_region	*r = NULL;
	int			i = 0;
	uint32_t		wc[7] = {0};
	uint16_t		mask = 0;
	bool			new = false;

	if ((win = find_win(e->window)) == NULL)
		new = true;

	DNPRINTF(SWM_D_EVENT, "win %#x, new: %s, value_mask: %u\n",
	    e->window, YESNO(new), e->value_mask);

	if (new) {
		if (e->value_mask & XCB_CONFIG_WINDOW_X) {
			mask |= XCB_CONFIG_WINDOW_X;
			wc[i++] = e->x;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_Y) {
			mask |= XCB_CONFIG_WINDOW_Y;
			wc[i++] = e->y;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH) {
			mask |= XCB_CONFIG_WINDOW_WIDTH;
			wc[i++] = e->width;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
			mask |= XCB_CONFIG_WINDOW_HEIGHT;
			wc[i++] = e->height;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) {
			mask |= XCB_CONFIG_WINDOW_BORDER_WIDTH;
			wc[i++] = e->border_width;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_SIBLING) {
			mask |= XCB_CONFIG_WINDOW_SIBLING;
			wc[i++] = e->sibling;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) {
			mask |= XCB_CONFIG_WINDOW_STACK_MODE;
			wc[i++] = e->stack_mode;
		}

		if (mask != 0) {
			xcb_configure_window(conn, e->window, mask, wc);
			xcb_flush(conn);
		}
	} else if ((!MANUAL(win) || win->quirks & SWM_Q_ANYWHERE ||
	    ws_floating(win->ws)) && !FULLSCREEN(win) && !MAXIMIZED(win)) {
		if (win->ws->r)
			r = win->ws->r;
		else if (win->ws->old_r)
			r = win->ws->old_r;

		if (r) {
			win->g_floatref = r->g;
			win->g_floatref_root = false;
		}

		if (e->value_mask & XCB_CONFIG_WINDOW_X) {
			win->g_float.x = e->x;
			win->g_float_xy_valid = true;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_Y) {
			win->g_float.y = e->y;
			win->g_float_xy_valid = true;
		}
		if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH)
			win->g_float.w = e->width;
		if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT)
			win->g_float.h = e->height;

		if (e->value_mask &
		    (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT))
			update_gravity(win);

		config_win(win, e);
		xcb_flush(conn);
	} else {
		config_win(win, e);
		xcb_flush(conn);
	}

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
propertynotify(xcb_property_notify_event_t *e)
{
	struct swm_screen	*s;
	struct swm_win		*win;

	DNPRINTF(SWM_D_EVENT, "win %#x, atom: %u, time: %#x, state: %u\n",
	    e->window, e->atom, e->time, e->state);

	event_time = e->time;

	win = find_win(e->window);
	if (win == NULL) {
		if (e->atom == ewmh[_NET_DESKTOP_NAMES].atom) {
			s = find_screen(e->window);
			if (s) {
				ewmh_get_desktop_names(s);
				update_bars(s);
			}
		}
		return;
	}

	if (e->atom == XCB_ATOM_WM_CLASS ||
	    e->atom == XCB_ATOM_WM_NAME) {
		if (win->ws->r)
			bar_draw(X11_REGION(win->ws->r)->bar);
	} else if (e->atom == XCB_ATOM_WM_HINTS) {
		get_wm_hints(win);
		draw_frame(win);
		update_bars(win->s);
	} else if (e->atom == XCB_ATOM_WM_NORMAL_HINTS) {
		get_wm_normal_hints(win);
		win->gravity = win_gravity_from_sh(win);
	} else if (e->atom == XCB_ATOM_WM_TRANSIENT_FOR) {
		if (get_wm_transient_for(win)) {
			update_win_refs(win);
			/*
			 * A client that sets WM_TRANSIENT_FOR after
			 * mapping (and after its dialog was focused)
			 * would otherwise leave the parent without a
			 * focus redirect until the dialog is focused
			 * again — focus magic on the main would land
			 * on the main.  Mirror manage_window's
			 * unconditional call now that the parent
			 * link exists.
			 */
			set_focus_redirect(win);
		}
		if (win->main->ws != win->ws)
			win_to_ws(win, win->main->ws, SWM_WIN_UNFOCUS);
		update_win_layer_related(win);
		refresh_stack(win->s);
		update_stacking(win->s);
	} else if (e->atom == ewmh[_NET_WM_STRUT_PARTIAL].atom ||
	    e->atom == ewmh[_NET_WM_STRUT].atom) {
		ewmh_get_strut(win);
		refresh_strut(win->s);
		update_layout(win->s);
	} else if (e->atom == a_prot) {
		get_wm_protocols(win);
	}

	xcb_flush(conn);
	DNPRINTF(SWM_D_EVENT, "done\n");
}

/* EWMH _NET_*_SOURCE_INDICATION values (EWMH spec). */
enum {
	EWMH_SOURCE_TYPE_NONE,
	EWMH_SOURCE_TYPE_NORMAL,
	EWMH_SOURCE_TYPE_OTHER,
};

/*
 * set_attention: mark a window as demanding attention and notify clients.
 * Extracted from spectrwm.c set_attention() (~line 4185).
 */
static void
set_attention(struct swm_win *win)
{
	if (DEMANDS_ATTENTION(win))
		return;

	win->ewmh_flags |= SWM_F_DEMANDS_ATTENTION;
	ewmh_update_wm_state(win);
}

void
clientmessage(xcb_client_message_event_t *e)
{
	struct swm_screen	*s;
	struct swm_region	*r = NULL;
	struct swm_workspace	*ws;
	struct swm_win		*win, *cfw;
	uint32_t		vals[4];
	bool			follow = false;

	DNPRINTF(SWM_D_EVENT, "win %#x, type %u\n", e->window, e->type);

	if (e->type == ewmh[_NET_CURRENT_DESKTOP].atom) {
		s = find_screen(e->window);
		if (s) {
			r = get_current_region(s);
			if (r && (int)e->data.data32[0] < workspace_limit) {
				follow = follow_mode(SWM_FOCUS_TYPE_WORKSPACE);
				ws = get_workspace(s, e->data.data32[0]);
				if (ws)
					switchws(s, ws, false, follow);
			}
		}
		return;
	} else if (e->type == ewmh[_NET_REQUEST_FRAME_EXTENTS].atom) {
		DNPRINTF(SWM_D_EVENT, "set _NET_FRAME_EXTENTS on window\n");
		vals[0] = vals[1] = vals[2] = vals[3] = border_width;
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, e->window,
		    a_net_frame_extents, XCB_ATOM_CARDINAL, 32, 4, vals);
		xcb_flush(conn);
		return;
	}

	win = find_window(e->window);
	if (win == NULL) {
		DNPRINTF(SWM_D_EVENT, "ignore; unmanaged.\n");
		return;
	}

	s = win->s;
	cfw = s->focus;

	if (e->type == ewmh[_NET_ACTIVE_WINDOW].atom) {
		/*
		 * Allow focus changes that are a result of direct user
		 * action and from applications that use the old EWMH spec.
		 */
		if (e->data.data32[0] != EWMH_SOURCE_TYPE_NORMAL ||
		    win->quirks & SWM_Q_OBEYAPPFOCUSREQ) {
			/* Uniconify. */
			if (ewmh_apply_flags(win,
			    win->ewmh_flags & ~SWM_F_HIDDEN))
				ewmh_update_wm_state(win);

			if (win->ws->r)
				set_focus(s, win);
			else
				set_ws_focus(win->ws, win);

			apply_unfocus(win->ws, win);
			update_win_layer_related(win);
			prioritize_window(win);
			refresh_stack(s);
			update_stacking(s);
			if (refresh_strut(s))
				update_layout(s);
			else
				stack(win->ws->r);
			update_mapping(s);

			if (win->mapped)
				update_focus(s);
			else {
				set_attention(win);
				update_bars(s);
				xcb_flush(conn);
				return;
			}
		} else {
			if (s->focus != win) {
				set_attention(win);
				draw_frame(win);
				update_bars(s);
				xcb_flush(conn);
			}
			return;
		}
	} else if (e->type == ewmh[_NET_CLOSE_WINDOW].atom) {
		if (win->can_delete)
			client_msg(win, a_delete, event_time);
		else
			xcb_kill_client(conn, X11_WIN(win)->id);
		xcb_flush(conn);
		return;
	} else if (e->type == ewmh[_NET_MOVERESIZE_WINDOW].atom) {
		if ((!MANUAL(win) || win->quirks & SWM_Q_ANYWHERE ||
		    ws_floating(win->ws)) && !FULLSCREEN(win) &&
		    !MAXIMIZED(win)) {
			struct swm_region	*fr = NULL;
			uint8_t			grav;

			if (win->mapped)
				follow = follow_pointer(s,
				    SWM_FOCUS_TYPE_CONFIGURE);

			if (win->ws->r)
				fr = win->ws->r;
			else if (win->ws->old_r)
				fr = win->ws->old_r;

			if (fr) {
				win->g_floatref = fr->g;
				win->g_floatref_root = false;
			}

			/* Update floating geometry. */
			if (e->data.data32[0] & (1 << 8)) { /* x */
				win->g_float.x = e->data.data32[1];
				win->g_float_xy_valid = true;
			}
			if (e->data.data32[0] & (1 << 9)) { /* y */
				win->g_float.y = e->data.data32[2];
				win->g_float_xy_valid = true;
			}
			if (e->data.data32[0] & (1 << 10)) /* width */
				win->g_float.w = e->data.data32[3];
			if (e->data.data32[0] & (1 << 11)) /* height */
				win->g_float.h = e->data.data32[4];

			/* Use specified gravity just this once. */
			grav = win->gravity;
			if (e->data.data32[0] & 0xff)
				win->gravity = e->data.data32[0] & 0xff;
			update_gravity(win);

			if (win_floating(win) && win->ws->r) {
				/*
				 * update_floater() (libswm/layout.c) computes
				 * a floater's on-screen geometry but is
				 * static, reachable only via swm_stack().
				 * Reuse the exposed stack() wrapper
				 * (x11_action.c) to recompute and immediately
				 * apply this window's floating geometry,
				 * mirroring spectrwm.c's direct
				 * load_float_geom()+update_floater() call.
				 */
				stack(win->ws->r);
				update_mapping(s);
			} else {
				config_win(win, NULL);
				win->gravity = grav;
				return;
			}

			win->gravity = grav;
		} else {
			config_win(win, NULL);
			return;
		}
	} else if (e->type == ewmh[_NET_RESTACK_WINDOW].atom) {
		vals[0] = e->data.data32[1]; /* Sibling window. */
		vals[1] = e->data.data32[2]; /* Stack mode detail. */

		if (X11_WIN(win)->frame == XCB_WINDOW_NONE)
			return;

		xcb_configure_window(conn, X11_WIN(win)->frame,
		    XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE,
		    vals);
		xcb_flush(conn);
		return;
	} else if (e->type == ewmh[_NET_WM_STATE].atom) {
		uint32_t	changed;

		changed = ewmh_change_wm_state(win, e->data.data32[1],
		    e->data.data32[0]);
		if (e->data.data32[2])
			changed |= ewmh_change_wm_state(win, e->data.data32[2],
			    e->data.data32[0]);

		if (changed & SWM_F_HIDDEN)
			follow = follow_pointer(s, HIDDEN(win) ?
			    SWM_FOCUS_TYPE_ICONIFY : SWM_FOCUS_TYPE_UNICONIFY);
		else if (changed & (SWM_F_FULLSCREEN | SWM_F_MAXIMIZED))
			follow = follow_pointer(s, SWM_FOCUS_TYPE_CONFIGURE);
		else if (changed & (SWM_F_BELOW | SWM_F_ABOVE))
			follow = follow_pointer(s, SWM_FOCUS_TYPE_BORDER);

		if ((s->focus == win) && HIDDEN(win) && !follow)
			set_focus(s, get_focus_other(win));

		if (ws_maxstack(win->ws) && changed & SWM_F_MAXIMIZED)
			win->maxstackmax = MAXIMIZED(win);

		if (changed) {
			ewmh_update_wm_state(win);
			ewmh_update_actions(win);
		}

		update_win_layer_related(win);
		refresh_stack(s);
		update_stacking(s);
		if (refresh_strut(s))
			update_layout(s);
		else
			stack(win->ws->r);
		update_mapping(s);

		r = get_current_region(s);
		if (r != win->ws->r && !win_free(win))
			return;
	} else if (e->type == ewmh[_NET_WM_DESKTOP].atom) {
		if ((int)e->data.data32[0] >= workspace_limit)
			return;

		transfer_win(win, get_workspace(s, e->data.data32[0]));
		return;
	} else if (e->type == a_change_state) {
		if (e->data.data32[0] != XCB_ICCCM_WM_STATE_ICONIC)
			return;
		/* Iconify. */
		follow = follow_mode(SWM_FOCUS_TYPE_ICONIFY);
		if (ewmh_apply_flags(win, win->ewmh_flags | SWM_F_HIDDEN) == 0)
			return;
		ewmh_update_wm_state(win);
		update_stacking(s);
		if (s->focus == win && !follow)
			set_focus(s, get_focus_other(win));
		if (refresh_strut(s))
			update_layout(s);
		else
			stack(win->ws->r);
		update_mapping(s);

		r = get_current_region(s);
		if (r != win->ws->r && !win_free(win))
			return;
	} else if (e->type == ewmh[_NET_WM_MOVERESIZE].atom) {
		moveresize_win(win, e);
		return;
	}

	if (!follow) {
		update_focus(s);
		if (cfw != s->focus)
			center_pointer(s->r_focus);
	}

	flush(); /* win can be freed. */
	if (follow)
		focus_follow(s, s->r_focus, win);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

static void
mappingnotify(xcb_mapping_notify_event_t *e)
{
	DNPRINTF(SWM_D_EVENT, "request: %u, first_keycode: %u, count: %u\n",
	    e->request, e->first_keycode, e->count);

	if (e->request != XCB_MAPPING_POINTER) {
		int		j;

		xcb_refresh_keyboard_mapping(syms, e);
		for (j = 0; j < num_screens; j++)
			grabkeys(&screens[j].base);
	}

	{
		int		j;

		for (j = 0; j < num_screens; j++)
			grabbuttons(&screens[j].base);
	}
	DNPRINTF(SWM_D_EVENT, "done\n");
}

/*
 * --- Setup/teardown functions ---------------------------------------------
 *
 * Extracted from spectrwm.c during the mechanical port to libswm/x11.
 */

static void
setup_globals(void)
{
	/* Allocate key symbols table. */
	if (syms == NULL && (syms = xcb_key_symbols_alloc(conn)) == NULL)
		errx(1, "unable to allocate key symbols.");

	/* Intern atoms. */
	a_state = get_atom_from_string("WM_STATE");
	a_change_state = get_atom_from_string("WM_CHANGE_STATE");
	a_prot = get_atom_from_string("WM_PROTOCOLS");
	a_delete = get_atom_from_string("WM_DELETE_WINDOW");
	a_net_frame_extents = get_atom_from_string("_NET_FRAME_EXTENTS");
	a_net_supported = get_atom_from_string("_NET_SUPPORTED");
	a_net_wm_check = get_atom_from_string("_NET_SUPPORTING_WM_CHECK");
	a_net_wm_pid = get_atom_from_string("_NET_WM_PID");
	a_takefocus = get_atom_from_string("WM_TAKE_FOCUS");
	a_utf8_string = get_atom_from_string("UTF8_STRING");
	a_swm_pid = get_atom_from_string("_SWM_PID");
	a_swm_ws = get_atom_from_string("_SWM_WS");
}

/*
 * setup_extensions(), setup_screens() are in x11_randr.c;
 * ewmh_setup() is in x11_ewmh.c — all non-static, prototyped
 * in x11.h — no local stubs needed.
 */

static void
setup_spawn(void)
{
	setconfspawn(SWM_ASOP_BASIC, "lock", "xlock", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "term", "xterm", 0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "term", "xterm_fontadj", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "spawn_term", "xterm", 0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "spawn_term", "xterm_fontadj", 0,
	    NULL);

	setconfspawn(SWM_ASOP_BASIC, "menu",
	    "dmenu_run $dmenu_bottom "
	    "-fn $bar_font -nb $bar_color -nf $bar_font_color "
	    "-sb $bar_color_selected -sf $bar_font_color_selected", 0, NULL);

	setconfspawn(SWM_ASOP_BASIC, "search",
	    "dmenu $dmenu_bottom -i "
	    "-fn $bar_font -nb $bar_color -nf $bar_font_color "
	    "-sb $bar_color_selected -sf $bar_font_color_selected", 0, NULL);

	setconfspawn(SWM_ASOP_BASIC, "name_workspace",
	    "dmenu $dmenu_bottom "
	    "-p Workspace -fn $bar_font -nb $bar_color -nf $bar_font_color "
	    "-sb $bar_color_selected -sf $bar_font_color_selected", 0, NULL);

	/* These are not verified for existence, even with a binding set. */
	setconfspawn(SWM_ASOP_BASIC, "screenshot_all", "screenshot.sh full",
	    0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "screenshot_all", "optional", 0,
	    NULL);
	setconfspawn(SWM_ASOP_BASIC, "screenshot_wind",
	    "screenshot.sh window", 0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "screenshot_wind", "optional", 0,
	    NULL);
	setconfspawn(SWM_ASOP_BASIC, "initscr", "initscreen.sh", 0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "initscr", "optional", 0, NULL);
}

/*
 * setup_marks: Allocate default mark strings if not already set by config.
 *
 * In the original spectrwm, these were set in load_defaults().
 * In libswm, the globals start as NULL; if the config file doesn't
 * override them, we set the defaults here.
 */
static void
setup_marks(void)
{
#define SETMARK(var, val) do {					\
	if ((var) == NULL && ((var) = strdup(val)) == NULL)	\
		err(1, "setup_marks: strdup");			\
} while (0)

	SETMARK(clock_format, "%a %b %d %R %Z %Y");

	SETMARK(focus_mark_none, "");
	SETMARK(focus_mark_normal, "");
	SETMARK(focus_mark_floating, "(f)");
	SETMARK(focus_mark_free, "(*)");
	SETMARK(focus_mark_maximized, "(m)");

	SETMARK(stack_mark_floating, "[~]");
	SETMARK(stack_mark_max, "[ ]");
	SETMARK(stack_mark_vertical, "[|]");
	SETMARK(stack_mark_vertical_flip, "[>]");
	SETMARK(stack_mark_vertical_center, "(|)");
	SETMARK(stack_mark_vertical_center_flip, "(>)");
	SETMARK(stack_mark_horizontal, "[-]");
	SETMARK(stack_mark_horizontal_flip, "[v]");
	SETMARK(stack_mark_horizontal_center, "(-)");
	SETMARK(stack_mark_horizontal_center_flip, "(v)");

	SETMARK(workspace_mark_current, "*");
	SETMARK(workspace_mark_urgent, "!");
	SETMARK(workspace_mark_active, "^");
	SETMARK(workspace_mark_empty, "-");

#undef SETMARK
}

static bool
isxlfd(const char *s)
{
	int	count = 0;

	while ((s = strchr(s, '-'))) {
		++count;
		++s;
	}

	return (count == 14);
}

static int
fontset_init(void)
{
	char			*default_string;
	char			**missing_charsets;
	int			num_missing_charsets = 0;
	int			i;

	if (bar_fs) {
		XFreeFontSet(display, bar_fs);
		bar_fs = NULL;
	}

	DNPRINTF(SWM_D_INIT, "loading bar_fonts: %s\n", bar_fonts);

	bar_fs = XCreateFontSet(display, bar_fonts, &missing_charsets,
	    &num_missing_charsets, &default_string);

	if (num_missing_charsets > 0) {
		warnx("Unable to load charset(s):");

		for (i = 0; i < num_missing_charsets; ++i)
			warnx("%s", missing_charsets[i]);

		XFreeStringList(missing_charsets);

		if (bar_fs && default_string) {
			if (strcmp(default_string, ""))
				warnx("Glyphs from those sets will be replaced "
				    "by '%s'.", default_string);
			else
				warnx("Glyphs from those sets won't be drawn.");
		}
	}

	if (bar_fs == NULL) {
		warnx("Error creating font set structure.");
		return (1);
	}

	bar_fs_extents = XExtentsOfFontSet(bar_fs);

	bar_height = bar_fs_extents->max_logical_extent.height +
	    2 * (bar_border_width + bar_padding_vertical);

	if (bar_height < 1)
		bar_height = 1;

	return (0);
}

static int
xft_init(struct x11_screen *s)
{
	struct swm_color	*c;
	XRenderColor		color;
	int			i;

	DNPRINTF(SWM_D_INIT, "loading bar_fonts: %s\n", bar_fonts);

	if (num_xftfonts == 0 && bar_fontname_pua == NULL)
		return (1);

	if ((s->bar_xftfonts = calloc(num_xftfonts + 1,
	    sizeof(XftFont *))) == NULL)
		err(1, "xft_init: calloc");

	for (i = 0; i < num_xftfonts; i++) {
		s->bar_xftfonts[i] = XftFontOpenName(display, s->base.idx,
		    bar_fontnames[i]);
		if (s->bar_xftfonts[i] == NULL)
			warnx("unable to load font %s", bar_fontnames[i]);
	}

	font_pua_index = 0;
	if (bar_fontname_pua) {
		s->bar_xftfonts[num_xftfonts] = XftFontOpenName(display,
		    s->base.idx, bar_fontname_pua);
		if (s->bar_xftfonts[num_xftfonts] == NULL)
			warnx("unable to load font %s", bar_fontname_pua);
		else
			font_pua_index = num_xftfonts;
	}

	for (i = 0; i < s->c[SWM_S_COLOR_BAR_FONT].count; i++) {
		c = s->c[SWM_S_COLOR_BAR_FONT].colors[i];
		SWM_TO_XRENDER_COLOR(*c, color);
		if (!XftColorAllocValue(display, s->xvisual, s->colormap,
		    &color, &c->xft_color))
			warnx("Xft error: unable to allocate color.");
	}

	for (i = 0; i < s->c[SWM_S_COLOR_BAR_FONT_FREE].count; i++) {
		c = s->c[SWM_S_COLOR_BAR_FONT_FREE].colors[i];
		SWM_TO_XRENDER_COLOR(*c, color);
		if (!XftColorAllocValue(display, s->xvisual, s->colormap,
		    &color, &c->xft_color))
			warnx("Xft error: unable to allocate color.");
	}

	for (i = 0; i < s->c[SWM_S_COLOR_BAR_FONT_UNFOCUS].count; i++) {
		c = s->c[SWM_S_COLOR_BAR_FONT_UNFOCUS].colors[i];
		SWM_TO_XRENDER_COLOR(*c, color);
		if (!XftColorAllocValue(display, s->xvisual, s->colormap,
		    &color, &c->xft_color))
			warnx("Xft error: unable to allocate color.");
	}

	if (s->c[SWM_S_COLOR_BAR].count > 0) {
		c = s->c[SWM_S_COLOR_BAR].colors[0];
		SWM_TO_XRENDER_COLOR(*c, color);
		if (!XftColorAllocValue(display, s->xvisual, s->colormap,
		    &color, &c->xft_color))
			warnx("Xft error: unable to allocate color.");
	}

	if (s->bar_xftfonts[0] == NULL)
		return (1);

	bar_height = s->bar_xftfonts[0]->height +
	    2 * (bar_border_width + bar_padding_vertical);
	if (bar_height < 1)
		bar_height = 1;

	return (0);
}

static void
setup_fonts(void)
{
	int	i, num_scr;
	int	fail = 0;
	bool	custom = false;
	size_t	len;
	char	*buf, *b, *sp;

	/* Process bar_fonts. */
	if (bar_fonts && bar_fonts[0] != '\0')
		custom = true;
	else {
		/* Use defaults. */
		free(bar_fonts);
		if ((bar_fonts = strdup(SWM_BAR_FONTS)) == NULL)
			err(1, "setup_fonts: strdup");
	}

	DNPRINTF(SWM_D_CONF, "custom: %s\n", YESNO(custom));

	len = strlen(bar_fonts) + 1;
	if ((buf = malloc(len)) == NULL)
		err(1, "setup_fonts: malloc");

	/* If all entries are XLFD, use legacy mode. */
	memcpy(buf, bar_fonts, len);
	bar_font_legacy = true;
	sp = buf;
	while ((b = strsep(&sp, SWM_CONF_DELIMLIST)) != NULL) {
		if (*b == '\0')
			continue;
		if (!isxlfd(b)) {
			bar_font_legacy = false;
			break;
		}
	}

	/* Otherwise, use Xft mode and parse list into array. */
	if (!bar_font_legacy) {
		/* Get count. */
		memcpy(buf, bar_fonts, len);
		sp = buf;
		while ((b = strsep(&sp, SWM_CONF_DELIMLIST)) != NULL) {
			if (*b == '\0')
				continue;
			num_xftfonts++;
		}

		DNPRINTF(SWM_D_CONF, "num_xftfonts: %d\n", num_xftfonts);

		/* Extra slot is for PUA font. */
		bar_fontnames = calloc(num_xftfonts + 1, sizeof(*bar_fontnames));
		if (bar_fontnames == NULL)
			err(1, "setup_fonts: calloc");

		memcpy(buf, bar_fonts, len);
		sp = buf;
		i = 0;
		while ((b = strsep(&sp, SWM_CONF_DELIMLIST)) != NULL) {
			if (*b == '\0')
				continue;
			if ((bar_fontnames[i++] = strdup(b)) == NULL)
				err(1, "setup_fonts: strdup");
		}
	}
	free(buf);

	DNPRINTF(SWM_D_CONF, "legacy: %s, bar_fonts: %s\n",
	    YESNO(bar_font_legacy), bar_fonts);

	if (bar_font_legacy)
		fail = fontset_init();
	else {
		num_scr = get_screen_count();
		for (i = 0; i < num_scr; i++)
			if ((fail = xft_init(&screens[i])))
				break;
	}

	if (fail) {
		warnx("Failed to load bar_font. Switching to fallback.");
		if (custom)
			warnx("Error loading bar_font: %s", bar_fonts);
		free(bar_fonts);
		if ((bar_fonts = strdup(SWM_BAR_FONTS_FALLBACK)) == NULL)
			err(1, "setup_fonts: strdup");

		bar_font_legacy = true;
		if (fontset_init())
			errx(1, "Failed to load a font.");
	}
}

static int
validate_spawn_path(const char *prog)
{
	char		*path, *p, *dir, buf[PATH_MAX];

	if (prog == NULL || prog[0] == '\0')
		return (-1);

	/* Absolute or relative path: check directly. */
	if (prog[0] == '/' || prog[0] == '.') {
		if (access(prog, X_OK) == 0)
			return (0);
		return (-1);
	}

	/* Search PATH. */
	path = getenv("PATH");
	if (path == NULL)
		return (-1);
	if ((path = strdup(path)) == NULL)
		return (-1);

	for (p = path; (dir = strsep(&p, ":")) != NULL; ) {
		snprintf(buf, sizeof(buf), "%s/%s", dir, prog);
		if (access(buf, X_OK) == 0) {
			free(path);
			return (0);
		}
	}
	free(path);
	return (-1);
}

static void
validate_spawns(void)
{
	struct swm_binding	*bp;
	struct spawn_prog	*sp;

	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		if (bp->action != FN_SPAWN_CUSTOM)
			continue;

		sp = spawn_find(bp->spawn_name);
		if (sp == NULL || sp->flags & SWM_SPAWN_OPTIONAL)
			continue;

		/* Verify program exists in PATH. */
		DNPRINTF(SWM_D_CONF, "validate: %s\n", sp->argv[0]);
		if (validate_spawn_path(sp->argv[0]) != 0)
			warnx("could not find %s", sp->argv[0]);
	}
}

/*
 * setup_focus: Establish initial focus after startup.
 *
 * Extracted from spectrwm.c's setup_focus().
 */
static void
setup_focus(void)
{
	struct swm_region	*r;
	struct swm_win		*w;
	bool			follow;

	follow = follow_mode(SWM_FOCUS_TYPE_STARTUP);
	if (follow) {
		DNPRINTF(SWM_D_INIT, "focus pointer window\n");
		r = get_pointer_region(&screens[0].base);
	} else {
		DNPRINTF(SWM_D_INIT, "focus first region\n");
		r = TAILQ_FIRST(&screens[0].base.rl);
	}

	if (r) {
		if (!follow || ws_maponfocus(r->ws)) {
			w = r->ws->focus;
			if (w == NULL || !(FULLSCREEN(w) || MAXIMIZED(w)))
				w = get_main_window(r->ws);
			if (w) {
				set_focus(w->s, w);
				if (apply_unfocus(w->ws, w) > 0) {
					update_stacking(&screens[0].base);
					refresh_strut(&screens[0].base);
					update_layout(&screens[0].base);
					update_mapping(&screens[0].base);
				}
			}
		}
		focus_region(r);
		flush();
		if (follow && pointer_window != XCB_WINDOW_NONE) {
			focus_window(pointer_window);
			xcb_flush(conn);
		}
	}
	DNPRINTF(SWM_D_INIT, "done\n");
}

static void
cursors_cleanup(void)
{
	int	i;

	for (i = 0; i < XC_MAX; i++)
		if (cursors[i].cid != XCB_CURSOR_NONE)
			xcb_free_cursor(conn, cursors[i].cid);
}

static void
cursors_load(void)
{
	xcb_font_t	cf = XCB_NONE;
	int		i;

	for (i = 0; i < XC_MAX; i++) {
		/* Try Xcursor first. */
		cursors[i].cid = XcursorLibraryLoadCursor(display,
		    cursors[i].name);

		/* Fallback to cursorfont. */
		if (cursors[i].cid == XCB_CURSOR_NONE) {
			if (cf == XCB_NONE) {
				cf = xcb_generate_id(conn);
				xcb_open_font(conn, cf, strlen("cursor"),
				    "cursor");
			}

			cursors[i].cid = xcb_generate_id(conn);
			xcb_create_glyph_cursor(conn, cursors[i].cid, cf, cf,
			    cursors[i].cf_char, cursors[i].cf_char + 1,
			    0, 0, 0, 0xffff, 0xffff, 0xffff);
		}
	}

	if (cf != XCB_NONE)
		xcb_close_font(conn, cf);
}

/*
 * clear_colors: Free all allocated color entries for a screen.
 * Extracted from spectrwm.c's clear_colors().
 */
static void
clear_colors(struct swm_screen *s)
{
	int	i;

	for (i = 0; i < SWM_S_COLOR_MAX; i++)
		freecolortype(s, i);
}

/*
 * xft_free: Release the Xft fonts loaded for a screen's bar.
 * Extracted from spectrwm.c's xft_free().
 */
static void
xft_free(struct x11_screen *s)
{
	int	i;

	if (s->bar_xftfonts == NULL)
		return;

	for (i = 0; i < num_xftfonts; i++)
		if (s->bar_xftfonts[i])
			XftFontClose(display, s->bar_xftfonts[i]);

	if (font_pua_index)
		XftFontClose(display, s->bar_xftfonts[font_pua_index]);

	free(s->bar_xftfonts);
	s->bar_xftfonts = NULL;
}

/*
 * teardown_ewmh: Remove the EWMH compliance properties set by ewmh_setup().
 * Extracted from spectrwm.c's teardown_ewmh().
 */
static void
teardown_ewmh(void)
{
	int	i;

	for (i = 0; i < num_screens; i++) {
		xcb_delete_property(conn, screens[i].swmwin, a_net_wm_check);
		xcb_delete_property(conn, screens[i].root, a_net_wm_check);
		xcb_delete_property(conn, screens[i].root, a_net_supported);
	}
}

/*
 * free_win: Release the backend-private (x11_win) resources for a window.
 *
 * Equivalent of spectrwm.c's free_window(); free_window() itself
 * (x11_manage.c) is static and windows are otherwise always released
 * through unmanage_window(), so this teardown-only counterpart is kept
 * local to main.c rather than exposed through x11.h.
 */
static void
free_win(struct swm_win *win)
{
	struct x11_win	*xw;

	if (win == NULL)
		return;

	xw = X11_WIN(win);

#ifdef HAVE_XCB_UTIL
	xcb_icccm_get_wm_class_reply_wipe(&xw->ch);
#endif

	free(win->class_name);
	free(win->instance_name);
	free(win->win_name);

	memset(xw, 0xff, sizeof(*xw));
	free(xw);
}

/*
 * shutdown_cleanup: Full teardown of X11 backend state.
 *
 * Called before swm_shutdown() (which frees libswm state) and before
 * exit or execvp on restart.
 */
static void
shutdown_cleanup(void)
{
	struct x11_screen	*xs;
	struct swm_screen	*s;
	struct swm_region	*r;
	struct swm_win		*w;
	struct swm_workspace	*ws;
	int			i;

	/* Disable alarm; the following code must not be interrupted. */
	alarm(0);
	if (signal(SIGALRM, SIG_IGN) == SIG_ERR)
		err(1, "can't disable alarm");

	bar_extra_stop();
	cursors_cleanup();

	clear_quirks();
	clear_spawns();
	clear_bindings();

	/*
	 * clear_atom_names(): spectrwm.c keeps a debug-only atom-name cache
	 * (atom_name_tree, used by get_atom_label() for DPRINTF output);
	 * this backend never ported that cache, so there is nothing to
	 * free here.
	 */
	teardown_ewmh();

	for (i = 0; i < num_screens; i++) {
		xs = &screens[i];
		s = &xs->base;

		set_input_focus(XCB_INPUT_FOCUS_POINTER_ROOT, true);

		xcb_destroy_window(conn, xs->swmwin);

		if (xs->gc != XCB_NONE)
			xcb_free_gc(conn, xs->gc);

		clear_colors(s);
		session_cfg_cleanup(s);
		xft_free(xs);
		clear_stack(s);

		/* Cleanup window state and memory. */
		while ((w = TAILQ_FIRST(&s->managed))) {
			unmap_window(w);
			/* Load floating geometry and adjust to root. */
			w->g = w->g_float;
			w->g.x -= w->g_floatref.x;
			w->g.y -= w->g_floatref.y;
			update_window(w);

			if (ws_maxstack(w->ws)) {
				w->ewmh_flags &= ~SWM_F_MAXIMIZED;
				ewmh_update_wm_state(w);
			}

			if (X11_WIN(w)->strut) {
				SLIST_REMOVE(&xs->struts, X11_WIN(w)->strut,
				    swm_strut, entry);
				free(X11_WIN(w)->strut);
				X11_WIN(w)->strut = NULL;
			}

			TAILQ_REMOVE(&s->managed, w, manage_entry);
			free(X11_WIN(w)->st);
			free_win(w);
		}

		while ((ws = RB_ROOT(&s->workspaces)))
			workspace_remove(ws);

		/* Free region memory. */
		while ((r = TAILQ_FIRST(&s->rl)) != NULL) {
			TAILQ_REMOVE(&s->rl, r, entry);
			bar_cleanup(r);
			free_stackable(X11_REGION(r)->st);
			free(r);
		}

		while ((r = TAILQ_FIRST(&s->orl)) != NULL) {
			TAILQ_REMOVE(&s->orl, r, entry);
			free(r);
		}

		free(s->r);
	}
	if (ctx != NULL) {
		free(ctx->screens);
		ctx->screens = NULL;
		ctx->num_screens = 0;
	}
	free(screens);

	if (bar_fontnames) {
		for (i = 0; i < num_xftfonts; i++)
			free(bar_fontnames[i]);
		free(bar_fontnames);
	}

	/* Backend-only allocations. Config strings are freed by swm_shutdown(). */
	free(bsect);
	free(startup_exception);

	if (bar_fs)
		XFreeFontSet(display, bar_fs);

	free(bar_argv[0]);
	free(conf_file);

	xcb_key_symbols_free(syms);
	xcb_flush(conn);
	xcb_aux_sync(conn);
	XCloseDisplay(display);
}

void
update_bars(struct swm_screen *s)
{
	struct swm_region	*r;

	TAILQ_FOREACH(r, &s->rl, entry)
		bar_draw(X11_REGION(r)->bar);
}

void
update_layout(struct swm_screen *s)
{
	struct swm_region	*r;

	/* Update root and dynamic regions. */
	stack(s->r);
	TAILQ_FOREACH(r, &s->rl, entry)
		stack(r);
}

/*
 * apply_struts: Reduce available geometry for EWMH _NET_WM_STRUT_PARTIAL.
 */
static void
apply_struts(struct swm_screen *s, struct swm_geometry *g)
{
	struct x11_screen	*xs = X11_SCREEN(s);
	struct swm_strut	*srt;

	SLIST_FOREACH(srt, &xs->struts, entry) {
		if (HIDDEN(srt->win) || srt->win->ws->r == NULL)
			continue;
		if (srt->top && (srt->top > (uint32_t)g->y &&
		    srt->top <= (uint32_t)g->y + g->h) &&
		    ((srt->top_start_x == 0 && srt->top_end_x == 0) ||
		    (srt->top_end_x > (uint32_t)g->x &&
		    srt->top_start_x < (uint32_t)g->x + g->w))) {
			g->h -= srt->top - (uint32_t)g->y;
			g->y = srt->top;
		}
		if (srt->bottom && (HEIGHT(s->r) - srt->bottom <
		    (uint32_t)g->y + g->h) && ((srt->bottom_start_x == 0
		    && srt->bottom_end_x == 0) || (srt->bottom_end_x >
		    (uint32_t)g->x && srt->bottom_start_x <
		    (uint32_t)g->x + g->w))) {
			g->h = HEIGHT(s->r) - srt->bottom - g->y;
		}
		if (srt->left && (srt->left > (uint32_t)g->x &&
		    srt->left <= (uint32_t)g->x + g->w) &&
		    ((srt->left_start_y == 0 && srt->left_end_y == 0) ||
		    (srt->left_end_y > (uint32_t)g->y &&
		    srt->left_start_y < (uint32_t)g->y + g->h))) {
			g->w -= srt->left - (uint32_t)g->x;
			g->x = srt->left;
		}
		if (srt->right && (WIDTH(s->r) - srt->right <
		    (uint32_t)g->x + g->w) && ((srt->right_start_y == 0 &&
		    srt->right_end_y == 0) || (srt->right_end_y >
		    (uint32_t)g->y && srt->right_start_y <
		    (uint32_t)g->y + g->h))) {
			g->w = WIDTH(s->r) - srt->right - g->x;
		}
	}
}

/*
 * The usable area of each region, its struts taken out; its bar moved to
 * fit.  How many regions changed, as spectrwm's: a caller lays out again
 * only then, and otherwise stacks the region it touched.
 */
int
refresh_strut(struct swm_screen *s)
{
	struct swm_region	*r;
	struct swm_geometry	g;
	struct x11_bar		*bar;
	uint32_t		wc[4];
	int			changed = 0;

	g = s->r->g;
	apply_struts(s, &g);
	s->r->g_usable = (g.w > 0 && g.h > 0) ? g : s->r->g;

	TAILQ_FOREACH(r, &s->rl, entry) {
		g = r->g;
		apply_struts(s, &g);

		if (g.x == r->g_usable.x && g.y == r->g_usable.y &&
		    g.w == r->g_usable.w && g.h == r->g_usable.h)
			continue;

		r->g_usable = (g.w > 0 && g.h > 0) ? g : r->g;
		changed++;

		DNPRINTF(SWM_D_MISC, "r%d usable:%dx%d+%d+%d\n",
		    get_region_index(r), r->g_usable.w, r->g_usable.h,
		    r->g_usable.x, r->g_usable.y);

		bar = X11_REGION(r)->bar;
		if (bar) {
			if (bar_at_bottom)
				g.y += g.h - bar_height;
			g.h = bar_height;
			wc[0] = g.x;
			wc[1] = g.y;
			wc[2] = g.w;
			wc[3] = g.h;
			g.x += bar_border_width;
			g.y += bar_border_width;
			g.w -= 2 * bar_border_width;
			g.h -= 2 * bar_border_width;
			bar->g = g;
			xcb_configure_window(conn, bar->id,
			    XCB_CONFIG_WINDOW_X |
			    XCB_CONFIG_WINDOW_Y |
			    XCB_CONFIG_WINDOW_WIDTH |
			    XCB_CONFIG_WINDOW_HEIGHT, wc);
		}
	}

	ewmh_update_workarea(s);
	return (changed);
}

/*
 * strtoint32: parse str as a base-10 int32_t bounded to [min, max].
 * Portable stand-in for spectrwm.c's strtonum()-based strtoint32(); *fail
 * is set non-zero on any parse or range error.
 */
static int32_t
strtoint32(const char *str, int32_t min, int32_t max, int *fail)
{
	long	ret;
	char	*ep;

	errno = 0;
	ret = strtol(str, &ep, 10);
	if (str[0] == '\0' || *ep != '\0' || errno == ERANGE ||
	    ret < min || ret > max) {
		*fail = 1;
		return (0);
	}
	*fail = 0;
	return ((int32_t)ret);
}

/*
 * check_search_resp_win: does resp match "<name>.<id>" (prefix match, up
 * to len bytes) for win?
 * Extracted from spectrwm.c's check_search_resp_win().
 */
static bool
check_search_resp_win(struct swm_win *win, const char *resp, size_t len)
{
	char	*str, *name;
	bool	match;

	name = get_win_name(X11_WIN(win)->id);
	if (asprintf(&str, "%s.%u", name, X11_WIN(win)->id) == -1) {
		free(name);
		return (false);
	}
	free(name);

	match = (strncmp(str, resp, len) == 0);
	free(str);

	return (match);
}

/*
 * search_resp_uniconify: uniconify the hidden window matching resp.
 * Extracted from spectrwm.c's search_resp_uniconify().
 */
static void
search_resp_uniconify(const char *resp, size_t len)
{
	struct swm_screen	*s;
	struct swm_workspace	*ws;
	struct swm_win		*win = NULL;

	DNPRINTF(SWM_D_MISC, "resp: %s\n", resp);

	if (search_r == NULL)
		return;
	s = search_r->s;
	ws = search_r->ws;

	TAILQ_FOREACH(win, &ws->winlist, entry)
		if (HIDDEN(win) && check_search_resp_win(win, resp, len))
			break;
	if (win == NULL)
		TAILQ_FOREACH(win, &s->r->ws->winlist, entry)
			if (HIDDEN(win) && check_search_resp_win(win, resp, len))
				break;
	if (win)
		uniconify_win(win);
}

/*
 * search_resp_name_workspace: set/clear the current workspace's name.
 * Extracted from spectrwm.c's search_resp_name_workspace().
 */
static void
search_resp_name_workspace(const char *resp, size_t len)
{
	struct swm_workspace	*ws;

	DNPRINTF(SWM_D_MISC, "resp: %s\n", resp);

	if (search_r->ws == NULL)
		return;
	ws = search_r->ws;

	free(ws->name);
	ws->name = NULL;

	if (len) {
		if ((ws->name = strdup(resp)) == NULL) {
			DNPRINTF(SWM_D_MISC, "strdup: %s", strerror(errno));
			return;
		}
	}

	ewmh_update_desktop_names(search_r->s);
	ewmh_get_desktop_names(search_r->s);
	update_bars(search_r->s);
}

/*
 * search_resp_search_workspace: switch to the workspace numbered by resp.
 * Extracted from spectrwm.c's search_resp_search_workspace().
 */
static void
search_resp_search_workspace(const char *resp)
{
	struct swm_workspace	*ws;
	char			*p, *q;
	int			ws_idx, fail;

	DNPRINTF(SWM_D_MISC, "resp: %s\n", resp);

	if ((q = strdup(resp)) == NULL) {
		DNPRINTF(SWM_D_MISC, "strdup: %s", strerror(errno));
		return;
	}
	p = strchr(q, ':');
	if (p != NULL)
		*p = '\0';
	ws_idx = strtoint32(q, 1, workspace_limit, &fail) - 1;
	if (fail) {
		DNPRINTF(SWM_D_MISC, "integer conversion failed for %s\n", q);
		free(q);
		return;
	}
	free(q);

	ws = get_workspace(search_r->s, ws_idx);
	if (ws)
		switchws(search_r->s, ws, false,
		    follow_mode(SWM_FOCUS_TYPE_WORKSPACE));
}

/*
 * search_resp_search_window: focus the window whose search index matches
 * the leading integer in resp.
 * Extracted from spectrwm.c's search_resp_search_window().
 */
static void
search_resp_search_window(const char *resp)
{
	char			*s, *p;
	int			idx, fail;
	struct search_window	*sw;

	DNPRINTF(SWM_D_MISC, "resp: %s\n", resp);

	if ((s = strdup(resp)) == NULL) {
		DNPRINTF(SWM_D_MISC, "strdup: %s", strerror(errno));
		return;
	}
	p = strchr(s, ':');
	if (p != NULL)
		*p = '\0';
	idx = strtoint32(s, 1, INT_MAX, &fail);
	if (fail) {
		DNPRINTF(SWM_D_MISC, "integer conversion failed for %s\n", s);
		free(s);
		return;
	}
	free(s);

	TAILQ_FOREACH(sw, &search_wl, entry)
		if (idx == sw->idx) {
			focus_win(sw->win->s, sw->win);
			break;
		}
}

#define MAX_RESP_LEN	1024

/*
 * search_do_resp: read the dmenu/search response from select_resp_pipe
 * and dispatch on search_resp_action.
 * Extracted from spectrwm.c's search_do_resp().
 */
static void
search_do_resp(void)
{
	ssize_t	rbytes;
	char	*resp;
	size_t	len;

	DNPRINTF(SWM_D_MISC, "begin\n");

	search_resp = 0;
	searchpid = 0;

	if ((resp = calloc(1, MAX_RESP_LEN + 1)) == NULL) {
		warn("search: calloc");
		goto done;
	}

	rbytes = read(select_resp_pipe[0], resp, MAX_RESP_LEN);
	if (rbytes <= 0) {
		warn("search: read error");
		goto done;
	}
	resp[rbytes] = '\0';

	/*
	 * XXX: Older versions of dmenu (at least pre 4.4.1) do not send a
	 * newline, so work around that by sanitizing the resp now.
	 */
	resp[strcspn(resp, "\n")] = '\0';
	len = strlen(resp);

	switch (search_resp_action) {
	case SWM_SEARCH_UNICONIFY:
		search_resp_uniconify(resp, len);
		break;
	case SWM_SEARCH_NAME_WORKSPACE:
		search_resp_name_workspace(resp, len);
		break;
	case SWM_SEARCH_SEARCH_WORKSPACE:
		search_resp_search_workspace(resp);
		break;
	case SWM_SEARCH_SEARCH_WINDOW:
		search_resp_search_window(resp);
		break;
	}

done:
	if (search_resp_action == SWM_SEARCH_SEARCH_WINDOW)
		search_win_cleanup();

	search_resp_action = SWM_SEARCH_NONE;
	close(select_resp_pipe[0]);
	free(resp);

	xcb_flush(conn);
	DNPRINTF(SWM_D_MISC, "done\n");
}

/* --- Backend action handlers ---------------------------------------------- */

/*
 * spawn: Action handler — fork and exec a program.
 *
 * This is the action-dispatch wrapper.  The child process closes the
 * X connection FD, sets up the environment, and execs the program.
 *
 * spawn() itself does a simple fork+exec of a->argv; the
 * $bar_color/$region_index/etc. variable substitution happens ahead of
 * time in spawn_expand(), called by spawn_custom() (x11_action.c) for
 * configured "program" spawns.
 */
void
spawn(int ws_idx, union swm_arg *a, unsigned int flags)
{
	int	fd;
	char	*ret = NULL;

	if (a == NULL || a->argv[0] == NULL)
		return;

	DNPRINTF(SWM_D_SPAWN, "ws:%d f:%#x %s\n", ws_idx, flags, a->argv[0]);

	/*
	 * This function is called in an already-forked child process.
	 * It must never return — it execs or _exit()s.
	 */
	close(xcb_get_file_descriptor(conn));

	if (flags & SWM_SPAWN_WS) {
		if (asprintf(&ret, "%d", ws_idx) == -1) {
			warn("spawn: asprintf SWM_WS");
			_exit(1);
		}
		setenv("_SWM_WS", ret, 1);
		free(ret);
		ret = NULL;
	}

	if (setsid() == -1) {
		warn("spawn: setsid");
		_exit(1);
	}

	if (flags & SWM_SPAWN_CLOSE_FD) {
		/*
		 * Close stdin and stdout to prevent interaction
		 * between apps and the baraction script.
		 * Leave stderr open to record errors.
		 */
		if ((fd = open(_PATH_DEVNULL, O_RDWR, 0)) == -1) {
			warn("spawn: open");
			_exit(1);
		}
		dup2(fd, STDIN_FILENO);
		dup2(fd, STDOUT_FILENO);
		if (fd > 2)
			close(fd);
	}

	closefrom(STDERR_FILENO + 1);

	if (signal(SIGPIPE, SIG_DFL) == SIG_ERR) {
		warn("could not reset SIGPIPE");
		_exit(1);
	}

	execvp(a->argv[0], a->argv);
	warn("spawn: execvp %s", a->argv[0]);
	_exit(1);
}

/*
 * spawn_expand: expand $variables in a spawn program's arguments.
 * Extracted from spectrwm.c:11717.
 */
static char *
getcolorrgb(struct swm_screen *s, int c, int i)
{
	uint32_t	pixel;
	char		*str;

	pixel = getcolorpixel(s, c, i);
	if (asprintf(&str, "rgb:%02x/%02x/%02x",
	    (pixel >> 16) & 0xff, (pixel >> 8) & 0xff, pixel & 0xff) == -1)
		err(1, "getcolorrgb");
	return (str);
}

int
spawn_expand(struct swm_screen *s, struct spawn_prog *prog, int wsid,
    char ***ret_args)
{
	struct swm_region	*r;
	int			i, c;
	char			*ap, **real_args;

	r = get_current_region(s);

	DNPRINTF(SWM_D_SPAWN, "%s\n", prog->name);

	/* make room for expanded args */
	if ((real_args = calloc(prog->argc + 1, sizeof(*real_args))) == NULL)
		err(1, "spawn_custom: calloc real_args");

	/* Expand spawn args into real_args. */
	for (i = c = 0; i < prog->argc; i++) {
		ap = prog->argv[i];
		DNPRINTF(SWM_D_SPAWN, "raw arg: %s\n", ap);
		if (strcasecmp(ap, "$bar_border") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_BAR_BORDER, 0);
		} else if (strcasecmp(ap, "$bar_color") == 0) {
			real_args[c] = getcolorrgb(s, SWM_S_COLOR_BAR, 0);
		} else if (strcasecmp(ap, "$bar_color_selected") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_BAR_SELECTED, 0);
		} else if (strcasecmp(ap, "$bar_font") == 0) {
			if ((real_args[c] = strdup(bar_fonts)) == NULL)
				err(1, "spawn_custom: bar_fonts strdup");
		} else if (strcasecmp(ap, "$bar_font_color") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_BAR_FONT, 0);
		} else if (strcasecmp(ap, "$bar_font_color_selected") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_BAR_FONT_SELECTED, 0);
		} else if (strcasecmp(ap, "$color_focus") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_FOCUS, 0);
		} else if (strcasecmp(ap, "$color_focus_free") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_FOCUS_FREE, 0);
		} else if (strcasecmp(ap, "$color_focus_maximized") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_FOCUS_MAXIMIZED, 0);
		} else if (strcasecmp(ap, "$color_focus_maximized_free") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_FOCUS_MAXIMIZED_FREE, 0);
		} else if (strcasecmp(ap, "$color_unfocus") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_UNFOCUS, 0);
		} else if (strcasecmp(ap, "$color_unfocus_free") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_UNFOCUS_FREE, 0);
		} else if (strcasecmp(ap, "$color_unfocus_maximized") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_UNFOCUS_MAXIMIZED, 0);
		} else if (strcasecmp(ap,
		    "$color_unfocus_maximized_free") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE,
			    0);
		} else if (strcasecmp(ap, "$color_urgent") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_URGENT, 0);
		} else if (strcasecmp(ap, "$color_urgent_free") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_URGENT_FREE, 0);
		} else if (strcasecmp(ap, "$color_urgent_maximized") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_URGENT_MAXIMIZED, 0);
		} else if (strcasecmp(ap,
		    "$color_urgent_maximized_free") == 0) {
			real_args[c] =
			    getcolorrgb(s, SWM_S_COLOR_URGENT_MAXIMIZED_FREE,
			    0);
		} else if (strcasecmp(ap, "$region_index") == 0) {
			if (asprintf(&real_args[c], "%d",
			    get_region_index(r)) < 1)
				err(1, "spawn_custom: region_index asprintf");
		} else if (strcasecmp(ap, "$workspace_index") == 0) {
			if (asprintf(&real_args[c], "%d", wsid + 1) < 1)
				err(1, "spawn_custom: workspace_index asprintf");
		} else if (strcasecmp(ap, "$dmenu_bottom") == 0) {
			if (!bar_at_bottom)
				continue;
			if ((real_args[c] = strdup("-b")) == NULL)
				err(1, "spawn_custom: dmenu_bottom strdup");
		} else {
			/* no match --> copy as is */
			if ((real_args[c] = strdup(ap)) == NULL)
				err(1, "spawn_custom: arg strdup");
		}
		DNPRINTF(SWM_D_SPAWN, "cooked arg: %s\n", real_args[c]);
		++c;
	}

	*ret_args = real_args;
	return (c);
}

/* spawn_custom: defined in x11_action.c */
/* print_win_geom: defined in x11_randr.c */

void
quit(struct swm_screen *s, union swm_arg *a, int n)
{
	(void)s; (void)a; (void)n;
	running = 0;
}

void
restart(struct swm_screen *s, union swm_arg *a, int n)
{
	(void)s;
	(void)n;

	DNPRINTF(SWM_D_MISC, "%s\n", start_argv[0]);

	shutdown_cleanup();
	/* Gone before the exec; NULL if the exec fails and the loop ends. */
	swm_shutdown(ctx);
	ctx = NULL;

	/*
	 * SWM_RESTART marks the re-exec, whichever flavour: it is unset
	 * again as soon as the configuration has been read, so it never
	 * reaches a child.  SWM_STARTED does reach every child, which
	 * is what it is for, and that makes it useless as a "did I just
	 * re-exec" marker -- a compositor started from a terminal
	 * inside a running session inherits it and would read its own
	 * cold start as a restart.  Only restart-of-day clears
	 * SWM_STARTED, because that is how the start-of-day spawns run
	 * again.
	 */
	setenv("SWM_RESTART", "YES", 1);
	if (a && a->id == SWM_ARG_ID_RESTARTOFDAY)
		unsetenv("SWM_STARTED");

	execvp(start_argv[0], start_argv);
	warn("restart: execvp failed");
	running = 0;
}

/*
 * reapply_quirks: Recompute win->quirks from the current quirks list.
 * Extracted from spectrwm.c's reapply_quirks().
 */
static void
reapply_quirks(struct swm_win *win)
{
	struct swm_quirk	*qp;
	char			*class, *instance, *name;

	class = X11_WIN(win)->ch.class_name ?
	    X11_WIN(win)->ch.class_name : (char *)"";
	instance = X11_WIN(win)->ch.instance_name ?
	    X11_WIN(win)->ch.instance_name : (char *)"";
	name = get_win_name(X11_WIN(win)->id);
	win->quirks = 0;
	TAILQ_FOREACH(qp, &quirks, entry) {
		if (regexec(&qp->regex_class, class, 0, NULL, 0) == 0 &&
		    regexec(&qp->regex_instance, instance, 0, NULL, 0) == 0 &&
		    regexec(&qp->regex_name, name, 0, NULL, 0) == 0 &&
		    (qp->type == 0 || win->type & qp->type)) {
			DNPRINTF(SWM_D_CLASS, "matched quirk: %s:%s:%s:%u "
			    "mode: %u, mask: %#x, ws: %d\n", qp->class,
			    qp->instance, qp->name, qp->type, qp->mode,
			    qp->quirk, qp->ws);
			switch (qp->mode) {
			case SWM_ASOP_ADD:
				win->quirks |= qp->quirk;
				break;
			case SWM_ASOP_SUBTRACT:
				win->quirks &= ~qp->quirk;
				break;
			case SWM_ASOP_BASIC:
			default:
				win->quirks = qp->quirk;
				break;
			}
		}
	}
	free(name);
}

/*
 * reload: Action handler — reload configuration file.
 *
 * Resets all config to defaults, then re-reads the config file.
 * Updates bars, stacking, and focus on all screens.
 */
void
reload(struct swm_screen *s, union swm_arg *a, int n)
{
	struct swm_region	*r;
	struct stat		 sb;
	FILE			*fp = NULL;
	bool			 had_conf;
	int			 i;

	(void)s;
	(void)a;
	(void)n;

	DNPRINTF(SWM_D_CONF, "previous conf_file: %s\n",
	    conf_file ? conf_file : "(null)");

	had_conf = (conf_file != NULL);

	if (conf_file == NULL || !conf_file_user || (conf_file_user &&
	    (stat(conf_file, &sb) == -1 || !S_ISREG(sb.st_mode)))) {
		free(conf_file);
		conf_file_user = false;
		conf_file = scan_config();
	}

	/*
	 * Open it before anything is torn down, the way the Wayland
	 * backend does.  A reload that cannot read its file must change
	 * nothing: everything below this point clears the bindings, the
	 * quirks, the spawns and the colors, and a file that turns out
	 * to be unreadable after that leaves the user on compiled-in
	 * defaults with no way back but a restart.  stat() above is not
	 * the same question -- it answers "is there a regular file",
	 * not "may I read it", and it is skipped entirely for a config
	 * the scan found rather than the operator named.
	 */
	if (conf_file != NULL) {
		fp = fopen(conf_file, "r");
		if (fp == NULL) {
			warnx("reload: %s: %s; keeping the running config",
			    conf_file, strerror(errno));
			return;
		}
	} else if (had_conf) {
		/*
		 * There was one and now there is not.  A file that
		 * cannot be read keeps the running configuration; a
		 * file that has been deleted must too, or the reload
		 * that was meant to pick up an edit silently replaces
		 * every binding, quirk, color and spawn with the
		 * compiled-in defaults and says nothing at all.
		 */
		warnx("reload: the configuration is gone; keeping the "
		    "running config");
		return;
	}

	/* Cleanup what will be restored to default. */
	bar_extra_stop();
	clear_quirks();
	clear_spawns();
	clear_bindings();

	for (i = 0; i < num_screens; i++) {
		clear_colors(&screens[i].base);
		xft_free(&screens[i]);
		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			bar_cleanup(r);
	}

	if (bar_fontnames) {
		for (i = 0; i < num_xftfonts; i++)
			free(bar_fontnames[i]);
		free(bar_fontnames);
		bar_fontnames = NULL;
		num_xftfonts = 0;
		font_pua_index = 0;
	}

	if (bar_fs) {
		XFreeFontSet(display, bar_fs);
		bar_fs = NULL;
	}

	/* Restore defaults via libswm. */
	swm_reload_config(ctx, NULL);
	for (i = 0; i < num_screens; i++)
		setup_colors(&screens[i].base);
	setup_spawn();

	/*
	 * The parse stops at the first line it cannot take, so what
	 * follows that line is not applied.  Say so: everything after
	 * it is gone until the file is fixed, and the only other
	 * evidence is one warning on a stderr that goes to
	 * ~/.xsession-errors.
	 */
	if (fp != NULL && conf_load_fp(fp, conf_file) != 0)
		warnx("reload: the configuration did not parse; the lines "
		    "before the one named above were applied");

	setup_marks();
	setup_fonts();
	validate_spawns();

	for (i = 0; i < num_screens; i++) {
		struct swm_win		*w;
		struct swm_workspace	*ws;

		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			bar_setup(r);

		/* Update quirks on currently managed windows. */
		TAILQ_FOREACH(w, &screens[i].base.managed, manage_entry) {
			reapply_quirks(w);
			draw_frame(w);
		}

		refresh_stack(&screens[i].base);
		update_stacking(&screens[i].base);
		refresh_strut(&screens[i].base);
		update_layout(&screens[i].base);
		update_mapping(&screens[i].base);

		/* Refocus. */
		if (screens[i].base.r_focus) {
			r = screens[i].base.r_focus;
			screens[i].base.r_focus = NULL;
			set_region(r);
		} else {
			r = TAILQ_FIRST(&screens[i].base.rl);
			if (r)
				focus_region(r);
		}

		/* Unmap workspaces that are no longer visible. */
		RB_FOREACH(ws, swm_workspace_tree, &screens[i].base.workspaces)
			if (ws->r == NULL)
				unmap_workspace(ws);

		ewmh_update_workspaces(&screens[i].base);
		update_bars(&screens[i].base);
	}

	for (i = 0; i < num_screens; i++) {
		grabkeys(&screens[i].base);
		grabbuttons(&screens[i].base);
	}

	DNPRINTF(SWM_D_CONF, "done\n");
}
