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
 * ext-session-lock-v1 support for the scrotwmos Wayland backend.
 *
 * Handles screen locking via the ext-session-lock-v1 protocol (used by
 * swaylock, waylock, etc.).  When a lock client connects:
 *
 * 1. All normal scene trees (tile, fullscreen, bar, layer shells) are hidden.
 * 2. A dedicated lock_tree (topmost layer) is enabled.
 * 3. Black fallback rects cover all outputs immediately (before send_locked).
 * 4. Lock surfaces are created for each output and rendered in the
 *    lock_tree, hiding the fallback rects on map.
 * 5. All keyboard and pointer input is routed exclusively to the
 *    lock surface; no compositor keybindings are processed.
 *
 * Safety invariant: the compositor never unlocks on its own.  If the
 * lock client crashes (destroy without explicit unlock), the fallback
 * rects re-enable and the session stays locked.
 */

#include "wl.h"
#include "bin/swm-wl/wl_answer.h"

#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/helper.h"	/* HELPER_ERR_MAX */
#include "lib/libsession/privsep.h"
#include "lib/libsession/world_mark.h"
#include "lib/libsession/session.h"	/* session_now_ms */
#include "lib/libswm/safe_text.h"
#include "lib/libkeys/keys.h"		/* KEYS_SCREEN_PASS_MAX */

#include <sys/mman.h>

#include <ctype.h>
#include <err.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* --- Module state -------------------------------------------------------- */

struct wlr_scene_tree			*lock_tree;

static struct wlr_session_lock_manager_v1 *lock_mgr;
static struct wlr_session_lock_v1	*current_lock;
static bool				 locked;
/*
 * Locked from the start (lock_at_start): the black cover alone, no lock
 * client yet, until one takes the lock and its unlock ends it.
 */
static bool				 cover;

/* --- Compositor-native locker (M7 Design A screensaver) state ------------ */

/*
 * The native locker shares the ext-session-lock machinery -- the `locked`
 * flag, lock_tree, lock_hide_normal()/lock_show_normal(), the black-cover
 * lock_outputs -- and adds only the prompt UI and password capture.  It runs
 * with NO client: the compositor draws the prompt and captures keystrokes
 * itself, then verifies the password through the root monitor.  The two lock
 * kinds are mutually exclusive (both gated on `locked`).
 */
static bool			 dom0_active;	/* our native locker is up */
/* Sleep asked, waiting for the lock on the glass (dom0_sleep). */
static bool			 sleep_pending;
static struct wl_event_source	*sleep_timer;
/* The lock on the glass, a key held: the wait for it up, from: */
static bool			 sleep_keys_wait;
static uint64_t			 sleep_shown_ms;
static bool			 sleep_asked;	/* the monitor has it now */
static bool			 sleep_woke;	/* a sleep has woken, at: */
static uint64_t			 sleep_woke_ms;
/* The last sleep's line, the monitor's (privsep_sleep), for F10. */
static char			 sleep_last[HELPER_ERR_MAX + 1];
static struct wl_event_source	*sleep_again_timer;
static char			 dom0_pass[KEYS_SCREEN_PASS_MAX + 1];
static size_t			 dom0_pass_len;	/* bytes held in dom0_pass */
static bool			 dom0_pinned;	/* mlock/madvise done once */
static int			 dom0_nchars;	/* codepoints, for the mask */
static bool			 dom0_fail;	/* last attempt was denied */
static struct ans_lock		 dom0_ans;	/* its generation, a verdict out */
/* The world's mark, from the monitor (MON_SYNC_MARK); none before. */
static struct world_mark	 dom0_mark;
static bool			 dom0_have_mark;
static bool			 dom0_cursor_on;	/* blink phase */
static struct wl_event_source	*dom0_blink;	/* cursor-blink timer */
static struct wl_event_source	*dom0_tty;	/* teletype timer */

#define DOM0_BLINK_MS		500		/* cursor blink half-period */
#define DOM0_TTY_MS		20		/* per character, as the stub */
/*
 * The prompt is the bar's font drawn at this many pixels per pixel: the
 * scene scales each line's buffer, nearest-neighbour, so a bitmap font
 * stays sharp -- bigger than the bar, without a second face to load.
 */
#define DOM0_SCALE		2
#define DOM0_PASS_LABEL		"PASSWORD: "
#define DOM0_MASK_MAX		64		/* cap mask glyphs drawn */

/* Green phosphor on black: an old terminal, one green for every line. */
#define DOM0_FG_ARGB		0xff33ff33u
#define DOM0_BG_ARGB		0xff000000u
#define DOM0_CURSOR		"\xe2\x96\x88"	/* U+2588 full block */

static struct wl_listener		 new_lock_listener;
static struct wl_listener		 mgr_destroy_listener;
static struct wl_listener		 lock_unlock_listener;
static struct wl_listener		 lock_new_surface_listener;
static struct wl_listener		 lock_destroy_listener;

/*
 * The compositor-native locker's prompt lines, drawn as scene buffers over
 * the black cover on each output.  One per line, top to bottom.
 */
enum {
	DOM0_LINE_TITLE,		/* welcome / host banner */
	DOM0_LINE_MARK,			/* the world's mark, in its color */
	DOM0_LINE_STATUS,		/* READY. or the failure */
	DOM0_LINE_PASS,			/* the masked password + cursor */
	DOM0_LINE_ALERTS,		/* how many alerts wait, never what */
	DOM0_LINE_N
};

/*
 * Teletype, as the boot stub types its console (TTY_TEXT_US): a line is
 * shown a character at a time, top to bottom, spaces costing no time.
 * dom0_typed[i] is how many bytes of line i show.  The password line
 * types its label only; what the user types shows at once.
 */
static size_t			 dom0_typed[DOM0_LINE_N];

struct lock_output {
	struct wlr_output		*output;	/* output we cover */
	struct wlr_session_lock_surface_v1 *lock_surface;
	struct wlr_scene_tree		*scene_tree;
	struct wlr_scene_rect		*fallback_rect;
	/* Native-locker prompt lines (children of scene_tree; NULL if none). */
	struct wlr_scene_buffer		*dom0_line[DOM0_LINE_N];
	struct wl_listener		 surface_map;
	struct wl_listener		 surface_commit;	/* once, after map */
	struct wl_listener		 surface_destroy;
	struct wl_listener		 output_destroy;
	/* Sleep: a frame committed after the lock, presented (dom0_sleep). */
	struct wl_listener		 sleep_present;
	uint32_t			 sleep_seq;
	bool				 sleep_waiting;
	struct wl_list			 link;
};

static struct wl_list			 lock_outputs;

/* Solid black for lock fallback. */
static const float			 black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

/* --- Forward declarations ------------------------------------------------ */

static void	lock_output_destroy_handler(struct wl_listener *, void *);
static void	lock_surface_commit_handler(struct wl_listener *, void *);
static void	sleep_stop(void);
static void	dom0_lock_render_output(struct lock_output *);
static void	dom0_lock_deactivate(void);

/* --- Helpers ------------------------------------------------------------- */

bool
session_locked(void)
{
	return (locked);
}

/*
 * Hide the desktop tree, every session's surface and the bar in it;
 * show the lock in dom0's tree, on every output.
 */
static void
lock_hide_normal(void)
{
	wlr_scene_node_set_enabled(&desktop_tree->node, false);
	wlr_scene_node_set_enabled(&lock_tree->node, true);

	/*
	 * Take the seat (seat_take): keystrokes between lock activation
	 * and the lock surface's map reach no window, and the pointer's
	 * focus goes too -- a button or a wheel sent where it was would
	 * reach a window the lock covers.  Unconditionally, a held button
	 * included: the release then goes nowhere, which is the price of
	 * a lock nothing reaches behind.
	 */
	seat_take("coming up");

	/* The band hides; its alerts wait, and the lock counts them. */
	guru_refresh();
	/* A panel the lock does not allow closes; F10 stays. */
	panel_refresh();
}

/*
 * End every grab on the seat: done wherever the lock takes the seat.
 * Under an open menu's grab wlroots keeps the keyboard on the menu
 * whatever focus is set (xdg_keyboard_grab_enter/clear_focus do
 * nothing), so every key typed at the lock, the password too, went to
 * the menu; and a hidden window can open one after the lock came up
 * (the grab's serial is not checked), before its surface takes the
 * keyboard, and leave the lock screen untypable.  Ending the pointer
 * grab ends the menu's keyboard and touch grabs with it and tells the
 * menu it is done (xdg_popup_grab_end); the keyboard's own is ended
 * for a grab that has no pointer half.  A grab ended is said, with
 * whose it was: at the map or the keyboard it was taken under the lock.
 */
void
lock_end_seat_grabs(const char *site)
{
	struct wlr_xdg_popup_grab	*g;
	struct wlr_xdg_popup		*p;
	struct wlr_xdg_toplevel		*tl;
	char				 who[80] = "?";
	pid_t				 pid = -1;

	if (seat->pointer_state.grab == seat->pointer_state.default_grab &&
	    seat->keyboard_state.grab == seat->keyboard_state.default_grab)
		return;
	/* A menu's grab is one of xdg_shell's: whose it is, and its app. */
	wl_list_for_each(g, &xdg_shell->popup_grabs, link) {
		if (&g->pointer_grab != seat->pointer_state.grab &&
		    &g->keyboard_grab != seat->keyboard_state.grab)
			continue;
		/*
		 * Whose: the topmost popup's own client.  g->client is the
		 * last client to grab, never reset when its popup goes while
		 * another's stays: a pointer to a client that may be freed.
		 */
		if (!wl_list_empty(&g->popups)) {
			p = wl_container_of(g->popups.next, p, grab_link);
			wl_client_get_credentials(
			    wl_resource_get_client(p->resource), &pid, NULL,
			    NULL);
			tl = p->parent != NULL ?
			    wlr_xdg_toplevel_try_from_wlr_surface(p->parent) :
			    NULL;
			/* The client's own words: escaped and cut. */
			if (tl != NULL && tl->app_id != NULL)
				(void)safe_text(who, sizeof(who), tl->app_id);
		}
		break;
	}
	warnx("lock %s: ending a seat grab held by %s (pid %d)", site, who,
	    (int)pid);
	wlr_seat_pointer_end_grab(seat);
	wlr_seat_keyboard_end_grab(seat);
}

/*
 * Restore normal compositor trees; hide lock layer.
 */
static void
lock_show_normal(void)
{
	sleep_stop();		/* the unlock ends a sleep not yet asked */
	wlr_scene_node_set_enabled(&desktop_tree->node, true);
	wlr_scene_node_set_enabled(&lock_tree->node, false);
	guru_refresh();		/* the alerts that waited */
}

/*
 * Find a lock_output by its wlr_output.
 * Uses the direct output pointer, not lock_surface->output,
 * so hotplug lock_outputs (with lock_surface == NULL) are found.
 */
static struct lock_output *
lock_output_find(struct wlr_output *output)
{
	struct lock_output	*lo;

	wl_list_for_each(lo, &lock_outputs, link) {
		if (lo->output == output)
			return (lo);
	}
	return (NULL);
}

/*
 * A lock_output for output, every listener link empty and nothing
 * listed: the one place one is made, so no path leaves a link zeroed
 * for wl_list_remove to follow.
 */
static struct lock_output *
lock_output_new(struct wlr_output *output)
{
	struct lock_output	*lo;

	if ((lo = calloc(1, sizeof(*lo))) == NULL)
		err(1, "calloc lock_output");
	lo->output = output;
	wl_list_init(&lo->surface_map.link);
	wl_list_init(&lo->surface_commit.link);
	wl_list_init(&lo->surface_destroy.link);
	wl_list_init(&lo->output_destroy.link);
	return (lo);
}

/*
 * Destroy a single lock_output and clean up its listeners.
 */
static void
lock_output_destroy(struct lock_output *lo)
{
	wl_list_remove(&lo->surface_map.link);
	wl_list_remove(&lo->surface_commit.link);
	wl_list_remove(&lo->surface_destroy.link);
	wl_list_remove(&lo->output_destroy.link);
	if (lo->sleep_waiting)
		wl_list_remove(&lo->sleep_present.link);
	wl_list_remove(&lo->link);

	if (lo->scene_tree != NULL)
		wlr_scene_node_destroy(&lo->scene_tree->node);

	free(lo);
}

/*
 * Destroy all lock_outputs.
 */
static void
lock_outputs_destroy_all(void)
{
	struct lock_output	*lo, *tmp;

	wl_list_for_each_safe(lo, tmp, &lock_outputs, link)
		lock_output_destroy(lo);
}

/*
 * Remove the per-lock event listeners if they are wired.
 * Safe to call even when no lock is active (lists are init'd).
 */
static void
lock_remove_per_lock_listeners(void)
{
	wl_list_remove(&lock_unlock_listener.link);
	wl_list_remove(&lock_new_surface_listener.link);
	wl_list_remove(&lock_destroy_listener.link);
	wl_list_init(&lock_unlock_listener.link);
	wl_list_init(&lock_new_surface_listener.link);
	wl_list_init(&lock_destroy_listener.link);
}

/*
 * Create a solid black fallback rect covering the output.
 * Used when the lock client crashes.  Stays enabled (visible)
 * until the lock surface maps and hides it.
 */
static void
lock_create_fallback(struct lock_output *lo, uint32_t w, uint32_t h)
{
	if (lo->fallback_rect != NULL)
		return;

	lo->fallback_rect = wlr_scene_rect_create(lo->scene_tree,
	    (int)w, (int)h, black);
	if (lo->fallback_rect == NULL)
		warnx("lock_create_fallback: wlr_scene_rect_create failed");
}

/*
 * Create fallback-covered lock_outputs for every output in the layout,
 * one with no region too (manual regions may leave one out): each is
 * covered by solid black before the client is told the session is
 * locked, or the native lock draws.
 */
static void
lock_cover_all_outputs(void)
{
	struct wlr_output_layout_output	*l;

	wl_list_for_each(l, &output_layout->outputs, link) {
		struct lock_output	*lo;
		struct wlr_box		 box;
		struct wlr_output	*out = l->output;
		int			 w, h;

		/* Skip if already covered. */
		if (lock_output_find(out) != NULL)
			continue;

		lo = lock_output_new(out);
		lo->scene_tree = wlr_scene_tree_create(lock_tree);
		if (lo->scene_tree == NULL) {
			warnx("lock_cover_all_outputs: "
			    "wlr_scene_tree_create failed");
			free(lo);
			continue;
		}

		wlr_output_layout_get_box(output_layout, out, &box);
		wlr_scene_node_set_position(&lo->scene_tree->node,
		    box.x, box.y);

		wlr_output_effective_resolution(out, &w, &h);
		lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);

		lo->output_destroy.notify = lock_output_destroy_handler;
		wl_signal_add(&out->events.destroy,
		    &lo->output_destroy);

		wl_list_insert(&lock_outputs, &lo->link);
		warnx("lock: output %s covered", out->name);
	}
}

/*
 * The layout changed (main.c output_layout_change_handler): each cover
 * follows its output, to its new place and size, and the native locker's
 * lines are drawn again for it.  A cover left where the output was would
 * show what it should hide.
 */
void
lock_layout(void)
{
	struct lock_output	*lo;
	struct wlr_box		 box;
	int			 w, h;

	wl_list_for_each(lo, &lock_outputs, link) {
		if (lo->scene_tree == NULL)
			continue;
		wlr_output_layout_get_box(output_layout, lo->output, &box);
		wlr_scene_node_set_position(&lo->scene_tree->node, box.x,
		    box.y);
		wlr_output_effective_resolution(lo->output, &w, &h);
		if (lo->fallback_rect != NULL)
			wlr_scene_rect_set_size(lo->fallback_rect, w, h);
		if (dom0_active)
			dom0_lock_render_output(lo);
	}
}

/* --- Lock surface listeners ---------------------------------------------- */

static void
lock_surface_map_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;
	struct wlr_keyboard	*kb;
	char			 site[64];

	(void)data;
	lo = wl_container_of(listener, lo, surface_map);

	/*
	 * The lock surface is now mapped.  Hide the fallback rect
	 * so the real lock surface shows through.
	 */
	if (lo->fallback_rect != NULL)
		wlr_scene_node_set_enabled(&lo->fallback_rect->node, false);

	/*
	 * Route keyboard input to the lock surface so password
	 * keystrokes reach the lock client, not the previously
	 * focused window.
	 */
	(void)snprintf(site, sizeof(site), "surface mapped on %s",
	    lo->output != NULL ? lo->output->name : "?");
	lock_end_seat_grabs(site);
	kb = wlr_seat_get_keyboard(seat);
	if (kb != NULL)
		wlr_seat_keyboard_notify_enter(seat,
		    lo->lock_surface->surface,
		    kb->keycodes, kb->num_keycodes, &kb->modifiers);

	/*
	 * And the pointer, if it is over the lock surface, with no need to
	 * move.  Not here: a surface maps in its role's commit, before the
	 * surface's commit signal gives the scene its buffer, so the scene
	 * cannot find it yet.  Once, on that commit, as a popup's first
	 * commit does.
	 */
	wl_list_remove(&lo->surface_commit.link);
	lo->surface_commit.notify = lock_surface_commit_handler;
	wl_signal_add(&lo->lock_surface->surface->events.commit,
	    &lo->surface_commit);
}

/*
 * The commit that mapped the lock surface, after the scene took its
 * buffer: the pointer goes to it if it is under the cursor.
 */
static void
lock_surface_commit_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;

	(void)data;
	lo = wl_container_of(listener, lo, surface_commit);
	wl_list_remove(&lo->surface_commit.link);
	wl_list_init(&lo->surface_commit.link);
	recheck_pointer_focus();
}

/*
 * A surface for the keyboard to go to while the screen is locked, or
 * NULL when nothing is locked or nothing has mapped yet.
 *
 * The lock surface takes the keyboard when it maps, but only if a
 * keyboard exists at that moment -- and one need not.  A headless
 * compositor has none until a virtual keyboard connects, and a real
 * one can be locked before a hotplugged keyboard arrives.  Whoever
 * finds a keyboard later has to know where it belongs, and while the
 * screen is locked that is here and nowhere else.
 */
struct wlr_surface *
lock_focus_surface(void)
{
	struct lock_output	*lo;

	if (!locked)
		return (NULL);

	wl_list_for_each(lo, &lock_outputs, link)
		if (lo->lock_surface != NULL &&
		    lo->lock_surface->surface != NULL &&
		    lo->lock_surface->surface->mapped)
			return (lo->lock_surface->surface);

	return (NULL);
}

static void
lock_surface_destroy_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;

	(void)data;
	lo = wl_container_of(listener, lo, surface_destroy);

	if (locked) {
		struct wlr_box	box;
		int		w, h;

		/*
		 * Lock surface destroyed while still locked (client
		 * crash).  The subsurface tree may self-destruct when
		 * the underlying wlr_surface is destroyed (resource
		 * destruction order is not guaranteed on client crash),
		 * so do NOT access scene_tree or fallback_rect from the
		 * old subsurface tree.  Create a fresh plain tree with
		 * a new fallback rect.
		 */
		lo->lock_surface = NULL;
		lo->scene_tree = NULL;
		lo->fallback_rect = NULL;
		wl_list_remove(&lo->surface_map.link);
		wl_list_remove(&lo->surface_commit.link);
		wl_list_remove(&lo->surface_destroy.link);
		wl_list_init(&lo->surface_map.link);
		wl_list_init(&lo->surface_commit.link);
		wl_list_init(&lo->surface_destroy.link);

		lo->scene_tree = wlr_scene_tree_create(lock_tree);
		if (lo->scene_tree != NULL && lo->output != NULL) {
			wlr_output_layout_get_box(output_layout,
			    lo->output, &box);
			wlr_scene_node_set_position(&lo->scene_tree->node,
			    box.x, box.y);
			wlr_output_effective_resolution(lo->output, &w, &h);
			lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);
		}
		return;
	}

	lock_output_destroy(lo);
}

static void
lock_output_destroy_handler(struct wl_listener *listener, void *data)
{
	struct lock_output	*lo;

	(void)data;
	lo = wl_container_of(listener, lo, output_destroy);

	lock_output_destroy(lo);
}

/* --- Lock new_surface handler -------------------------------------------- */

static void
lock_new_surface_handler(struct wl_listener *listener, void *data)
{
	struct wlr_session_lock_surface_v1 *lock_surface = data;
	struct lock_output	*lo;
	int			 w, h;

	(void)listener;

	/*
	 * Check if we already have a lock_output for this output
	 * (pre-created in lock_cover_all_outputs or via hotplug).
	 * If so, re-use it; otherwise allocate a new one.
	 */
	lo = lock_output_find(lock_surface->output);
	if (lo != NULL) {
		struct wlr_scene_tree	*new_tree;

		/*
		 * Re-use existing lock_output.  Create the new subsurface
		 * tree BEFORE destroying the old one so that if creation
		 * fails, the old tree (with its fallback rect) stays in
		 * place keeping the output covered.
		 */
		lo->lock_surface = lock_surface;
		new_tree = wlr_scene_subsurface_tree_create(lock_tree,
		    lock_surface->surface);
		if (new_tree == NULL) {
			warnx("lock: wlr_scene_subsurface_tree_create failed");
			/* Keep old scene_tree + fallback rect in place. */
			return;
		}

		if (lo->scene_tree != NULL)
			wlr_scene_node_destroy(&lo->scene_tree->node);

		lo->scene_tree = new_tree;
		lo->fallback_rect = NULL;
	} else {
		lo = lock_output_new(lock_surface->output);
		lo->lock_surface = lock_surface;

		lo->scene_tree = wlr_scene_subsurface_tree_create(lock_tree,
		    lock_surface->surface);
		if (lo->scene_tree == NULL) {
			warnx("lock: wlr_scene_subsurface_tree_create failed");
			free(lo);
			return;
		}

		wl_list_insert(&lock_outputs, &lo->link);
	}

	/* Position scene tree at the output's layout position. */
	{
		struct wlr_box	box;

		wlr_output_layout_get_box(output_layout,
		    lock_surface->output, &box);
		wlr_scene_node_set_position(&lo->scene_tree->node,
		    box.x, box.y);
	}

	/* Create a fallback rect in case the lock client crashes. */
	wlr_output_effective_resolution(lock_surface->output, &w, &h);
	lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);

	/*
	 * Fallback rect stays enabled (visible) until the lock surface
	 * maps.  The map handler hides it.  This ensures the output is
	 * always covered: if the client crashes before map, the fallback
	 * is still visible.
	 */

	/* Wire listeners (remove stale ones from hotplug pre-creation). */
	wl_list_remove(&lo->surface_map.link);
	wl_list_remove(&lo->surface_commit.link);
	wl_list_remove(&lo->surface_destroy.link);
	wl_list_init(&lo->surface_commit.link);	/* armed at map */

	lo->surface_map.notify = lock_surface_map_handler;
	wl_signal_add(&lock_surface->surface->events.map, &lo->surface_map);

	lo->surface_destroy.notify = lock_surface_destroy_handler;
	wl_signal_add(&lock_surface->events.destroy, &lo->surface_destroy);

	/*
	 * Re-wire output_destroy if this was a fresh allocation
	 * (hotplug case already has it wired).
	 */
	wl_list_remove(&lo->output_destroy.link);
	lo->output_destroy.notify = lock_output_destroy_handler;
	wl_signal_add(&lock_surface->output->events.destroy,
	    &lo->output_destroy);

	/* Configure the lock surface to cover the output. */
	wlr_session_lock_surface_v1_configure(lock_surface,
	    (uint32_t)w, (uint32_t)h);
}

/* --- Lock unlock / destroy handlers -------------------------------------- */

static void
lock_unlock_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	locked = false;
	cover = false;
	lock_outputs_destroy_all();

	lock_show_normal();

	/*
	 * wlroots destroys the lock itself once this signal returns
	 * (lock_handle_unlock_and_destroy); destroying it here, mid-emit,
	 * trips its listener assertion, frees it twice and tells the
	 * client "finished", which means the lock was refused.
	 */
	lock_remove_per_lock_listeners();
	current_lock = NULL;
	keyboards_lock_keymap(false);

	/* Restore normal stacking and focus. */
	do_stack();

	/* The seat back to the focused window, or the one to focus. */
	seat_give_back();
}

static void
lock_destroy_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	lock_remove_per_lock_listeners();

	current_lock = NULL;

	/*
	 * Lock client crashed without calling unlock.
	 * Stay locked.  The fallback rects in each lock_output remain
	 * visible.  Show them now in case the lock surface was mapped.
	 */
	if (locked) {
		struct lock_output	*lo;

		warnx("lock client destroyed without unlock; staying locked");
		wl_list_for_each(lo, &lock_outputs, link) {
			if (lo->fallback_rect != NULL)
				wlr_scene_node_set_enabled(
				    &lo->fallback_rect->node, true);
		}
	}
}

/* --- Lock new_lock handler ----------------------------------------------- */

static void
new_lock_handler(struct wl_listener *listener, void *data)
{
	struct wlr_session_lock_v1	*lock = data;

	(void)listener;

	/* Reject if already locked -- by another client or our own locker. */
	if (current_lock != NULL || dom0_active) {
		wlr_session_lock_v1_destroy(lock);
		return;
	}

	current_lock = lock;
	locked = true;
	/* Its password typed as the stub reads it (keyboards_lock_keymap). */
	keyboards_lock_keymap(true);

	lock_hide_normal();

	/*
	 * Create black fallback rects for all connected outputs
	 * BEFORE telling the client the session is locked.
	 * This satisfies the protocol requirement that all outputs
	 * are covered before send_locked.
	 */
	lock_cover_all_outputs();

	/* Wire lock event listeners. */
	lock_unlock_listener.notify = lock_unlock_handler;
	wl_signal_add(&lock->events.unlock, &lock_unlock_listener);

	lock_new_surface_listener.notify = lock_new_surface_handler;
	wl_signal_add(&lock->events.new_surface, &lock_new_surface_listener);

	lock_destroy_listener.notify = lock_destroy_handler;
	wl_signal_add(&lock->events.destroy, &lock_destroy_listener);

	/* Tell the client the session is locked. */
	wlr_session_lock_v1_send_locked(lock);
}

/* --- Lock manager destroy ------------------------------------------------ */

static void
mgr_destroy_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;

	wl_list_remove(&new_lock_listener.link);
	wl_list_remove(&mgr_destroy_listener.link);
	wl_list_init(&new_lock_listener.link);
	wl_list_init(&mgr_destroy_listener.link);

	lock_mgr = NULL;
}

/* --- Public API ---------------------------------------------------------- */

/*
 * Initialize the session lock manager.
 * Called from main() after scene graph setup.
 */
void
lock_setup(struct wl_display *dpy)
{
	wl_list_init(&lock_outputs);
	wl_list_init(&lock_unlock_listener.link);
	wl_list_init(&lock_new_surface_listener.link);
	wl_list_init(&lock_destroy_listener.link);

	lock_mgr = wlr_session_lock_manager_v1_create(dpy);
	if (lock_mgr == NULL)
		errx(1, "wlr_session_lock_manager_v1_create failed");

	new_lock_listener.notify = new_lock_handler;
	wl_signal_add(&lock_mgr->events.new_lock, &new_lock_listener);

	mgr_destroy_listener.notify = mgr_destroy_handler;
	wl_signal_add(&lock_mgr->events.destroy, &mgr_destroy_listener);
}

/*
 * Cleanup session lock state.
 * Called from main() during shutdown.
 */
void
lock_cleanup(void)
{
	dom0_lock_cleanup();

	lock_outputs_destroy_all();

	/* Remove per-lock listeners if a lock is active. */
	lock_remove_per_lock_listeners();

	if (lock_mgr != NULL) {
		wl_list_remove(&new_lock_listener.link);
		wl_list_remove(&mgr_destroy_listener.link);
	}

	current_lock = NULL;
	locked = false;
}

/*
 * Handle output hotplug while locked: create a fallback-covered lock
 * output for the new display.  The lock client should notice the new
 * output and create a lock surface via new_surface; until then, the
 * fallback rect covers the output in solid black.
 */
void
lock_new_output(struct wlr_output *output)
{
	struct lock_output	*lo;
	int			 w, h;
	struct wlr_box		 box;

	if (!locked)
		return;
	/* One of the two lockers, or the start's cover, owns the screen. */
	if (current_lock == NULL && !dom0_active && !cover)
		return;

	/* Already have a lock_output for this output. */
	if (lock_output_find(output) != NULL)
		return;

	lo = lock_output_new(output);
	lo->scene_tree = wlr_scene_tree_create(lock_tree);
	if (lo->scene_tree == NULL) {
		warnx("lock_new_output: wlr_scene_tree_create failed");
		free(lo);
		return;
	}

	wlr_output_layout_get_box(output_layout, output, &box);
	wlr_scene_node_set_position(&lo->scene_tree->node, box.x, box.y);

	wlr_output_effective_resolution(output, &w, &h);
	lock_create_fallback(lo, (uint32_t)w, (uint32_t)h);

	lo->output_destroy.notify = lock_output_destroy_handler;
	wl_signal_add(&output->events.destroy, &lo->output_destroy);

	wl_list_insert(&lock_outputs, &lo->link);

	/* Native locker: draw the prompt on the freshly covered output too. */
	if (dom0_active)
		dom0_lock_render_output(lo);
}

/*
 * Start locked: byol's boot the TPM opened (SWM_LOCKED, its runit run
 * script, from swm.tpm=1; doc/design-byol-tpm.md), where no one typed a
 * password.  Before the backend starts, so before any output: each one
 * is covered black as it comes (lock_new_output) and the desktop is
 * never drawn.  The seat is taken: nothing typed reaches a window.  The
 * state is the one a lock client that died leaves: a lock client, the
 * swaylock the config's autorun starts, takes the lock (new_lock_handler
 * takes one when none holds it), and its unlock ends it.
 */
void
lock_at_start(void)
{
	locked = true;
	cover = true;
	lock_hide_normal();
	lock_cover_all_outputs();
	warnx("lock: locked from the start, the cover until a lock client");
}

/* --- Compositor-native locker (M7 Design A screensaver) ------------------ */

/*
 * The host name, shown on the prompt; cached on first use, not a secret.
 * No user line: the compositor runs as the privsep user, and the world's
 * username lives only in the stub, which never travels it (not needed after
 * boot: the password alone unlocks the screen).
 */
static const char *
dom0_hostname(void)
{
	static char	host[64 + 1];	/* the kernel's cap, __NEW_UTS_LEN */

	if (host[0] != '\0')
		return (host);
	if (gethostname(host, sizeof(host)) != 0 || host[0] == '\0')
		strlcpy(host, "scrotwmos", sizeof(host));
	host[sizeof(host) - 1] = '\0';
	return (host);
}

/*
 * Compose one prompt line into buf and pick its color.  The password line
 * shows one '*' per typed character (never the characters), capped, with a
 * blinking block cursor; the status line reads READY. and turns to
 * ?ACCESS DENIED on a denied attempt, in the same green.  A password is never spelled out here
 * -- only its length, as the mask.
 */
static void
dom0_lock_line_text(int idx, char *buf, size_t buflen, uint32_t *fg)
{
	*fg = DOM0_FG_ARGB;

	switch (idx) {
	case DOM0_LINE_TITLE:
		snprintf(buf, buflen, "* * *  %s  * * *", dom0_hostname());
		break;
	case DOM0_LINE_MARK: {
		char	w[2][WORLD_MARK_WORD_MAX + 1];
		int	i, j;

		/* No world open, no mark: an empty line, the lock the same. */
		if (!dom0_have_mark) {
			buf[0] = '\0';
			break;
		}
		for (i = 0; i < 2; i++) {
			strlcpy(w[i], world_mark_word(dom0_mark.word[i]),
			    sizeof(w[i]));
			for (j = 0; w[i][j] != '\0'; j++)
				w[i][j] = (char)toupper((unsigned char)w[i][j]);
		}
		snprintf(buf, buflen, "WORLD: %s %s", w[0], w[1]);
		*fg = world_mark_argb(dom0_mark.colour);
		break;
	}
	case DOM0_LINE_PASS: {
		char	mask[DOM0_MASK_MAX + 1];
		int	i, shown;

		shown = dom0_nchars;
		if (shown > DOM0_MASK_MAX)
			shown = DOM0_MASK_MAX;
		for (i = 0; i < shown; i++)
			mask[i] = '*';
		mask[i] = '\0';
		/* Blinking cursor: block vs space keeps the width steady. */
		snprintf(buf, buflen, DOM0_PASS_LABEL "%s%s", mask,
		    dom0_cursor_on ? DOM0_CURSOR : " ");
		break;
	}
	case DOM0_LINE_ALERTS: {
		int	n = guru_waiting();

		if (n > 0)
			snprintf(buf, buflen, "%d ALERT%s WAITING", n,
			    n > 1 ? "S" : "");
		else
			buf[0] = '\0';
		break;
	}
	case DOM0_LINE_STATUS:
	default:
		strlcpy(buf, ans_lock_status(&dom0_ans, dom0_fail,
		    privsep_stream_dead()), buflen);
		break;
	}
}

/*
 * How far the teletype types line idx: the whole title and status, the
 * password line's label.  With buf, the text it types is left there.
 */
static size_t
dom0_line_goal(int idx, char *buf, size_t buflen)
{
	char		 text[128];
	uint32_t	 fg;

	if (idx == DOM0_LINE_PASS) {
		if (buf != NULL)
			strlcpy(buf, DOM0_PASS_LABEL, buflen);
		return (sizeof(DOM0_PASS_LABEL) - 1);
	}
	dom0_lock_line_text(idx, text, sizeof(text), &fg);
	if (buf != NULL)
		strlcpy(buf, text, buflen);
	return (strlen(text));
}

static void	dom0_lock_update_line(int);

/* Type the next character of the first line not yet typed out. */
static int
dom0_tty_cb(void *data)
{
	char	text[128];
	size_t	goal, n;
	int	i;

	(void)data;
	if (!dom0_active)
		return (0);
	for (i = 0; i < DOM0_LINE_N; i++) {
		goal = dom0_line_goal(i, text, sizeof(text));
		if (dom0_typed[i] < goal)
			break;
	}
	if (i == DOM0_LINE_N)
		return (0);
	n = dom0_typed[i] + 1;
	while (n < goal && ((unsigned char)text[n] & 0xc0) == 0x80)
		n++;			/* a UTF-8 character goes whole */
	while (n < goal && text[n] == ' ')
		n++;			/* a space costs no time */
	dom0_typed[i] = n;
	dom0_lock_update_line(i);
	if (dom0_tty != NULL)
		wl_event_source_timer_update(dom0_tty, DOM0_TTY_MS);
	return (0);
}

/* Start (or keep) typing; a static screen if the timer cannot be had. */
static void
dom0_tty_arm(void)
{
	struct wl_event_loop	*loop;
	int			 i;

	if (dom0_tty == NULL && wl_dpy != NULL) {
		loop = wl_display_get_event_loop(wl_dpy);
		if (loop != NULL)
			dom0_tty = wl_event_loop_add_timer(loop, dom0_tty_cb,
			    NULL);
	}
	if (dom0_tty == NULL) {
		for (i = 0; i < DOM0_LINE_N; i++)
			dom0_typed[i] = (size_t)-1;
		return;
	}
	wl_event_source_timer_update(dom0_tty, DOM0_TTY_MS);
}

/* The stream to the monitor lost: the status line says so, typed again. */
void
dom0_lock_monitor_lost(void)
{
	if (!dom0_active)
		return;
	dom0_typed[DOM0_LINE_STATUS] = 0;
	dom0_tty_arm();
	dom0_lock_update_line(DOM0_LINE_STATUS);
}

/* The count of alerts waiting changed: type its line again. */
void
dom0_lock_alerts_changed(void)
{
	if (!dom0_active)
		return;
	dom0_typed[DOM0_LINE_ALERTS] = 0;
	dom0_tty_arm();
	dom0_lock_update_line(DOM0_LINE_ALERTS);
}

/* The status line changed: type it again. */
static void
dom0_status(bool fail)
{
	if (dom0_fail == fail)
		return;
	dom0_fail = fail;
	dom0_typed[DOM0_LINE_STATUS] = 0;
	dom0_tty_arm();
}

/*
 * Render (or re-render) one prompt line over one output's black cover.  The
 * line buffer spans the output width with the text centred; the node is
 * created on first use and its buffer swapped thereafter.  A missing font
 * leaves the black cover with no text, which still locks the screen.
 */
static void
dom0_lock_render_line(struct lock_output *lo, int idx)
{
	char			 text[128], anchor[128];
	struct wlr_buffer	*buf;
	uint32_t		 fg;
	int			 ow, oh, bw, lh, gap, block_h, y0, y, tw, x;

	if (lo->scene_tree == NULL || lo->output == NULL)
		return;
	if (!bar_font_ready())
		return;

	dom0_lock_line_text(idx, text, sizeof(text), &fg);
	if (dom0_typed[idx] < dom0_line_goal(idx, NULL, 0))
		text[dom0_typed[idx]] = '\0';

	/*
	 * Where the line starts is fixed, as on a teletype: the title and
	 * status are placed by their whole text, so typing them out grows
	 * them in place, and the password line by its empty field, so each
	 * '*' lands to the right and nothing moves.
	 */
	if (idx == DOM0_LINE_PASS)
		(void)snprintf(anchor, sizeof(anchor), "%s%s", DOM0_PASS_LABEL,
		    DOM0_CURSOR);
	else
		(void)dom0_line_goal(idx, anchor, sizeof(anchor));

	wlr_output_effective_resolution(lo->output, &ow, &oh);
	bw = ow / DOM0_SCALE;		/* the line buffer, before scaling */
	lh = bar_font_height();
	if (lh < 1)
		lh = 16;
	gap = lh;
	block_h = (DOM0_LINE_N * lh + (DOM0_LINE_N - 1) * gap) * DOM0_SCALE;
	y0 = (oh - block_h) / 2;
	if (y0 < 0)
		y0 = 0;
	y = y0 + idx * (lh + gap) * DOM0_SCALE;

	tw = bar_text_width(anchor);
	x = (bw - tw) / 2;
	if (x < 0)
		x = 0;

	buf = bar_text_buffer(text, bw, lh, x, fg, DOM0_BG_ARGB);
	if (buf == NULL)
		return;

	if (lo->dom0_line[idx] == NULL) {
		lo->dom0_line[idx] =
		    wlr_scene_buffer_create(lo->scene_tree, buf);
		if (lo->dom0_line[idx] == NULL) {
			wlr_buffer_drop(buf);
			return;
		}
		wlr_scene_buffer_set_filter_mode(lo->dom0_line[idx],
		    WLR_SCALE_FILTER_NEAREST);
	} else
		wlr_scene_buffer_set_buffer(lo->dom0_line[idx], buf);
	wlr_scene_buffer_set_dest_size(lo->dom0_line[idx], bw * DOM0_SCALE,
	    lh * DOM0_SCALE);

	wlr_scene_node_set_position(&lo->dom0_line[idx]->node, 0, y);

	/* The scene node holds a lock; release our reference. */
	wlr_buffer_drop(buf);
}

/* Render every prompt line on one output. */
static void
dom0_lock_render_output(struct lock_output *lo)
{
	int	i;

	for (i = 0; i < DOM0_LINE_N; i++)
		dom0_lock_render_line(lo, i);
}

/* Re-render every prompt line on every covered output. */
static void
dom0_lock_update(void)
{
	struct lock_output	*lo;

	wl_list_for_each(lo, &lock_outputs, link)
		dom0_lock_render_output(lo);
}

/* Re-render just one prompt line on every covered output (blink path). */
static void
dom0_lock_update_line(int idx)
{
	struct lock_output	*lo;

	wl_list_for_each(lo, &lock_outputs, link)
		dom0_lock_render_line(lo, idx);
}

/* Cursor blink: flip the phase and redraw only the password line. */
static int
dom0_blink_cb(void *data)
{
	(void)data;

	if (!dom0_active)
		return (0);
	dom0_cursor_on = !dom0_cursor_on;
	dom0_lock_update_line(DOM0_LINE_PASS);
	if (dom0_blink != NULL)
		wl_event_source_timer_update(dom0_blink, DOM0_BLINK_MS);
	return (0);
}

/*
 * Tear the native locker down after a correct password: destroy the covers
 * (and their prompt lines), restore the normal scene, and hand focus back.
 * Mirrors lock_unlock_handler for the ext-session-lock path.
 */
static void
dom0_lock_deactivate(void)
{
	if (!dom0_active)
		return;

	if (dom0_blink != NULL)
		wl_event_source_timer_update(dom0_blink, 0);	/* disarm */
	if (dom0_tty != NULL)
		wl_event_source_timer_update(dom0_tty, 0);

	dom0_active = false;
	locked = false;
	warnx("lock: the screen is unlocked");
	explicit_bzero(dom0_pass, sizeof(dom0_pass));
	dom0_pass_len = 0;
	dom0_nchars = 0;
	dom0_fail = false;

	lock_outputs_destroy_all();
	lock_show_normal();

	do_stack();
	seat_give_back();
}

/*
 * The monitor's verdict on the password sent (SCREEN_VERIFY): unlocked,
 * or refused and still locked.  arg: the lock it was typed on, still up.
 */

static void
dom0_verify_done(int rv, const char *err, void *arg)
{
	(void)err;
	if (!dom0_active ||
	    ans_lock_verdict(&dom0_ans, (uintptr_t)arg, rv) == ANS_LOCK_STALE)
		return;	/* a verdict for a lock gone: never this one's */
	dom0_typed[DOM0_LINE_STATUS] = 0;	/* READY. or the failure */
	dom0_tty_arm();
	if (rv == 0) {
		dom0_lock_deactivate();
		return;
	}

	/* The monitor lost: no verdict will ever come; said, not denied. */
	if (privsep_stream_dead()) {
		warnx("lock: the monitor is lost: unlock unavailable");
		dom0_lock_update();
		return;
	}
	/* Denied: clear the field, flag the failure, stay locked. */
	warnx("lock: the password was refused");
	dom0_status(true);
	dom0_cursor_on = true;
	dom0_lock_update();
}

/* The password to the monitor (SCREEN_VERIFY), its lock's generation. */
static void
dom0_verify_send(const char *pass, uintptr_t gen)
{
	privsep_async_screen_verify(pass, dom0_verify_done, (void *)gen);
}

/*
 * Submit the typed password to the root monitor, never waited on: its
 * verdict comes to dom0_verify_done.  The compositor holds no secret;
 * the password buffer is wiped the instant it is sent, on every path.
 * An empty entry is ignored; while the verdict is out the status says
 * CHECKING... and no key is taken.
 */
static void
dom0_lock_submit(void)
{
	if (!ans_lock_submit(&dom0_ans, dom0_pass, sizeof(dom0_pass),
	    &dom0_pass_len, dom0_verify_send))
		return;
	dom0_nchars = 0;
	dom0_typed[DOM0_LINE_STATUS] = 0;	/* CHECKING... */
	dom0_tty_arm();
	dom0_lock_update();
}

int
dom0_lock_active(void)
{
	return (dom0_active ? 1 : 0);
}

void
dom0_lock_activate(void)
{
	struct wl_event_loop	*loop;

	/* Already locked -- by us or a third-party ext-session-lock client. */
	if (locked)
		return;

	/*
	 * Pin + no-dump the password buffer once, before it holds a byte (the
	 * monitor_keys_ingest pattern).  Best effort, warn only: this is the
	 * UI's typing buffer, wiped on every submit/clear, not a held key --
	 * refusing to lock the screen over it would be the worse failure.
	 */
	if (!dom0_pinned) {
		if (mlock(dom0_pass, sizeof(dom0_pass)) != 0)
			warn("lock: mlock password buffer (may page to swap)");
#ifdef MADV_DONTDUMP
		{
			/* madvise wants whole pages: cover the buffer's. */
			long		pg = sysconf(_SC_PAGESIZE);
			uintptr_t	a, e;

			if (pg > 0) {
				a = (uintptr_t)dom0_pass & ~((uintptr_t)pg - 1);
				e = ((uintptr_t)dom0_pass + sizeof(dom0_pass) +
				    (uintptr_t)pg - 1) & ~((uintptr_t)pg - 1);
				if (madvise((void *)a, e - a,
				    MADV_DONTDUMP) != 0)
					warn("lock: madvise password buffer");
			}
		}
#endif
		dom0_pinned = true;
	}

	locked = true;
	warnx("lock: the screen is locked");
	dom0_active = true;
	ans_lock_new(&dom0_ans);	/* a verdict out before: not this one's */
	explicit_bzero(dom0_pass, sizeof(dom0_pass));
	dom0_pass_len = 0;
	dom0_nchars = 0;
	dom0_fail = false;
	dom0_cursor_on = true;
	memset(dom0_typed, 0, sizeof(dom0_typed));

	/* Hide the desktop + clear keyboard focus, then cover every output. */
	lock_hide_normal();
	lock_cover_all_outputs();
	dom0_tty_arm();
	dom0_lock_update();
	/* Every output shows the lock at one flip, when it can. */
	(void)output_commit_all("lock");

	/* Cursor blink, best effort: a static cursor is fine. */
	if (dom0_blink == NULL && wl_dpy != NULL) {
		loop = wl_display_get_event_loop(wl_dpy);
		if (loop != NULL)
			dom0_blink = wl_event_loop_add_timer(loop,
			    dom0_blink_cb, NULL);
	}
	if (dom0_blink != NULL)
		wl_event_source_timer_update(dom0_blink, DOM0_BLINK_MS);
}

/*
 * The world's mark, from the monitor: drawn on the lock from now, in dom0's
 * frame alone (doc/design-gfx-all-vm.md, "The trusted path").
 */
void
dom0_lock_mark(const struct world_mark *m)
{
	dom0_mark = *m;
	dom0_have_mark = true;
	warnx("lock: the world's mark came");
	if (dom0_active)
		dom0_lock_update();
}

/*
 * The lock key (MOD+Shift+Delete, "lock"): it raises the lock if none is up.
 * The lock's field takes keys from the start.  Under the lock the key does
 * nothing: it reaches dom0, never the field or a session.
 */
void
dom0_lock_key(void)
{
	dom0_lock_activate();
}

/*
 * Feed one key press to the locker: printable characters build the password,
 * Backspace deletes one (UTF-8-aware), Escape clears it, Enter submits.  The
 * caller (keyboard_handle_key) supplies the composed UTF-8 and the keysym; the
 * password bytes never leave this file except via the monitor RPC.
 */
void
dom0_lock_handle_key(xkb_keysym_t keysym, const char *utf8, size_t utf8_len)
{
	unsigned char	c0;

	if (!dom0_active)
		return;
	/* A verdict out: no key, so none is typed after a password sent. */
	if (!ans_lock_takes_keys(&dom0_ans))
		return;
	switch (keysym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		dom0_lock_submit();
		return;
	case XKB_KEY_BackSpace:
		if (dom0_pass_len > 0) {
			/* Drop one whole UTF-8 codepoint, not one byte. */
			while (dom0_pass_len > 0) {
				dom0_pass_len--;
				if (((unsigned char)dom0_pass[dom0_pass_len] &
				    0xc0) != 0x80)
					break;
			}
			/* Wipe the whole dropped codepoint. */
			explicit_bzero(dom0_pass + dom0_pass_len,
			    sizeof(dom0_pass) - dom0_pass_len);
			if (dom0_nchars > 0)
				dom0_nchars--;
		}
		dom0_status(false);
		dom0_lock_update();
		return;
	case XKB_KEY_Escape:
		explicit_bzero(dom0_pass, sizeof(dom0_pass));
		dom0_pass_len = 0;
		dom0_nchars = 0;
		dom0_status(false);
		dom0_lock_update();
		return;
	default:
		break;
	}

	/* Append a printable character; skip control chars and DEL. */
	if (utf8 == NULL || utf8_len == 0)
		return;
	c0 = (unsigned char)utf8[0];
	if (c0 < 0x20 || c0 == 0x7f)
		return;
	if (dom0_pass_len + utf8_len > KEYS_SCREEN_PASS_MAX)
		return;

	memcpy(dom0_pass + dom0_pass_len, utf8, utf8_len);
	dom0_pass_len += utf8_len;
	dom0_pass[dom0_pass_len] = '\0';
	dom0_nchars++;
	dom0_status(false);
	dom0_lock_update();
}

/*
 * Shutdown: stop the blink timer and wipe the password buffer.  Called from
 * lock_cleanup().
 */
void
dom0_lock_cleanup(void)
{
	if (sleep_timer != NULL) {
		wl_event_source_remove(sleep_timer);
		sleep_timer = NULL;
	}
	if (sleep_again_timer != NULL) {
		wl_event_source_remove(sleep_again_timer);
		sleep_again_timer = NULL;
	}
	if (dom0_blink != NULL) {
		wl_event_source_remove(dom0_blink);
		dom0_blink = NULL;
	}
	if (dom0_tty != NULL) {
		wl_event_source_remove(dom0_tty);
		dom0_tty = NULL;
	}
	explicit_bzero(dom0_pass, sizeof(dom0_pass));
	dom0_pass_len = 0;
	dom0_nchars = 0;
	dom0_active = false;
}

/* --- Sleep --------------------------------------------------------------- */

/*
 * F10's sleep and the lid's: the lock first, and the machine asked to
 * sleep only once each output has presented a frame committed after the
 * lock went up, so a wake shows the lock and never a frame from before
 * it.  An output that presents nothing in SLEEP_WAIT_MS (off, stalled)
 * is not waited for longer.  Then every real key up (main.c's
 * keyboard_handle_key says the last one, dom0_sleep_keys_up): a key let
 * go while the box sleeps (F10's s) is a USB keyboard's remote wake,
 * and wakes it at once; a key held past SLEEP_KEYS_MS is asked over.  The monitor sleeps it (SLEEP)
 * and answers on the wake; a refusal is an alert, the screen still
 * locked.  The power key does nothing from the ask to SLEEP_QUIET_MS
 * after the wake (the press that woke it), and a wake with the lid still
 * shut sleeps again after SLEEP_AGAIN_MS, time to open it.  An unlock
 * ends a sleep not yet asked.
 */
#define SLEEP_WAIT_MS	2000
#define SLEEP_KEYS_MS	5000
#define SLEEP_QUIET_MS	5000
#define SLEEP_AGAIN_MS	15000

/* Each output's wait for its lock frame, ended. */
static void
sleep_unwatch(void)
{
	struct lock_output	*lo;

	wl_list_for_each(lo, &lock_outputs, link)
		if (lo->sleep_waiting) {
			wl_list_remove(&lo->sleep_present.link);
			lo->sleep_waiting = false;
		}
}

/*
 * A sleep not yet asked, ended: its listeners and its timer, and a wake's
 * sleep again, so an unlock keeps the machine up with its lid shut.
 */
static void
sleep_stop(void)
{
	sleep_unwatch();
	if (sleep_timer != NULL)
		(void)wl_event_source_timer_update(sleep_timer, 0);
	if (sleep_again_timer != NULL)
		(void)wl_event_source_timer_update(sleep_again_timer, 0);
	sleep_pending = false;
	sleep_keys_wait = false;
}

/* ALERT_SLEEP_REFUSED raised for this NIC measurement (mon_nicm). */
static int	sleep_nicm_said;

static int
sleep_again(void *data)
{
	(void)data;
	if (lid_closed()) {
		warnx("lid: still closed");
		dom0_sleep();
	}
	return (0);
}

/* SLEEP's reply: the monitor's line of why the sleep ended. */
static char	sleep_why[HELPER_SLEEP_WHY];
static void	sleep_done(int, const char *, void *);

static void
sleep_go(void)
{
	sleep_stop();
	if (!locked) {
		warnx("sleep: lock gone, not slept");
		return;
	}
	warnx("sleep: lock shown, monitor asked");
	sleep_asked = true;
	privsep_async_sleep(sleep_why, sleep_done, NULL);
}

/*
 * SLEEP's answer, once the machine woke, or the monitor refused: never
 * waited on, so the loop draws and the clients run while the monitor
 * readies the sleep.
 */
static void
sleep_done(int rc, const char *err, void *arg)
{
	struct lock_output	*lo;

	(void)arg;
	if (rc != 0)
		privsep_sleep_line(sleep_last, sizeof(sleep_last), err);
	else
		(void)snprintf(sleep_last, sizeof(sleep_last), "%s",
		    sleep_why);
	if (rc != 0) {
		sleep_asked = false;
		warnx("sleep: not slept: %s", sleep_last);
		/* A NIC's measurement: once, not at each lid's ask again. */
		if (mon_nicm_sleep_alert(sleep_last, &sleep_nicm_said)) {
			guru_raise(ALERT_SLEEP_REFUSED, ALERT_OBJ_NONE, NULL,
			    1);
			guru_refresh();
		}
		return;
	}
	(void)mon_nicm_sleep_alert(NULL, &sleep_nicm_said);
	sleep_asked = false;
	sleep_woke = true;
	sleep_woke_ms = session_now_ms();
	warnx("sleep: awake");
	wl_list_for_each(lo, &lock_outputs, link)
		wlr_output_schedule_frame(lo->output);
	if (sleep_again_timer == NULL)
		sleep_again_timer = wl_event_loop_add_timer(
		    wl_display_get_event_loop(wl_dpy), sleep_again, NULL);
	if (sleep_again_timer != NULL)
		(void)wl_event_source_timer_update(sleep_again_timer,
		    SLEEP_AGAIN_MS);
}

/* The last sleep's line, empty before one. */
const char *
dom0_sleep_last(void)
{
	return (sleep_last);
}

/* The power key does nothing now: a sleep is being entered, or woke. */
bool
dom0_sleep_quiet(void)
{
	return (sleep_pending || sleep_asked || (sleep_woke &&
	    session_now_ms() - sleep_woke_ms < SLEEP_QUIET_MS));
}

/* The last key up, its event through: the machine asked. */
static void
sleep_keys_idle(void *data)
{
	(void)data;
	if (!sleep_pending)
		return;
	warnx("sleep: keys up, %llu ms",
	    (unsigned long long)(session_now_ms() - sleep_shown_ms));
	sleep_go();
}

void
dom0_sleep_keys_up(void)
{
	if (!sleep_pending || !sleep_keys_wait)
		return;
	sleep_keys_wait = false;
	if (wl_event_loop_add_idle(wl_display_get_event_loop(wl_dpy),
	    sleep_keys_idle, NULL) == NULL)
		sleep_keys_idle(NULL);
}

/*
 * Each output has its lock frame, or the wait for it is over: the
 * machine asked now, or once every key is up.
 */
static void
sleep_shown(void)
{
	sleep_unwatch();
	if (!keyboards_held() || sleep_timer == NULL) {
		warnx(keyboards_held() ? "sleep: keys held, asked anyway" :
		    "sleep: keys up");
		sleep_go();
		return;
	}
	warnx("sleep: keys held, wait");
	sleep_keys_wait = true;
	sleep_shown_ms = session_now_ms();
	(void)wl_event_source_timer_update(sleep_timer, SLEEP_KEYS_MS);
}

static void
sleep_present_handler(struct wl_listener *listener, void *data)
{
	struct lock_output		*lo = wl_container_of(listener, lo,
					    sleep_present);
	struct wlr_output_event_present	*ev = data;
	struct lock_output		*o;

	if (!ev->presented || (int32_t)(ev->commit_seq - lo->sleep_seq) <= 0)
		return;
	wl_list_remove(&lo->sleep_present.link);
	lo->sleep_waiting = false;
	wl_list_for_each(o, &lock_outputs, link)
		if (o->sleep_waiting)
			return;
	sleep_shown();
}

static int
sleep_timeout(void *data)
{
	(void)data;
	if (!sleep_pending)
		return (0);
	if (sleep_keys_wait) {
		warnx("sleep: keys held %d ms, asked anyway", SLEEP_KEYS_MS);
		sleep_go();
	} else {
		warnx("sleep: no lock frame in %d ms", SLEEP_WAIT_MS);
		sleep_shown();
	}
	return (0);
}

void
dom0_sleep(void)
{
	struct lock_output	*lo;
	int			 n = 0;

	/* The lock whatever else: a sleep pending or not, it locks. */
	dom0_lock_activate();
	if (sleep_pending)
		return;
	warnx("sleep: lock first");
	if (!locked) {
		warnx("sleep: lock failed, not slept");
		return;
	}
	sleep_pending = true;
	wl_list_for_each(lo, &lock_outputs, link) {
		if (!lo->output->enabled)
			continue;
		lo->sleep_seq = lo->output->commit_seq;
		lo->sleep_present.notify = sleep_present_handler;
		wl_signal_add(&lo->output->events.present, &lo->sleep_present);
		lo->sleep_waiting = true;
		wlr_output_schedule_frame(lo->output);
		n++;
	}
	if (sleep_timer == NULL)
		sleep_timer = wl_event_loop_add_timer(
		    wl_display_get_event_loop(wl_dpy), sleep_timeout, NULL);
	if (n == 0)
		sleep_shown();
	else if (sleep_timer != NULL)
		(void)wl_event_source_timer_update(sleep_timer, SLEEP_WAIT_MS);
}
