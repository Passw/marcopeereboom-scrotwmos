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
 * The dom0 XWayland stub.  The dom0 compositor runs no X11: sessions
 * bring their own XWayland inside their containers.  So the dom0 build
 * links this file instead of wl_xwayland.c and pulls in none of the X11
 * stack (no <wlr/xwayland.h>, no xcb, no libX11).  Every symbol here is a
 * no-op: ww->is_xwayland is never set true without a running XWayland, so
 * the guarded callers in main.c never reach these bodies -- they exist
 * only so the compositor links without the X11 lib.  Declarations and the
 * matching real bodies are in wl.h and wl_xwayland.c.
 */

#include "wl.h"

struct wlr_xwayland	*xwayland;		/* always NULL on dom0 */

void
xwayland_setup(struct wl_display *dpy, struct wlr_compositor *compositor)
{
	(void)dpy;
	(void)compositor;
	/* no XWayland on dom0 */
}

void
xwayland_cleanup(void)
{
}

struct wlr_surface *
xwl_surface(struct wl_win *ww)
{
	(void)ww;
	return (NULL);
}

void
xwl_activate(struct wl_win *ww, int activated)
{
	(void)ww;
	(void)activated;
}

void
xwl_configure(struct wl_win *ww, int x, int y, int w, int h)
{
	(void)ww;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
}

void
xwl_close(struct wl_win *ww)
{
	(void)ww;
}

int
xwl_close_stop(struct wl_win *ww)
{
	(void)ww;
	return (0);
}

void
xwl_kill(struct wl_win *ww)
{
	(void)ww;
}

void
xwl_set_fullscreen(struct wl_win *ww, int on)
{
	(void)ww;
	(void)on;
}

void
xwl_set_maximized(struct wl_win *ww, int on)
{
	(void)ww;
	(void)on;
}

const char *
xwl_display_name(void)
{
	return (NULL);
}
