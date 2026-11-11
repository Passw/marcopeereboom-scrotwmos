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

/* A stop's close: see wl_close.h. */

#include "wl_close.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_xdg_shell.h>

#define CLOSE_PIDS_MAX	64

/* A destroy watched: a client's or a toplevel's. */
struct close_watch {
	struct wl_listener	destroy;
	int			proxied;	/* a proxy's toplevel */
};

static int	close_clients;		/* asked, connected still */
static int	close_proxied;		/* a proxy's asked, open still */
static pid_t	close_pids[CLOSE_PIDS_MAX];
static int	close_npids;

static void
close_client_gone(struct wl_listener *l, void *data)
{
	struct close_watch	*w = wl_container_of(l, w, destroy);

	(void)data;
	wl_list_remove(&l->link);
	free(w);
	close_clients--;
}

static void
close_toplevel_gone(struct wl_listener *l, void *data)
{
	struct close_watch	*w = wl_container_of(l, w, destroy);

	(void)data;
	wl_list_remove(&l->link);
	if (w->proxied)
		close_proxied--;
	free(w);
}

static struct close_watch *
close_watch_new(wl_notify_func_t fn)
{
	struct close_watch	*w;

	if ((w = calloc(1, sizeof(*w))) != NULL)
		w->destroy.notify = fn;
	return (w);
}

/*
 * A toplevel is asked once: its watch says so.  A client's watch is
 * found the same way, one for all its toplevels.
 */
int
wl_close_toplevels(struct wlr_xdg_shell *shell, pid_t proxy)
{
	struct wlr_xdg_client	*c;
	struct wlr_xdg_surface	*s;
	struct close_watch	*w;
	pid_t			 pid;
	int			 n = 0, proxied;

	wl_list_for_each(c, &shell->clients, link) {
		wl_client_get_credentials(c->client, &pid, NULL, NULL);
		proxied = proxy > 0 && pid == proxy;
		wl_list_for_each(s, &c->surfaces, link) {
			if (s->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL ||
			    s->toplevel == NULL ||
			    wl_signal_get(&s->toplevel->events.destroy,
			    close_toplevel_gone) != NULL ||
			    (w = close_watch_new(close_toplevel_gone)) == NULL)
				continue;
			w->proxied = proxied;
			wl_signal_add(&s->toplevel->events.destroy,
			    &w->destroy);
			if (proxied)
				close_proxied++;
			else if (wl_client_get_destroy_listener(c->client,
			    close_client_gone) == NULL &&
			    (w = close_watch_new(close_client_gone)) != NULL) {
				wl_client_add_destroy_listener(c->client,
				    &w->destroy);
				close_clients++;
			}
			wlr_xdg_toplevel_send_close(s->toplevel);
			n++;
		}
	}
	return (n);
}

void
wl_close_pid(pid_t pid)
{
	int	i;

	if (pid <= 0)
		return;
	for (i = 0; i < close_npids; i++)
		if (close_pids[i] == pid)
			return;
	if (close_npids < CLOSE_PIDS_MAX)
		close_pids[close_npids++] = pid;
}

int
wl_close_left(void)
{
	int	i, left = close_clients + close_proxied;

	for (i = 0; i < close_npids; i++)
		if (kill(close_pids[i], 0) == 0 || errno == EPERM)
			left++;
	return (left);
}
