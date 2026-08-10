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
 * Human input device handling for the X11 backend.
 *
 * Key/button grabs, numlock mask detection, keypress/buttonpress
 * event handling, and action dispatch.
 *
 * Extracted from spectrwm.c:
 *
 * - updatenumlockmask()    detect numlock modifier
 * - get_keysym_keycode()   keysym -> keycode via keyboard mapping
 * - update_keycodes()      resolve cancel_key keysym to keycode
 * - button_has_binding()   check if a button has any binding
 * - grab_buttons_win()     grab buttons on a specific window
 * - grabkeys()             grab all bound keys on a root window
 * - grabbuttons()          grab all bound buttons
 * - center_pointer()       warp the pointer to the focused win/region
 * - keyrepeating()         peek the next event to detect X auto-repeat
 * - keybindreleased()      did releasing this key end a bound key-chord
 *
 * Event handlers:
 * - keypress()             XCB_KEY_PRESS -> binding lookup + dispatch
 * - keyrelease()           XCB_KEY_RELEASE -> replay/unfreeze
 * - buttonpress()          XCB_BUTTON_PRESS -> binding lookup + dispatch
 * - buttonrelease()        XCB_BUTTON_RELEASE -> replay/unfreeze
 *
 * The dispatch pattern:
 *   1. keypress() translates keycode -> keysym via xcb_key_symbols
 *   2. Calls binding_lookup() (libswm) to find the matching binding
 *   3. Dispatches to the action handler via action_funcs[binding->action]
 *
 * button_has_binding(), center_pointer() and keybindreleased() are not
 * called from anywhere in this file (their callers -- xinput2 raw
 * filtering, the various focus/move/resize actions, and interactive
 * move/resize loops respectively -- live in files not yet extracted),
 * so they are external linkage + declared in x11.h rather than static,
 * matching how the rest of this backend exposes leaf helpers ahead of
 * their callers landing.
 */

#include "x11.h"

#include <X11/keysym.h>

/* --- Externs from libswm ------------------------------------------------- */

extern int		workspace_limit;
extern bool		warp_pointer;

/*
 * --- Pending externs -------------------------------------------------
 *
 * Used below but implemented in backend files not yet extracted from
 * spectrwm.c.  Declared here (matching the extern-per-file-that-needs-it
 * convention x11_randr.c already uses for this exact situation) so this
 * file is a valid, self-contained translation unit.  Drop each line
 * once its owning file lands the real prototype in x11.h.
 */

/* get_next_event, put_back_event, spawn_custom: prototyped in x11.h */

/* --- X11-specific macros ------------------------------------------------- */

/*
 * Strip modifier state down to the bits that matter for binding
 * comparison, and remove numlock.
 */
#define CLEANMASK(mask)		((mask) & (XCB_KEY_BUT_MASK_SHIFT |	\
    XCB_KEY_BUT_MASK_CONTROL | XCB_KEY_BUT_MASK_MOD_1 |		\
    XCB_KEY_BUT_MASK_MOD_2 | XCB_KEY_BUT_MASK_MOD_3 |			\
    XCB_KEY_BUT_MASK_MOD_4 | XCB_KEY_BUT_MASK_MOD_5) & ~(numlockmask))

#define BUTTONMASK		(XCB_EVENT_MASK_BUTTON_PRESS |		\
    XCB_EVENT_MASK_BUTTON_RELEASE)

#define CANCELKEY		XK_Escape

/* See x11.h for the rationale. */
struct swm_binding	*active_binding;

/* --- Action dispatch ----------------------------------------------------- */

/*
 * In spectrwm.c, struct action had a func pointer alongside name/flags/args.
 * In libswm, struct swm_action only stores name/flags/args (keybind.c).
 * The backend provides the function pointers in a parallel array.
 *
 * action_funcs[FN_*] maps each swm_actionid to the backend function
 * that implements it.  The signature matches the x11_action.c /
 * main.c prototypes: (struct swm_screen *, union swm_arg *, int num).
 *
 * Every FN_* has an entry here except FN_SPAWN_CUSTOM, which keypress()/
 * buttonpress() special-case below (it needs bp->spawn_name, which this
 * table has no slot for).  Any future FN_* added to swm_internal.h's
 * enum without a corresponding entry here is NULL and silently skipped.
 */
typedef void (*action_func_t)(struct swm_screen *, union swm_arg *, int);

/*
 * ws_n_action: FN_WS_N action wrapper.
 *
 * spectrwm.c's switchws() took the struct binding directly and read
 * bp->num for the target workspace.  The backend's action_func_t only
 * carries the resolved binding number through as `num` (keypress() and
 * buttonpress() below pass bp->num as the third argument), so resolve
 * the 1-based workspace number here and hand off to the real switchws()
 * engine in x11_action.c.
 */
static void
ws_n_action(struct swm_screen *s, union swm_arg *args, int num)
{
	struct swm_workspace	*ws;

	(void)args;

	if ((ws = get_workspace(s, num - 1)) == NULL)
		return;

	switchws(s, ws, false, follow_mode(SWM_FOCUS_TYPE_WORKSPACE));
}

static action_func_t action_funcs[FN_INVALID + 1] = {
	[FN_FOCUS_FREE]		= focus,
	[FN_FREE_TOGGLE]	= free_toggle,
	[FN_BAR_TOGGLE]		= bar_toggle,
	[FN_BAR_TOGGLE_WS]	= bar_toggle,
	[FN_BUTTON2]		= pressbutton,
	[FN_CENTER_LAYOUT]	= stack_config,
	[FN_CYCLE_LAYOUT]	= switchlayout,
	[FN_FLIP_LAYOUT]	= stack_config,
	[FN_FLOAT_TOGGLE]	= floating_toggle,
	[FN_BELOW_TOGGLE]	= below_toggle,
	[FN_FOCUS]		= focus_pointer,
	[FN_FOCUS_MAIN]		= focus,
	[FN_FOCUS_NEXT]		= focus,
	[FN_FOCUS_PREV]		= focus,
	[FN_FOCUS_PRIOR]	= focus,
	[FN_FOCUS_URGENT]	= focus,
	[FN_FULLSCREEN_TOGGLE]	= fullscreen_toggle,
	[FN_MAXIMIZE_TOGGLE]	= maximize_toggle,
	[FN_HEIGHT_GROW]	= resize,
	[FN_HEIGHT_SHRINK]	= resize,
	[FN_ICONIFY]		= iconify,
	[FN_LAYOUT_VERTICAL]	= switchlayout,
	[FN_LAYOUT_HORIZONTAL]	= switchlayout,
	[FN_LAYOUT_MAX]		= switchlayout,
	[FN_LAYOUT_FLOATING]	= switchlayout,
	[FN_MASTER_SHRINK]	= stack_config,
	[FN_MASTER_GROW]	= stack_config,
	[FN_MASTER_ADD]		= stack_config,
	[FN_MASTER_DEL]		= stack_config,
	[FN_MOVE]		= move,
	[FN_MOVE_DOWN]		= move,
	[FN_MOVE_LEFT]		= move,
	[FN_MOVE_RIGHT]		= move,
	[FN_MOVE_UP]		= move,
	[FN_MVRG_N]		= send_to_rg,
	[KF_MVRG_NEXT]		= send_to_rg_relative,
	[KF_MVRG_PREV]		= send_to_rg_relative,
	[FN_MVWS_N]		= send_to_ws,
	[FN_NAME_WORKSPACE]	= name_workspace,
	[FN_PRIOR_LAYOUT]	= switchlayout,
	[FN_QUIT]		= quit,
	[FN_RAISE]		= raise_focus,
	[FN_RAISE_TOGGLE]	= raise_toggle,
	[FN_RELOAD]		= reload,
	[FN_RESIZE]		= resize,
	[FN_RESIZE_CENTERED]	= resize,
	[FN_RESTART]		= restart,
	[FN_RESTART_OF_DAY]	= restart,
	[FN_RG_N]		= focusrg,
	[FN_RG_MOVE_NEXT]	= cyclerg,
	[FN_RG_MOVE_PREV]	= cyclerg,
	[FN_RG_NEXT]		= cyclerg,
	[FN_RG_PREV]		= cyclerg,
	[FN_SCREEN_NEXT]	= cyclerg,
	[FN_SCREEN_PREV]	= cyclerg,
	[FN_SEARCH_WIN]		= search_win,
	[FN_SEARCH_WORKSPACE]	= search_workspace,
	[FN_SPAWN_CUSTOM]	= NULL,		/* handled as special case */
	[FN_STACK_BALANCE]	= stack_config,
	[FN_STACK_INC]		= stack_config,
	[FN_STACK_DEC]		= stack_config,
	[FN_STACK_RESET]	= stack_config,
	[FN_SWAP_MAIN]		= swapwin,
	[FN_SWAP_NEXT]		= swapwin,
	[FN_SWAP_PREV]		= swapwin,
	[FN_UNICONIFY]		= uniconify,
	[FN_UNICONIFY_QUICK]	= uniconify_quick,
	[FN_VERSION]		= version,
	[FN_WIDTH_GROW]		= resize,
	[FN_WIDTH_SHRINK]	= resize,
	[FN_WIND_DEL]		= wkill,
	[FN_WIND_KILL]		= wkill,
	[FN_WS_N]		= ws_n_action,
	[FN_WS_EMPTY]		= emptyws,
	[FN_WS_EMPTY_MOVE]	= emptyws,
	[FN_WS_NEXT]		= cyclews,
	[FN_WS_NEXT_ALL]	= cyclews,
	[FN_WS_NEXT_MOVE]	= cyclews,
	[FN_WS_PREV]		= cyclews,
	[FN_WS_PREV_ALL]	= cyclews,
	[FN_WS_PREV_MOVE]	= cyclews,
	[FN_WS_PRIOR]		= priorws,
	[FN_DEBUG_TOGGLE]	= debug_toggle,
	[FN_DUMPWINS]		= dumpwins,
};

/* --- Helpers ------------------------------------------------------------- */

/*
 * update_keycodes: resolve cancel_key keysym to a hardware keycode.
 *
 * Falls back to CANCELKEY (Escape) if the configured keysym has no
 * mapping in the current keyboard layout.
 */
static xcb_keycode_t	get_keysym_keycode(xcb_keysym_t);

static void
update_keycodes(void)
{
	if ((cancel_keycode = get_keysym_keycode(cancel_key)) == XCB_NO_SYMBOL)
		cancel_keycode = get_keysym_keycode(CANCELKEY);
}

/*
 * fake_keypress: send a synthetic key press+release pair to a window.
 * Used by SWM_Q_XTERM_FONTADJ to reset xterm font sizes.
 */
void
fake_keypress(struct swm_win *win, xcb_keysym_t keysym, uint16_t modifiers)
{
	struct x11_win			*xw;
	xcb_key_press_event_t		event;
	xcb_keycode_t			*keycode;

	if (win == NULL)
		return;

	xw = X11_WIN(win);
	keycode = xcb_key_symbols_get_keycode(syms, keysym);
	if (keycode == NULL)
		return;

	DNPRINTF(SWM_D_MISC, "win %#x, keycode %u\n",
	    (unsigned)xw->id, *keycode);

	bzero(&event, sizeof(event));
	event.event = xw->id;
	event.root = X11_SCREEN(win->s)->root;
	event.child = XCB_WINDOW_NONE;
	event.time = XCB_CURRENT_TIME;
	event.event_x = X(win);
	event.event_y = Y(win);
	event.root_x = 1;
	event.root_y = 1;
	event.same_screen = 1;
	event.detail = *keycode;
	event.state = modifiers;

	event.response_type = XCB_KEY_PRESS;
	xcb_send_event(conn, 1, xw->id,
	    XCB_EVENT_MASK_KEY_PRESS, (const char *)&event);

	event.response_type = XCB_KEY_RELEASE;
	xcb_send_event(conn, 1, xw->id,
	    XCB_EVENT_MASK_KEY_RELEASE, (const char *)&event);

	free(keycode);
}

/*
 * updatenumlockmask: query the X server for the modifier mask that
 * corresponds to Num_Lock.  Called before grab operations so that
 * CLEANMASK can strip numlock from event state.
 */
void
updatenumlockmask(void)
{
	unsigned int				i, j;
	xcb_get_modifier_mapping_reply_t	*modmap_r;
	xcb_keycode_t				*modmap, kc, *keycode;

	numlockmask = 0;

	modmap_r = xcb_get_modifier_mapping_reply(conn,
	    xcb_get_modifier_mapping(conn),
	    NULL);
	if (modmap_r) {
		modmap = xcb_get_modifier_mapping_keycodes(modmap_r);
		for (i = 0; i < 8; i++) {
			for (j = 0; j < modmap_r->keycodes_per_modifier;
			    j++) {
				kc = modmap[i *
				    modmap_r->keycodes_per_modifier + j];
				keycode = xcb_key_symbols_get_keycode(syms,
				    XK_Num_Lock);
				if (keycode) {
					if (kc == *keycode)
						numlockmask = (1 << i);
					free(keycode);
				}
			}
		}
		free(modmap_r);
	}
	DNPRINTF(SWM_D_MISC, "numlockmask: %#x\n", numlockmask);
}

/*
 * get_keysym_keycode: convert a keysym to the first matching keycode
 * by scanning the full keyboard mapping across all columns.
 *
 * Returns XCB_NO_SYMBOL if no keycode produces the given keysym.
 */
static xcb_keycode_t
get_keysym_keycode(xcb_keysym_t ks)
{
	const xcb_setup_t			*s;
	xcb_get_keyboard_mapping_reply_t	*kmr;
	int					col;
	xcb_keycode_t				kc, min, max;

	s = xcb_get_setup(conn);
	min = s->min_keycode;
	max = s->max_keycode;

	kmr = xcb_get_keyboard_mapping_reply(conn,
	    xcb_get_keyboard_mapping(conn, min, max - min + 1), NULL);
	if (kmr == NULL)
		return (XCB_NO_SYMBOL);

	/* Search for keycode by keysym column. */
	for (col = 0; col < kmr->keysyms_per_keycode; col++) {
		/* Keycodes are unsigned; bail if kc++ wraps to 0. */
		for (kc = min; kc > 0 && kc <= max; kc++) {
			if (xcb_key_symbols_get_keysym(syms, kc, col) == ks) {
				free(kmr);
				return (kc);
			}
		}
	}
	free(kmr);

	return (XCB_NO_SYMBOL);
}

/*
 * button_has_binding: check whether any binding exists for the given
 * button number, regardless of modifier.  Used by xinput2 raw event
 * filtering (not yet extracted -- hence external linkage already).
 */
bool
button_has_binding(uint32_t button)
{
	struct swm_binding	b, *bp;

	b.type = BTNBIND;
	b.value = button;
	b.mod = 0;

	bp = RB_NFIND(swm_binding_tree, &bindings, &b);

	return (bp && bp->type == BTNBIND && bp->value == button);
}

/*
 * grab_buttons_win: install button grabs for all button bindings on a
 * single window.  Handles modifier permutations (numlock, capslock).
 */
void
grab_buttons_win(xcb_window_t win)
{
	struct swm_binding	*bp;
	int			i;
	uint16_t		modifiers[4];

	if (win == XCB_WINDOW_NONE)
		return;

	modifiers[0] = 0;
	modifiers[1] = numlockmask;
	modifiers[2] = XCB_MOD_MASK_LOCK;
	modifiers[3] = numlockmask | XCB_MOD_MASK_LOCK;

	xcb_ungrab_button(conn, XCB_BUTTON_INDEX_ANY, win, XCB_MOD_MASK_ANY);
	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		if (bp->type != BTNBIND)
			continue;

		if (xinput2_raw && bp->flags & BINDING_F_REPLAY)
			continue;

		/* Skip bindings with invalid workspaces. */
		if ((bp->action == FN_WS_N || bp->action == FN_MVWS_N) &&
		    bp->num > workspace_limit)
			continue;

		if (bp->mod == XCB_MOD_MASK_ANY) {
			/* All modifiers are grabbed in one pass. */
			DNPRINTF(SWM_D_MOUSE, "grab btn: %u, modmask: %d, "
			    "win: %#x\n", bp->value, bp->mod, win);
			xcb_grab_button(conn, 0, win,
			    BUTTONMASK, XCB_GRAB_MODE_SYNC,
			    XCB_GRAB_MODE_ASYNC, XCB_WINDOW_NONE,
			    XCB_CURSOR_NONE, bp->value, bp->mod);
		} else {
			/* Need to grab each modifier permutation. */
			for (i = 0; i < LENGTH(modifiers); ++i) {
				DNPRINTF(SWM_D_MOUSE, "grab btn: %u, "
				    "modmask: %u\n", bp->value,
				    bp->mod | modifiers[i]);
				xcb_grab_button(conn, 0, win, BUTTONMASK,
				    XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC,
				    XCB_WINDOW_NONE, XCB_CURSOR_NONE,
				    bp->value, bp->mod | modifiers[i]);
			}
		}
	}
}

/* --- Key/Button grab ----------------------------------------------------- */

/*
 * grabkeys: install key grabs for all key bindings on the root window
 * of the given screen.  Called on startup, config reload, and mapping
 * changes.
 */
void
grabkeys(struct swm_screen *s)
{
	struct swm_binding	*bp;
	int			j;
	uint16_t		modifiers[4];
	xcb_keycode_t		keycode;
	xcb_window_t		root;

	DNPRINTF(SWM_D_MISC, "begin\n");
	updatenumlockmask();
	update_keycodes();

	modifiers[0] = 0;
	modifiers[1] = numlockmask;
	modifiers[2] = XCB_MOD_MASK_LOCK;
	modifiers[3] = numlockmask | XCB_MOD_MASK_LOCK;

	if (TAILQ_EMPTY(&s->rl))
		return;

	root = X11_SCREEN(s)->root;

	xcb_ungrab_key(conn, XCB_GRAB_ANY, root, XCB_MOD_MASK_ANY);
	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		if (bp->type != KEYBIND)
			continue;

		/* If there is a catch-all, only bind that. */
		if ((binding_lookup(SWM_MOD_ANY, KEYBIND, bp->value)) &&
		    bp->mod != SWM_MOD_ANY)
			continue;

		/* Skip bindings with invalid workspaces. */
		if (bp->action == FN_WS_N || bp->action == FN_MVWS_N)
			if (bp->num > workspace_limit)
				continue;

		/* Try to get keycode for the grab. */
		keycode = get_keysym_keycode(bp->value);
		if (keycode == XCB_NO_SYMBOL)
			continue;

		if (bp->mod == XCB_MOD_MASK_ANY) {
			/* All modifiers are grabbed in one pass. */
			DNPRINTF(SWM_D_KEY, "key: %u, modmask: %d\n",
			    bp->value, bp->mod);
			xcb_grab_key(conn, 1, root, bp->mod,
			    keycode, XCB_GRAB_MODE_ASYNC,
			    XCB_GRAB_MODE_SYNC);
		} else {
			/* Need to grab each modifier permutation. */
			for (j = 0; j < LENGTH(modifiers); j++) {
				DNPRINTF(SWM_D_KEY, "key: %u, "
				    "modmask: %d\n", bp->value,
				    bp->mod | modifiers[j]);
				xcb_grab_key(conn, 1, root,
				    bp->mod | modifiers[j], keycode,
				    XCB_GRAB_MODE_ASYNC,
				    XCB_GRAB_MODE_SYNC);
			}
		}
	}
	DNPRINTF(SWM_D_MISC, "done\n");
}

/*
 * grabbuttons: install button grabs for the given screen.
 *
 * With xinput2 raw events, grabs go on the root window only.
 * Otherwise, grabs go on each managed client window.
 */
void
grabbuttons(struct swm_screen *s)
{
	struct swm_win	*w;

	DNPRINTF(SWM_D_MOUSE, "begin\n");
	updatenumlockmask();

	if (xinput2_raw)
		grab_buttons_win(X11_SCREEN(s)->root);
	else
		TAILQ_FOREACH(w, &s->managed, manage_entry)
			grab_buttons_win(X11_WIN(w)->id);

	DNPRINTF(SWM_D_MOUSE, "done\n");
}

/* --- Pointer --------------------------------------------------------- */

/*
 * center_pointer: warp the pointer to the center of the focused
 * window, or to the center of the region itself if nothing is
 * focused/mapped there.  No-op unless warp_pointer is enabled.
 */
void
center_pointer(struct swm_region *r)
{
	struct swm_win			*win;
	xcb_window_t			dwinid;
	int				dx, dy;
#ifdef SWM_XCB_HAS_XINPUT
	xcb_input_xi_get_client_pointer_reply_t	*gcpr;
#endif

	if (!warp_pointer || r == NULL)
		return;

	win = r->ws->focus;

	DNPRINTF(SWM_D_EVENT, "win %#lx\n", WINID(win));

	if (win && win->mapped) {
		dwinid = X11_WIN(win)->frame;
		dx = WIDTH(win) / 2;
		dy = HEIGHT(win) / 2;
	} else {
		/* Invisible input-only region window (see new_region()). */
		dwinid = X11_REGION(r)->id;
		dx = WIDTH(r) / 2;
		dy = HEIGHT(r) / 2;
	}

#ifdef SWM_XCB_HAS_XINPUT
	if (xinput2_support) {
		gcpr = xcb_input_xi_get_client_pointer_reply(conn,
		    xcb_input_xi_get_client_pointer(conn, XCB_NONE), NULL);
		if (gcpr) {
			/* XIWarpPointer takes FP1616. */
			xcb_input_xi_warp_pointer(conn, XCB_NONE, dwinid, 0, 0,
			    0, 0, dx << 16, dy << 16, gcpr->deviceid);
			free(gcpr);
		}
	} else {
#endif
		xcb_warp_pointer(conn, XCB_NONE, dwinid, 0, 0, 0, 0, dx, dy);
#ifdef SWM_XCB_HAS_XINPUT
	}
#endif
}

/* --- Event handlers ------------------------------------------------------ */

/*
 * keyrepeating: peek at the next queued event to detect X auto-repeat.
 *
 * X sends a key release immediately followed by a new press with the
 * same keycode/sequence when a key auto-repeats.  The peeked event is
 * put back so the normal event loop still sees and processes it.
 */
static bool
keyrepeating(xcb_key_release_event_t *kre)
{
	xcb_generic_event_t	*evt;

	/* Ensure repeating keypress is finished processing. */
	xcb_aux_sync(conn);

	if ((evt = get_next_event(false))) {
		put_back_event(evt);

		if (XCB_EVENT_RESPONSE_TYPE(evt) == XCB_KEY_PRESS &&
		   kre->sequence == evt->sequence &&
		   kre->detail == ((xcb_key_press_event_t *)evt)->detail)
			return (true);
	}

	return (false);
}

/*
 * keybindreleased: true if releasing this key ends the given bound
 * key-chord, as opposed to X auto-repeat firing another press/release
 * pair while the key is held down.  Used by interactive move/resize
 * loops (not yet extracted -- hence external linkage already).
 */
bool
keybindreleased(struct swm_binding *bp, xcb_key_release_event_t *kre)
{
	if (bp->type == KEYBIND && !keyrepeating(kre) &&
		bp->value == xcb_key_press_lookup_keysym(syms, kre, 0))
		return (true);

	return (false);
}

/*
 * keypress: handle XCB_KEY_PRESS events.
 *
 * Translates the keycode to a keysym, looks up the matching binding
 * in the RB tree, and dispatches to the action function.  The keyboard
 * grab is released as either replay (pass-through) or sync (consumed).
 */
void
keypress(xcb_key_press_event_t *e)
{
	struct swm_action	*ap;
	struct swm_binding	*bp;
	xcb_keysym_t		keysym;
	bool			replay = true;

	event_time = e->time;

	keysym = xcb_key_press_lookup_keysym(syms, e, 0);

	DNPRINTF(SWM_D_EVENT, "keysym: %u, win (x,y): %#x (%d,%d), detail: %u, "
	    "time: %#x, root (x,y): %#x (%d,%d), child: %#x, state: %u, "
	    "cleaned: %u, same_screen: %s\n", keysym, e->event, e->event_x,
	    e->event_y, e->detail, e->time, e->root, e->root_x, e->root_y,
	    e->child, e->state, CLEANMASK(e->state), YESNO(e->same_screen));

	bp = binding_lookup(CLEANMASK(e->state), KEYBIND, keysym);
	if (bp == NULL) {
		/* Look for catch-all. */
		if ((bp = binding_lookup(SWM_MOD_ANY, KEYBIND, keysym)) == NULL)
			goto out;
	}

	replay = bp->flags & BINDING_F_REPLAY;

	ap = &actions[bp->action];

	active_binding = bp;
	if (bp->action == FN_SPAWN_CUSTOM)
		spawn_custom(find_screen(e->root), &ap->args, bp->spawn_name);
	else if (action_funcs[bp->action])
		action_funcs[bp->action](find_screen(e->root), &ap->args,
		    bp->num);
	active_binding = NULL;

	replay = replay && !(ap->flags & FN_F_NOREPLAY);

out:
	if (replay) {
		/* Replay event to event window. */
		DNPRINTF(SWM_D_EVENT, "replaying\n");
		xcb_allow_events(conn, XCB_ALLOW_REPLAY_KEYBOARD, e->time);
	} else {
		/* Unfreeze grab events. */
		DNPRINTF(SWM_D_EVENT, "unfreezing\n");
		xcb_allow_events(conn, XCB_ALLOW_SYNC_KEYBOARD, e->time);
	}
	xcb_flush(conn);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

/*
 * keyrelease: handle XCB_KEY_RELEASE events.
 *
 * Looks up the binding to determine whether to replay or consume the
 * release event.  No action dispatch on release.
 */
void
keyrelease(xcb_key_release_event_t *e)
{
	struct swm_action	*ap;
	struct swm_binding	*bp;
	xcb_keysym_t		keysym;

	event_time = e->time;

	keysym = xcb_key_release_lookup_keysym(syms, e, 0);

	DNPRINTF(SWM_D_EVENT, "keysym: %u, win (x,y): %#x (%d,%d), detail: %u, "
	    "time: %#x, root (x,y): %#x (%d,%d), child: %#x, state: %u, "
	    "same_screen: %s\n", keysym, e->event, e->event_x, e->event_y,
	    e->detail, e->time, e->root, e->root_x, e->root_y, e->child,
	    e->state, YESNO(e->same_screen));

	bp = binding_lookup(CLEANMASK(e->state), KEYBIND, keysym);
	if (bp == NULL)
		/* Look for catch-all. */
		bp = binding_lookup(SWM_MOD_ANY, KEYBIND, keysym);

	if (bp && (ap = &actions[bp->action]) &&
	    !(ap->flags & FN_F_NOREPLAY) &&
	    bp->flags & BINDING_F_REPLAY) {
		/* Replay event to event window. */
		DNPRINTF(SWM_D_EVENT, "replaying\n");
		xcb_allow_events(conn, XCB_ALLOW_REPLAY_KEYBOARD, e->time);
	} else {
		/* Unfreeze grab events. */
		DNPRINTF(SWM_D_EVENT, "unfreezing\n");
		xcb_allow_events(conn, XCB_ALLOW_SYNC_KEYBOARD, e->time);
	}

	xcb_flush(conn);

	DNPRINTF(SWM_D_EVENT, "done\n");
}

/*
 * buttonpress: handle XCB_BUTTON_PRESS events.
 *
 * Determines the target window, looks up the button binding, handles
 * click-to-focus, and dispatches the action.
 */
void
buttonpress(xcb_button_press_event_t *e)
{
	struct swm_action	*ap;
	struct swm_binding	*bp;
	struct swm_win		*w;
	xcb_window_t		winid;
	bool			replay = true;

	event_time = e->time;

	DNPRINTF(SWM_D_EVENT, "win (x,y): %#x (%d,%d), detail: %u, time: %#x, "
	    "root (x,y): %#x (%d,%d), child: %#x, state: %u, same_screen: %s\n",
	    e->event, e->event_x, e->event_y, e->detail, e->time, e->root,
	    e->root_x, e->root_y, e->child, e->state, YESNO(e->same_screen));

	if (e->event == e->root)
		winid = e->child;
	else
		winid = e->event;

	/* Try to find bound action with current modifier state. */
	bp = binding_lookup(CLEANMASK(e->state), BTNBIND, e->detail);
	if (bp == NULL) {
		/* Look for catch-all. */
		bp = binding_lookup(SWM_MOD_ANY, BTNBIND, e->detail);
		if (bp == NULL)
			goto out;
	}

	if (xinput2_raw && bp->flags & BINDING_F_REPLAY)
		goto out;

	/* Button binding is not pass-through. */

	click_focus(find_screen(e->root), winid, e->root_x, e->root_y);

	replay = bp->flags & BINDING_F_REPLAY;

	ap = &actions[bp->action];

	active_binding = bp;
	if (bp->action == FN_SPAWN_CUSTOM)
		spawn_custom(find_screen(e->root), &ap->args, bp->spawn_name);
	else if (action_funcs[bp->action])
		action_funcs[bp->action](find_screen(e->root), &ap->args,
		    bp->num);
	active_binding = NULL;

	replay = replay && !(ap->flags & FN_F_NOREPLAY);
out:
	/* Only release grabs on windows with grabs. */
	if ((xinput2_raw && e->event == e->root) ||
	    ((w = find_window(winid)) && X11_WIN(w)->id == e->event)) {
		if (replay) {
			DNPRINTF(SWM_D_EVENT, "replaying\n");
			xcb_allow_events(conn, XCB_ALLOW_REPLAY_POINTER,
			    e->time);
		} else {
			DNPRINTF(SWM_D_EVENT, "unfreezing\n");
			xcb_allow_events(conn, XCB_ALLOW_SYNC_POINTER, e->time);
		}
	}

	xcb_flush(conn);
	DNPRINTF(SWM_D_FOCUS, "done\n");
}

/*
 * buttonrelease: handle XCB_BUTTON_RELEASE events.
 *
 * Looks up the binding to determine whether to replay or consume the
 * release event.  No action dispatch on release.
 */
void
buttonrelease(xcb_button_release_event_t *e)
{
	struct swm_binding	*bp;
	struct swm_win		*w;

	event_time = e->time;

	DNPRINTF(SWM_D_EVENT, "win (x,y): %#x (%d,%d), detail: %u, time: %#x, "
	    "root (x,y): %#x (%d,%d), child: %#x, state: %u, same_screen: %s\n",
	    e->event, e->event_x, e->event_y, e->detail, e->time, e->root,
	    e->root_x, e->root_y, e->child, e->state, YESNO(e->same_screen));

	/* Only release grabs on windows with grabs. */
	if ((xinput2_raw && e->event == e->root) ||
	    ((w = find_window(e->event)) && X11_WIN(w)->id == e->event)) {
		bp = binding_lookup(CLEANMASK(e->state), BTNBIND, e->detail);
		if (bp == NULL)
			/* Look for catch-all. */
			bp = binding_lookup(SWM_MOD_ANY, BTNBIND, e->detail);

		if (bp && bp->flags & BINDING_F_REPLAY &&
		    bp->action < FN_INVALID &&
		    !(actions[bp->action].flags & FN_F_NOREPLAY)) {
			DNPRINTF(SWM_D_EVENT, "replaying\n");
			xcb_allow_events(conn, XCB_ALLOW_REPLAY_POINTER,
			    e->time);
		} else {
			DNPRINTF(SWM_D_EVENT, "unfreezing\n");
			xcb_allow_events(conn, XCB_ALLOW_SYNC_POINTER, e->time);
		}

		xcb_flush(conn);
	}

	DNPRINTF(SWM_D_FOCUS, "done\n");
}

#if defined(SWM_XCB_HAS_XINPUT) && defined(XCB_INPUT_RAW_BUTTON_PRESS)
/*
 * setup_xinput2: select XI2 raw button-press events on the screen's root
 * window.  This lets buttonpress()/click_focus() see clicks that land on
 * pass-through (BINDING_F_REPLAY) button grabs without stealing the
 * event from the client.  Extracted from spectrwm.c:13164.
 */
void
setup_xinput2(struct swm_screen *s)
{
	xcb_void_cookie_t	ck;
	xcb_generic_error_t	*error;
	struct {
		xcb_input_event_mask_t	head;
		uint32_t		val;
	}			masks;

	if (!xinput2_support || !xinput2_raw)
		return;

	masks.head.deviceid = XCB_INPUT_DEVICE_ALL_MASTER;
	masks.head.mask_len = 1;
	masks.val = XCB_INPUT_XI_EVENT_MASK_BUTTON_PRESS |
	    XCB_INPUT_XI_EVENT_MASK_RAW_BUTTON_PRESS;

	ck = xcb_input_xi_select_events_checked(conn, X11_SCREEN(s)->root, 1,
	    &masks.head);
	if ((error = xcb_request_check(conn, ck))) {
		DNPRINTF(SWM_D_INIT, "xi2 error_code: %u\n",
		    error->error_code);
		free(error);
	}
}
#else
/*
 * setup_xinput2: no-op build.  Either xcb/xinput.h is not available, or
 * the XI 2.1 raw-button-press event this backend relies on for
 * click-to-focus through pass-through grabs is missing from the
 * installed xcb-xinput headers.  setup_extensions() (x11_randr.c) only
 * sets xinput2_support/xinput2_raw under the same guard, so those stay
 * false here and this function is a defensive no-op rather than a real
 * code path -- but warn loudly if that invariant is ever violated so a
 * silent feature loss doesn't go unnoticed.
 */
void
setup_xinput2(struct swm_screen *s)
{
	(void)s;

	if (xinput2_support || xinput2_raw)
		warnx("setup_xinput2: XInput2 raw button-press events "
		    "requested but not compiled in (missing xcb/xinput.h "
		    "or XI 2.1 raw button press support)");
}
#endif /* SWM_XCB_HAS_XINPUT && XCB_INPUT_RAW_BUTTON_PRESS */
