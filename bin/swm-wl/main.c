/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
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
 * scrotwmos Wayland backend — wlroots-based compositor.
 *
 * Uses libswm for tiling layout computation and keybind management.
 * The scene graph API handles all rendering; this file wires wlroots
 * events to libswm state changes and applies the computed geometries.
 */

#include "wl.h"
#include "bin/swm-wl/wl_answer.h"
#include "wl_clip.h"
#include "wl_close.h"
#include "wl_menu.h"
#include "wl_log.h"
#include "lib/libbus/bus_msg.h"

#include <wlr/backend/drm.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_switch.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>

#include <drm_fourcc.h>
#ifndef SWM_DOM0
#include <gbm.h>		/* probe_dmabuf; the dom0 refuses linux-dmabuf */
#endif
#include <xf86drm.h>

#include <linux/input-event-codes.h>
#include <arpa/inet.h>			/* net_dns */

#include "lib/libkeys/keys.h"		/* KEYS_LAYOUT_FILE */
#include "lib/libsession/alert.h"
#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_ntp.h"
#include "lib/libsession/helper.h"	/* HELPER_DEVICE_* */
#include "lib/libsession/privsep.h"
#include "lib/libsession/session.h"	/* session_allow_host_rootfs */
#include "lib/libsession/stop_order.h"
#ifdef SWM_DOM0
#include "lib/libsession/seat.h"	/* SEAT_SOCK_PATH for the PID 1 bringup */
#include <sys/mount.h>			/* Linux mount(2) for the PID 1 bringup */
#include <sys/statvfs.h>		/* the flags /dev got */
#include <sys/syscall.h>		/* the compositor's filter */
#include <linux/seccomp.h>
#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_dom0.h"
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_shm.h>
#include <glob.h>			/* the render nodes' modes */
#endif

#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* The version and build, set for this file alone by the Makefile. */
#ifndef SWM_VERSION
#error "SWM_VERSION: the Makefile sets it from release/VERSION"
#endif
#ifdef SWM_BUILDSTR
const char	*buildstr = SWM_BUILDSTR;
#else
const char	*buildstr = SWM_VERSION;
#endif

#define MIN_WIN_SIZE		50	/* minimum window dimension in pixels */
#define EVDEV_XKB_OFFSET	8	/* evdev keycode to xkb offset */
#define KB_REPEAT_RATE		25	/* keys per second */
#define KB_REPEAT_DELAY		600	/* milliseconds before repeat starts */
#define DEFAULT_CURSOR_SIZE	24	/* default xcursor size in pixels */
#define DEFAULT_ACCEL_SPEED	1.0	/* libinput pointer speed (-1.0..1.0) */
#define DMABUF_PROBE_SIZE	64	/* test buffer for dmabuf probe */
#define LINUX_DMABUF_VERSION	4	/* linux-dmabuf protocol version */

/* --- Globals ------------------------------------------------------------- */

struct swm_ctx		*ctx;
struct wl_screen	 wscr;

struct wl_display	*wl_dpy;
struct wlr_backend	*backend;
struct wlr_renderer	*renderer;
struct wlr_allocator	*allocator;
struct wlr_scene	*scene;
struct wlr_scene_output_layout *scene_layout;
struct wlr_output_layout *output_layout;
struct wlr_session	*session;
struct wlr_xdg_shell	*xdg_shell;
struct wlr_xdg_activation_v1 *xdg_activation;
struct wlr_cursor	*cursor;
struct wlr_xcursor_manager *cursor_mgr;
struct wlr_seat		*seat;

struct wlr_scene_tree	*desktop_tree;	/* the sessions', the bar: below dom0's */
struct wlr_scene_tree	*dom0_tree;	/* the band, the lock, the panels */
struct wlr_scene_tree	*tile_tree;	/* scene subtree for tiled windows */
struct wlr_scene_tree	*fullscreen_tree; /* above bar, for fullscreen windows */
struct wlr_scene_tree	*or_tree;	/* XWayland override-redirect windows */

struct wlr_foreign_toplevel_manager_v1 *ftl_mgr;

static struct wlr_idle_inhibit_manager_v1 *idle_inhibit_mgr;
static struct wlr_idle_notifier_v1 *idle_notifier;

static struct wlr_output_manager_v1 *output_mgr;
static struct wl_listener output_mgr_apply_listener;
static struct wl_listener output_mgr_test_listener;

static struct wlr_gamma_control_manager_v1 *gamma_ctrl_mgr;
static struct wl_listener gamma_set_listener;

static struct wlr_pointer_constraints_v1 *pointer_constraints;
static struct wlr_cursor_shape_manager_v1 *cursor_shape_mgr;
static struct wlr_pointer_constraint_v1 *active_constraint;
static struct wl_listener new_constraint_listener;
static struct wl_listener constraint_commit_listener;

static struct wlr_server_decoration_manager *server_deco_mgr;

static struct wlr_output_power_manager_v1 *output_power_mgr;
static struct wl_listener output_power_set_mode_listener;

static struct wlr_keyboard_shortcuts_inhibit_manager_v1 *kb_shortcuts_inhibit_mgr;
static struct wl_listener new_kb_shortcuts_inhibitor_listener;
static struct wlr_keyboard_shortcuts_inhibitor_v1 *active_kb_shortcuts_inhibitor;

static struct wlr_tearing_control_manager_v1 *tearing_ctrl_mgr;

/* --- IME relay (text_input_v3 + input_method_v2) ------------------------- */

static struct wlr_text_input_manager_v3	*text_input_mgr;
static struct wlr_input_method_manager_v2	*input_method_mgr;
static struct wl_listener new_text_input_listener;
static struct wl_listener new_input_method_listener;

/*
 * Active input method connected to this seat.  Only one can be active;
 * a new connection destroys the previous one.
 */
static struct wlr_input_method_v2	*active_input_method;
static struct wl_listener		 im_commit_listener;
static struct wl_listener		 im_new_popup_listener;
static struct wl_listener		 im_grab_kb_listener;
static struct wl_listener		 im_destroy_listener;

/*
 * Per-text-input bookkeeping.  Each client's text input is tracked in a
 * linked list so the relay can find the one for the currently focused surface.
 */
struct text_input {
	struct wlr_text_input_v3	*wlr_ti;
	struct wl_listener		 enable;
	struct wl_listener		 commit;
	struct wl_listener		 disable;
	struct wl_listener		 destroy;
	struct wl_list			 link;	/* text_input_list */
};

static struct wl_list	text_input_list;

/* start_argv removed: the Wayland backend does re-exec via action_restart;
 * re-add when that path is implemented. */

uint64_t		 next_handle;
static struct wl_list	 outputs;		/* list of struct wl_output */
static struct wlr_compositor	*compositor;
#ifdef SWM_DOM0
static void	dom0_first_frame(void);
#endif
static int		 next_ws_idx;		/* next workspace for new output */

/* --- Interactive move/resize state --------------------------------------- */

enum cursor_mode {
	CURSOR_NORMAL,
	CURSOR_MOVE,
	CURSOR_RESIZE
};

static enum cursor_mode	 grab_mode;
struct wl_win		*grab_win;
static double		 grab_x, grab_y;	/* cursor pos at grab start */
static struct swm_geometry grab_geo;		/* window geo at grab start */

/* Resize edge detection bits. */
#define RESIZE_TOP	(1 << 0)
#define RESIZE_BOTTOM	(1 << 1)
#define RESIZE_LEFT	(1 << 2)
#define RESIZE_RIGHT	(1 << 3)

static uint32_t		 resize_edges;		/* active edges during resize */
static bool		 resize_centered;	/* resize from center */

/* Listeners for server-level events. */
static struct wl_listener new_output_listener;
static struct wl_listener output_layout_change_listener;

/*
 * Set once the teardown in main() begins.  The scene graph is
 * destroyed before the backend is, and destroying the backend hands
 * every output a destroy event — so a handler that lays windows out
 * or asks the scene what is under the pointer would be walking a tree
 * that is already gone.
 */
static struct wl_listener new_input_listener;
static struct wl_listener new_virtual_pointer_listener;
static struct wl_listener new_virtual_keyboard_listener;
static struct wl_listener new_toplevel_listener;
static struct wl_listener new_popup_listener;
static struct wl_listener xdg_activation_request_activate_listener;
static struct wl_listener cursor_motion_listener;
static struct wl_listener cursor_motion_abs_listener;
static struct wl_listener cursor_button_listener;
static struct wl_listener cursor_axis_listener;
static struct wl_listener cursor_frame_listener;
static struct wl_listener seat_request_cursor_listener;
static struct wl_listener cursor_shape_request_listener;
static struct wl_listener new_xdg_decoration_listener;

static struct wlr_xdg_decoration_manager_v1	*xdg_deco_mgr;

static struct wl_event_source	*bar_timer;
static struct wl_event_source	*sigchld_source;
static bool			 started;	/* the config has been applied */
static struct wl_event_source	*sigint_source;
static struct wl_event_source	*sigterm_source;
static struct wl_event_source	*sighup_source;

/* --- dmenu search state ---------------------------------------------------- */

enum search_action {
	SEARCH_NONE,
	SEARCH_DISPOSABLE,
	SEARCH_NAME_WORKSPACE,
	SEARCH_UNICONIFY,
	SEARCH_WIN,
	SEARCH_WORKSPACE
};

static enum search_action	 search_resp_action = SEARCH_NONE;
static int			 search_resp_fd = -1;
static pid_t			 search_pid = -1;
static void	search_cleanup(void);
static int	search_start(const char *, int [2], int [2]);
static FILE	*search_list(enum search_action);
static void	focus_ws_target(struct swm_workspace *, struct wl_win *);
static struct wl_event_source	*search_event_source;
static struct wl_event_source	*search_timer;

static struct wl_event_source	*privsep_watch_source;

#ifdef SWM_DOM0
/* Set by action_poweroff(); main() exits PRIVSEP_EXIT_POWEROFF so the root
 * monitor, as PID 1, powers the box off (dom0 power button).  SWM_DOM0 is
 * set ONLY by the dom0 appliance build, so this whole feature is absent from
 * the naked and byol compositors -- the power button cannot act there, by
 * compilation and not merely by config. */
static int			poweroff_requested;
/* Set by action_reboot() (F10): main() exits PRIVSEP_EXIT_REBOOT. */
static int			reboot_requested;
#endif

static void	restack_ws(struct swm_screen *, struct swm_region *);
static void	win_group_reparent(struct swm_win *, struct wlr_scene_tree *);

static int	term_requested;		/* SIGINT/SIGTERM ended the loop */

/*
 * Handle SIGINT/SIGTERM: terminate the event loop so the cleanup path
 * (wlr_backend_destroy, wl_display_destroy) runs.  Without this, a
 * Ctrl-C or kill leaves the VT in graphics mode and DRM master held,
 * preventing subsequent X server or compositor starts.  It asks the end
 * of the sessions too (the_end).
 */
static int
sigterm_handler(int signal, void *data)
{
	(void)signal;
	(void)data;

	term_requested = 1;
	wl_display_terminate(wl_dpy);
	return (0);
}

/*
 * The end's programs, the loop run on so the display stays while they
 * stop: each window's close, SIGHUP, SIGTERM, SIGKILL in turn
 * (stop_order.h), as a session's compositor stops its own
 * (bin/scrotwmd/main.c).  16 s, below END_WAIT_MS.
 */
static const struct stop_plan	end_plan = {
	.close_ms = 4000,
	.hup_ms = 4000,
	.term_ms = 6000,
	.kill_ms = 2000,
};
#define END_WAIT_MS	19000	/* as dom0's eye, EYE_WAIT_MS */
#define END_STEP_MS	100

/*
 * The end's close (stop_order, wl_close.h): to each host program's
 * toplevel, mapped or not, and each managed X11 window that takes
 * WM_DELETE_WINDOW (xwl_close_stop).  A session's windows are its
 * compositor's to close, in its own stop.
 */
static int
end_close(void *arg)
{
	struct swm_workspace	*ws;
	struct swm_win		*w;
	int			 i, n;

	(void)arg;
	n = wl_close_toplevels(xdg_shell, 0);
	for (i = 0; i < workspace_limit; i++) {
		if ((ws = workspace_lookup(&wscr.base, i)) == NULL)
			continue;
		TAILQ_FOREACH(w, &ws->winlist, entry)
			if (WL_WIN(w)->is_xwayland)
				n += xwl_close_stop(WL_WIN(w));
	}
	if (n > 0)
		warnx("stop: %d windows asked to close", n);
	return (wl_close_left());
}

static void
end_dispatch(void *arg, int ms)
{
	(void)arg;
	wl_display_flush_clients(wl_dpy);
	(void)wl_event_loop_dispatch(wl_display_get_event_loop(wl_dpy), ms);
}

/*
 * After the loop: SIGTERM (runit's stop of byol's swm-wl at power off)
 * tells every session to stop at once, as dom0's power off does
 * (panel_the_end), and the host's programs stop in order meanwhile.  The
 * loop runs on till each session is gone, END_WAIT_MS at most; one left
 * then is hurried, and the teardown ends it.  The dom0 has its eye for
 * this; its SIGTERM is its monitor's end, with nothing to wait for.
 */
static void
the_end(void)
{
	pid_t		pg[SPAWN_PIDS_END];
	struct stop_res	res;
	uint64_t	t0 = session_now_ms();
	int		n, hold = 0;

#ifndef SWM_DOM0
	if (term_requested && session_bus_left() > 0) {
		session_bus_stop_all();
		warnx("end: %d sessions told to stop",
		    session_bus_left());
		hold = 1;
	}
#endif
	n = spawn_pid_take(pg, SPAWN_PIDS_END);
	stop_order(pg, n, &end_plan, end_close, end_dispatch, NULL, &res);
	if (n > 0)
		warnx("stop: %d closed, %d killed",
		    res.close + res.hup + res.term, res.killed);
	while (hold && session_bus_left() > 0 &&
	    session_now_ms() - t0 < END_WAIT_MS)
		end_dispatch(NULL, END_STEP_MS);
	if (hold && session_bus_left() > 0) {
		warnx("end: %d sessions not stopped, ended",
		    session_bus_left());
		session_bus_hurry();
	}
}

/*
 * The privsep monitor's end of the control socketpair: readable while a
 * reply to a call not waited on is to come (privsep_async_watch), one
 * taken (privsep_async_take).  Hung up: the root monitor is gone, so
 * privileged session operations are dead and root-owned session
 * children have no keeper.  Shut down cleanly.
 */
static int
privsep_monitor_hup_handler(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)data;

	if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) == 0) {
		if (mask & WL_EVENT_READABLE)
			(void)privsep_async_take();
		return (0);
	}
	warnx("privsep monitor died; shutting down");
	wl_display_terminate(wl_dpy);
	return (0);
}

/* Calls that failed before they were sent: their dones, from the loop. */
static void
privsep_monitor_flush(void *data)
{
	(void)data;
	privsep_async_flush();
}

/* One failed: its done from an idle source, never inside its asker. */
static void
privsep_monitor_defer(void)
{
	if (wl_event_loop_add_idle(wl_display_get_event_loop(wl_dpy),
	    privsep_monitor_flush, NULL) == NULL)
		warnx("privsep: a failed call's answer not scheduled");
}

/* The stream to the monitor dead: said, raised; it is used no more. */
static void
privsep_monitor_dead(void)
{
	warnx("privsep: the stream to the monitor is out of step: no "
	    "panel, session start or unlock through it");
	guru_raise(ALERT_DOM0_MONITOR, ALERT_OBJ_NONE, NULL, 1);
	guru_refresh();
	dom0_lock_monitor_lost();
}

/* A reply to come, or none: the monitor's end watched readable, or not. */
static void
privsep_monitor_watch(int on)
{
	if (privsep_watch_source != NULL)
		(void)wl_event_source_fd_update(privsep_watch_source,
		    on ? WL_EVENT_READABLE : 0);
}

/*
 * Reap child processes via the event loop instead of signal(SIGCHLD,
 * SIG_IGN).  SIG_IGN causes the kernel to auto-reap ALL descendants,
 * including XWayland's xkbcomp child — that makes pclose()/waitpid()
 * inside XWayland return ECHILD, and XWayland's keyboard init fails
 * with "Failed to compile keymap".
 *
 * waitpid(-1) here can also win the race against wlroots' own
 * waitpid for its Xwayland fork; wlroots tolerates exactly that
 * (xwayland/server.c) and recovers via its notify pipe — do not
 * "fix" this into SIG_IGN.  Session host pids are handed to
 * bus_session_pid_reaped() so no destroy path ever signals a
 * reaped — possibly recycled — pid.
 */
static int
sigchld_handler(int signal, void *data)
{
	pid_t	pid;
	int	status;

	(void)signal;
	(void)data;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		bar_script_reaped(pid);
		if (pid == search_pid)
			search_pid = -1;
		spawn_pid_reaped(pid);
		bus_session_pid_reaped(pid, status);
	}
	return (0);
}

/*
 * SIGHUP: reload config, matching spectrwm behavior.
 * Unlike SIGTERM/SIGINT (which terminate the compositor), SIGHUP
 * triggers a soft config reload — re-parse the config file and
 * re-apply settings without restarting.
 *
 * This handler runs within the Wayland event loop dispatch (not
 * a raw async signal handler), so it can safely call action_reload()
 * directly.
 */
static void	action_reload(void);	/* forward decl */
static void	settings_devices(void);

static int
sighup_handler(int signal, void *data)
{
	(void)signal;
	(void)data;

	warnx("SIGHUP received, reloading config");
	action_reload();
	return (0);
}

/* --- dmabuf probe -------------------------------------------------------- */

/*
 * Probe whether the DRM driver can actually round-trip a dmabuf
 * buffer: create a small GBM buffer, export as dmabuf fd, re-import
 * via PRIME, and close the handle.  Some drivers (vmwgfx) advertise
 * PRIME support via EGL but drmCloseBufferHandle() fails with EINVAL,
 * which causes a fatal Wayland protocol error when a client submits
 * a dmabuf.
 */
#ifndef SWM_DOM0
static bool
probe_dmabuf(int drm_fd)
{
	struct gbm_device	*gbm;
	struct gbm_bo		*bo;
	uint32_t		 h = 0;
	int			 probe_fd, dfd;
	bool			 ok = false;

	probe_fd = dup(drm_fd);
	if (probe_fd < 0)
		return (false);

	gbm = gbm_create_device(probe_fd);
	if (gbm == NULL) {
		close(probe_fd);
		return (false);
	}

	bo = gbm_bo_create(gbm, DMABUF_PROBE_SIZE, DMABUF_PROBE_SIZE,
	    GBM_FORMAT_ARGB8888, GBM_BO_USE_RENDERING);
	if (bo == NULL)
		goto out;

	dfd = gbm_bo_get_fd(bo);
	if (dfd < 0)
		goto out_bo;

	if (drmPrimeFDToHandle(drm_fd, dfd, &h) == 0 &&
	    drmCloseBufferHandle(drm_fd, h) == 0)
		ok = true;

	close(dfd);
out_bo:
	gbm_bo_destroy(bo);
out:
	gbm_device_destroy(gbm);
	close(probe_fd);
	return (ok);
}
#endif	/* !SWM_DOM0 */

/* --- Bar external script (bar_action) ------------------------------------ */

/* The bar script (libswm bar_script.c): its pipe in the event loop. */
static struct wl_event_source	*bar_extra_source;
static void			 bar_extra_stop(void);

/*
 * The names of the two display sockets this compositor owns: its
 * Wayland socket, and its XWayland's DISPLAY.  Both are chosen at
 * runtime and known only here, so a child that wants to reach either
 * has to be told.  They are the compositor's outputs, not the
 * operator's environment -- so they go into each spawned child's env
 * at fork, and the compositor's own env is never touched.
 */
static const char	*wl_socket_name;

/*
 * Hand a child wayland_setenv's lines and the display sockets, in the
 * child, after the last fork.  Called after closefrom() in every spawn
 * path, autorun's (stubs.c spawn) included, and before the spawn's own
 * _SWM_WS and XDG_ACTIVATION_TOKEN: a wayland_setenv line names neither
 * those nor (the sockets go last here) another display.
 */
void
spawn_export_display(void)
{
	spawn_env_apply();
	if (wl_socket_name != NULL)
		setenv("WAYLAND_DISPLAY", wl_socket_name, 1);
	{
		const char	*dn = xwl_display_name();

		if (dn != NULL)
			setenv("DISPLAY", dn, 1);
	}
}

static int
bar_extra_read(int fd, uint32_t mask, void *data)
{
	int	rc = 0;

	(void)fd;
	(void)data;
	if (mask & WL_EVENT_READABLE)
		rc = bar_script_read();
	if (rc < 0 || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
		bar_extra_stop();	/* gone, hung up, or broke */
		bar_update();
	} else if (rc > 0)
		bar_update();
	return (0);
}

static void
bar_extra_stop(void)
{
	bar_script_stop();
	if (bar_extra_source != NULL) {
		wl_event_source_remove(bar_extra_source);
		bar_extra_source = NULL;
	}
}

static void
bar_extra_setup(void)
{
	bar_extra_stop();

	if (bar_argv[0] == NULL || bar_argv[0][0] == '\0')
		return;
#ifdef SWM_DOM0
	if (swm_is_pid1) {
		warnx("bar_action: " DOM0_RUNS_NOTHING);
		guru_raise(ALERT_SPAWN_DOM0, ALERT_OBJ_NONE, NULL, 1);
		guru_refresh();
		return;
	}
#endif

	if (bar_script_start(spawn_export_display) < 0)
		return;
	bar_extra_source = wl_event_loop_add_fd(
	    wl_display_get_event_loop(wl_dpy), bar_script_fd,
	    WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
	    bar_extra_read, NULL);
	if (bar_extra_source == NULL) {
		warnx("bar_extra_setup: wl_event_loop_add_fd failed");
		bar_extra_stop();
	}
}

/* --- Bar timer ----------------------------------------------------------- */

/*
 * Timer callback: update the bar every second for the clock.
 */
static int
bar_timer_cb(void *data)
{
	(void)data;
	bar_update();
	wl_event_source_timer_update(bar_timer, 1000);
	return (0);
}

/* --- Forward declarations ------------------------------------------------ */

void	relay_handle_focus_change(struct wlr_surface *);

/* --- Helpers ------------------------------------------------------------- */

/*
 * Find the wl_win for a given wlr_scene_node by walking up the tree
 * until we find a node with user data set.
 */
static struct wl_win *
wl_win_from_node(struct wlr_scene_node *node)
{
	struct wlr_scene_tree	*tree;

	while (node != NULL) {
		if (node->data != NULL)
			return (node->data);
		tree = node->parent;
		if (tree == NULL)
			break;
		node = &tree->node;
	}
	return (NULL);
}

/* --- Window border management -------------------------------------------- */

/* No color (a slot the config emptied) is black, as swm-x11's pixel 0. */
void
color_float(const struct swm_color *c, float rgba[static 4])
{
	rgba[0] = c != NULL ? (float)c->r / 65535.0f : 0.0f;
	rgba[1] = c != NULL ? (float)c->g / 65535.0f : 0.0f;
	rgba[2] = c != NULL ? (float)c->b / 65535.0f : 0.0f;
	rgba[3] = 1.0f;
}

void
argb_to_float(uint32_t argb, float c[static 4])
{
	c[0] = (float)((argb >> 16) & 0xff) / 255.0f;
	c[1] = (float)((argb >> 8) & 0xff) / 255.0f;
	c[2] = (float)(argb & 0xff) / 255.0f;
	c[3] = 1.0f;
}

/*
 * border_get_color: the color slot for a window given its
 * focused/urgent/free/maximized state.  Priority: focused > urgent >
 * unfocused, each with maximized and free (floating) sub-variants, as
 * swm-x11 (x11_manage.c); libswm's getcolor() falls an unset one back.
 */
static int
border_get_color(struct swm_win *w, bool focused)
{
	bool	isfree, ismax;

	isfree = win_free(w);
	ismax = MAXIMIZED(w);

	if (focused) {
		if (isfree)
			return (ismax ? SWM_S_COLOR_FOCUS_MAXIMIZED_FREE :
			    SWM_S_COLOR_FOCUS_FREE);
		return (ismax ? SWM_S_COLOR_FOCUS_MAXIMIZED :
		    SWM_S_COLOR_FOCUS);
	}
	if (win_urgent(w)) {
		if (isfree)
			return (ismax ? SWM_S_COLOR_URGENT_MAXIMIZED_FREE :
			    SWM_S_COLOR_URGENT_FREE);
		return (ismax ? SWM_S_COLOR_URGENT_MAXIMIZED :
		    SWM_S_COLOR_URGENT);
	}
	if (isfree)
		return (ismax ? SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE :
		    SWM_S_COLOR_UNFOCUS_FREE);
	return (ismax ? SWM_S_COLOR_UNFOCUS_MAXIMIZED : SWM_S_COLOR_UNFOCUS);
}

void
border_create(struct wl_win *ww)
{
	float			 color[4];
	int			 i;

	color_float(getcolor(&wscr.base, SWM_S_COLOR_UNFOCUS, 0), color);
	for (i = 0; i < 4; i++) {
		ww->border[i] = wlr_scene_rect_create(ww->scene_tree,
		    1, 1, color);
		if (ww->border[i] == NULL) {
			warnx("border_create: wlr_scene_rect_create failed");
			continue;
		}
		/* Lower borders below window surface. */
		wlr_scene_node_lower_to_bottom(&ww->border[i]->node);
	}
}

/*
 * A disposable's mark: on its border, dashes of color over black, each
 * MARK_DASH borders long; the compositor's alone, outside the window's
 * box and over its buffer, so no guest draws it or covers it.  Made
 * again at each update, the window's size with it.
 */
#define MARK_BW		2	/* the border at least, border_width 0 too */
#define MARK_DASH	4

static void
mark_side(struct wlr_scene_tree *t, int x, int y, int len, bool across,
    int bw, const float color[4])
{
	struct wlr_scene_rect	*r;
	int			 o, d;

	for (o = 0; o < len; o += 2 * MARK_DASH * bw) {
		d = len - o < MARK_DASH * bw ? len - o : MARK_DASH * bw;
		if ((r = wlr_scene_rect_create(t, across ? d : bw,
		    across ? bw : d, color)) == NULL)
			return;
		wlr_scene_node_set_position(&r->node, across ? x + o : x,
		    across ? y : y + o);
	}
}

void
border_update(struct wl_win *ww, bool focused)
{
	struct swm_win		*w = &ww->w;
	float			 color[4];
	static const float	 black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	bool			 mark;
	int			 bw, i;

	mark = wl_win_is_disposable(ww);
	bw = mark && border_width < MARK_BW ? MARK_BW : border_width;
	if (ww->mark != NULL) {
		wlr_scene_node_destroy(&ww->mark->node);
		ww->mark = NULL;
	}

	/* No border for borderless windows; a disposable's always. */
	if (bw <= 0 || FULLSCREEN(w) || (!w->bordered && !mark)) {
		for (i = 0; i < 4; i++) {
			if (ww->border[i] != NULL)
				wlr_scene_node_set_enabled(
				    &ww->border[i]->node, false);
		}
		return;
	}

	color_float(getcolor(&wscr.base, border_get_color(w, focused), 0),
	    color);

	/*
	 * Per-session color: a window whose workspace runs a session
	 * with a color set carries it on its border, so which session
	 * owns the workspace is visible at a glance and not only on the
	 * one focused window.  Focused full, unfocused dimmed so focus
	 * still reads.  Urgent keeps color_urgent, which is
	 * color_unfocus unless set (spectrwm's default): the session hue
	 * never stands in for it.
	 */
	if (!win_urgent(w) && w->ws != NULL &&
	    ws_spawn_session(w->ws) != NULL &&
	    ws_spawn_session(w->ws)->color != 0) {
		uint32_t	argb = ws_spawn_session(w->ws)->color;
		float		k = focused ? 1.0f : 0.5f;

		color[0] = (float)((argb >> 16) & 0xff) / 255.0f * k;
		color[1] = (float)((argb >> 8) & 0xff) / 255.0f * k;
		color[2] = (float)(argb & 0xff) / 255.0f * k;
	}

	for (i = 0; i < 4; i++) {
		if (ww->border[i] == NULL)
			continue;
		wlr_scene_node_set_enabled(&ww->border[i]->node, true);
		wlr_scene_rect_set_color(ww->border[i], mark ? black : color);
	}
	if (mark && (ww->mark = wlr_scene_tree_create(ww->scene_tree)) !=
	    NULL) {
		mark_side(ww->mark, -bw, -bw, w->g.w + 2 * bw, true, bw, color);
		mark_side(ww->mark, -bw, w->g.h, w->g.w + 2 * bw, true, bw,
		    color);
		mark_side(ww->mark, -bw, 0, w->g.h, false, bw, color);
		mark_side(ww->mark, w->g.w, 0, w->g.h, false, bw, color);
	}

	/* Top: full width across top edge. */
	if (ww->border[0] != NULL) {
		wlr_scene_rect_set_size(ww->border[0],
		    w->g.w + 2 * bw, bw);
		wlr_scene_node_set_position(&ww->border[0]->node,
		    -bw, -bw);
	}

	/* Bottom: full width across bottom edge. */
	if (ww->border[1] != NULL) {
		wlr_scene_rect_set_size(ww->border[1],
		    w->g.w + 2 * bw, bw);
		wlr_scene_node_set_position(&ww->border[1]->node,
		    -bw, w->g.h);
	}

	/* Left: height of content area. */
	if (ww->border[2] != NULL) {
		wlr_scene_rect_set_size(ww->border[2],
		    bw, w->g.h);
		wlr_scene_node_set_position(&ww->border[2]->node,
		    -bw, 0);
	}

	/* Right: height of content area. */
	if (ww->border[3] != NULL) {
		wlr_scene_rect_set_size(ww->border[3],
		    bw, w->g.h);
		wlr_scene_node_set_position(&ww->border[3]->node,
		    w->g.w, 0);
	}

	/*
	 * CSD windows: raise borders above the surface so they cover
	 * transparent rounded corners instead of bleeding through them.
	 * SSD windows: keep borders below the surface (default).  A
	 * disposable's go above, its mark over them: a buffer of its that
	 * passes its box (a SURFACE_DAMAGE larger than the window) covers
	 * neither.
	 */
	for (i = 0; i < 4; i++) {
		if (ww->border[i] == NULL)
			continue;
		if (ww->using_csd || mark)
			wlr_scene_node_raise_to_top(&ww->border[i]->node);
		else
			wlr_scene_node_lower_to_bottom(&ww->border[i]->node);
	}
	if (ww->mark != NULL)
		wlr_scene_node_raise_to_top(&ww->mark->node);
}

/* --- Pointer constraints (zwp_pointer_constraints_v1) --------------------- */

/*
 * Per-constraint bookkeeping, stashed in wlr_pointer_constraint_v1.data.
 */
struct pointer_constraint {
	struct wl_listener	destroy;
};

/*
 * Get the effective constraint region in surface-local coordinates.
 * If the constraint has no explicit region, the whole surface is used.
 */
static void
constraint_get_region(struct wlr_pointer_constraint_v1 *con,
    pixman_region32_t *dest)
{
	pixman_region32_t	surf_region;

	if (pixman_region32_not_empty(&con->region)) {
		pixman_region32_copy(dest, &con->region);
	} else {
		struct wlr_surface	*surf = con->surface;
		pixman_region32_init_rect(dest, 0, 0,
		    surf->current.width, surf->current.height);
		return;
	}

	/* Intersect with surface bounds. */
	pixman_region32_init_rect(&surf_region, 0, 0,
	    con->surface->current.width, con->surface->current.height);
	pixman_region32_intersect(dest, dest, &surf_region);
	pixman_region32_fini(&surf_region);
}

/*
 * Clamp a surface-local coordinate pair to the nearest point inside a
 * pixman region.  Used for CONFINED pointer constraints.
 */
static void
clamp_to_region(pixman_region32_t *region, double *sx, double *sy)
{
	pixman_box32_t	*boxes;
	int		 n, i;
	double		 best_x, best_y, best_dist, dx, dy, dist;
	double		 cx, cy;

	/* Fast path: point is already inside the region. */
	if (pixman_region32_contains_point(region, (int)*sx, (int)*sy, NULL))
		return;

	boxes = pixman_region32_rectangles(region, &n);
	if (n == 0)
		return;

	best_x = *sx;
	best_y = *sy;
	best_dist = 1e18;

	for (i = 0; i < n; i++) {
		cx = *sx;
		cy = *sy;

		if (cx < boxes[i].x1)
			cx = boxes[i].x1;
		else if (cx >= boxes[i].x2)
			cx = boxes[i].x2 - 1;

		if (cy < boxes[i].y1)
			cy = boxes[i].y1;
		else if (cy >= boxes[i].y2)
			cy = boxes[i].y2 - 1;

		dx = *sx - cx;
		dy = *sy - cy;
		dist = dx * dx + dy * dy;
		if (dist < best_dist) {
			best_dist = dist;
			best_x = cx;
			best_y = cy;
		}
	}

	*sx = best_x;
	*sy = best_y;
}

/*
 * A locked/confined pointer constraint's region changed.
 *
 * For CONFINED constraints, the cursor may now be outside the new region.
 * Warp it back inside immediately.
 */
static void
constraint_commit_handler(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_constraint_v1	*con;
	pixman_region32_t			 region;
	int					 gx, gy;
	double					 sx, sy;

	(void)listener;
	(void)data;

	con = active_constraint;
	if (con == NULL)
		return;

	if (con->type != WLR_POINTER_CONSTRAINT_V1_CONFINED)
		return;

	/*
	 * Get the surface's global position from the focused window's
	 * scene tree.  The constraint is always on the focused surface.
	 */
	if (wscr.base.focus == NULL)
		return;
	if (WL_WIN(wscr.base.focus)->scene_tree == NULL)
		return;
	if (!wlr_scene_node_coords(
	    &WL_WIN(wscr.base.focus)->scene_tree->node, &gx, &gy))
		return;

	/* Current cursor position in surface-local coordinates. */
	sx = cursor->x - gx;
	sy = cursor->y - gy;

	pixman_region32_init(&region);
	constraint_get_region(con, &region);
	clamp_to_region(&region, &sx, &sy);
	pixman_region32_fini(&region);

	if (!wlr_cursor_warp(cursor, NULL, gx + sx, gy + sy))
		return;
}

/*
 * Deactivate the currently active pointer constraint, if any.
 */
void
deactivate_constraint(void)
{
	struct wlr_pointer_constraint_v1	*con;

	if (active_constraint == NULL)
		return;

	con = active_constraint;
	active_constraint = NULL;

	wl_list_remove(&constraint_commit_listener.link);
	wlr_pointer_constraint_v1_send_deactivated(con);
}

/*
 * Deactivate the currently active keyboard shortcuts inhibitor, if any.
 * Must be called on every clear-focus path (not just focus_view) to
 * prevent the inhibitor from permanently eating WM keybindings.
 */
void
deactivate_kb_shortcuts_inhibitor(void)
{
	if (active_kb_shortcuts_inhibitor == NULL)
		return;

	wlr_keyboard_shortcuts_inhibitor_v1_deactivate(
	    active_kb_shortcuts_inhibitor);
	active_kb_shortcuts_inhibitor = NULL;
}

/*
 * Activate a pointer constraint and start tracking its region updates.
 */
static void
activate_constraint(struct wlr_pointer_constraint_v1 *con)
{
	wlr_pointer_constraint_v1_send_activated(con);
	active_constraint = con;

	constraint_commit_listener.notify = constraint_commit_handler;
	wl_signal_add(&con->events.set_region, &constraint_commit_listener);
}

/*
 * Called on every focus change: deactivate whatever constraint was
 * active, then activate the constraint (if any) owned by the newly
 * focused surface.
 */
static void
check_constraint(struct wlr_surface *surface)
{
	struct wlr_pointer_constraint_v1	*con;

	if (pointer_constraints == NULL)
		return;

	deactivate_constraint();

	if (surface == NULL)
		return;

	con = wlr_pointer_constraints_v1_constraint_for_surface(
	    pointer_constraints, surface, seat);
	if (con != NULL)
		activate_constraint(con);
}

/*
 * Take the seat off one window: tell it, cool its border, and let go
 * of what the seat had latched to it.  Both halves of a focus change
 * go through here — focus_view() when the seat moves to another
 * window, unfocus_current() when it moves to none.
 */
static void
unfocus_win(struct wl_win *prev)
{
	if (prev->w.mapped) {
		if (wl_win_is_bus(prev))
			bus_session_send_leave(prev->bus_session,
			    prev->bus_surface_id);
		else if (prev->is_xwayland)
			xwl_activate(prev, 0);
		else if (prev->toplevel != NULL &&
		    prev->toplevel->base != NULL &&
		    prev->toplevel->base->initialized)
			wlr_xdg_toplevel_set_activated(prev->toplevel, false);
	}
	if (prev->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_activated(prev->ftl_handle,
		    false);
	if (prev->scene_tree != NULL)
		border_update(prev, false);
}

/*
 * The seat goes nowhere.  Every path that takes focus off a window
 * without handing it to another one ends here.  Six of them used to
 * write out their own version, each forgetting something different:
 * the border left warm, the foreign-toplevel handle left activated,
 * the workspace still naming a window that had gone.
 *
 * The session is told through unfocus_win(), and only while the
 * window is still mapped.  That is the whole of it and not a
 * shortcoming: the paths that unmap first are the ones where the
 * surface is going away, and there the guest either asked for it or
 * has been sent a close.  A LEAVE for a surface that no longer
 * exists tells nobody anything.  Where it matters is a window that
 * stays — a workspace switch, an iconify, a move, a monitor going
 * away — and there mapped is still true.
 */
void
unfocus_current(void)
{
	struct swm_screen	*s = &wscr.base;

	if (s->focus != NULL)
		unfocus_win(WL_WIN(s->focus));
	set_focus(s, NULL);
	deactivate_constraint();
	deactivate_kb_shortcuts_inhibitor();
	relay_handle_focus_change(NULL);
	/*
	 * Everything above is this compositor's own bookkeeping and is
	 * always right.  The seat is not ours while the screen is
	 * locked: the lock surface holds the keyboard, nothing re-arms
	 * it once it is taken away, and every key after that is
	 * dropped.  A window dying behind the lock -- any client
	 * exiting, any guest surface going away -- would otherwise
	 * leave the passphrase untypable.  Refusing to hand the seat on
	 * and taking it away are the same mistake with the sign
	 * flipped.  A layer surface that holds the keyboard (a launcher)
	 * keeps it the same way: the window under it closing is no
	 * reason to take its keys.
	 */
	if (!session_locked() && !layer_holds_keyboard())
		wlr_seat_keyboard_clear_focus(seat);
}

/*
 * A mapped EXCLUSIVE-keyboard layer surface owns the seat.  This is the
 * bus half of what wl_layer.c does for a native one with a real grab: a
 * guest launcher (wmenu) is a bus layer surface, and it asked for the
 * keyboard alone.  A guest sends its keyboard through the focus model
 * rather than a wlr grab, so without this it is an ordinary focus that
 * the next one steals — a workspace switch, the pointer crossing a
 * tiled window — leaving the launcher on screen with the keys going to
 * whatever took the seat.  Only a bus layer surface: a native one holds
 * its own grab and is never in this focus list.
 */
static bool
win_kbd_exclusive(struct swm_win *w)
{
	struct swm_screen	*s = &wscr.base;
	struct wl_win		*ww;

	if (w == NULL || !w->mapped || HIDDEN(w))
		return (false);
	/*
	 * Only on the region the user is looking at.  A launcher on a
	 * workspace that is hidden, or shown on another monitor, does not
	 * hold the seat: that would refuse focus to the workspace they
	 * switched to (a guest that never unmaps would trap the keyboard),
	 * or capture the seat from a background monitor while they type on
	 * the front one.  Leaving the workspace is always the way out, and
	 * a guest is never stickier than the focused region it is on.
	 */
	if (w->ws == NULL || w->ws->r == NULL || w->ws->r != s->r_focus)
		return (false);
	ww = WL_WIN(w);
	return (wl_win_is_bus(ww) && (ww->bus_flags & BUS_CREATE_LAYER) &&
	    BUS_CREATE_KBD_OF(ww->bus_flags) == BUS_CREATE_KBD_EXCLUSIVE);
}

/*
 * What should hold the seat when a workspace is shown: its EXCLUSIVE
 * layer surface if one is mapped, otherwise the window focus last left.
 * Without this the show restores the tiled MRU and the launcher, still
 * mapped, never gets the keys back.
 */
static struct swm_win *
ws_focus_target(struct swm_workspace *ws)
{
	struct swm_win	*w;

	if (ws == NULL)
		return (NULL);
	TAILQ_FOREACH(w, &ws->winlist, entry)
		if (win_kbd_exclusive(w))
			return (w);
	return (get_focus_magic(get_ws_focus(ws)));
}

/*
 * Focus a window: update libswm state, tell the XDG toplevel it is
 * activated, route keyboard to its surface.
 *
 * Returns true when the seat moved.  It refuses a window that cannot
 * hold the seat — none given, no surface yet, or a workspace no region
 * shows — and a caller that is about to destroy the window it is
 * moving focus off must answer that refusal with unfocus_current().
 * Leaving the compositor pointing at a window it is about to free is
 * the one thing this must never do quietly.
 */
bool
focus_view(struct wl_win *ww)
{
	struct swm_screen	*s = &wscr.base;
	struct wlr_keyboard	*kb;
	struct wlr_surface	*surface;

	if (ww == NULL)
		return (false);

	/*
	 * Nothing takes the seat while the session is locked.  The lock
	 * surface holds it alone, and a window that is destroyed behind
	 * the lock screen would otherwise hand it on — a guest's
	 * surface going away is enough, and the passphrase would be
	 * typed into whatever came next.  Said here rather than at the
	 * callers because every one of them is the same mistake.  A dead
	 * end holds the seat the same way (dom0_owns_input).
	 */
	if (dom0_owns_input())
		return (false);

	/*
	 * A mapped EXCLUSIVE layer surface keeps the seat until it
	 * unmaps.  Anything tiled asking for it -- a window mapping under
	 * it, the pointer crossing one, a workspace switch restoring the
	 * MRU -- is turned back, so a launcher is not left on screen over
	 * the bar with the keys elsewhere and no Escape to close it.  The
	 * surface being torn down cleared its own mapped first
	 * (bus_surface_teardown, layer_surface_unmap), so its own close
	 * still refocuses.  A guest's is a window in the focus list; a
	 * native one is not (layer_holds_keyboard).
	 */
	if (layer_holds_keyboard())
		return (false);
	if (s->focus != NULL && s->focus != &ww->w &&
	    win_kbd_exclusive(s->focus) && !win_kbd_exclusive(&ww->w))
		return (false);

	/*
	 * A window that says it takes no keyboard does not get the
	 * seat, whichever way focus arrived -- the pointer crossing it,
	 * a click, focus cycling, or being the last one left when its
	 * neighbour closed.  Asking only at map left every one of those
	 * open, so a guest's wallpaper still took the keys.  win_noinput
	 * is libswm's own predicate over the same field swm-x11 fills
	 * from ICCCM WM_HINTS.input.
	 */
	if (win_noinput(&ww->w))
		return (false);

	/*
	 * A window on a workspace no region shows is not on screen, and
	 * the seat belongs to what is.  Focusing one would send the
	 * keyboard somewhere the user cannot see — which is what a
	 * surface arriving on an unseen workspace would otherwise do,
	 * every time, whoever sent it.  spectrwm asks the same question
	 * in focus_follow (win->ws->r != r); it belongs to focus itself,
	 * because every caller either has just put the workspace on a
	 * region or is making a mistake.
	 */
	if (ww->w.ws != NULL && ww->w.ws->r == NULL)
		return (false);

	/*
	 * Focus redirect: if focusing a non-transient (main) window that
	 * has a mapped transient child, redirect to the child instead.
	 * Matches spectrwm's get_focus_magic / set_focus_redirect:
	 * clicking the parent of a modal dialog must not steal focus.
	 * Only redirect when focusing the main window — clicking a
	 * sibling transient should focus that sibling, not another.
	 */
	if (ww->w.main == &ww->w) {
		struct swm_win	*w;

		TAILQ_FOREACH(w, &s->managed, manage_entry) {
			if (!w->mapped || w->ws != ww->w.ws)
				continue;
			if (w->main == &ww->w && w != &ww->w) {
				ww = WL_WIN(w);
				break;
			}
		}
	}

	surface = wl_win_surface(ww);
	if (surface == NULL && !wl_win_is_bus(ww))
		return (false);

	if (s->focus != &ww->w) {
		if (s->focus != NULL)
			unfocus_win(WL_WIN(s->focus));
		/* When the seat last moved: the keys' guard (wl_out.c). */
		wscr.focus_ms = session_now_ms();
	}

	/* Every window reaching here has a workspace: the refusal
	 * above turned back anything whose workspace shows nowhere,
	 * and an OR window never enters s->fl at all. */
	set_focus(s, &ww->w);
	set_ws_focus(ww->w.ws, &ww->w);

	/*
	 * Clear EWMH demands-attention on focus (WM owns this flag).
	 * Do NOT clear w.urgent for XWayland: ICCCM urgency is
	 * client-driven (the client sets/clears XUrgencyHint in
	 * WM_HINTS); the set_hints listener tracks it.
	 */
	if (ww->w.ewmh_flags & SWM_F_DEMANDS_ATTENTION) {
		ww->w.ewmh_flags &= ~SWM_F_DEMANDS_ATTENTION;
		bar_update();
	}
	if (!ww->is_xwayland)
		ww->w.urgent = false;

	/*
	 * Track the focused region (spectrwm: set_region) so
	 * ws_focused()/bar_focus_state() follow focus across regions.
	 * Two things here are not monitors and must never become the
	 * focused region: a window on no workspace, and the screen's
	 * root region, which has one but no output —
	 * swm-x11's set_region refuses the second for the same reason.
	 * A root region in s->r_focus is not in s->rl either, so the
	 * region-cycling actions would walk a list link that was never
	 * linked.
	 */
	if (ww->w.ws != NULL && ww->w.ws->r != NULL && !rg_root(ww->w.ws->r))
		s->r_focus = ww->w.ws->r;

	/* Raise the focused window's whole group, layers respected. */
	if (ww->w.ws != NULL)
		restack_ws(s, ww->w.ws->r);

	if (wl_win_is_bus(ww)) {
		/* Bus surface: send ENTER, clear local keyboard focus. */
		deactivate_constraint();
		bus_session_send_enter(ww->bus_session,
		    ww->bus_surface_id);
		wlr_seat_keyboard_clear_focus(seat);
	} else if (ww->is_xwayland)
		xwl_activate(ww, 1);
	else if (ww->toplevel != NULL && ww->toplevel->base != NULL &&
	    ww->toplevel->base->initialized)
		wlr_xdg_toplevel_set_activated(ww->toplevel, true);

	if (ww->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_activated(
		    ww->ftl_handle, true);

	border_update(ww, true);

	/*
	 * The keyboard goes with the focus, set past any grab, here and
	 * wherever the focus clears.  An open menu's grab ignores an enter
	 * (xdg_keyboard_grab_enter), so the keys stayed with the menu's
	 * window after the pointer focused another; the grab still
	 * forwards them to the focused surface (xdg_keyboard_grab_key).
	 * The menu stays open, and has the keys again when its window has
	 * the focus again.
	 */
	if (!wl_win_is_bus(ww)) {
		kb = wlr_seat_get_keyboard(seat);
		if (kb != NULL) {
			wlr_seat_keyboard_enter(seat, surface,
			    kb->keycodes, kb->num_keycodes, &kb->modifiers);
		} else {
			/*
			 * No physical keyboard attached; pass empty modifiers
			 * because wlroots dereferences the pointer in
			 * wlr_seat_keyboard_send_modifiers() unconditionally
			 * when a focused client exists.
			 */
			struct wlr_keyboard_modifiers mods = {0};
			wlr_seat_keyboard_enter(seat, surface,
			    NULL, 0, &mods);
		}

		check_constraint(surface);

		/* Notify text inputs about the focus change. */
		relay_handle_focus_change(surface);
	}

	/* Update keyboard shortcuts inhibitor for new focus. */
	if (kb_shortcuts_inhibit_mgr != NULL) {
		struct wlr_keyboard_shortcuts_inhibitor_v1	*inh;

		if (active_kb_shortcuts_inhibitor != NULL) {
			wlr_keyboard_shortcuts_inhibitor_v1_deactivate(
			    active_kb_shortcuts_inhibitor);
			active_kb_shortcuts_inhibitor = NULL;
		}
		/* Bus windows have no wlr_surface; skip inhibitor match. */
		if (!wl_win_is_bus(ww)) {
			wl_list_for_each(inh,
			    &kb_shortcuts_inhibit_mgr->inhibitors, link) {
				if (inh->surface == surface &&
				    inh->seat == seat) {
					wlr_keyboard_shortcuts_inhibitor_v1_activate(inh);
					active_kb_shortcuts_inhibitor = inh;
					break;
				}
			}
		}
	}

	/*
	 * restack_ws() changed the scene graph; the surface under the
	 * cursor may now be different.  Re-evaluate pointer focus so the
	 * new surface receives pointer_enter and can set a cursor image.
	 */
	recheck_pointer_focus();

	return (true);
}

/*
 * The dom0 takes the seat: the lock coming up, or a band.  One
 * sequence for both, so neither forgets what the other does: every grab
 * ended, an interactive move or resize ended, the pointer's constraint
 * and the shortcuts inhibitor let go, the focused window told it lost
 * the seat (a guest's through its LEAVE, so no key stays held in it),
 * and the keyboard and pointer focus cleared.  The screen still names
 * its focus, for seat_give_back.
 */
void
seat_take(const char *site)
{
	lock_end_seat_grabs(site);
	end_interactive();
	deactivate_constraint();
	deactivate_kb_shortcuts_inhibitor();
	if (wscr.base.focus != NULL)
		unfocus_win(WL_WIN(wscr.base.focus));
	wlr_seat_keyboard_notify_clear_focus(seat);
	wlr_seat_pointer_notify_clear_focus(seat);
}

/*
 * The dom0 gives the seat back: to a layer surface that holds the
 * keyboard exclusively (layer_give_keyboard), else to the window the
 * screen names, or, when it names none -- a window that mapped meanwhile
 * was refused the seat -- to the one a workspace switch would pick.
 * focus_view still refuses while the dom0 owns the input.
 */
void
seat_give_back(void)
{
	struct swm_win	*w = wscr.base.focus;

	/* A layer surface that holds the keyboard exclusively, first. */
	if (layer_give_keyboard())
		return;
	if (w == NULL && wscr.base.r_focus != NULL)
		w = ws_focus_target(wscr.base.r_focus->ws);
	if (w != NULL)
		(void)focus_view(WL_WIN(w));
}

/*
 * Place one window into the top-down restack chain.  The first window
 * goes to the top of tile_tree; each later one directly below its
 * predecessor.  wlr_scene_node_place_below() is a no-op when the node
 * is already in place, so an unchanged restack costs no scene damage
 * within a region.
 *
 * Only windows whose scene tree lives in tile_tree join the chain:
 * fullscreen windows are reparented into fullscreen_tree (above the
 * bar), and wlroots asserts if place_below crosses parent trees.
 */
static void
restack_put(struct wlr_scene_node **prev, struct swm_win *w)
{
	struct wl_win	*ww = WL_WIN(w);

	if (ww->scene_tree == NULL ||
	    ww->scene_tree->node.parent != tile_tree)
		return;
	if (*prev == NULL)
		wlr_scene_node_raise_to_top(&ww->scene_tree->node);
	else
		wlr_scene_node_place_below(&ww->scene_tree->node, *prev);
	*prev = &ww->scene_tree->node;
}

/*
 * Rebuild the scene z-order for one workspace, top-down by layer
 * (matching spectrwm's refresh_stack).  A group's slice of a layer
 * sits at its most recently focused member's position; within the
 * slice, transients stack above their main and among themselves by
 * focus MRU.  win_layer() gives transients their main's layer unless
 * they carry an explicit state of their own, so an unrelated window
 * that gains focus covers a dialog together with its main — a
 * transient never floats above another program's window.
 */
static void
restack_ws(struct swm_screen *s, struct swm_region *r)
{
	static const enum swm_layer order[] = {
		SWM_LAYER_RAISED, SWM_LAYER_FULLSCREEN,
		SWM_LAYER_MAXIMIZED, SWM_LAYER_ABOVE, SWM_LAYER_DOCK,
		SWM_LAYER_TILED, SWM_LAYER_BELOW, SWM_LAYER_DESKTOP,
	};
	struct wlr_scene_node	*prev = NULL;
	struct swm_win		*w, *m, *t, *p;
	size_t			 li;

	if (r == NULL || r->ws == NULL)
		return;

	for (li = 0; li < LENGTH(order); li++) {
		TAILQ_FOREACH(w, &s->fl, focus_entry) {
			if (w->ws != r->ws || !w->mapped || HIDDEN(w))
				continue;
			if (win_layer(w) != order[li])
				continue;
			m = (w->main != NULL) ? w->main : w;

			/*
			 * The group's slice is emitted at its most
			 * recently focused member; skip later ones.
			 */
			for (p = TAILQ_FIRST(&s->fl); p != w;
			    p = TAILQ_NEXT(p, focus_entry))
				if (p->ws == r->ws && p->mapped &&
				    !HIDDEN(p) &&
				    ((p->main != NULL) ? p->main : p) == m &&
				    win_layer(p) == order[li])
					break;
			if (p != w)
				continue;

			/* Transients above the main, MRU order. */
			TAILQ_FOREACH(t, &s->fl, focus_entry) {
				if (t->main != m || t == m ||
				    t->ws != r->ws || !t->mapped ||
				    HIDDEN(t) || win_layer(t) != order[li])
					continue;
				restack_put(&prev, t);
			}
			if (m->ws == r->ws && m->mapped && !HIDDEN(m) &&
			    win_layer(m) == order[li])
				restack_put(&prev, m);
		}
	}

	/*
	 * Windows reparented into fullscreen_tree sit outside the
	 * tile_tree chain; raise the focused one within its own tree
	 * so switching focus between fullscreen windows still works.
	 */
	if (s->focus != NULL && s->focus->ws == r->ws) {
		struct wl_win	*fw = WL_WIN(s->focus);

		if (fw->scene_tree != NULL &&
		    fw->scene_tree->node.parent == fullscreen_tree)
			wlr_scene_node_raise_to_top(&fw->scene_tree->node);
	}
}

/*
 * Restack: call swm_stack() on the current region, then apply computed
 * geometries to the scene graph.
 */
void
do_stack(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;
	struct swm_win		*w;

	/* Stack all regions, not just the current one. */
	TAILQ_FOREACH(r, &s->rl, entry) {
		if (r->ws == NULL)
			continue;

		swm_stack(r);

		TAILQ_FOREACH(w, &r->ws->winlist, entry) {
			struct wl_win	*ww = WL_WIN(w);

			if (ww->scene_tree == NULL)
				continue;

			if (HIDDEN(w)) {
				wlr_scene_node_set_enabled(
				    &ww->scene_tree->node, false);
				continue;
			}

			wlr_scene_node_set_enabled(&ww->scene_tree->node,
			    true);
			wlr_scene_node_set_position(&ww->scene_tree->node,
			    w->g.x, w->g.y);

			if (wl_win_is_bus(ww)) {
				/*
				 * Bus surface: send SURFACE_CONFIGURE
				 * so scrotwmd resizes the client to
				 * match the tiled geometry.
				 */
				send_surface_configure(ww->bus_session,
				    ww);
			} else if (ww->is_xwayland) {
				xwl_configure(ww, w->g.x, w->g.y,
				    w->g.w, w->g.h);
			} else if (ww->toplevel != NULL &&
			    ww->toplevel->base != NULL &&
			    ww->toplevel->base->initialized) {
				wlr_xdg_toplevel_set_size(ww->toplevel,
				    w->g.w, w->g.h);
				if (win_floating(w))
					wlr_xdg_toplevel_set_tiled(
					    ww->toplevel, 0);
				else
					wlr_xdg_toplevel_set_tiled(
					    ww->toplevel,
					    WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
					    WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
			}

			border_update(ww, w == s->focus);
		}

		/*
		 * Validate focus_raise before restacking; stale
		 * pointers crash the layer predicates.
		 */
		if (r->ws->focus_raise != NULL &&
		    (!r->ws->focus_raise->mapped ||
		    r->ws->focus_raise->ws != r->ws))
			r->ws->focus_raise = NULL;

		restack_ws(s, r);
	}

	/*
	 * And the root region, which is not in the list: a free window
	 * lives on its workspace, and nothing else would ever place it
	 * or enable its node.  spectrwm's stack(s->r) alongside
	 * stack(r), for the same reason.
	 */
	if (s->r != NULL && s->r->ws != NULL &&
	    !TAILQ_EMPTY(&s->r->ws->winlist)) {
		swm_stack(s->r);
		TAILQ_FOREACH(w, &s->r->ws->winlist, entry) {
			struct wl_win	*ww = WL_WIN(w);

			if (ww->scene_tree == NULL)
				continue;
			wlr_scene_node_set_enabled(&ww->scene_tree->node,
			    !HIDDEN(w));
			if (HIDDEN(w))
				continue;
			wlr_scene_node_set_position(&ww->scene_tree->node,
			    w->g.x, w->g.y);
			border_update(ww, w == s->focus);
		}
		restack_ws(s, s->r);
	}

	bar_update();
	recheck_pointer_focus();
}

/* --- Interactive move/resize --------------------------------------------- */

/* The focused window, floated for a grab; NULL with no focus. */
static struct wl_win *
grab_float(void)
{
	struct swm_screen	*s = &wscr.base;
	struct wl_win		*ww;

	if (s->focus == NULL)
		return (NULL);
	ww = WL_WIN(s->focus);
	if (!ABOVE(&ww->w)) {
		ww->w.ewmh_flags |= SWM_F_ABOVE;
		ww->w.g_float = ww->w.g;
		ww->w.g_float_xy_valid = true;
		if (!ww->is_xwayland && ww->toplevel != NULL &&
		    ww->toplevel->base != NULL &&
		    ww->toplevel->base->initialized)
			wlr_xdg_toplevel_set_tiled(ww->toplevel, 0);
		do_stack();
	}
	return (ww);
}

/*
 * Begin interactive move: the focused window follows the cursor until
 * the mouse button is released.  Only floating windows can be moved.
 */
static void
begin_interactive_move(void)
{
	struct wl_win	*ww;

	if ((ww = grab_float()) == NULL)
		return;

	grab_mode = CURSOR_MOVE;
	grab_win = ww;
	grab_x = cursor->x;
	grab_y = cursor->y;
	grab_geo = ww->w.g;

	cursor_shape("fleur");
}

/*
 * Begin interactive resize: the focused window is resized by dragging
 * from the nearest edge/corner.
 */
static void
begin_interactive_resize(bool centered)
{
	struct wl_win	*ww;
	int		 cx, cy, half_w, half_h;

	if ((ww = grab_float()) == NULL)
		return;

	grab_mode = CURSOR_RESIZE;
	grab_win = ww;
	grab_x = cursor->x;
	grab_y = cursor->y;
	grab_geo = ww->w.g;
	resize_centered = centered;

	/* Determine edges based on cursor quadrant within window. */
	cx = (int)cursor->x - ww->w.g.x;
	cy = (int)cursor->y - ww->w.g.y;
	half_w = ww->w.g.w / 2;
	half_h = ww->w.g.h / 2;

	resize_edges = 0;
	if (cy < half_h)
		resize_edges |= RESIZE_TOP;
	else
		resize_edges |= RESIZE_BOTTOM;
	if (cx < half_w)
		resize_edges |= RESIZE_LEFT;
	else
		resize_edges |= RESIZE_RIGHT;

	/* Set cursor to match resize direction. */
	if ((resize_edges & (RESIZE_TOP | RESIZE_LEFT)) ==
	    (RESIZE_TOP | RESIZE_LEFT))
		cursor_shape("top_left_corner");
	else if ((resize_edges & (RESIZE_TOP | RESIZE_RIGHT)) ==
	    (RESIZE_TOP | RESIZE_RIGHT))
		cursor_shape("top_right_corner");
	else if ((resize_edges & (RESIZE_BOTTOM | RESIZE_LEFT)) ==
	    (RESIZE_BOTTOM | RESIZE_LEFT))
		cursor_shape("bottom_left_corner");
	else
		cursor_shape("bottom_right_corner");
}

/*
 * Process cursor motion during an interactive move.
 */
static void
process_move(void)
{
	struct swm_win	*w;
	int		 nx, ny;

	if (grab_win == NULL || grab_win->scene_tree == NULL)
		return;

	w = &grab_win->w;
	nx = grab_geo.x + (int)(cursor->x - grab_x);
	ny = grab_geo.y + (int)(cursor->y - grab_y);

	w->g.x = nx;
	w->g.y = ny;
	w->g_float.x = w->g.x;
	w->g_float.y = w->g.y;
	w->g_float_xy_valid = true;

	wlr_scene_node_set_position(&grab_win->scene_tree->node,
	    w->g.x, w->g.y);
	border_update(grab_win, true);
}

/*
 * Process cursor motion during an interactive resize.
 */
static void
process_resize(void)
{
	struct swm_win	*w;
	int		 dx, dy, nw, nh, nx, ny;

	if (grab_win == NULL || grab_win->scene_tree == NULL)
		return;

	w = &grab_win->w;
	dx = (int)(cursor->x - grab_x);
	dy = (int)(cursor->y - grab_y);
	nx = grab_geo.x;
	ny = grab_geo.y;
	nw = grab_geo.w;
	nh = grab_geo.h;

	if (resize_centered) {
		/*
		 * Centered resize: grow/shrink symmetrically around
		 * the window center.  Negate deltas for top/left
		 * grabs so "outward from corner" always means grow.
		 */
		if (resize_edges & RESIZE_LEFT)
			dx = -dx;
		if (resize_edges & RESIZE_TOP)
			dy = -dy;
		nw += dx * 2;
		nh += dy * 2;
		nx = grab_geo.x + (grab_geo.w - nw) / 2;
		ny = grab_geo.y + (grab_geo.h - nh) / 2;
	} else {
		if (resize_edges & RESIZE_RIGHT)
			nw += dx;
		else if (resize_edges & RESIZE_LEFT) {
			nw -= dx;
			nx += dx;
		}

		if (resize_edges & RESIZE_BOTTOM)
			nh += dy;
		else if (resize_edges & RESIZE_TOP) {
			nh -= dy;
			ny += dy;
		}
	}

	/* Enforce minimum size. */
	if (nw < MIN_WIN_SIZE) {
		if (resize_centered)
			nx = grab_geo.x + (grab_geo.w - MIN_WIN_SIZE) / 2;
		else if (resize_edges & RESIZE_LEFT)
			nx -= MIN_WIN_SIZE - nw;
		nw = MIN_WIN_SIZE;
	}
	if (nh < MIN_WIN_SIZE) {
		if (resize_centered)
			ny = grab_geo.y + (grab_geo.h - MIN_WIN_SIZE) / 2;
		else if (resize_edges & RESIZE_TOP)
			ny -= MIN_WIN_SIZE - nh;
		nh = MIN_WIN_SIZE;
	}

	w->g.x = nx;
	w->g.y = ny;
	w->g.w = (uint32_t)nw;
	w->g.h = (uint32_t)nh;
	w->g_float = w->g;

	wlr_scene_node_set_position(&grab_win->scene_tree->node,
	    w->g.x, w->g.y);

	if (wl_win_is_bus(grab_win)) {
		send_surface_configure(grab_win->bus_session, grab_win);
	} else if (grab_win->is_xwayland) {
		xwl_configure(grab_win, w->g.x, w->g.y, w->g.w, w->g.h);
	} else if (grab_win->toplevel != NULL &&
	    grab_win->toplevel->base != NULL &&
	    grab_win->toplevel->base->initialized) {
		wlr_xdg_toplevel_set_size(grab_win->toplevel,
		    w->g.w, w->g.h);
	}

	border_update(grab_win, true);
}

/*
 * End interactive move/resize.
 */
void
end_interactive(void)
{
	grab_mode = CURSOR_NORMAL;
	grab_win = NULL;
	cursor_shape("default");
}

/* --- Actions ------------------------------------------------------------- */

/* Focus the next (or the previous) window on the workspace (win_cycle). */
static void
action_focus_cycle(bool next)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct swm_win		*cur, *w;

	cur = s->focus;
	if (cur == NULL) {
		/* No focus; try to find something. */
		if (s->r_focus == NULL || s->r_focus->ws == NULL)
			return;
		if ((w = win_cycle(s->r_focus->ws, NULL, next)) != NULL)
			focus_view(WL_WIN(w));
		return;
	}
	/* A window on no workspace has nothing to cycle within. */
	if ((ws = cur->ws) == NULL)
		return;
	if ((w = win_cycle(ws, cur, next)) == NULL || w == cur)
		return;
	swm_apply_unfocus(ws, NULL, NULL);
	focus_view(WL_WIN(w));
	do_stack();
}

static void
action_focus_next(void)
{
	action_focus_cycle(true);
}

static void
action_focus_prev(void)
{
	action_focus_cycle(false);
}

static void
action_focus_main(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (s->r_focus == NULL || s->r_focus->ws == NULL || s->focus == NULL)
		return;

	w = get_main_window(s->r_focus->ws);
	if (w == s->focus)
		w = get_ws_focus_prev(s->r_focus->ws);
	if (w == NULL || w == s->focus)
		return;

	swm_apply_unfocus(s->r_focus->ws, NULL, NULL);
	focus_view(WL_WIN(w));
	do_stack();
}

/*
 * The focused window an action may act on, or NULL.
 *
 * A session's layer surface is a dock, and a dock is on a workspace
 * like every other window — so the workspace is not what tells the two
 * apart.  The layer is: the layouts skip a dock and a desktop, and an
 * action that moves, stacks or re-parents a window skips them for the
 * same reason.  A guest chooses when one of its own opens, so an
 * action that did not ask here would be a client deciding what the
 * compositor does next.  Key routing goes on using s->focus, which is
 * what it is for.
 */
static struct swm_win *
focused_win(void)
{
	struct swm_screen	*s = &wscr.base;

	if (s->focus == NULL || s->focus->ws == NULL ||
	    WINDOCK(s->focus) || WINDESKTOP(s->focus))
		return (NULL);
	return (s->focus);
}

static void
action_swap_main(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct swm_win		*sw, *w, *pw;

	if (focused_win() == NULL || s->r_focus == NULL ||
	    s->r_focus->ws == NULL)
		return;

	/* A free window has no place in the stack to swap into. */
	if (win_free(s->focus) || FULLSCREEN(s->focus))
		return;

	ws = s->r_focus->ws;
	if (ws_maxstack(ws))
		return;

	swm_apply_unfocus(ws, NULL, NULL);

	sw = s->focus->main;
	w = get_main_window(ws);
	if (w != NULL) {
		w = w->main;
		if (w == sw) {
			/* Already on master; swap with previous focus. */
			sw = get_ws_focus_prev(ws);
			if (sw != NULL)
				sw = sw->main;
		}
	}
	if (w == NULL || sw == NULL || w->ws != sw->ws)
		return;

	/* True bidirectional position swap. */
	pw = w;
	while ((pw = TAILQ_PREV(pw, swm_win_list, entry)) != NULL)
		if (pw != sw)
			break;

	set_focus_prev(w);
	TAILQ_REMOVE(&ws->winlist, w, entry);
	TAILQ_INSERT_BEFORE(sw, w, entry);
	TAILQ_REMOVE(&ws->winlist, sw, entry);
	if (pw != NULL)
		TAILQ_INSERT_AFTER(&ws->winlist, pw, sw, entry);
	else
		TAILQ_INSERT_HEAD(&ws->winlist, sw, entry);

	do_stack();
	focus_view(WL_WIN(s->focus));
}

/*
 * The focused window's main swapped with the next (or previous) main
 * on its workspace, or to the list's head (or tail) past the last.
 */
static void
action_swap(bool next)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*sw, *w;

	if (focused_win() == NULL)
		return;

	if (FULLSCREEN(s->focus))
		return;
	if (ws_maxstack(s->focus->ws))
		return;

	swm_apply_unfocus(s->focus->ws, NULL, NULL);

	w = sw = s->focus->main;
	while ((w = next ? TAILQ_NEXT(w, entry) :
	    TAILQ_PREV(w, swm_win_list, entry)) != NULL)
		if (!HIDDEN(w) && win_main(w))
			break;

	TAILQ_REMOVE(&sw->ws->winlist, sw, entry);
	if (w == NULL && next)
		TAILQ_INSERT_HEAD(&sw->ws->winlist, sw, entry);
	else if (w == NULL)
		TAILQ_INSERT_TAIL(&sw->ws->winlist, sw, entry);
	else if (next)
		TAILQ_INSERT_AFTER(&sw->ws->winlist, w, sw, entry);
	else
		TAILQ_INSERT_BEFORE(w, sw, entry);

	do_stack();
	focus_view(WL_WIN(s->focus));
}

static void
action_swap_next(void)
{
	action_swap(true);
}

static void
action_swap_prev(void)
{
	action_swap(false);
}

/* The layout switched (swm_switch_layout), unfocused, restacked. */
static void
switch_layout(struct swm_workspace *ws, struct swm_layout *new_layout)
{
	if (swm_switch_layout(ws, new_layout, NULL) < 0)
		return;
	swm_apply_unfocus(ws, NULL, NULL);
	do_stack();
	if (follow_mode(SWM_FOCUS_TYPE_LAYOUT))
		focus_follow(NULL);
}

static void
action_cycle_layout(void)
{
	struct swm_screen		*s = &wscr.base;
	struct swm_workspace		*ws;
	struct swm_layout		*new_layout = NULL;
	int				 i;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;
	for (i = 0; i < layout_order_count; i++) {
		if (ws->cur_layout == layout_order[i]) {
			new_layout = layout_order[(i + 1) %
			    layout_order_count];
			break;
		}
	}
	if (new_layout == NULL)
		new_layout = layout_order[0];

	switch_layout(ws, new_layout);
}

static void
action_layout_vertical(void)
{
	struct swm_screen		*s = &wscr.base;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;
	switch_layout(s->r_focus->ws, &layouts[SWM_V_STACK]);
}

static void
action_layout_horizontal(void)
{
	struct swm_screen		*s = &wscr.base;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;
	switch_layout(s->r_focus->ws, &layouts[SWM_H_STACK]);
}

static void	stack_config_action(int);

static void
action_master_grow(void)
{
	stack_config_action(SWM_ARG_ID_MASTERGROW);
}

static void
action_master_shrink(void)
{
	stack_config_action(SWM_ARG_ID_MASTERSHRINK);
}

static void
action_master_add(void)
{
	stack_config_action(SWM_ARG_ID_MASTERADD);
}

static void
action_master_del(void)
{
	stack_config_action(SWM_ARG_ID_MASTERDEL);
}

static void
action_layout_max(void)
{
	struct swm_screen		*s = &wscr.base;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;
	switch_layout(s->r_focus->ws, &layouts[SWM_MAX_STACK]);
}

static void
action_layout_floating(void)
{
	struct swm_screen		*s = &wscr.base;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;
	switch_layout(s->r_focus->ws, &layouts[SWM_FLOATING_STACK]);
}

static void
action_prior_layout(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;
	if (ws->prev_layout == NULL)
		return;

	/*
	 * switch_layout() handles prev_layout save, so this is just
	 * a swap: the new prev becomes what we were on.
	 */
	switch_layout(ws, ws->prev_layout);
}

/*
 * stack_config_action: shared logic for all stack config actions.
 * Calls swm_apply_unfocus(), then l_config(ws, arg_id), then do_stack().
 */
static void
stack_config_action(int arg_id)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;
	if (ws->cur_layout == NULL || ws->cur_layout->l_config == NULL)
		return;

	swm_apply_unfocus(ws, NULL, NULL);
	ws->cur_layout->l_config(ws, arg_id);
	do_stack();
}

static void
action_flip_layout(void)
{
	stack_config_action(SWM_ARG_ID_FLIPLAYOUT);
}

static void
action_stack_inc(void)
{
	stack_config_action(SWM_ARG_ID_STACKINC);
}

static void
action_stack_dec(void)
{
	stack_config_action(SWM_ARG_ID_STACKDEC);
}

static void
action_stack_balance(void)
{
	stack_config_action(SWM_ARG_ID_STACKBALANCE);
}

/* A window's close: a session's, X11's or Wayland's own way. */
static void
win_close(struct wl_win *ww)
{
	if (wl_win_is_bus(ww))
		bus_session_send_close(ww->bus_session, ww->bus_surface_id);
	else if (ww->is_xwayland)
		xwl_close(ww);
	else if (ww->toplevel != NULL)
		wlr_xdg_toplevel_send_close(ww->toplevel);
}

static void
action_close_win(void)
{
	struct swm_screen	*s = &wscr.base;

	/*
	 * s->focus, not focused_win().  focused_win() refuses a dock
	 * because the layouts must not move one; closing and killing
	 * are not layout, they are the user acting on what has the
	 * keyboard.  Routing them through it made a guest's menu
	 * unclosable and its full-screen overlay unkillable -- and kill
	 * is the one binding that must not depend on the goodwill of
	 * what it is killing.  Nothing focus-less reaches here: a
	 * surface that takes no keyboard cannot be s->focus at all.
	 */
	if (s->focus == NULL)
		return;

	win_close(WL_WIN(s->focus));
}

/*
 * Force-kill the focused window.
 * For XWayland: xcb_kill_client terminates the X11 connection.
 * For XDG: wl_client_destroy tears down the Wayland client.
 */
static void
action_kill_win(void)
{
	struct swm_screen	*s = &wscr.base;
	struct wl_win		*ww;

	if (s->focus == NULL)
		return;

	ww = WL_WIN(s->focus);

	/*
	 * Bus windows: ask the session to close, then take the surface
	 * down here whatever it answers.  close is a request, and a
	 * session that declines one would otherwise own a window the
	 * user cannot be rid of — kill is the binding that must not
	 * depend on the goodwill of what it is killing.
	 */
	if (wl_win_is_bus(ww)) {
		bus_session_send_close(ww->bus_session,
		    ww->bus_surface_id);
		bus_surface_teardown(ww);
		return;
	}

	if (ww->is_xwayland) {
		xwl_kill(ww);
	} else {
		struct wl_client	*client;

		if (ww->toplevel == NULL || ww->toplevel->base == NULL)
			return;
		client = wl_resource_get_client(
		    ww->toplevel->base->resource);
		if (client != NULL)
			wl_client_destroy(client);
	}
}

/*
 * spectrwm's keyboard move and resize: a floating window, a notile one
 * or one on a floating workspace (the root's, a free window's), never
 * a fullscreen one.
 */
static bool
win_keymove(struct swm_win *w)
{
	return ((ABOVE(w) || win_notile(w) || ws_floating(w->ws)) &&
	    !FULLSCREEN(w));
}

static void
action_move_step(int dx, int dy)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww;
	int			step;

	if (focused_win() == NULL)
		return;

	w = s->focus;
	if (!win_keymove(w))
		return;

	ww = WL_WIN(w);
	if (ww->scene_tree == NULL)
		return;
	step = move_step > 0 ? move_step : 10;

	w->g.x += dx * step;
	w->g.y += dy * step;

	contain_window(w, get_boundary(w), boundary_width,
	    SWM_CW_ALLSIDES | SWM_CW_SOFTBOUNDARY);

	w->g_float.x = w->g.x;
	w->g_float.y = w->g.y;
	w->g_float_xy_valid = true;
	wlr_scene_node_set_position(&ww->scene_tree->node, w->g.x, w->g.y);
}

static void
action_resize_step(int dw, int dh)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww;
	int			nw, nh, step;

	if (focused_win() == NULL)
		return;

	w = s->focus;
	if (!win_keymove(w))
		return;

	ww = WL_WIN(w);
	if (ww->scene_tree == NULL)
		return;
	step = resize_step > 0 ? resize_step : 10;

	nw = (int)w->g.w + dw * step;
	nh = (int)w->g.h + dh * step;

	if (nw < MIN_WIN_SIZE)
		nw = MIN_WIN_SIZE;
	if (nh < MIN_WIN_SIZE)
		nh = MIN_WIN_SIZE;

	w->g.w = (uint32_t)nw;
	w->g.h = (uint32_t)nh;

	contain_window(w, get_boundary(w), boundary_width,
	    SWM_CW_ALLSIDES | SWM_CW_SOFTBOUNDARY | SWM_CW_RESIZABLE);

	w->g_float = w->g;

	wlr_scene_node_set_position(&ww->scene_tree->node, w->g.x, w->g.y);
	if (wl_win_is_bus(ww)) {
		send_surface_configure(ww->bus_session, ww);
	} else if (ww->is_xwayland) {
		xwl_configure(ww, w->g.x, w->g.y, w->g.w, w->g.h);
	} else if (ww->toplevel != NULL && ww->toplevel->base != NULL &&
	    ww->toplevel->base->initialized) {
		wlr_xdg_toplevel_set_size(ww->toplevel, w->g.w, w->g.h);
	}
	border_update(ww, true);
}

/*
 * Quit ends the loop.  Not in the dom0: its compositor's exit is PID 1's
 * reboot, so MOD+Shift+q was a reboot no session was asked about.  The
 * dom0's power is F10's.
 */
static void
action_quit(void)
{
#ifdef SWM_DOM0
	warnx("quit: refused, the dom0 does not quit; F10 has power");
#else
	wl_display_terminate(wl_dpy);
#endif
}

#ifdef SWM_DOM0
/*
 * Power off the machine (dom0 appliance only; SWM_DOM0).  Intercepted from
 * XF86PowerOff, so the physical power button is the operator's shutdown on
 * an appliance that runs no login, no getty, and — deliberately — no acpid
 * or any other resident daemon: the compositor is already the seat server
 * and already sees every input device, so the power key is just another key.
 * We do not reboot(2) here: the compositor is unprivileged.  The end
 * (panel_the_end) tells every session to stop and draws the eye while they
 * do, then terminates the loop so the normal teardown runs; main() exits
 * with PRIVSEP_EXIT_POWEROFF and the root monitor, as PID 1, powers the
 * box off.  Asked again while the end is under way, nothing more.
 */
void
action_poweroff(void)
{
	if (poweroff_requested || reboot_requested)
		return;
	poweroff_requested = 1;
	panel_the_end();
}

/* F10's reboot: as action_poweroff, the monitor reboots instead. */
void
action_reboot(void)
{
	if (poweroff_requested || reboot_requested)
		return;
	reboot_requested = 1;
	panel_the_end();
}
#endif

/*
 * The focus once a workspace is shown: the pointer's window when
 * focus_mode says follow for a switch, else the workspace's own.
 */
static void
ws_shown(struct swm_workspace *ws)
{
	if (follow_mode(SWM_FOCUS_TYPE_WORKSPACE))
		focus_follow(NULL);
	else
		focus_ws_target(ws, NULL);
}

static void
action_ws(int idx)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws, *old_ws;
	struct swm_region	*other_r;
	struct swm_win		*w;

	if (s->r_focus == NULL)
		return;

	ws = get_workspace(s, idx);
	if (ws == NULL || ws == s->r_focus->ws)
		return;	/* already on this workspace */

	old_ws = s->r_focus->ws;

	/*
	 * workspace_clamp: if the target workspace is visible on another
	 * region, just warp focus there instead of swapping.
	 */
	if (workspace_clamp && ws->r != NULL && ws->r != s->r_focus) {
		/* Warp focus to the other region's workspace. */
		focus_ws_target(ws, NULL);
		return;
	}

	swm_apply_unfocus(old_ws, NULL, NULL);

	/*
	 * If target workspace is on another region, swap workspaces
	 * between the two regions (standard multi-monitor behavior).
	 */
	if (ws->r != NULL && ws->r != s->r_focus) {
		other_r = ws->r;

		swm_apply_unfocus(ws, NULL, NULL);

		/* Hide both workspaces' windows. */
		TAILQ_FOREACH(w, &old_ws->winlist, entry) {
			struct wl_win	*ww = WL_WIN(w);
			if (ww->scene_tree != NULL)
				wlr_scene_node_set_enabled(
				    &ww->scene_tree->node, false);
		}
		TAILQ_FOREACH(w, &ws->winlist, entry) {
			struct wl_win	*ww = WL_WIN(w);
			if (ww->scene_tree != NULL)
				wlr_scene_node_set_enabled(
				    &ww->scene_tree->node, false);
		}

		/* Swap. */
		s->r_focus->ws_prior = old_ws;
		s->r_focus->ws = ws;
		ws->r = s->r_focus;
		other_r->ws = old_ws;
		old_ws->r = other_r;

		do_stack();

		ws_shown(ws);
		return;
	}

	/* Hide current workspace windows. */
	TAILQ_FOREACH(w, &old_ws->winlist, entry) {
		struct wl_win	*ww = WL_WIN(w);
		if (ww->scene_tree != NULL)
			wlr_scene_node_set_enabled(&ww->scene_tree->node,
			    false);
		/* Tell scrotwmd to exclude this surface from the frame. */
		if (wl_win_is_bus(ww))
			send_surface_configure(ww->bus_session, ww);
	}
	old_ws->r = NULL;

	/* Switch. */
	s->r_focus->ws_prior = old_ws;
	s->r_focus->ws = ws;
	ws->r = s->r_focus;
	/*
	 * Say it: a switch is the thing a spawn's destination depends
	 * on, and without a line to wait for, anything driving this
	 * from outside can only sleep and hope — and a lost race sends
	 * a guest's program to the host.
	 */
	warnx("workspace %d shown", ws->idx + 1);

	do_stack();
	ws_shown(ws);
}

/*
 * move_win_to_ws: move a single window from its current workspace to nws.
 * Handles winlist, focus list, priority list, scene visibility.
 */
static void
move_win_to_ws(struct swm_screen *s, struct swm_win *w,
    struct swm_workspace *nws)
{
	if (w->ws->focus_raise == w)
		w->ws->focus_raise = NULL;

	TAILQ_REMOVE(&w->ws->winlist, w, entry);
	w->ws = nws;
	TAILQ_INSERT_TAIL(&nws->winlist, w, entry);

	TAILQ_REMOVE(&s->fl, w, focus_entry);
	TAILQ_INSERT_TAIL(&s->fl, w, focus_entry);
	TAILQ_REMOVE(&s->priority, w, priority_entry);
	TAILQ_INSERT_TAIL(&s->priority, w, priority_entry);

	/* Hide if target ws is not visible. */
	if (nws->r == NULL) {
		struct wl_win	*ww = WL_WIN(w);

		if (ww->scene_tree != NULL)
			wlr_scene_node_set_enabled(&ww->scene_tree->node,
			    false);
		/*
		 * A container/bus surface shares the daemon's one composited
		 * frame, so disabling the local scene node is not enough: tell
		 * scrotwmd to exclude it (BUS_STATE_HIDDEN), exactly as
		 * switch_workspace does on its hide loop.  Without this the
		 * daemon keeps compositing the moved surface into the shared
		 * frame at its old slot and its pixels linger on the source
		 * workspace until the next switch runs that loop.
		 */
		if (wl_win_is_bus(ww))
			send_surface_configure(ww->bus_session, ww);
	}
}

static void
action_mvws(int idx)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws, *ows;
	struct swm_win		*w, *nfw, *tw, *tmp;

	if (focused_win() == NULL || s->r_focus == NULL)
		return;

	ws = get_workspace(s, idx);
	if (ws == NULL || ws == s->r_focus->ws)
		return;

	w = s->focus;
	ows = w->ws;

	/*
	 * A guest's window stays on its session's workspaces: the move
	 * is allowed only between workspaces of one session, its own --
	 * each workspace's own, or session_default's for an unnamed one.
	 * A host window goes wherever the host owns.  Comparing the
	 * workspace labels got this wrong: a workspace named host and an
	 * unnamed one under a host default are the same place.
	 */
	if (wl_win_is_bus(WL_WIN(w)) ?
	    ws_spawn_session(ows) != ws_spawn_session(ws) :
	    !ws_accepts_session(ws, NULL)) {
		warnx("mvws: cannot move across sessions (%s -> %s)",
		    ws_spawn_session(ows) ?
		    ws_spawn_session(ows)->name : "none",
		    ws_spawn_session(ws) ? ws_spawn_session(ws)->name : "none");
		return;
	}

	/* Find next focus before removing. */
	nfw = get_focus_other(w);

	swm_apply_unfocus(ows, w, NULL);

	/* Move the focused window and its transient group. */
	TAILQ_FOREACH_SAFE(tw, &ows->winlist, entry, tmp)
		if (win_related(tw, w))
			move_win_to_ws(s, tw, ws);

	/*
	 * Say it, for the same reason a workspace switch says it: a move
	 * between workspaces has no other observable, and anything
	 * driving one from outside would otherwise have to sleep and
	 * guess whether the window arrived.
	 */
	warnx("window moved from workspace %d to workspace %d",
	    ows->idx + 1, ws->idx + 1);

	/* Re-focus and retile. */
	if (follow_pointer(SWM_FOCUS_TYPE_MOVE))
		focus_follow(NULL);
	else if (nfw == NULL || nfw == w || nfw->ws != ows ||
	    !focus_view(WL_WIN(nfw))) {
		if (s->r_focus->ws != NULL) {
			s->r_focus->ws->focus = NULL;
			s->r_focus->ws->focus_raise = NULL;
		}
		unfocus_current();
	}

	do_stack();
}

/*
 * cyclews: cycle workspaces, matching spectrwm's cyclews().
 *
 * UP/DOWN:     skip empty workspaces (unless cycle_empty is set).
 * UP_ALL/DOWN_ALL: visit all workspaces including empty ones.
 * MOVE_UP/DOWN:    move the focused window then follow it.
 *
 * All variants wrap around.  cycle_visible controls whether workspaces
 * already visible on another region are skipped.
 */
static void
cyclews(int id)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*nws;
	bool			 mv;

	if (s->r_focus == NULL || s->r_focus->ws == NULL ||
	    (nws = ws_cycle(s, s->r_focus->ws, id, &mv)) == NULL)
		return;
	if (mv && s->focus != NULL)
		action_mvws(nws->idx);
	action_ws(nws->idx);
}

static void
action_ws_next(void)
{
	cyclews(SWM_ARG_ID_CYCLEWS_UP);
}

static void
action_ws_prev(void)
{
	cyclews(SWM_ARG_ID_CYCLEWS_DOWN);
}

static void
action_ws_prior(void)
{
	struct swm_screen	*s = &wscr.base;

	if (s->r_focus == NULL || s->r_focus->ws_prior == NULL)
		return;
	action_ws(s->r_focus->ws_prior->idx);
}

static void
action_ws_next_all(void)
{
	cyclews(SWM_ARG_ID_CYCLEWS_UP_ALL);
}

static void
action_ws_prev_all(void)
{
	cyclews(SWM_ARG_ID_CYCLEWS_DOWN_ALL);
}

static void
action_ws_next_move(void)
{
	cyclews(SWM_ARG_ID_CYCLEWS_MOVE_UP);
}

static void
action_ws_prev_move(void)
{
	cyclews(SWM_ARG_ID_CYCLEWS_MOVE_DOWN);
}

static void
action_ws_empty(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	int			i;

	if (s->r_focus == NULL)
		return;

	for (i = 0; i < workspace_limit; i++) {
		ws = get_workspace(s, i);
		if (ws != NULL && TAILQ_EMPTY(&ws->winlist)) {
			action_ws(i);
			return;
		}
	}
}

static void
action_ws_empty_move(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	int			i;

	if (s->focus == NULL || s->r_focus == NULL)
		return;

	for (i = 0; i < workspace_limit; i++) {
		ws = get_workspace(s, i);
		if (ws != NULL && TAILQ_EMPTY(&ws->winlist)) {
			action_mvws(i);
			action_ws(i);
			return;
		}
	}
}

static void
action_float_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww;

	if (focused_win() == NULL)
		return;

	w = s->focus;
	ww = WL_WIN(w);

	if (ww->scene_tree == NULL)
		return;

	/* Bail on floating ws (unless root ws or below), fullscreen, notile. */
	if ((ws_floating(w->ws) && !ws_root(w->ws) && !BELOW(w)) ||
	    FULLSCREEN(w) || win_notile(w))
		return;

	/* Save maxstackmax before clearing MAXIMIZED. */
	if (ws_maxstack(w->ws))
		w->maxstackmax = MAXIMIZED(w);

	/*
	 * Going tiled: save float geometry while ABOVE is still set
	 * so store_float_geom's guard passes.  Match spectrwm's
	 * ewmh_apply_flags which calls store_float_geom when ABOVE
	 * transitions from set to clear.
	 */
	if (ABOVE(w) && !(MAXIMIZED(w) || BELOW(w)))
		store_float_geom(w);

	/*
	 * Match spectrwm: MAXIMIZED or BELOW clears ABOVE (un-tile),
	 * otherwise toggle ABOVE.  Always clear MAXIMIZED|BELOW.
	 */
	if (MAXIMIZED(w) || BELOW(w))
		w->ewmh_flags &= ~SWM_F_ABOVE;
	else
		w->ewmh_flags ^= SWM_F_ABOVE;
	w->ewmh_flags &= ~(SWM_F_MAXIMIZED | SWM_F_BELOW);

	if (ABOVE(w)) {
		/*
		 * Going floating: restore saved float geometry so the
		 * window returns to where it was last floating.  First
		 * time, there is no saved position — save tiled geometry
		 * as the initial float position.
		 */
		if (w->g_float_xy_valid)
			load_float_geom(w);
		else {
			store_float_geom(w);
			w->g_float_xy_valid = true;
		}
	}

	if (ww->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_maximized(
		    ww->ftl_handle, false);

	do_stack();
	focus_view(ww);
	if (follow_mode(SWM_FOCUS_TYPE_CONFIGURE))
		focus_follow(NULL);
}

static void
win_fullscreen_toggle(struct swm_win *w)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;
	struct wl_win		*ww;

	if (w == NULL)
		return;

	ww = WL_WIN(w);
	r = (w->ws != NULL && w->ws->r != NULL) ? w->ws->r : s->r_focus;
	if (r == NULL)
		return;

	if (WINDOCK(w) || WINDESKTOP(w))
		return;
	/* A disposable's window keeps its mark in view (border_update). */
	if (!FULLSCREEN(w) && wl_win_is_disposable(ww)) {
		warnx("fullscreen: refused to disposable %s",
		    bus_session_name(ww->bus_session));
		return;
	}

	if (FULLSCREEN(w)) {
		w->ewmh_flags &= ~SWM_F_FULLSCREEN;
		if (!ww->is_xwayland && ww->toplevel != NULL &&
		    ww->toplevel->base != NULL &&
		    ww->toplevel->base->initialized)
			wlr_xdg_toplevel_set_fullscreen(ww->toplevel, false);
		if (ww->is_xwayland)
			xwl_set_fullscreen(ww, 0);
		/* Move back to tile_tree (below bar). */
		if (ww->scene_tree != NULL)
			wlr_scene_node_reparent(&ww->scene_tree->node,
			    tile_tree);
		win_group_reparent(w, tile_tree);
		do_stack();
	} else {
		w->ewmh_flags |= SWM_F_FULLSCREEN;
		w->g_float = w->g;
		w->g = r->g;
		if (ww->is_xwayland) {
			xwl_configure(ww, X(r), Y(r), WIDTH(r), HEIGHT(r));
			xwl_set_fullscreen(ww, 1);
		} else if (wl_win_is_bus(ww)) {
			send_surface_configure(ww->bus_session, ww);
		} else if (ww->toplevel != NULL &&
		    ww->toplevel->base != NULL &&
		    ww->toplevel->base->initialized) {
			wlr_xdg_toplevel_set_fullscreen(ww->toplevel, true);
			wlr_xdg_toplevel_set_size(ww->toplevel,
			    WIDTH(r), HEIGHT(r));
		}
		if (ww->scene_tree != NULL) {
			/* Reparent to fullscreen_tree (above bar). */
			wlr_scene_node_reparent(&ww->scene_tree->node,
			    fullscreen_tree);
			wlr_scene_node_set_position(&ww->scene_tree->node,
			    X(r), Y(r));
		}
		/*
		 * Mapped transients ride along: left in tile_tree they
		 * would render below the fullscreen surface, hiding a
		 * modal dialog behind its own parent.
		 */
		win_group_reparent(w, fullscreen_tree);
		border_update(ww, true);
	}

	if (ww->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_fullscreen(
		    ww->ftl_handle, FULLSCREEN(w) != 0);
}

/*
 * Move the mapped transients of a main window into the given scene
 * tree, above it — fullscreen reparents the main out of tile_tree
 * and its dialogs must stay on top of it.
 */
static void
win_group_reparent(struct swm_win *m, struct wlr_scene_tree *tree)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*t;
	struct wl_win		*tw;

	TAILQ_FOREACH(t, &s->managed, manage_entry) {
		if (t->main != m || t == m || !t->mapped)
			continue;
		tw = WL_WIN(t);
		if (tw->scene_tree == NULL)
			continue;
		wlr_scene_node_reparent(&tw->scene_tree->node, tree);
		wlr_scene_node_raise_to_top(&tw->scene_tree->node);
	}
}

void
action_fullscreen_toggle(void)
{
	struct swm_screen	*s = &wscr.base;

	if (s->focus == NULL)
		return;
	win_fullscreen_toggle(s->focus);
	if (follow_mode(SWM_FOCUS_TYPE_CONFIGURE))
		focus_follow(NULL);
}

static void
win_maximize_toggle(struct swm_win *w)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;
	struct wl_win		*ww;

	if (w == NULL)
		return;

	ww = WL_WIN(w);
	r = (w->ws != NULL && w->ws->r != NULL) ? w->ws->r : s->r_focus;
	if (r == NULL)
		return;

	/* Don't toggle maximize on fullscreen, dock, or desktop windows. */
	if (FULLSCREEN(w) || WINDOCK(w) || WINDESKTOP(w))
		return;

	if (MAXIMIZED(w)) {
		w->ewmh_flags &= ~SWM_F_MAXIMIZED;
		if (ww->is_xwayland)
			xwl_set_maximized(ww, 0);
		else if (ww->toplevel != NULL &&
		    ww->toplevel->base != NULL &&
		    ww->toplevel->base->initialized)
			wlr_xdg_toplevel_set_maximized(ww->toplevel, false);
		do_stack();
	} else {
		w->ewmh_flags |= SWM_F_MAXIMIZED;
		w->g_float = w->g;
		w->g = r->g;
		if (ww->is_xwayland) {
			xwl_configure(ww, X(r), Y(r), WIDTH(r), HEIGHT(r));
			xwl_set_maximized(ww, 1);
		} else if (wl_win_is_bus(ww)) {
			send_surface_configure(ww->bus_session, ww);
		} else if (ww->toplevel != NULL &&
		    ww->toplevel->base != NULL &&
		    ww->toplevel->base->initialized) {
			wlr_xdg_toplevel_set_maximized(ww->toplevel, true);
			wlr_xdg_toplevel_set_size(ww->toplevel,
			    WIDTH(r), HEIGHT(r));
		}
		if (ww->scene_tree != NULL)
			wlr_scene_node_set_position(&ww->scene_tree->node,
			    X(r), Y(r));
		border_update(ww, true);
	}

	swm_apply_unfocus(w->ws, w, NULL);

	if (ww->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_maximized(
		    ww->ftl_handle, MAXIMIZED(w) != 0);
	do_stack();
}

void
action_maximize_toggle(void)
{
	struct swm_screen	*s = &wscr.base;

	if (s->focus == NULL)
		return;
	win_maximize_toggle(s->focus);
	if (follow_mode(SWM_FOCUS_TYPE_CONFIGURE))
		focus_follow(NULL);
}

static void
action_iconify(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w, *next;
	struct wl_win		*ww;

	if (focused_win() == NULL)
		return;

	w = s->focus;
	ww = WL_WIN(w);

	ewmh_apply_flags(w, w->ewmh_flags | SWM_F_HIDDEN);
	if (ww->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_minimized(
		    ww->ftl_handle, true);

	/* Hidden window cannot be the raised one. */
	if (w->ws->focus_raise == w)
		w->ws->focus_raise = NULL;

	next = get_focus_other(w);
	if (follow_mode(SWM_FOCUS_TYPE_ICONIFY))
		focus_follow(next != NULL ? WL_WIN(next) : NULL);
	else if (next == NULL || !focus_view(WL_WIN(next))) {
		w->ws->focus = NULL;
		unfocus_current();
	}

	do_stack();
}

/*
 * Restore a single iconified window.  Shared by the dmenu response
 * handler and action_uniconify_quick.
 */
void
uniconify_win(struct swm_win *w)
{
	struct wl_win	*ww;

	if (w == NULL)
		return;

	ww = WL_WIN(w);

	ewmh_apply_flags(w, w->ewmh_flags & ~SWM_F_HIDDEN);
	if (ww->ftl_handle != NULL)
		wlr_foreign_toplevel_handle_v1_set_minimized(
		    ww->ftl_handle, false);

	do_stack();
	/* And scrotwmd to draw it again, a free window too. */
	if (wl_win_is_bus(ww))
		send_surface_configure(ww->bus_session, ww);
	if (follow_mode(SWM_FOCUS_TYPE_UNICONIFY))
		focus_follow(ww);
	else
		focus_view(ww);
}

/*
 * action_uniconify: list iconified windows via dmenu and restore the
 * selected one.  Matches spectrwm's uniconify() which pipes the window
 * list (title.handle) to the search program and uniconifies the
 * selection via search_do_uniconify().
 */
/* One line to the search program: title.handle. */
static void
uniconify_put(struct swm_win *w, void *arg)
{
	fprintf(arg, "%s.%lu\n", w->win_name ? w->win_name : "(untitled)",
	    w->handle);
}

static void
action_uniconify(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;
	struct swm_win		*w;
	FILE			*f;
	int			 count = 0;

	r = s->r_focus;
	if (r == NULL || r->ws == NULL)
		return;

	TAILQ_FOREACH(w, &s->iconified, iconify_entry)
		if (win_free(w) || w->ws == r->ws)
			count++;
	if (count == 0)
		return;

	if ((f = search_list(SEARCH_UNICONIFY)) == NULL)
		return;
	win_iconified_each(r, uniconify_put, f);
	fclose(f);
}

static void
action_focus_prior(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	w = get_ws_focus_prev(s->r_focus->ws);
	if (w == NULL && s->focus == NULL) {
		/* No prior and no current; try any visible window. */
		w = get_focus_magic(get_ws_focus(s->r_focus->ws));
	}
	if (w == NULL || w == s->focus)
		return;

	swm_apply_unfocus(s->r_focus->ws, NULL, NULL);
	focus_view(WL_WIN(w));
	do_stack();
}

static void
action_raise(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (focused_win() == NULL || s->r_focus == NULL ||
	    s->r_focus->ws == NULL)
		return;

	w = s->focus;

	/* Already raised; nothing to do. */
	if (w->ws->focus_raise == w ||
	    (w->ws->always_raise && w->ws->focus == w))
		return;

	w->ws->focus_raise = w;

	restack_ws(s, w->ws->r);
}

static void
action_below_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (focused_win() == NULL)
		return;

	w = s->focus;
	if (BELOW(w))
		w->ewmh_flags &= ~SWM_F_BELOW;
	else
		w->ewmh_flags |= SWM_F_BELOW;
	/* do_stack() restacks by layer; BELOW takes effect there. */
	do_stack();
}

static void
action_center_layout(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;
	if (ws->cur_layout == NULL || ws->cur_layout->l_config == NULL)
		return;

	swm_apply_unfocus(ws, NULL, NULL);
	ws->cur_layout->l_config(ws, SWM_ARG_ID_CENTERLAYOUT);
	if (center_autobalance)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_STACKBALANCE);
	do_stack();
}

static void
action_stack_reset(void)
{
	stack_config_action(SWM_ARG_ID_STACKRESET);
}

static void
action_focus_urgent(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*cws;
	struct swm_win		*winfocus;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	cws = s->r_focus->ws;
	if ((winfocus = win_urgent_next(s, s->focus, cws->idx)) == NULL)
		return;

	/* Switch workspace if the urgent window is elsewhere. */
	if (winfocus->ws != cws && !ws_root(winfocus->ws))
		action_ws(winfocus->ws->idx);

	swm_apply_unfocus(winfocus->ws, NULL, NULL);
	swm_apply_unfocus(cws, NULL, NULL);
	focus_view(WL_WIN(winfocus));
	do_stack();
}

static void
action_focus_free(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct swm_win		*w;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;

	/* Toggle between the free window and the tiled one. */
	if (s->focus != NULL && win_free(s->focus)) {
		/* On a free window; jump to the monitor's tiled focus. */
		w = get_focus_magic(get_ws_focus(ws));
	} else {
		/* On a tiled window; jump to the root workspace's. */
		w = get_focus_magic(get_ws_focus(s->r->ws));
		if (w == NULL)
			w = focused_win();
	}

	if (w == NULL || w == s->focus)
		return;

	swm_apply_unfocus(ws, NULL, NULL);
	focus_view(WL_WIN(w));
	do_stack();
}

static void
action_free_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww;

	if (focused_win() == NULL)
		return;

	w = s->focus;
	ww = WL_WIN(w);

	/*
	 * spectrwm's free_toggle: a free window is one on the screen's
	 * root workspace, which lays out floating, and the toggle moves
	 * the window between it and the focused region's.  Its flags
	 * stay its own, so a floating window freed and brought back
	 * still floats.
	 */
	swm_apply_unfocus(w->ws, w, NULL);

	if (win_free(w)) {
		if (s->r_focus != NULL && s->r_focus->ws != NULL)
			move_win_to_ws(s, w, s->r_focus->ws);
	} else {
		move_win_to_ws(s, w, s->r->ws);
		/* Save float geometry before going free. */
		if (!FULLSCREEN(w) && !MAXIMIZED(w)) {
			w->g_float = w->g;
			w->g_float_xy_valid = true;
		}
		if (!ww->is_xwayland && ww->toplevel != NULL &&
		    ww->toplevel->base != NULL &&
		    ww->toplevel->base->initialized)
			wlr_xdg_toplevel_set_tiled(ww->toplevel, 0);
	}
	do_stack();
	focus_view(ww);
}

static void
action_raise_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;

	/* Spectrwm bails if the focused window is maximized. */
	if (ws->focus != NULL && MAXIMIZED(ws->focus))
		return;

	ws->always_raise = !ws->always_raise;
	do_stack();
}

static void
action_uniconify_quick(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	TAILQ_FOREACH(w, &s->iconified, iconify_entry)
		if (win_free(w) || w->ws == s->r_focus->ws)
			break;

	if (w != NULL)
		uniconify_win(w);
}

static void
action_version(void)
{
	bar_version_toggle(SWM_NAME, SWM_VERSION, buildstr);
	do_stack();
}

static char *config_path(void);		/* forward decl */
static int load_config(FILE *);	/* forward decl */
static void setup_spawn_wayland(void);	/* forward decl */

int
swm_started(void)
{
	return (started);
}

static void
action_reload(void)
{
	static bool	 reloading;
	FILE		*fp = NULL;
	char		*cfile;

	if (session_locked())
		return;
	if (reloading)
		return;

	/*
	 * Open the config before anything is torn down.  A reload that
	 * cannot read its file must change nothing: swm_reload_config
	 * clears every workspace's session assignment on its way to a
	 * fresh parse, and a workspace that has lost the session it
	 * belongs to sends the next spawn to the host instead of into
	 * the VM whose windows are on it.
	 */
	cfile = config_path();
	if (cfile != NULL) {
		fp = fopen(cfile, "r");
		if (fp == NULL) {
			warnx("reload: %s: %s; keeping the running config",
			    cfile, strerror(errno));
			free(cfile);
			return;
		}
		free(cfile);
	}

	reloading = true;

	warnx("reloading config");
	bar_extra_stop();
	swm_reload_config(ctx, NULL);
	setup_spawn_wayland();
	if (load_config(fp) != 0) {
		int	i;

		warnx("reload: the configuration did not parse; the lines "
		    "before the one named above were applied");
		/*
		 * A half-applied reload must not route anything by a
		 * default it re-read before the bad line: the workspaces
		 * named after that line are still unnamed, and with the
		 * default standing their next spawn would go wherever it
		 * points -- the host, from what the user still sees as a
		 * vault.  Drop the default; an unnamed workspace refuses
		 * until a reload that parses restores it.
		 */
		for (i = 0; i < ctx->num_screens; i++)
			ctx->screens[i]->session_default = NULL;
	}
	session_bus_clip_sync_changed();
	settings_devices();		/* the config's natural_scroll */
	bar_font_setup();
	bar_extra_setup();
	do_stack();
	bar_update();

	reloading = false;
}

/*
 * Slot c's first color as wmenu takes it, RRGGBB; the caller frees it.
 * No color is black, as color_float() has it.
 */
char *
spawn_color(struct swm_screen *s, int c)
{
	struct swm_color	*color;
	char			*str;

	color = getcolor(s, c, 0);
	if (asprintf(&str, "%02x%02x%02x", color ? color->r >> 8 : 0,
	    color ? color->g >> 8 : 0, color ? color->b >> 8 : 0) == -1)
		err(1, "spawn_color: asprintf");
	return (str);
}

/*
 * The bar's font as wmenu takes it, a Pango description from the family
 * fontconfig resolved (try_load_font) at the bar's pixel size
 * (bar_font_init); the caller frees it.
 */
char *
spawn_font(void)
{
	extern int	bar_font_pixel_size;
	extern char	bar_font_family[];
	char		*str;

	if (asprintf(&str, "%s %dpx", bar_font_family[0] != '\0' ?
	    bar_font_family : "monospace", bar_font_pixel_size < 8 ? 8 :
	    bar_font_pixel_size) == -1)
		err(1, "spawn_font: asprintf");
	return (str);
}

/* No layer cache, no EWMH, libswm's color names, no pixel. */
void
update_win_layer(struct swm_win *w)
{
	(void)w;
}

/* Off the glass, and out of scrotwmd's frame for a bus window. */
bool
unmap_window(struct swm_win *w)
{
	struct wl_win	*ww = WL_WIN(w);

	if (ww->scene_tree == NULL)
		return (false);
	wlr_scene_node_set_enabled(&ww->scene_tree->node, false);
	if (wl_win_is_bus(ww))
		send_surface_configure(ww->bus_session, ww);
	return (true);
}

void
draw_frame(struct swm_win *w)
{
	border_update(WL_WIN(w), w == w->s->focus);
}

void
update_workspaces(struct swm_screen *s)
{
	(void)s;
}

int
color_lookup(struct swm_screen *s, const char *name, struct swm_color *c)
{
	(void)s;
	return (color_name_lookup(name, c));
}

int
color_pixel(struct swm_screen *s, struct swm_color *c)
{
	(void)s;
	(void)c;
	return (0);
}

/*
 * A session that is down -- ended from F2, or its daemon gone -- starts
 * again here, the way the boot starts it (session_bus_launch), and the
 * spawn goes to it: held until its handshake, a guest's whole boot, has
 * come (bus_session_send_spawn).  Only a defined session with a daemon
 * that the boot launched, and only as the boot launched it: a reload that
 * changed its isolation or its uid (past the boot's session_uid checks)
 * gets no start; it and a stub or a daemonless one get no bus.  The
 * keyboard's spawn and the control socket's (wl_ctl.c) both come here.
 */
struct bus_session *
session_spawn_bus(struct swm_session *cs)
{
	struct bus_session	*bs;

	if ((bs = bus_session_for_name(cs->name)) == NULL)
		bs = bus_session_starting(cs->name);
	if (bs != NULL || !cs->defined || cs->daemon_path == NULL ||
	    cs->daemon_path[0] == '\0')
		return (bs);
	if (!cs->booted || cs->isolation != cs->boot_isolation ||
	    cs->uid != cs->boot_uid) {
		warnx("spawn: session %s is down, and not as the boot "
		    "launched it (a reload changed its isolation or uid); not "
		    "starting it", cs->name);
		return (NULL);
	}
	warnx("spawn: session %s is down; starting it again", cs->name);
	if (session_bus_launch(cs) != 0)
		return (NULL);
	if ((bs = bus_session_for_name(cs->name)) == NULL)
		bs = bus_session_starting(cs->name);
	return (bs);
}

/*
 * Send sp to session bs, to run through its /bin/sh -c, landing on
 * workspace ws: the words as one command line, each single-quoted
 * (bus_spawn_cmd), so no metacharacter reaches the shell as one.  With
 * path, -- and path are its last words: a file it opens, never an option.
 */
static int
spawn_bus(struct bus_session *bs, struct spawn_prog *sp,
    struct swm_workspace *ws, const char *path)
{
	char	  cmd[BUS_SPAWN_CMD_MAX];
	char	**real_args, **args;
	int	  argc, n, i, rv = -1;

	argc = spawn_expand(wscr.base.r_focus, sp, &real_args);
	n = argc;
	args = real_args;
	if (path != NULL) {
		if ((args = calloc((size_t)argc + 2, sizeof(*args))) == NULL)
			err(1, "spawn_bus: calloc");
		memcpy(args, real_args, (size_t)argc * sizeof(*args));
		args[n++] = (char *)"--";
		args[n++] = (char *)path;
	}
	if (bus_spawn_cmd(cmd, n, args) == 0)
		rv = bus_session_send_spawn(bs, cmd, ws != NULL ? ws->idx :
		    -1);
	else
		warnx("spawn: command too long");
	if (args != real_args)
		free(args);
	for (i = 0; i < argc; i++)
		free(real_args[i]);
	free(real_args);
	return (rv);
}

static void
action_spawn_custom(const char *name)
{
	struct spawn_prog	*sp;
	struct bus_session	*bs = NULL;
	struct swm_region	*sr;
	struct swm_session	*cs;
	char			**real_args;
	int			 argc, i;

#ifdef SWM_DOM0
	/*
	 * dom0 appliance: the "lock" action raises our compositor-native lock
	 * screen (the screensaver), not an external locker.  This reuses the
	 * stock lock keybind (MODSHIFT+Delete) and its "lock" spawn name --
	 * there is no swaylock on the dom0 -- so the operator's usual keystroke
	 * locks the screen against the monitor-held screen hash.
	 */
	if (name != NULL && strcmp(name, "lock") == 0) {
		warnx("spawn_custom: lock: the dom0's own lock");
		dom0_lock_key();
		return;
	}
#endif

	sp = spawn_find(name);
	if (sp == NULL) {
		warnx("spawn_custom: '%s' not found", name);
		return;
	}

	DNPRINTF(SWM_D_SPAWN, "spawn_custom: '%s' -> '%s'\n",
	    name, sp->argv[0]);

	/*
	 * Route the spawn through the FOCUSED workspace's session — the
	 * daemon is the Wayland server for session apps, and a host-side
	 * fork would bypass it.  The focused region, not the root: on
	 * multihead they differ, and routing off the wrong output would
	 * put a vaulted app on the host.
	 *
	 * Which session: the workspace's own; or, when it names none, the
	 * configured session_default (host, a container, or a vm).  With
	 * neither, the spawn is refused -- an unnamed workspace with no
	 * default spawns nothing rather than guess between the host and a
	 * jail.  "host" is a real session that forks on the host.  A real
	 * session's daemon is used whenever it exists, isolation none
	 * included; an isolated session whose daemon is gone, or an
	 * undefined stub (a workspace_session typo), fails closed.  The
	 * surface lands on the focused workspace: the session routed to is
	 * the one that workspace belongs to (its own, or session_default
	 * for an unnamed one), so it accepts the surface, and the spawn
	 * carries the focused ws as its hint.
	 */
	/*
	 * No focused region means no screen to put a window on, and no
	 * way to know which workspace the spawn belongs to.  Refuse it.
	 */
	sr = wscr.base.r_focus;
	if (sr == NULL || sr->ws == NULL) {
		warnx("spawn_custom: no focused region; refusing the spawn");
		return;
	}
	/*
	 * The lock locks this compositor: it runs on the host, as idle's
	 * does (autorun ws[-1]), never in the workspace's session, where
	 * it could take no lock.
	 */
	if (strcmp(name, "lock") == 0)
		goto host;
	cs = ws_spawn_session(sr->ws);
	if (cs == NULL) {
		warnx("spawn_custom: workspace %d has no session and no "
		    "session_default; refusing the spawn", sr->ws->idx + 1);
		guru_raise(ALERT_SPAWN_NOSESSION, (uint32_t)sr->ws->idx + 1,
		    NULL, 1);
		guru_refresh();
		return;
	}
	if (!cs->host) {
		/*
		 * Refuse undefined stubs too: config reload can mint one
		 * (workspace_session typo) after the startup errx already
		 * ran.  A session that had a daemon configured is not a
		 * daemonless stub either: its daemon gone -- dead, or the
		 * session flipped to none by a reload while it was -- must
		 * not fall through to the host.
		 */
		bs = session_spawn_bus(cs);
		if (bs == NULL && (cs->daemon_path != NULL ||
		    cs->isolation != SWM_SESSION_NONE || !cs->defined)) {
			warnx("spawn_custom: session %s has no daemon; "
			    "refusing host-side spawn", cs->name);
			guru_raise(ALERT_SPAWN_NODAEMON,
			    (uint32_t)sr->ws->idx + 1, cs->name, 1);
			guru_refresh();
			return;
		}
	}
#ifdef SWM_DOM0
	/* The appliance's dom0 forks no program: no daemon, no spawn. */
	if (bs == NULL && swm_is_pid1) {
		warnx("spawn_custom: '%s' routes to session %s, which has no "
		    "daemon: " DOM0_RUNS_NOTHING, name, cs->name);
		guru_raise(ALERT_SPAWN_DOM0, (uint32_t)sr->ws->idx + 1,
		    cs->name, 1);
		guru_refresh();
		return;
	}
#endif
	/* host session, or a daemonless stub: bs stays NULL, fork on host. */
	if (bs != NULL) {
		(void)spawn_bus(bs, sp, sr->ws, NULL);
		return;
	}

	/*
	 * No isolated session — direct fork+exec on the host.
	 */
host:
	argc = spawn_expand(wscr.base.r_focus, sp, &real_args);

	spawn_host(sr->ws->idx, real_args, spawn_child_flags(sp->flags));

	/* Free expanded args in the parent. */
	for (i = 0; i < argc; i++)
		free(real_args[i]);
	free(real_args);
}

/*
 * Shape name of screen s, one that session cs lists, started for it
 * (session_bus_dispose), the shape into *shape; its program is run by
 * disposable_run.  NULL for a name cs does not list, or a start that
 * failed, said.
 */
struct bus_session *
disposable_launch(struct swm_screen *s, struct swm_session *cs,
    const char *name, struct swm_session **shape)
{
	struct bus_session	*bs;
	int			 i;

	for (i = 0; i < cs->nshapes; i++)
		if (strcmp(cs->shapes[i], name) == 0)
			break;
	if (i == cs->nshapes) {
		warnx("disposable: session %s lists no %.*s", cs->name,
		    SWM_SESSION_NAME_MAX, name);
		return (NULL);
	}
	if ((*shape = session_lookup(s, name)) == NULL ||
	    (*shape)->sclass != SWM_SESSION_CLASS_DISPOSABLE ||
	    spawn_find((*shape)->program) == NULL) {
		warnx("disposable: %s of session %s is not a disposable",
		    name, cs->name);
		return (NULL);
	}
	if ((bs = session_bus_dispose(*shape, cs)) == NULL)
		warnx("disposable: %s for session %s did not start",
		    (*shape)->name, cs->name);
	return (bs);
}

/*
 * Shape's program run in bs, a start of it (disposable_launch), its
 * window on ws; with path, the file it opens (spawn_bus).  0, or -1 for
 * a program a reload took away since, or one not sent, said; the caller
 * ends the start.
 */
int
disposable_run(struct bus_session *bs, struct swm_session *shape,
    struct swm_workspace *ws, const char *path)
{
	struct spawn_prog	*sp;

	if ((sp = spawn_find(shape->program)) == NULL) {
		warnx("disposable: %s's program is gone", shape->name);
		return (-1);
	}
	return (spawn_bus(bs, sp, ws, path));
}

/* Shape name, one that ws's session lists, started with its program. */
void
disposable_start(struct swm_workspace *ws, const char *name)
{
	struct swm_session	*cs, *shape;
	struct bus_session	*bs;

	if ((cs = ws_spawn_session(ws)) != NULL &&
	    (bs = disposable_launch(ws->s, cs, name, &shape)) != NULL &&
	    disposable_run(bs, shape, ws, NULL) != 0)
		session_bus_dispose_end(bs, "its program did not start");
}

/*
 * The shapes the focused workspace's session lists, for the search
 * program to pick one (search_do_disposable); none, one line that says
 * so.  The dom0's is a panel (panel_disposable): it runs no program.
 */
static int	search_disp_ws = -1;	/* the workspace the pick is for */

static void
action_disposable(void)
{
	struct swm_region	*sr = wscr.base.r_focus;
	struct swm_session	*cs;
	FILE			*f;
	int			 i;

	if (sr == NULL || sr->ws == NULL)
		return;
	cs = ws_spawn_session(sr->ws);
	if ((f = search_list(SEARCH_DISPOSABLE)) == NULL)
		return;
	search_disp_ws = sr->ws->idx;
	if (cs == NULL || cs->nshapes == 0)
		fprintf(f, "(this workspace's session starts no disposable)\n");
	for (i = 0; cs != NULL && i < cs->nshapes; i++)
		fprintf(f, "%s\n", cs->shapes[i]);
	fclose(f);
}

static void
action_debug_toggle(void)
{
	extern unsigned int	swm_debug;

	swm_debug = swm_debug ? 0 : 0xffffffff;
	warnx("debug %s", swm_debug ? "enabled" : "disabled");
}

/*
 * focus_region: focus the target region's focused window.
 */
static void
focus_region(struct swm_region *rr)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (rr == NULL || rr->ws == NULL)
		return;

	/* Empty region: no focus_view runs, so track it here. */
	s->r_focus = rr;

	w = get_focus_magic(get_ws_focus(rr->ws));
	if (w != NULL)
		focus_view(WL_WIN(w));
	do_stack();
}

static void
action_rg_next(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (s->r_focus == NULL)
		return;

	r = TAILQ_NEXT(s->r_focus, entry);
	if (r == NULL)
		r = TAILQ_FIRST(&s->rl);
	if (r == NULL || r == s->r_focus)
		return;

	focus_region(r);
}

static void
action_rg_prev(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (s->r_focus == NULL)
		return;

	r = TAILQ_PREV(s->r_focus, swm_region_list, entry);
	if (r == NULL)
		r = TAILQ_LAST(&s->rl, swm_region_list);
	if (r == NULL || r == s->r_focus)
		return;

	focus_region(r);
}

static void
action_rg_n(int n)
{
	struct swm_region	*r;

	r = get_region(&wscr.base, n);
	if (r != NULL)
		focus_region(r);
}

static void
action_mvrg_n(int n)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (s->focus == NULL)
		return;

	r = get_region(s, n);
	if (r == NULL || r->ws == NULL || r == s->r_focus)
		return;

	/*
	 * Send the focused window to that monitor: that is what the
	 * binding is named for, and what swm-x11 does with the same
	 * key (send_to_rg calls transfer_win(win, r->ws)).  This
	 * swapped the two regions' workspaces instead.  With one
	 * monitor a second region is rare and the difference hardly
	 * arises; with two it is the whole behavior.  A swap takes
	 * every window on the workspace across rather than the one
	 * that was focused, and carries the workspace itself to the
	 * other monitor, so the desktop the user was looking at
	 * leaves the screen it belonged to.
	 */
	action_mvws(r->ws->idx);
}

/*
 * rg_move_next/prev: swap workspaces between current and target region.
 * Matches spectrwm's cyclerg() MOVE variants which call
 * switch_workspace(r, rr->ws, noclamp=true).
 */
static void
action_rg_move_next(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (s->r_focus == NULL)
		return;

	r = TAILQ_NEXT(s->r_focus, entry);
	if (r == NULL)
		r = TAILQ_FIRST(&s->rl);
	if (r == NULL || r == s->r_focus || r->ws == NULL)
		return;

	/* Workspace swap. */
	action_ws(r->ws->idx);
}

static void
action_rg_move_prev(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (s->r_focus == NULL)
		return;

	r = TAILQ_PREV(s->r_focus, swm_region_list, entry);
	if (r == NULL)
		r = TAILQ_LAST(&s->rl, swm_region_list);
	if (r == NULL || r == s->r_focus || r->ws == NULL)
		return;

	action_ws(r->ws->idx);
}

static void
action_dumpwins(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	int			 i = 0;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	warnx("=== dumpwins: ws %d ===", s->r_focus->ws->idx);
	TAILQ_FOREACH(w, &s->r_focus->ws->winlist, entry) {
		struct wl_win	*ww = WL_WIN(w);
		warnx("[%d] handle=%lu name='%s' class='%s' "
		    "g=%dx%d+%d+%d flags=0x%x%s%s%s",
		    i, WINID(w),
		    w->win_name ? w->win_name : "",
		    w->class_name ? w->class_name : "",
		    w->g.w, w->g.h, w->g.x, w->g.y,
		    w->ewmh_flags,
		    ww->is_xwayland ? " xwayland" : "",
		    ABOVE(w) ? " floating" : "",
		    HIDDEN(w) ? " hidden" : "");
		i++;
	}
	warnx("=== end dumpwins (%d windows) ===", i);
}

static void
action_restart(void)
{
	/*
	 * Soft reload: re-read config and re-apply.
	 *
	 * Unlike spectrwm (which re-execs and relies on the X server
	 * to keep windows alive), a Wayland compositor IS the display
	 * server — re-exec kills all clients.  Soft reload gives the
	 * same config-change behavior with windows surviving.
	 */
	warnx("restarting (soft reload)");
	action_reload();
}

/*
 * Simulate a middle mouse button click (press + release).
 *
 * Send BTN_MIDDLE to the keyboard-focused surface so Mod-V pastes
 * into the active window even when the pointer is elsewhere.
 *
 * The modifier key (Alt) is still physically held when this fires,
 * so clients like foot see Alt+Middle-Click and interpret it as a
 * modified mouse event rather than a plain paste.  Clear the
 * modifier state around the synthetic button to avoid this.
 */
static void
action_button2(void)
{
	struct swm_screen		*s = &wscr.base;
	struct wlr_surface		*surface, *prev_focus;
	struct wlr_keyboard		*kb;
	struct wlr_keyboard_modifiers	 saved_mods, zero_mods;
	struct timespec			 ts;
	double				 prev_sx, prev_sy;
	uint32_t			 tm;

	if (session_locked())
		return;
	if (s->focus == NULL)
		return;

	/*
	 * A session's window: its surface is the guest compositor's, and
	 * the seat here never reaches it; the click goes over the bus, as
	 * a real one does (cursor_button_handler), at the window's middle.
	 * The guest's keyboard follows the keys sent it, the modifier's
	 * own press among them, so the keys down are lifted around the
	 * click and pressed again after: foot sees a plain middle click,
	 * as a host window's does.
	 */
	if (wl_win_is_bus(WL_WIN(s->focus))) {
		struct wl_win	*bw = WL_WIN(s->focus);
		uint32_t	 mods;
		size_t		 i;

		kb = wlr_seat_get_keyboard(seat);
		mods = kb != NULL ? wlr_keyboard_get_modifiers(kb) : 0;
		if (kb != NULL)
			bus_session_send_keymap(bw->bus_session, kb);
		for (i = 0; kb != NULL && i < kb->num_keycodes; i++)
			bus_session_send_key(bw->bus_session, bw->bus_surface_id,
			    kb->keycodes[i], WL_KEYBOARD_KEY_STATE_RELEASED, 0);
		bus_session_send_pointer(bw->bus_session, bw->bus_surface_id,
		    bw->w.g.w / 2.0, bw->w.g.h / 2.0, BTN_MIDDLE,
		    WL_POINTER_BUTTON_STATE_PRESSED);
		bus_session_send_pointer(bw->bus_session, bw->bus_surface_id,
		    bw->w.g.w / 2.0, bw->w.g.h / 2.0, BTN_MIDDLE,
		    WL_POINTER_BUTTON_STATE_RELEASED);
		for (i = 0; kb != NULL && i < kb->num_keycodes; i++)
			bus_session_send_key(bw->bus_session, bw->bus_surface_id,
			    kb->keycodes[i], WL_KEYBOARD_KEY_STATE_PRESSED, mods);
		return;
	}

	surface = wl_win_surface(WL_WIN(s->focus));
	if (surface == NULL)
		return;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	tm = (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);

	/* Clear modifier state so the client sees a plain middle-click. */
	kb = wlr_seat_get_keyboard(seat);
	if (kb != NULL) {
		saved_mods = kb->modifiers;
		memset(&zero_mods, 0, sizeof(zero_mods));
		wlr_seat_keyboard_notify_modifiers(seat, &zero_mods);
	}

	/* Save current pointer focus to restore after the click. */
	prev_focus = seat->pointer_state.focused_surface;
	prev_sx = seat->pointer_state.sx;
	prev_sy = seat->pointer_state.sy;

	wlr_seat_pointer_notify_enter(seat, surface, 0, 0);
	wlr_seat_pointer_notify_button(seat, tm, BTN_MIDDLE,
	    WL_POINTER_BUTTON_STATE_PRESSED);
	wlr_seat_pointer_notify_frame(seat);
	wlr_seat_pointer_notify_button(seat, tm + 1, BTN_MIDDLE,
	    WL_POINTER_BUTTON_STATE_RELEASED);
	wlr_seat_pointer_notify_frame(seat);

	/* Restore original pointer focus (or clear if there was none). */
	if (prev_focus == NULL)
		wlr_seat_pointer_clear_focus(seat);
	else
		wlr_seat_pointer_notify_enter(seat, prev_focus,
		    prev_sx, prev_sy);

	/* Restore modifier state. */
	if (kb != NULL)
		wlr_seat_keyboard_notify_modifiers(seat, &saved_mods);
}

/* --- dmenu search ---------------------------------------------------------
 *
 * Fork/exec a dmenu-like program, feed it a list of choices on its
 * stdin, and read its selection back asynchronously from the wayland
 * event loop.  This mirrors the X11 backend's spawn_select()/
 * search_do_resp() pipe dance, but uses wl_event_loop_add_fd() instead
 * of a SIGCHLD/SIGIO-driven read.
 */

/*
 * search_do_name_workspace: set (or clear) the current workspace's name.
 */
static void
search_do_name_workspace(const char *name)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	r = s->r_focus;
	if (r == NULL || r->ws == NULL)
		return;

	free(r->ws->name);
	r->ws->name = strdup(name);
	if (r->ws->name == NULL)
		err(1, "search: strdup");

	bar_update();
}

/*
 * search_do_search_win: focus the managed window whose index matches
 * the leading integer in resp ("idx: title [class]").
 */
static void
search_do_search_win(const char *resp)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	int			 idx, target;

	if (sscanf(resp, "%d:", &target) != 1)
		return;

	idx = 0;
	TAILQ_FOREACH(w, &s->managed, manage_entry) {
		if (HIDDEN(w))
			continue;
		if (idx == target) {
			if (w->ws != NULL && s->r_focus != NULL &&
			    w->ws != s->r_focus->ws)
				action_ws(w->ws->idx);
			focus_view(WL_WIN(w));
			do_stack();
			return;
		}
		idx++;
	}
}

/* The shape picked: started on the workspace it was listed for. */
static void
search_do_disposable(const char *resp)
{
	struct swm_workspace	*ws;

	if ((ws = workspace_lookup(&wscr.base, search_disp_ws)) != NULL)
		disposable_start(ws, resp);
}

/*
 * search_do_uniconify: restore the iconified window whose handle
 * matches the ".handle" suffix in resp ("title.handle").
 * Matches spectrwm's search_resp_uniconify / check_search_resp_win.
 */
static void
search_do_uniconify(const char *resp)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	const char		*dot;
	unsigned long		 handle;

	/* Parse trailing ".handle" suffix. */
	dot = strrchr(resp, '.');
	if (dot == NULL || sscanf(dot + 1, "%lu", &handle) != 1)
		return;

	TAILQ_FOREACH(w, &s->iconified, iconify_entry) {
		if (w->handle == handle) {
			uniconify_win(w);
			return;
		}
	}
}

/*
 * search_do_search_workspace: switch to the workspace numbered by the
 * leading integer in resp ("idx: name").
 */
static void
search_do_search_workspace(const char *resp)
{
	int	target;

	if (sscanf(resp, "%d:", &target) != 1)
		return;
	target--;	/* 1-indexed display to 0-indexed */

	if (target >= 0)
		action_ws(target);
}

/*
 * search_cleanup: tear down all search state (event sources, pipe, timer).
 */
static void
search_cleanup(void)
{
	if (search_timer != NULL) {
		wl_event_source_remove(search_timer);
		search_timer = NULL;
	}
	if (search_event_source != NULL) {
		wl_event_source_remove(search_event_source);
		search_event_source = NULL;
	}
	if (search_resp_fd != -1) {
		close(search_resp_fd);
		search_resp_fd = -1;
	}
	search_pid = -1;
	search_resp_action = SEARCH_NONE;

	/* Restore the bar now that the menu is gone. */
	bar_unblank();
}

/*
 * search_timeout_handler: kill a hung search child after 30 seconds.
 */
static int
search_timeout_handler(void *data)
{
	(void)data;

	if (search_pid > 0)
		kill(search_pid, SIGTERM);

	search_cleanup();
	return (0);
}

/*
 * search_resp_handler: wayland event loop callback fired when the
 * search child's stdout becomes readable.  Reads one response, strips
 * the trailing newline, dispatches on search_resp_action, and tears
 * down the pipe/event source either way (dmenu writes one line and
 * exits).
 */
static int
search_resp_handler(int fd, uint32_t mask, void *data)
{
	char	buf[SWM_BAR_MAX];
	ssize_t	n;

	(void)mask;
	(void)data;

	n = read(fd, buf, sizeof(buf) - 1);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return (0);
		/* Unrecoverable error; tear down. */
		search_cleanup();
		return (0);
	}
	if (n > 0) {
		buf[n] = '\0';
		if (buf[n - 1] == '\n')
			buf[--n] = '\0';

		if (n > 0) {
			switch (search_resp_action) {
			case SEARCH_DISPOSABLE:
				search_do_disposable(buf);
				break;
			case SEARCH_NAME_WORKSPACE:
				search_do_name_workspace(buf);
				break;
			case SEARCH_UNICONIFY:
				search_do_uniconify(buf);
				break;
			case SEARCH_WIN:
				search_do_search_win(buf);
				break;
			case SEARCH_WORKSPACE:
				search_do_search_workspace(buf);
				break;
			case SEARCH_NONE:
			default:
				break;
			}
		}
	}

	search_cleanup();
	return (0);
}

/*
 * search_start: fork/exec the spawn program named "spawn_name" (falling
 * back to a bare "dmenu" invocation if it isn't configured), wire its
 * stdout up to search_resp_handler() via the wayland event loop, and
 * hand back the write end of its stdin so the caller can feed it a
 * list of choices.  Returns 0 on success, -1 on failure (and resets
 * search_resp_action).
 */
static int
search_start(const char *spawn_name, int stdin_pipe[2], int stdout_pipe[2])
{
	struct spawn_prog	*sp;
	struct wl_event_loop	*loop;
	char			**real_args;
	int			 real_argc, j;
	pid_t			 pid;

	if (search_event_source != NULL) {
		search_resp_action = SEARCH_NONE;
		return (-1);	/* a search is already in progress */
	}
#ifdef SWM_DOM0
	if (swm_is_pid1) {
		warnx("search: " DOM0_RUNS_NOTHING);
		guru_raise(ALERT_SPAWN_DOM0, ALERT_OBJ_NONE, NULL, 1);
		guru_refresh();
		search_resp_action = SEARCH_NONE;
		return (-1);
	}
#endif

	sp = spawn_find(spawn_name);
	real_args = NULL;
	real_argc = 0;
	if (sp != NULL) {
		real_argc = spawn_expand(wscr.base.r_focus, sp, &real_args);
	} else {
		/* No spawn configured — use bare "wmenu" fallback. */
		if ((real_args = calloc(2, sizeof(*real_args))) == NULL)
			err(1, "search_start: calloc");
		if ((real_args[0] = strdup("wmenu")) == NULL)
			err(1, "search_start: strdup");
		real_argc = 1;
	}

	if (pipe2(stdin_pipe, O_CLOEXEC) == -1) {
		warn("search: pipe2");
		goto fail;
	}
	if (pipe2(stdout_pipe, O_CLOEXEC | O_NONBLOCK) == -1) {
		warn("search: pipe2");
		close(stdin_pipe[0]);
		close(stdin_pipe[1]);
		goto fail;
	}

	pid = fork();
	if (pid < 0) {
		warn("search: fork");
		close(stdin_pipe[0]);
		close(stdin_pipe[1]);
		close(stdout_pipe[0]);
		close(stdout_pipe[1]);
		goto fail;
	}

	if (pid == 0) {
		/* Child. */
		if (dup2(stdin_pipe[0], STDIN_FILENO) == -1)
			_exit(1);
		if (dup2(stdout_pipe[1], STDOUT_FILENO) == -1)
			_exit(1);
		close(stdin_pipe[0]);
		close(stdin_pipe[1]);
		close(stdout_pipe[0]);
		close(stdout_pipe[1]);

		/* Clear O_NONBLOCK so the search program gets blocking stdout. */
		{
			int	fl;

			fl = fcntl(STDOUT_FILENO, F_GETFL);
			if (fl == -1 ||
			    fcntl(STDOUT_FILENO, F_SETFL,
			    fl & ~O_NONBLOCK) == -1)
				_exit(1);
		}

		child_begin();
		execvp(real_args[0], real_args);
		/*
		 * Said, the way spawn_custom says it.  A search that
		 * cannot start its launcher blanked the bar and then
		 * did nothing at all: no window, no message, and a bar
		 * that stays empty until the next layout pass.  There
		 * is no way to tell that from a keybinding that never
		 * fired, which is the one question anyone asks here.
		 */
		warn("search: exec '%s'", real_args[0]);
		_exit(1);
	}

	/* Parent — free expanded args. */
	for (j = 0; j < real_argc; j++)
		free(real_args[j]);
	free(real_args);

	close(stdin_pipe[0]);
	close(stdout_pipe[1]);

	search_resp_fd = stdout_pipe[0];
	search_pid = pid;
	spawn_pid_register(pid);

	loop = wl_display_get_event_loop(wl_dpy);
	search_event_source = wl_event_loop_add_fd(loop, search_resp_fd,
	    WL_EVENT_READABLE, search_resp_handler, NULL);
	if (search_event_source == NULL) {
		warnx("search: wl_event_loop_add_fd failed");
		close(stdin_pipe[1]);
		close(search_resp_fd);
		search_resp_fd = -1;
		kill(pid, SIGTERM);
		search_pid = -1;
		search_resp_action = SEARCH_NONE;
		return (-1);
	}

	/* Kill hung search children after 30 seconds. */
	search_timer = wl_event_loop_add_timer(loop,
	    search_timeout_handler, NULL);
	if (search_timer != NULL)
		wl_event_source_timer_update(search_timer, 30000);

	/*
	 * Hide the bar completely so wmenu's layer surface occupies
	 * the bar area cleanly.  Only now, with the child running and
	 * its pipe watched: search_cleanup, which every way out of the
	 * search reaches from here on, restores the bar.  Blanked
	 * before a fork or a watch that failed, it stayed blank.
	 */
	bar_blank();
	return (0);

fail:
	for (j = 0; j < real_argc; j++)
		free(real_args[j]);
	free(real_args);
	search_resp_action = SEARCH_NONE;
	return (-1);
}

/*
 * action_name_workspace: interactive workspace naming via dmenu.  The
 * child gets no list (the user types the name), so just close its
 * stdin immediately.
 */
static void
action_name_workspace(void)
{
	int	stdin_pipe[2], stdout_pipe[2];

	search_resp_action = SEARCH_NAME_WORKSPACE;
	if (search_start("name_workspace", stdin_pipe, stdout_pipe) < 0)
		return;

	close(stdin_pipe[1]);
}

/*
 * The list a search of kind action reads, as a stream to write it on:
 * NULL with no search started.
 */
static FILE *
search_list(enum search_action action)
{
	FILE	*f;
	int	 stdin_pipe[2], stdout_pipe[2];

	search_resp_action = action;
	if (search_start("search", stdin_pipe, stdout_pipe) < 0)
		return (NULL);
	if ((f = fdopen(stdin_pipe[1], "w")) == NULL) {
		warn("search: fdopen");
		close(stdin_pipe[1]);
		if (search_pid > 0)
			kill(search_pid, SIGTERM);
		search_cleanup();
	}
	return (f);
}

/*
 * action_search_win: list all managed windows via dmenu and focus the
 * one selected.
 */
static void
action_search_win(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	FILE			*f;
	int			 idx = 0;

	if ((f = search_list(SEARCH_WIN)) == NULL)
		return;

	TAILQ_FOREACH(w, &s->managed, manage_entry) {
		if (HIDDEN(w))
			continue;
		fprintf(f, "%d: %s [%s]\n", idx,
		    w->win_name ? w->win_name : "(untitled)",
		    w->class_name ? w->class_name : "");
		idx++;
	}
	fclose(f);
}

/*
 * action_search_workspace: list all workspaces via dmenu and switch to
 * the one selected.
 */
static void
action_search_workspace(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	FILE			*f;
	int			 i;

	if ((f = search_list(SEARCH_WORKSPACE)) == NULL)
		return;

	for (i = 0; i < workspace_limit; i++) {
		ws = workspace_lookup(s, i);
		fprintf(f, "%d%s%s\n", i + 1,
		    (ws != NULL && ws->name != NULL) ? ": " : "",
		    (ws != NULL && ws->name != NULL) ? ws->name : "");
	}
	fclose(f);
}

/*
 * FN_FOCUS: focus the window under the pointer.  Bound by default to
 * Button1 with BINDING_F_REPLAY so the click also reaches the client
 * — spectrwm's click-to-focus.  Matters when focus follows the
 * pointer is off or the window carries SWM_Q_NOFOCUSPOINTER.
 */
static void
action_focus_pointer(void)
{
	struct wlr_scene_node	*node;
	struct wl_win		*ww;
	double			 sx, sy;

	if (session_locked())
		return;

	node = wlr_scene_node_at(&scene->tree.node, cursor->x, cursor->y,
	    &sx, &sy);
	ww = (node != NULL) ? wl_win_from_node(node) : NULL;
	if (ww != NULL && &ww->w != wscr.base.focus && ww->w.ws != NULL)
		focus_view(ww);
}

/*
 * Dispatch a libswm binding action.
 */
static bool
dispatch_binding(struct swm_binding *bp)
{

	switch (bp->action) {
	case FN_FOCUS_NEXT:		action_focus_next(); break;
	case FN_FOCUS_PREV:		action_focus_prev(); break;
	case FN_FOCUS_MAIN:		action_focus_main(); break;
	case FN_CYCLE_LAYOUT:		action_cycle_layout(); break;
	case FN_LAYOUT_VERTICAL:	action_layout_vertical(); break;
	case FN_LAYOUT_HORIZONTAL:	action_layout_horizontal(); break;
	case FN_SWAP_MAIN:		action_swap_main(); break;
	case FN_SWAP_NEXT:		action_swap_next(); break;
	case FN_SWAP_PREV:		action_swap_prev(); break;
	case FN_MASTER_GROW:		action_master_grow(); break;
	case FN_MASTER_SHRINK:		action_master_shrink(); break;
	case FN_MASTER_ADD:		action_master_add(); break;
	case FN_MASTER_DEL:		action_master_del(); break;
	case FN_FLOAT_TOGGLE:		action_float_toggle(); break;
	case FN_FULLSCREEN_TOGGLE:	action_fullscreen_toggle(); break;
	case FN_MAXIMIZE_TOGGLE:	action_maximize_toggle(); break;
	case FN_ICONIFY:		action_iconify(); break;
	case FN_UNICONIFY:		action_uniconify(); break;
	case FN_BAR_TOGGLE:		bar_toggle(); break;
	case FN_BAR_TOGGLE_WS:		bar_toggle_ws(); break;
	case FN_MOVE:			begin_interactive_move(); break;
	case FN_RESIZE:		begin_interactive_resize(false); break;
	case FN_RESIZE_CENTERED: begin_interactive_resize(true); break;
	case FN_WIND_DEL:		action_close_win(); break;
	case FN_WIND_KILL:		action_kill_win(); break;
	case FN_QUIT:			action_quit(); break;
	case FN_WS_NEXT:		action_ws_next(); break;
	case FN_WS_PREV:		action_ws_prev(); break;
	case FN_WS_PRIOR:		action_ws_prior(); break;
	case FN_WS_N:
	case FN_MVWS_N:
		/*
		 * A key for a workspace past workspace_limit is refused: the
		 * bar never shows it, so a window sent there is lost from
		 * view.  Raise the limit and every key works.
		 */
		if (bp->num > workspace_limit) {
			warnx("workspace %d is past workspace_limit (%d): "
			    "refused", bp->num, workspace_limit);
			break;
		}
		if (bp->action == FN_WS_N)
			action_ws(bp->num - 1);
		else
			action_mvws(bp->num - 1);
		break;
	case FN_PANEL_N:
		/* The dom0's, taken before the lock (keyboard_handle_key). */
		warnx("panel_%d: panels are the dom0 build's", bp->num);
		break;
	case FN_FOCUS_PRIOR:		action_focus_prior(); break;
	case FN_RAISE:			action_raise(); break;
	case FN_BELOW_TOGGLE:		action_below_toggle(); break;
	case FN_LAYOUT_MAX:		action_layout_max(); break;
	case FN_LAYOUT_FLOATING:	action_layout_floating(); break;
	case FN_PRIOR_LAYOUT:		action_prior_layout(); break;
	case FN_FLIP_LAYOUT:		action_flip_layout(); break;
	case FN_STACK_INC:		action_stack_inc(); break;
	case FN_STACK_DEC:		action_stack_dec(); break;
	case FN_STACK_BALANCE:		action_stack_balance(); break;
	case FN_WS_NEXT_ALL:		action_ws_next_all(); break;
	case FN_WS_PREV_ALL:		action_ws_prev_all(); break;
	case FN_WS_NEXT_MOVE:		action_ws_next_move(); break;
	case FN_WS_PREV_MOVE:		action_ws_prev_move(); break;
	case FN_WS_EMPTY:		action_ws_empty(); break;
	case FN_WS_EMPTY_MOVE:		action_ws_empty_move(); break;
	case FN_MOVE_UP:		action_move_step(0, -1); break;
	case FN_MOVE_DOWN:		action_move_step(0, 1); break;
	case FN_MOVE_LEFT:		action_move_step(-1, 0); break;
	case FN_MOVE_RIGHT:		action_move_step(1, 0); break;
	case FN_WIDTH_GROW:		action_resize_step(1, 0); break;
	case FN_WIDTH_SHRINK:		action_resize_step(-1, 0); break;
	case FN_HEIGHT_GROW:		action_resize_step(0, 1); break;
	case FN_HEIGHT_SHRINK:		action_resize_step(0, -1); break;
	case FN_CENTER_LAYOUT:		action_center_layout(); break;
	case FN_STACK_RESET:		action_stack_reset(); break;
	case FN_FOCUS_URGENT:		action_focus_urgent(); break;
	case FN_FOCUS_FREE:		action_focus_free(); break;
	case FN_FREE_TOGGLE:		action_free_toggle(); break;
	case FN_RAISE_TOGGLE:		action_raise_toggle(); break;
	case FN_UNICONIFY_QUICK:	action_uniconify_quick(); break;
	case FN_VERSION:		action_version(); break;
	case FN_RELOAD:			action_reload(); break;
	case FN_DEBUG_TOGGLE:		action_debug_toggle(); break;
	case FN_RG_NEXT:
	case FN_SCREEN_NEXT:		action_rg_next(); break;
	case FN_RG_PREV:
	case FN_SCREEN_PREV:		action_rg_prev(); break;
	case FN_RG_N:			action_rg_n(bp->num); break;
	case FN_MVRG_N:			action_mvrg_n(bp->num); break;
	case KF_MVRG_NEXT:
	case FN_RG_MOVE_NEXT:		action_rg_move_next(); break;
	case KF_MVRG_PREV:
	case FN_RG_MOVE_PREV:		action_rg_move_prev(); break;
	case FN_DUMPWINS:		action_dumpwins(); break;
	case FN_RESTART:
	case FN_RESTART_OF_DAY:		action_restart(); break;
	case FN_SPAWN_CUSTOM:		action_spawn_custom(bp->spawn_name); break;
	case FN_DISPOSABLE:		action_disposable(); break;
	case FN_OPEN_HERE:		open_here(); break;
	case FN_SAVE_OUT:		out_start(BUS_OWN_FILE_OUT); break;
	case FN_COPY_OUT:		out_start(BUS_OWN_CLIP_OUT); break;
	case FN_FOCUS:			action_focus_pointer(); break;
	case FN_BUTTON2:		action_button2(); break;
	case FN_NAME_WORKSPACE:	action_name_workspace(); break;
	case FN_SEARCH_WIN:		action_search_win(); break;
	case FN_SEARCH_WORKSPACE:	action_search_workspace(); break;
	case FN_INVALID:
	default:
		return (false);
	}
	return (true);
}

/* --- Idle inhibit / idle notify ------------------------------------------- */

struct idle_inhibitor {
	struct wl_listener	destroy;
};

static struct wl_listener new_idle_inhibitor_listener;

/*
 * An idle inhibitor was destroyed.  If no inhibitors remain, tell the
 * idle notifier that idle is no longer inhibited.
 */
static void
idle_inhibitor_destroy_handler(struct wl_listener *listener, void *data)
{
	struct wlr_idle_inhibitor_v1	*dying = data;
	struct wlr_idle_inhibitor_v1	*tmp;
	struct idle_inhibitor		*ii;
	bool				 others = false;

	ii = wl_container_of(listener, ii, destroy);
	wl_list_remove(&ii->destroy.link);
	free(ii);

	if (idle_notifier == NULL)
		return;

	/*
	 * wlroots signals destroy BEFORE removing the inhibitor from the
	 * manager's list, so wl_list_empty() would always return false for
	 * the last inhibitor.  Iterate and exclude the dying one.
	 */
	wl_list_for_each(tmp, &idle_inhibit_mgr->inhibitors, link) {
		if (tmp != dying) {
			others = true;
			break;
		}
	}
	if (!others)
		wlr_idle_notifier_v1_set_inhibited(idle_notifier, false);
}

/*
 * A client created an idle inhibitor (e.g. a video player).  Suppress
 * idle notifications while at least one inhibitor exists.
 */
static void
new_idle_inhibitor_handler(struct wl_listener *listener, void *data)
{
	struct wlr_idle_inhibitor_v1	*wlr_inhibitor = data;
	struct idle_inhibitor		*ii;

	(void)listener;

	ii = calloc(1, sizeof(*ii));
	if (ii == NULL)
		err(1, "calloc idle_inhibitor");

	ii->destroy.notify = idle_inhibitor_destroy_handler;
	wl_signal_add(&wlr_inhibitor->events.destroy, &ii->destroy);

	if (idle_notifier != NULL)
		wlr_idle_notifier_v1_set_inhibited(idle_notifier, true);
}

/* --- Pointer constraint events --------------------------------------------- */

/*
 * A pointer constraint was destroyed: deactivate it if it was active,
 * then free our bookkeeping.
 */
static void
constraint_destroy_handler(struct wl_listener *listener, void *data)
{
	struct pointer_constraint		*pc;
	struct wlr_pointer_constraint_v1	*con = data;

	pc = wl_container_of(listener, pc, destroy);

	if (active_constraint == con)
		deactivate_constraint();

	wl_list_remove(&pc->destroy.link);
	free(pc);
}

/*
 * A client created a new pointer constraint.  Track its destruction and
 * activate it immediately if its surface already has keyboard focus.
 */
static void
new_constraint_handler(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_constraint_v1	*con = data;
	struct pointer_constraint		*pc;
	struct wlr_surface			*focused;

	(void)listener;

	pc = calloc(1, sizeof(*pc));
	if (pc == NULL)
		err(1, "calloc pointer_constraint");

	pc->destroy.notify = constraint_destroy_handler;
	wl_signal_add(&con->events.destroy, &pc->destroy);
	con->data = pc;

	focused = seat->keyboard_state.focused_surface;
	if (focused != NULL && focused == con->surface)
		activate_constraint(con);
}

/* --- Gamma control (wlr-gamma-control-unstable-v1) ------------------------ */

/*
 * A client (gammastep, wlsunset, ...) requested a new gamma LUT for an
 * output, or released its gamma control.
 *
 * wlroots 0.20 has no wlr_output_state_set_gamma_lut(), so there is no
 * portable way to reset an output's LUT when a client releases its
 * gamma control; in that case we simply leave the output's current
 * gamma state as-is.
 */
static void
gamma_set_handler(struct wl_listener *listener, void *data)
{
	struct wlr_gamma_control_manager_v1_set_gamma_event *event = data;
	struct wlr_output_state	 state;

	(void)listener;

	if (event->control == NULL)
		return;

	wlr_output_state_init(&state);
	if (!wlr_gamma_control_v1_apply(event->control, &state)) {
		wlr_output_state_finish(&state);
		return;
	}
	if (!wlr_output_test_state(event->output, &state)) {
		wlr_output_state_finish(&state);
		wlr_gamma_control_v1_send_failed_and_destroy(event->control);
		return;
	}
	if (!wlr_output_commit_state(event->output, &state)) {
		wlr_output_state_finish(&state);
		wlr_gamma_control_v1_send_failed_and_destroy(event->control);
		return;
	}
	wlr_output_state_finish(&state);
}

/* --- IME relay (text_input_v3 + input_method_v2) ------------------------- */

/*
 * Find the text_input owned by the currently focused surface's seat client.
 * Returns NULL if no text input matches.
 */
static struct text_input *
relay_find_focused_text_input(void)
{
	struct text_input	*ti;

	wl_list_for_each(ti, &text_input_list, link) {
		if (ti->wlr_ti->focused_surface != NULL)
			return (ti);
	}
	return (NULL);
}

/*
 * Send enter/leave to text inputs when the focused surface changes.
 * Called from focus_view() and clear-focus paths.
 */
void
relay_handle_focus_change(struct wlr_surface *new_focus)
{
	struct text_input	*ti;

	wl_list_for_each(ti, &text_input_list, link) {
		if (ti->wlr_ti->focused_surface != NULL) {
			/*
			 * If this text input was enabled on the old surface,
			 * deactivate the input method before leaving.
			 */
			if (ti->wlr_ti->current_enabled &&
			    active_input_method != NULL) {
				wlr_input_method_v2_send_deactivate(
				    active_input_method);
				wlr_input_method_v2_send_done(
				    active_input_method);
			}
			wlr_text_input_v3_send_leave(ti->wlr_ti);
		}

		if (new_focus != NULL &&
		    wl_resource_get_client(ti->wlr_ti->resource) ==
		    wl_resource_get_client(new_focus->resource)) {
			wlr_text_input_v3_send_enter(ti->wlr_ti, new_focus);
		}
	}
}

/* The client's content type and surrounding text, to the input method. */
static void
text_input_relay(struct text_input *ti)
{
	if (ti->wlr_ti->current.features &
	    WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE)
		wlr_input_method_v2_send_content_type(active_input_method,
		    ti->wlr_ti->current.content_type.hint,
		    ti->wlr_ti->current.content_type.purpose);
	if (ti->wlr_ti->current.features &
	    WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT)
		wlr_input_method_v2_send_surrounding_text(active_input_method,
		    ti->wlr_ti->current.surrounding.text != NULL ?
		    ti->wlr_ti->current.surrounding.text : "",
		    ti->wlr_ti->current.surrounding.cursor,
		    ti->wlr_ti->current.surrounding.anchor);
}

/*
 * text_input_v3 enable: client wants to start text input.
 * Forward to the input method if one is connected.
 */
static void
text_input_enable_handler(struct wl_listener *listener, void *data)
{
	struct text_input	*ti;

	(void)data;
	ti = wl_container_of(listener, ti, enable);

	if (active_input_method == NULL)
		return;

	wlr_input_method_v2_send_activate(active_input_method);

	text_input_relay(ti);

	wlr_input_method_v2_send_done(active_input_method);
}

/*
 * text_input_v3 commit: client updated its state.
 * Relay content type, surrounding text, and cursor rectangle to the IM.
 */
static void
text_input_commit_handler(struct wl_listener *listener, void *data)
{
	struct text_input	*ti;

	(void)data;
	ti = wl_container_of(listener, ti, commit);

	if (active_input_method == NULL)
		return;
	if (!ti->wlr_ti->current_enabled)
		return;

	text_input_relay(ti);

	wlr_input_method_v2_send_text_change_cause(active_input_method,
	    ti->wlr_ti->current.text_change_cause);

	/* Position the IM popup via cursor rectangle. */
	if ((ti->wlr_ti->current.features &
	    WLR_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE) &&
	    active_input_method != NULL) {
		struct wlr_input_popup_surface_v2	*popup;

		wl_list_for_each(popup,
		    &active_input_method->popup_surfaces, link)
			wlr_input_popup_surface_v2_send_text_input_rectangle(
			    popup, &ti->wlr_ti->current.cursor_rectangle);
	}

	wlr_input_method_v2_send_done(active_input_method);
}

/*
 * text_input_v3 disable: client no longer wants text input.
 */
static void
text_input_disable_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	if (active_input_method == NULL)
		return;

	wlr_input_method_v2_send_deactivate(active_input_method);
	wlr_input_method_v2_send_done(active_input_method);
}

/*
 * text_input_v3 destroy: clean up tracking state.
 */
static void
text_input_destroy_handler(struct wl_listener *listener, void *data)
{
	struct text_input	*ti;

	(void)data;
	ti = wl_container_of(listener, ti, destroy);

	/*
	 * If this was enabled when destroyed, deactivate the IM.
	 */
	if (ti->wlr_ti->current_enabled && active_input_method != NULL) {
		wlr_input_method_v2_send_deactivate(active_input_method);
		wlr_input_method_v2_send_done(active_input_method);
	}

	wl_list_remove(&ti->enable.link);
	wl_list_remove(&ti->commit.link);
	wl_list_remove(&ti->disable.link);
	wl_list_remove(&ti->destroy.link);
	wl_list_remove(&ti->link);
	free(ti);
}

/*
 * New text_input_v3 created by a client.
 */
static void
new_text_input_handler(struct wl_listener *listener, void *data)
{
	struct wlr_text_input_v3	*wlr_ti = data;
	struct text_input		*ti;

	(void)listener;

	ti = calloc(1, sizeof(*ti));
	if (ti == NULL)
		err(1, "calloc text_input");

	ti->wlr_ti = wlr_ti;

	ti->enable.notify = text_input_enable_handler;
	wl_signal_add(&wlr_ti->events.enable, &ti->enable);

	ti->commit.notify = text_input_commit_handler;
	wl_signal_add(&wlr_ti->events.commit, &ti->commit);

	ti->disable.notify = text_input_disable_handler;
	wl_signal_add(&wlr_ti->events.disable, &ti->disable);

	ti->destroy.notify = text_input_destroy_handler;
	wl_signal_add(&wlr_ti->events.destroy, &ti->destroy);

	wl_list_insert(&text_input_list, &ti->link);

	/*
	 * If there is already a focused surface, send enter so the
	 * text input is immediately aware of it.
	 */
	if (wscr.base.focus != NULL) {
		struct wlr_surface	*surf;

		surf = wl_win_surface(WL_WIN(wscr.base.focus));
		if (surf != NULL &&
		    wl_resource_get_client(wlr_ti->resource) ==
		    wl_resource_get_client(surf->resource))
			wlr_text_input_v3_send_enter(wlr_ti, surf);
	}
}

/*
 * input_method_v2 commit: the IM produced output (preedit, commit string,
 * or delete surrounding).  Relay to the focused text input.
 */
static void
input_method_commit_handler(struct wl_listener *listener, void *data)
{
	struct text_input	*ti;

	(void)listener;
	(void)data;

	ti = relay_find_focused_text_input();
	if (ti == NULL || !ti->wlr_ti->current_enabled)
		return;

	if (active_input_method->current.preedit.text != NULL)
		wlr_text_input_v3_send_preedit_string(ti->wlr_ti,
		    active_input_method->current.preedit.text,
		    active_input_method->current.preedit.cursor_begin,
		    active_input_method->current.preedit.cursor_end);

	if (active_input_method->current.commit_text != NULL)
		wlr_text_input_v3_send_commit_string(ti->wlr_ti,
		    active_input_method->current.commit_text);

	if (active_input_method->current.delete.before_length != 0 ||
	    active_input_method->current.delete.after_length != 0)
		wlr_text_input_v3_send_delete_surrounding_text(ti->wlr_ti,
		    active_input_method->current.delete.before_length,
		    active_input_method->current.delete.after_length);

	wlr_text_input_v3_send_done(ti->wlr_ti);
}

/*
 * input_method_v2 new_popup_surface: IM wants a popup (candidate window).
 * Immediately send the cursor rectangle so it positions itself.
 */
static void
input_method_new_popup_handler(struct wl_listener *listener, void *data)
{
	struct wlr_input_popup_surface_v2	*popup = data;
	struct text_input			*ti;

	(void)listener;

	ti = relay_find_focused_text_input();
	if (ti == NULL)
		return;

	if (ti->wlr_ti->current.features &
	    WLR_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE)
		wlr_input_popup_surface_v2_send_text_input_rectangle(popup,
		    &ti->wlr_ti->current.cursor_rectangle);
}

/*
 * input_method_v2 grab_keyboard: the IM wants to intercept key events.
 * Set the keyboard on the grab so it receives keymap and repeat info.
 */
static void
input_method_grab_kb_handler(struct wl_listener *listener, void *data)
{
	struct wlr_input_method_keyboard_grab_v2	*grab = data;
	struct wlr_keyboard				*kb;

	(void)listener;

	kb = wlr_seat_get_keyboard(seat);
	if (kb != NULL)
		wlr_input_method_keyboard_grab_v2_set_keyboard(grab, kb);
}

/*
 * input_method_v2 destroy: the IM disconnected.
 */
static void
input_method_destroy_handler(struct wl_listener *listener, void *data)
{
	struct text_input	*ti;

	(void)listener;
	(void)data;

	wl_list_remove(&im_commit_listener.link);
	wl_list_remove(&im_new_popup_listener.link);
	wl_list_remove(&im_grab_kb_listener.link);
	wl_list_remove(&im_destroy_listener.link);
	active_input_method = NULL;

	/*
	 * Deactivate any enabled text input since there's no IM to
	 * handle it anymore.
	 */
	ti = relay_find_focused_text_input();
	if (ti != NULL && ti->wlr_ti->current_enabled) {
		/* Clear any in-progress preedit. */
		wlr_text_input_v3_send_preedit_string(ti->wlr_ti, NULL, 0, 0);
		wlr_text_input_v3_send_done(ti->wlr_ti);
	}
}

/*
 * New input_method_v2 connected.  Only one can be active at a time.
 */
static void
new_input_method_handler(struct wl_listener *listener, void *data)
{
	struct wlr_input_method_v2	*im = data;
	struct text_input		*ti;

	(void)listener;

	/* If an IM is already connected, reject the new one. */
	if (active_input_method != NULL) {
		wlr_input_method_v2_send_unavailable(im);
		return;
	}

	active_input_method = im;

	im_commit_listener.notify = input_method_commit_handler;
	wl_signal_add(&im->events.commit, &im_commit_listener);

	im_new_popup_listener.notify = input_method_new_popup_handler;
	wl_signal_add(&im->events.new_popup_surface, &im_new_popup_listener);

	im_grab_kb_listener.notify = input_method_grab_kb_handler;
	wl_signal_add(&im->events.grab_keyboard, &im_grab_kb_listener);

	im_destroy_listener.notify = input_method_destroy_handler;
	wl_signal_add(&im->events.destroy, &im_destroy_listener);

	/*
	 * If there's already a focused text input that was enabled,
	 * activate the IM immediately.
	 */
	ti = relay_find_focused_text_input();
	if (ti != NULL && ti->wlr_ti->current_enabled) {
		wlr_input_method_v2_send_activate(active_input_method);

		if (ti->wlr_ti->current.features &
		    WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE)
			wlr_input_method_v2_send_content_type(
			    active_input_method,
			    ti->wlr_ti->current.content_type.hint,
			    ti->wlr_ti->current.content_type.purpose);

		if (ti->wlr_ti->current.features &
		    WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT)
			wlr_input_method_v2_send_surrounding_text(
			    active_input_method,
			    ti->wlr_ti->current.surrounding.text != NULL ?
			    ti->wlr_ti->current.surrounding.text : "",
			    ti->wlr_ti->current.surrounding.cursor,
			    ti->wlr_ti->current.surrounding.anchor);

		wlr_input_method_v2_send_done(active_input_method);
	}
}

/* --- Keyboard events ----------------------------------------------------- */

/*
 * Track pressed keycodes to distinguish initial presses from repeats.
 * wlroots 0.20 fires synthetic PRESSED events for key repeat (at the
 * rate set by wlr_keyboard_set_repeat_info).  We must only dispatch
 * keybindings on the initial press — otherwise holding a key fires
 * actions 25x/sec (e.g., bar_toggle flickers the bar, restart loops).
 *
 * A 96-byte bitset covers the full range cheaply, one per keyboard: a
 * key one device holds is not a repeat on another, so a client's
 * virtual keyboard holding Enter cannot mask a real Enter (a dead end's
 * continue, the lock's passphrase).
 */
static inline bool
key_is_pressed(struct wl_keyboard *wlkb, uint32_t keycode)
{
	if (keycode >= 768)
		return (false);
	return ((wlkb->pressed[keycode / 8] & (1u << (keycode % 8))) != 0);
}

static inline void
key_set_pressed(struct wl_keyboard *wlkb, uint32_t keycode, bool pressed)
{
	if (keycode >= 768)
		return;
	if (pressed)
		wlkb->pressed[keycode / 8] |= (1u << (keycode % 8));
	else
		wlkb->pressed[keycode / 8] &= ~(1u << (keycode % 8));
}

/*
 * Translate wlroots modifier bitmask to SWM_MOD_* bitmask.
 */
static uint16_t
wlr_mods_to_swm(uint32_t wlr_mods)
{
	uint16_t	m = 0;

	if (wlr_mods & WLR_MODIFIER_SHIFT)
		m |= SWM_MOD_SHIFT;
	if (wlr_mods & WLR_MODIFIER_CTRL)
		m |= SWM_MOD_CONTROL;
	if (wlr_mods & WLR_MODIFIER_ALT)
		m |= SWM_MOD_1;
	if (wlr_mods & WLR_MODIFIER_MOD3)
		m |= SWM_MOD_3;
	if (wlr_mods & WLR_MODIFIER_LOGO)
		m |= SWM_MOD_4;
	if (wlr_mods & WLR_MODIFIER_MOD5)
		m |= SWM_MOD_5;

	/*
	 * Deliberately omit CapsLock (WLR_MODIFIER_CAPS → SWM_MOD_LOCK)
	 * and NumLock (WLR_MODIFIER_MOD2 → SWM_MOD_2) from the binding
	 * modifier mask.  Keybindings are registered without these lock
	 * modifiers, so including them would cause binding_lookup() to
	 * fail whenever CapsLock or NumLock is active.  This matches
	 * spectrwm's X11 backend which strips the same lock bits via
	 * numlockmask before XGrabKey.
	 */

	return (m);
}

/*
 * Whether passwords are read in the keyboard's own layout: the boot's
 * keys.wrap names one, which the stub lays beside the keymap (and byol's
 * install on its root), KEYS_LAYOUT_FILE.  None (a wrap from before):
 * as US, as the boot reads them.  Asked once.
 */
static bool
passwords_own(void)
{
	static int	own = -1;

	if (own == -1)
		own = access("/" KEYS_LAYOUT_FILE, F_OK) == 0;
	return (own == 1);
}

/*
 * A password's character, as the boot reads it: in the keyboard's own
 * layout (passwords_own), else as US, the stub of a wrap from before
 * reading the firmware's keys as US: the lock and F11 read it so too.
 * US: the image's US keymap (keymap-us.xkb), loaded once, under the
 * keyboard's real modifiers (Shift, Lock, Mod1..Mod5: the eight every
 * keymap numbers alike), group
 * 0.  With no such file (a host build), the keyboard's own keymap.
 */
static int
password_utf8(struct wlr_keyboard *kb, uint32_t keycode, char *buf,
    size_t len)
{
	static struct xkb_state	*us;
	static bool		 tried;
	struct xkb_context	*xc;
	struct xkb_keymap	*km = NULL;
	FILE			*kf;

	if (passwords_own())
		return (xkb_state_key_get_utf8(kb->xkb_state, keycode, buf,
		    len));
	if (!tried) {
		tried = true;
		if ((kf = fopen("/etc/scrotwmos/keymap-us.xkb", "r")) != NULL &&
		    (xc = xkb_context_new(XKB_CONTEXT_NO_FLAGS)) != NULL) {
			km = xkb_keymap_new_from_file(xc, kf,
			    XKB_KEYMAP_FORMAT_TEXT_V1,
			    XKB_KEYMAP_COMPILE_NO_FLAGS);
			xkb_context_unref(xc);
		}
		if (kf != NULL)
			(void)fclose(kf);
		if (km != NULL) {
			us = xkb_state_new(km);
			xkb_keymap_unref(km);
		}
		if (kf != NULL && us == NULL)
			warnx("keymap-us.xkb failed to load: passwords as typed");
	}
	if (us == NULL)
		return (xkb_state_key_get_utf8(kb->xkb_state, keycode, buf,
		    len));
	xkb_state_update_mask(us, kb->modifiers.depressed & 0xff,
	    kb->modifiers.latched & 0xff, kb->modifiers.locked & 0xff,
	    0, 0, 0);
	return (xkb_state_key_get_utf8(us, keycode, buf, len));
}

/*
 * A key's base keysym: layout 0, level 0, so Shift is undone (! is 1)
 * and the key matches XCB's column 0; lower-cased.  syms, the state's
 * own, when the keymap gives no one base.
 */
static xkb_keysym_t
key_base_sym(struct wlr_keyboard *kb, uint32_t keycode,
    const xkb_keysym_t *syms, int nsyms)
{
	const xkb_keysym_t	*base_syms;
	int			 nbase;

	nbase = xkb_keymap_key_get_syms_by_level(
	    xkb_state_get_keymap(kb->xkb_state), keycode + EVDEV_XKB_OFFSET,
	    0, 0, &base_syms);
	if (nbase == 1)
		return (xkb_keysym_to_lower(base_syms[0]));
	if (nsyms > 0)
		return (xkb_keysym_to_lower(syms[0]));
	return (XKB_KEY_NoSymbol);
}

static void
keyboard_handle_key(struct wl_listener *listener, void *data)
{
	struct wl_keyboard		*wlkb;
	struct wlr_keyboard_key_event	*event = data;
	struct wlr_keyboard		*kb;
	const xkb_keysym_t		*syms;
	uint16_t			 mods;
	int				 nsyms;
	bool				 handled = false;

	wlkb = wl_container_of(listener, wlkb, key);
	kb = wlkb->wlr_keyboard;

	/* The last real key up: a sleep waiting for it goes on. */
	if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED &&
	    wlkb->trust != KEY_PROGRAM && !keyboards_held())
		dom0_sleep_keys_up();

	if (idle_notifier != NULL)
		wlr_idle_notifier_v1_notify_activity(idle_notifier, seat);

	/*
	 * Get the unshifted (layout-level-0) keysym for binding lookup.
	 * xkb_state_key_get_syms() returns the shifted keysym (e.g.,
	 * Shift+1 yields '!' / 0x0021), but bindings are registered
	 * with the base keysym ('1' / 0x0031) plus MODSHIFT.  The X11
	 * backend uses xcb column 0 for the same effect.
	 *
	 * We get both: the shifted syms (for forwarding to clients)
	 * and the base keysym (for binding lookup).
	 */
	nsyms = xkb_state_key_get_syms(kb->xkb_state,
	    event->keycode + EVDEV_XKB_OFFSET, &syms);
	mods = wlr_mods_to_swm(wlr_keyboard_get_modifiers(kb));

	/*
	 * VT switch: Ctrl+Alt+F1..F12 → wlr_session_change_vt().
	 * Must be checked before the session-lock guard — VT
	 * switching should always work, even while locked.  A device's
	 * keys alone: never a program's (a client's virtual keyboard,
	 * dev.vm's).
	 */
	if (session != NULL && nsyms == 1 && wlkb->trust != KEY_PROGRAM &&
	    event->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
	    syms[0] >= XKB_KEY_XF86Switch_VT_1 &&
	    syms[0] <= XKB_KEY_XF86Switch_VT_12) {
		wlr_session_change_vt(session,
		    syms[0] - XKB_KEY_XF86Switch_VT_1 + 1);
		key_set_pressed(wlkb, event->keycode, true);
		return;
	}

#if defined(SWM_TEST_KEYS) && !defined(SWM_TEST_BUILD)
#error "SWM_TEST_KEYS makes a program's keys a device's: a test build's alone"
#endif
#if defined(SWM_TEST_CRASH) && !defined(SWM_TEST_BUILD)
#error "SWM_TEST_CRASH ends swm-wl on a key: a test build's alone"
#endif
#ifdef SWM_TEST_CRASH
#pragma message "swm-wl: the crash key -- a TEST release's, never ship"
	/*
	 * A TEST release's swm-wl alone (make RELEASE_KEY=test): a real
	 * keyboard's Ctrl+Alt+Shift+Pause ends it on SIGSEGV, so the crash
	 * proof sees the monitor say the crash, restart the machine and
	 * raise its alert at the next boot.  No real release has it.
	 */
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
	    mods == (SWM_MOD_CONTROL | SWM_MOD_1 | SWM_MOD_SHIFT) &&
	    wlkb->trust != KEY_PROGRAM) {
		const xkb_keysym_t	*base;

		if (xkb_keymap_key_get_syms_by_level(kb->keymap,
		    event->keycode + EVDEV_XKB_OFFSET, 0, 0, &base) == 1 &&
		    base[0] == XKB_KEY_Pause) {
			warnx("swm-wl: the TEST release's crash key: SIGSEGV");
			(void)raise(SIGSEGV);
		}
	}
#endif

#ifdef SWM_DOM0
	/*
	 * Power button (dom0 appliance build only — SWM_DOM0): intercept
	 * before the lock and shortcut-inhibitor guards, exactly like VT
	 * switch above, so the operator's shutdown is ALWAYS available — a
	 * locked screen or a fullscreen client that grabbed
	 * keyboard-shortcuts-inhibit must not be able to suppress it.  This
	 * whole block is absent from the naked and byol compositors, so the
	 * power button cannot act there regardless of config.  Gated further
	 * on the bind existing (only the dom0 config binds "poweroff" to
	 * XF86PowerOff); !key_is_pressed keeps a held button from re-firing.
	 */
	if (nsyms == 1 &&
	    event->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
	    !key_is_pressed(wlkb, event->keycode)) {
		struct swm_binding	*bp;
		xkb_keysym_t		 sym;

		/* The base keysym, as the dispatch below: MOD+Shift+w, not W. */
		sym = key_base_sym(kb, event->keycode, syms, nsyms);
		bp = binding_lookup(mods, KEYBIND, (uint32_t)sym);
		if (bp == NULL)
			bp = binding_lookup(SWM_MOD_ANY, KEYBIND,
			    (uint32_t)sym);
		if (bp != NULL && bp->action == FN_POWEROFF) {
			key_set_pressed(wlkb, event->keycode, true);
			/* A device's key alone: never a program's (dev.vm's). */
			if (wlkb->trust == KEY_PROGRAM) {
				warnx("power: the key from a program's keyboard, "
				    "refused");
				return;
			}
			/* The press that woke it, or one soon after. */
			if (dom0_sleep_quiet()) {
				warnx("power: the key, ignored: a sleep is near");
				return;
			}
			action_poweroff();
			return;
		}
		/*
		 * A panel's MOD+Fn, beside the power key: under the lock
		 * and a dead end too, which panel_toggle sorts.
		 */
		if (bp != NULL && bp->action == FN_PANEL_N) {
			key_set_pressed(wlkb, event->keycode, true);
			panel_toggle(bp->num, wlkb->trust != KEY_PROGRAM);
			return;
		}
		/* Uniconify's list, a panel: the dom0 runs no dmenu. */
		if (bp != NULL && bp->action == FN_UNICONIFY) {
			key_set_pressed(wlkb, event->keycode, true);
			panel_uniconify(wlkb->trust != KEY_PROGRAM);
			return;
		}
		/* The disposables' list too. */
		if (bp != NULL && bp->action == FN_DISPOSABLE) {
			key_set_pressed(wlkb, event->keycode, true);
			panel_disposable(wlkb->trust != KEY_PROGRAM);
			return;
		}
		/*
		 * The lock key always reaches dom0, the trusted path: ahead
		 * of the lock's field and of a shortcut inhibitor, so a
		 * session never has it.  An open panel or a band has the
		 * keys first, as for any binding.
		 */
		if (bp != NULL && bp->action == FN_SPAWN_CUSTOM &&
		    bp->spawn_name != NULL &&
		    strcmp(bp->spawn_name, "lock") == 0 &&
		    !panel_shown() && !guru_has_keyboard()) {
			key_set_pressed(wlkb, event->keycode, true);
			action_spawn_custom(bp->spawn_name);
			return;
		}
	}
#endif

	/* Track releases before the lock guard — a key pressed before
	 * lock and released during lock must clear the pressed table,
	 * otherwise the first press after unlock is misdetected as repeat. */
	if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
		key_set_pressed(wlkb, event->keycode, false);
		goto forward;
	}

	/*
	 * scrotwmctl's clients, the dom0's and byol's alike (the control
	 * socket is byol's): the list, and every approval revoked, ahead
	 * of the lock and of a shortcut inhibitor, so no session has the
	 * keys, and ahead of an open panel: no program opens the list, or
	 * keeps a real key from it.  Only a real keyboard approves or
	 * revokes (wl_ctl.c).
	 */
	if (nsyms == 1 && event->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
	    !key_is_pressed(wlkb, event->keycode)) {
		struct swm_binding	*bp;

		bp = binding_lookup(mods, KEYBIND, (uint32_t)key_base_sym(kb,
		    event->keycode, syms, nsyms));
		/* A real key's alone, over any panel a program opened. */
		if (bp != NULL && bp->action == FN_CTL_CLIENTS) {
			key_set_pressed(wlkb, event->keycode, true);
			if (wlkb->trust == KEY_PROGRAM)
				warnx("ctl: the list from a program's keyboard, "
				    "refused");
			else
				panel_ctl();
			return;
		}
		if (bp != NULL && bp->action == FN_CTL_REVOKE) {
			key_set_pressed(wlkb, event->keycode, true);
			if (wlkb->trust == KEY_PROGRAM)
				warnx("ctl: revoke from a program's keyboard, "
				    "refused");
			else
				ctl_revoke_all();
			return;
		}
	}

	/*
	 * An open panel has every press, ahead of the lock and a band:
	 * it is on top of both.  A client's keyboard reaches it too, but
	 * the panel says what that may do (panel_key).
	 */
	if (panel_shown()) {
		if (!key_is_pressed(wlkb, event->keycode)) {
			char	utf8[8];
			int	n;

			/* F11's password: the composed text, as the lock's. */
			n = password_utf8(kb, event->keycode +
			    EVDEV_XKB_OFFSET, utf8, sizeof(utf8));
			if (n < 0 || (size_t)n >= sizeof(utf8))
				n = 0;	/* non-printable / oversized */
			panel_key(xkb_state_key_get_one_sym(kb->xkb_state,
			    event->keycode + EVDEV_XKB_OFFSET), utf8,
			    (size_t)n, wlkb->trust);
			explicit_bzero(utf8, sizeof(utf8));
		}
		key_set_pressed(wlkb, event->keycode, true);
		return;
	}

	/*
	 * When locked, keystrokes belong to the locker.  Our compositor-native
	 * locker (the screensaver) has no client, so it captures each initial
	 * press itself to build the unlock password; a third-party
	 * ext-session-lock client instead gets the keys forwarded to its
	 * surface.  Releases were already handled and forwarded above, so this
	 * only sees presses.
	 */
	if (session_locked()) {
		if (dom0_lock_active()) {
			if (lock_may_take(wlkb->trust) &&
			    !key_is_pressed(wlkb, event->keycode)) {
				char		 utf8[8];
				xkb_keysym_t	 sym;
				int		 n;

				key_set_pressed(wlkb, event->keycode, true);
				sym = xkb_state_key_get_one_sym(kb->xkb_state,
				    event->keycode + EVDEV_XKB_OFFSET);
				n = password_utf8(kb, event->keycode +
				    EVDEV_XKB_OFFSET, utf8, sizeof(utf8));
				if (n < 0 || (size_t)n >= sizeof(utf8))
					n = 0;	/* non-printable / oversized */
				dom0_lock_handle_key(sym, utf8, (size_t)n);
				explicit_bzero(utf8, sizeof(utf8));
			}
			return;
		}
		goto forward;
	}

	/*
	 * A band, amber or red, has the keyboard, as the lock does: every
	 * press is its own; Esc continues it, and a dead end's Enter.  The
	 * power button went above.
	 */
	if (guru_has_keyboard()) {
		/* A real keyboard only: no client's virtual one. */
		if (!key_is_pressed(wlkb, event->keycode) &&
		    wlkb->trust != KEY_PROGRAM)
			guru_key(xkb_state_key_get_one_sym(kb->xkb_state,
			    event->keycode + EVDEV_XKB_OFFSET));
		key_set_pressed(wlkb, event->keycode, true);
		return;
	}

	/* If shortcuts are inhibited for the focused surface, forward all keys. */
	if (active_kb_shortcuts_inhibitor != NULL &&
	    active_kb_shortcuts_inhibitor->active)
		goto forward;

	/*
	 * Skip binding dispatch for key repeats.  wlroots fires
	 * synthetic PRESSED events at KB_REPEAT_RATE for held keys;
	 * dispatching those would fire actions continuously (e.g.,
	 * bar_toggle flickers the bar, restart loops).  Repeats are
	 * still forwarded to the focused client.
	 */
	if (key_is_pressed(wlkb, event->keycode))
		goto forward;
	key_set_pressed(wlkb, event->keycode, true);

	{
		struct swm_binding	*bp;
		xkb_keysym_t		 base_sym;

		base_sym = key_base_sym(kb, event->keycode, syms, nsyms);
		bp = binding_lookup(mods, KEYBIND, (uint32_t)base_sym);
		if (bp == NULL)
			bp = binding_lookup(SWM_MOD_ANY, KEYBIND,
			    (uint32_t)base_sym);

		DNPRINTF(SWM_D_KEY, "keycode: %u, keysym: 0x%04x, "
		    "base: 0x%04x, mods: 0x%04x, binding: %s\n",
		    event->keycode, nsyms > 0 ? syms[0] : 0, base_sym,
		    mods, bp ? actions[bp->action].name : "(none)");

		/*
		 * Dispatch ALL bindings locally, including for bus
		 * windows.  Action handlers are bus-aware: close/kill
		 * send BUS_MSG_SURFACE_CLOSE, geometry ops call
		 * do_stack() which sends SURFACE_CONFIGURE.  Only
		 * non-binding keystrokes fall through to forward:
		 * where they are sent as raw BUS_MSG_KEY events to
		 * the session daemon.
		 */
		if (bp != NULL)
			handled = dispatch_binding(bp);
	}

	/* Cancel interactive grab on cancel_key press (default: Escape). */
	if (!handled && grab_mode != CURSOR_NORMAL) {
		if ((uint32_t)key_base_sym(kb, event->keycode, syms, nsyms) ==
		    cancel_key) {
			end_interactive();
			handled = true;
		}
	}

	if (handled)
		return;

forward:
	wlr_seat_set_keyboard(seat, kb);

	/*
	 * If an input method has grabbed the keyboard, forward key
	 * events to the IM instead of the client.  This lets the IM
	 * intercept keys for composition.
	 *
	 * Never forward to the IM while the dom0 owns the input (the lock,
	 * a dead end): the lock surface must receive all keystrokes
	 * exclusively.  A third-party IM process must not see unlock
	 * credentials.
	 */
	if (active_input_method != NULL &&
	    active_input_method->keyboard_grab != NULL &&
	    !dom0_owns_input()) {
		wlr_input_method_keyboard_grab_v2_set_keyboard(
		    active_input_method->keyboard_grab, kb);
		wlr_input_method_keyboard_grab_v2_send_key(
		    active_input_method->keyboard_grab,
		    event->time_msec, event->keycode, event->state);
		return;
	}

	/*
	 * Forward to bus session if focused window is remote, and no
	 * layer surface holds the keyboard: a launcher's keys are its.
	 */
	if (!dom0_owns_input() && !layer_holds_keyboard() &&
	    wscr.base.focus != NULL &&
	    wl_win_is_bus(WL_WIN(wscr.base.focus))) {
		struct wl_win	*bw = WL_WIN(wscr.base.focus);
		uint32_t	 bus_mods;

		bus_mods = (kb != NULL) ?
		    wlr_keyboard_get_modifiers(kb) : 0;
		/* Keycodes only make sense under the keymap that
		 * produced them; ship it when it changed. */
		bus_session_send_keymap(bw->bus_session, kb);
		bus_session_send_key(bw->bus_session,
		    bw->bus_surface_id, event->keycode, event->state,
		    bus_mods);
		return;
	}

	/* Forward to the focused client. */
	wlr_seat_keyboard_notify_key(seat, event->time_msec,
	    event->keycode, event->state);
}

static void
keyboard_handle_modifiers(struct wl_listener *listener, void *data)
{
	struct wl_keyboard	*wlkb;

	(void)data;
	wlkb = wl_container_of(listener, wlkb, modifiers);
	wlr_seat_set_keyboard(seat, wlkb->wlr_keyboard);

	/*
	 * Forward modifiers to the IM keyboard grab if active.
	 * Never forward during session lock (same rationale as keys).
	 */
	if (active_input_method != NULL &&
	    active_input_method->keyboard_grab != NULL &&
	    !dom0_owns_input()) {
		wlr_input_method_keyboard_grab_v2_set_keyboard(
		    active_input_method->keyboard_grab,
		    wlkb->wlr_keyboard);
		wlr_input_method_keyboard_grab_v2_send_modifiers(
		    active_input_method->keyboard_grab,
		    &wlkb->wlr_keyboard->modifiers);
		return;
	}

	wlr_seat_keyboard_notify_modifiers(seat,
	    &wlkb->wlr_keyboard->modifiers);
}

static void
keyboard_handle_destroy(struct wl_listener *listener, void *data)
{
	struct wl_keyboard	*wlkb;

	(void)data;
	wlkb = wl_container_of(listener, wlkb, destroy);
	wl_list_remove(&wlkb->modifiers.link);
	wl_list_remove(&wlkb->key.link);
	wl_list_remove(&wlkb->destroy.link);
	wl_list_remove(&wlkb->link);
	xkb_keymap_unref(wlkb->own);
	free(wlkb);
	/* Gone with a key held: no key up comes from it. */
	if (!keyboards_held())
		dom0_sleep_keys_up();

	/*
	 * Always advertise keyboard capability even when no physical
	 * device remains.  Clients need a wl_keyboard resource to
	 * receive focus enter/leave and key events from virtual
	 * keyboards (wtype, remote desktop).  Dropping the capability
	 * forces clients to destroy their wl_keyboard, losing queued
	 * events on reconnect.
	 */
	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
}

/* --- Keyboard shortcuts inhibit (zwp_keyboard_shortcuts_inhibit_v1) ------- */

/*
 * Per-inhibitor bookkeeping, stashed in wlr_keyboard_shortcuts_inhibitor_v1.data.
 */
struct kb_shortcuts_inhibitor {
	struct wl_listener	destroy;
};

/*
 * A keyboard shortcuts inhibitor was destroyed: clear it if it was the
 * active inhibitor, then free our bookkeeping.
 */
static void
kb_shortcuts_inhibitor_destroy_handler(struct wl_listener *listener,
    void *data)
{
	struct kb_shortcuts_inhibitor	*inh;

	(void)data;
	inh = wl_container_of(listener, inh, destroy);

	if (active_kb_shortcuts_inhibitor != NULL &&
	    active_kb_shortcuts_inhibitor->data == inh)
		active_kb_shortcuts_inhibitor = NULL;

	wl_list_remove(&inh->destroy.link);
	free(inh);
}

/*
 * A client created a new keyboard shortcuts inhibitor.  Track its
 * destruction and activate it immediately if its surface already has
 * keyboard focus.
 */
static void
new_kb_shortcuts_inhibitor_handler(struct wl_listener *listener, void *data)
{
	struct wlr_keyboard_shortcuts_inhibitor_v1	*inhibitor = data;
	struct kb_shortcuts_inhibitor			*inh;
	struct wlr_surface				*focused;

	(void)listener;

	inh = calloc(1, sizeof(*inh));
	if (inh == NULL)
		err(1, "calloc kb_shortcuts_inhibitor");

	inh->destroy.notify = kb_shortcuts_inhibitor_destroy_handler;
	wl_signal_add(&inhibitor->events.destroy, &inh->destroy);
	inhibitor->data = inh;

	/* Activate immediately if the inhibitor's surface has focus. */
	if (wscr.base.focus != NULL) {
		focused = wl_win_surface(WL_WIN(wscr.base.focus));
		if (focused == inhibitor->surface) {
			wlr_keyboard_shortcuts_inhibitor_v1_activate(inhibitor);
			active_kb_shortcuts_inhibitor = inhibitor;
		}
	}
}

/*
 * Re-evaluate pointer focus after the scene graph changes (e.g. a new
 * window maps and is raised on top of the surface that previously held
 * pointer focus).  Without this, the new surface never receives
 * pointer_enter and cannot set a cursor — leaving it invisible.
 *
 * Unlike process_cursor_motion this does NOT trigger focus-follows-pointer
 * so it is safe to call right after focus_view() in map handlers.
 */
void
recheck_pointer_focus(void)
{
	struct wlr_scene_node	*node;
	struct wlr_surface	*surface = NULL;
	double			 sx, sy;

	/*
	 * Don't change pointer focus while a button is held — the
	 * Wayland protocol requires an implicit grab: events keep
	 * going to the surface that received the button press until
	 * all buttons are released.  Violating this crashes wlroots.
	 */
	if (seat->pointer_state.button_count > 0)
		return;

	node = wlr_scene_node_at(&scene->tree.node,
	    cursor->x, cursor->y, &sx, &sy);

	if (node != NULL && node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer		*sbuf;
		struct wlr_scene_surface	*ssurf;

		sbuf = wlr_scene_buffer_from_node(node);
		ssurf = wlr_scene_surface_try_from_buffer(sbuf);
		if (ssurf != NULL)
			surface = ssurf->surface;
	}

	if (surface != NULL)
		wl_menu_pointer_enter(surface, sx, sy);
	else {
		cursor_shape("default");
		wlr_seat_pointer_notify_clear_focus(seat);
	}
}

/* --- Pointer events ------------------------------------------------------ */

/*
 * The window under the pointer that is on a workspace: none for the
 * bar, a gap, a wallpaper, or a menu on no workspace.
 */
static struct wl_win *
win_under_cursor(void)
{
	struct wlr_scene_node	*node;
	struct wl_win		*ww;
	double			 sx, sy;

	node = wlr_scene_node_at(&scene->tree.node, cursor->x, cursor->y,
	    &sx, &sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER)
		return (NULL);
	if ((ww = wl_win_from_node(node)) == NULL || ww->w.ws == NULL)
		return (NULL);
	return (ww);
}

/*
 * The workspace's own focus restored: w when given, else the
 * workspace's MRU (a launcher on it wins, ws_focus_target); none to
 * take it unfocuses.
 */
static void
focus_ws_target(struct swm_workspace *ws, struct wl_win *w)
{
	struct swm_win	*t;

	if (w == NULL && ws != NULL && (t = ws_focus_target(ws)) != NULL)
		w = WL_WIN(t);
	if (w == NULL || !focus_view(w))
		unfocus_current();
}

/*
 * spectrwm's follow_pointer: in a situation of type (SWM_FOCUS_TYPE_*),
 * whether the pointer's window is the one to focus -- focus_mode says
 * follow for it, and the pointer is on the focused region, whose
 * workspace does not map on focus.
 */
bool
follow_pointer(unsigned int type)
{
	struct swm_screen	*s = &wscr.base;

	return (follow_mode(type) && s->r_focus != NULL &&
	    !ws_maponfocus(s->r_focus->ws) &&
	    region_under(s, (int)cursor->x, (int)cursor->y) == s->r_focus);
}

/*
 * spectrwm's focus_follow, after a situation focus_mode says to follow
 * the pointer in: with the pointer on the focused region (or the root
 * region) and its workspace not mapping on focus, the window under the
 * pointer takes the focus (a modal on its workspace instead,
 * pointer_focus_win), and one that refuses the pointer
 * (NOFOCUSPOINTER, no input) leaves it where it is; with none under
 * it, or the pointer elsewhere, w takes it when it is on the region,
 * else the workspace's own focus does.
 */
void
focus_follow(struct wl_win *w)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r = s->r_focus, *rr;
	struct wl_win		*pw;

	if (r == NULL)
		return;
	if (w != NULL && (w->w.ws == NULL || w->w.ws->r != r))
		w = NULL;
	rr = region_under(s, (int)cursor->x, (int)cursor->y);
	if (!ws_maponfocus(r->ws) && rr != NULL && (rr == r || rr == s->r) &&
	    (pw = win_under_cursor()) != NULL) {
		pw = WL_WIN(pointer_focus_win(&pw->w));
		if (!(pw->w.quirks & SWM_Q_NOFOCUSPOINTER) &&
		    !win_noinput(&pw->w))
			focus_view(pw);
		return;
	}
	focus_ws_target(r->ws, w);
}

/*
 * Focus-follows-pointer: the window under the pointer, or, when there
 * is none that takes the keyboard -- an empty workspace, the bar, a
 * gap, a wallpaper -- the region under it, as swm-x11's motionnotify
 * and spectrwm's do.  The region is where a spawn goes (r_focus), so
 * a terminal opened on an empty monitor opens where the pointer is.
 * Not a window on no workspace (an override-redirect menu), not
 * while dom0 holds the seat, and not at all when focus_mode says
 * manual: then only a binding moves the focus.
 */
static void
pointer_focus(struct wl_win *ww)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	if (dom0_owns_input() || !follow_mode(SWM_FOCUS_TYPE_BORDER))
		return;
	if (ww != NULL) {
		if (ww->w.ws == NULL || (ww->w.quirks & SWM_Q_NOFOCUSPOINTER))
			return;
		/* A modal on its workspace keeps the focus. */
		ww = WL_WIN(pointer_focus_win(&ww->w));
		/*
		 * The focused window again, but from an empty region the
		 * pointer focused (the keyboard stays where it was): its
		 * region is the focused one again.
		 */
		if (&ww->w == s->focus && ww->w.ws->r == s->r_focus)
			return;
		if (!win_noinput(&ww->w)) {
			focus_view(ww);
			return;
		}
	}
	r = region_under(s, (int)cursor->x, (int)cursor->y);
	if (r != NULL && r != s->r_focus)
		focus_region(r);
}

/*
 * Where a held press on a session's window went (Wayland's implicit
 * grab): the drag's motion and the release go to that window, wherever
 * the pointer is.  A session's window is no surface of the seat, so the
 * release went to whatever was under the pointer, and the session never
 * heard its press end.  A press on a host surface (PRESS_SEAT) keeps
 * no window: its release goes to the seat, whose focus follows the
 * pointer as wlroots moves it, onto another window or a session's.
 */
static enum { PRESS_NONE, PRESS_SEAT, PRESS_BUS } press_to;
static struct wl_win		*press_ww;	/* NULL once it is gone */
static struct bus_session	*press_bs;	/* NULL once it is gone */
static uint64_t			 press_sid;	/* press_ww's, kept */

/* The press's window gone: its release still goes, by its id. */
void
press_win_gone(struct wl_win *ww)
{
	if (press_ww == ww)
		press_ww = NULL;
}

/* The press's session gone: nothing more goes to it. */
void
press_session_gone(struct bus_session *bs)
{
	if (press_bs == bs) {
		press_bs = NULL;
		press_ww = NULL;
	}
}

/* A held press's drag, to the session window the press went to: 1. */
static int
press_drag(void)
{
	struct wl_win	*ww = press_ww;

	if (press_to != PRESS_BUS || ww == NULL || wl_menu_held() == 0 ||
	    session_locked())
		return (0);
	bus_session_send_pointer(ww->bus_session, ww->bus_surface_id,
	    cursor->x - ww->w.g.x, cursor->y - ww->w.g.y, 0, 0);
	return (1);
}

static void
process_cursor_motion(uint32_t time)
{
	struct wlr_scene_node	*node;
	struct wlr_surface	*surface = NULL;
	struct wl_win		*ww;
	double			 sx, sy;

	/* The pointer onto another output: its cursor plane (wl_cursor.c). */
	cursor_tag_refresh();

	if (press_drag())
		return;

	/* Find the surface under the cursor. */
	node = wlr_scene_node_at(&scene->tree.node,
	    cursor->x, cursor->y, &sx, &sy);

	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
		cursor_shape("default");
		wlr_seat_pointer_notify_clear_focus(seat);
		pointer_focus(NULL);
		return;
	}

	/* Try to extract a wlr_surface from the scene buffer. */
	{
		struct wlr_scene_buffer		*sbuf;
		struct wlr_scene_surface	*ssurf;

		sbuf = wlr_scene_buffer_from_node(node);
		ssurf = wlr_scene_surface_try_from_buffer(sbuf);
		if (ssurf != NULL)
			surface = ssurf->surface;
	}

	/*
	 * Check if the node belongs to a bus surface.  Bus surfaces
	 * don't have a wlr_surface — pointer events go over the bus.
	 */
	ww = wl_win_from_node(node);
	if (ww != NULL && wl_win_is_bus(ww)) {
		if (session_locked())
			return;
		bus_session_send_pointer(ww->bus_session,
		    ww->bus_surface_id, sx, sy, 0, 0);
		wlr_seat_pointer_notify_clear_focus(seat);
		pointer_focus(ww);
		return;
	}

	if (surface != NULL) {
		wl_menu_pointer_enter(surface, sx, sy);
		wlr_seat_pointer_notify_motion(seat, time, sx, sy);
	} else {
		wlr_seat_pointer_notify_clear_focus(seat);
	}

	pointer_focus(ww);
}

/*
 * Apply pointer constraint motion clamping.
 *
 * LOCKED: The cursor stays where it was when the constraint was activated.
 *   The raw deltas are forwarded to the client as relative motion but the
 *   cursor itself does not move.  When the constraint has a cursor_hint,
 *   keep the cursor at the hint position.
 *
 * CONFINED: The cursor moves normally but is clamped to the constraint
 *   region (in surface-local coordinates).
 */
static void
apply_pointer_constraint(double dx, double dy)
{
	struct wlr_pointer_constraint_v1	*con = active_constraint;
	pixman_region32_t			 region;
	int					 gx, gy;
	double					 sx, sy, new_sx, new_sy;

	if (con == NULL)
		return;

	/*
	 * Need the surface's global position to convert between
	 * cursor (global) and surface-local coordinates.
	 */
	if (wscr.base.focus == NULL)
		return;
	if (WL_WIN(wscr.base.focus)->scene_tree == NULL)
		return;
	if (!wlr_scene_node_coords(
	    &WL_WIN(wscr.base.focus)->scene_tree->node, &gx, &gy))
		return;

	if (con->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		/*
		 * LOCKED: undo the cursor movement, keep cursor at the
		 * hint position if one was set, otherwise at the original
		 * position.  Forward deltas via relative pointer.
		 */
		if (con->current.cursor_hint.enabled) {
			wlr_cursor_warp(cursor, NULL,
			    gx + con->current.cursor_hint.x,
			    gy + con->current.cursor_hint.y);
		} else {
			/* Undo the move. */
			wlr_cursor_move(cursor, NULL, -dx, -dy);
		}
	} else {
		/* CONFINED: clamp cursor to the constraint region. */
		sx = cursor->x - gx;
		sy = cursor->y - gy;
		new_sx = sx;
		new_sy = sy;

		pixman_region32_init(&region);
		constraint_get_region(con, &region);
		clamp_to_region(&region, &new_sx, &new_sy);
		pixman_region32_fini(&region);

		if (new_sx != sx || new_sy != sy)
			wlr_cursor_warp(cursor, NULL,
			    gx + new_sx, gy + new_sy);
	}
}

/* The cursor moved: a grab follows it, else the pointer focus. */
static void
cursor_moved(uint32_t time_msec)
{
	switch (grab_mode) {
	case CURSOR_MOVE:
		process_move();
		return;
	case CURSOR_RESIZE:
		process_resize();
		return;
	case CURSOR_NORMAL:
		break;
	}
	process_cursor_motion(time_msec);
}

/*
 * The cursor moved by dx, dy at time, relative or absolute: the seat
 * is awake, a pointer constraint holds, and the move takes effect.
 */
static void
cursor_motion_done(double dx, double dy, uint32_t time)
{
	if (idle_notifier != NULL)
		wlr_idle_notifier_v1_notify_activity(idle_notifier, seat);
	if (active_constraint != NULL)
		apply_pointer_constraint(dx, dy);
	cursor_moved(time);
}

static void
cursor_motion_handler(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_motion_event	*event = data;

	(void)listener;
	wlr_cursor_move(cursor, &event->pointer->base,
	    event->delta_x, event->delta_y);
	cursor_motion_done(event->delta_x, event->delta_y, event->time_msec);
}

static void
cursor_motion_abs_handler(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_motion_absolute_event	*event = data;
	double						 old_cx, old_cy;

	(void)listener;
	old_cx = cursor->x;
	old_cy = cursor->y;
	wlr_cursor_warp_absolute(cursor, &event->pointer->base,
	    event->x, event->y);
	cursor_motion_done(cursor->x - old_cx, cursor->y - old_cy,
	    event->time_msec);
}

/*
 * Convert a Linux BTN_* code to an SWM button number (1-based, X11-style).
 * BTN_LEFT/RIGHT/MIDDLE map to 1/3/2 respectively.
 */
static uint32_t
linux_button_to_swm(uint32_t btn)
{
	switch (btn) {
	case BTN_LEFT:		return (SWM_BUTTON_1);
	case BTN_RIGHT:		return (SWM_BUTTON_3);
	case BTN_MIDDLE:	return (2);
	default:		return (0);
	}
}

static bool	pointer_is_virtual(struct wlr_pointer *);

static void
cursor_button_handler(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_button_event	*event = data;
	struct wlr_keyboard		*kb;
	struct swm_binding		*bp;
	uint16_t			 mods;
	uint32_t			 swm_btn;
	bool				 handled = false;

	(void)listener;

	if (idle_notifier != NULL)
		wlr_idle_notifier_v1_notify_activity(idle_notifier, seat);
	wl_menu_button(event->state == WL_POINTER_BUTTON_STATE_PRESSED);

	/*
	 * A click on the guru's band continues, before any binding or a
	 * grab's end; the press and its release are the band's, never a
	 * window's.
	 */
	if (!session_locked() && guru_button(cursor->x, cursor->y,
	    event->button, event->state == WL_POINTER_BUTTON_STATE_PRESSED,
	    !pointer_is_virtual(event->pointer)))
		return;

	/* End interactive move/resize on button release. */
	if (grab_mode != CURSOR_NORMAL &&
	    event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		end_interactive();
		return;
	}

	/*
	 * Check button bindings on press.  The modifier state comes
	 * from the keyboard; if no keyboard is active, mods = 0.
	 */
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		/* A band has the keyboard: no Mod+click binding either. */
		if (session_locked() || guru_has_keyboard())
			goto passthrough;

		kb = wlr_seat_get_keyboard(seat);
		mods = (kb != NULL) ?
		    wlr_mods_to_swm(wlr_keyboard_get_modifiers(kb)) : 0;
		swm_btn = linux_button_to_swm(event->button);

		if (swm_btn != 0) {
			/* Try exact mod match first. */
			bp = binding_lookup(mods, BTNBIND, swm_btn);

			/*
			 * Fall back to ANYMOD binding if no exact match.
			 * SWM_MOD_ANY bindings (e.g. click-to-focus) must
			 * match regardless of held modifiers.
			 */
			if (bp == NULL)
				bp = binding_lookup(SWM_MOD_ANY, BTNBIND,
				    swm_btn);

			if (bp != NULL) {
				handled = dispatch_binding(bp);

				/*
				 * BINDING_F_REPLAY: the click should also
				 * reach the client (spectrwm replays focus
				 * clicks so the window gets the press).
				 */
				if (bp->flags & BINDING_F_REPLAY)
					handled = false;
			}
		}
	}

passthrough:
	if (!handled) {
		/*
		 * Route the button to the window under the cursor,
		 * not the focused window.  For bus surfaces, do a
		 * scene hit-test to find the correct wl_win, then
		 * compute surface-local coordinates from the window
		 * geometry (not from the hit node — the hit may be
		 * on a border rect whose local coords are wrong).
		 */
		struct wlr_scene_node	*btn_node;
		struct wl_win		*btn_ww, *to_ww;
		struct bus_session	*to_bs;
		uint64_t		 to_sid;
		double			 bsx, bsy;
		int			 pressed, drop;

		btn_node = wlr_scene_node_at(&scene->tree.node,
		    cursor->x, cursor->y, &bsx, &bsy);
		btn_ww = (btn_node != NULL) ?
		    wl_win_from_node(btn_node) : NULL;
		if (session_locked() || btn_ww == NULL ||
		    !wl_win_is_bus(btn_ww))
			btn_ww = NULL;

		/*
		 * The first button down on a session's window keeps the
		 * release and each button till the last is up in that
		 * window (press_to).  The release always goes, its window
		 * gone or the screen locked since: the session counts the
		 * buttons held, and one never let go keeps its menus the
		 * grab's way for good.  No new press while locked, none
		 * once the session is gone.
		 */
		pressed = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
		if (pressed && wl_menu_held() == 1) {
			press_to = btn_ww != NULL ? PRESS_BUS : PRESS_SEAT;
			press_ww = btn_ww;
			press_bs = btn_ww != NULL ? btn_ww->bus_session : NULL;
			press_sid = btn_ww != NULL ? btn_ww->bus_surface_id : 0;
		}
		to_ww = btn_ww;
		to_bs = btn_ww != NULL ? btn_ww->bus_session : NULL;
		to_sid = btn_ww != NULL ? btn_ww->bus_surface_id : 0;
		drop = 0;
		if (press_to == PRESS_BUS) {
			to_ww = press_ww;
			to_bs = press_bs;
			to_sid = press_sid;
			drop = to_bs == NULL || (pressed && session_locked());
		} else if (press_to == PRESS_SEAT)
			to_bs = NULL;
		if (wl_menu_held() == 0) {
			press_to = PRESS_NONE;
			press_ww = NULL;
			press_bs = NULL;
		}
		if (drop)
			return;

		if (to_bs != NULL) {
			if (pressed) {
				wl_menu_press(NULL);
				bus_session_press_outside(to_bs);
			}
			/* Window-geometry-relative; its window gone, 0,0. */
			bsx = to_ww != NULL ? cursor->x - to_ww->w.g.x : 0.0;
			bsy = to_ww != NULL ? cursor->y - to_ww->w.g.y : 0.0;
			bus_session_send_pointer(to_bs, to_sid, bsx, bsy,
			    event->button, event->state);
		} else {
			if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
				wl_menu_press(
				    seat->pointer_state.focused_surface);
				/* Locked: no session hears of a press. */
				if (!session_locked())
					bus_session_press_outside(NULL);
			}
			wlr_seat_pointer_notify_button(seat,
			    event->time_msec,
			    event->button, event->state);
		}
	}
}

static void
cursor_axis_handler(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_axis_event	*event = data;
	struct wlr_scene_node		*node;
	struct wl_win			*bw;
	double				 sx, sy;
	int64_t				 d;

	(void)listener;
	if (idle_notifier != NULL)
		wlr_idle_notifier_v1_notify_activity(idle_notifier, seat);

	/*
	 * Route scroll to the window under the cursor, not the focused
	 * window.  Same approach as cursor_button_handler: scene hit-test
	 * to find the correct bus surface_id.
	 */
	node = wlr_scene_node_at(&scene->tree.node,
	    cursor->x, cursor->y, &sx, &sy);
	bw = (node != NULL) ? wl_win_from_node(node) : NULL;

	if (!session_locked() && bw != NULL && wl_win_is_bus(bw)) {
		d = (int64_t)(event->delta * 256.0);
		bus_session_send_scroll(bw->bus_session,
		    bw->bus_surface_id,
		    (uint64_t)event->orientation,
		    (uint64_t)event->source,
		    (uint64_t)d,
		    (uint64_t)(int64_t)event->delta_discrete);
		return;
	}

	wlr_seat_pointer_notify_axis(seat, event->time_msec,
	    event->orientation, event->delta, event->delta_discrete,
	    event->source, event->relative_direction);
}

static void
cursor_frame_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	wlr_seat_pointer_notify_frame(seat);
}

static void
seat_request_cursor_handler(struct wl_listener *listener, void *data)
{
	struct wlr_seat_pointer_request_set_cursor_event *event = data;

	(void)listener;

	/* Don't let clients override the grab cursor. */
	if (grab_mode != CURSOR_NORMAL)
		return;

	/* Only allow the focused client to set the cursor. */
	if (seat->pointer_state.focused_client == event->seat_client) {
		cursor_client();
		wlr_cursor_set_surface(cursor, event->surface,
		    event->hotspot_x, event->hotspot_y);
	}
}

/*
 * A shape a client asks for by name (cursor-shape-v1), as Firefox does
 * to show its pointer again after it hid it with set_cursor(NULL): the
 * same rules as a cursor image.
 */
static void
cursor_shape_request_handler(struct wl_listener *listener, void *data)
{
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;

	(void)listener;

	/* Don't let clients override the grab cursor. */
	if (grab_mode != CURSOR_NORMAL)
		return;

	/* Only allow the focused client to set the cursor. */
	if (seat->pointer_state.focused_client == event->seat_client)
		cursor_shape(wlr_cursor_shape_v1_name(event->shape));
}

/* --- Input device events ------------------------------------------------- */

static void	settings_device(struct wlr_input_device *);

/*
 * The real keyboards, each with its own layout held
 * (keyboards_lock_keymap); a program's is not here.
 */
static struct wl_list	keyboards = { &keyboards, &keyboards };
/* An outside lock client holds the session: the keyboards are US. */
static bool		keyboards_us;

/*
 * The US keymap, loaded once: the image's (keymap-us.xkb, as
 * password_utf8's), else xkb's us layout (byol, a test's init).  NULL said.
 */
static struct xkb_keymap *
keymap_us(void)
{
	static struct xkb_keymap	*us;
	static bool			 tried;
	const struct xkb_rule_names	 names = { .layout = "us" };
	struct xkb_context		*xc;
	FILE				*kf;

	if (tried)
		return (us);
	tried = true;
	if ((xc = xkb_context_new(XKB_CONTEXT_NO_FLAGS)) == NULL)
		return (NULL);
	if ((kf = fopen("/etc/scrotwmos/keymap-us.xkb", "r")) != NULL) {
		us = xkb_keymap_new_from_file(xc, kf,
		    XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
		(void)fclose(kf);
	}
	if (us == NULL)
		us = xkb_keymap_new_from_names(xc, &names,
		    XKB_KEYMAP_COMPILE_NO_FLAGS);
	xkb_context_unref(xc);
	if (us == NULL)
		warnx("no US keymap: an outside lock reads the layout's keys");
	return (us);
}

/*
 * An outside lock client (byol's swaylock) reads its password through the
 * keymap the seat gives it.  The stub reads the same password in the
 * layout keys.wrap names, its own (passwords_own), or else as US: then,
 * while the client holds the lock, every keyboard is US; its own layout
 * comes back at the unlock.  The dom0's own lock reads its password as
 * the stub does already (password_utf8).
 */
void
keyboards_lock_keymap(bool us)
{
	struct wl_keyboard	*wlkb;
	struct xkb_keymap	*km = us ? keymap_us() : NULL;

	if (us && (passwords_own() || km == NULL))
		return;
	keyboards_us = us;
	wl_list_for_each(wlkb, &keyboards, link)
		wlr_keyboard_set_keymap(wlkb->wlr_keyboard, us ? km :
		    wlkb->own);
}

/* Whether a real keyboard holds a key down (a sleep waits it out). */
bool
keyboards_held(void)
{
	struct wl_keyboard	*wlkb;

	wl_list_for_each(wlkb, &keyboards, link)
		if (wlkb->wlr_keyboard->num_keycodes > 0)
			return (true);
	return (false);
}

static void
new_keyboard(struct wlr_input_device *device, enum key_trust trust)
{
	struct wl_keyboard	*wlkb;
	struct wlr_keyboard	*kb;
	struct xkb_context	*xkb_ctx;
	struct xkb_keymap	*keymap;
	FILE			*kf;

	wlkb = calloc(1, sizeof(*wlkb));
	if (wlkb == NULL)
		err(1, "calloc keyboard");

	kb = wlr_keyboard_from_input_device(device);
	wlkb->wlr_keyboard = kb;
	wlkb->trust = trust;

	/*
	 * The XKB keymap.  The dom0 has no /usr/share/X11/xkb tree (~3MB):
	 * its layout is precompiled, /etc/scrotwmos/keymap.xkb (the stub
	 * serves the install's from the ESP, unauthenticated, over the
	 * image's).  A file that fails to load falls back to the image's US
	 * keymap (keymap_us), which needs no data tree.  With neither file
	 * (dev, byol: the data tree is there), the RMLVO defaults.
	 */
	xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (xkb_ctx == NULL) {
		warnx("xkb_context_new failed");
		free(wlkb);
		return;
	}
	keymap = NULL;
	kf = fopen("/etc/scrotwmos/keymap.xkb", "r");
	if (kf != NULL) {
		keymap = xkb_keymap_new_from_file(xkb_ctx, kf,
		    XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
		(void)fclose(kf);
		if (keymap == NULL && keymap_us() != NULL) {
			warnx("keymap.xkb failed to load; US keymap");
			keymap = xkb_keymap_ref(keymap_us());
		} else if (keymap == NULL)
			warnx("keymap.xkb failed to load; xkb data");
	}
	if (keymap == NULL)
		keymap = xkb_keymap_new_from_names(xkb_ctx, NULL,
		    XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap == NULL) {
		warnx("could not build an xkb keymap");
		xkb_context_unref(xkb_ctx);
		free(wlkb);
		return;
	}
	/*
	 * A real keyboard's own layout held, US while an outside lock
	 * client holds.  A program's (a virtual keyboard) types through
	 * the keymap it uploads: never swapped, never listed.
	 */
	wlkb->own = keymap;
	if (trust != KEY_PROGRAM && keyboards_us && keymap_us() != NULL)
		wlr_keyboard_set_keymap(kb, keymap_us());
	else
		wlr_keyboard_set_keymap(kb, keymap);
	xkb_context_unref(xkb_ctx);
	if (trust != KEY_PROGRAM)
		wl_list_insert(&keyboards, &wlkb->link);
	else
		wl_list_init(&wlkb->link);

	settings_device(device);

	/* Wire up listeners. */
	wlkb->modifiers.notify = keyboard_handle_modifiers;
	wl_signal_add(&kb->events.modifiers, &wlkb->modifiers);

	wlkb->key.notify = keyboard_handle_key;
	wl_signal_add(&kb->events.key, &wlkb->key);

	wlkb->destroy.notify = keyboard_handle_destroy;
	wl_signal_add(&device->events.destroy, &wlkb->destroy);

	wlr_seat_set_keyboard(seat, kb);

	/*
	 * If a surface already has focus but never received keyboard
	 * enter (because no keyboard device existed at focus time),
	 * send it now.  This happens in headless mode when a virtual
	 * keyboard connects after the first window opened.
	 */
	/*
	 * A keyboard arriving is not a focus change and does not pass
	 * through focus_view, so the refusal there does not reach here.
	 *
	 * While locked the seat belongs to the lock surface, never to
	 * s->focus -- that still names the window which had it before
	 * the screen locked, and handing the keyboard back to that is
	 * the leak the lock exists to prevent.  It is also the only
	 * chance the lock surface gets: it asks for the keyboard when
	 * it maps, and a compositor with no keyboard yet has nothing to
	 * give it.  A headless one never does until a virtual keyboard
	 * connects, which is to say until someone tries to type the
	 * passphrase.  Unlocked, a layer surface that holds the keyboard
	 * has it before the focus does (layer_give_keyboard).
	 */
	if (session_locked()) {
		struct wlr_surface	*ls = lock_focus_surface();

		if (ls != NULL) {
			lock_end_seat_grabs("keyboard added");
			wlr_seat_keyboard_notify_enter(seat, ls,
			    kb->keycodes, kb->num_keycodes, &kb->modifiers);
		}
	} else if (!dom0_owns_input() && !layer_give_keyboard() &&
	    wscr.base.focus != NULL) {
		struct wl_win		*fw = WL_WIN(wscr.base.focus);
		struct wlr_surface	*focused_surface;

		focused_surface = wl_win_surface(fw);
		if (!wl_win_is_bus(fw) && focused_surface != NULL)
			wlr_seat_keyboard_enter(seat, focused_surface,
			    kb->keycodes, kb->num_keycodes, &kb->modifiers);
	}
}

/*
 * F7's record of the input devices (wl.h): slots 0..input_nrec - 1 are
 * filled; a full record reuses the oldest gone, else the oldest, in its
 * place (a slot's listener is live, so no slot moves).
 */
static struct input_rec	input_rec[INPUT_RECS];
static int		input_nrec;

const struct input_rec *
input_recs(int *n)
{
	*n = input_nrec;
	return (input_rec);
}

static void
input_rec_gone(struct wl_listener *listener, void *data)
{
	struct input_rec	*r = wl_container_of(listener, r, destroy);

	(void)data;
	r->gone = true;
	r->dev = NULL;
	wl_list_remove(&r->destroy.link);
}

static void
input_rec_add(struct wlr_input_device *device, const char *sys, bool refused)
{
	struct input_rec	*r;
	struct timespec		 ts;
	int			 i, use = -1;

	if (input_nrec < INPUT_RECS)
		use = input_nrec++;
	else {
		for (i = 0; i < INPUT_RECS; i++)
			if (input_rec[i].gone && (use == -1 ||
			    input_rec[i].at_ms < input_rec[use].at_ms))
				use = i;
		if (use == -1)
			for (use = 0, i = 1; i < INPUT_RECS; i++)
				if (input_rec[i].at_ms < input_rec[use].at_ms)
					use = i;
		if (!input_rec[use].gone)
			wl_list_remove(&input_rec[use].destroy.link);
	}
	r = &input_rec[use];
	memset(r, 0, sizeof(*r));
	(void)strlcpy(r->name, device->name != NULL ? device->name :
	    "(unnamed)", sizeof(r->name));
	r->kind = device->type == WLR_INPUT_DEVICE_KEYBOARD ?
	    INPUT_REC_KEYBOARD : device->type == WLR_INPUT_DEVICE_POINTER ?
	    INPUT_REC_POINTER : device->type == WLR_INPUT_DEVICE_TOUCH ?
	    INPUT_REC_TOUCH : device->type == WLR_INPUT_DEVICE_TABLET ?
	    INPUT_REC_TABLET : device->type == WLR_INPUT_DEVICE_TABLET_PAD ?
	    INPUT_REC_PAD : INPUT_REC_SWITCH;
	if (sys != NULL)
		(void)strlcpy(r->sysname, sys, sizeof(r->sysname));
	clock_gettime(CLOCK_MONOTONIC, &ts);
	r->at_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
	r->refused = refused;
	r->dev = device;
	r->destroy.notify = input_rec_gone;
	wl_signal_add(&device->events.destroy, &r->destroy);
}

/*
 * F12's settings: the world's, read from the monitor once before the
 * cursor and the devices come (settings_load), then F12's
 * (settings_set).  A field 0 is not set: the dom0's default, and a
 * pointer's switch libinput's own.
 */
static struct keys_settings	settings;

/* A device as the settings say: a keyboard's repeat, a pointer's feel. */
static void
settings_device(struct wlr_input_device *device)
{
	struct libinput_device	*ldev;

	if (device->type == WLR_INPUT_DEVICE_KEYBOARD) {
		wlr_keyboard_set_repeat_info(
		    wlr_keyboard_from_input_device(device), settings.rate != 0 ?
		    settings.rate : KB_REPEAT_RATE, settings.delay != 0 ?
		    settings.delay : KB_REPEAT_DELAY);
		return;
	}
	if (device->type != WLR_INPUT_DEVICE_POINTER ||
	    !wlr_input_device_is_libinput(device) ||
	    (ldev = wlr_libinput_get_device_handle(device)) == NULL)
		return;
	(void)libinput_device_config_accel_set_profile(ldev,
	    settings.profile == KEYS_SET_FLAT ?
	    LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT :
	    LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE);
	(void)libinput_device_config_accel_set_speed(ldev, settings.speed != 0 ?
	    (settings.speed - 11) / 10.0 : DEFAULT_ACCEL_SPEED);
	/*
	 * F12's, where the world set it; else the config's natural_scroll;
	 * else the device's own.  Always set: a reload that turned it off
	 * finds it on.
	 */
	if (libinput_device_config_scroll_has_natural_scroll(ldev))
		(void)libinput_device_config_scroll_set_natural_scroll_enabled(
		    ldev, settings.natural != 0 ?
		    settings.natural == KEYS_SET_ON : natural_scroll ? 1 :
		    libinput_device_config_scroll_get_default_natural_scroll_enabled(
		    ldev));
	if (settings.tap != 0 &&
	    libinput_device_config_tap_get_finger_count(ldev) > 0)
		(void)libinput_device_config_tap_set_enabled(ldev,
		    settings.tap == KEYS_SET_ON ? LIBINPUT_CONFIG_TAP_ENABLED :
		    LIBINPUT_CONFIG_TAP_DISABLED);
	if (settings.left != 0 &&
	    libinput_device_config_left_handed_is_available(ldev))
		(void)libinput_device_config_left_handed_set(ldev,
		    settings.left == KEYS_SET_ON);
}

/* The cursor's size: F12's, else the config's, else the default. */
static int
settings_cursor(void)
{
	return (settings.cursor != 0 ? settings.cursor :
	    wayland_cursor_size > 0 ? wayland_cursor_size :
	    DEFAULT_CURSOR_SIZE);
}

/*
 * The world's, before the cursor and the devices; none: the defaults.
 * Only a dom0 has a world and F12 (its panels), so the other builds,
 * byol's and a test's init, ask for none and run the defaults.
 */
static void
settings_load(void)
{
#ifdef SWM_DOM0
	char	err[HELPER_ERR_MAX + 1];

	if (privsep_settings(HELPER_SETTINGS_GET, &settings, err,
	    sizeof(err)) != 0) {
		memset(&settings, 0, sizeof(settings));
		warnx("settings: %s; the defaults", err);
	}
#endif
}

void
settings_now(struct keys_settings *s)
{
	*s = settings;
	if (s->speed == 0)
		s->speed = (uint8_t)lround(DEFAULT_ACCEL_SPEED * 10 + 11);
	if (s->profile == 0)
		s->profile = KEYS_SET_ADAPTIVE;
	if (s->natural == 0)
		s->natural = KEYS_SET_OFF;
	if (s->tap == 0)
		s->tap = KEYS_SET_OFF;
	if (s->left == 0)
		s->left = KEYS_SET_OFF;
	if (s->rate == 0)
		s->rate = KB_REPEAT_RATE;
	if (s->delay == 0)
		s->delay = KB_REPEAT_DELAY;
	if (s->cursor == 0)
		s->cursor = (uint16_t)settings_cursor();
	if (s->uplink == 0)
		s->uplink = KEYS_SET_UPLINK_WIRED;
}

/* Each device there as F12's settings and the config say. */
static void
settings_devices(void)
{
	int	i;

	for (i = 0; i < input_nrec; i++)
		if (!input_rec[i].gone && !input_rec[i].refused &&
		    input_rec[i].dev != NULL)
			settings_device(input_rec[i].dev);
}

/*
 * SETTINGS SET's reply: the world's settings as saved, put to the devices,
 * the cursor and the net VM; then the asker told (settings_set).
 */
static struct helper_settings	settings_req;
static void			(*settings_told)(int, const char *);

static void
settings_set_done(int rc, const char *err, void *arg)
{
	void		(*told)(int, const char *) = settings_told;
	struct keys_settings	w = settings_req.s;
	bool			mode;

	(void)arg;
	settings_told = NULL;
	if (rc == 0) {
		mode = w.uplink != settings.uplink || w.devvm != settings.devvm;
		settings = w;
		settings_devices();
		cursor_size(settings_cursor());
		/* The net VM told only of its own: F12's rows are not its. */
		if (mode)
			trunk_mode_again();
	}
	if (told != NULL)
		told(rc == 0 ? 0 : -1, err);
}

/*
 * The world's settings s saved by the monitor, never waited on: 0 asked
 * (told(0 or -1, why) once it answered, never before this returns), or
 * -1 (one still out), told nothing.
 */
int
settings_set(const struct keys_settings *s, void (*told)(int, const char *))
{
	if (settings_told != NULL || privsep_async_pending(settings_set_done))
		return (-1);
	memset(&settings_req, 0, sizeof(settings_req));
	settings_req.mode = HELPER_SETTINGS_SET;
	settings_req.s = *s;
	settings_told = told;
	privsep_async_settings(&settings_req, settings_set_done, NULL);
	return (0);
}

#ifdef SWM_DOM0
/*
 * The lid: a switch device's lid closing sleeps the machine, the lock first
 * (dom0_sleep) -- never as it is added: libinput sends a lid's state as it
 * adds it, and a lid closed at boot sleeps nothing ("Nothing").  Nor on any
 * add, a VT's return's included: the state sent as the lid is added only sets
 * it -- adding, until an idle callback once the add's events are through.
 * Each lid's state is kept, for a wake with it still shut (lid_closed).  A
 * switch the monitor refused never gets here.  The dom0 build's only: a dev
 * run's lid is the host's.
 */
struct lid {
	bool			 closed;
	struct wl_event_source	*adding;	/* idle; NULL once added */
	struct wl_listener	 toggle;
	struct wl_listener	 destroy;
	struct wl_list		 link;		/* lids */
};

static struct wl_list	lids = { &lids, &lids };

static void
lid_toggle_handler(struct wl_listener *listener, void *data)
{
	struct lid			*l = wl_container_of(listener, l, toggle);
	struct wlr_switch_toggle_event	*ev = data;

	if (ev->switch_type != WLR_SWITCH_TYPE_LID)
		return;
	l->closed = ev->switch_state == WLR_SWITCH_STATE_ON;
	if (l->closed && l->adding == NULL) {
		warnx("lid: closed");
		dom0_sleep();
	}
}

static void
lid_added(void *data)
{
	struct lid	*l = data;

	l->adding = NULL;		/* the loop frees an idle source */
}

static void
lid_destroy_handler(struct wl_listener *listener, void *data)
{
	struct lid	*l = wl_container_of(listener, l, destroy);

	(void)data;
	if (l->adding != NULL)
		wl_event_source_remove(l->adding);
	wl_list_remove(&l->toggle.link);
	wl_list_remove(&l->destroy.link);
	wl_list_remove(&l->link);
	free(l);
}

static void
new_switch(struct wlr_input_device *device)
{
	struct lid	*l;

	if ((l = calloc(1, sizeof(*l))) == NULL) {
		warn("input: a switch, not watched for the lid");
		return;
	}
	l->toggle.notify = lid_toggle_handler;
	wl_signal_add(&wlr_switch_from_input_device(device)->events.toggle,
	    &l->toggle);
	l->destroy.notify = lid_destroy_handler;
	wl_signal_add(&device->events.destroy, &l->destroy);
	wl_list_insert(&lids, &l->link);
	l->adding = wl_event_loop_add_idle(wl_display_get_event_loop(wl_dpy),
	    lid_added, l);
}
#endif

bool
lid_closed(void)
{
#ifdef SWM_DOM0
	struct lid	*l;

	wl_list_for_each(l, &lids, link)
		if (l->closed)
			return (true);
#endif
	return (false);
}

/*
 * A device wired, or not: refused, it is not wired to the seat or cursor,
 * so its events reach nothing; kept, a keyboard does F11's acts.
 */
static void
new_input_wire(struct wlr_input_device *device, bool kept, bool refused)
{
	if (refused) {
		warnx("input: REFUSED runtime hotplug '%s' (allow_hotplug=0)",
		    device->name != NULL ? device->name : "(unnamed)");
		return;
	}

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		new_keyboard(device, kept ? KEY_KEPT : KEY_REAL);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		wlr_cursor_attach_input_device(cursor, device);
		settings_device(device);
		break;
#ifdef SWM_DOM0
	case WLR_INPUT_DEVICE_SWITCH:
		new_switch(device);
		break;
#endif
	default:
		break;
	}

	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
}

#ifdef SWM_DOM0
/*
 * A device held for its DEVICE CHECK: not wired till the monitor answers,
 * never waited on.  Its destroy before the answer drops the answer: the
 * device is gone, nothing is wired.
 */
struct input_held {
	struct wlr_input_device	*device;
	struct wl_listener	 destroy;
	bool			 gone;
};

static void
input_held_gone(struct wl_listener *listener, void *data)
{
	struct input_held	*h = wl_container_of(listener, h, destroy);

	(void)data;
	h->gone = true;
	h->device = NULL;
	wl_list_remove(&h->destroy.link);
}

/* DEVICE CHECK's answer: kept, or not; the device wired, or refused. */
static void
input_held_done(int rc, const char *err, void *arg)
{
	struct input_held	*h = arg;
	enum ans_dev_do		 d;
	bool			 kept, refused;
	int			 i;

	(void)err;
	if ((d = ans_dev_answer(h->gone, rc, allow_hotplug)) == ANS_DEV_DROP) {
		free(h);
		return;
	}
	wl_list_remove(&h->destroy.link);
	kept = d == ANS_DEV_WIRE_KEPT;
	refused = d == ANS_DEV_REFUSE;
	for (i = 0; i < input_nrec; i++)
		if (!input_rec[i].gone && input_rec[i].dev == h->device)
			input_rec[i].refused = refused;
	new_input_wire(h->device, kept, refused);
	free(h);
}
#endif

static void
new_input_handler(struct wl_listener *listener, void *data)
{
	struct wlr_input_device	*device = data;
	const char		*sys = NULL;
#ifdef SWM_DOM0
	struct input_held	*h;
#endif

	(void)listener;

	/* Log every input device libinput hands us -- the answer to "did the
	 * compositor see my keyboard?" on real hardware (silence = libinput /
	 * libudev-zero enumerated nothing). */
	warnx("input: new %s '%s'",
	    device->type == WLR_INPUT_DEVICE_KEYBOARD ? "keyboard" :
	    device->type == WLR_INPUT_DEVICE_POINTER ? "pointer" :
	    device->type == WLR_INPUT_DEVICE_TOUCH ? "touch" : "device",
	    device->name != NULL ? device->name : "(unnamed)");
	if (wlr_input_device_is_libinput(device))
		sys = libinput_device_get_sysname(
		    wlr_libinput_get_device_handle(device));

	/*
	 * Appliance: the monitor says.  In the boot, its debounce, every
	 * device is taken and stamped, for a wake; after it, a device that
	 * appears is the BadUSB vector unless its stamp is kept: one taken at
	 * boot, back after a wake, or accepted in F7.  Refused, it is not
	 * wired to the seat or cursor, so its events reach nothing -- unless
	 * the operator opted back in with allow_hotplug, which lets it in but
	 * does not keep it: a keyboard not kept cannot do F11's acts that
	 * lose history or write a disk (wl_gate.h).  Only the PID-1
	 * appliance; a normal session is unaffected, and keeps no keyboard.
	 */
#ifdef SWM_DOM0
	/*
	 * The monitor asked, never waited on: the device held, shown refused
	 * till the answer (input_held_done).  One that cannot be held (no
	 * memory): refused, failing closed.
	 */
	if (swm_is_pid1 && sys != NULL) {
		input_rec_add(device, sys, true);
		if ((h = calloc(1, sizeof(*h))) == NULL) {
			new_input_wire(device, false, !allow_hotplug);
			return;
		}
		h->device = device;
		h->destroy.notify = input_held_gone;
		wl_signal_add(&device->events.destroy, &h->destroy);
		privsep_async_device(sys, NULL, HELPER_DEVICE_CHECK, 0,
		    input_held_done, h);
		return;
	}
	input_rec_add(device, sys, swm_is_pid1 && !allow_hotplug);
	new_input_wire(device, false, swm_is_pid1 && !allow_hotplug);
#else
	input_rec_add(device, sys, false);
	new_input_wire(device, false, false);
#endif
}

/*
 * Virtual keyboards (from wtype, remote desktop, input methods) arrive
 * through zwp_virtual_keyboard_manager_v1, NOT through the backend's
 * new_input signal.  Handle them identically to physical keyboards.
 */
static void
new_virtual_keyboard_handler(struct wl_listener *listener, void *data)
{
	struct wlr_virtual_keyboard_v1	*vkb = data;

	(void)listener;
#ifdef SWM_TEST_KEYS
	/*
	 * The test build's alone (regress/test_ctl.sh): its keyboards
	 * are a device's, so a test types what a real keyboard does.
	 */
	new_keyboard(&vkb->keyboard.base, KEY_REAL);
#else
	new_keyboard(&vkb->keyboard.base, KEY_PROGRAM);
#endif
}

/* The virtual pointers are the manager's own list: pointer_is_virtual. */
static struct wlr_virtual_pointer_manager_v1	*vptr_mgr;
/* A program's pointer of the compositor's own making: dev.vm's. */
static struct wlr_pointer			*program_pointer;

/*
 * Whether a pointer is a program's -- a client's (virtual-pointer-v1) or
 * dev.vm's -- not a device of the dom0's: the dom0's band takes no
 * continue from one.
 */
static bool
pointer_is_virtual(struct wlr_pointer *p)
{
	struct wlr_virtual_pointer_v1	*vp;

	if (p == program_pointer)
		return (true);
	if (vptr_mgr == NULL)
		return (false);
	wl_list_for_each(vp, &vptr_mgr->virtual_pointers, link)
		if (&vp->pointer == p)
			return (true);
	return (false);
}

/*
 * Virtual pointers (from wlrctl, remote desktop, accessibility tools)
 * arrive through zwlr_virtual_pointer_manager_v1, NOT the backend's
 * new_input signal.  Attach the pointer to the cursor like a physical
 * one so its motion, buttons and axis reach the seat.
 */
static void
new_virtual_pointer_handler(struct wl_listener *listener, void *data)
{
	struct wlr_virtual_pointer_v1_new_pointer_event	*event = data;

	(void)listener;
	wlr_cursor_attach_input_device(cursor, &event->new_pointer->pointer.base);
	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
}

/*
 * A program's keyboard and pointer of the compositor's own making, dev.vm's:
 * the keyboard KEY_PROGRAM as a virtual one is, the pointer on the cursor as
 * a virtual one and a program's (pointer_is_virtual); input_program_gone
 * before their finish.
 */
void
input_program_add(struct wlr_keyboard *kb, struct wlr_pointer *p)
{
	new_keyboard(&kb->base, KEY_PROGRAM);
	program_pointer = p;
	wlr_cursor_attach_input_device(cursor, &p->base);
	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
}

void
input_program_gone(void)
{
	program_pointer = NULL;
}

/* --- Output management (wlr-output-management-unstable-v1) --------------- */

/*
 * Rebuild the output manager's configuration snapshot from live output
 * state and broadcast it to clients (wlr-randr, kanshi, ...).
 */
static void
update_output_config(void)
{
	struct wlr_output_configuration_v1	*config;
	struct wlr_output_configuration_head_v1 *head;
	struct wl_output			*wlo;
	struct wlr_box				 box;

	/*
	 * The root region covers every monitor at once: libswm falls
	 * back to its geometry for a window whose workspace is not on
	 * a screen (get_boundary).  wlroots already keeps the layout's
	 * extents, so ask it for them instead of adding outputs up.
	 */
	if (wscr.base.r != NULL) {
		wlr_output_layout_get_box(output_layout, NULL, &box);
		X(wscr.base.r) = box.x;
		Y(wscr.base.r) = box.y;
		WIDTH(wscr.base.r) = (uint32_t)box.width;
		HEIGHT(wscr.base.r) = (uint32_t)box.height;
		wscr.base.r->g_usable = wscr.base.r->g;
	}

	/* Sessions mirror the screen size on every output change. */
	session_bus_output_size_changed();

	if (output_mgr == NULL)
		return;

	config = wlr_output_configuration_v1_create();
	if (config == NULL) {
		warnx("wlr_output_configuration_v1_create failed");
		return;
	}

	wl_list_for_each(wlo, &outputs, link) {
		head = wlr_output_configuration_head_v1_create(config,
		    wlo->wlr_output);
		if (head == NULL)
			continue;
		wlr_output_layout_get_box(output_layout, wlo->wlr_output,
		    &box);
		head->state.x = box.x;
		head->state.y = box.y;
	}

	wlr_output_manager_v1_set_configuration(output_mgr, config);
}

static bool		 output_modeset(struct wl_output *,
			    const struct wlr_output_state *);
static struct wl_output	*output_of(struct wlr_output *);

/*
 * A configuration held while an output in it shows the screen's frame:
 * applied once dom0's frame has flipped on each of them.
 */
static struct {
	struct wlr_output_configuration_v1	*config;
	struct wlr_backend_output_state		*states;
	size_t					 n;
} held_cfg;

/* Every output of states free to modeset; each held starts its wait. */
static bool
output_config_free(struct wlr_backend_output_state *states, size_t n)
{
	size_t	i;
	bool	free_all = true;

	for (i = 0; i < n; i++)
		if (screen_hold_modeset(states[i].output))
			free_all = false;
	return (free_all);
}

static void
output_config_apply(struct wlr_output_configuration_v1 *config,
    struct wlr_backend_output_state *states, size_t n)
{
	size_t	i;

	if (wlr_backend_commit(backend, states, n)) {
		wlr_output_configuration_v1_send_succeeded(config);
		update_output_config();
	} else
		wlr_output_configuration_v1_send_failed(config);
	for (i = 0; i < n; i++)
		wlr_output_state_finish(&states[i].base);
	free(states);
	wlr_output_configuration_v1_destroy(config);
}

/* The held configuration, if any: failed, and forgotten. */
static void
output_config_fail(void)
{
	size_t	i;

	if (held_cfg.config == NULL)
		return;
	wlr_output_configuration_v1_send_failed(held_cfg.config);
	for (i = 0; i < held_cfg.n; i++)
		wlr_output_state_finish(&held_cfg.states[i].base);
	free(held_cfg.states);
	wlr_output_configuration_v1_destroy(held_cfg.config);
	memset(&held_cfg, 0, sizeof(held_cfg));
}

/* A held configuration that names o, which goes: failed. */
static void
output_config_drop(struct wlr_output *o)
{
	size_t	i;

	for (i = 0; held_cfg.config != NULL && i < held_cfg.n; i++)
		if (held_cfg.states[i].output == o) {
			output_config_fail();
			return;
		}
}

/* A held configuration, once dom0's frame has flipped on its outputs. */
static void
output_config_due(void)
{
	if (held_cfg.config == NULL ||
	    !output_config_free(held_cfg.states, held_cfg.n))
		return;
	output_config_apply(held_cfg.config, held_cfg.states, held_cfg.n);
	memset(&held_cfg, 0, sizeof(held_cfg));
}

/*
 * A client requested to apply a new output configuration: at once, or
 * held as above.  A held one a newer replaces fails.
 */
static void
output_mgr_apply_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output_configuration_v1	*config = data;
	struct wlr_backend_output_state		*states;
	size_t					 states_len;

	(void)listener;

	states = wlr_output_configuration_v1_build_state(config, &states_len);
	if (states == NULL) {
		wlr_output_configuration_v1_send_failed(config);
		wlr_output_configuration_v1_destroy(config);
		return;
	}
	output_config_fail();
	if (output_config_free(states, states_len)) {
		output_config_apply(config, states, states_len);
		return;
	}
	held_cfg.config = config;
	held_cfg.states = states;
	held_cfg.n = states_len;
}

/*
 * A client requested to test (but not apply) a new output configuration.
 */
static void
output_mgr_test_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output_configuration_v1	*config = data;
	struct wlr_backend_output_state		*states;
	size_t					 states_len;
	size_t					 i;

	(void)listener;

	states = wlr_output_configuration_v1_build_state(config, &states_len);
	if (states == NULL) {
		wlr_output_configuration_v1_send_failed(config);
		wlr_output_configuration_v1_destroy(config);
		return;
	}

	if (wlr_backend_test(backend, states, states_len))
		wlr_output_configuration_v1_send_succeeded(config);
	else
		wlr_output_configuration_v1_send_failed(config);

	for (i = 0; i < states_len; i++)
		wlr_output_state_finish(&states[i].base);
	free(states);
	wlr_output_configuration_v1_destroy(config);
}

/* --- Output power management (wlr-output-power-management-unstable-v1) --- */

/*
 * A client (e.g. a lock screen) requested an output be turned on or off.
 */
static void
output_power_set_mode_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output_power_v1_set_mode_event *event = data;
	struct wlr_output_state	 state;
	struct wl_output	*wlo;

	(void)listener;

	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state,
	    event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
	if ((wlo = output_of(event->output)) == NULL ||
	    !output_modeset(wlo, &state))
		warnx("output power: commit failed for %s",
		    event->output->name);
	wlr_output_state_finish(&state);
}

/* --- Output events ------------------------------------------------------- */


/* A buffer on the output that may not take a plane closes the gate. */
static void
output_scanout_buffer(struct wlr_scene_buffer *sb, int sx, int sy,
    void *data)
{
	bool	*ok = data;

	(void)sx;
	(void)sy;
	if (sb->buffer != NULL && bus_buffer_given(sb->buffer) == NULL)
		*ok = false;
}

/*
 * Direct scanout's gate, before the frame is built: open only while
 * every buffer on the output, one covered by another too (a disabled
 * one, a workspace not shown, is not walked), is one dom0 gave a
 * session (an allow list: anything else is drawn), never on a second
 * GPU's output (wlroots copies to it and lets the buffer go at the
 * commit, not the flip), never after a failed commit on the plane.
 * Closed by wlroots' public lock that forces a draw; the lock is a
 * counter screen capture shares, so dom0 moves its own only when its
 * flag changes.
 */
static void
output_scanout_gate(struct wl_output *wlo, struct wlr_scene_output *so)
{
	bool	ok = !wlo->scanout_off;

	if (ok && wlr_output_is_drm(wlo->wlr_output) &&
	    wlr_drm_backend_get_parent(wlo->wlr_output->backend) != NULL)
		ok = false;
	if (ok)
		wlr_scene_output_for_each_buffer(so, output_scanout_buffer,
		    &ok);
	if (ok != wlo->scanout_locked)
		return;
	wlo->scanout_locked = !ok;
	wlr_output_lock_attach_render(wlo->wlr_output, !ok);
}

/* A commit with the gate open failed: the output is drawn from now on. */
static void
output_scanout_failed(struct wl_output *wlo)
{
	if (wlo->scanout_locked || wlo->scanout_off)
		return;
	wlo->scanout_off = true;
	warnx("output %s: a commit failed with direct scanout allowed; "
	    "drawn from now on", wlo->wlr_output->name);
}

/*
 * What each commit put on the screen: a session's given buffer, on the
 * plane, or dom0's own, drawn, and the modifier of dom0's own (wlroots
 * makes them with the plane's modifiers, or with none after a failed
 * test).  Said when it changes: dom0 logs wlroots at error level, where
 * its own lines are not.
 */
static void
output_commit_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output_event_commit	*ev = data;
	struct wlr_dmabuf_attributes	 a;
	struct wl_output		*wlo;
	const struct bus_session	*on;
	uint64_t			 mod = DRM_FORMAT_MOD_INVALID;

	wlo = wl_container_of(listener, wlo, commit);
	if (!(ev->state->committed & WLR_OUTPUT_STATE_BUFFER))
		return;
	on = bus_buffer_given(ev->state->buffer);
	if (on == NULL && ev->state->buffer != NULL &&
	    wlr_buffer_get_dmabuf(ev->state->buffer, &a))
		mod = a.modifier;
	if (on == wlo->on_plane && (on != NULL ||
	    (wlo->drawn_said && mod == wlo->drawn_mod)))
		return;
	wlo->on_plane = on;
	if (on != NULL) {
		warnx("output %s: session %s's frames on the plane",
		    wlo->wlr_output->name, bus_session_name(on));
		return;
	}
	wlo->drawn_said = true;
	wlo->drawn_mod = mod;
	warnx("output %s: drawn, its buffers on modifier %#llx",
	    wlo->wlr_output->name, (unsigned long long)mod);
}

/*
 * The scene draws the output again, after the screen's frames were on
 * it: what it drew last is not on screen, so it draws it whole.
 */
static void
output_scene_back(struct wl_output *wlo, struct wlr_scene_output *so)
{
	if (!wlo->composited)
		return;
	wlo->composited = false;
	wlr_damage_ring_add_whole(&so->damage_ring);
}

/*
 * A modeset of wlo: at once, or, while the screen's frame is on it,
 * held till the scene's frame has flipped there, as i915 waits for the
 * old buffer's write fences on a modeset.  The newest held wins.
 * false: it failed at once.
 */
static bool
output_modeset(struct wl_output *wlo, const struct wlr_output_state *st)
{
	if (wlo->modeset != NULL) {
		wlr_output_state_finish(wlo->modeset);
		free(wlo->modeset);
		wlo->modeset = NULL;
	}
	if (!screen_hold_modeset(wlo->wlr_output))
		return (wlr_output_commit_state(wlo->wlr_output, st));
	if ((wlo->modeset = calloc(1, sizeof(*wlo->modeset))) == NULL)
		return (false);
	wlr_output_state_init(wlo->modeset);
	if (!wlr_output_state_copy(wlo->modeset, st)) {
		free(wlo->modeset);
		wlo->modeset = NULL;
		return (false);
	}
	return (true);
}

/* A held modeset, once dom0's frame has flipped: now. */
static void
output_modeset_due(struct wl_output *wlo)
{
	if (wlo->modeset == NULL || screen_hold_modeset(wlo->wlr_output))
		return;
	if (!wlr_output_commit_state(wlo->wlr_output, wlo->modeset))
		warnx("output %s: a modeset held for dom0's frame failed",
		    wlo->wlr_output->name);
	wlr_output_state_finish(wlo->modeset);
	free(wlo->modeset);
	wlo->modeset = NULL;
}

static struct wl_output *
output_of(struct wlr_output *o)
{
	struct wl_output	*wlo;

	wl_list_for_each(wlo, &outputs, link)
		if (wlo->wlr_output == o)
			return (wlo);
	return (NULL);
}

static void
output_frame_handler(struct wl_listener *listener, void *data)
{
	struct wl_output			*wlo;
	struct wlr_scene_output			*scene_output;
	struct timespec				 now;
	struct wlr_output_state			 state;
	struct wlr_surface			*focused_surface;
	enum wp_tearing_control_v1_presentation_hint hint;
	bool					 want_tearing;

	(void)data;
	wlo = wl_container_of(listener, wlo, frame);

	scene_output = wlr_scene_get_scene_output(scene, wlo->wlr_output);
	if (scene_output == NULL)
		return;
	/* A modeset held for dom0's frame: its flip has landed, or not. */
	output_modeset_due(wlo);
	output_config_due();
	output_scanout_gate(wlo, scene_output);
	/*
	 * The cursor's tag, if the session that has the keyboard changed
	 * (wl_cursor.c): a focus or dom0's input taken or given back each
	 * damage a frame, so none goes by unseen, the screen's frames too.
	 */
	cursor_tag_refresh();
	/* The screen VM's SCENE of this output, when it is up (wl_screen.c). */
	screen_frame(wlo->wlr_output);
	/*
	 * Its composited frame shown: dom0 commits it, and the scene draws
	 * nothing here.  The frame event follows the flip, so the sessions'
	 * frames are done at it.
	 */
	if (screen_shows(wlo->wlr_output)) {
		screen_flip(wlo->wlr_output, !wlo->composited);
		wlo->composited = true;
		clock_gettime(CLOCK_MONOTONIC, &now);
		wlr_scene_output_send_frame_done(scene_output, &now);
		return;
	}
	output_scene_back(wlo, scene_output);

	/*
	 * Query the tearing control hint for the focused surface.
	 * If the client requested async presentation (tearing), set
	 * tearing_page_flip on the output state.
	 */
	want_tearing = false;
	if (tearing_ctrl_mgr != NULL && wscr.base.focus != NULL) {
		focused_surface = wl_win_surface(WL_WIN(wscr.base.focus));
		if (focused_surface != NULL) {
			hint =
			    wlr_tearing_control_manager_v1_surface_hint_from_surface(
			    tearing_ctrl_mgr, focused_surface);
			if (hint ==
			    WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC)
				want_tearing = true;
		}
	}

	if (want_tearing) {
		/*
		 * Build the scene state, enable tearing, and commit
		 * manually.  If the tearing commit fails (backend doesn't
		 * support it), fall back to a regular commit next frame.
		 */
		wlr_output_state_init(&state);
		if (wlr_scene_output_build_state(scene_output, &state,
		    NULL)) {
			state.tearing_page_flip = true;
			if (!wlr_output_commit_state(wlo->wlr_output,
			    &state)) {
				/*
				 * Tearing commit rejected; clear tearing and
				 * retry as a normal vsync commit.
				 */
				state.tearing_page_flip = false;
				if (!wlr_output_commit_state(wlo->wlr_output,
				    &state)) {
					warnx("frame: vsync fallback commit failed");
					output_scanout_failed(wlo);
				}
			}
		}
		wlr_output_state_finish(&state);
	} else {
#ifdef SWM_DOM0
		bool	need = wlr_scene_output_needs_frame(scene_output);

		if (!wlr_scene_output_commit(scene_output, NULL))
			output_scanout_failed(wlo);
		else {
			screen_scene_drew(wlo->wlr_output);
			if (need)
				dom0_first_frame();
		}
#else
		if (!wlr_scene_output_commit(scene_output, NULL))
			output_scanout_failed(wlo);
		else
			screen_scene_drew(wlo->wlr_output);
#endif
	}

	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
}

/*
 * dom0's frame is up on o: the lock, a band, or a panel there.  The
 * scene draws o then, never the screen.
 */
bool
dom0_frame_up(struct wlr_output *o)
{
	return (session_locked() || guru_shown() || panel_on(o));
}

/*
 * dom0's frame on every output in one commit, so the lock comes up on
 * every screen at one flip.  Only when no output has a flip pending,
 * which the DRM backend refuses; else, or when the commit fails, each
 * output takes the frame at its own, as the scene's damage already
 * asks.  Returns 1 when committed in one call.
 */
int
output_commit_all(const char *why)
{
	struct wlr_backend_output_state	*st;
	struct wlr_scene_output		*sout;
	struct wl_output		*wlo;
	struct timespec			 now;
	size_t				 i, n = 0, max = 0;
	int				 ok = 0;

	wl_list_for_each(wlo, &outputs, link) {
		if (!wlo->wlr_output->enabled)
			continue;
		if (wlo->wlr_output->frame_pending) {
			warnx("%s: output %s has a flip pending: each output "
			    "at its own flip", why, wlo->wlr_output->name);
			return (0);
		}
		max++;
	}
	if (max == 0 || (st = calloc(max, sizeof(*st))) == NULL)
		return (0);
	wl_list_for_each(wlo, &outputs, link) {
		if (!wlo->wlr_output->enabled || n == max ||
		    (sout = wlr_scene_get_scene_output(scene,
		    wlo->wlr_output)) == NULL)
			continue;
		output_scanout_gate(wlo, sout);
		output_scene_back(wlo, sout);
		st[n].output = wlo->wlr_output;
		wlr_output_state_init(&st[n].base);
		if (!wlr_scene_output_build_state(sout, &st[n].base, NULL)) {
			wlr_output_state_finish(&st[n].base);
			warnx("%s: output %s's frame not built: each output "
			    "at its own flip", why, wlo->wlr_output->name);
			goto out;
		}
		n++;
	}
	ok = n > 0 && wlr_backend_commit(backend, st, n);
	if (ok) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		for (i = 0; i < n; i++) {
			screen_scene_drew(st[i].output);
			if ((sout = wlr_scene_get_scene_output(scene,
			    st[i].output)) != NULL)
				wlr_scene_output_send_frame_done(sout, &now);
		}
	}
	warnx("%s: %s %zu output%s in one commit", why,
	    ok ? "committed to" : "could not commit to", n, n == 1 ? "" : "s");
out:
	for (i = 0; i < n; i++)
		wlr_output_state_finish(&st[i].base);
	free(st);
	return (ok);
}

/*
 * Every region's geometry, worked out from the layout as it is now.
 *
 * wlroots repacks auto-laid-out outputs whenever one is added,
 * removed or changes mode, and says so on output_layout's change
 * signal — after the repack, which is the part that matters.  A
 * destroy handler runs before it: wlr_output_finish emits the
 * output's destroy signal first and only then finishes its addons,
 * and the layout is hooked on as an addon, so an unplug seen from
 * there still has the dying output in the layout and every box is
 * one screen stale.  This runs on the change signal instead, and it
 * is the only place that computes a region's geometry after the
 * first, so a manual split is worked out from its spec rather than
 * flattened to the full output box.
 */
static void
regions_reflow(void)
{
	struct swm_screen		*s = &wscr.base;
	struct swm_region		*r;
	struct wl_region		*wr;
	const struct region_spec	*specs;
	struct wlr_box			 box;
	int				 w, h, nspecs;

	TAILQ_FOREACH(r, &s->rl, entry) {
		wr = WL_REGION(r);
		if (wr->output == NULL)
			continue;
		wlr_output_effective_resolution(wr->output, &w, &h);
		wlr_output_layout_get_box(output_layout, wr->output, &box);
		X(r) = box.x;
		Y(r) = box.y;
		WIDTH(r) = (uint32_t)w;
		HEIGHT(r) = (uint32_t)h;

		nspecs = region_specs_for_screen(wr->seq, &specs);
		if (wr->spec >= 0 && wr->spec < nspecs &&
		    specs[wr->spec].w <= (uint32_t)w &&
		    specs[wr->spec].h <= (uint32_t)h) {
			X(r) = box.x + (int)specs[wr->spec].x;
			Y(r) = box.y + (int)specs[wr->spec].y;
			WIDTH(r) = specs[wr->spec].w;
			HEIGHT(r) = specs[wr->spec].h;
		}
		r->g_usable = r->g;
	}
}

/*
 * Take every output down before the scene goes.
 *
 * main() destroys the scene graph and then the backend, and
 * destroying the backend hands each output a destroy event: the
 * handler below would then restack, ask the scene what is under the
 * pointer, and disable scene nodes the scene destroy has already
 * freed.  Guarding the calls one at a time leaves the next one to be
 * written unguarded — wlr_output_finish asserts the destroy listener
 * list is empty for the same reason.  Remove the listeners instead,
 * and the backend has nothing to notify.
 */
static void
output_cleanup(void)
{
	struct wl_output	*wlo, *tmp;

	wl_list_for_each_safe(wlo, tmp, &outputs, link) {
		wl_list_remove(&wlo->link);
		wl_list_remove(&wlo->frame.link);
		wl_list_remove(&wlo->request_state.link);
		wl_list_remove(&wlo->destroy.link);
		wl_list_remove(&wlo->commit.link);
		if (wlo->region != NULL) {
			TAILQ_REMOVE(&wscr.base.rl, &wlo->region->base, entry);
			kill_refs_region(&wlo->region->base);
			free(wlo->region);
		}
		free(wlo);
	}
}

static void
output_layout_change_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	regions_reflow();
	layer_arrange_all();
	do_stack();
	update_output_config();
	/* What covers an output follows it: the lock's covers, the band, a panel. */
	lock_layout();
	guru_refresh();
	panel_refresh();
}

static void
output_request_state_handler(struct wl_listener *listener, void *data)
{
	struct wl_output			*wlo;
	struct wlr_output_event_request_state	*event = data;

	wlo = wl_container_of(listener, wlo, request_state);
	/*
	 * A mode change repacks the layout, and the layout says so on
	 * its change signal once it has: output_layout_change_handler
	 * does the geometry.
	 */
	(void)output_modeset(wlo, event->state);
}

static void
output_destroy_handler(struct wl_listener *listener, void *data)
{
	struct wl_output	*wlo;
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;
	struct swm_workspace	*ws, *primary_ws;
	struct swm_win		*w, *nxt;

	(void)data;
	wlo = wl_container_of(listener, wlo, destroy);

	/* A modeset or a configuration held for dom0's frame goes with it. */
	if (wlo->modeset != NULL) {
		wlr_output_state_finish(wlo->modeset);
		free(wlo->modeset);
		wlo->modeset = NULL;
	}
	output_config_drop(wlo->wlr_output);

	/* Close layer surfaces bound to this output before teardown. */
	layer_close_for_output(wlo->wlr_output);

	/*
	 * Detach extra manual regions carved from this output.  Their
	 * workspaces keep their windows and become reachable again
	 * when a region frees up — never orphan windows silently.
	 */
	{
		struct swm_region	*r2, *rnxt;

		TAILQ_FOREACH_SAFE(r2, &s->rl, entry, rnxt) {
			if (WL_REGION(r2)->output != wlo->wlr_output)
				continue;
			if (wlo->region != NULL &&
			    r2 == &wlo->region->base)
				continue;
			if (r2->ws != NULL)
				r2->ws->r = NULL;
			TAILQ_REMOVE(&s->rl, r2, entry);
			kill_refs_region(r2);
			free(r2);
		}
	}

	if (wlo->region == NULL) {
		/* Output destroyed before region was assigned (no free ws). */
		wl_list_remove(&wlo->link);
		wl_list_remove(&wlo->frame.link);
		wl_list_remove(&wlo->request_state.link);
		wl_list_remove(&wlo->destroy.link);
		wl_list_remove(&wlo->commit.link);
		free(wlo);
		return;
	}

	r = &wlo->region->base;
	ws = r->ws;

	/*
	 * Put the focus on a monitor that still exists, before
	 * migration, so there is somewhere to migrate to.  The test is
	 * "have we no focused region", not "was it this one": the
	 * carved-region loop above clears the focus when it frees the
	 * region holding it, and that can happen with other monitors
	 * still connected.  A NULL focused region stops every action
	 * and drops every window that maps afterwards, so leaving one
	 * behind wedges a compositor that still has a screen.  NULL
	 * only when this was the last monitor, which the migration
	 * below reads as nowhere to go.  The root region is never a
	 * candidate: it is not in the list, having no output.
	 */
	if (s->r_focus == NULL || s->r_focus == r) {
		s->r_focus = TAILQ_FIRST(&s->rl);
		if (s->r_focus == r)
			s->r_focus = TAILQ_NEXT(r, entry);
	}

	/*
	 * Clear focus if focused window was on the destroyed region's
	 * workspace.  Must happen BEFORE migration changes w->ws.
	 */
	if (s->focus != NULL && s->focus->ws == ws)
		unfocus_current();

	/*
	 * Migrate windows from this region's workspace to the primary
	 * region's workspace so they are not orphaned.
	 */
	if (s->r_focus != NULL && ws != NULL && s->r_focus->ws != NULL) {
		primary_ws = s->r_focus->ws;
		for (w = TAILQ_FIRST(&ws->winlist); w != NULL; w = nxt) {
			nxt = TAILQ_NEXT(w, entry);
			TAILQ_REMOVE(&ws->winlist, w, entry);
			w->ws = primary_ws;
			TAILQ_INSERT_TAIL(&primary_ws->winlist, w, entry);
			if (WL_WIN(w)->scene_tree != NULL)
				wlr_scene_node_set_enabled(
				    &WL_WIN(w)->scene_tree->node, false);
		}
	}

	/* Clear dangling ws->r pointer. */
	if (ws != NULL)
		ws->r = NULL;

	/* Remove region from the region list and free it. */
	TAILQ_REMOVE(&s->rl, r, entry);
	kill_refs_region(r);
	free(wlo->region);
	wlo->region = NULL;

	/* Remove from output list and clean up listeners. */
	wl_list_remove(&wlo->link);
	wl_list_remove(&wlo->frame.link);
	wl_list_remove(&wlo->request_state.link);
	wl_list_remove(&wlo->destroy.link);
	wl_list_remove(&wlo->commit.link);
	free(wlo);
}

static void
new_output_handler(struct wl_listener *listener, void *data)
{
	static int			 output_seq;
	struct wlr_output		*output = data;
	struct wl_output		*wlo;
	struct wlr_output_state		 state;
	struct wlr_output_mode		*mode;
	struct wlr_output_layout_output	*lo;
	struct wlr_scene_output		*sout;
	struct swm_screen		*s = &wscr.base;
	struct wl_region		*wr;
	struct swm_region		*r;
	const struct region_spec	*specs;
	struct wlr_box			 box;
	int				 w, h, i, nspecs, my_seq;
	float				 oscale;

	my_seq = output_seq++;

	(void)listener;

	wlo = calloc(1, sizeof(*wlo));
	if (wlo == NULL)
		err(1, "calloc output");
	wlo->wlr_output = output;

	/* Initialize rendering for this output.  Returns false when the
	 * allocator's buffer caps do not match the backend (e.g. a gbm/DMABUF
	 * allocator handed to the pixman path) -- report that, not a bogus
	 * "mode commit failed" later. */
	if (!wlr_output_init_render(output, allocator, renderer)) {
		warnx("output: renderer/allocator caps do not match backend "
		    "for %s", output->name);
		free(wlo);
		return;
	}

	/* Set mode and scale. */
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);

	/*
	 * If wayland_output_width/height are set, find a matching mode.
	 * Otherwise use the display's preferred mode.
	 */
	mode = NULL;
	if (wayland_output_width > 0 && wayland_output_height > 0) {
		struct wlr_output_mode	*m;

		wl_list_for_each(m, &output->modes, link) {
			if (m->width == wayland_output_width &&
			    m->height == wayland_output_height) {
				mode = m;
				break;
			}
		}
		if (mode == NULL && wl_list_empty(&output->modes)) {
			/*
			 * No mode list at all: a virtual output (headless,
			 * nested Wayland/X11).  A custom mode is the only
			 * kind it has, so honour the requested size.
			 */
			warnx("output %s: virtual output, custom mode %dx%d",
			    output->name, wayland_output_width,
			    wayland_output_height);
			wlr_output_state_set_custom_mode(&state,
			    wayland_output_width, wayland_output_height, 0);
		} else if (mode == NULL) {
			/*
			 * A physical output that does not list this size.
			 * Forcing it as a custom mode is how the screen
			 * went black: a DRM driver accepts a mode the panel
			 * cannot scan out, the commit succeeds, and nothing
			 * is displayed -- and the message saying why is on
			 * that black screen.  Fall back to what the display
			 * says it can do, and say so.
			 */
			mode = wlr_output_preferred_mode(output);
			warnx("output %s: %dx%d is not a mode this display "
			    "offers; using its preferred %dx%d instead",
			    output->name, wayland_output_width,
			    wayland_output_height,
			    mode != NULL ? mode->width : 0,
			    mode != NULL ? mode->height : 0);
		}
	}
	if (mode == NULL &&
	    !(wayland_output_width > 0 && wayland_output_height > 0))
		mode = wlr_output_preferred_mode(output);
	if (mode != NULL)
		wlr_output_state_set_mode(&state, mode);

	/*
	 * wayland_scale = 0 means use the output's native scale
	 * (whatever the display reports).  Any positive value
	 * overrides it.
	 */
	oscale = (wayland_scale > 0) ? wayland_scale : output->scale;
	if (oscale < 1)
		oscale = 1;
	wlr_output_state_set_scale(&state, oscale);

	warnx("output %s: %dx%d phys %dx%dmm scale %.1f (config %.1f)",
	    output->name,
	    mode ? mode->width : wayland_output_width,
	    mode ? mode->height : wayland_output_height,
	    output->phys_width, output->phys_height, oscale,
	    wayland_scale);

	/* Load cursor theme at this output's scale before commit. */
	wlr_xcursor_manager_load(cursor_mgr, oscale);
	cursor_scale(oscale);

	if (!wlr_output_commit_state(output, &state)) {
		/*
		 * A custom mode (from wayland_output_width/height) can be
		 * rejected by the backend.  Retry with the preferred mode
		 * rather than dropping the output.
		 */
		mode = wlr_output_preferred_mode(output);
		if (mode != NULL) {
			warnx("output %s: custom mode commit failed, "
			    "retrying preferred %dx%d", output->name,
			    mode->width, mode->height);
			wlr_output_state_set_mode(&state, mode);
		}
		if (mode == NULL || !wlr_output_commit_state(output, &state)) {
			wlr_output_state_finish(&state);
			warnx("output: mode commit failed for %s",
			    output->name);
			free(wlo);
			return;
		}
	}
	wlr_output_state_finish(&state);

	/* Wire listeners. */
	wlo->frame.notify = output_frame_handler;
	wl_signal_add(&output->events.frame, &wlo->frame);

	wlo->request_state.notify = output_request_state_handler;
	wl_signal_add(&output->events.request_state, &wlo->request_state);

	wlo->destroy.notify = output_destroy_handler;
	wl_signal_add(&output->events.destroy, &wlo->destroy);

	wlo->commit.notify = output_commit_handler;
	wl_signal_add(&output->events.commit, &wlo->commit);

	/* Add to layout, create scene output.  Both return NULL on allocation
	 * failure; wlr_scene_output_layout_add_output() asserts non-NULL and
	 * would abort (a reboot on the PID-1 appliance).  Drop this output
	 * cleanly instead, unwiring the listeners wired just above. */
	lo = wlr_output_layout_add_auto(output_layout, output);
	sout = wlr_scene_output_create(scene, output);
	if (lo == NULL || sout == NULL) {
		warnx("output: layout/scene-output alloc failed for %s",
		    output->name);
		if (sout != NULL)
			wlr_scene_output_destroy(sout);
		if (lo != NULL)
			wlr_output_layout_remove(output_layout, output);
		wl_list_remove(&wlo->frame.link);
		wl_list_remove(&wlo->request_state.link);
		wl_list_remove(&wlo->destroy.link);
		wl_list_remove(&wlo->commit.link);
		free(wlo);
		return;
	}
	wlr_scene_output_layout_add_output(scene_layout, lo, sout);

	/* Allocate a region for this output. */
	wr = calloc(1, sizeof(*wr));
	if (wr == NULL)
		err(1, "calloc region");

	r = &wr->base;
	wr->output = output;
	wr->seq = my_seq;
	wr->spec = -1;

	/* Region geometry from layout position and effective resolution. */
	wlr_output_effective_resolution(output, &w, &h);
	wlr_output_layout_get_box(output_layout, output, &box);
	X(r) = box.x;
	Y(r) = box.y;
	WIDTH(r) = (uint32_t)w;
	HEIGHT(r) = (uint32_t)h;

	/*
	 * Manual regions: region = screen[N]:WxH+X+Y carves this
	 * output.  The first spec replaces the automatic full-output
	 * region; the rest are created below once the output is up.
	 */
	nspecs = region_specs_for_screen(my_seq, &specs);
	if (nspecs > 0 && specs[0].w <= (uint32_t)w &&
	    specs[0].h <= (uint32_t)h) {
		wr->spec = 0;
		X(r) = box.x + (int)specs[0].x;
		Y(r) = box.y + (int)specs[0].y;
		WIDTH(r) = specs[0].w;
		HEIGHT(r) = specs[0].h;
	}

	r->g_usable = r->g;
	r->s = s;
	r->has_bar = true;

	/* Assign the next workspace to this region. */
	{
		struct swm_workspace	*free_ws = NULL;

		if (next_ws_idx < workspace_limit) {
			free_ws = get_workspace(s, next_ws_idx);
			next_ws_idx++;
		} else {
			/* All sequential slots used; scan for unassigned. */
			for (i = 0; i < workspace_limit; i++) {
				struct swm_workspace *candidate;

				candidate = get_workspace(s, i);
				if (candidate != NULL &&
				    candidate->r == NULL) {
					free_ws = candidate;
					break;
				}
			}
		}

		if (free_ws == NULL) {
			warnx("no free workspace for output; skipping");
			/* Undo layout/scene entries created above. */
			wlr_scene_output_destroy(sout);
			wlr_output_layout_remove(output_layout, output);
			/* r/wlo not yet inserted into rl/outputs lists. */
			wl_list_remove(&wlo->frame.link);
			wl_list_remove(&wlo->request_state.link);
			wl_list_remove(&wlo->destroy.link);
			wl_list_remove(&wlo->commit.link);
			free(wlo);
			free(wr);
			return;
		}

		r->ws = free_ws;
		r->ws->r = r;
		r->ws->cur_layout = &layouts[SWM_V_STACK];
	}

	TAILQ_INSERT_TAIL(&s->rl, r, entry);

	/* The first monitor takes the focus. */
	if (s->r_focus == NULL)
		s->r_focus = r;

	wlo->region = wr;
	wl_list_insert(outputs.prev, &wlo->link);

	/* Additional manual regions carved from this output. */
	for (i = 1; i < nspecs; i++) {
		struct wl_region	*xr;
		struct swm_region	*r2;
		struct swm_workspace	*xws;

		if (specs[i].w > (uint32_t)w || specs[i].h > (uint32_t)h)
			continue;
		if (next_ws_idx >= workspace_limit) {
			warnx("region %d: no free workspace, skipping", i);
			continue;
		}
		xws = get_workspace(s, next_ws_idx);
		if (xws == NULL)
			continue;
		next_ws_idx++;

		xr = calloc(1, sizeof(*xr));
		if (xr == NULL)
			err(1, "calloc region");
		r2 = &xr->base;
		xr->output = output;
		xr->seq = my_seq;
		xr->spec = i;
		X(r2) = box.x + (int)specs[i].x;
		Y(r2) = box.y + (int)specs[i].y;
		WIDTH(r2) = specs[i].w;
		HEIGHT(r2) = specs[i].h;
		r2->g_usable = r2->g;
		r2->s = s;
		r2->has_bar = true;
		r2->ws = xws;
		xws->r = r2;
		xws->cur_layout = &layouts[SWM_V_STACK];
		TAILQ_INSERT_TAIL(&s->rl, r2, entry);
	}

	wlr_output_create_global(output, wl_dpy);

	/* If locked, cover the new output with a lock surface. */
	lock_new_output(output);
	/* And the band: an output that comes under a dead end is covered. */
	guru_refresh();

	update_output_config();

	/* Stack the workspace so the stacker string (+S) is initialized. */
	do_stack();
}

/* --- Quirks --------------------------------------------------------------- */


/* --- Foreign-toplevel protocol (taskbar integration) --------------------- */

/*
 * Handle request_activate from a foreign-toplevel client (e.g. waybar).
 * Focus the target window.
 */
static void
ftl_handle_request_activate(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, ftl_request_activate);

	if (ww->w.mapped && !session_locked())
		focus_view(ww);
}

/*
 * Handle request_close from a foreign-toplevel client.
 * Send the appropriate close event.
 */
static void
ftl_handle_request_close(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, ftl_request_close);

	if (!ww->w.mapped || session_locked())
		return;

	win_close(ww);
}

/*
 * Handle request_fullscreen from a foreign-toplevel client.
 * Focus the window and toggle fullscreen if the requested state differs.
 */
static void
ftl_handle_request_fullscreen(struct wl_listener *listener, void *data)
{
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *ev = data;
	struct wl_win		*ww;

	ww = wl_container_of(listener, ww, ftl_request_fullscreen);
	request_win_state(ww, WIN_REQ_FULLSCREEN, ev->fullscreen);
}

/*
 * Handle request_maximize from a foreign-toplevel client.
 * Focus the window and toggle maximize if the requested state differs.
 */
static void
ftl_handle_request_maximize(struct wl_listener *listener, void *data)
{
	struct wlr_foreign_toplevel_handle_v1_maximized_event *ev = data;
	struct wl_win		*ww;

	ww = wl_container_of(listener, ww, ftl_request_maximize);
	request_win_state(ww, WIN_REQ_MAXIMIZE, ev->maximized);
}

/*
 * Handle request_minimize from a foreign-toplevel client.
 * Iconify or uniconify the target window directly.
 */
static void
ftl_handle_request_minimize(struct wl_listener *listener, void *data)
{
	struct wlr_foreign_toplevel_handle_v1_minimized_event *ev = data;
	struct wl_win		*ww;

	ww = wl_container_of(listener, ww, ftl_request_minimize);
	request_win_state(ww, WIN_REQ_MINIMIZE, ev->minimized);
}

/*
 * Apply a client-requested state change: focus the window, then
 * toggle the state through the same paths keybindings use.  Shared
 * by foreign-toplevel requests (waybar) and session surface requests
 * forwarded over the bus (F11 in an in-session client).
 */
void
request_win_state(struct wl_win *ww, enum win_req which, bool value)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*next;

	if (!ww->w.mapped || session_locked())
		return;

	switch (which) {
	case WIN_REQ_FULLSCREEN:
		/*
		 * Apply the state to the requesting window itself
		 * (spectrwm: _NET_WM_STATE) — focus_view may redirect
		 * to a transient child, so focus alone cannot carry
		 * the target.
		 */
		if (s->focus != &ww->w)
			focus_view(ww);
		if (value != (FULLSCREEN(&ww->w) != 0))
			win_fullscreen_toggle(&ww->w);
		break;
	case WIN_REQ_MAXIMIZE:
		if (s->focus != &ww->w)
			focus_view(ww);
		if (value != (MAXIMIZED(&ww->w) != 0))
			win_maximize_toggle(&ww->w);
		break;
	case WIN_REQ_MINIMIZE:
		if (value && !HIDDEN(&ww->w)) {
			/* Iconify. */
			ewmh_apply_flags(&ww->w,
			    ww->w.ewmh_flags | SWM_F_HIDDEN);
			if (ww->ftl_handle != NULL)
				wlr_foreign_toplevel_handle_v1_set_minimized(
				    ww->ftl_handle, true);

			/* Hidden window cannot be the raised one. */
			if (ww->w.ws->focus_raise == &ww->w)
				ww->w.ws->focus_raise = NULL;

			if (s->focus == &ww->w) {
				next = get_focus_other(&ww->w);
				if (next == NULL ||
				    !focus_view(WL_WIN(next))) {
					ww->w.ws->focus = NULL;
					unfocus_current();
				}
			}
			do_stack();
		} else if (!value && HIDDEN(&ww->w)) {
			uniconify_win(&ww->w);
		}
		break;
	}
}

/*
 * Create a foreign-toplevel handle for the given window and wire up
 * request listeners.  Sets title and app_id from the window properties.
 */
void
ftl_create_handle(struct wl_win *ww)
{
	if (ftl_mgr == NULL)
		return;

	ww->ftl_handle = wlr_foreign_toplevel_handle_v1_create(ftl_mgr);
	if (ww->ftl_handle == NULL)
		return;

	if (ww->w.win_name != NULL)
		wlr_foreign_toplevel_handle_v1_set_title(ww->ftl_handle,
		    ww->w.win_name);
	if (ww->w.class_name != NULL)
		wlr_foreign_toplevel_handle_v1_set_app_id(ww->ftl_handle,
		    ww->w.class_name);

	ww->ftl_request_activate.notify = ftl_handle_request_activate;
	wl_signal_add(&ww->ftl_handle->events.request_activate,
	    &ww->ftl_request_activate);

	ww->ftl_request_close.notify = ftl_handle_request_close;
	wl_signal_add(&ww->ftl_handle->events.request_close,
	    &ww->ftl_request_close);

	ww->ftl_request_fullscreen.notify = ftl_handle_request_fullscreen;
	wl_signal_add(&ww->ftl_handle->events.request_fullscreen,
	    &ww->ftl_request_fullscreen);

	ww->ftl_request_maximize.notify = ftl_handle_request_maximize;
	wl_signal_add(&ww->ftl_handle->events.request_maximize,
	    &ww->ftl_request_maximize);

	ww->ftl_request_minimize.notify = ftl_handle_request_minimize;
	wl_signal_add(&ww->ftl_handle->events.request_minimize,
	    &ww->ftl_request_minimize);
}

/*
 * Destroy the foreign-toplevel handle for the given window, removing
 * all request listeners first.
 */
void
ftl_destroy_handle(struct wl_win *ww)
{
	if (ww->ftl_handle == NULL)
		return;

	wl_list_remove(&ww->ftl_request_activate.link);
	wl_list_remove(&ww->ftl_request_close.link);
	wl_list_remove(&ww->ftl_request_fullscreen.link);
	wl_list_remove(&ww->ftl_request_maximize.link);
	wl_list_remove(&ww->ftl_request_minimize.link);
	wlr_foreign_toplevel_handle_v1_destroy(ww->ftl_handle);
	ww->ftl_handle = NULL;
}

/*
 * Update the foreign-toplevel handle title from the window's win_name.
 */
void
ftl_update_title(struct wl_win *ww)
{
	if (ww->ftl_handle == NULL)
		return;

	wlr_foreign_toplevel_handle_v1_set_title(ww->ftl_handle,
	    ww->w.win_name != NULL ? ww->w.win_name : "");
}

/*
 * Update the foreign-toplevel handle app_id from the window's class_name.
 */
void
ftl_update_app_id(struct wl_win *ww)
{
	if (ww->ftl_handle == NULL)
		return;

	wlr_foreign_toplevel_handle_v1_set_app_id(ww->ftl_handle,
	    ww->w.class_name != NULL ? ww->w.class_name : "");
}

/* --- XDG toplevel events ------------------------------------------------- */

static void	resolve_parent(struct wl_win *);

/* The toplevel's title and app_id into the window's names. */
static void
xdg_title_take(struct wl_win *ww)
{
	free(ww->w.win_name);
	ww->w.win_name = NULL;
	if (ww->toplevel->title != NULL &&
	    (ww->w.win_name = strdup(ww->toplevel->title)) == NULL)
		err(1, "strdup win_name");
}

static void
xdg_app_id_take(struct wl_win *ww)
{
	free(ww->w.class_name);
	ww->w.class_name = NULL;
	free(ww->w.instance_name);
	ww->w.instance_name = NULL;
	if (ww->toplevel->app_id == NULL)
		return;
	if ((ww->w.class_name = strdup(ww->toplevel->app_id)) == NULL ||
	    (ww->w.instance_name = strdup(ww->toplevel->app_id)) == NULL)
		err(1, "strdup app_id");
}

static void
xdg_toplevel_map(struct wl_listener *listener, void *data)
{
	struct wl_win		*ww;
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;

	(void)data;
	ww = wl_container_of(listener, ww, map);

	if (s->r_focus == NULL || s->r_focus->ws == NULL) {
		warnx("toplevel mapped with no active output; ignoring");
		return;
	}

	ws = s->r_focus->ws;
	ww->w.ws = ws;
	ww->w.mapped = true;
	ww->w.type = SWM_WT_NORMAL;
	ww->w.accepts_focus = true;
	ww->w.can_delete = true;
	ww->w.main = &ww->w;

	/*
	 * Seed g from the XDG surface geometry so libswm has a sane
	 * initial size.  xdg_surface->geometry is the effective box
	 * (falls back to surface extent when the client hasn't called
	 * set_window_geometry).  current.geometry is only what the
	 * client explicitly set, often {0,0,0,0}.
	 */
	{
		struct wlr_box	box = ww->toplevel->base->geometry;
		struct wlr_surface *surf = ww->toplevel->base->surface;

		if (box.width <= 0 || box.height <= 0) {
			box.width = surf->current.width;
			box.height = surf->current.height;
		}
		ww->w.g.x = 0;
		ww->w.g.y = 0;
		ww->w.g.w = box.width > 0 ? box.width : 1;
		ww->w.g.h = box.height > 0 ? box.height : 1;
	}
	ww->w.g_float = ww->w.g;
	ww->w.g_floatref_root = true;
	ww->w.g_float_xy_valid = false;

	/* Fill title/class from XDG properties. */
	xdg_title_take(ww);
	xdg_app_id_take(ww);

	win_apply_quirks(&ww->w);

	/*
	 * Spawn workspace from the activation token.  Consumed here,
	 * after quirks are matched, so IGNORESPAWNWS/IGNOREPID can
	 * veto the placement.
	 */
	{

		if (ww->spawn_ws >= 0 && ww->spawn_ws < workspace_limit &&
		    !(ww->w.quirks &
		    (SWM_Q_IGNORESPAWNWS | SWM_Q_IGNOREPID))) {
			struct swm_workspace	*sws;

			sws = get_workspace(s, ww->spawn_ws);
			if (sws != NULL) {
				ws = sws;
				ww->w.ws = ws;
			}
		}
		ww->spawn_ws = -1;
	}

	/*
	 * Float detection for native Wayland toplevels.  Matches
	 * xwayland_should_float / spectrwm's manage_window:
	 *
	 * - Fixed size (min == max, both > 0) → float.
	 * - Parent set at map time → handled below (transient block).
	 *
	 * Firefox-wayland dialogs (Save As, Print, etc.) set fixed
	 * size hints but do NOT call xdg_toplevel.set_parent.
	 */
	{
		struct wlr_xdg_toplevel_state *st = &ww->toplevel->current;

		if (st->min_width > 0 && st->min_height > 0 &&
		    st->max_width > 0 && st->max_height > 0 &&
		    st->min_width == st->max_width &&
		    st->min_height == st->max_height)
			ww->w.quirks |= SWM_Q_FLOAT;
	}

	if (((ww->w.ewmh_flags & SWM_F_ABOVE) ||
	    (ww->w.quirks & SWM_Q_FLOAT)) &&
	    ww->toplevel->base->initialized)
		wlr_xdg_toplevel_set_tiled(ww->toplevel, 0);

	win_insert(&ww->w);

	/* Create scene tree for this surface. */
	ww->scene_tree = wlr_scene_xdg_surface_create(tile_tree,
	    ww->toplevel->base);
	if (ww->scene_tree == NULL) {
		warnx("wlr_scene_xdg_surface_create failed");
		win_remove(&ww->w);
		ww->w.ws = NULL;
		ww->w.mapped = false;
		free(ww->w.win_name);
		ww->w.win_name = NULL;
		free(ww->w.class_name);
		ww->w.class_name = NULL;
		free(ww->w.instance_name);
		ww->w.instance_name = NULL;
		return;
	}
	ww->scene_tree->node.data = ww;
	border_create(ww);
	ftl_create_handle(ww);

	/*
	 * Resolve parent/main for transient dialogs.
	 * Sets w.parent so libswm floats it (win_transient → win_notile
	 * → win_floating), matching spectrwm's WM_TRANSIENT_FOR handling.
	 */
	resolve_parent(ww);

	/*
	 * A dialog of a fullscreen main joins it above the bar; a
	 * remap after the main left fullscreen returns to tile_tree.
	 */
	if (ww->scene_tree != NULL) {
		struct wlr_scene_tree	*want;

		want = (ww->w.main != NULL && ww->w.main != &ww->w &&
		    FULLSCREEN(ww->w.main)) ? fullscreen_tree : tile_tree;
		if (ww->scene_tree->node.parent != want)
			wlr_scene_node_reparent(&ww->scene_tree->node, want);
	}

	do_stack();
	if (!session_locked()) {
		if (follow_pointer(SWM_FOCUS_TYPE_MAP))
			focus_follow(NULL);
		else if (win_focus_on_map(&ww->w))
			focus_view(ww);
	}

	/* SWM_Q_ICONIFY: minimize on map through the normal path. */
	if (ww->w.quirks & SWM_Q_ICONIFY)
		request_win_state(ww, WIN_REQ_MINIMIZE, true);

	/*
	 * A state requested before mapping (mpv --fs) was dropped by
	 * request_win_state's mapped guard; apply it now — directly,
	 * without the focus grab: win_focus_on_map just decided
	 * whether this window gets focus, and a background spawn must
	 * not steal it via the state flush.
	 */
	if (ww->toplevel->requested.fullscreen) {
		if (!FULLSCREEN(&ww->w))
			win_fullscreen_toggle(&ww->w);
	} else if (ww->toplevel->requested.maximized) {
		if (!MAXIMIZED(&ww->w))
			win_maximize_toggle(&ww->w);
	}
}

/*
 * The seat off a window about to be freed: onto the next, or, when none
 * can take it, nowhere.  It must leave either way.
 */
void
seat_off_gone(struct wl_win *ww)
{
	struct swm_win	*next;

	if (wscr.base.focus != &ww->w)
		return;
	next = get_focus_other(&ww->w);
	if (follow_pointer(SWM_FOCUS_TYPE_UNMAP)) {
		ww->w.ws->focus = next;
		focus_follow(next != NULL ? WL_WIN(next) : NULL);
		if (wscr.base.focus != &ww->w)
			return;
	}
	if (next == NULL || !focus_view(WL_WIN(next))) {
		ww->w.ws->focus = NULL;
		ww->w.ws->focus_raise = NULL;
		unfocus_current();
	}
}

/*
 * A window unmapped: its foreign-toplevel handle and any grab on it
 * gone, its scene tree destroyed with the borders in it, and the
 * cursor back to default -- the client may have set its own, and that
 * surface dies with the client, which would leave the cursor invisible.
 */
void
wl_win_unmapped(struct wl_win *ww)
{
	ww->w.mapped = false;
	ftl_destroy_handle(ww);
	if (grab_win == ww)
		end_interactive();
	if (ww->scene_tree != NULL) {
		int	i;
		for (i = 0; i < 4; i++)
			ww->border[i] = NULL;
		wlr_scene_node_destroy(&ww->scene_tree->node);
		ww->scene_tree = NULL;
	}
	cursor_shape("default");
}

/*
 * A managed window off its workspace: every reference to it dropped,
 * the iconified list without it, the seat moved on, the layout redone.
 */
void
wl_win_leave(struct wl_win *ww)
{
	seat_off_gone(ww);
	kill_refs(&ww->w);
	win_remove(&ww->w);
	ww->w.ws = NULL;
	do_stack();
}

static void
xdg_toplevel_unmap(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, unmap);
	wl_win_unmapped(ww);
	wl_win_leave(ww);
}

static void
xdg_toplevel_commit(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, commit);

	if (ww->toplevel->base->initial_commit) {
		/*
		 * First commit.  Send initial configure so the client
		 * can ack and map.  Size 0,0 tells the client to pick
		 * its preferred dimensions.
		 *
		 * Guard on initialized: in wlroots 0.20, set_size
		 * tail-calls schedule_configure which asserts
		 * surface->initialized.
		 */
		if (ww->toplevel->base->initialized) {
			wlr_xdg_toplevel_set_size(ww->toplevel, 0, 0);

			/*
			 * If a decoration was created before the surface
			 * became initialized, its initial mode was deferred.
			 * Set it now so the client uses server-side borders.
			 */
			if (xdg_deco_mgr != NULL) {
				struct wlr_xdg_toplevel_decoration_v1 *d;

				wl_list_for_each(d,
				    &xdg_deco_mgr->decorations, link) {
					if (d->toplevel == ww->toplevel) {
						wlr_xdg_toplevel_decoration_v1_set_mode(
						    d,
						    WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
						break;
					}
				}
			}
		}
		return;
	}
}

/*
 * A window's surface is going: the grab it held ends, its handle and
 * its place on the workspace go, the seat moves off it, its scene tree
 * is destroyed.  The listeners are the caller's to remove; then
 * wl_win_free.
 */
void
wl_win_gone(struct wl_win *ww)
{
	if (grab_win == ww)
		end_interactive();

	ftl_destroy_handle(ww);

	/* Destroyed with no unmap first: a shutdown, a client's crash. */
	if (ww->w.ws != NULL) {
		seat_off_gone(ww);
		kill_refs(&ww->w);
		win_remove(&ww->w);
	}

	/* The scene tree, the borders its children. */
	if (ww->scene_tree != NULL) {
		int	i;

		for (i = 0; i < 4; i++)
			ww->border[i] = NULL;
		wlr_scene_node_destroy(&ww->scene_tree->node);
		ww->scene_tree = NULL;
	}
}

void
wl_win_free(struct wl_win *ww)
{
	kill_refs(&ww->w);

	free(ww->w.win_name);
	free(ww->w.class_name);
	free(ww->w.instance_name);
	free(ww);
}

static void
xdg_toplevel_destroy(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, destroy);
	wl_win_gone(ww);

	wl_list_remove(&ww->map.link);
	wl_list_remove(&ww->unmap.link);
	wl_list_remove(&ww->commit.link);
	wl_list_remove(&ww->destroy.link);
	wl_list_remove(&ww->request_fullscreen.link);
	wl_list_remove(&ww->request_maximize.link);
	wl_list_remove(&ww->request_move.link);
	wl_list_remove(&ww->request_resize.link);
	wl_list_remove(&ww->set_title.link);
	wl_list_remove(&ww->set_class.link);
	wl_list_remove(&ww->set_parent.link);

	wl_win_free(ww);
}

static void
xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, request_fullscreen);

	/* Honor the client's request (spectrwm: _NET_WM_STATE). */
	request_win_state(ww, WIN_REQ_FULLSCREEN,
	    ww->toplevel->requested.fullscreen);
}

static void
xdg_toplevel_request_maximize(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, request_maximize);

	/* Honor the client's request (spectrwm: _NET_WM_STATE). */
	request_win_state(ww, WIN_REQ_MAXIMIZE,
	    ww->toplevel->requested.maximized);
}

static void
xdg_toplevel_request_move(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, request_move);

	if (!ww->w.mapped || dom0_owns_input())
		return;

	focus_view(ww);
	begin_interactive_move();
}

static void
xdg_toplevel_request_resize(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, request_resize);

	if (!ww->w.mapped || dom0_owns_input())
		return;

	focus_view(ww);
	begin_interactive_resize(false);
}

/*
 * XDG title changed: update the swm_win and foreign-toplevel handle.
 */
static void
xdg_toplevel_set_title(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, set_title);

	xdg_title_take(ww);

	ftl_update_title(ww);
	bar_update();
}

/*
 * XDG app_id changed: update the swm_win and foreign-toplevel handle.
 */
static void
xdg_toplevel_set_app_id(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, set_class);

	xdg_app_id_take(ww);

	ftl_update_app_id(ww);
	bar_update();
}

/*
 * An XDG toplevel's parent, the managed window its toplevel's parent
 * is, and its main, the top of that chain.
 */
static void
resolve_parent(struct wl_win *ww)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	ww->w.parent = NULL;
	if (ww->toplevel->parent != NULL)
		TAILQ_FOREACH(w, &s->managed, manage_entry)
			if (WL_WIN(w)->toplevel == ww->toplevel->parent) {
				ww->w.parent = w;
				break;
			}
	ww->w.main = find_main_window(&ww->w);
}

/*
 * XDG set_parent: a toplevel declared (or changed) its parent.
 * This can arrive after the surface is already mapped — Firefox's
 * "Save As" dialog sets its parent after the initial commit.
 *
 * Update w.parent so libswm treats the window as transient (floated).
 * Matches spectrwm's handling of WM_TRANSIENT_FOR property changes
 * (PropertyNotify → get_wm_transient_for).
 */
static void
xdg_toplevel_set_parent(struct wl_listener *listener, void *data)
{
	struct wl_win	*ww;

	(void)data;
	ww = wl_container_of(listener, ww, set_parent);

	resolve_parent(ww);

	if (ww->w.mapped) {
		/*
		 * Transitioning tiled→floating: restore g from g_float
		 * so update_floater uses the client's preferred size,
		 * not the tiled geometry.  g_float was seeded at map time
		 * from the surface extent.
		 */
		if (ww->w.parent != NULL) {
			ww->w.g = ww->w.g_float;
			ww->w.g_float_xy_valid = false;
		}
		do_stack();
	}
}

static void
new_toplevel_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel	*toplevel = data;
	struct wl_win		*ww;

	(void)listener;

	ww = calloc(1, sizeof(*ww));
	if (ww == NULL)
		err(1, "calloc wl_win");
	ww->w.s = &wscr.base;
	ww->spawn_ws = -1;

	ww->toplevel = toplevel;
	ww->using_csd = true;	/* assume CSD until xdg-decoration says SSD */
	toplevel->base->data = ww;	/* decoration handler needs ww pre-map */
	ww->w.handle = ++next_handle;

	/* Wire up surface/toplevel listeners. */
	ww->map.notify = xdg_toplevel_map;
	wl_signal_add(&toplevel->base->surface->events.map, &ww->map);

	ww->unmap.notify = xdg_toplevel_unmap;
	wl_signal_add(&toplevel->base->surface->events.unmap, &ww->unmap);

	ww->commit.notify = xdg_toplevel_commit;
	wl_signal_add(&toplevel->base->surface->events.commit, &ww->commit);

	ww->destroy.notify = xdg_toplevel_destroy;
	wl_signal_add(&toplevel->events.destroy, &ww->destroy);

	ww->request_fullscreen.notify = xdg_toplevel_request_fullscreen;
	wl_signal_add(&toplevel->events.request_fullscreen,
	    &ww->request_fullscreen);

	ww->request_maximize.notify = xdg_toplevel_request_maximize;
	wl_signal_add(&toplevel->events.request_maximize,
	    &ww->request_maximize);

	ww->request_move.notify = xdg_toplevel_request_move;
	wl_signal_add(&toplevel->events.request_move,
	    &ww->request_move);

	ww->request_resize.notify = xdg_toplevel_request_resize;
	wl_signal_add(&toplevel->events.request_resize,
	    &ww->request_resize);

	ww->set_title.notify = xdg_toplevel_set_title;
	wl_signal_add(&toplevel->events.set_title, &ww->set_title);

	ww->set_class.notify = xdg_toplevel_set_app_id;
	wl_signal_add(&toplevel->events.set_app_id, &ww->set_class);

	ww->set_parent.notify = xdg_toplevel_set_parent;
	wl_signal_add(&toplevel->events.set_parent, &ww->set_parent);
}

/*
 * Per-popup state for deferred unconstrain.
 *
 * wlr_xdg_popup_unconstrain_from_box() calls schedule_configure()
 * which asserts surface->initialized.  The new_popup event fires
 * before the popup's initial commit, so we must defer until the
 * first commit makes the surface initialized.
 */
struct popup_state {
	struct wlr_xdg_popup	*popup;
	struct wlr_scene_tree	*scene_tree;
	struct wl_listener	 commit;
	struct wl_listener	 destroy;
};

static void	popup_unconstrain(struct wlr_xdg_popup *);

static void
popup_commit_handler(struct wl_listener *listener, void *data)
{
	struct popup_state	*ps;

	(void)data;
	ps = wl_container_of(listener, ps, commit);

	if (!ps->popup->base->initialized)
		return;

	popup_unconstrain(ps->popup);
	recheck_pointer_focus();

	/* Only needed on the first initialized commit. */
	wl_list_remove(&ps->commit.link);
	wl_list_remove(&ps->destroy.link);
	free(ps);
}

static void
popup_destroy_handler(struct wl_listener *listener, void *data)
{
	struct popup_state	*ps;

	(void)data;
	ps = wl_container_of(listener, ps, destroy);
	wl_list_remove(&ps->commit.link);
	wl_list_remove(&ps->destroy.link);
	free(ps);
}

/*
 * Extract the scene tree from an xdg_surface.  For toplevels,
 * xdg_surface->data is our wl_win*; for popups, it is the
 * wlr_scene_tree* directly.  Returns NULL if unavailable.
 */
static struct wlr_scene_tree *
xdg_surface_scene_tree(struct wlr_xdg_surface *xdg)
{
	if (xdg->data == NULL)
		return (NULL);
	if (xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
		struct wl_win	*ww = xdg->data;

		return (ww->scene_tree);
	}
	return (xdg->data);
}

/*
 * Unconstrain a popup to the output boundaries.
 * Computes the output box in toplevel-local coordinates.
 */
static void
popup_unconstrain(struct wlr_xdg_popup *popup)
{
	struct wlr_xdg_surface	*top;
	struct wlr_scene_node	*node;
	struct wlr_box		 box;
	int			 lx, ly, ow, oh;

	/* Walk up to the toplevel. */
	top = popup->base;
	while (top->role == WLR_XDG_SURFACE_ROLE_POPUP &&
	    top->popup != NULL && top->popup->parent != NULL) {
		struct wlr_xdg_surface *p;

		p = wlr_xdg_surface_try_from_wlr_surface(top->popup->parent);
		if (p == NULL)
			break;
		top = p;
	}

	/* Get the toplevel's scene position. */
	{
		struct wlr_scene_tree	*tree;

		tree = xdg_surface_scene_tree(top);
		node = (tree != NULL) ? &tree->node : NULL;
	}

	if (node != NULL) {
		wlr_scene_node_coords(node, &lx, &ly);
	} else {
		lx = 0;
		ly = 0;
	}

	if (wscr.base.r_focus != NULL) {
		struct wl_region *wr;

		wr = WL_REGION(wscr.base.r_focus);
		wlr_output_effective_resolution(wr->output, &ow, &oh);
	} else {
		ow = 1920;
		oh = 1080;
	}

	box.x = -lx;
	box.y = -ly;
	box.width = ow;
	box.height = oh;
	wlr_xdg_popup_unconstrain_from_box(popup, &box);
}

/*
 * XDG popup handler: dropdown menus, context menus, tooltips, etc.
 *
 * Create a scene tree parented to the popup's logical parent so the
 * scene graph positions it correctly.  Unconstrain is deferred to the
 * popup's first commit because schedule_configure() asserts
 * surface->initialized.
 */
static void
new_popup_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_popup	*popup = data;
	struct wlr_xdg_surface	*parent_xdg;
	struct wlr_scene_tree	*parent_tree, *popup_tree;
	struct popup_state	*ps;

	(void)listener;

	parent_xdg = wlr_xdg_surface_try_from_wlr_surface(popup->parent);
	if (parent_xdg == NULL || parent_xdg->data == NULL)
		return;

	parent_tree = xdg_surface_scene_tree(parent_xdg);
	if (parent_tree == NULL)
		return;

	popup_tree = wlr_scene_xdg_surface_create(parent_tree, popup->base);
	if (popup_tree == NULL)
		return;

	/* Store so child popups can find this tree. */
	popup->base->data = popup_tree;

	/* Defer unconstrain until the surface is initialized. */
	ps = calloc(1, sizeof(*ps));
	if (ps == NULL) {
		warn("popup: calloc");
		return;
	}
	ps->popup = popup;
	ps->scene_tree = popup_tree;
	ps->commit.notify = popup_commit_handler;
	wl_signal_add(&popup->base->surface->events.commit, &ps->commit);
	ps->destroy.notify = popup_destroy_handler;
	wl_signal_add(&popup->events.destroy, &ps->destroy);
}

/*
 * xdg-activation-v1: a client asked to be raised/focused (e.g. via
 * startup-notification handoff).  There is no ICCCM urgency hint for
 * native Wayland toplevels, so treat this as the EWMH equivalent:
 * _NET_WM_STATE_DEMANDS_ATTENTION.  Ignore requests for the already
 * focused window.
 */

/*
 * Mint an xdg-activation token carrying a target workspace and write
 * its exportable name into buf.  The spawned child exports it as
 * XDG_ACTIVATION_TOKEN; when the client activates with it, the
 * request_activate handler places the window — the Wayland-native
 * replacement for spectrwm's _SWM_WS/libswmhack property round trip.
 * No process identity involved: the token string is the only link.
 */
int
spawn_ws_token(int ws_idx, char *buf, size_t len)
{
	struct wlr_xdg_activation_token_v1	*token;
	const char				*name;

	if (xdg_activation == NULL || ws_idx < 0)
		return (-1);

	token = wlr_xdg_activation_token_v1_create(xdg_activation);
	if (token == NULL)
		return (-1);

	token->data = (void *)(intptr_t)(ws_idx + 1);
	name = wlr_xdg_activation_token_v1_get_name(token);
	if (name == NULL || strlen(name) >= len) {
		wlr_xdg_activation_token_v1_destroy(token);
		return (-1);
	}

	snprintf(buf, len, "%s", name);
	return (0);
}

static void
xdg_activation_request_activate_handler(struct wl_listener *listener,
    void *data)
{
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww = NULL;
	int			 spawn_ws = -1;

	(void)listener;

	/* Token minted at spawn time carries the target workspace. */
	if (ev->token != NULL && ev->token->data != NULL)
		spawn_ws = (int)(intptr_t)ev->token->data - 1;

	/*
	 * Startup activations arrive BEFORE map, when the window is
	 * not yet in the managed list.  XDG toplevels are reachable
	 * through the surface's xdg data; everything else (XWayland,
	 * bus) is only findable once managed.
	 */
	{
		struct wlr_xdg_surface	*xs;

		xs = wlr_xdg_surface_try_from_wlr_surface(ev->surface);
		/* Popups store a scene tree in data — toplevels only. */
		if (xs != NULL && xs->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL)
			ww = xs->data;
	}
	if (ww == NULL) {
		TAILQ_FOREACH(w, &s->managed, manage_entry) {
			if (wl_win_surface(WL_WIN(w)) == ev->surface) {
				ww = WL_WIN(w);
				break;
			}
		}
	}
	if (ww == NULL)
		return;

	/*
	 * Stash the target unconditionally: quirks are matched at map
	 * time (win_apply_quirks), so IGNORESPAWNWS/IGNOREPID are
	 * checked when the hint is consumed, not here where the
	 * window's quirks are not yet known.
	 */
	if (spawn_ws >= 0 && spawn_ws < workspace_limit) {
		if (!ww->w.mapped) {
			/* Placed when the toplevel maps. */
			ww->spawn_ws = spawn_ws;
			return;
		}
		/*
		 * Already mapped: activation raced the map.  Leave it
		 * where it is — moving a visible window under the user
		 * is worse than a missed placement.
		 */
	}

	if (s->focus == &ww->w || !ww->w.mapped)
		return;

	/*
	 * SWM_Q_OBEYAPPFOCUSREQ: actually focus when the application
	 * asks.  Everyone else just gets the urgency mark (unless
	 * SWM_Q_IGNOREURGENT suppresses even that) — spectrwm's
	 * _NET_ACTIVE_WINDOW policy.
	 */
	if (ww->w.quirks & SWM_Q_OBEYAPPFOCUSREQ) {
		if (HIDDEN(&ww->w))
			uniconify_win(&ww->w);
		if (!session_locked())
			focus_view(ww);
		return;
	}

	if (ww->w.quirks & SWM_Q_IGNOREURGENT)
		return;

	ww->w.ewmh_flags |= SWM_F_DEMANDS_ATTENTION;
	bar_update();
}

/* --- XDG decoration negotiation ------------------------------------------ */

/*
 * Per-toplevel decoration tracking.  Freed on decoration destroy.
 */
struct xdg_decoration {
	struct wlr_xdg_toplevel_decoration_v1	*wlr_decoration;
	struct wl_listener			 request_mode;
	struct wl_listener			 destroy;
};

/*
 * Client requested a decoration mode change.  Always reassert server-side
 * so the compositor draws borders and the client does not draw its own
 * title bar.
 */
static void
xdg_decoration_request_mode_handler(struct wl_listener *listener, void *data)
{
	struct xdg_decoration	*d;

	(void)data;
	d = wl_container_of(listener, d, request_mode);
	if (d->wlr_decoration->toplevel->base->initialized) {
		struct wl_win	*ww;

		wlr_xdg_toplevel_decoration_v1_set_mode(d->wlr_decoration,
		    WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);

		/* Compositor asserted SSD — clear CSD flag. */
		ww = d->wlr_decoration->toplevel->base->data;
		if (ww != NULL)
			ww->using_csd = false;
	}
}

static void
xdg_decoration_destroy_handler(struct wl_listener *listener, void *data)
{
	struct xdg_decoration	*d;

	(void)data;
	d = wl_container_of(listener, d, destroy);
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

/*
 * A new XDG toplevel decoration was created.  Tell the client to use
 * server-side decorations and listen for subsequent mode-change requests.
 */
static void
xdg_new_toplevel_decoration_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel_decoration_v1	*wlr_deco = data;
	struct xdg_decoration			*d;

	(void)listener;

	d = calloc(1, sizeof(*d));
	if (d == NULL)
		err(1, "calloc xdg_decoration");

	d->wlr_decoration = wlr_deco;

	d->request_mode.notify = xdg_decoration_request_mode_handler;
	wl_signal_add(&wlr_deco->events.request_mode, &d->request_mode);

	d->destroy.notify = xdg_decoration_destroy_handler;
	wl_signal_add(&wlr_deco->events.destroy, &d->destroy);

	/* Only set mode if surface is initialized; otherwise defer
	 * until the commit handler configures the surface. */
	if (wlr_deco->toplevel->base->initialized)
		wlr_xdg_toplevel_decoration_v1_set_mode(wlr_deco,
		    WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

/* --- Screen / region setup ----------------------------------------------- */

/* libswm's list of the screens: the one, wscr. */
static struct swm_screen	*screen_list[1];

static void
setup_screen(void)
{
	struct swm_screen		*s = &wscr.base;
	struct wl_region		*wr;

	s->idx = 0;

	TAILQ_INIT(&s->rl);
	TAILQ_INIT(&s->orl);
	RB_INIT(&s->workspaces);
	TAILQ_INIT(&s->priority);
	TAILQ_INIT(&s->fl);
	TAILQ_INIT(&s->iconified);
	TAILQ_INIT(&s->managed);
	session_cfg_init(s);

	/*
	 * The screen's root region.  libswm asks about it by name —
	 * win_free() is "on the root workspace", and rg_root() and
	 * ws_root() likewise — so it has to exist and has to be
	 * something other than the region with the focus.  swm-x11
	 * keeps one over the whole X screen; this one covers the
	 * output layout, which update_output_config() keeps current as
	 * monitors come and go.  It is not in s->rl: it is no monitor,
	 * and get_region() numbers only monitors.
	 */
	if ((wr = calloc(1, sizeof(*wr))) == NULL)
		err(1, "calloc root region");
	s->r = &wr->base;
	s->r->s = s;
	s->r->ws = get_workspace(s, -1);
	s->r->ws->r = s->r;
	s->r->ws->cur_layout = &layouts[SWM_FLOATING_STACK];
	s->r->g_usable = s->r->g;

	s->r_focus = NULL;
	s->focus = NULL;
	s->managed_count = 0;

	wl_list_init(&outputs);
	next_ws_idx = 0;

	screen_list[0] = s;
	ctx->screens = screen_list;
	ctx->num_screens = 1;

	setup_colors(s);
}

/* --- Config file --------------------------------------------------------- */

static const char	*conf_file;
/* swm-wl -j: the job record's path, opened before the privileges drop. */
static const char	*job_record;
#ifdef SWM_DOM0
/* Set when swm-wl is the dom0 appliance PID 1: then the privsep monitor IS
 * PID 1, so the compositor child's parent being PID 1 is the healthy state,
 * not a dead launcher.  Guards the getppid()==1 "launcher gone" exit below,
 * and every fork of a program on the dom0 (wl.h). */
int			swm_is_pid1;
#endif

/*
 * Reset every config global to its compiled-in default.
 * Mirrors spectrwm load_defaults() exactly, with Wayland spawn programs.
 * Called from main() at startup and action_reload() on mod-q.
 * Config file loads on top and overrides whatever it wants.
 */
static void
setup_spawn_wayland(void)
{
	setconfspawn(SWM_ASOP_BASIC, "term", "foot", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "spawn_term", "foot", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "menu",
	    "wmenu-run -f $bar_font"
	    " -N $bar_color -n $bar_font_color"
	    " -S $bar_color_selected -s $bar_font_color_selected", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "lock", "swaylock", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "search",
	    "wmenu -f $bar_font"
	    " -N $bar_color -n $bar_font_color"
	    " -S $bar_color_selected -s $bar_font_color_selected", 0, NULL);
	setconfspawn(SWM_ASOP_BASIC, "name_workspace",
	    "wmenu -p Workspace -f $bar_font"
	    " -N $bar_color -n $bar_font_color"
	    " -S $bar_color_selected -s $bar_font_color_selected", 0, NULL);
	/*
	 * The screenshots, run in the world: into ~/screenshots, made if
	 * missing, each named by its time to the nanosecond so none
	 * overwrites another; the window's place as $1.
	 */
	setconfspawn(SWM_ASOP_BASIC, "screenshot_all", "sh -c 'mkdir -p "
	    "\"$HOME/screenshots\" && grim \"$HOME/screenshots/$(date "
	    "+%Y%m%d-%H%M%S.%N).png\"'", 0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "screenshot_all", "optional", 0,
	    NULL);
	setconfspawn(SWM_ASOP_BASIC, "screenshot_wind", "sh -c 'mkdir -p "
	    "\"$HOME/screenshots\" && grim -g \"$1\" \"$HOME/screenshots/"
	    "$(date +%Y%m%d-%H%M%S.%N)-window.png\"' sh $window_geometry", 0,
	    NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "screenshot_wind", "optional", 0,
	    NULL);
	setconfspawn(SWM_ASOP_BASIC, "initscr", "initscreen.sh", 0, NULL);
	setconfspawnflags(SWM_ASOP_BASIC, "initscr", "optional", 0, NULL);
}

/*
 * The one config file this session reads: the -f override, or
 * whatever scan_config finds (it prefers ~/.scrotwmos.conf and falls
 * back to /etc/scrotwmos.conf).  NULL when there is none.  Caller
 * frees.
 *
 * Do NOT chain a spectrwm config on top: its X11 program[] entries
 * (xterm, dmenu, xautolock) would clobber the Wayland defaults (foot,
 * wmenu) set in main().  One file, one set of overrides on top of the
 * compiled-in defaults.
 */
static char *
config_path(void)
{
	char	*cfile;

	if (conf_file == NULL)
		return (scan_config());
	cfile = strdup(conf_file);
	if (cfile == NULL)
		err(1, "config_path: strdup");
	return (cfile);
}

/*
 * Parse the config.  primary is the file config_path() named, already
 * open — a reload opens it before it tears anything down — or NULL to
 * open it here, which is what a first load does.
 */
static int
load_config(FILE *primary)
{
	char		*cfile;

	int	rv = 0;

#ifdef SWM_DOM0
	/*
	 * The dom0's own defaults, over libswm's and under the config's, so
	 * a config can still rebind them: MOD+F1..F12 open the panels, and
	 * MOD+Shift+F1..F12 send nowhere (workspaces 11..22 are on the
	 * number row, libswm).  Compiled in, not in each dom0.conf: no
	 * appliance ships without its panels.
	 */
	{
		static const uint32_t	 fk[12] = { SWM_XK_F1, SWM_XK_F2,
		    SWM_XK_F3, SWM_XK_F4, SWM_XK_F5, SWM_XK_F6, SWM_XK_F7,
		    SWM_XK_F8, SWM_XK_F9, SWM_XK_F10, SWM_XK_F11,
		    SWM_XK_F12 };
		int			 i;

		for (i = 0; i < 12; i++) {
			setbinding(mod_key, KEYBIND, fk[i], 0, FN_PANEL_N,
			    i + 1, NULL);
			setbinding(mod_key | SWM_MOD_SHIFT, KEYBIND, fk[i], 0,
			    FN_INVALID, 0, NULL);
		}
	}
#endif

	/*
	 * A configuration is the base file and its overlay together: a
	 * line the overlay got wrong is a line this configuration got
	 * wrong, so either failing fails the whole.
	 */
	cfile = config_path();
	if (cfile != NULL) {
		warnx("loading config: %s", cfile);
		if (primary != NULL)
			rv = conf_load_fp(primary, cfile);
		else if (conf_load(cfile) != 0) {
			/*
			 * Not only the parse: conf_load answers 1 for a
			 * file it could not open, and the only paths
			 * that reach here are one the operator named
			 * and one the scan found.  Either way the file
			 * is meant to be there, and it is not.  A
			 * configuration that is simply absent never
			 * gets this far -- config_path returns NULL for
			 * it and defaults are right.
			 */
			rv = -1;
		}
		free(cfile);
	} else if (primary != NULL)
		(void)fclose(primary);

	/*
	 * Load Wayland-specific overlay config if it exists.
	 * ~/.scrotwmos-wayland.conf overrides the base config for
	 * Wayland-only settings (scale, DPI env vars via autorun,
	 * font adjustments, etc.) without affecting X11.
	 *
	 * Only when the config was found on the default path.  -f names
	 * exactly one file to use: an overlay behind it would change a
	 * test's headless output, and load the same file twice when -f
	 * names the overlay itself.
	 */
	{
		struct stat	 sb;
		char		*home, *wlconf;

		home = getenv("HOME");
		if (conf_file == NULL && home != NULL) {
			if (asprintf(&wlconf, "%s/.scrotwmos-wayland.conf",
			    home) == -1)
				err(1, "load_config: asprintf");
			if (stat(wlconf, &sb) == 0) {
				warnx("loading wayland config: %s", wlconf);
				if (conf_load(wlconf) != 0)
					rv = -1;
			}
			free(wlconf);
		}
	}

	return (rv);
}


/*
 * Why the backend could not start, in the user's terms.
 *
 * wlroots says "Failed to start a DRM session" for three different
 * things -- not on a virtual console, no seat manager, or a seat
 * manager that refused this login -- and none of them is something
 * the compositor may fix for you: it sets no environment and joins no
 * groups.  What it can do is look at the same facts libseat looked
 * at and say which one it was, and what you type next.
 */
static void
explain_backend_failure(void)
{
	struct group	*gr;
	const char	*tty, *sock;
	struct stat	 sb;

	if (getenv("WLR_BACKENDS") != NULL)
		return;
	if (getenv("DISPLAY") != NULL || getenv("WAYLAND_DISPLAY") != NULL) {
		warnx("  running nested inside another display server; "
		    "start from a virtual console for the real thing");
		return;
	}

	tty = ttyname(STDIN_FILENO);
	if (tty == NULL || strncmp(tty, "/dev/tty", 8) != 0 ||
	    !isdigit((unsigned char)tty[8])) {
		warnx("  not on a virtual console (stdin is %s): a DRM "
		    "session needs one; switch to a VT and start there",
		    tty != NULL ? tty : "not a tty");
		return;
	}

	sock = getenv("SEATD_SOCK");
	if (sock == NULL || *sock == '\0')
		sock = "/run/seatd.sock";
	if (stat(sock, &sb) == 0) {
		if (access(sock, R_OK | W_OK) == 0)
			return;
		gr = getgrgid(sb.st_gid);
		warnx("  the seat manager at %s is running but this login "
		    "may not use it: add yourself to the group '%s' and log "
		    "in again (a group added to a running login does not "
		    "count)", sock,
		    gr != NULL ? gr->gr_name : "that owns the socket");
		return;
	}

	warnx("  no seat manager: nothing can hand an unprivileged "
	    "compositor the display and input devices.  Start a seat "
	    "manager (seatd) and join its group, or log in through logind");
}

/*
 * A startup that fails after the DRM backend took the console leaves
 * the VT in graphics mode, and every message printed on the way out
 * lands on a screen that never came back to text -- the error the user
 * needs is the one they cannot read.
 *
 * The VT belongs to the session, not the backend: it is
 * libseat_session_finish(), reached only through wlr_session_destroy(),
 * that hands the console back to text.  Destroying the backend drops
 * DRM master and nothing more, which is the mistake this used to make.
 * So restore the session.  The listeners come off first because
 * destroying the session cascades into the backend's own finish, which
 * asserts on an attached new_input or new_output listener -- the same
 * assertion, reached the other way.
 *
 * backend_listeners_live gates the removal so an early failure, before
 * the listeners go on, does not remove a link that was never added.
 * session is NULL for a nested or headless backend, which has no VT to
 * give back, so this is a no-op there.  startup_incomplete clears once
 * the run loop is entered, so a clean run's own teardown stays the only
 * thing that destroys the session.
 */
static int	startup_incomplete;
static int	backend_listeners_live;

/*
 * Give the console back.  Idempotent: session is cleared, so an
 * explicit restore before a message and the atexit backstop do not
 * both destroy it.
 */
static void
restore_console(void)
{
	if (session == NULL)
		return;
	if (backend_listeners_live) {
		wl_list_remove(&new_output_listener.link);
		wl_list_remove(&new_input_listener.link);
		backend_listeners_live = 0;
	}
	wlr_session_destroy(session);
	session = NULL;
	backend = NULL;	/* the cascade above destroyed it */
}

static const char	*diag_log_path(char *buf, size_t len);

/*
 * A startup that failed after the console went graphical wrote its
 * reason to the log, not the screen: capture_diagnostics() had already
 * sent stderr there, and the operator is left at a restored but silent
 * console.  Put the reason back in front of them.  /dev/tty is the
 * controlling terminal, text again once restore_console() has run, and
 * it is reached whether stderr was the console or a pipe to tee(1), so
 * this works under start-swm.sh too.  Best-effort: any step that cannot
 * be done is simply skipped.
 */
static void
report_startup_failure_to_tty(void)
{
	char		 buf[PATH_MAX], tail[8192];
	const char	*logpath;
	off_t		 end;
	ssize_t		 n;
	int		 tty, lf;

	tty = open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (tty < 0)
		return;
	logpath = diag_log_path(buf, sizeof(buf));
	if (logpath == NULL) {
		(void)dprintf(tty, "\nswm-wl: startup failed before the run "
		    "loop.\n");
		(void)close(tty);
		return;
	}
	(void)dprintf(tty, "\nswm-wl: startup failed before the run loop; the "
	    "reason is in %s:\n\n", logpath);
	lf = open(logpath, O_RDONLY | O_CLOEXEC);
	if (lf >= 0) {
		end = lseek(lf, 0, SEEK_END);
		if (end > (off_t)sizeof(tail))
			(void)lseek(lf, end - (off_t)sizeof(tail), SEEK_SET);
		else
			(void)lseek(lf, 0, SEEK_SET);
		while ((n = read(lf, tail, sizeof(tail))) > 0)
			(void)write(tty, tail, (size_t)n);
		(void)close(lf);
	}
	(void)close(tty);
}

/*
 * net_dns, early, for the monitor (privsep.h, net_dns_conf): the net
 * VM's clients' resolver, and the dom0's beside dom0_net = dhcp, once in
 * the config.
 */
static void
net_dns_early(void)
{
	struct stat	st;
	char		v[INET_ADDRSTRLEN];
	int		found;

	found = conf_early(conf_file, "net_dns", v, sizeof(v), &st);
	switch (net_dns_conf(found, v, &st, 1, &st, &privsep_dns)) {
	case -1:
		privsep_dns = 0;
		privsep_dns_bad = 1;
		break;
	default:
		break;
	}
}

/*
 * net_ntp, early, for the monitor (privsep.h, net_ntp_conf), as net_dns:
 * the net VM's time servers, once in the config.
 */
static void
net_ntp_early(void)
{
	struct stat	st;
	char		v[NET_DHCP_NTP_MAX * INET_ADDRSTRLEN];
	int		found;

	found = conf_early(conf_file, "net_ntp", v, sizeof(v), &st);
	if (net_ntp_conf(found, v, &st, 1, &st,
	    privsep_ntp.a, &privsep_ntp.n) == -1) {
		privsep_ntp.n = 0;
		privsep_ntp.bad = 1;
	}
}

void
config_fatal(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	vwarnx(fmt, ap);
	va_end(ap);
	exit(PRIVSEP_EXIT_CONFIG);	/* the console: restore_console_atexit */
}

static void
restore_console_atexit(void)
{
	if (!startup_incomplete)
		return;
	startup_incomplete = 0;		/* registered twice in the dom0 */
	restore_console();
	report_startup_failure_to_tty();
}

/*
 * Where runtime diagnostics go once the console is graphical: SWM_LOG,
 * or a file in the runtime dir.  Returns buf, or NULL if the path did
 * not fit.
 */
static const char *
diag_log_path(char *buf, size_t len)
{
	const char	*env, *rd;
	int		 n;

	env = getenv("SWM_LOG");
	if (env != NULL && *env != '\0')
		return (env);
	rd = getenv("XDG_RUNTIME_DIR");
	if (rd == NULL || *rd == '\0')
		return (NULL);
	n = snprintf(buf, len, "%s/swm-wl.log", rd);
	if (n < 0 || (size_t)n >= len)
		return (NULL);
	return (buf);
}

/*
 * The one check that does not need a backend and is certain: the
 * runtime dir, which libwayland's socket requires and nothing sets on
 * a box without logind.  It fails here, in text mode, before
 * wlr_backend_autocreate touches the console, and says what to type.
 * It sets nothing -- the environment is the user's.
 *
 * The seat and the VT are not checked here.  Whether a DRM session can
 * run is libseat's answer, not a guess from an fd or a socket's mode,
 * and a guess that errx'd turned a diagnostic into a refusal of
 * working setups.  autocreate asks the real question; if it says no,
 * explain_backend_failure() reads the reasons afterwards -- on the
 * console, which wlroots has by then put back to text.
 *
 * A console session is announced, not redirected: once graphical, the
 * compositor's and its apps' diagnostics cannot be shown on the
 * screen, so they will go to a file -- named here while the console is
 * still text.  The redirect itself waits until the backend has
 * actually started, so a failure before that still prints where it can
 * be read.
 */
static void
preflight(void)
{
	const char	*rd, *logpath;
	struct stat	 sb;
	char		 buf[PATH_MAX];

	rd = getenv("XDG_RUNTIME_DIR");
	if (rd == NULL || *rd == '\0')
		errx(1, "XDG_RUNTIME_DIR is unset.  Nothing sets it on a "
		    "box without logind; from your shell:\n"
		    "  export XDG_RUNTIME_DIR=/tmp/run-%u\n"
		    "  mkdir -p -m 0700 \"$XDG_RUNTIME_DIR\"\n"
		    "(pam_rundir does this at login, if you would rather)",
		    (unsigned)getuid());
	if (stat(rd, &sb) != 0 || !S_ISDIR(sb.st_mode))
		errx(1, "XDG_RUNTIME_DIR=%s is not a directory that exists; "
		    "mkdir -p -m 0700 it, as yourself", rd);
	if (access(rd, W_OK) != 0)
		errx(1, "XDG_RUNTIME_DIR=%s is not writable by uid %u; it "
		    "must be a directory you own", rd, (unsigned)getuid());

	/*
	 * Nested or headless keeps its stderr on a terminal the user can
	 * read; only a real console session hides it.  Tell that user,
	 * once, where it will go.
	 */
#ifdef SWM_DOM0
	if (swm_is_pid1)	/* dom0: diagnostics stay on serial, not a file */
		return;
#endif
	if (getenv("WLR_BACKENDS") != NULL || getenv("DISPLAY") != NULL ||
	    getenv("WAYLAND_DISPLAY") != NULL || !isatty(STDERR_FILENO))
		return;
	logpath = diag_log_path(buf, sizeof(buf));
	if (logpath != NULL)
		warnx("on a console: once graphical, diagnostics go to %s "
		    "(set SWM_LOG to change)", logpath);
}

/*
 * Send this process's and its children's diagnostics to the log, now
 * that the console is graphical and can no longer show them.  Only
 * when a real session took the console (session != NULL) and the
 * operator did not redirect stderr themselves.  Children inherit the
 * fds, so their output lands there too.
 */
static void
capture_diagnostics(void)
{
	const char	*logpath;
	int		 fd;
	char		 buf[PATH_MAX];

#ifdef SWM_DOM0
	/*
	 * The dom0 appliance's stderr is the serial console (console=ttyS0),
	 * NOT the graphical VT -- the compositor renders to DRM and never
	 * touches the serial line.  Serial IS the appliance's captured
	 * diagnostic channel, so keep everything on it; redirecting to
	 * an ephemeral /run tmpfs would lose the log at reboot.
	 */
	if (swm_is_pid1)
		return;
#endif
	if (session == NULL || !isatty(STDERR_FILENO))
		return;
	logpath = diag_log_path(buf, sizeof(buf));
	if (logpath == NULL)
		return;
	fd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		warn("diagnostics stay on this console: %s", logpath);
		return;
	}
	(void)dup2(fd, STDOUT_FILENO);
	(void)dup2(fd, STDERR_FILENO);
	if (fd > STDERR_FILENO)
		(void)close(fd);
}

#ifdef SWM_DOM0
/*
 * dom0 appliance PID 1 (initramfs-as-OS): swm-wl is /init.  Before privsep
 * forks, do the bringup a launcher used to do -- mount the pseudo-filesystems
 * the compositor and its seat need, make the runtime dirs owned by the
 * compositor user, and set the runtime environment.  privsep_init() then
 * reads SUDO_UID/SUDO_GID and drops the compositor CHILD to _swm, while the
 * MONITOR parent stays root as PID 1 (it already reaps orphans via waitpid(-1)
 * and powers the box off).  The mounts happen HERE, before the fork, so both
 * halves see them.
 *
 * This is the one place swm-wl sets environment.  As PID 1 there is no user
 * whose env it could clobber -- it IS init -- so the no-setenv-in-the-
 * compositor rule (which is about a user's session) does not reach here.  It
 * runs only when swm-wl is genuinely PID 1 (getpid() == 1), never on a nested
 * run of the dom0 build (byol, a test's init).
 */
/*
 * Set the hostname from /etc/hostname (PID 1 owns it): the world's, from its
 * sealed config the stub serves, so each world boots with its own name.
 * Absent/empty file leaves the kernel default.
 */
static void
dom0_set_hostname(void)
{
	FILE	*hf = fopen("/etc/hostname", "r");
	char	 hn[256];

	if (hf == NULL)
		return;
	if (fgets(hn, sizeof(hn), hf) != NULL) {
		hn[strcspn(hn, "\r\n")] = '\0';
		if (hn[0] != '\0' && sethostname(hn, strlen(hn)) != 0)
			warn("dom0 init: sethostname");
	}
	(void)fclose(hf);
}

/* A sysfs attribute that reads "1". */
static int
dom0_sysfs_one(const char *path)
{
	char	 c = 0;
	int	 fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	if (read(fd, &c, 1) != 1)
		c = 0;
	(void)close(fd);
	return (c == '1');
}

/*
 * One GPU: wlroots opens every card it finds and blits between them; the
 * dom0 drives the display GPU alone.  It is the card whose boot_display
 * is 1, or whose PCI parent's boot_vga is 1 -- wlroots' own test for its
 * primary (backend/session/session.c) -- named in WLR_DRM_DEVICES.  Its
 * render node, and no other, goes to the group _gpu: devtmpfs makes the
 * node root 0600 and no udev runs here, so root:_gpu 0660, as /dev/kvm
 * is the kvm group's.  The compositor (_swm) is a member, and a
 * container session keeps the group (session.c), so it
 * opens the node under its own uid; nothing else in the dom0 has it.
 * With no _gpu group the node is _swm's and no container opens it.
 * card* stays root's, behind the seat.  No GPU hotplugs here (PCI hotplug and Thunderbolt are off in the
 * kernel), so boot is the only time to do it.  No display GPU named: no
 * render node is given, and the renderer pair takes pixman.
 */
static void
dom0_display_gpu(gid_t gid)
{
	struct group	*gr;
	const char	*gname = "_gpu";
	char	 path[PATH_MAX], dev[sizeof("/dev/dri/") + NAME_MAX];
	glob_t	 g;
	size_t	 i;
	int	 rv;
	char	*name, *node;

	if ((gr = getgrnam("_gpu")) != NULL)
		gid = gr->gr_gid;
	else {
		gname = "_swm";
		warnx("dom0 init: no _gpu group: the render node is _swm's, "
		    "no container opens it");
	}
	rv = glob("/sys/class/drm/card[0-9]*", 0, NULL, &g);
	if (rv != 0) {
		if (rv != GLOB_NOMATCH)
			warnx("dom0 init: cannot list the DRM cards");
		globfree(&g);
		return;
	}
	name = NULL;
	for (i = 0; i < g.gl_pathc && name == NULL; i++) {
		if (strchr(strrchr(g.gl_pathv[i], '/') + 1, '-') != NULL)
			continue;			/* a connector */
		(void)snprintf(path, sizeof(path), "%s/boot_display",
		    g.gl_pathv[i]);
		if (!dom0_sysfs_one(path)) {
			(void)snprintf(path, sizeof(path), "%s/device/boot_vga",
			    g.gl_pathv[i]);
			if (!dom0_sysfs_one(path))
				continue;
		}
		name = strrchr(g.gl_pathv[i], '/') + 1;
		(void)snprintf(dev, sizeof(dev), "/dev/dri/%s", name);
		(void)setenv("WLR_DRM_DEVICES", dev, 1);
		warnx("dom0 init: the display GPU is %s", dev);
		(void)snprintf(path, sizeof(path), "%s/device/drm/renderD*",
		    g.gl_pathv[i]);
	}
	globfree(&g);
	if (name == NULL) {
		warnx("dom0 init: no display GPU named");
		return;
	}

	rv = glob(path, 0, NULL, &g);
	if (rv != 0) {
		if (rv != GLOB_NOMATCH)
			warnx("dom0 init: cannot list the render nodes");
		globfree(&g);
		return;
	}
	for (i = 0; i < g.gl_pathc; i++) {
		node = strrchr(g.gl_pathv[i], '/') + 1;
		(void)snprintf(dev, sizeof(dev), "/dev/dri/%s", node);
		if (chown(dev, 0, gid) != 0 || chmod(dev, 0660) != 0)
			warn("dom0 init: %s", dev);
		else
			warnx("dom0 init: %s is root:%s 0660", dev, gname);
	}
	globfree(&g);
}

static void
dom0_pid1_bringup(void)
{
	struct passwd	*pw;
	struct statvfs	 sv;
	char		 buf[32];
	int		 kfd;

	/* Nothing the kernel handed init survives, on any path out of here. */
	if (clearenv() != 0)
		err(1, "dom0 init: clearenv");

	/* Pseudo-filesystems.  The kernel mounts no devtmpfs before an
	 * initramfs /init (CONFIG_DEVTMPFS_MOUNT is for a root disk),
	 * so /dev is ours to mount.  What the compositor can write is
	 * noexec: dom0 runs no program of its own. */
	if (mount("proc", "/proc", "proc", 0, NULL) != 0)
		warn("dom0 init: mount /proc");
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0)
		warn("dom0 init: mount /sys");
	/*
	 * No efivarfs: the boot handoff is not an EFI variable.  The kernel
	 * unpacked it from the stub's appended initrd to KEYS_HANDOFF_PATH in
	 * this rootfs, 0400 root, and the root monitor reads and destroys it
	 * after the fork (monitor_keys.c).  It sits in the rootfs root, which
	 * none of the mounts here covers.
	 */
	/* The flags it got, as the kernel reports them: no user-namespace
	 * test can mount devtmpfs, so test_host_boot.sh reads this line. */
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		warn("dom0 init: mount /dev");
	else if (statvfs("/dev", &sv) == 0)
		warnx("dom0 init: mounted /dev (devtmpfs%s%s)",
		    (sv.f_flag & ST_NOSUID) ? ",nosuid" : "",
		    (sv.f_flag & ST_NOEXEC) ? ",noexec" : "");
	/*
	 * The dom0's log: every log line from here -- ours, the monitor's,
	 * the compositor's, the sessions' -- goes into the kernel log, which
	 * the kernel still echoes to the serial console, the F3 panel reads
	 * back through the monitor, and the monitor saves to swmdata at
	 * poweroff/reboot.  As soon as /dev is up, before the GPUs' lines: a
	 * line written to the console itself can take a kernel line inside
	 * it, a kernel record cannot.  Lift the /dev/kmsg rate limit first,
	 * or bursts of lines are dropped.
	 */
	if ((kfd = open("/proc/sys/kernel/printk_devkmsg",
	    O_WRONLY | O_CLOEXEC)) >= 0) {
		(void)write(kfd, "on\n", 3);
		(void)close(kfd);
	}
	if ((kfd = open("/dev/kmsg", O_WRONLY)) >= 0)
		swm_log_to(kfd);
	/*
	 * The GPUs pci-stub holds from boot (host.fragment): the display GPU
	 * released to its driver, the rest kept for VMs (device_gpu_hold).
	 * Here, with /sys and /dev up and before anything looks for the
	 * display GPU: its card and render node exist from here on.
	 */
	(void)device_gpu_hold("/sys", "/proc/iomem", "/proc/cmdline");
	/*
	 * /dev/kvm stays as devtmpfs makes it, root 0600: the monitor opens
	 * it for each VMM and hands it over (-M), and no VMM is in a kvm
	 * group (session.c child_exec).
	 */
	/* Not nodev: the monitor makes its dm-crypt nodes under /run
	 * (MONITOR_IMAGE_NODE_DIR) and mounts through them; only root can
	 * make a node, and root is the trusted base. */
	if (mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NOEXEC,
	    "mode=0755") != 0)
		warn("dom0 init: mount /run");
	if (mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		warn("dom0 init: mount /tmp");
	(void)mkdir("/dev/pts", 0755);
	if (mount("devpts", "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		warn("dom0 init: mount /dev/pts");
	(void)mkdir("/dev/shm", 01777);
	if (mount("tmpfs", "/dev/shm", "tmpfs",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		warn("dom0 init: mount /dev/shm");
	/* cgroup2: the container session driver (session.c cgroup_setup) puts
	 * every session under SESSION_CGROUP_V2_ROOT.  Without this mount that
	 * mkdir lands on read-only sysfs and every session dies
	 * SESSION_EXIT_CGROUP -- the appliance boots to a live desktop where
	 * nothing can launch.  EBUSY is success. */
	(void)mkdir("/sys/fs/cgroup", 0755);
	if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0 &&
	    errno != EBUSY)
		warn("dom0 init: mount /sys/fs/cgroup");

	dom0_set_hostname();
	dom0_fstab_mount_plain();	/* crypt lines: the monitor, with the key */

	/* The user the compositor child drops to; privsep refuses without it. */
	pw = getpwnam("_swm");
	if (pw == NULL) {
		warnx("dom0 init: no _swm user in /etc/passwd");
		return;
	}

	/* XDG_RUNTIME_DIR, owned by _swm 0700: the compositor child creates its
	 * wayland socket here and nothing else re-chowns it, so warn on failure
	 * (a root-owned /run/swm is a silent no-socket brick).  SEAT_SOCK_DIR is
	 * created + chowned, checked, by the root seat server (seat.c) -- not
	 * duplicated here. */
	if (mkdir("/run/swm", 0700) != 0 && errno != EEXIST)
		warn("dom0 init: mkdir /run/swm");
	if (chown("/run/swm", pw->pw_uid, pw->pw_gid) != 0)
		warn("dom0 init: chown /run/swm");

	/*
	 * Runtime environment, and nothing else: what the kernel handed
	 * init went first (dom0_pid1_bringup's first act).
	 * privsep_init reads SUDO_UID/SUDO_GID; wlroots reads WLR_*; libseat
	 * reads SEATD_SOCK/LIBSEAT_BACKEND.  The renderer is not chosen
	 * here: it is pixman, always (dom0_renderer).
	 */
	(void)snprintf(buf, sizeof(buf), "%u", (unsigned)pw->pw_uid);
	(void)setenv("SUDO_UID", buf, 1);
	(void)snprintf(buf, sizeof(buf), "%u", (unsigned)pw->pw_gid);
	(void)setenv("SUDO_GID", buf, 1);
	(void)setenv("HOME", pw->pw_dir, 1);
	(void)setenv("USER", "_swm", 1);
	(void)setenv("LOGNAME", "_swm", 1);
	(void)setenv("XDG_RUNTIME_DIR", "/run/swm", 1);
	(void)setenv("SEATD_SOCK", SEAT_SOCK_PATH, 1);
	(void)setenv("LIBSEAT_BACKEND", "seatd", 1);
	/*
	 * PID 1 of an unshare's PID namespace is a test's init, which
	 * holds no GPU (mon_screen_off): the card is the host's.  It draws
	 * headless; the box's init names its display GPU.
	 */
	if (privsep_box_init())
		dom0_display_gpu(pw->pw_gid);
	else
		(void)setenv("WLR_BACKENDS", "headless", 1);
	/* libinput's device-quirks data: the static build's compiled default
	 * points at the build tree, absent on the appliance ("failed to find
	 * data files").  The scrotwmos package ships the quirks here; point
	 * libinput at them so real-hardware input is handled correctly. */
	(void)setenv("LIBINPUT_QUIRKS_DIR", "/usr/share/libinput", 1);

	/* As /init there is no -f, and the default scan finds ~/.scrotwmos.conf
	 * or /etc/scrotwmos.conf, not the dom0 config.  Point at it explicitly
	 * (the launcher passed -f /etc/scrotwmos/dom0.conf). */
	if (conf_file == NULL)
		conf_file = "/etc/scrotwmos/dom0.conf";
}

/*
 * dom0 draws with the CPU alone: pixman, into the display card's dumb
 * buffers, for dom0's own frame (the lock, the panels, the bands), the
 * cursor, and the desktop while no screen VM draws it, every session
 * then in copy mode.  No GPU context and no Mesa: the screen VM
 * composites the desktop on the GPU, and dom0 shows its frame
 * (wl_screen.c).
 */
static void
dom0_renderer(void)
{
	renderer = wlr_pixman_renderer_create();
	if (renderer == NULL)
		errx(1, "wlr_pixman_renderer_create failed");
	allocator = wlr_allocator_autocreate(backend, renderer);
	if (allocator == NULL)
		errx(1, "wlr_allocator_autocreate failed for pixman");
	warnx("dom0: renderer pixman (the CPU's; the screen VM's is the "
	    "GPU's)");
}

/* The first frame on any output, said once. */
static void
dom0_first_frame(void)
{
	static int	said;

	if (said)
		return;
	said = 1;
	warnx("dom0: first frame");
}

#endif /* SWM_DOM0 */

/* --- Main ---------------------------------------------------------------- */

int
main(int argc, char **argv)
{
	const char		*socket;
	char			 uplink[16];
	int			 ch;
#ifndef SWM_DOM0
	int			 drm_fd;
#endif

#ifdef SWM_DOM0
	/*
	 * The monitor's DHCP engine is this binary exec'd again (net_dhcp.h):
	 * a fresh image, none of the monitor's memory.  When argv names the
	 * engine it runs and never returns; otherwise this returns at once.
	 */
	net_dhcp_engine_main(argc, argv);
#endif

	/*
	 * One write(2) per log line.  Everything here logs through
	 * stdio on stderr — warnx, wlr_log, err — and each of those
	 * emits a line as several fprintfs.  Unbuffered, that is
	 * several writes, and any other process on the same fd (a
	 * session daemon, XWayland, its xkbcomp) can land between a
	 * message and its newline.  The harnesses grep lines out of
	 * exactly that shared log.  Line-buffered, a line is one write,
	 * and a write is atomic against other writers -- and, on
	 * the appliance, one /dev/kmsg record.  The buffer is ours: with a NULL
	 * buffer glibc allocates one but musl (the dom0) leaves stderr
	 * unbuffered, so every piece of a line was its own write.
	 */
	{
		static char	errbuf[BUFSIZ];

		(void)setvbuf(stderr, errbuf, _IOLBF, sizeof(errbuf));
	}

#ifdef SWM_HOST_ROOTFS
	/*
	 * Scan for the absurdly-named flag that allows rootfs="/" in
	 * container sessions.  Must happen before getopt() which doesn't
	 * understand long options.
	 *
	 * session_launch() handles rootfs="/" as it does a store root (the
	 * pinned tree cloned onto itself, pivot_root, recursive read-only
	 * remount), but it exposes the host filesystem read-only.  The flag
	 * name is intentionally ridiculous.  A dev and test build's alone
	 * (SWM_HOST_ROOTFS): the dom0 build has no such flag.
	 */
	{
		int	i, j;

		for (i = 1; i < argc; i++) {
			if (strcmp(argv[i],
			    "--rootfsislash-is-ok-with-me") == 0) {
				session_allow_host_rootfs = 1;
				warnx("rootfs=/ allowed (you asked for it)");
				/* Remove from argv so getopt doesn't choke. */
				for (j = i; j < argc - 1; j++)
					argv[j] = argv[j + 1];
				argc--;
				break;
			}
		}
	}
#endif

	while ((ch = getopt(argc, argv, "f:j:s:")) != -1) {
		switch (ch) {
		case 'f':
			conf_file = optarg;
			break;
		case 'j':
			job_record = optarg;
			break;
		case 's':
			/* Start-up command — reserved for future use. */
			break;
		default:
			errx(1, "usage: swm-wl [-f config_file]"
			    " [-j job_record] [-s startup_cmd]");
		}
	}

#ifdef SWM_DOM0
	/*
	 * dom0 appliance: swm-wl is PID 1 (initramfs-as-OS).  Do the init
	 * bringup (mounts, runtime dirs, env) before privsep forks, so the
	 * monitor and the compositor child both see it.  Only when actually
	 * PID 1 -- off it, the dom0 build under a shell is byol, not init.
	 */
	if (getpid() == 1) {
		struct dom0_net_early	 dn;
		extern int		 privsep_allow_hotplug;
		extern int		 privsep_dhcp;
		char			 pts[16];
		int			 kfd;

		swm_is_pid1 = 1;
		dom0_pid1_bringup();
		/*
		 * The dom0's network (dom0_net_early): a config the full parse
		 * will refuse on dom0_net or dhcp powers off here, before the
		 * fork, said on the console and in the kernel log.  PID 1 does
		 * not return from here: its exit panics, and a panic reboots.
		 */
		dom0_net_early(conf_file, &dn);
		if (dn.fatal != NULL) {
			warnx("%s: %s; powering off", conf_file, dn.fatal);
			if ((kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC)) >= 0) {
				(void)dprintf(kfd, "swm-wl: %s: %s; powering off\n",
				    conf_file, dn.fatal);
				(void)close(kfd);
			}
			privsep_power_off();
			for (;;)
				pause();
		}
		/* Tell the monitor (pre-fork) whether to relay hotplug uevents. */
		privsep_allow_hotplug = conf_early_bool(conf_file,
		    "allow_hotplug");
		/* And whether to hold the xHCIs with no input for dev.vm. */
		privsep_dev_vm = conf_early_bool(conf_file, "dev_vm");
		/* Whether to take a wired address itself (net_dhcp). */
		privsep_dhcp = dn.dhcp;
		/* Whether to keep points of the homes: on but for 0. */
		privsep_points = conf_early(conf_file, "points", pts,
		    sizeof(pts), NULL) != 1 || strcmp(pts, "0") != 0;
		/* And whether this is a rescue world: its session's name. */
		if (conf_early(conf_file, "rescue", privsep_rescue,
		    sizeof(privsep_rescue), NULL) != 1)
			privsep_rescue[0] = '\0';
		/* And each session's image, home and uid: its pin. */
		privsep_pins.armed = 1;
		if (conf_early_each(conf_file, session_pin_line,
		    &privsep_pins) != 0)
			privsep_pins.bad = 1;
	}
#endif

	/*
	 * The world's network, both builds: net_uplink = auto, the net VM
	 * taking the PCI NICs whole (privsep.h); any other value none.
	 */
	switch (conf_early(conf_file, "net_uplink", uplink, sizeof(uplink),
	    NULL)) {
	case 1:
		if (strcmp(uplink, "auto") == 0) {
			privsep_uplink = 1;
			break;
		}
		/* FALLTHROUGH */
	case -1:
		warnx("%s: net_uplink: not auto: no network", conf_file);
		break;
	}
	/*
	 * The net VM's clients' resolver (net_dns) and its time servers
	 * (net_ntp): anything but what each takes the monitor refuses
	 * (privsep.h).
	 */
	net_dns_early();
	net_ntp_early();
	/*
	 * Off PID 1 is byol: the host's network; byol_peers = 1: its nat
	 * clients reach one another (privsep.h).
	 */
	privsep_byol = getpid() != 1;
	privsep_byol_peers = privsep_byol &&
	    conf_early_bool(conf_file, "byol_peers");
#ifdef SWM_TEST_CRASH
	warnx("swm-wl: the TEST release's crash key, Ctrl+Alt+Shift+Pause: "
	    "never ship it");
#endif
#ifdef SWM_TEST_KEYS
	/* The census's words (Makefile, KEYS_MARK): never in what ships. */
	warnx("swm-wl: the test build of keys: a program's keyboard is a "
	    "device's, never ship it");
#endif

	/*
	 * The job record (scrotwmctl(1)), opened while this is root, so
	 * the file stays root's: the compositor keeps the descriptor, and
	 * a program of its uid can neither write the file nor take the
	 * descriptor (privsep_init makes it not dumpable).  One that does
	 * not open, a full disk among the causes, leaves the desktop up
	 * with no control socket (ctl_start).
	 */
	if (job_record != NULL && ctl_record_open(job_record) != 0)
		warn("ctl: %s: no job record, so no job runs", job_record);

	/*
	 * Privilege separation — MUST happen before touching wlroots.
	 * If euid == 0: fork, parent stays root as session monitor
	 * (never returns), child drops to real uid/gid.
	 * If euid != 0: no-op, returns 0.
	 */
	if (privsep_init() != 0)
		errx(1, "privsep initialization failed");
#ifdef SWM_DOM0
	/*
	 * The appliance's compositor runs no program (DOM0_RUNS_NOTHING),
	 * and the kernel holds it to that: an ELF it wrote to a memfd, on
	 * no mount noexec can cover, is refused too.  Its monitor is not
	 * filtered here.  Fail closed.
	 */
	if (swm_is_pid1) {
		/* Installed before any thread: every thread has it. */
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
		    seccomp_dom0_compositor(SECCOMP_RET_ERRNO | EPERM) != 0)
			err(1, "dom0: the compositor's filter");
		warnx("dom0: the compositor runs under its filter (exec, "
		    "ptrace, bpf, mounts, namespaces, io_uring refused; a "
		    "DRM ioctl off its list kills)");
	}
#endif

	wlr_log_init(WLR_ERROR, swm_wlr_log);

	/* Initialize libswm. */
	ctx = swm_init();
	if (ctx == NULL)
		errx(1, "swm_init failed");

	/* Wayland display. */
	wl_dpy = wl_display_create();
	if (wl_dpy == NULL)
		errx(1, "wl_display_create failed");

	/* Broken-pipe writes must return EPIPE, not kill the compositor. */
	signal(SIGPIPE, SIG_IGN);

	/* Reap spawned children (dmenu, xterm, etc.) via the event loop. */
	sigchld_source = wl_event_loop_add_signal(
	    wl_display_get_event_loop(wl_dpy), SIGCHLD, sigchld_handler, NULL);
	if (sigchld_source == NULL)
		errx(1, "failed to install SIGCHLD handler");

	/*
	 * Handle SIGINT/SIGTERM via the event loop so the cleanup path runs
	 * (VT restore, DRM master release).  Without this, Ctrl-C leaves the
	 * console in graphics mode and holds the DRM master fd, preventing
	 * subsequent startx or compositor starts.
	 */
	sigint_source = wl_event_loop_add_signal(
	    wl_display_get_event_loop(wl_dpy), SIGINT, sigterm_handler, NULL);
	if (sigint_source == NULL)
		errx(1, "failed to install SIGINT handler");
	sigterm_source = wl_event_loop_add_signal(
	    wl_display_get_event_loop(wl_dpy), SIGTERM, sigterm_handler, NULL);
	if (sigterm_source == NULL)
		errx(1, "failed to install SIGTERM handler");

	/* SIGHUP: reload config, matching spectrwm convention. */
	sighup_source = wl_event_loop_add_signal(
	    wl_display_get_event_loop(wl_dpy), SIGHUP, sighup_handler, NULL);
	if (sighup_source == NULL)
		errx(1, "failed to install SIGHUP handler");

	/*
	 * Die when whatever launched us dies.  A compositor whose
	 * launcher is gone -- the script exited, the VT login ended, a
	 * test harness that forgot to kill it -- must not linger: it
	 * keeps the DRM master or a wayland-N socket, and the next start
	 * ends up fighting a corpse for the screen.  SIGTERM, not
	 * SIGKILL, so the handler above runs the clean shutdown and
	 * takes the app children down with it.  Set after the handler is
	 * installed, so the signal is caught, not defaulted.  Cleared
	 * across fork, so a spawned app never inherits it.  In the
	 * privsep case this is the compositor child; the root monitor
	 * arms its own in privsep.c.
	 */
	if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0)
		warn("PR_SET_PDEATHSIG");
	if (getppid() == 1
#ifdef SWM_DOM0
	    && !swm_is_pid1	/* dom0: the monitor IS PID 1; that is healthy */
#endif
	    ) {
		/* The launcher already died in the gap above. */
		warnx("launcher gone; exiting");
		exit(0);
	}

	/*
	 * Privsep monitor watchdog: if the root monitor dies, its
	 * sessions are unreachable (root-owned) and new CREATE/DESTROY
	 * requests would hang.  Shut down cleanly instead of running
	 * on without it.  Mask 0 still delivers HUP/ERROR.
	 */
	if (privsep_monitor_fd >= 0) {
		privsep_watch_source = wl_event_loop_add_fd(
		    wl_display_get_event_loop(wl_dpy), privsep_monitor_fd,
		    0, privsep_monitor_hup_handler, NULL);
		if (privsep_watch_source == NULL)
			warnx("failed to watch privsep monitor fd");
		else {
			privsep_async_watch = privsep_monitor_watch;
			privsep_async_dead = privsep_monitor_dead;
		}
	}
	/* A call not sent fails from the loop, a monitor or none. */
	privsep_async_defer = privsep_monitor_defer;

	/*
	 * Force X11 backend when running under X11.  If WAYLAND_DISPLAY is
	 * set (e.g. XWayland or a Wayland session), wlroots will try to
	 * nest inside the host compositor, which triggers assert crashes on
	 * uninitialized XDG surfaces.  Clear it so wlr_backend_autocreate
	 * picks the X11 or DRM backend instead.
	 */
	if (getenv("DISPLAY") != NULL)
		unsetenv("WAYLAND_DISPLAY");

	/*
	 * The ordinary reasons a start fails -- no runtime dir, no seat,
	 * not on a console -- are found here, in text mode, before the
	 * backend takes the screen.  Nothing graphical happens until
	 * this passes.
	 */
	preflight();

	/* wlroots backend — auto-detects DRM or nested. */
	backend = wlr_backend_autocreate(wl_display_get_event_loop(wl_dpy),
	    &session);
	if (backend == NULL) {
		warnx("no backend could be started");
		explain_backend_failure();
		exit(1);
	}
	/*
	 * From here to the run loop, any exit must put the console back
	 * the way it found it before it prints, or the message lands on
	 * a screen still in graphics mode and is eaten.  The fatal
	 * checks below call restore_console() first; this atexit is the
	 * backstop for the ones that just errx (the internal
	 * "cannot happen" failures).
	 */
	startup_incomplete = 1;
	if (atexit(restore_console_atexit) != 0)
		warn("atexit");

	/* Renderer and allocator. */
#ifdef SWM_DOM0
	/* Renderer and allocator: pixman alone (dom0_renderer). */
	dom0_renderer();

	/*
	 * wl_shm with a fixed format list.  linux-dmabuf is refused: the
	 * dom0 runs no native clients.  The sessions' buffers come through
	 * the bus and never from a client, each checked at BUF_ADD, and
	 * the screen VM draws them.
	 */
	{
		static const uint32_t	shm_formats[] = {
			DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
		};

		if (wlr_shm_create(wl_dpy, 1, shm_formats,
		    sizeof(shm_formats) / sizeof(shm_formats[0])) == NULL)
			errx(1, "wlr_shm_create failed");
	}
#else
	renderer = wlr_renderer_autocreate(backend);
	if (renderer == NULL)
		errx(1, "wlr_renderer_autocreate failed");

	/*
	 * Set up Wayland buffer protocols.  Always create wl_shm.
	 * Probe the DRM driver's dmabuf import path before advertising
	 * linux-dmabuf: some drivers (vmwgfx) advertise PRIME support
	 * via EGL but drmCloseBufferHandle fails, which causes a fatal
	 * Wayland protocol error and kills XWayland.
	 */
	if (!wlr_renderer_init_wl_shm(renderer, wl_dpy))
		errx(1, "wlr_renderer_init_wl_shm failed");

	drm_fd = wlr_renderer_get_drm_fd(renderer);
	if (drm_fd >= 0 &&
	    wlr_renderer_get_texture_formats(renderer,
	    WLR_BUFFER_CAP_DMABUF) != NULL &&
	    probe_dmabuf(drm_fd)) {
		if (wlr_linux_dmabuf_v1_create_with_renderer(wl_dpy,
		    LINUX_DMABUF_VERSION, renderer) == NULL)
			warnx("linux-dmabuf global creation failed");
		else
			warnx("dmabuf enabled");
	} else {
		warnx("dmabuf unavailable, using shm");
	}

	allocator = wlr_allocator_autocreate(backend, renderer);
	if (allocator == NULL)
		errx(1, "wlr_allocator_autocreate failed");
#endif

	/* Wayland globals. */
	compositor = wlr_compositor_create(wl_dpy, 6, renderer);
	if (compositor == NULL)
		errx(1, "wlr_compositor_create failed");
	if (wlr_subcompositor_create(wl_dpy) == NULL)
		errx(1, "wlr_subcompositor_create failed");
	if (wlr_data_device_manager_create(wl_dpy) == NULL)
		errx(1, "wlr_data_device_manager_create failed");
	if (wlr_primary_selection_v1_device_manager_create(wl_dpy) == NULL)
		errx(1, "wlr_primary_selection_v1_device_manager_create failed");
#ifndef SWM_DOM0
	/*
	 * Data-control lets any client read and set every selection
	 * without focus: a clipboard manager on a bare wl or byol
	 * desktop wants it.  The dom0 runs no native clients and the
	 * clipboard never leaves its session, so there it is only
	 * exposure.
	 */
	if (wlr_data_control_manager_v1_create(wl_dpy) == NULL)
		errx(1, "wlr_data_control_manager_v1_create failed");
#endif

	/*
	 * Scene graph: two sibling trees.  The desktop tree, bottom to
	 * top: background -> bottom -> tile_tree -> bar -> top ->
	 * fullscreen -> or_tree -> overlay.  LAYER_BOTTOM must be below
	 * tiled windows per the zwlr-layer-shell-v1 protocol
	 * specification.  dom0's tree above it: the band, the lock, the
	 * panels.  Only dom0 draws in dom0's tree.
	 */
	scene = wlr_scene_create();
	if (scene == NULL)
		errx(1, "wlr_scene_create failed");
	desktop_tree = wlr_scene_tree_create(&scene->tree);
	dom0_tree = wlr_scene_tree_create(&scene->tree);
	if (desktop_tree == NULL || dom0_tree == NULL)
		errx(1, "wlr_scene_tree_create desktop or dom0 failed");

	layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] =
	    wlr_scene_tree_create(desktop_tree);
	if (layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] == NULL)
		errx(1, "wlr_scene_tree_create background failed");
	layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM] =
	    wlr_scene_tree_create(desktop_tree);
	if (layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM] == NULL)
		errx(1, "wlr_scene_tree_create bottom failed");
	tile_tree = wlr_scene_tree_create(desktop_tree);
	if (tile_tree == NULL)
		errx(1, "wlr_scene_tree_create tile_tree failed");
	bar_setup(desktop_tree);
	layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_TOP] =
	    wlr_scene_tree_create(desktop_tree);
	if (layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_TOP] == NULL)
		errx(1, "wlr_scene_tree_create top failed");
	fullscreen_tree = wlr_scene_tree_create(desktop_tree);
	if (fullscreen_tree == NULL)
		errx(1, "wlr_scene_tree_create fullscreen_tree failed");
	or_tree = wlr_scene_tree_create(desktop_tree);
	if (or_tree == NULL)
		errx(1, "wlr_scene_tree_create or_tree failed");
	layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY] =
	    wlr_scene_tree_create(desktop_tree);
	if (layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY] == NULL)
		errx(1, "wlr_scene_tree_create overlay failed");
	/* The guru's band: above every client's surface, below the lock. */
	guru_setup(dom0_tree);
	lock_tree = wlr_scene_tree_create(dom0_tree);
	if (lock_tree == NULL)
		errx(1, "wlr_scene_tree_create lock_tree failed");
	wlr_scene_node_set_enabled(&lock_tree->node, false);
	panel_setup(dom0_tree);	/* above the lock: F9 and F10 open there */

	/* Output layout. */
	output_layout = wlr_output_layout_create(wl_dpy);
	if (output_layout == NULL)
		errx(1, "wlr_output_layout_create failed");
	scene_layout = wlr_scene_attach_output_layout(scene, output_layout);
	if (scene_layout == NULL)
		errx(1, "wlr_scene_attach_output_layout failed");

	/* XDG shell. */
	xdg_shell = wlr_xdg_shell_create(wl_dpy, 6);
	if (xdg_shell == NULL)
		errx(1, "wlr_xdg_shell_create failed");
	new_toplevel_listener.notify = new_toplevel_handler;
	wl_signal_add(&xdg_shell->events.new_toplevel,
	    &new_toplevel_listener);
	new_popup_listener.notify = new_popup_handler;
	wl_signal_add(&xdg_shell->events.new_popup,
	    &new_popup_listener);

	/* XDG activation (urgency equivalent for native Wayland clients). */
	xdg_activation = wlr_xdg_activation_v1_create(wl_dpy);
	if (xdg_activation == NULL)
		warnx("wlr_xdg_activation_v1_create failed");
	else {
		xdg_activation_request_activate_listener.notify =
		    xdg_activation_request_activate_handler;
		wl_signal_add(&xdg_activation->events.request_activate,
		    &xdg_activation_request_activate_listener);
	}

	/* XDG decoration negotiation (tell clients: server-side borders). */
	xdg_deco_mgr = wlr_xdg_decoration_manager_v1_create(wl_dpy);
	if (xdg_deco_mgr == NULL)
		warnx("wlr_xdg_decoration_manager_v1_create failed");
	else {
		new_xdg_decoration_listener.notify =
		    xdg_new_toplevel_decoration_handler;
		wl_signal_add(&xdg_deco_mgr->events.new_toplevel_decoration,
		    &new_xdg_decoration_listener);
	}

	/* Foreign-toplevel management (taskbar window lists). */
	ftl_mgr = wlr_foreign_toplevel_manager_v1_create(wl_dpy);
	if (ftl_mgr == NULL)
		warnx("wlr_foreign_toplevel_manager_v1_create failed");

	/* Idle inhibit + idle notify. */
	idle_inhibit_mgr = wlr_idle_inhibit_v1_create(wl_dpy);
	if (idle_inhibit_mgr == NULL)
		warnx("wlr_idle_inhibit_v1_create failed");
	else {
		new_idle_inhibitor_listener.notify = new_idle_inhibitor_handler;
		wl_signal_add(&idle_inhibit_mgr->events.new_inhibitor,
		    &new_idle_inhibitor_listener);
	}

	idle_notifier = wlr_idle_notifier_v1_create(wl_dpy);
	if (idle_notifier == NULL)
		warnx("wlr_idle_notifier_v1_create failed");

	/* Output management (wlr-randr, kanshi, ...). */
	output_mgr = wlr_output_manager_v1_create(wl_dpy);
	if (output_mgr == NULL)
		warnx("wlr_output_manager_v1_create failed");
	else {
		output_mgr_apply_listener.notify = output_mgr_apply_handler;
		wl_signal_add(&output_mgr->events.apply,
		    &output_mgr_apply_listener);
		output_mgr_test_listener.notify = output_mgr_test_handler;
		wl_signal_add(&output_mgr->events.test,
		    &output_mgr_test_listener);
	}

	/* Gamma control (gammastep, wlsunset, ...). */
	gamma_ctrl_mgr = wlr_gamma_control_manager_v1_create(wl_dpy);
	if (gamma_ctrl_mgr == NULL)
		warnx("wlr_gamma_control_manager_v1_create failed");
	else {
		gamma_set_listener.notify = gamma_set_handler;
		wl_signal_add(&gamma_ctrl_mgr->events.set_gamma,
		    &gamma_set_listener);
	}

	/* Pointer constraints (locked/confined pointer for games). */
	pointer_constraints = wlr_pointer_constraints_v1_create(wl_dpy);
	if (pointer_constraints == NULL)
		warnx("wlr_pointer_constraints_v1_create failed");
	else {
		new_constraint_listener.notify = new_constraint_handler;
		wl_signal_add(&pointer_constraints->events.new_constraint,
		    &new_constraint_listener);
	}

	/*
	 * A client's cursor shape: shown when it may set the cursor.  The
	 * link is init'd first so the teardown remove is safe without it.
	 */
	wl_list_init(&cursor_shape_request_listener.link);
	cursor_shape_mgr = wlr_cursor_shape_manager_v1_create(wl_dpy, 1);
	if (cursor_shape_mgr == NULL)
		warnx("wlr_cursor_shape_manager_v1_create failed");
	else {
		cursor_shape_request_listener.notify =
		    cursor_shape_request_handler;
		wl_signal_add(&cursor_shape_mgr->events.request_set_shape,
		    &cursor_shape_request_listener);
	}

	/* Simple protocol globals (wlroots handles all events internally). */
	if (wlr_xdg_output_manager_v1_create(wl_dpy, output_layout) == NULL)
		warnx("wlr_xdg_output_manager_v1_create failed");
	if (wlr_viewporter_create(wl_dpy) == NULL)
		warnx("wlr_viewporter_create failed");
	if (wlr_fractional_scale_manager_v1_create(wl_dpy, 1) == NULL)
		warnx("wlr_fractional_scale_manager_v1_create failed");
	if (wlr_single_pixel_buffer_manager_v1_create(wl_dpy) == NULL)
		warnx("wlr_single_pixel_buffer_manager_v1_create failed");
	if (wlr_screencopy_manager_v1_create(wl_dpy) == NULL)
		warnx("wlr_screencopy_manager_v1_create failed");
#ifndef SWM_DOM0
	/*
	 * Not in the dom0: its output buffers hold every session's pixels,
	 * and with GBM export-dmabuf hands a client those GPU buffers
	 * whole.  Its screencopy can only copy into the client's own shared
	 * memory: the dom0 takes no client dma-buf (linux-dmabuf refused).
	 */
	if (wlr_export_dmabuf_manager_v1_create(wl_dpy) == NULL)
		warnx("wlr_export_dmabuf_manager_v1_create failed");
#endif
	if (wlr_relative_pointer_manager_v1_create(wl_dpy) == NULL)
		warnx("wlr_relative_pointer_manager_v1_create failed");
	if (wlr_presentation_create(wl_dpy, backend, 2) == NULL)
		warnx("wlr_presentation_create failed");
	if (wlr_alpha_modifier_v1_create(wl_dpy) == NULL)
		warnx("wlr_alpha_modifier_v1_create failed");
	if (wlr_content_type_manager_v1_create(wl_dpy, 1) == NULL)
		warnx("wlr_content_type_manager_v1_create failed");
	if (wlr_pointer_gestures_v1_create(wl_dpy) == NULL)
		warnx("wlr_pointer_gestures_v1_create failed");
	{
		/*
		 * Init the link first so the teardown remove is safe even
		 * when the manager fails to create and the signal is never
		 * joined: wl_list_remove on a zeroed link dereferences NULL.
		 */
		wl_list_init(&new_virtual_pointer_listener.link);
		vptr_mgr = wlr_virtual_pointer_manager_v1_create(wl_dpy);
		if (vptr_mgr == NULL)
			warnx("wlr_virtual_pointer_manager_v1_create failed");
		else {
			new_virtual_pointer_listener.notify =
			    new_virtual_pointer_handler;
			wl_signal_add(&vptr_mgr->events.new_virtual_pointer,
			    &new_virtual_pointer_listener);
		}
	}
	if (wlr_xdg_system_bell_v1_create(wl_dpy, 1) == NULL)
		warnx("wlr_xdg_system_bell_v1_create failed");

	/* XDG foreign surface (screen sharing tokens). */
	{
		struct wlr_xdg_foreign_registry *foreign_reg;

		foreign_reg = wlr_xdg_foreign_registry_create(wl_dpy);
		if (foreign_reg != NULL) {
			if (wlr_xdg_foreign_v1_create(wl_dpy, foreign_reg)
			    == NULL)
				warnx("wlr_xdg_foreign_v1_create failed");
			if (wlr_xdg_foreign_v2_create(wl_dpy, foreign_reg)
			    == NULL)
				warnx("wlr_xdg_foreign_v2_create failed");
		}
	}

	/* Server-side decoration (KDE protocol; fallback for xdg-decoration). */
	server_deco_mgr = wlr_server_decoration_manager_create(wl_dpy);
	if (server_deco_mgr != NULL)
		wlr_server_decoration_manager_set_default_mode(server_deco_mgr,
		    WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
	else
		warnx("wlr_server_decoration_manager_create failed");

	/* Output power management (DPMS for Wayland). */
	output_power_mgr = wlr_output_power_manager_v1_create(wl_dpy);
	if (output_power_mgr == NULL)
		warnx("wlr_output_power_manager_v1_create failed");
	else {
		output_power_set_mode_listener.notify =
		    output_power_set_mode_handler;
		wl_signal_add(&output_power_mgr->events.set_mode,
		    &output_power_set_mode_listener);
	}

	/* Keyboard shortcuts inhibit (remote desktop / VM passthrough). */
	kb_shortcuts_inhibit_mgr = wlr_keyboard_shortcuts_inhibit_v1_create(wl_dpy);
	if (kb_shortcuts_inhibit_mgr == NULL)
		warnx("wlr_keyboard_shortcuts_inhibit_v1_create failed");
	else {
		new_kb_shortcuts_inhibitor_listener.notify =
		    new_kb_shortcuts_inhibitor_handler;
		wl_signal_add(&kb_shortcuts_inhibit_mgr->events.new_inhibitor,
		    &new_kb_shortcuts_inhibitor_listener);
	}

	/* Tearing control (fullscreen games/video with vsync off). */
	tearing_ctrl_mgr = wlr_tearing_control_manager_v1_create(wl_dpy, 1);
	if (tearing_ctrl_mgr == NULL)
		warnx("wlr_tearing_control_manager_v1_create failed");

	/* IME relay: text_input_v3 + input_method_v2. */
	wl_list_init(&text_input_list);
	text_input_mgr = wlr_text_input_manager_v3_create(wl_dpy);
	if (text_input_mgr == NULL)
		warnx("wlr_text_input_manager_v3_create failed");
	else {
		new_text_input_listener.notify = new_text_input_handler;
		wl_signal_add(&text_input_mgr->events.new_text_input,
		    &new_text_input_listener);
	}
	input_method_mgr = wlr_input_method_manager_v2_create(wl_dpy);
	if (input_method_mgr == NULL)
		warnx("wlr_input_method_manager_v2_create failed");
	else {
		new_input_method_listener.notify = new_input_method_handler;
		wl_signal_add(&input_method_mgr->events.new_input_method,
		    &new_input_method_listener);
	}

	/* Virtual keyboard (input method / remote desktop keyboards). */
	{
		struct wlr_virtual_keyboard_manager_v1	*vkb_mgr;

		vkb_mgr = wlr_virtual_keyboard_manager_v1_create(wl_dpy);
		if (vkb_mgr == NULL) {
			warnx("wlr_virtual_keyboard_manager_v1_create failed");
		} else {
			new_virtual_keyboard_listener.notify =
			    new_virtual_keyboard_handler;
			wl_signal_add(&vkb_mgr->events.new_virtual_keyboard,
			    &new_virtual_keyboard_listener);
		}
	}

	/* F12's settings, the world's, before the cursor and the devices. */
	settings_load();

	/* Cursor. */
	cursor = wlr_cursor_create();
	if (cursor == NULL)
		errx(1, "wlr_cursor_create failed");
	wlr_cursor_attach_output_layout(cursor, output_layout);
	cursor_mgr = wlr_xcursor_manager_create(NULL, settings_cursor());
	if (cursor_mgr == NULL)
		errx(1, "wlr_xcursor_manager_create failed");
	wlr_xcursor_manager_load(cursor_mgr, 1);

	cursor_motion_listener.notify = cursor_motion_handler;
	wl_signal_add(&cursor->events.motion, &cursor_motion_listener);

	cursor_motion_abs_listener.notify = cursor_motion_abs_handler;
	wl_signal_add(&cursor->events.motion_absolute,
	    &cursor_motion_abs_listener);

	cursor_button_listener.notify = cursor_button_handler;
	wl_signal_add(&cursor->events.button, &cursor_button_listener);

	cursor_axis_listener.notify = cursor_axis_handler;
	wl_signal_add(&cursor->events.axis, &cursor_axis_listener);

	cursor_frame_listener.notify = cursor_frame_handler;
	wl_signal_add(&cursor->events.frame, &cursor_frame_listener);

	/* Seat. */
	seat = wlr_seat_create(wl_dpy, "seat0");
	if (seat == NULL)
		errx(1, "wlr_seat_create failed");
	wl_menu_init(xdg_shell, seat, NULL);

	/*
	 * Always advertise keyboard capability.  Clients must be able
	 * to create wl_keyboard resources at connect time so they can
	 * receive focus enter/leave events from the compositor.
	 * Without this, headless mode (no physical input devices)
	 * starts with capabilities=0, and clients that bind the seat
	 * before a virtual keyboard appears never get a keyboard.
	 */
	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);

	seat_request_cursor_listener.notify = seat_request_cursor_handler;
	wl_signal_add(&seat->events.request_set_cursor,
	    &seat_request_cursor_listener);

	/* The clipboard: approved unless locked; PRIMARY and CLIPBOARD one
	 * with wayland_clipboard_sync. */
	wl_clip_init(wl_dpy, seat, session_locked, &wayland_clipboard_sync);

	/* XWayland. */
	xwayland_setup(wl_dpy, compositor);

	/*
	 * DISPLAY is not set here.  It is the compositor's XWayland
	 * output, handed to each spawned child by spawn_export_display(),
	 * never written into the compositor's own env.
	 */

	/* Layer shell. */
	layer_setup(wl_dpy);

	/* Session lock (ext-session-lock-v1). */
	lock_setup(wl_dpy);

	/* Bus session integration. */
	session_bus_init(wl_dpy);

	/* Output listener. */
	new_output_listener.notify = new_output_handler;
	wl_signal_add(&backend->events.new_output, &new_output_listener);

	/*
	 * The layout tells us when it has repacked; that is the only
	 * moment every output's box is settled.
	 */
	output_layout_change_listener.notify = output_layout_change_handler;
	wl_signal_add(&output_layout->events.change,
	    &output_layout_change_listener);

	/* Input listener. */
	new_input_listener.notify = new_input_handler;
	wl_signal_add(&backend->events.new_input, &new_input_listener);
	backend_listeners_live = 1;

	/* Set up libswm screen. */
	setup_screen();

	/* Backend-specific spawn programs (on top of libswm defaults). */
	setup_spawn_wayland();

	/* Load config file (overrides defaults above). */
	/*
	 * A line that did not parse is not a line that was ignored: it
	 * is a rule the operator wrote and the compositor did not take,
	 * and the ones that matter here assign a workspace to a session.
	 * Half a configuration puts a vaulted workspace back on the
	 * host without saying so, so nothing starts until the file is
	 * whole.  Said with the first error, because that is the one to
	 * go and fix; the rest are usually its consequences and all of
	 * them were printed as they were found.
	 */
	if (load_config(NULL) != 0) {
		/*
		 * The one ordinary failure that cannot be a preflight
		 * check: the config needs the screen, which needs the
		 * backend.  So give the console back before saying so,
		 * or the message is eaten in graphics mode.
		 */
		restore_console();
		config_fatal("refusing to start on a configuration that did "
		    "not parse");
	}

	/*
	 * Config errors are fatal, and this one is checked here rather
	 * than at launch: two VM names that fold to one uid must stop
	 * the compositor before it has a backend or a display socket to
	 * leave behind.  A reload does not re-check — refusing then
	 * would take a running session's compositor down, which is the
	 * thing this placement avoids.
	 */
	session_bus_check_uids();
	session_bus_check_spawnable();

	/*
	 * Initialize bar font and compute bar_height from font metrics.
	 * Must happen after load_config() so user settings take effect.
	 */
	bar_font_setup();

	/*
	 * The socket comes after the config refusal, so a configuration
	 * that does not parse opens none.  preflight() already proved
	 * XDG_RUNTIME_DIR is a writable directory, so a failure here is
	 * the exceptional one -- the path is too long for a sun_path --
	 * not the everyday unset variable.  Restore the console before
	 * saying so.
	 */
	socket = wl_display_add_socket_auto(wl_dpy);
	if (socket == NULL) {
		restore_console();
		errx(1, "could not create a socket in XDG_RUNTIME_DIR=%s "
		    "(path too long for a unix socket?)",
		    getenv("XDG_RUNTIME_DIR"));
	}
	/* Children are told this; the compositor's own env is not. */
	wl_socket_name = socket;

	/* Locked before the first output, when the start says so. */
	if (getenv("SWM_LOCKED") != NULL &&
	    strcmp(getenv("SWM_LOCKED"), "1") == 0)
		lock_at_start();

	if (!wlr_backend_start(backend)) {
		restore_console();
		errx(1, "the backend could not be started");
	}

	/*
	 * The console is graphical now and holds; anything printed from
	 * here cannot be shown on it.  Send diagnostics to the file the
	 * preflight named, before the first frame or the first spawn.
	 */
	capture_diagnostics();

	/* Set initial cursor image now that outputs are configured. */
	cursor_shape("default");

	warnx("Welcome to " SWM_NAME " Wayland backend V" SWM_VERSION);
	warnx("Running on Wayland display %s", socket);
	{
		warnx("modkey: 0x%04x (%s)", mod_key,
		    mod_key == SWM_MOD_1 ? "Alt" :
		    mod_key == SWM_MOD_CONTROL ? "Control" :
		    mod_key == SWM_MOD_4 ? "Super" : "other");
	}

	/*
	 * WAYLAND_DISPLAY is not written into the compositor's env.
	 * spawn_export_display() hands it to each child; a guest session
	 * reaches the bus by fd and never needs it.
	 */
	/*
	 * From here a parse is a reload.  A flag, not SWM_STARTED in the
	 * environment: this compositor reloads in place and never
	 * re-execs, and an exported marker reached every child, so a
	 * compositor started from a terminal inside a session read its
	 * own cold start as a reload and skipped autorun, layouts and
	 * workspace names.
	 */
	started = true;

	/*
	 * Autorun waits for XWayland, so an X client in it finds its
	 * display (xwayland_ready_handler).  With no XWayland to wait for
	 * -- the dom0 build links none, and a create that failed leaves
	 * none -- the queue runs now, or it never runs.
	 */
	if (xwayland == NULL)
		autorun_run(autorun_spawn);

	/* Launch configured bus sessions (after config + backend start). */
	session_bus_launch_configured();

	/*
	 * The control socket, for its owner's programs (wl_ctl.c).  Not on
	 * the appliance's dom0, where no program of its owner runs.
	 */
#ifdef SWM_DOM0
	if (!swm_is_pid1)
#endif
		(void)ctl_start(wl_dpy);

	/* Start the external bar script if bar_action is set. */
	bar_extra_setup();

	/* Bar update timer (1 second for clock). */
	bar_timer = wl_event_loop_add_timer(
	    wl_display_get_event_loop(wl_dpy), bar_timer_cb, NULL);
	if (bar_timer != NULL)
		wl_event_source_timer_update(bar_timer, 1000);
	else
		warnx("bar timer creation failed");

	/*
	 * Startup is done: the session belongs to the run loop and its
	 * teardown now, not to the failure handler.
	 */
	startup_incomplete = 0;

	/*
	 * Main event loop.  A call to the monitor that waits is refused in it
	 * (privsep_sync_refused): each is sent, its reply taken as it comes.
	 */
	privsep_sync_refused = 1;
	wl_display_run(wl_dpy);
	privsep_sync_refused = 0;

	/*
	 * Stop spawned app trees and sessions first, the display still
	 * up: clients left behind would linger disconnected forever.  The
	 * control socket's clients go with it, their jobs stopped.
	 */
	the_end();
	ctl_stop();

	/* Cleanup: remove server-level listeners before destroying owners. */
	if (sigchld_source != NULL)
		wl_event_source_remove(sigchld_source);
	if (sigint_source != NULL)
		wl_event_source_remove(sigint_source);
	if (sigterm_source != NULL)
		wl_event_source_remove(sigterm_source);
	if (sighup_source != NULL)
		wl_event_source_remove(sighup_source);
	privsep_async_watch = NULL;
	privsep_async_defer = NULL;
	if (privsep_watch_source != NULL)
		wl_event_source_remove(privsep_watch_source);
	privsep_watch_source = NULL;
	bar_extra_stop();
	if (bar_timer != NULL)
		wl_event_source_remove(bar_timer);

	wl_list_remove(&new_toplevel_listener.link);
	wl_list_remove(&new_popup_listener.link);
	if (xdg_activation != NULL)
		wl_list_remove(&xdg_activation_request_activate_listener.link);
	if (xdg_deco_mgr != NULL)
		wl_list_remove(&new_xdg_decoration_listener.link);
	if (idle_inhibit_mgr != NULL)
		wl_list_remove(&new_idle_inhibitor_listener.link);
	if (output_mgr != NULL) {
		wl_list_remove(&output_mgr_apply_listener.link);
		wl_list_remove(&output_mgr_test_listener.link);
	}
	if (gamma_ctrl_mgr != NULL)
		wl_list_remove(&gamma_set_listener.link);
	if (pointer_constraints != NULL)
		wl_list_remove(&new_constraint_listener.link);
	if (output_power_mgr != NULL)
		wl_list_remove(&output_power_set_mode_listener.link);
	if (kb_shortcuts_inhibit_mgr != NULL)
		wl_list_remove(&new_kb_shortcuts_inhibitor_listener.link);
	if (text_input_mgr != NULL)
		wl_list_remove(&new_text_input_listener.link);
	if (input_method_mgr != NULL)
		wl_list_remove(&new_input_method_listener.link);
	if (new_virtual_keyboard_listener.notify != NULL)
		wl_list_remove(&new_virtual_keyboard_listener.link);
	if (active_input_method != NULL) {
		wl_list_remove(&im_commit_listener.link);
		wl_list_remove(&im_new_popup_listener.link);
		wl_list_remove(&im_grab_kb_listener.link);
		wl_list_remove(&im_destroy_listener.link);
		active_input_method = NULL;
	}
	backend_listeners_live = 0;
	wl_list_remove(&new_output_listener.link);
	wl_list_remove(&output_layout_change_listener.link);
	wl_list_remove(&new_input_listener.link);
	/*
	 * The virtual-pointer manager asserts its new_virtual_pointer
	 * signal has no listeners when the display tears it down; drop ours
	 * before wl_display_destroy.  Safe when the manager never came up:
	 * the link was wl_list_init'd at setup.
	 */
	wl_list_remove(&new_virtual_pointer_listener.link);
	wl_list_remove(&cursor_motion_listener.link);
	wl_list_remove(&cursor_motion_abs_listener.link);
	wl_list_remove(&cursor_button_listener.link);
	wl_list_remove(&cursor_axis_listener.link);
	wl_list_remove(&cursor_frame_listener.link);
	wl_list_remove(&seat_request_cursor_listener.link);
	wl_list_remove(&cursor_shape_request_listener.link);
	wl_clip_fini();

	session_bus_cleanup();
	session_cfg_cleanup(&wscr.base);
	clear_colors(&wscr.base);
	wl_display_destroy_clients(wl_dpy);
	lock_cleanup();
	panel_cleanup();
	guru_cleanup();
	xwayland_cleanup();
	layer_cleanup();
	bar_cleanup();
	output_cleanup();
	wlr_scene_node_destroy(&scene->tree.node);
	wlr_xcursor_manager_destroy(cursor_mgr);
	wlr_cursor_destroy(cursor);
	wlr_allocator_destroy(allocator);
	wlr_renderer_destroy(renderer);
	wlr_backend_destroy(backend);
	wl_display_destroy(wl_dpy);
	swm_shutdown(ctx);

#ifdef SWM_DOM0
	/*
	 * dom0 power button (SWM_DOM0 build only): the interception asked
	 * for an orderly shutdown.  We are the unprivileged compositor and
	 * never power the box off ourselves -- we exit with
	 * PRIVSEP_EXIT_POWEROFF and the root monitor (our parent) reaps that
	 * status and, as PID 1, calls reboot(2).  Absent entirely from
	 * naked/byol.
	 */
	if (poweroff_requested)
		return (PRIVSEP_EXIT_POWEROFF);
	if (reboot_requested)
		return (PRIVSEP_EXIT_REBOOT);
#endif

	return (0);
}
