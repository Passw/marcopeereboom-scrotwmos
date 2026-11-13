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
 * A stop's close (lib/libsession/stop_order.h): each toplevel asked to
 * close once, mapped or not, as the user's own close; the clients asked
 * watched till each is gone.  A proxy's toplevels (xwayland-satellite's,
 * each an X11 window of another program) are watched each, the proxy
 * itself staying; an X11 program, its pid.  Chromium has SIGHUP to its
 * browser instead: a close is no quit to it, each window closed is
 * dropped from its session.  Behind a proxy too: its browser found in
 * /proc, its windows (by class) asked once it is gone.
 */

#ifndef WL_CLOSE_H
#define WL_CLOSE_H

#include <sys/types.h>

struct wlr_xdg_shell;

/* Asks each toplevel of shell not asked yet to close; returns how many. */
int	wl_close_toplevels(struct wlr_xdg_shell *, pid_t proxy);

/*
 * SIGHUP to pid, once, and its pid watched, if it is a program that
 * quits on it alone and not on a close (Chromium's browser); 1 if so,
 * its windows asked.  0: the close, as any program's.
 */
int	wl_close_hup(pid_t);

/* An X11 program asked to close, watched by its pid. */
void	wl_close_pid(pid_t);

/* The asked still up: clients connected, proxy toplevels, X11 pids. */
int	wl_close_left(void);

#endif /* WL_CLOSE_H */
