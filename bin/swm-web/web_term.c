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
 * PTY management for the web backend.
 *
 * Each PTY master fd is adopted into the libwebsockets event loop as
 * a raw file descriptor.  When data arrives, lws fires
 * LWS_CALLBACK_RAW_RX_FILE immediately — no polling, no latency.
 */

#include "web.h"

/*
 * Adopt the PTY master fd into the lws event loop.
 * Called after term_spawn() once the lws context and vhost exist.
 */
void
term_adopt_pty(struct web_win *ww)
{
	lws_sock_file_fd_type	sfd;

	if (ww->pty_fd < 0 || ws_vhost == NULL)
		return;

	sfd.filefd = ww->pty_fd;
	ww->pty_wsi = lws_adopt_descriptor_vhost(ws_vhost,
	    LWS_ADOPT_RAW_FILE_DESC, sfd, "raw-pty", NULL);
	if (ww->pty_wsi == NULL) {
		warnx("lws_adopt_descriptor_vhost failed for win %d", ww->id);
		return;
	}

	lws_set_opaque_user_data(ww->pty_wsi, ww);
}

/*
 * Spawn a new terminal window.
 * Creates a PTY, forks a shell, allocates a web_win, inserts into
 * the managed/workspace/focus lists, marks layout dirty, and adopts
 * the PTY fd into the lws event loop for event-driven I/O.
 */
struct web_win *
term_spawn(const char *shell)
{
	struct web_win		*ww;
	struct swm_win		*win, *w;
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct winsize		 wsz;
	pid_t			 pid;
	int			 flags, master;

	if (shell == NULL)
		shell = "/bin/sh";

	/* Default terminal size; updated when layout is computed. */
	memset(&wsz, 0, sizeof(wsz));
	wsz.ws_col = 80;
	wsz.ws_row = 24;

	pid = forkpty(&master, NULL, NULL, &wsz);
	if (pid < 0) {
		warn("forkpty");
		return (NULL);
	}

	if (pid == 0) {
		/* Child: exec shell as login shell. */
		const char	*sh, *base;
		char		 loginarg[256];

		sh = getenv("SHELL");
		if (sh == NULL)
			sh = shell;

		unsetenv("LD_PRELOAD");
		setenv("TERM", "xterm-256color", 1);

		/*
		 * Prefix argv[0] with '-' to make it a login shell.
		 * This sources /etc/profile and ~/.profile so the
		 * environment matches the user's real session (TMPDIR,
		 * PATH, etc. — tmux needs TMPDIR to find its socket).
		 */
		base = strrchr(sh, '/');
		base = base ? base + 1 : sh;
		snprintf(loginarg, sizeof(loginarg), "-%s", base);

		execlp(sh, loginarg, (char *)NULL);
		err(1, "execlp %s", sh);
		/* NOTREACHED */
	}

	/* Parent: create web_win. */
	if ((ww = calloc(1, sizeof(*ww))) == NULL)
		err(1, "term_spawn: calloc");

	win = &ww->w;
	ww->id = next_win_id++;
	ww->pty_fd = master;
	ww->pid = pid;
	ww->term_wsi = NULL;
	ww->pty_wsi = NULL;
	ww->outsize = LWS_PRE + 32768;
	if ((ww->outbuf = malloc(ww->outsize)) == NULL)
		err(1, "term_spawn: malloc outbuf");
	ww->outlen = 0;

	/* Set master fd non-blocking. */
	flags = fcntl(master, F_GETFL);
	if (flags == -1)
		err(1, "fcntl F_GETFL");
	if (fcntl(master, F_SETFL, flags | O_NONBLOCK) == -1)
		err(1, "fcntl F_SETFL");

	/* Fill in swm_win base fields. */
	win->handle = (uint64_t)ww->id;
	win->s = s;
	win->main = win;
	win->parent = NULL;
	win->focus_redirect = NULL;
	win->mapped = true;
	win->mapping = 0;
	win->unmapping = 0;
	win->state = 1;		/* NormalState equivalent */
	win->bordered = true;
	win->maxstackmax = false;
	win->normalmax = false;
	win->gravity = SWM_GRAVITY_NORTH_WEST;
	win->accepts_focus = true;
	win->can_delete = true;
	win->take_focus = false;
	win->urgent = false;

	if ((win->class_name = strdup("web-term")) == NULL)
		err(1, "term_spawn: strdup");
	if ((win->instance_name = strdup("swm-web")) == NULL)
		err(1, "term_spawn: strdup");
	if ((win->win_name = strdup("terminal")) == NULL)
		err(1, "term_spawn: strdup");

	win->type = SWM_WT_NORMAL;
	win->ewmh_flags = 0;
	win->quirks = 0;

	/* Initial geometry (overwritten by layout). */
	X(win) = 0;
	Y(win) = 0;
	WIDTH(win) = 640;
	HEIGHT(win) = 480;
	win->g_float = win->g;
	win->g_floatref_root = true;
	win->g_float_xy_valid = false;

	/* Assign to focused workspace.  r_focus is set in setup_screen()
	 * before the event loop and never cleared, so it is always valid
	 * here -- the rest of this backend dereferences it unguarded too. */
	ws = s->r_focus->ws;
	win->ws = ws;

	/* Insert into managed list. */
	TAILQ_INSERT_TAIL(&s->managed, win, manage_entry);
	s->managed_count++;

	/* Insert into workspace winlist. */
	{
	extern int	spawn_position;
	if (ws->focus && spawn_position == SWM_STACK_ABOVE)
		TAILQ_INSERT_AFTER(&ws->winlist, ws->focus, win, entry);
	else if (ws->focus && spawn_position == SWM_STACK_BELOW)
		TAILQ_INSERT_BEFORE(ws->focus, win, entry);
	else
		TAILQ_INSERT_TAIL(&ws->winlist, win, entry);
	}

	/* Insert into focus list. */
	if (s->focus && (w = TAILQ_FIRST(&s->fl)))
		TAILQ_INSERT_AFTER(&s->fl, w, win, focus_entry);
	else
		TAILQ_INSERT_HEAD(&s->fl, win, focus_entry);

	/* Insert into priority list. */
	if (s->focus && (w = TAILQ_FIRST(&s->priority)))
		TAILQ_INSERT_AFTER(&s->priority, w, win, priority_entry);
	else
		TAILQ_INSERT_HEAD(&s->priority, win, priority_entry);

	/* Set focus to this window. */
	set_focus(s, win);
	set_ws_focus(ws, win);

	/* Adopt PTY fd into lws event loop for event-driven I/O. */
	term_adopt_pty(ww);

	layout_dirty = 1;

	warnx("spawned terminal id=%d pid=%d", ww->id, (int)ww->pid);
	return (ww);
}

/*
 * Destroy a terminal window.
 * Sends SIGHUP to the child, closes the PTY, removes from all lists, frees.
 */
void
term_destroy(struct web_win *ww)
{
	struct swm_win		*win = &ww->w;
	struct swm_screen	*s = win->s;
	struct swm_win		*focus_next;
	int			 id = ww->id;

	warnx("destroying terminal id=%d", id);

	/* Kill child process. */
	if (ww->pid > 0) {
		kill(ww->pid, SIGHUP);
		ww->pid = -1;
	}

	/*
	 * Close the PTY fd.  If lws adopted it (pty_wsi != NULL), let lws
	 * handle the fd — closing it behind lws's back corrupts its poll
	 * set and can knock out unrelated wsis (including the control
	 * WebSocket).  Schedule the raw wsi for async destruction; lws
	 * will close the fd and fire RAW_CLOSE_FILE.  Clear the opaque
	 * pointer so that callback won't dereference freed memory.
	 */
	if (ww->pty_wsi) {
		lws_set_opaque_user_data(ww->pty_wsi, NULL);
		lws_set_timeout(ww->pty_wsi, PENDING_TIMEOUT_CLOSE_ACK,
		    LWS_TO_KILL_ASYNC);
		ww->pty_wsi = NULL;
		ww->pty_fd = -1;	/* lws owns the fd now */
	} else if (ww->pty_fd >= 0) {
		close(ww->pty_fd);
		ww->pty_fd = -1;
	}

	/*
	 * Detach the terminal WebSocket.  Null the pss back-pointer
	 * so any pending WRITEABLE callback won't dereference freed memory.
	 */
	if (ww->term_pss)
		ww->term_pss->ww = NULL;
	ww->term_pss = NULL;
	ww->term_wsi = NULL;

	/* Find next focus before removing. */
	focus_next = get_focus_other(win);

	/* Remove from all lists. */
	TAILQ_REMOVE(&win->ws->winlist, win, entry);
	TAILQ_REMOVE(&s->managed, win, manage_entry);
	s->managed_count--;
	TAILQ_REMOVE(&s->fl, win, focus_entry);
	TAILQ_REMOVE(&s->priority, win, priority_entry);
	if (HIDDEN(win))
		TAILQ_REMOVE(&s->iconified, win, iconify_entry);

	/* Update focus. */
	if (s->focus == win)
		set_focus(s, focus_next);
	if (win->ws->focus == win) {
		/*
		 * set_ws_focus() returns early if win is NULL, so we
		 * must clear ws->focus ourselves to avoid a dangling
		 * pointer that causes send_bar() to read freed memory
		 * (garbage in the bar text → invalid UTF-8 → browser
		 * disconnects per RFC 6455 §7.1.1).
		 */
		if (focus_next)
			set_ws_focus(win->ws, focus_next);
		else
			win->ws->focus = NULL;
	}

	/* Free strings and buffers. */
	free(ww->outbuf);
	free(win->class_name);
	free(win->instance_name);
	free(win->win_name);
	free(ww);

	send_destroy(id);
	layout_dirty = 1;
}

/*
 * Reap exited child processes and destroy their windows.
 */
void
term_reap_children(void)
{
	struct swm_win		*w, *wnext;
	struct web_win		*ww;
	struct swm_screen	*s = &wscr.base;
	pid_t			 pid;
	int			 status;

	for (;;) {
		pid = waitpid(-1, &status, WNOHANG);
		if (pid <= 0)
			break;

		/* Find the web_win with this PID. */
		for (w = TAILQ_FIRST(&s->managed); w != NULL; w = wnext) {
			wnext = TAILQ_NEXT(w, manage_entry);
			ww = WEB_WIN(w);
			if (ww->pid == pid) {
				ww->pid = -1;	/* already reaped */
				/*
				 * If mark_dead() already queued this
				 * window (PTY EOF arrived before SIGCHLD),
				 * skip it — the main loop drain will call
				 * term_destroy().  Calling it here too
				 * would double-free.
				 */
				if (!ww->dead)
					term_destroy(ww);
				break;
			}
		}
	}
}

/*
 * Resize a terminal's PTY to match its layout geometry.
 */
void
term_resize(struct web_win *ww, int cols, int rows)
{
	struct winsize	wsz;

	if (ww->pty_fd < 0)
		return;

	if (cols > 65535)
		cols = 65535;
	if (rows > 65535)
		rows = 65535;

	memset(&wsz, 0, sizeof(wsz));
	wsz.ws_col = cols;
	wsz.ws_row = rows;
	wsz.ws_xpixel = WIDTH(&ww->w);
	wsz.ws_ypixel = HEIGHT(&ww->w);

	ioctl(ww->pty_fd, TIOCSWINSZ, &wsz);
}
