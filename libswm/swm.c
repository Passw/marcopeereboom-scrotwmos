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

#include "swm_internal.h"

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

/* --- String config globals (all start NULL, set by config parser) --------- */

char		*bar_format = NULL;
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

	/* Install default key and button bindings. */
	setup_keybindings();
	setup_btnbindings();

	/* Install default quirks. */
	setup_quirks();

	/* Initialize layout order to match layouts[] default. */
	layout_order_reset();

	/* Set default stack marks (match spectrwm setup()). */
	if (stack_mark_vertical == NULL)
		stack_mark_vertical = strdup("[|]");
	if (stack_mark_vertical_flip == NULL)
		stack_mark_vertical_flip = strdup("[>]");
	if (stack_mark_vertical_center == NULL)
		stack_mark_vertical_center = strdup("(|)");
	if (stack_mark_vertical_center_flip == NULL)
		stack_mark_vertical_center_flip = strdup("(>)");
	if (stack_mark_horizontal == NULL)
		stack_mark_horizontal = strdup("[-]");
	if (stack_mark_horizontal_flip == NULL)
		stack_mark_horizontal_flip = strdup("[v]");
	if (stack_mark_horizontal_center == NULL)
		stack_mark_horizontal_center = strdup("(-)");
	if (stack_mark_horizontal_center_flip == NULL)
		stack_mark_horizontal_center_flip = strdup("(v)");
	if (stack_mark_max == NULL)
		stack_mark_max = strdup("[ ]");
	if (stack_mark_floating == NULL)
		stack_mark_floating = strdup("[~]");

	/* Set default focus marks (match spectrwm setup()). */
	if (focus_mark_none == NULL)
		focus_mark_none = strdup("");
	if (focus_mark_normal == NULL)
		focus_mark_normal = strdup("");
	if (focus_mark_floating == NULL)
		focus_mark_floating = strdup("(f)");
	if (focus_mark_free == NULL)
		focus_mark_free = strdup("(*)");
	if (focus_mark_maximized == NULL)
		focus_mark_maximized = strdup("(m)");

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
 * swm_reload_config: Re-apply configuration.
 *
 * This is a stub — actual config file parsing (conf_load, scan_config)
 * involves file I/O and belongs in the backend.  The backend calls the
 * configopt[] dispatch table directly to set values.
 *
 * This function resets bindings and quirks to defaults so the backend
 * can re-apply the config file on top.
 */
int
swm_reload_config(struct swm_ctx *ctx, const char *config_path)
{
	struct swm_binding	*bp, *bpnext;

	(void)ctx;
	(void)config_path;

	/* Clear existing bindings. */
	RB_FOREACH_SAFE(bp, swm_binding_tree, &bindings, bpnext) {
		binding_remove(bp);
	}

	/* Clear existing quirks (uses TAILQ_REMOVE + free). */
	clear_quirks();

	/* Clear spawns. */
	clear_spawns();

	/* Re-install defaults. */
	setup_keybindings();
	setup_btnbindings();
	setup_quirks();
	layout_order_reset();

	return (0);
}
