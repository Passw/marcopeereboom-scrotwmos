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

/* An open menu and the pointer: see wl_menu.h. */

#include "wl_menu.h"

#include <stddef.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/version.h>

/*
 * What this reads of wlroots 0.20 (types/xdg_shell/wlr_xdg_popup.c,
 * 0.20.2 read): a menu's grab is wlr_xdg_popup_grab.pointer_grab on
 * wlr_xdg_shell.popup_grabs; its enter clears the focus on another
 * client's surface; its button ends the grab (popup_done to each menu)
 * only when no surface has the focus; its cancel, which
 * wlr_seat_pointer_end_grab calls, ends it as that does.  Another
 * wlroots: read those again, then move this.  test_compositor_e2e 9w
 * holds the behaviour.
 */
#if WLR_VERSION_MAJOR != 0 || WLR_VERSION_MINOR != 20
#error "wl_menu.c reads wlroots 0.20's popup grab: read wlr_xdg_popup.c again"
#endif

static struct wlr_xdg_shell	*menu_shell;
static struct wlr_seat		*menu_seat;
/*
 * The buttons held down.  Not the seat's button_count: wlroots zeroes
 * that on every pointer focus change (reset_buttons), and the grab
 * clears the focus at the first motion off the press's program.
 */
static unsigned int		 menu_held;
static int			 menu_open;	/* changed() last said */
static void			(*menu_changed)(int);
static struct wl_listener	 menu_grab_begin;
static struct wl_listener	 menu_grab_end;
static struct wl_listener	 menu_seat_destroy;

/* Whether grab is a menu's (a popup grab of this shell). */
static int
menu_is_grab(struct wlr_seat_pointer_grab *grab)
{
	struct wlr_xdg_popup_grab	*g;

	wl_list_for_each(g, &menu_shell->popup_grabs, link)
		if (&g->pointer_grab == grab)
			return (1);
	return (0);
}

static void
menu_say(int open)
{
	if (open == menu_open)
		return;
	menu_open = open;
	if (menu_changed != NULL)
		menu_changed(open);
}

static void
menu_begin(struct wl_listener *l, void *data)
{
	(void)l;
	if (menu_is_grab(data))
		menu_say(1);
}

static void
menu_end(struct wl_listener *l, void *data)
{
	(void)l;
	if (menu_is_grab(data))
		menu_say(0);
}

/* The seat gone: wlroots asserts none listens to it then. */
static void
menu_seat_gone(struct wl_listener *l, void *data)
{
	(void)l;
	(void)data;
	wl_list_remove(&menu_grab_begin.link);
	wl_list_remove(&menu_grab_end.link);
	wl_list_remove(&menu_seat_destroy.link);
	menu_seat = NULL;
	menu_shell = NULL;
}

void
wl_menu_init(struct wlr_xdg_shell *shell, struct wlr_seat *seat,
    void (*changed)(int))
{
	menu_shell = shell;
	menu_seat = seat;
	menu_changed = changed;
	menu_grab_begin.notify = menu_begin;
	wl_signal_add(&seat->events.pointer_grab_begin, &menu_grab_begin);
	menu_grab_end.notify = menu_end;
	wl_signal_add(&seat->events.pointer_grab_end, &menu_grab_end);
	menu_seat_destroy.notify = menu_seat_gone;
	wl_signal_add(&seat->events.destroy, &menu_seat_destroy);
}

struct wlr_xdg_popup_grab *
wl_menu_grab(void)
{
	struct wlr_xdg_popup_grab	*g;

	if (menu_shell == NULL || menu_seat == NULL)
		return (NULL);
	wl_list_for_each(g, &menu_shell->popup_grabs, link)
		if (g->seat == menu_seat &&
		    menu_seat->pointer_state.grab == &g->pointer_grab)
			return (g);
	return (NULL);
}

/* Whether surface is another program's than the open menu's. */
static int
menu_other(struct wlr_xdg_popup_grab *g, struct wlr_surface *surface)
{
	return (surface == NULL ||
	    wl_resource_get_client(surface->resource) != g->client);
}

void
wl_menu_pointer_enter(struct wlr_surface *surface, double sx, double sy)
{
	struct wlr_xdg_popup_grab	*g;

	g = wl_menu_grab();
	if (g != NULL && menu_held == 0 &&
	    menu_other(g, surface))
		wlr_seat_pointer_enter(menu_seat, surface, sx, sy);
	else
		wlr_seat_pointer_notify_enter(menu_seat, surface, sx, sy);
}

void
wl_menu_button(int pressed)
{
	if (pressed)
		menu_held++;
	else if (menu_held > 0)
		menu_held--;
}

unsigned int
wl_menu_held(void)
{
	return (menu_held);
}

void
wl_menu_press(struct wlr_surface *surface)
{
	struct wlr_xdg_popup_grab	*g;

	if ((g = wl_menu_grab()) != NULL && menu_other(g, surface))
		wlr_seat_pointer_end_grab(menu_seat);
}
