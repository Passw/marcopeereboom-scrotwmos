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
 * An open menu and the pointer, one way for swm-wl and scrotwmd.  A
 * menu (xdg_popup with a grab) has the keys and the pointer of the
 * program that opened it.  wlroots' grab clears the pointer focus on
 * any other program's surface (xdg_pointer_grab_enter), so with gvim's
 * menu open Firefox had no hover, no scroll and no click, and closes
 * the menu only on a press over no surface (xdg_pointer_grab_button),
 * a press nobody gets.  Here the pointer enters the surface under it,
 * whoever's; the menu stays open, as it does for the keys; a press
 * outside the menu's program closes it (popup_done) and goes on to the
 * surface under the pointer.  A held button keeps the grab's way: the
 * press's surface has the pointer until the release.
 */

#ifndef WL_MENU_H
#define WL_MENU_H

struct wlr_seat;
struct wlr_surface;
struct wlr_xdg_shell;
struct wlr_xdg_popup_grab;

/*
 * The shell whose menus, the seat they grab; changed, if not NULL, is
 * called with 1 when a menu takes the seat's pointer and 0 when the
 * last lets it go (scrotwmd tells dom0: BUS_MSG_MENU).
 */
void	wl_menu_init(struct wlr_xdg_shell *, struct wlr_seat *,
	    void (*changed)(int));

/* The open menu's grab of the seat's pointer, NULL with none. */
struct wlr_xdg_popup_grab *wl_menu_grab(void);

/* The pointer enters surface (not NULL) at sx, sy: past the grab. */
void	wl_menu_pointer_enter(struct wlr_surface *, double, double);

/*
 * Each button event, pressed or released, as it comes, whoever has it:
 * the held buttons, which keep the grab's way.
 */
void	wl_menu_button(int);

/* How many buttons are held down. */
unsigned int	wl_menu_held(void);

/*
 * A press, before it is sent: over surface, NULL for none of this
 * seat's (a gap, another compositor's window).  Outside the menu's
 * program, the menu closes.
 */
void	wl_menu_press(struct wlr_surface *);

#endif /* WL_MENU_H */
