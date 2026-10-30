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
 * libswm glue layer — global variable storage, actions table,
 * and public API entry points.
 *
 * All the extern globals that the library files (layout.c, config.c,
 * bar_fmt.c, focus.c, win.c, keybind.c, workspace.c, rules.c)
 * reference are defined here with their default values.
 *
 * The layouts[] array is defined in layout.c (it references static
 * layout functions).  This file provides the layout_order[] and
 * layout_order_count globals.
 */

#include "lib/libswm/swm_internal.h"

/*
 * swm_debug and time_started are defined in layout.c (which uses them
 * in DNPRINTF).  quirks is defined in rules.c.  bindings and actions
 * are defined in keybind.c.
 */

/* --- Config globals (default values from spectrwm.c) --------------------- */

int		border_width = 1;
int		region_padding = 0;
int		tile_gap = 0;

bool		disable_border = false;
bool		disable_border_always = false;
bool		disable_padding = false;
bool		disable_padding_always = false;

/*
 * Accept input devices that appear after the boot coldplug window.  Default
 * OFF (fail closed): on the appliance a USB device inserted while running is
 * the BadUSB vector, so only devices present at power-on are honored.  An
 * operator can set allow_hotplug = 1 in dom0.conf to opt back in.  Enforced
 * only when swm-wl is PID 1 (the appliance); a normal session ignores it.
 */
bool		allow_hotplug = false;
/* Either band grabs the seat so a person must Esc past it; 0 for a
 * headless or keyboardless run, where a grab no key can dismiss is a
 * lockout.  Default on; the appliance keeps it. */
bool		guru_grab = true;

/*
 * Save the kernel log (which the dom0's own log lines are sent into) to
 * /swmdata/log at poweroff or reboot, for metal with no serial console.
 * Default OFF: the log names sessions, and swmdata is readable by every
 * world, so it is a test-image switch.  Read by PID 1 before the fork
 * (dom0_conf_early_bool); the full parse only accepts the key.
 */
bool		boot_log = false;

/*
 * The appliance dom0's network (dom0_net): DOM0_NET_NONE, no address, or
 * DOM0_NET_DHCP, the monitor's DHCP client in a build with it.  Default
 * none (fail closed).  PID 1 decides before the fork (dom0_net_early);
 * the full parse only checks the value.
 */
int		dom0_net = DOM0_NET_NONE;

bool		bar_enabled = true;
int		bar_height = 0;
bool		bar_at_bottom = false;
int		bar_border_width = 1;
int		bar_padding_horizontal = 0;
int		bar_padding_vertical = 0;
int		bar_justify = SWM_BAR_JUSTIFY_LEFT;
int		bar_workspace_limit = 0;
bool		bar_action_expand = false;

bool		stack_enabled = true;
bool		clock_enabled = true;
bool		iconic_enabled = false;
bool		urgent_enabled = false;
bool		urgent_collapse = false;

bool		window_class_enabled = false;
bool		window_instance_enabled = false;
bool		window_name_enabled = false;

bool		center_adaptive = false;
bool		center_autobalance = false;
bool		center_noautostack = false;
bool		center_nowrap = false;

double		dialog_ratio = 0.6;
bool		click_to_raise = true;
uint32_t	workspace_indicator = SWM_WSI_DEFAULT;
int		workspace_limit = 10;
gid_t		share_gid = 0;		/* the sharers' group; 0 = unset */
bool		workspace_autorotate = false;
bool		workspace_clamp = false;

unsigned int	focus_mode = SWM_FOCUS_MODE_DEFAULT;
int		focus_close = SWM_STACK_BELOW;
bool		focus_close_wrap = true;
int		focus_default = SWM_STACK_TOP;
int		spawn_position = SWM_STACK_TOP;
int		uniconify_order = SWM_ORDER_WORKSPACE;

bool		warp_focus = false;
bool		warp_pointer = false;

int		fullscreen_unfocus = SWM_UNFOCUS_NONE;
bool		fullscreen_hide_other = false;
int		maximized_unfocus = SWM_UNFOCUS_RESTORE;
bool		maximize_hide_bar = false;
bool		maximize_hide_other = false;
bool		max_layout_maximize = true;

int		boundary_width = 50;
int		snap_range = 25;
int		term_width = 0;
int		move_step = SWM_MOVE_STEPS;
int		resize_step = SWM_RESIZE_STEPS;

bool		cycle_empty = false;
bool		cycle_visible = false;
bool		verbose_layout = false;

uint16_t	mod_key = SWM_MOD_DEFAULT;
uint32_t	cancel_key = 0xff1b;	/* Escape, as X and xkb number it */

/* --- Wayland-specific config globals ------------------------------------- */

float		wayland_scale = 0;	/* 0 = use output's native scale */
int		wayland_cursor_size = 24;
int		wayland_output_width = 0;	/* 0 = use preferred mode */
int		wayland_output_height = 0;
int		wayland_clipboard_sync = 1;	/* PRIMARY and CLIPBOARD one */

/* --- String config globals (all start NULL, set by config parser) --------- */

char		*bar_format = NULL;
char		*share_dir = NULL;	/* the shared dir; NULL = unset */
char		*bar_fonts = NULL;
char		*bar_fontname_pua = NULL;
char		*clock_format = NULL;

char		*workspace_mark_current = NULL;
char		*workspace_mark_current_suffix = NULL;
char		*workspace_mark_urgent = NULL;
char		*workspace_mark_urgent_suffix = NULL;
char		*workspace_mark_active = NULL;
char		*workspace_mark_active_suffix = NULL;
char		*workspace_mark_empty = NULL;
char		*workspace_mark_empty_suffix = NULL;

char		*focus_mark_none = NULL;
char		*focus_mark_normal = NULL;
char		*focus_mark_floating = NULL;
char		*focus_mark_free = NULL;
char		*focus_mark_maximized = NULL;

char		*stack_mark_floating = NULL;
char		*stack_mark_max = NULL;
char		*stack_mark_vertical = NULL;
char		*stack_mark_vertical_flip = NULL;
char		*stack_mark_vertical_center = NULL;
char		*stack_mark_vertical_center_flip = NULL;
char		*stack_mark_horizontal = NULL;
char		*stack_mark_horizontal_flip = NULL;
char		*stack_mark_horizontal_center = NULL;
char		*stack_mark_horizontal_center_flip = NULL;
size_t		stack_mark_maxlen = 1;

/* --- Bar runtime state --------------------------------------------------- */

char		bar_ext[SWM_BAR_MAX];
char		bar_vertext[SWM_BAR_MAX];
char		*bar_argv[] = { NULL, NULL };
int		font_adjusted = 0;

/* --- Layout order -------------------------------------------------------- */

struct swm_layout	*layout_order[SWM_STACK_COUNT];
int			 layout_order_count = 0;

/*
 * actions[], bindings, and quirks are defined in keybind.c and rules.c
 * respectively.  They are the canonical definitions; swm.c only
 * references them via the extern declarations in swm_internal.h.
 */

/* --- Public API ---------------------------------------------------------- */

/*
 * setup_defaults: Reset all config globals to compiled-in defaults.
 *
 * Called from swm_init() (initial setup) and swm_reload_config() (before
 * the backend re-applies the config file).  This is the single canonical
 * place for default values — backends must not duplicate it.
 *
 * Matches spectrwm's load_defaults().
 */
void
setup_defaults(struct swm_ctx *ctx)
{
	int	i;

#define SETMARK(var, val) do {						\
	free(var);							\
	if (((var) = strdup(val)) == NULL)				\
		err(1, "setup_defaults: strdup");			\
} while (0)

	/*
	 * --- Colors: a reload's screens back to the defaults; at
	 * swm_init() there are none yet, and each backend gives a screen
	 * its defaults as it makes it ---
	 */
	if (ctx != NULL)
		for (i = 0; i < ctx->num_screens; i++) {
			clear_colors(ctx->screens[i]);
			setup_colors(ctx->screens[i]);
		}

	/* --- wayland_setenv's lines: a reload takes the file's anew --- */
	while (nspawn_env > 0)
		free(spawn_env[--nspawn_env]);
	free(spawn_env);
	spawn_env = NULL;

	/* --- Scalar config globals --- */
	border_width = 1;
	region_padding = 0;
	tile_gap = 0;
	disable_border = false;
	disable_border_always = false;
	disable_padding = false;
	disable_padding_always = false;
	allow_hotplug = false;
	guru_grab = true;
	boot_log = false;
	dom0_net = DOM0_NET_NONE;
	bar_enabled = true;
	bar_height = 0;
	bar_at_bottom = false;
	bar_border_width = 1;
	bar_padding_horizontal = 0;
	bar_padding_vertical = 0;
	bar_justify = SWM_BAR_JUSTIFY_LEFT;
	bar_workspace_limit = 0;
	bar_action_expand = false;
	stack_enabled = true;
	clock_enabled = true;
	iconic_enabled = false;
	urgent_enabled = false;
	urgent_collapse = false;
	window_class_enabled = false;
	window_instance_enabled = false;
	window_name_enabled = false;
	center_adaptive = false;
	center_autobalance = false;
	center_noautostack = false;
	center_nowrap = false;
	dialog_ratio = 0.6;
	click_to_raise = true;
	workspace_indicator = SWM_WSI_DEFAULT;
	workspace_limit = 10;
	workspace_autorotate = false;
	workspace_clamp = false;
	focus_mode = SWM_FOCUS_MODE_DEFAULT;
	focus_close = SWM_STACK_BELOW;
	focus_close_wrap = true;
	focus_default = SWM_STACK_TOP;
	spawn_position = SWM_STACK_TOP;
	uniconify_order = SWM_ORDER_WORKSPACE;
	fullscreen_unfocus = SWM_UNFOCUS_NONE;
	fullscreen_hide_other = false;
	maximized_unfocus = SWM_UNFOCUS_RESTORE;
	maximize_hide_bar = false;
	maximize_hide_other = false;
	max_layout_maximize = true;
	boundary_width = 50;
	snap_range = 25;
	term_width = 0;
	move_step = SWM_MOVE_STEPS;
	resize_step = SWM_RESIZE_STEPS;
	cycle_empty = false;
	cycle_visible = false;
	verbose_layout = false;
	mod_key = SWM_MOD_DEFAULT;
	warp_focus = false;
	warp_pointer = false;

	/* --- Wayland-specific --- */
	wayland_scale = 0;		/* 0 = use output's native scale */
	wayland_cursor_size = 24;
	wayland_output_width = 0;
	wayland_output_height = 0;
	wayland_clipboard_sync = 1;

	/* --- String config globals (free + reset) --- */
	free(bar_argv[0]);
	bar_argv[0] = NULL;

	free(bar_fonts);
	bar_fonts = NULL;

	free(bar_fontname_pua);
	bar_fontname_pua = NULL;

	free(bar_format);
	bar_format = NULL;

	free(clock_format);
	if ((clock_format = strdup("%a %b %d %R %Z %Y")) == NULL)
		err(1, "setup_defaults: strdup");

	/* --- Focus marks (match spectrwm) --- */
	SETMARK(focus_mark_none, "");
	SETMARK(focus_mark_normal, "");
	SETMARK(focus_mark_floating, "(f)");
	SETMARK(focus_mark_free, "(*)");
	SETMARK(focus_mark_maximized, "(m)");

	/* --- Stack marks (match spectrwm) --- */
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

	/* --- Workspace marks (match spectrwm) --- */
	SETMARK(workspace_mark_current, "*");
	SETMARK(workspace_mark_current_suffix, "");
	SETMARK(workspace_mark_urgent, "!");
	SETMARK(workspace_mark_urgent_suffix, "");
	SETMARK(workspace_mark_active, "^");
	SETMARK(workspace_mark_active_suffix, "");
	SETMARK(workspace_mark_empty, "-");
	SETMARK(workspace_mark_empty_suffix, "");

#undef SETMARK

	/* --- Layout order --- */
	layout_order_reset();
}

/*
 * swm_init: Initialize the library.
 *
 * Allocates the context, sets config defaults, initializes the
 * binding tree and quirk list, and installs default keybindings,
 * button bindings, and quirks.
 *
 * The backend passes its ops table and an opaque context pointer.
 * config_path is reserved for future use (config loading is a
 * backend responsibility since it involves file I/O).
 */
struct swm_ctx *
swm_init(struct swm_backend_ops *ops, void *backend_ctx,
    const char *config_path)
{
	struct swm_ctx	*ctx;

	(void)config_path;	/* reserved — conf_load() is in the backend */

	if ((ctx = calloc(1, sizeof(struct swm_ctx))) == NULL)
		err(1, "swm_init: calloc");

	ctx->ops = ops;
	ctx->backend_ctx = backend_ctx;

	time_started = time(NULL);

	/* Set all config globals to compiled-in defaults. */
	setup_defaults(ctx);

	/* Install default key and button bindings. */
	setup_keybindings();
	setup_btnbindings();

	/* Install default quirks. */
	setup_quirks();

	return (ctx);
}

/*
 * swm_shutdown: Tear down all library state.
 *
 * Frees bindings, quirks, spawns, and the context itself.
 * The backend is responsible for freeing its own resources
 * (windows, screens, regions) before calling this.
 */
void
swm_shutdown(struct swm_ctx *ctx)
{
	struct swm_binding	*bp, *bpnext;

	/* Free all bindings. */
	RB_FOREACH_SAFE(bp, swm_binding_tree, &bindings, bpnext) {
		binding_remove(bp);
	}

	/* Free all quirks (uses TAILQ_REMOVE + free). */
	clear_quirks();

	/* Free spawns. */
	clear_spawns();

	/* Free wayland_setenv's lines. */
	while (nspawn_env > 0)
		free(spawn_env[--nspawn_env]);
	free(spawn_env);
	spawn_env = NULL;

	/* Free config strings and NULL them for safe re-init. */
	free(bar_format);		bar_format = NULL;
	free(bar_fonts);		bar_fonts = NULL;
	free(bar_fontname_pua);		bar_fontname_pua = NULL;
	free(clock_format);		clock_format = NULL;

	free(workspace_mark_current);		workspace_mark_current = NULL;
	free(workspace_mark_current_suffix);	workspace_mark_current_suffix = NULL;
	free(workspace_mark_urgent);		workspace_mark_urgent = NULL;
	free(workspace_mark_urgent_suffix);	workspace_mark_urgent_suffix = NULL;
	free(workspace_mark_active);		workspace_mark_active = NULL;
	free(workspace_mark_active_suffix);	workspace_mark_active_suffix = NULL;
	free(workspace_mark_empty);		workspace_mark_empty = NULL;
	free(workspace_mark_empty_suffix);	workspace_mark_empty_suffix = NULL;

	free(focus_mark_none);		focus_mark_none = NULL;
	free(focus_mark_normal);	focus_mark_normal = NULL;
	free(focus_mark_floating);	focus_mark_floating = NULL;
	free(focus_mark_free);		focus_mark_free = NULL;
	free(focus_mark_maximized);	focus_mark_maximized = NULL;

	free(stack_mark_floating);		stack_mark_floating = NULL;
	free(stack_mark_max);			stack_mark_max = NULL;
	free(stack_mark_vertical);		stack_mark_vertical = NULL;
	free(stack_mark_vertical_flip);		stack_mark_vertical_flip = NULL;
	free(stack_mark_vertical_center);	stack_mark_vertical_center = NULL;
	free(stack_mark_vertical_center_flip);	stack_mark_vertical_center_flip = NULL;
	free(stack_mark_horizontal);		stack_mark_horizontal = NULL;
	free(stack_mark_horizontal_flip);	stack_mark_horizontal_flip = NULL;
	free(stack_mark_horizontal_center);	stack_mark_horizontal_center = NULL;
	free(stack_mark_horizontal_center_flip); stack_mark_horizontal_center_flip = NULL;

	free(ctx);
}

/*
 * swm_reload_config: Reset all state to defaults.
 *
 * Clears bindings, quirks, and spawns, then re-applies compiled-in
 * defaults for all config globals, keybindings, button bindings, and
 * quirks.  The backend calls this before re-loading the config file.
 */
int
swm_reload_config(struct swm_ctx *ctx, const char *config_path)
{
	struct swm_binding	*bp, *bpnext;
	int			 i;

	(void)config_path;

	/*
	 * Session lists survive reload (launched daemons reference
	 * them), but repeatable keys must not accumulate across
	 * re-parses.  Topology changes need a restart.
	 */
	if (ctx != NULL)
		for (i = 0; i < ctx->num_screens; i++)
			session_cfg_reload_reset(ctx->screens[i]);

	/* Clear existing bindings. */
	RB_FOREACH_SAFE(bp, swm_binding_tree, &bindings, bpnext) {
		binding_remove(bp);
	}

	/* Clear existing quirks (uses TAILQ_REMOVE + free). */
	clear_quirks();

	/* Clear spawns. */
	clear_spawns();

	/* Reset all config globals to compiled-in defaults. */
	setup_defaults(ctx);

	/* Re-install default bindings and quirks. */
	setup_keybindings();
	setup_btnbindings();
	setup_quirks();

	return (0);
}
