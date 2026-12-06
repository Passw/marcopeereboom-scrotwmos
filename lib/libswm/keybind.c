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
 * Key and button binding data model.
 * Pure logic — no I/O, no platform calls.
 *
 * Keysym values are platform-agnostic uint32_t (same as X11/xkbcommon).
 * Modifier masks use SWM_MOD_* constants (same numeric values as XCB).
 */

#include "lib/libswm/swm_internal.h"

/* --- Globals ------------------------------------------------------------- */

struct swm_binding_tree	bindings = RB_INITIALIZER(&bindings);

/*
 * Action name table.  The function pointers live in the backend;
 * libswm only stores names, flags, and default arguments for config
 * parsing and binding lookup.
 */
struct swm_action	actions[FN_INVALID + 2] = {  /* +1 sentinel, +1 FN_INVALID */
	/* name				flags	 argument */
	[FN_FOCUS_FREE]		= { "focus_free",	0, {.id = SWM_ARG_ID_FOCUSFREE},
	    "Focus a window in free mode, if there is one." },
	[FN_FREE_TOGGLE]	= { "free_toggle",	0, {0},
	    "Toggle the window between workspace and free mode." },
	[FN_BAR_TOGGLE]		= { "bar_toggle",	0, {.id = SWM_ARG_ID_BAR_TOGGLE},
	    "Show or hide the bar on every workspace." },
	[FN_BAR_TOGGLE_WS]	= { "bar_toggle_ws",	0, {.id = SWM_ARG_ID_BAR_TOGGLE_WS},
	    "Show or hide the bar on this workspace." },
	[FN_BUTTON2]		= { "button2",		0, {.id = 2},
	    "Send a middle mouse button click." },
	[FN_CENTER_LAYOUT]	= { "center_layout",	0, {.id = SWM_ARG_ID_CENTERLAYOUT},
	    "Center the master area, or stop centering it." },
	[FN_CTL_CLIENTS]	= { "ctl_clients",	0, {0},
	    "List scrotwmctl's clients: approve, refuse or revoke one." },
	[FN_CTL_REVOKE]		= { "ctl_revoke",	0, {0},
	    "Revoke every scrotwmctl client's approval; stop its jobs." },
	[FN_CYCLE_LAYOUT]	= { "cycle_layout",	0, {.id = SWM_ARG_ID_CYCLE_LAYOUT},
	    "Switch to the next layout." },
	[FN_DISPOSABLE]		= { "disposable",	0, {0},
	    "Start a disposable of this workspace's session." },
	[FN_OPEN_HERE]		= { "open_here",	0, {0},
	    "Open this session's last file in it, not in a disposable." },
	[FN_SAVE_OUT]		= { "save_out",		0, {0},
	    "Save this disposable's newest file into its owner." },
	[FN_COPY_OUT]		= { "copy_out",		0, {0},
	    "Copy this disposable's selected text to its owner." },
	[FN_FLIP_LAYOUT]	= { "flip_layout",	0, {.id = SWM_ARG_ID_FLIPLAYOUT},
	    "Swap the master area and the stack area." },
	[FN_FLOAT_TOGGLE]	= { "float_toggle",	0, {0},
	    "Toggle the window between tiled and floating." },
	[FN_BELOW_TOGGLE]	= { "below_toggle",	0, {0},
	    "Keep the window below the others, or stop." },
	[FN_FOCUS]		= { "focus",		0, {0},
	    "Focus the window or region under the pointer." },
	[FN_FOCUS_MAIN]		= { "focus_main",	0, {.id = SWM_ARG_ID_FOCUSMAIN},
	    "Focus the main window." },
	[FN_FOCUS_NEXT]		= { "focus_next",	0, {.id = SWM_ARG_ID_FOCUSNEXT},
	    "Focus the next window on the workspace." },
	[FN_FOCUS_PREV]		= { "focus_prev",	0, {.id = SWM_ARG_ID_FOCUSPREV},
	    "Focus the previous window on the workspace." },
	[FN_FOCUS_PRIOR]	= { "focus_prior",	0, {.id = SWM_ARG_ID_FOCUSPRIOR},
	    "Focus the window that had the focus before." },
	[FN_FOCUS_URGENT]	= { "focus_urgent",	0, {.id = SWM_ARG_ID_FOCUSURGENT},
	    "Focus the next urgent window, on any workspace." },
	[FN_FULLSCREEN_TOGGLE]	= { "fullscreen_toggle", 0, {0},
	    "Make the window fill the region, or stop." },
	[FN_MAXIMIZE_TOGGLE]	= { "maximize_toggle",	0, {0},
	    "Make the window fill the work area, or stop." },
	[FN_HEIGHT_GROW]	= { "height_grow",	0, {.id = SWM_ARG_ID_HEIGHTGROW},
	    "Make a floating window taller." },
	[FN_HEIGHT_SHRINK]	= { "height_shrink",	0, {.id = SWM_ARG_ID_HEIGHTSHRINK},
	    "Make a floating window shorter." },
	[FN_ICONIFY]		= { "iconify",		0, {0},
	    "Hide the window." },
	[FN_LAYOUT_VERTICAL]	= { "layout_vertical",	0, {.id = SWM_ARG_ID_LAYOUT_VERTICAL},
	    "Switch to the vertical layout." },
	[FN_LAYOUT_HORIZONTAL]	= { "layout_horizontal",0, {.id = SWM_ARG_ID_LAYOUT_HORIZONTAL},
	    "Switch to the horizontal layout." },
	[FN_LAYOUT_MAX]		= { "layout_max",	0, {.id = SWM_ARG_ID_LAYOUT_MAX},
	    "Switch to the max layout: one window fills it." },
	[FN_LAYOUT_FLOATING]	= { "layout_floating",	0, {.id = SWM_ARG_ID_LAYOUT_FLOATING},
	    "Switch to the floating layout." },
	[FN_MASTER_SHRINK]	= { "master_shrink",	0, {.id = SWM_ARG_ID_MASTERSHRINK},
	    "Shrink the master area." },
	[FN_MASTER_GROW]	= { "master_grow",	0, {.id = SWM_ARG_ID_MASTERGROW},
	    "Grow the master area." },
	[FN_MASTER_ADD]		= { "master_add",	0, {.id = SWM_ARG_ID_MASTERADD},
	    "Add a window to the master area." },
	[FN_MASTER_DEL]		= { "master_del",	0, {.id = SWM_ARG_ID_MASTERDEL},
	    "Take a window out of the master area." },
	[FN_MOVE]		= { "move",		FN_F_NOREPLAY, {0},
	    "Move the window with the pointer while held." },
	[FN_MOVE_DOWN]		= { "move_down",	0, {.id = SWM_ARG_ID_MOVEDOWN},
	    "Move a floating window down a step." },
	[FN_MOVE_LEFT]		= { "move_left",	0, {.id = SWM_ARG_ID_MOVELEFT},
	    "Move a floating window left a step." },
	[FN_MOVE_RIGHT]		= { "move_right",	0, {.id = SWM_ARG_ID_MOVERIGHT},
	    "Move a floating window right a step." },
	[FN_MOVE_UP]		= { "move_up",		0, {.id = SWM_ARG_ID_MOVEUP},
	    "Move a floating window up a step." },
	[FN_MVRG_N]		= { "mvrg_%d",		0, {0},
	    "Move the window to region n." },
	[KF_MVRG_NEXT]		= { "mvrg_next",	0, {.id = 1},
	    "Move the window to the next region's workspace." },
	[KF_MVRG_PREV]		= { "mvrg_prev",	0, {.id = -1},
	    "Move the window to the previous region's workspace." },
	[FN_MVWS_N]		= { "mvws_%d",		0, {0},
	    "Move the window to workspace n." },
	[FN_NAME_WORKSPACE]	= { "name_workspace",	0, {0},
	    "Name this workspace." },
	[FN_PANEL_N]		= { "panel_%d",		0, {0},
	    "Open tab n." },
	[FN_POWEROFF]		= { "poweroff",		0, {0},
	    "Power the machine off." },
	[FN_PRIOR_LAYOUT]	= { "prior_layout",	0, {.id = SWM_ARG_ID_PRIOR_LAYOUT},
	    "Switch back to the layout used before." },
	[FN_QUIT]		= { "quit",		0, {0},
	    "Quit." },
	[FN_RAISE]		= { "raise",		0, {0},
	    "Raise the window." },
	[FN_RAISE_TOGGLE]	= { "raise_toggle",	0, {0},
	    "Let tiled windows cover floating ones, or stop." },
	[FN_RELOAD]		= { "reload",		0, {0},
	    "Read the config again." },
	[FN_RESIZE]		= { "resize",		FN_F_NOREPLAY, {.id = SWM_ARG_ID_DONTCENTER},
	    "Resize the window with the pointer while held." },
	[FN_RESIZE_CENTERED]	= { "resize_centered",	FN_F_NOREPLAY, {.id = SWM_ARG_ID_CENTER},
	    "Resize the window, and keep it centered." },
	[FN_RESTART]		= { "restart",		0, {0},
	    "Restart." },
	[FN_RESTART_OF_DAY]	= { "restart_of_day",	0, {.id = SWM_ARG_ID_RESTARTOFDAY},
	    "Restart, and load the config in full." },
	[FN_RG_N]		= { "rg_%d",		0, {0},
	    "Focus region n." },
	[FN_RG_MOVE_NEXT]	= { "rg_move_next",	0, {.id = SWM_ARG_ID_CYCLERG_MOVE_UP},
	    "Move this workspace to the next region." },
	[FN_RG_MOVE_PREV]	= { "rg_move_prev",	0, {.id = SWM_ARG_ID_CYCLERG_MOVE_DOWN},
	    "Move this workspace to the previous region." },
	[FN_RG_NEXT]		= { "rg_next",		0, {.id = SWM_ARG_ID_CYCLERG_UP},
	    "Focus the next region." },
	[FN_RG_PREV]		= { "rg_prev",		0, {.id = SWM_ARG_ID_CYCLERG_DOWN},
	    "Focus the previous region." },
	[FN_SCREEN_NEXT]	= { "screen_next",	0, {.id = SWM_ARG_ID_CYCLERG_UP},
	    "Focus the next region, as rg_next does." },
	[FN_SCREEN_PREV]	= { "screen_prev",	0, {.id = SWM_ARG_ID_CYCLERG_DOWN},
	    "Focus the previous region, as rg_prev does." },
	[FN_SEARCH_WIN]		= { "search_win",	0, {0},
	    "Search the windows on this workspace." },
	[FN_SEARCH_WORKSPACE]	= { "search_workspace",	0, {0},
	    "Search for a workspace." },
	[FN_SPAWN_CUSTOM]	= { "spawn_custom",	0, {0},
	    "Start the program that the binding names." },
	[FN_STACK_BALANCE]	= { "stack_balance",	0, {.id = SWM_ARG_ID_STACKBALANCE},
	    "Balance the master area and the stack area." },
	[FN_STACK_INC]		= { "stack_inc",	0, {.id = SWM_ARG_ID_STACKINC},
	    "Add a column or a row to the stack area." },
	[FN_STACK_DEC]		= { "stack_dec",	0, {.id = SWM_ARG_ID_STACKDEC},
	    "Remove a column or a row from the stack area." },
	[FN_STACK_RESET]	= { "stack_reset",	0, {.id = SWM_ARG_ID_STACKRESET},
	    "Reset the layout." },
	[FN_SWAP_MAIN]		= { "swap_main",	0, {.id = SWM_ARG_ID_SWAPMAIN},
	    "Move the window into the master area." },
	[FN_SWAP_NEXT]		= { "swap_next",	0, {.id = SWM_ARG_ID_SWAPNEXT},
	    "Swap the window with the next one." },
	[FN_SWAP_PREV]		= { "swap_prev",	0, {.id = SWM_ARG_ID_SWAPPREV},
	    "Swap the window with the previous one." },
	[FN_UNICONIFY]		= { "uniconify",	0, {0},
	    "Show a hidden window, picked from a list." },
	[FN_UNICONIFY_QUICK]	= { "uniconify_quick",	0, {0},
	    "Show the window that was hidden last." },
	[FN_VERSION]		= { "version",		0, {0},
	    "Show or hide the version in the bar." },
	[FN_WIDTH_GROW]		= { "width_grow",	0, {.id = SWM_ARG_ID_WIDTHGROW},
	    "Make a floating window wider." },
	[FN_WIDTH_SHRINK]	= { "width_shrink",	0, {.id = SWM_ARG_ID_WIDTHSHRINK},
	    "Make a floating window narrower." },
	[FN_WIND_DEL]		= { "wind_del",		0, {.id = SWM_ARG_ID_DELETEWINDOW},
	    "Close the window." },
	[FN_WIND_KILL]		= { "wind_kill",	0, {.id = SWM_ARG_ID_KILLWINDOW},
	    "Kill the program that owns the window." },
	[FN_WS_N]		= { "ws_%d",		0, {0},
	    "Switch to workspace n." },
	[FN_WS_EMPTY]		= { "ws_empty",		0, {.id = SWM_ARG_ID_WS_EMPTY},
	    "Switch to the first empty workspace." },
	[FN_WS_EMPTY_MOVE]	= { "ws_empty_move",	0, {.id = SWM_ARG_ID_WS_EMPTY_MOVE},
	    "Take the window to the first empty workspace." },
	[FN_WS_NEXT]		= { "ws_next",		0, {.id = SWM_ARG_ID_CYCLEWS_UP},
	    "Switch to the next workspace that has windows." },
	[FN_WS_NEXT_ALL]	= { "ws_next_all",	0, {.id = SWM_ARG_ID_CYCLEWS_UP_ALL},
	    "Switch to the next workspace." },
	[FN_WS_NEXT_MOVE]	= { "ws_next_move",	0, {.id = SWM_ARG_ID_CYCLEWS_MOVE_UP},
	    "Take the window to the next workspace." },
	[FN_WS_PREV]		= { "ws_prev",		0, {.id = SWM_ARG_ID_CYCLEWS_DOWN},
	    "Switch to the previous workspace that has windows." },
	[FN_WS_PREV_ALL]	= { "ws_prev_all",	0, {.id = SWM_ARG_ID_CYCLEWS_DOWN_ALL},
	    "Switch to the previous workspace." },
	[FN_WS_PREV_MOVE]	= { "ws_prev_move",	0, {.id = SWM_ARG_ID_CYCLEWS_MOVE_DOWN},
	    "Take the window to the previous workspace." },
	[FN_WS_PRIOR]		= { "ws_prior",		0, {0},
	    "Switch to the workspace you were on before." },
	[FN_DEBUG_TOGGLE]	= { "debug_toggle",	0, {0},
	    "Show or hide the debug overlay." },
	[FN_DUMPWINS]		= { "dumpwins",		0, {0},
	    "Write the window state to the debug log." },
	/* ALWAYS last: */
	[FN_INVALID]		= { "invalid action",	0, {0} },
};

/* --- RB tree ------------------------------------------------------------- */

int
binding_cmp(struct swm_binding *bp1, struct swm_binding *bp2)
{
	if (bp1->type < bp2->type)
		return (-1);
	if (bp1->type > bp2->type)
		return (1);

	if (bp1->value < bp2->value)
		return (-1);
	if (bp1->value > bp2->value)
		return (1);

	if (bp1->mod < bp2->mod)
		return (-1);
	if (bp1->mod > bp2->mod)
		return (1);

	return (0);
}

RB_GENERATE(swm_binding_tree, swm_binding, entry, binding_cmp);

/*
 * Classify a binding action as WM-structural or window-specific.
 *
 * WM-structural actions (focus navigation, workspace switching, layout
 * changes, spawning, quit/restart, bar, search, debug) must always be
 * handled by the compositor — even when focus is on a bus session window.
 *
 * Window-specific actions (kill, close, resize, move, swap, float,
 * iconify, fullscreen, maximize, raise) act on the focused window and
 * must be forwarded to the bus session so the app gets those keys.
 *
 * Returns 1 if the action is WM-structural, 0 if window-specific.
 */
int
binding_action_is_structural(enum swm_actionid action)
{
	switch (action) {
	case FN_FOCUS_NEXT:
	case FN_FOCUS_PREV:
	case FN_FOCUS_MAIN:
	case FN_FOCUS_PRIOR:
	case FN_FOCUS_URGENT:
	case FN_FOCUS_FREE:
	case FN_WS_N:
	case FN_WS_NEXT:
	case FN_WS_PREV:
	case FN_WS_NEXT_ALL:
	case FN_WS_PREV_ALL:
	case FN_WS_NEXT_MOVE:
	case FN_WS_PREV_MOVE:
	case FN_WS_PRIOR:
	case FN_WS_EMPTY:
	case FN_WS_EMPTY_MOVE:
	case FN_MVWS_N:
	case FN_PANEL_N:
	case FN_SPAWN_CUSTOM:
	case FN_DISPOSABLE:
	case FN_OPEN_HERE:
	case FN_SAVE_OUT:
	case FN_COPY_OUT:
	case FN_CTL_CLIENTS:
	case FN_CTL_REVOKE:
	case FN_POWEROFF:
	case FN_QUIT:
	case FN_RESTART:
	case FN_RESTART_OF_DAY:
	case FN_RELOAD:
	case FN_BAR_TOGGLE:
	case FN_BAR_TOGGLE_WS:
	case FN_CYCLE_LAYOUT:
	case FN_LAYOUT_VERTICAL:
	case FN_LAYOUT_HORIZONTAL:
	case FN_LAYOUT_MAX:
	case FN_LAYOUT_FLOATING:
	case FN_PRIOR_LAYOUT:
	case FN_FLIP_LAYOUT:
	case FN_CENTER_LAYOUT:
	case FN_MASTER_GROW:
	case FN_MASTER_SHRINK:
	case FN_MASTER_ADD:
	case FN_MASTER_DEL:
	case FN_STACK_INC:
	case FN_STACK_DEC:
	case FN_STACK_BALANCE:
	case FN_STACK_RESET:
	case FN_RG_N:
	case FN_RG_NEXT:
	case FN_RG_PREV:
	case FN_RG_MOVE_NEXT:
	case FN_RG_MOVE_PREV:
	case FN_SCREEN_NEXT:
	case FN_SCREEN_PREV:
	case FN_MVRG_N:
	case KF_MVRG_NEXT:
	case KF_MVRG_PREV:
	case FN_SEARCH_WIN:
	case FN_SEARCH_WORKSPACE:
	case FN_NAME_WORKSPACE:
	case FN_UNICONIFY:
	case FN_UNICONIFY_QUICK:
	case FN_VERSION:
	case FN_DEBUG_TOGGLE:
	case FN_DUMPWINS:
		return (1);
	default:
		return (0);
	}
}

struct swm_binding *
binding_lookup(uint16_t mod, enum swm_binding_type type, uint32_t val)
{
	struct swm_binding		bp;

	bp.mod = mod;
	bp.type = type;
	bp.value = val;

	return (RB_FIND(swm_binding_tree, &bindings, &bp));
}

void
binding_insert(uint16_t mod, enum swm_binding_type type, uint32_t val,
    uint32_t flags, enum swm_actionid aid, int num, const char *spawn_name)
{
	struct swm_binding		*bp;

	DNPRINTF(SWM_D_KEY, "mod: %u, type: %d, val: %u, flags: %u, "
	    "action: %s(%d), num: %d, spawn_name: %s\n", mod, type, val, flags,
	    actions[aid].name, aid, num, spawn_name);

	if ((bp = malloc(sizeof *bp)) == NULL)
		err(1, "binding_insert: malloc");

	bp->mod = mod;
	bp->type = type;
	bp->value = val;
	bp->action = aid;
	bp->flags = flags;
	bp->num = num;
	bp->spawn_name = strdupsafe(spawn_name);
	if (RB_INSERT(swm_binding_tree, &bindings, bp))
		errx(1, "binding_insert: RB_INSERT");

	DNPRINTF(SWM_D_KEY, "leave\n");
}

void
binding_remove(struct swm_binding *bp)
{
	DNPRINTF(SWM_D_KEY, "mod: %u, type: %d, val: %u, action: %s(%d), "
	    "spawn_name: %s\n", bp->mod, bp->type, bp->value,
	    actions[bp->action].name, bp->action, bp->spawn_name);

	RB_REMOVE(swm_binding_tree, &bindings, bp);
	free(bp->spawn_name);
	free(bp);

	DNPRINTF(SWM_D_KEY, "leave\n");
}

/* --- Binding management -------------------------------------------------- */

void
setbinding(uint16_t mod, enum swm_binding_type type, uint32_t val,
    uint32_t flags, enum swm_actionid aid, int num, const char *spawn_name)
{
	struct swm_binding		*bp;

	if (spawn_name != NULL) {
		DNPRINTF(SWM_D_KEY, "enter %s [%s]\n", actions[aid].name,
		    spawn_name);
	}

	/* Unbind any existing. Loop is to handle SWM_MOD_ANY. */
	while ((bp = binding_lookup(mod, type, val)))
		binding_remove(bp);

	if (aid != FN_INVALID)
		binding_insert(mod, type, val, flags, aid, num, spawn_name);

	DNPRINTF(SWM_D_KEY, "leave\n");
}

void
update_modkey(uint16_t mod)
{
	struct swm_binding		*bp;
	struct swm_binding		**affected;
	int				 count, dropped, i;

	/*
	 * Modifying bp->mod in-place corrupts the RB tree because mod is
	 * part of the comparison key.  Collect affected bindings, remove
	 * them, update mod, and reinsert.
	 */
	count = 0;
	RB_FOREACH(bp, swm_binding_tree, &bindings)
		if (bp->mod & mod_key)
			count++;

	if (count > 0) {
		affected = reallocarray(NULL, count, sizeof(*affected));
		if (affected == NULL)
			err(1, "update_modkey: reallocarray");

		i = 0;
		RB_FOREACH(bp, swm_binding_tree, &bindings)
			if (bp->mod & mod_key)
				affected[i++] = bp;

		for (i = 0; i < count; i++) {
			RB_REMOVE(swm_binding_tree, &bindings, affected[i]);
			affected[i]->mod = (affected[i]->mod & ~mod_key) | mod;
		}
		/*
		 * A new modkey that is itself a modifier a binding also
		 * holds (modkey = Control and MOD+Ctrl+1) folds two bindings
		 * into one key: the first in the tree's order keeps it, the
		 * plain MOD one, and the other is dropped and said.
		 */
		dropped = 0;
		for (i = 0; i < count; i++) {
			if (RB_INSERT(swm_binding_tree, &bindings,
			    affected[i]) == NULL)
				continue;
			free(affected[i]->spawn_name);
			free(affected[i]);
			dropped++;
		}
		if (dropped > 0)
			warnx("modkey: %d binding%s held the new modkey too "
			    "and fold into others on the same keys; dropped",
			    dropped, dropped > 1 ? "s" : "");
		free(affected);
	}

	mod_key = mod;
}

/* --- Binding parser ------------------------------------------------------ */

/*
 * Parse a binding string like "MOD+Shift+Return" into modifier mask,
 * binding type, and keysym/button value.
 *
 * Uses SWM_MOD_* constants (same numeric values as XCB_MOD_MASK_*).
 * Key name → keysym resolution is delegated to get_string_keysym(),
 * which the backend provides.
 */

/* get_string_keysym — prototype now in swm_internal.h */

int
parsebinding(const char *bindstr, uint16_t *mod, enum swm_binding_type *type,
    uint32_t *val, uint32_t *flags, char **emsg)
{
	char			*str, *cp, *name;
	uint32_t		ks;

	DNPRINTF(SWM_D_KEY, "enter [%s]\n", bindstr);
	if (mod == NULL || val == NULL) {
		DNPRINTF(SWM_D_KEY, "no mod or key vars\n");
		return (1);
	}
	if (bindstr == NULL || strlen(bindstr) == 0) {
		DNPRINTF(SWM_D_KEY, "no bindstr\n");
		return (1);
	}

	if ((cp = str = strdup(bindstr)) == NULL)
		err(1, "parsebinding: strdup");

	*val = SWM_NO_SYMBOL;
	*mod = 0;
	*flags = 0;
	*type = KEYBIND;
	while ((name = strsep(&cp, SWM_KEY_WS)) != NULL) {
		DNPRINTF(SWM_D_KEY, "entry [%s]\n", name);
		if (cp)
			cp += (long)strspn(cp, SWM_KEY_WS);
		if (strncasecmp(name, "MOD", SWM_MODNAME_SIZE) == 0)
			*mod |= mod_key;
		else if (strncasecmp(name, "Mod1", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_1;
		else if (strncasecmp(name, "Mod2", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_2;
		else if (strncmp(name, "Mod3", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_3;
		else if (strncmp(name, "Mod4", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_4;
		else if (strncmp(name, "Mod5", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_5;
		else if (strncasecmp(name, "SHIFT", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_SHIFT;
		else if (strncasecmp(name, "CONTROL", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_CONTROL;
		else if (strncasecmp(name, "ANYMOD", SWM_MODNAME_SIZE) == 0)
			*mod |= SWM_MOD_ANY;
		else if (strncasecmp(name, "REPLAY", SWM_MODNAME_SIZE) == 0)
			*flags |= BINDING_F_REPLAY;
		else if (sscanf(name, "Button%u", val) == 1) {
			DNPRINTF(SWM_D_KEY, "button %u\n", *val);
			*type = BTNBIND;
			if (*val > 255 || *val == 0) {
				DNPRINTF(SWM_D_KEY, "invalid btn %u\n", *val);
				ALLOCSTR(emsg, "invalid button: %s", name);
				free(str);
				return (1);
			}
		} else {
			if ((ks = get_string_keysym(name)) == SWM_NO_SYMBOL) {
				ALLOCSTR(emsg, "invalid key: %s", name);
				free(str);
				return (1);
			}

			*val = ks;
		}
	}

	/* If ANYMOD was specified, ignore the rest. */
	if (*mod & SWM_MOD_ANY)
		*mod = SWM_MOD_ANY;

	free(str);
	DNPRINTF(SWM_D_KEY, "leave\n");
	return (0);
}

/*
 * The inverse of parsebinding(): bp's chord as a config writes it, for F1
 * -- the modkey MOD, then Shift, Control, any other ModN, the key's name
 * (get_keysym_string, the backend's) or ButtonN, each joined by "+"; ANYMOD
 * for any modifier, REPLAY for its flag.  0, or -1 with buf empty when the
 * key has no name or the chord does not fit.
 */
int
binding_chord(const struct swm_binding *bp, char *buf, size_t len)
{
	static const struct {
		uint16_t	 mask;
		const char	*name;
	} mods[] = {
		{ SWM_MOD_SHIFT, "Shift" }, { SWM_MOD_CONTROL, "Control" },
		{ SWM_MOD_1, "Mod1" }, { SWM_MOD_2, "Mod2" },
		{ SWM_MOD_3, "Mod3" }, { SWM_MOD_4, "Mod4" },
		{ SWM_MOD_5, "Mod5" },
	};
	char		 key[64];
	uint16_t	 mod = bp->mod;
	size_t		 i;

	if (len == 0)
		return (-1);
	buf[0] = '\0';
	if (bp->flags & BINDING_F_REPLAY)
		(void)strlcat(buf, "REPLAY+", len);
	if (mod == SWM_MOD_ANY)
		(void)strlcat(buf, "ANYMOD+", len);
	else {
		if (mod_key != 0 && (mod & mod_key) == mod_key) {
			(void)strlcat(buf, "MOD+", len);
			mod &= (uint16_t)~mod_key;
		}
		for (i = 0; i < sizeof(mods) / sizeof(mods[0]); i++)
			if (mod & mods[i].mask) {
				(void)strlcat(buf, mods[i].name, len);
				(void)strlcat(buf, "+", len);
			}
	}
	if (bp->type == BTNBIND)
		(void)snprintf(key, sizeof(key), "Button%u", bp->value);
	else if (get_keysym_string(bp->value, key, sizeof(key)) != 0) {
		buf[0] = '\0';
		return (-1);
	}
	if (strlcat(buf, key, len) >= len) {
		buf[0] = '\0';
		return (-1);
	}
	return (0);
}

/* --- Config interface ---------------------------------------------------- */

int
setconfbinding(uint8_t asop, const char *selector, const char *value, int flags,
    char **emsg)
{
	uint32_t		keybtn, opts;
	uint16_t		mod;
	enum swm_actionid	aid;
	int			num;
	enum swm_binding_type	type;

	/* Suppress warning. */
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	DNPRINTF(SWM_D_KEY, "selector: [%s], value: [%s]\n", selector, value);
	if (selector == NULL || strlen(selector) == 0) {
		DNPRINTF(SWM_D_KEY, "unbind %s\n", value);
		if (parsebinding(value, &mod, &type, &keybtn, &opts,
		    emsg) == 0) {
			setbinding(mod, type, keybtn, opts, FN_INVALID, 0,
			    NULL);
			return (0);
		} else
			return (1);
	}
	/* search by key function name */
	for (aid = 0; aid < FN_INVALID; aid++) {
		/* Special handling for actions with a number e.g. "ws_%d". */
		if (strstr(actions[aid].name, "%d")) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
			if (sscanf(selector, actions[aid].name, &num) == 1) {
#pragma GCC diagnostic pop
				DNPRINTF(SWM_D_KEY, "%s: match action\n",
				    selector);
				if (num < 1) {
					ALLOCSTR(emsg, "invalid binding "
					    "index: %d", num);
					return (1);
				}
				if (parsebinding(value, &mod, &type, &keybtn,
				    &opts, emsg) == 0) {
					setbinding(mod, type, keybtn, opts, aid,
					    num, NULL);
					return (0);
				} else
					return (1);
			}
			continue;
		}
		if (strncasecmp(selector, actions[aid].name,
		    SWM_FUNCNAME_LEN) == 0) {
			DNPRINTF(SWM_D_KEY, "%s: match action\n", selector);
			if (parsebinding(value, &mod, &type, &keybtn, &opts,
			    emsg) == 0) {
				setbinding(mod, type, keybtn, opts, aid, 0,
				    NULL);
				return (0);
			} else
				return (1);
		}
	}
	/* search by custom spawn name */
	if (spawn_find(selector) != NULL) {
		DNPRINTF(SWM_D_KEY, "%s: match spawn\n", selector);
		if (parsebinding(value, &mod, &type, &keybtn, &opts,
		    emsg) == 0) {
			setbinding(mod, type, keybtn, opts, FN_SPAWN_CUSTOM,
			    0, selector);
			return (0);
		} else
			return (1);
	}
	DNPRINTF(SWM_D_KEY, "no match\n");
	ALLOCSTR(emsg, "invalid action: %s", selector);
	return (1);
}

/* --- Default bindings ---------------------------------------------------- */

#define MOD	mod_key
#define MODSHIFT (mod_key | SWM_MOD_SHIFT)
#define MODCTRL (mod_key | SWM_MOD_CONTROL)
#define MODCTRLSHIFT (mod_key | SWM_MOD_CONTROL | SWM_MOD_SHIFT)

void
setup_keybindings(void)
{
#define BINDKEY(m, k, a)	setbinding(m, KEYBIND, k, 0, a, 0, NULL)
#define BINDKEYN(m, k, a, n)	setbinding(m, KEYBIND, k, 0, a, n, NULL)
#define BINDKEYSPAWN(m, k, s)	setbinding(m, KEYBIND, k, 0, FN_SPAWN_CUSTOM, 0, s)
	BINDKEY(MOD,		SWM_XK_grave,		FN_FOCUS_FREE);
	BINDKEY(MODSHIFT,	SWM_XK_grave,		FN_FREE_TOGGLE);
	BINDKEY(MOD,		SWM_XK_b,		FN_BAR_TOGGLE);
	BINDKEY(MODSHIFT,	SWM_XK_b,		FN_BAR_TOGGLE_WS);
	BINDKEY(MOD,		SWM_XK_v,		FN_BUTTON2);
	BINDKEY(MOD,		SWM_XK_backslash,	FN_CENTER_LAYOUT);
	BINDKEY(MOD,		SWM_XK_space,		FN_CYCLE_LAYOUT);
	BINDKEY(MODSHIFT,	SWM_XK_backslash,	FN_FLIP_LAYOUT);
	BINDKEY(MOD,		SWM_XK_t,		FN_FLOAT_TOGGLE);
	BINDKEY(MODSHIFT,	SWM_XK_t,		FN_BELOW_TOGGLE);
	BINDKEY(MOD,		SWM_XK_m,		FN_FOCUS_MAIN);
	BINDKEY(MOD,		SWM_XK_j,		FN_FOCUS_NEXT);
	BINDKEY(MOD,		SWM_XK_Tab,		FN_FOCUS_NEXT);
	BINDKEY(MOD,		SWM_XK_k,		FN_FOCUS_PREV);
	BINDKEY(MODSHIFT,	SWM_XK_Tab,		FN_FOCUS_PREV);
	BINDKEY(MODSHIFT,	SWM_XK_a,		FN_FOCUS_PRIOR);
	BINDKEY(MOD,		SWM_XK_u,		FN_FOCUS_URGENT);
	BINDKEY(MODSHIFT,	SWM_XK_e,		FN_FULLSCREEN_TOGGLE);
	BINDKEY(MOD,		SWM_XK_e,		FN_MAXIMIZE_TOGGLE);
	BINDKEY(MODSHIFT,	SWM_XK_equal,		FN_HEIGHT_GROW);
	BINDKEY(MODSHIFT,	SWM_XK_minus,		FN_HEIGHT_SHRINK);
	BINDKEY(MOD,		SWM_XK_w,		FN_ICONIFY);
	BINDKEY(MOD,		SWM_XK_h,		FN_MASTER_SHRINK);
	BINDKEY(MOD,		SWM_XK_l,		FN_MASTER_GROW);
	BINDKEY(MOD,		SWM_XK_comma,		FN_MASTER_ADD);
	BINDKEY(MOD,		SWM_XK_period,		FN_MASTER_DEL);
	BINDKEY(MODSHIFT,	SWM_XK_bracketright,	FN_MOVE_DOWN);
	BINDKEY(MOD,		SWM_XK_bracketleft,	FN_MOVE_LEFT);
	BINDKEY(MOD,		SWM_XK_bracketright,	FN_MOVE_RIGHT);
	BINDKEY(MODSHIFT,	SWM_XK_bracketleft,	FN_MOVE_UP);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_End,		FN_MVRG_N,	1);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Down,	FN_MVRG_N,	2);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Next,	FN_MVRG_N,	3);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Left,	FN_MVRG_N,	4);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Begin,	FN_MVRG_N,	5);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Right,	FN_MVRG_N,	6);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Home,	FN_MVRG_N,	7);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Up,		FN_MVRG_N,	8);
	BINDKEYN(MODSHIFT,	SWM_XK_KP_Prior,	FN_MVRG_N,	9);
	BINDKEYN(MODSHIFT,	SWM_XK_1,		FN_MVWS_N,	1);
	BINDKEYN(MODSHIFT,	SWM_XK_2,		FN_MVWS_N,	2);
	BINDKEYN(MODSHIFT,	SWM_XK_3,		FN_MVWS_N,	3);
	BINDKEYN(MODSHIFT,	SWM_XK_4,		FN_MVWS_N,	4);
	BINDKEYN(MODSHIFT,	SWM_XK_5,		FN_MVWS_N,	5);
	BINDKEYN(MODSHIFT,	SWM_XK_6,		FN_MVWS_N,	6);
	BINDKEYN(MODSHIFT,	SWM_XK_7,		FN_MVWS_N,	7);
	BINDKEYN(MODSHIFT,	SWM_XK_8,		FN_MVWS_N,	8);
	BINDKEYN(MODSHIFT,	SWM_XK_9,		FN_MVWS_N,	9);
	BINDKEYN(MODSHIFT,	SWM_XK_0,		FN_MVWS_N,	10);
	BINDKEYN(MODSHIFT,	SWM_XK_F1,		FN_MVWS_N,	11);
	BINDKEYN(MODSHIFT,	SWM_XK_F2,		FN_MVWS_N,	12);
	BINDKEYN(MODSHIFT,	SWM_XK_F3,		FN_MVWS_N,	13);
	BINDKEYN(MODSHIFT,	SWM_XK_F4,		FN_MVWS_N,	14);
	BINDKEYN(MODSHIFT,	SWM_XK_F5,		FN_MVWS_N,	15);
	BINDKEYN(MODSHIFT,	SWM_XK_F6,		FN_MVWS_N,	16);
	BINDKEYN(MODSHIFT,	SWM_XK_F7,		FN_MVWS_N,	17);
	BINDKEYN(MODSHIFT,	SWM_XK_F8,		FN_MVWS_N,	18);
	BINDKEYN(MODSHIFT,	SWM_XK_F9,		FN_MVWS_N,	19);
	BINDKEYN(MODSHIFT,	SWM_XK_F10,		FN_MVWS_N,	20);
	BINDKEYN(MODSHIFT,	SWM_XK_F11,		FN_MVWS_N,	21);
	BINDKEYN(MODSHIFT,	SWM_XK_F12,		FN_MVWS_N,	22);
	/*
	 * Workspaces 11..22 on the number row as well: MOD+Ctrl switches,
	 * MOD+Ctrl+Shift moves a window.  The dom0 gives MOD+F1..F12 to
	 * its panels; this row is where 11..22 live there.  Not the F-row
	 * with Ctrl: with modkey = Mod1 that is Ctrl+Alt+Fn, the VT switch.
	 */
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_1,		FN_MVWS_N,	11);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_2,		FN_MVWS_N,	12);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_3,		FN_MVWS_N,	13);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_4,		FN_MVWS_N,	14);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_5,		FN_MVWS_N,	15);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_6,		FN_MVWS_N,	16);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_7,		FN_MVWS_N,	17);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_8,		FN_MVWS_N,	18);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_9,		FN_MVWS_N,	19);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_0,		FN_MVWS_N,	20);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_minus,		FN_MVWS_N,	21);
	BINDKEYN(MODCTRLSHIFT,	SWM_XK_equal,		FN_MVWS_N,	22);
	BINDKEY(MODSHIFT,	SWM_XK_slash,		FN_NAME_WORKSPACE);
	BINDKEY(MODSHIFT,	SWM_XK_q,		FN_QUIT);
	BINDKEY(MOD,		SWM_XK_r,		FN_RAISE);
	BINDKEY(MODSHIFT,	SWM_XK_r,		FN_RAISE_TOGGLE);
	BINDKEY(MOD,		SWM_XK_q,		FN_RESTART);
	BINDKEYN(MOD,		SWM_XK_KP_End,		FN_RG_N,	1);
	BINDKEYN(MOD,		SWM_XK_KP_Down,	FN_RG_N,	2);
	BINDKEYN(MOD,		SWM_XK_KP_Next,	FN_RG_N,	3);
	BINDKEYN(MOD,		SWM_XK_KP_Left,	FN_RG_N,	4);
	BINDKEYN(MOD,		SWM_XK_KP_Begin,	FN_RG_N,	5);
	BINDKEYN(MOD,		SWM_XK_KP_Right,	FN_RG_N,	6);
	BINDKEYN(MOD,		SWM_XK_KP_Home,	FN_RG_N,	7);
	BINDKEYN(MOD,		SWM_XK_KP_Up,		FN_RG_N,	8);
	BINDKEYN(MOD,		SWM_XK_KP_Prior,	FN_RG_N,	9);
	BINDKEY(MODSHIFT,	SWM_XK_Right,		FN_RG_NEXT);
	BINDKEY(MODSHIFT,	SWM_XK_Left,		FN_RG_PREV);
	BINDKEY(MOD,		SWM_XK_f,		FN_SEARCH_WIN);
	BINDKEY(MOD,		SWM_XK_slash,		FN_SEARCH_WORKSPACE);
	BINDKEYSPAWN(MODSHIFT,	SWM_XK_i,		"initscr");
	BINDKEYSPAWN(MODSHIFT,	SWM_XK_Delete,		"lock");
	BINDKEYSPAWN(MOD,	SWM_XK_p,		"menu");
	BINDKEY(MODSHIFT,	SWM_XK_p,		FN_DISPOSABLE);
	BINDKEY(MODSHIFT,	SWM_XK_o,		FN_OPEN_HERE);
	BINDKEY(MODSHIFT,	SWM_XK_g,		FN_SAVE_OUT);
	BINDKEY(MODSHIFT,	SWM_XK_c,		FN_COPY_OUT);
	BINDKEY(MODSHIFT,	SWM_XK_u,		FN_CTL_CLIENTS);
	BINDKEY(MODSHIFT,	SWM_XK_f,		FN_CTL_REVOKE);
	BINDKEYSPAWN(MOD,	SWM_XK_s,		"screenshot_all");
	BINDKEYSPAWN(MODSHIFT,	SWM_XK_s,		"screenshot_wind");
	BINDKEYSPAWN(MODSHIFT,	SWM_XK_Return,		"term");
	BINDKEY(MODSHIFT,	SWM_XK_comma,		FN_STACK_INC);
	BINDKEY(MODSHIFT,	SWM_XK_period,		FN_STACK_DEC);
	BINDKEY(MODSHIFT,	SWM_XK_space,		FN_STACK_RESET);
	BINDKEY(MOD,		SWM_XK_Return,		FN_SWAP_MAIN);
	BINDKEY(MODSHIFT,	SWM_XK_j,		FN_SWAP_NEXT);
	BINDKEY(MODSHIFT,	SWM_XK_k,		FN_SWAP_PREV);
	BINDKEY(MODSHIFT,	SWM_XK_w,		FN_UNICONIFY);
	BINDKEY(MODSHIFT,	SWM_XK_v,		FN_VERSION);
	BINDKEY(MOD,		SWM_XK_equal,		FN_WIDTH_GROW);
	BINDKEY(MOD,		SWM_XK_minus,		FN_WIDTH_SHRINK);
	BINDKEY(MOD,		SWM_XK_x,		FN_WIND_DEL);
	BINDKEY(MODSHIFT,	SWM_XK_x,		FN_WIND_KILL);
	BINDKEYN(MOD,		SWM_XK_1,		FN_WS_N,	1);
	BINDKEYN(MOD,		SWM_XK_2,		FN_WS_N,	2);
	BINDKEYN(MOD,		SWM_XK_3,		FN_WS_N,	3);
	BINDKEYN(MOD,		SWM_XK_4,		FN_WS_N,	4);
	BINDKEYN(MOD,		SWM_XK_5,		FN_WS_N,	5);
	BINDKEYN(MOD,		SWM_XK_6,		FN_WS_N,	6);
	BINDKEYN(MOD,		SWM_XK_7,		FN_WS_N,	7);
	BINDKEYN(MOD,		SWM_XK_8,		FN_WS_N,	8);
	BINDKEYN(MOD,		SWM_XK_9,		FN_WS_N,	9);
	BINDKEYN(MOD,		SWM_XK_0,		FN_WS_N,	10);
	BINDKEYN(MOD,		SWM_XK_F1,		FN_WS_N,	11);
	BINDKEYN(MOD,		SWM_XK_F2,		FN_WS_N,	12);
	BINDKEYN(MOD,		SWM_XK_F3,		FN_WS_N,	13);
	BINDKEYN(MOD,		SWM_XK_F4,		FN_WS_N,	14);
	BINDKEYN(MOD,		SWM_XK_F5,		FN_WS_N,	15);
	BINDKEYN(MOD,		SWM_XK_F6,		FN_WS_N,	16);
	BINDKEYN(MOD,		SWM_XK_F7,		FN_WS_N,	17);
	BINDKEYN(MOD,		SWM_XK_F8,		FN_WS_N,	18);
	BINDKEYN(MOD,		SWM_XK_F9,		FN_WS_N,	19);
	BINDKEYN(MOD,		SWM_XK_F10,		FN_WS_N,	20);
	BINDKEYN(MOD,		SWM_XK_F11,		FN_WS_N,	21);
	BINDKEYN(MOD,		SWM_XK_F12,		FN_WS_N,	22);
	BINDKEYN(MODCTRL,	SWM_XK_1,		FN_WS_N,	11);
	BINDKEYN(MODCTRL,	SWM_XK_2,		FN_WS_N,	12);
	BINDKEYN(MODCTRL,	SWM_XK_3,		FN_WS_N,	13);
	BINDKEYN(MODCTRL,	SWM_XK_4,		FN_WS_N,	14);
	BINDKEYN(MODCTRL,	SWM_XK_5,		FN_WS_N,	15);
	BINDKEYN(MODCTRL,	SWM_XK_6,		FN_WS_N,	16);
	BINDKEYN(MODCTRL,	SWM_XK_7,		FN_WS_N,	17);
	BINDKEYN(MODCTRL,	SWM_XK_8,		FN_WS_N,	18);
	BINDKEYN(MODCTRL,	SWM_XK_9,		FN_WS_N,	19);
	BINDKEYN(MODCTRL,	SWM_XK_0,		FN_WS_N,	20);
	BINDKEYN(MODCTRL,	SWM_XK_minus,		FN_WS_N,	21);
	BINDKEYN(MODCTRL,	SWM_XK_equal,		FN_WS_N,	22);
	BINDKEY(MOD,		SWM_XK_Right,		FN_WS_NEXT);
	BINDKEY(MOD,		SWM_XK_Left,		FN_WS_PREV);
	BINDKEY(MOD,		SWM_XK_Up,		FN_WS_NEXT_ALL);
	BINDKEY(MOD,		SWM_XK_Down,		FN_WS_PREV_ALL);
	BINDKEY(MODSHIFT,	SWM_XK_Up,		FN_WS_NEXT_MOVE);
	BINDKEY(MODSHIFT,	SWM_XK_Down,		FN_WS_PREV_MOVE);
	BINDKEY(MOD,		SWM_XK_a,		FN_WS_PRIOR);
	if (swm_debug) {
		BINDKEY(MOD,		SWM_XK_d,	FN_DEBUG_TOGGLE);
		BINDKEY(MODSHIFT,	SWM_XK_d,	FN_DUMPWINS);
	}
#undef BINDKEY
#undef BINDKEYN
#undef BINDKEYSPAWN
}

void
setup_btnbindings(void)
{
	setbinding(SWM_MOD_ANY, BTNBIND, SWM_BUTTON_1, BINDING_F_REPLAY,
	    FN_FOCUS, 0, NULL);
	setbinding(MOD, BTNBIND, SWM_BUTTON_3, 0, FN_RESIZE, 0, NULL);
	setbinding(MODSHIFT, BTNBIND, SWM_BUTTON_3, 0, FN_RESIZE_CENTERED,
	    0, NULL);
	setbinding(MOD, BTNBIND, SWM_BUTTON_1, 0, FN_MOVE, 0, NULL);
}

void
clear_bindings(void)
{
	struct swm_binding	*bp;

	while ((bp = RB_ROOT(&bindings)))
		binding_remove(bp);
}

void
clear_keybindings(void)
{
	struct swm_binding	*bp, *bptmp;

	RB_FOREACH_SAFE(bp, swm_binding_tree, &bindings, bptmp) {
		if (bp->type != KEYBIND)
			continue;
		binding_remove(bp);
	}
}

#undef MODSHIFT
#undef MOD
