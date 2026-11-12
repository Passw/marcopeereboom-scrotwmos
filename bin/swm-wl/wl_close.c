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
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/*
 * A program whose windows' close is no quit: Chromium's browser takes
 * each close as the user's close of that window, drops it from its
 * session, and keeps only the last.  Its quit is SIGHUP to its browser
 * alone: it saves every window, exit_type "Normal".  Firefox keeps its
 * windows on a close to each, and dies unsaved on a signal.
 */
static const char	*close_by_hup[] = { "chromium", "chrome" };

static int
close_hup_takes(pid_t pid)
{
	char	path[32], comm[32];
	ssize_t	len;
	size_t	i;
	int	fd;

	if (snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid) >=
	    (int)sizeof(path) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	len = read(fd, comm, sizeof(comm) - 1);
	(void)close(fd);
	if (len <= 0)
		return (0);
	comm[len] = '\0';
	comm[strcspn(comm, "\n")] = '\0';
	for (i = 0; i < sizeof(close_by_hup) / sizeof(close_by_hup[0]); i++)
		if (strcmp(comm, close_by_hup[i]) == 0)
			return (1);
	return (0);
}

static int
close_pid_watched(pid_t pid)
{
	int	i;

	for (i = 0; i < close_npids; i++)
		if (close_pids[i] == pid)
			return (1);
	return (0);
}

int
wl_close_hup(pid_t pid)
{
	if (pid <= 0 || !close_hup_takes(pid))
		return (0);
	if (close_pid_watched(pid))
		return (1);
	/* No room to watch it: the close, as any program's. */
	if (close_npids == CLOSE_PIDS_MAX || kill(pid, SIGHUP) != 0)
		return (0);
	wl_close_pid(pid);
	return (1);
}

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
 * found the same way, one for all its toplevels.  A program that quits
 * on SIGHUP alone (wl_close_hup) has it once, and no close: its pid is
 * watched.
 */
int
wl_close_toplevels(struct wlr_xdg_shell *shell, pid_t proxy)
{
	struct wlr_xdg_client	*c;
	struct wlr_xdg_surface	*s;
	struct close_watch	*w;
	pid_t			 pid;
	int			 n = 0, proxied, hup;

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
			hup = !proxied && wl_close_hup(pid);
			if (proxied)
				close_proxied++;
			else if (!hup &&
			    wl_client_get_destroy_listener(c->client,
			    close_client_gone) == NULL &&
			    (w = close_watch_new(close_client_gone)) != NULL) {
				wl_client_add_destroy_listener(c->client,
				    &w->destroy);
				close_clients++;
			}
			if (!hup)
				wlr_xdg_toplevel_send_close(s->toplevel);
			n++;
		}
	}
	return (n);
}

void
wl_close_pid(pid_t pid)
{
	if (pid <= 0 || close_pid_watched(pid))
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
