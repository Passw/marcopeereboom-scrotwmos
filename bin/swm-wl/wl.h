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

#ifndef _WL_H_
#define _WL_H_

#define _POSIX_C_SOURCE 200809L

#include "lib/libswm/swm_internal.h"
#include "bin/swm-wl/wl_gate.h"

#include <getopt.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include <wlr/types/wlr_xdg_system_bell_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

/*
 * XWayland is cordoned: the only file that includes <wlr/xwayland.h> and
 * touches wlr_xwayland_* / xcb is wl_xwayland.c (BYOL/naked build).  The
 * dom0 build links wl_xwayland_stub.c instead and drops the X11 stack.
 * Everything else uses the xwl_* ops declared below and these opaque
 * forward declarations -- a wl_win carries the pointer, never derefs it.
 */
struct wlr_xwayland;
struct wlr_xwayland_surface;

struct wl_win;
struct wlr_surface;
/*
 * The cordoned XWayland window ops.  Real bodies in wl_xwayland.c;
 * no-op bodies in wl_xwayland_stub.c (dom0).  A caller guards each with
 * ww->is_xwayland, which is never true in a dom0 build, so the stubs are
 * unreached -- they exist only so the symbols resolve without the X11
 * stack.  All take the window; none exposes an xwayland or xcb type.
 */
struct wlr_surface *xwl_surface(struct wl_win *);
void	xwl_activate(struct wl_win *, int activated);
void	xwl_configure(struct wl_win *, int x, int y, int w, int h);
void	xwl_close(struct wl_win *);
int	xwl_close_stop(struct wl_win *);
void	xwl_kill(struct wl_win *);
void	xwl_set_fullscreen(struct wl_win *, int on);
void	xwl_set_maximized(struct wl_win *, int on);
const char *xwl_display_name(void);

/* --- Backend structs (embed swm_* as first member) ----------------------- */

struct wl_win {
	struct swm_win		w;		/* MUST be first */
	struct wlr_xdg_toplevel	*toplevel;
	struct wlr_xwayland_surface *xwayland_surface;
	struct wlr_scene_tree	*scene_tree;
	bool			is_xwayland;
	bool			close_asked;	/* the end's close, sent */
	bool			using_csd;	/* client-side decorations */

	/*
	 * Spawn workspace from an xdg-activation token minted at spawn
	 * time (spectrwm's _SWM_WS).  -1 = none; consumed at map.
	 */
	int			spawn_ws;

	/* Foreign-toplevel protocol handle (taskbar integration). */
	struct wlr_foreign_toplevel_handle_v1 *ftl_handle;

	/* Border rects (children of scene_tree). */
	struct wlr_scene_rect	*border[4];	/* top, bottom, left, right */
	struct wlr_scene_tree	*mark;		/* a disposable's dashes */

	/* Foreign-toplevel request listeners. */
	struct wl_listener	ftl_request_activate;
	struct wl_listener	ftl_request_close;
	struct wl_listener	ftl_request_fullscreen;
	struct wl_listener	ftl_request_maximize;
	struct wl_listener	ftl_request_minimize;

	/* Shared listeners (XDG and XWayland, different callbacks). */
	struct wl_listener	map;
	struct wl_listener	unmap;
	struct wl_listener	commit;
	struct wl_listener	destroy;

	/* XDG-only listeners. */
	struct wl_listener	request_fullscreen;
	struct wl_listener	request_maximize;
	struct wl_listener	request_move;
	struct wl_listener	request_resize;

	/* Property-change listeners (XDG and XWayland, different cbs). */
	struct wl_listener	set_title;
	struct wl_listener	set_class;
	struct wl_listener	set_parent;

	/* XWayland-only listeners. */
	struct wl_listener	associate;
	struct wl_listener	dissociate;
	struct wl_listener	request_configure;
	struct wl_listener	set_hints;
	struct wl_listener	set_size_hints;
	struct wl_listener	set_override_redirect;
	struct wl_listener	xw_request_fullscreen;
	struct wl_listener	xw_request_maximize;
	struct wl_listener	xw_request_minimize;
	struct wl_listener	xw_request_activate;

	/* Bus surface fields (non-NULL for remote surfaces only). */
	struct bus_session	*bus_session;
	struct wlr_scene_buffer	*bus_scene_buf;
	struct wlr_buffer	*bus_buffer;	/* pixel data wrapper */
	uint64_t		 bus_surface_id;
	uint32_t		 bus_fb_w;	/* session framebuffer dims */
	uint32_t		 bus_fb_h;
	uint32_t		 bus_format;	/* DRM_FORMAT_* from create */
	uint64_t		 bus_flags;	/* BUS_CREATE_* */
};

struct wl_screen {
	struct swm_screen	base;		/* MUST be first */
	uint64_t		focus_ms;	/* the seat last moved */
};

struct wl_region {
	struct swm_region	base;		/* MUST be first */
	struct wlr_output	*output;
	/*
	 * Where this region came from, so it can be worked out again
	 * when the layout moves: which output in arrival order, and
	 * which of that output's region= specs carved it (-1 for the
	 * automatic one covering the whole output).  Without these the
	 * only thing a refresh can do is overwrite every region with
	 * its output's full box, which is what a manual split loses.
	 */
	int			 seq;
	int			 spec;
};

struct wl_output {
	struct wlr_output	*wlr_output;
	struct wl_region	*region;
	struct wl_listener	frame;
	struct wl_listener	request_state;
	struct wl_listener	destroy;
	struct wl_list		link;
	/*
	 * Scanout: dom0's own lock forcing a draw, held while a buffer on
	 * the output may not take a plane; off for good after a failed
	 * commit on the plane; the session whose buffer the last commit put
	 * on the plane, NULL: drawn.
	 */
	bool			scanout_locked;
	bool			scanout_off;
	const struct bus_session *on_plane;
	bool			drawn_said;	/* dom0's modifier said */
	uint64_t		drawn_mod;
	bool			composited;	/* the screen's frame shown */
	struct wlr_output_state	*modeset;	/* held for dom0's frame */
	struct wl_listener	commit;
};

/* Linux evdev keycodes fit in 0..KEY_MAX (0x2FF = 767). */
#define KEY_BITSET_SIZE		((768 + 7) / 8)

struct wl_keyboard {
	struct wl_list		link;		/* keyboards */
	struct wlr_keyboard	*wlr_keyboard;
	struct xkb_keymap	*own;		/* its layout, held */
	struct wl_listener	modifiers;
	struct wl_listener	key;
	struct wl_listener	destroy;
	uint8_t			pressed[KEY_BITSET_SIZE];	/* this one's */
	enum key_trust		trust;		/* taken as it was added */
};

/* --- Cast macros --------------------------------------------------------- */

#define WL_WIN(w)	((struct wl_win *)(w))
#define WL_SCREEN(s)	((struct wl_screen *)(s))
#define WL_REGION(r)	((struct wl_region *)(r))

/* --- Globals ------------------------------------------------------------- */

extern struct wl_screen		 wscr;

extern struct wl_display	*wl_dpy;
extern struct wlr_backend	*backend;
extern struct wlr_renderer	*renderer;
extern struct wlr_allocator	*allocator;
extern struct wlr_scene		*scene;
extern struct wlr_scene_output_layout *scene_layout;
extern struct wlr_output_layout	*output_layout;
extern struct wlr_xdg_shell	*xdg_shell;
extern struct wlr_xdg_activation_v1 *xdg_activation;
extern struct wlr_cursor	*cursor;
extern struct wlr_xcursor_manager *cursor_mgr;
extern struct wlr_seat		*seat;

extern struct wlr_scene_tree	*desktop_tree;
extern struct wlr_scene_tree	*dom0_tree;
extern struct wlr_scene_tree	*tile_tree;
extern struct wlr_scene_tree	*fullscreen_tree;
extern struct wlr_scene_tree	*or_tree;	/* override-redirect */
extern struct wlr_scene_tree	*layer_trees[4];
extern struct wlr_scene_tree	*lock_tree;
extern struct wlr_xwayland	*xwayland;
extern struct wlr_foreign_toplevel_manager_v1 *ftl_mgr;

/* --- Inline helpers ------------------------------------------------------ */

static inline struct wlr_surface *
wl_win_surface(struct wl_win *ww)
{
	if (ww->is_xwayland)
		return (xwl_surface(ww));	/* cordoned in wl_xwayland.c */
	if (ww->toplevel == NULL || ww->toplevel->base == NULL)
		return (NULL);
	return (ww->toplevel->base->surface);
}

/* --- main.c -------------------------------------------------------------- */

/*
 * A libswm color as a scene rect takes it.  Opaque: the bar's text is
 * blended onto an opaque background, and a window's border is opaque
 * as on an X screen with no alpha bits.
 */
void	color_float(const struct swm_color *, float[static 4]);
/* An ARGB word's color, opaque. */
void	argb_to_float(uint32_t, float[static 4]);
void	do_stack(void);
bool	focus_view(struct wl_win *);
/* The seat goes nowhere: the one path off a window to no window. */
void	unfocus_current(void);
/* The dom0 takes the seat (the lock, a dead end) and gives it back. */
void	seat_take(const char *);
void	seat_give_back(void);
void	recheck_pointer_focus(void);
void	border_create(struct wl_win *);
void	border_update(struct wl_win *, bool);
void	end_interactive(void);
void	press_win_gone(struct wl_win *);
void	press_session_gone(struct bus_session *);
/* A window's surface going: before its listeners are removed, and after. */
void	wl_win_gone(struct wl_win *);
void	wl_win_free(struct wl_win *);
void	seat_off_gone(struct wl_win *);
bool	follow_pointer(unsigned int);
void	focus_follow(struct wl_win *);
void	wl_win_unmapped(struct wl_win *);
void	wl_win_leave(struct wl_win *);
void	ftl_create_handle(struct wl_win *);
void	ftl_destroy_handle(struct wl_win *);
void	ftl_update_title(struct wl_win *);
void	ftl_update_app_id(struct wl_win *);
void	deactivate_constraint(void);
void	deactivate_kb_shortcuts_inhibitor(void);
void	relay_handle_focus_change(struct wlr_surface *);
void	action_fullscreen_toggle(void);
void	action_maximize_toggle(void);

extern struct wl_win	*grab_win;

/* --- wl_xwayland.c ------------------------------------------------------- */

void	xwayland_setup(struct wl_display *, struct wlr_compositor *);
void	xwayland_cleanup(void);

/* --- wl_layer.c ---------------------------------------------------------- */

void	layer_setup(struct wl_display *);
void	layer_cleanup(void);
void	layer_arrange_all(void);
void	layer_close_for_output(struct wlr_output *);
int	layer_give_keyboard(void);
bool	layer_holds_keyboard(void);

/* --- wl_lock.c ----------------------------------------------------------- */

void	lock_setup(struct wl_display *);
void	lock_cleanup(void);
void	lock_new_output(struct wlr_output *);
void	lock_at_start(void);
/* The layout changed: each cover follows its output. */
void	lock_layout(void);
bool	session_locked(void);
/* Where the keyboard belongs while locked; NULL if not locked. */
struct wlr_surface	*lock_focus_surface(void);
/* End every grab on the seat, wherever the lock takes it. */
void			lock_end_seat_grabs(const char *);

/*
 * Compositor-native lock screen.  dom0_lock_activate raises our own
 * full-screen locker (no external client); dom0_lock_active is true while it
 * is up.  While active, keyboard_handle_key() feeds each press to
 * dom0_lock_handle_key(), which builds the password and, on Enter, verifies it
 * through the root monitor.  dom0_lock_cleanup stops the cursor-blink timer on
 * shutdown.
 */
void	dom0_lock_activate(void);
/*
 * The lock key: the lock raised if none is up, and its field takes keys,
 * which it takes no key before.
 */
void	dom0_lock_key(void);

/*
 * The pointer (wl_cursor.c): its shape, an xcursor name, with the tag of
 * the session that has the keyboard beside it, in the cursor plane's one
 * buffer; a client's surface set instead, untagged; the largest output
 * scale loaded; the tag again if that session changed, and the plane
 * checked on another output; the theme at another size, px, F12's,
 * loaded at every output's scale.
 */
void	cursor_shape(const char *);
void	cursor_client(void);
void	cursor_scale(float);
void	cursor_tag_refresh(void);
void	cursor_size(int px);

/* dom0's frame on every output in one commit (main.c); 1 when done. */
int	output_commit_all(const char *);

#include "bin/swm-wl/wl_screen.h"
/* The world's mark (world_mark.h), drawn on the lock from now. */
struct world_mark;
void	dom0_lock_mark(const struct world_mark *);
/* The lock, then the machine to sleep once the lock is shown (F10, lid). */
void	dom0_sleep(void);
/* No real key held any more (main.c): a sleep waiting for it goes on. */
void	dom0_sleep_keys_up(void);
/* The power key does nothing while a sleep is entered or just woke. */
bool	dom0_sleep_quiet(void);
/* The last sleep's line, the monitor's why, for F10; empty before one. */
const char	*dom0_sleep_last(void);
/* Whether a lid is closed (main.c; false off the dom0 build). */
bool	lid_closed(void);
int	dom0_lock_active(void);
void	dom0_lock_handle_key(xkb_keysym_t keysym, const char *utf8,
	    size_t utf8_len);
void	dom0_lock_cleanup(void);

/* The dom0 lock's line of alerts waiting: redrawn when the count changes. */
void	dom0_lock_alerts_changed(void);
void	dom0_lock_monitor_lost(void);

/* --- wl_guru.c ----------------------------------------------------------- */

/*
 * The dom0's alerts, drawn as the guru's band (wl_guru.c).  guru_raise
 * puts one into the set (guru_set.h) and says it: the monitor's, from its
 * two channels' readers, and the compositor's own; guru_refresh draws
 * what waits, once a burst.  A band, amber or red, takes the keyboard:
 * guru_key has every press while it is up, guru_button a click on it.
 * dom0_owns_input: the lock, a band or a panel has the input, and nothing is
 * forwarded to a client, an input method or a session.
 */
void	guru_setup(struct wlr_scene_tree *);
void	guru_cleanup(void);
void	guru_raise(uint32_t code, uint32_t object, const char *name,
	    uint32_t count);
void	guru_refresh(void);
bool	guru_has_keyboard(void);
bool	guru_shown(void);
void	guru_key(xkb_keysym_t);
bool	guru_button(double lx, double ly, uint32_t button, bool pressed,
	    bool real);
int	guru_waiting(void);
struct guru_alert;
int	guru_list(int i, struct guru_alert *out, bool *waiting);
bool	dom0_owns_input(void);

/* --- wl_panel.c ---------------------------------------------------------- */

/*
 * The dom0's panels (wl_panel.c), MOD+F1..F12: panel_toggle opens one
 * (never closes it: Esc does), panel_key has every key press while one is
 * open, and panel_refresh follows the lock and the layout.  An open panel
 * is the dom0's input (dom0_owns_input).  real: a real keyboard, not a
 * program's virtual one; key: the trust of the keyboard that pressed it.
 */
void	panel_setup(struct wlr_scene_tree *);
void	panel_cleanup(void);
bool	panel_shown(void);
bool	panel_on(struct wlr_output *);
void	panel_toggle(int n, bool real);
void	panel_uniconify(bool real);
void	panel_disposable(bool real);
void	panel_ctl(void);
void	panel_ctl_changed(void);
void	panel_key(xkb_keysym_t sym, const char *utf8, size_t utf8_len,
	    enum key_trust key);
void	panel_refresh(void);
/*
 * The net VM's trunk as the relay holds it (net_relay.h): its last Wi-Fi
 * scan and link, F5's.  trunk_wifi_again: the list changed, the monitor's
 * choice on the last scan sent now, even if it is the last sent.
 * trunk_wifi_pick: F5's Enter on a saved network, the monitor's pick this
 * boot, the choice sent now.
 * trunk_wifi_toggle: the radio off, or on again; true when now off.
 * trunk_wifi_asked_off: what F5 asked, whatever the net VM says.
 * trunk_mode_again: the settings saved, their uplink mode sent now.
 */
struct net_relay;
const struct net_relay	*trunk_relay(void);
/*
 * dev.vm's devices, as its bus last said them (wl_devvm.h), F7's; and
 * the AUTH of one, on or off, sent while its port is still that id (a
 * record F7 drew): 0, or -1 (gone, another id, no bus).
 */
struct devvm_usbs;
struct bus_dev_usb;
const struct devvm_usbs	*devvm_devices(void);
/* dev.vm's keyboard and pointer, a program's (main.c). */
struct wlr_keyboard;
struct wlr_pointer;
void	input_program_add(struct wlr_keyboard *, struct wlr_pointer *);
void	input_program_gone(void);
int			 devvm_set(const struct bus_dev_usb *, int);
/*
 * The monitor's word on dev.vm's uplink's consent (wl_session.c).  F9's
 * CONSENT or REVOKE of an adapter: its answer heard, then done's
 * (privsep_done_fn, its arg NULL).
 */
struct helper_devvm_uplink;
void			 devvm_uplink_act(uint32_t, const struct bus_dev_usb *,
			    const char *, void (*)(int, const char *, void *));
/* Whether the owner's consent to it stands, as the monitor last said. */
bool			 devvm_uplink_consented(void);
/*
 * The monitor asked of it again (none out) and its last answer, NULL
 * when it did not answer.
 */
void			 devvm_uplink_ask(void);
const struct helper_devvm_uplink	*devvm_uplink_word(void);
void			 trunk_wifi_again(void);
struct bus_wifi_net;
void			 trunk_wifi_pick(const struct bus_wifi_net *);
bool			 trunk_wifi_toggle(void);
bool			 trunk_wifi_asked_off(void);
void			 trunk_mode_again(void);
/* The net VM's counters came (NET_STATS): F5's rings take a second. */
void			 panel_net_sampled(void);

/*
 * The input devices the backend handed the compositor (main.c), for F7: each
 * its name (the device's own words), kind, libinput sysname, when it came
 * (CLOCK_MONOTONIC ms), whether the hotplug lock refused it, and whether it
 * is gone.  At most INPUT_RECS; a full record reuses the oldest gone, else
 * the oldest.
 */
#define INPUT_RECS		16
#define INPUT_REC_KEYBOARD	1
#define INPUT_REC_POINTER	2
#define INPUT_REC_TOUCH		3
#define INPUT_REC_TABLET	4
#define INPUT_REC_PAD		5
#define INPUT_REC_SWITCH	6
struct input_rec {
	char			 name[64];
	char			 sysname[32];	/* "event5"; "" unknown */
	int			 kind;		/* INPUT_REC_* */
	uint64_t		 at_ms;
	bool			 refused;
	bool			 gone;
	struct wl_listener	 destroy;	/* live while !gone */
	struct wlr_input_device	*dev;		/* NULL once gone */
};
const struct input_rec	*input_recs(int *);

/*
 * F12's settings, the world's (main.c): read from the monitor before
 * the devices come; settings_now the values in force, each field not
 * set its default; settings_set writes s to the world's record through
 * the monitor, then sets it on every device, 0; or -1, the monitor's
 * reason in err, nothing changed.
 */
struct keys_settings;
void	settings_now(struct keys_settings *s);
int	settings_set(const struct keys_settings *s,
	    void (*told)(int, const char *));

/* What F9 says: the compositor's name, version and build (main.c). */
extern const char	*buildstr;

#ifdef SWM_DOM0
void	action_poweroff(void);
void	action_reboot(void);
void	panel_the_end(void);
#endif

/* --- wl_bar.c ------------------------------------------------------------ */

void	bar_setup(struct wlr_scene_tree *);
void	bar_font_setup(void);
/* Reusable FreeType text rendering (shared with the lock screen). */
bool	bar_font_ready(void);
int	bar_text_width(const char *);
int	bar_font_height(void);
/*
 * A new opaque ARGB8888 buffer, w by h, black, its pixels at *px for the
 * caller to draw (rows of w); the caller's reference, as bar_text_buffer's.
 */
struct wlr_buffer *bar_pixels(int w, int h, uint32_t **px);
struct wlr_buffer *bar_text_buffer(const char *text, int w, int h,
	    int x_start, uint32_t fg_argb, uint32_t bg_argb);
void	bar_update(void);
void	bar_blank(void);
void	bar_unblank(void);
void	bar_toggle(void);
void	bar_toggle_ws(void);
void	bar_cleanup(void);

/* --- stubs.c ------------------------------------------------------------- */

void		autorun_spawn(int, char **);
void		child_begin(void);
void		spawn_host(int, char **, unsigned int);
void		spawn_export_display(void);
void		spawn_pid_register(pid_t);
void		spawn_pid_reaped(pid_t);
#define SPAWN_PIDS_END	128	/* the spawned groups the end stops */
int		spawn_pid_take(pid_t *, int);
int		spawn_ws_token(int, char *, size_t);

#ifdef SWM_DOM0
/*
 * Set when swm-wl is the appliance's PID 1 (main.c).  Its dom0 then
 * execs nothing in its own namespace but swm-vmm, through the monitor,
 * and itself: each fork of a program there is refused, and says so in
 * these words.
 */
extern int	swm_is_pid1;
#define DOM0_RUNS_NOTHING	"the dom0 runs no program of its own; refused"
#endif

/* Manual region specs (region = screen[N]:WxH+X+Y). */
#define REGION_SPEC_MAX	16
struct region_spec {
	int		screen;		/* 0-based output index */
	uint32_t	x, y, w, h;
};
int		region_specs_for_screen(int, const struct region_spec **);

/*
 * Client-requested window state changes (F11 fullscreen etc.).
 * Shared by foreign-toplevel requests and session surface requests.
 */
enum win_req {
	WIN_REQ_FULLSCREEN,
	WIN_REQ_MAXIMIZE,
	WIN_REQ_MINIMIZE,
};
void		request_win_state(struct wl_win *, enum win_req, bool);
void		uniconify_win(struct swm_win *);

/* --- main.c: a config the compositor cannot start on --------------------- */

/*
 * Say why, then exit PRIVSEP_EXIT_CONFIG: the appliance's PID 1 powers
 * off on it, where any other exit reboots into the same refusal.  Every
 * config refusal goes through here, none through errx.
 */
void	config_fatal(const char *, ...)
	    __attribute__((__noreturn__, __format__(__printf__, 1, 2)));

/* --- wl_session.c -------------------------------------------------------- */

struct bus_session;	/* opaque, defined in wl_session.c */
struct bus_msg;		/* lib/libbus/bus_msg.h */

void	session_bus_init(struct wl_display *);
void	bus_session_pid_reaped(pid_t, int);
void	session_bus_output_size_changed(void);
void	session_bus_clip_sync_changed(void);
void	session_bus_launch_configured(void);
/*
 * Refuse, at config time, an isolated session (container or vm) with
 * no session_uid, or two of them configured with the same one.  Called
 * before the backend and the display socket exist.
 */
void	session_bus_check_uids(void);
void	session_bus_check_spawnable(void);
void	session_bus_cleanup(void);
void	session_bus_stop_all(void);
int	session_bus_left(void);
int	session_bus_count(void);
void	session_bus_hurry(void);
int	session_bus_launch(struct swm_session *ss);
struct bus_session *session_bus_dispose(struct swm_session *,
	    struct swm_session *);
/* Shape name, of ws's session's list, started there (main.c). */
void	disposable_start(struct swm_workspace *, const char *name);
struct bus_session *disposable_launch(struct swm_screen *,
	    struct swm_session *, const char *name, struct swm_session **);
int	disposable_run(struct bus_session *, struct swm_session *,
	    struct swm_workspace *, const char *path);
/* End a disposable started for a job; any other session: nothing. */
void	session_bus_dispose_end(struct bus_session *, const char *why);
bool	wl_win_is_bus(struct wl_win *);
/* A window of a disposable: no fullscreen, a mark on its border. */
bool	wl_win_is_disposable(struct wl_win *);
void	send_surface_configure(struct bus_session *, struct wl_win *);
void	bus_surface_teardown(struct wl_win *);
void	bus_session_send_keymap(struct bus_session *,
	    struct wlr_keyboard *);
int	bus_session_send_key(struct bus_session *, uint64_t surface_id,
	    uint32_t keycode, uint32_t state, uint32_t mods);
int	bus_session_send_pointer(struct bus_session *, uint64_t surface_id,
	    double x, double y, uint32_t button, uint32_t state);
void	bus_session_press_outside(struct bus_session *);
int	bus_session_send_enter(struct bus_session *, uint64_t surface_id);
int	bus_session_send_leave(struct bus_session *, uint64_t surface_id);
int	bus_session_send_scroll(struct bus_session *, uint64_t surface_id,
	    uint64_t orientation, uint64_t source, uint64_t delta,
	    uint64_t delta_discrete);
int	bus_session_send_close(struct bus_session *, uint64_t surface_id);
struct bus_session *bus_session_for_name(const char *name);
/* One whose CREATE is out, not yet up; NULL none (wl_session.c). */
struct bus_session *bus_session_starting(const char *name);
int	session_bus_end(const char *name);
/*
 * May a window of this session (NULL: a native, host window) sit on
 * this workspace?  Its own session's, or an unnamed one, for a bus
 * window; an unnamed or host-named one, for a native window.  Asked of
 * a new surface and of a move alike.
 */
bool	ws_accepts_session(struct swm_workspace *, struct bus_session *);
/* What a session is, for the spawn path that must not enter a VM. */
int	bus_session_is_vm(const struct bus_session *);
const char *bus_session_name(const struct bus_session *);
/* The session a buffer was given to by dom0 (minor 7), or NULL: any other. */
const struct bus_session *bus_buffer_given(struct wlr_buffer *);
int	bus_session_send_spawn(struct bus_session *, const char *cmd, int ws);
/* A job's messages to its session (wl_ctl.c, bus_session_job_send). */
int	bus_session_job_send(struct bus_session *, const struct bus_msg *);

/* --- main.c: the spawn's route ------------------------------------------- */

/*
 * The daemon a spawn for session cs goes to: its bus, or, when it is
 * down and the boot launched it as it is now, its bus started again
 * (session_bus_launch); NULL when it has none.
 */
struct bus_session *session_spawn_bus(struct swm_session *cs);

/* --- wl_ctl.c ------------------------------------------------------------ */

/*
 * The control socket, $XDG_RUNTIME_DIR/ctl (bus_ctl.h, scrotwmctl(1)):
 * its owner's programs list the sessions, spawn a job in one -- its
 * output and its status back -- and stop it.  ctl_record_open opens the
 * job record, path, before the privileges drop (swm-wl -j; 0, or -1 with
 * errno); with none, no socket.  ctl_start opens the socket (0, or -1,
 * said), ctl_stop closes it and every client, stopping their jobs.
 * wl_session.c hands it a session's SPAWN_OUT, SPAWN_IN_TAKEN and
 * SPAWN_EXIT (ctl_session_msg, -1: the session lied, drop it), asks
 * whether a job waits on a session's bus (ctl_session_owed), lets it send
 * when the bus has room or the session is up (ctl_session_drain), and
 * says when a session is gone (ctl_session_gone).  ctl_bar_mark is the
 * bar's word on its clients: "jobs?" while one waits for approval, "jobs
 * N, M in" while M approved ones are connected, "" with none.
 */
int	ctl_record_open(const char *path);
int	ctl_start(struct wl_display *);
void	ctl_stop(void);
int	ctl_session_msg(struct bus_session *, const struct bus_msg *);
int	ctl_session_owed(const struct bus_session *);
void	ctl_session_drain(struct bus_session *);
void	ctl_session_gone(struct bus_session *);
/*
 * A disposable's session_timeout: each job of it stopped, TERM, then
 * KILL, its end TIMEOUT; how long to wait for them, in ms (0: none).
 */
int	ctl_session_timeout(struct bus_session *);
const char *ctl_bar_mark(void);
/*
 * The keyboard's side (wl_panel.c's list, main.c's key), a real
 * keyboard's alone.  ctl_rows: each client, those that wait first, then
 * those that ask nothing yet, then the approved, oldest first, at most
 * max: its id, pid, uid and program as read at its connect, and what it
 * asks.  ctl_keyboard_decide: one that waits let in (yes) or closed; one
 * idle closed (yes false), never let in; one approved revoked (yes
 * false), closed, its jobs stopped; 0, or -1 with no such client or an
 * idle one to let in.  ctl_revoke_all: every approval revoked.  Each is
 * said and recorded, "by the keyboard".
 */
struct ctl_row {
	uint64_t	id;
	pid_t		pid;
	uid_t		uid;
	bool		approved;
	bool		waits;		/* a request held for approval */
	char		exe[256];	/* BUS_CTL_EXE_MAX */
	char		asks[96];
};
int	ctl_rows(struct ctl_row *, int max);
int	ctl_keyboard_decide(uint64_t id, bool yes);
void	ctl_revoke_all(void);
/*
 * The job record for what is not a job of the socket's (wl_open.c):
 * ctl_record_ok whether it is kept and not broken; ctl_record_id a job
 * number of the record's; ctl_rec_put and ctl_rec_putf an entry, 0, or
 * -1 once broken (then every job stops).
 */
bool	ctl_record_ok(void);
uint64_t ctl_record_id(void);
/*
 * A pipe of two jobs, each its session's own (SPAWN_OWN): from's what
 * (FILE_OUT or CLIP_OUT), its output the stdin of to's FILE_IN, as name,
 * or CLIP_IN; at most BUS_OPEN_MAX or BUS_OWN_CLIP_MAX.  Recorded, timed,
 * stopped as any job; verb names it.  0, or -1 with no record.
 */
int	ctl_pipe(struct bus_session *from, uint64_t what,
	    struct bus_session *to, const char *name, const char *verb);
/* from's pipe, if one runs, stopped: whether one did. */
bool	ctl_pipe_stop(struct bus_session *from);
int	ctl_rec_put(uint64_t job, const char *kind, const void *data,
	    size_t len);
int	ctl_rec_putf(uint64_t job, const char *kind, const char *fmt, ...)
	    __attribute__((__format__(__printf__, 3, 4)));

/* --- wl_open.c ----------------------------------------------------------- */

/*
 * A file a session opens in a disposable (bus_msg.h OPEN, FILE_IN):
 * wl_session.c hands it a session's OPEN, OPEN_DATA, OPEN_OWN,
 * FILE_TAKEN and FILE_FAILED
 * (open_session_msg, -1: the session lied, drop it), asks whether it
 * waits to send to a session (open_session_owed), lets it send
 * (open_session_drain), and says a session is gone (open_session_gone).
 */
int	open_session_msg(struct bus_session *, const struct bus_msg *);
int	open_session_owed(const struct bus_session *);
void	open_session_drain(struct bus_session *);
void	open_session_gone(struct bus_session *);
/* The real keyboard's: the focused session opens its last file itself. */
void	open_here(void);
/*
 * Session bs dropped, for why, once the loop is idle: from a handler of
 * another session's message, where it cannot end at once.
 */
void	bus_session_drop(struct bus_session *, const char *why);
/* --- wl_out.c ------------------------------------------------------------ */

/*
 * Data out of a disposable into its owner, the real keyboard's alone
 * (bus_msg.h SPAWN_OWN): out_start of the focused window's disposable,
 * what BUS_OWN_FILE_OUT (save_out) or BUS_OWN_CLIP_OUT (copy_out), a
 * pipe of two jobs (ctl_pipe).
 */
void	out_start(uint64_t what);

/* What the bar says of the sessions' own handlers ("" none). */
const char *open_bar_mark(void);
/* A disposable's owner, NULL for any other session; the peer's minor. */
const char *bus_session_owner(const struct bus_session *);
uint64_t bus_session_minor(const struct bus_session *);

extern uint64_t	next_handle;	/* shared with wl_session.c */

/*
 * Every keyboard's keymap US (an outside lock client's, us) or its own
 * again (main.c), when the stub reads passwords as US: a keys.wrap that
 * names no layout.
 */
void	keyboards_lock_keymap(bool us);
/* Whether a real keyboard holds a key down (main.c). */
bool	keyboards_held(void);

#endif /* _WL_H_ */
