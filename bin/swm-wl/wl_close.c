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

#include <sys/syscall.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
static int	close_xfds[CLOSE_PIDS_MAX];	/* a proxy's, on SIGHUP */
static int	close_nxfds;
static int	close_xfound;		/* looked for once */

/*
 * A program whose windows' close is no quit: Chromium's browser takes
 * each close as the user's close of that window, drops it from its
 * session, and keeps only the last.  Its quit is SIGHUP to its browser
 * alone: it saves every window, exit_type "Normal".  Firefox keeps its
 * windows on a close to each, and dies unsaved on a signal.
 *
 * One rule, two names: its browser by comm (each channel's binary is
 * chromium or chrome), and its X11 windows by class (WM_CLASS's second
 * string, the app_id xwayland-satellite gives each): its desktop file's
 * base name, the first letter capitalized, as Chromium sets it
 * (shell_integration_linux.cc GetProgramClassClass): chromium,
 * chromium-browser, google-chrome, google-chrome-beta and -unstable, a
 * profile's chromium-<profile> or google-chrome-<profile>; each starts
 * with one of close_hup_class, case aside.  --user-data-dir names the
 * instance, the first string, not the class.  A class set by hand
 * (--class) is not known: those windows have the close, as any
 * program's.
 */
static const char	*close_by_hup[] = { "chromium", "chrome" };
static const char	*close_hup_class[] = { "chromium", "google-chrome" };

/* The comm of process name ("self" or a pid) in /proc; -1 if unread. */
static int
close_comm(const char *name, char *comm, size_t size)
{
	char	path[32];
	ssize_t	len;
	int	fd;

	if (snprintf(path, sizeof(path), "/proc/%s/comm", name) >=
	    (int)sizeof(path) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	len = read(fd, comm, size - 1);
	(void)close(fd);
	if (len <= 0)
		return (-1);
	comm[len] = '\0';
	comm[strcspn(comm, "\n")] = '\0';
	return (0);
}

static int
close_hup_name(const char *comm)
{
	size_t	i;

	for (i = 0; i < sizeof(close_by_hup) / sizeof(close_by_hup[0]); i++)
		if (strcmp(comm, close_by_hup[i]) == 0)
			return (1);
	return (0);
}

static int
close_hup_takes(pid_t pid)
{
	char	name[16], comm[32];

	(void)snprintf(name, sizeof(name), "%d", (int)pid);
	return (close_comm(name, comm, sizeof(comm)) == 0 &&
	    close_hup_name(comm));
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

/* The parent of process name ("self" or a pid), its pid in *pid; -1. */
static pid_t
close_parent(const char *name, pid_t *pid)
{
	char	path[32], buf[512], *p;
	ssize_t	len;
	int	fd, id, ppid;

	if (snprintf(path, sizeof(path), "/proc/%s/stat", name) >=
	    (int)sizeof(path) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	len = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (len <= 0)
		return (-1);
	buf[len] = '\0';
	/* "pid (comm) state ppid ...": comm may hold ')' too. */
	if ((p = strrchr(buf, ')')) == NULL || sscanf(buf, "%d", &id) != 1 ||
	    sscanf(p + 1, " %*c %d", &ppid) != 1)
		return (-1);
	*pid = id;
	return (ppid);
}

/*
 * Whether pid is a program of ours: started by us, or by one we
 * started.  Another program's Chromium has no signal of ours.
 */
static int
close_ours(pid_t pid, pid_t me)
{
	char	name[16];
	pid_t	id;
	int	depth;

	for (depth = 0; depth < 64 && pid > 1; depth++) {
		(void)snprintf(name, sizeof(name), "%d", (int)pid);
		if ((pid = close_parent(name, &id)) == me)
			return (1);
	}
	return (0);
}

static int
close_is_client(struct wlr_xdg_shell *shell, pid_t pid)
{
	struct wlr_xdg_client	*c;
	pid_t			 cp;

	wl_list_for_each(c, &shell->clients, link) {
		wl_client_get_credentials(c->client, &cp, NULL, NULL);
		if (cp == pid)
			return (1);
	}
	return (0);
}

/*
 * A browser of ours behind a proxy: comm Chromium's, its parent's not
 * (the browser, not its zygote or a renderer), started by us or by one
 * we started, and no client of ours (its windows the proxy's).
 */
static int
close_proxy_takes(struct wlr_xdg_shell *shell, const char *name, pid_t me,
    pid_t proxy, pid_t *pidp)
{
	char	pname[16], comm[32];
	pid_t	pid, ppid;

	if ((ppid = close_parent(name, &pid)) < 0 || pid == me ||
	    pid == proxy || close_comm(name, comm, sizeof(comm)) != 0 ||
	    !close_hup_name(comm))
		return (0);
	(void)snprintf(pname, sizeof(pname), "%d", (int)ppid);
	if ((close_comm(pname, comm, sizeof(comm)) == 0 &&
	    close_hup_name(comm)) || !close_ours(pid, me) ||
	    close_is_client(shell, pid))
		return (0);
	*pidp = pid;
	return (1);
}

/*
 * A proxy's toplevels are X11 windows of other programs, the proxy their
 * client: the toplevel names no pid.  So Chromium's browsers of ours
 * behind it (close_proxy_takes) are found in /proc, once, and have
 * SIGHUP by a pidfd, kept: a pid in /proc may be another process's by
 * the time its pidfd opens, so the pidfd's is checked again before the
 * signal (stop_order.c stop_kids_hup).  None when /proc is not of our
 * pid namespace.
 */
static void
close_proxy_hup(struct wlr_xdg_shell *shell, pid_t proxy)
{
	DIR		*d;
	struct dirent	*e;
	pid_t		 me = getpid(), pid, again;
	int		 fd;

	close_xfound = 1;
	if (close_parent("self", &pid) < 0 || pid != me ||
	    (d = opendir("/proc")) == NULL)
		return;
	while (close_nxfds < CLOSE_PIDS_MAX && (e = readdir(d)) != NULL) {
		if (e->d_name[0] < '1' || e->d_name[0] > '9' ||
		    !close_proxy_takes(shell, e->d_name, me, proxy, &pid))
			continue;
		if ((fd = (int)syscall(SYS_pidfd_open, (long)pid, 0L)) < 0)
			continue;
		if (!close_proxy_takes(shell, e->d_name, me, proxy, &again) ||
		    again != pid || syscall(SYS_pidfd_send_signal, (long)fd,
		    (long)SIGHUP, NULL, 0L) != 0) {
			(void)close(fd);
			continue;
		}
		close_xfds[close_nxfds++] = fd;
	}
	(void)closedir(d);
}

/*
 * The browsers close_proxy_hup signalled up still.  A pidfd reads once
 * its process has ended, reaped or not; its pidfd is closed then.
 */
static int
close_proxy_up(void)
{
	struct pollfd	pfd;
	int		i, up = 0;

	for (i = 0; i < close_nxfds; i++) {
		if (close_xfds[i] < 0)
			continue;
		pfd.fd = close_xfds[i];
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 0) == 0)
			up++;
		else {
			(void)close(close_xfds[i]);
			close_xfds[i] = -1;
		}
	}
	return (up);
}

static int
close_hup_class_of(const char *app_id)
{
	size_t	i;

	if (app_id == NULL)
		return (0);
	for (i = 0; i < sizeof(close_hup_class) / sizeof(close_hup_class[0]);
	    i++)
		if (strncasecmp(app_id, close_hup_class[i],
		    strlen(close_hup_class[i])) == 0)
			return (1);
	return (0);
}

/*
 * Whether a proxy's toplevel waits: Chromium's window, while a browser
 * that had SIGHUP is up.  It goes with its browser; a close to it would
 * be the user's close of that window.  Another program's has the close.
 */
static int
close_proxy_waits(struct wlr_xdg_shell *shell, pid_t proxy,
    struct wlr_xdg_toplevel *t)
{
	if (!close_xfound)
		close_proxy_hup(shell, proxy);
	return (close_hup_class_of(t->app_id) && close_proxy_up() > 0);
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
 * watched.  Behind a proxy, such a program has it at the first of the
 * proxy's toplevels, and its windows are asked only once it is gone
 * (close_proxy_waits); the proxy's other toplevels at once.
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
			    (proxied &&
			    close_proxy_waits(shell, proxy, s->toplevel)) ||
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
	int	i, left = close_clients + close_proxied + close_proxy_up();

	for (i = 0; i < close_npids; i++)
		if (kill(close_pids[i], 0) == 0 || errno == EPERM)
			left++;
	return (left);
}
