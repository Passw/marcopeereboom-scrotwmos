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
 * Web backend for scrotwmos.
 *
 * Serves a browser-based tiling terminal multiplexer:
 *   - HTTP on port 8080 serves the UI (www/index.html)
 *   - WebSocket "control" protocol carries layout/keybind JSON
 *   - WebSocket "terminal" protocol carries per-PTY binary I/O
 *   - Raw file descriptors: PTY master fds are adopted into the lws
 *     event loop for zero-latency, fully event-driven I/O.
 *
 * Uses libswm for tiling layout computation.
 */

#include "web.h"

#ifndef SWM_NAME
#define SWM_NAME	"scrotwmos"
#endif
#ifndef SWM_VERSION
#define SWM_VERSION	"0.1.0"
#endif

/* --- Globals ------------------------------------------------------------- */

struct swm_ctx		*ctx;
struct web_screen	wscr;
struct lws		*ctrl_wsi;
struct lws_vhost	*ws_vhost;
int			layout_dirty = 1;
int			next_win_id = 1;
volatile sig_atomic_t	running = 1;
volatile sig_atomic_t	got_sigchld = 0;

static struct lws_context	*ws_ctx;
static int			 screen_w = WEB_DEFAULT_WIDTH;
static int			 screen_h = WEB_DEFAULT_HEIGHT;
static int			 listen_port = WEB_DEFAULT_PORT;
static time_t			 last_bar_time;

/* Control message queue (FIFO, drained in WRITEABLE). */
struct ctrl_msg {
	TAILQ_ENTRY(ctrl_msg)	entry;
	unsigned char		*data;		/* LWS_PRE + payload */
	size_t			 len;		/* payload length after LWS_PRE */
};
TAILQ_HEAD(ctrl_msg_list, ctrl_msg);
static struct ctrl_msg_list	ctrl_msgs = TAILQ_HEAD_INITIALIZER(ctrl_msgs);

/*
 * Pending destroy queue.
 *
 * lws callbacks must not call term_destroy() directly — that queues
 * control messages and calls lws_callback_on_writable() from inside
 * lws_service(), which can corrupt lws's internal wsi iteration and
 * knock out unrelated connections (including the control WebSocket).
 *
 * Instead, callbacks mark windows dead and enqueue them here.  The
 * main loop drains the queue between lws_service() calls.
 */
TAILQ_HEAD(destroy_list, web_win);
static struct destroy_list	destroy_pending =
    TAILQ_HEAD_INITIALIZER(destroy_pending);

/* --- Helpers ------------------------------------------------------------- */

/*
 * Mark a window for deferred destruction.
 * Safe to call from inside lws callbacks — the actual term_destroy()
 * happens from the main loop, outside lws_service().
 */
static void
mark_dead(struct web_win *ww)
{
	if (ww->dead)
		return;		/* already queued */
	ww->dead = true;
	TAILQ_INSERT_TAIL(&destroy_pending, ww, destroy_entry);
}

struct web_win *
find_web_win(int id)
{
	struct swm_win	*w;

	TAILQ_FOREACH(w, &wscr.base.managed, manage_entry) {
		if (WEB_WIN(w)->id == id)
			return (WEB_WIN(w));
	}
	return (NULL);
}

/*
 * Compute tiling layout and resize PTYs.
 */
void
do_stack(void)
{
	struct swm_win	*w;
	struct web_win	*ww;
	int		 cols, rows;

	swm_stack(ctx, wscr.base.r);

	/* Resize PTYs to match computed geometry. */
	TAILQ_FOREACH(w, &wscr.base.r->ws->winlist, entry) {
		if (HIDDEN(w))
			continue;
		ww = WEB_WIN(w);
		/*
		 * Rough cell estimate: 8px wide, 16px tall.
		 * The browser sends the real size via WebSocket resize
		 * after fitAddon.fit() measures the actual font metrics.
		 */
		cols = WIDTH(w) / 8;
		rows = HEIGHT(w) / 16;
		if (cols < 1) cols = 1;
		if (rows < 1) rows = 1;
		term_resize(ww, cols, rows);
	}
}

/* --- Control protocol: outgoing messages --------------------------------- */

static void
ctrl_queue(const char *msg, size_t len)
{
	struct ctrl_msg	*cm;

	if (ctrl_wsi == NULL || len > WEB_CTRLBUF_SIZE)
		return;

	if ((cm = malloc(sizeof(*cm))) == NULL)
		return;
	if ((cm->data = malloc(LWS_PRE + len)) == NULL) {
		free(cm);
		return;
	}
	memcpy(cm->data + LWS_PRE, msg, len);
	cm->len = len;
	TAILQ_INSERT_TAIL(&ctrl_msgs, cm, entry);
	lws_callback_on_writable(ctrl_wsi);
}

void
send_layout(void)
{
	struct swm_win	*w;
	struct web_win	*ww;
	char		 buf[WEB_CTRLBUF_SIZE];
	char		*p = buf;
	int		 rem = sizeof(buf);
	int		 n, first = 1;

	n = snprintf(p, rem, "{\"type\":\"layout\",\"windows\":[");
	if (n >= rem)
		return;
	p += n; rem -= n;

	TAILQ_FOREACH(w, &wscr.base.r->ws->winlist, entry) {
		ww = WEB_WIN(w);
		if (HIDDEN(w))
			continue;
		if (!first) {
			if (rem < 2)
				return;
			*p++ = ',';
			rem--;
		}
		first = 0;
		n = snprintf(p, rem,
		    "{\"id\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,"
		    "\"bordered\":%s,\"focused\":%s,\"fullscreen\":%s}",
		    ww->id, X(w), Y(w), WIDTH(w), HEIGHT(w),
		    w->bordered ? "true" : "false",
		    win_focused(w) ? "true" : "false",
		    FULLSCREEN(w) ? "true" : "false");
		if (n >= rem)
			return;
		p += n;
		rem -= n;
	}

	n = snprintf(p, rem, "]}");
	if (n >= rem)
		return;
	p += n;

	ctrl_queue(buf, (size_t)(p - buf));
}

void
send_spawn(int id)
{
	char	buf[128];
	int	n;

	n = snprintf(buf, sizeof(buf), "{\"type\":\"spawn\",\"id\":%d}", id);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return;
	ctrl_queue(buf, (size_t)n);
}

void
send_destroy(int id)
{
	char	buf[128];
	int	n;

	n = snprintf(buf, sizeof(buf), "{\"type\":\"destroy\",\"id\":%d}", id);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return;
	ctrl_queue(buf, (size_t)n);
}

/*
 * Hide/show a window in the browser without destroying it.
 * Used for workspace switching and iconify — preserves the browser-side
 * terminal instance (scrollback, WebSocket connection) so switching back
 * is instant.
 */
void
send_hide(int id)
{
	char	buf[128];
	int	n;

	n = snprintf(buf, sizeof(buf), "{\"type\":\"hide\",\"id\":%d}", id);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return;
	ctrl_queue(buf, (size_t)n);
}

void
send_show(int id)
{
	char	buf[128];
	int	n;

	n = snprintf(buf, sizeof(buf), "{\"type\":\"show\",\"id\":%d}", id);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return;
	ctrl_queue(buf, (size_t)n);
}

/*
 * Send config values to the browser so it matches spectrwm rendering.
 */
static void
send_config(void)
{
	extern int	border_width;
	extern int	tile_gap;
	extern bool	bar_enabled;
	extern int	bar_border_width;

	char	buf[512];
	int	n;

	/*
	 * bar_height: font_height + 2*(bar_border_width + padding).
	 * With 14px monospace font, ~18px line height, + 2*(1+2) = 24px.
	 */
	n = snprintf(buf, sizeof(buf),
	    "{\"type\":\"config\","
	    "\"border_width\":%d,"
	    "\"tile_gap\":%d,"
	    "\"bar_height\":%d,"
	    "\"bar_border_width\":%d,"
	    "\"bar_enabled\":%s}",
	    border_width, tile_gap,
	    18 + 2 * (bar_border_width + 2),
	    bar_border_width,
	    bar_enabled ? "true" : "false");
	if (n > 0 && (size_t)n < sizeof(buf))
		ctrl_queue(buf, (size_t)n);
}

/*
 * Build and send status bar text to the browser.
 *
 * Follows the same chain as x11_bar.c bar_draw():
 *   bar_fmt_expand()  — expand strftime sequences
 *   bar_fmt()         — build default format if bar_format is NULL
 *   bar_replace()     — expand +X format sequences
 *
 * The X11 backend then splits into sections and renders with Xft;
 * we just send the final text as JSON for the browser to display.
 */
static void
send_bar(void)
{
	char	fmtexp[SWM_BAR_MAX];
	char	fmtnew[SWM_BAR_MAX];
	char	bar[SWM_BAR_MAX];
	char	buf[SWM_BAR_MAX * 2 + 128];
	int	n, ws_idx;

	extern bool	bar_enabled;

	if (wscr.base.r == NULL || ctrl_wsi == NULL)
		return;

	if (!bar_enabled)
		return;

	/* Refresh the stacker string. */
	if (wscr.base.r->ws && wscr.base.r->ws->cur_layout &&
	    wscr.base.r->ws->cur_layout->l_string)
		wscr.base.r->ws->cur_layout->l_string(wscr.base.r->ws);

	/*
	 * Same chain as bar_draw() in x11_bar.c:
	 * 1. bar_fmt_expand: expand strftime sequences (%H:%M etc.)
	 * 2. bar_fmt: build default format or use bar_format
	 * 3. bar_replace: expand +L, +S, +W etc.
	 */
	bar_fmt_expand(fmtexp, sizeof(fmtexp));
	bar_fmt(fmtexp, fmtnew, wscr.base.r, sizeof(fmtnew));
	bar[0] = '\0';
	bar_replace(fmtnew, bar, wscr.base.r, sizeof(bar));

	/* Current workspace index. */
	ws_idx = wscr.base.r->ws ? wscr.base.r->ws->idx : 0;

	/*
	 * Escape the bar text for JSON.
	 * Handle quotes and backslashes.
	 */
	{
		char	escaped[SWM_BAR_MAX * 2];
		char	*ep = escaped;
		char	*sp = bar;

		while (*sp && ep < escaped + sizeof(escaped) - 2) {
			if (*sp == '"' || *sp == '\\')
				*ep++ = '\\';
			*ep++ = *sp++;
		}
		*ep = '\0';

		n = snprintf(buf, sizeof(buf),
		    "{\"type\":\"bar\",\"text\":\"%s\",\"ws\":%d}",
		    escaped, ws_idx);
	}

	if (n > 0 && (size_t)n < sizeof(buf))
		ctrl_queue(buf, (size_t)n);
}

/* --- Actions ------------------------------------------------------------- */

static void
action_switch_ws(int ws_idx)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r = s->r;
	struct swm_workspace	*ws, *old_ws;
	struct swm_win		*w;

	ws = get_workspace(s, ws_idx);
	if (ws == NULL || r == NULL)
		return;

	/* Browser CSS handles bar space; don't double-count. */
	ws->bar_enabled = false;

	old_ws = r->ws;
	if (old_ws == ws)
		return;

	warnx("switch workspace: %d -> %d", old_ws->idx + 1, ws_idx + 1);

	/*
	 * Hide windows from the old workspace.  The browser keeps the
	 * xterm.js instances and WebSocket connections alive so
	 * scrollback is preserved when switching back.
	 */
	TAILQ_FOREACH(w, &old_ws->winlist, entry) {
		if (!HIDDEN(w))
			send_hide(WEB_WIN(w)->id);
	}

	/* Detach old workspace from region. */
	old_ws->r = NULL;

	/* Track prior workspace for ws_prior action. */
	r->ws_prior = old_ws;

	/* Attach new workspace. */
	r->ws = ws;
	ws->r = r;

	/* Set focus to the workspace's remembered focus. */
	set_focus(s, ws->focus);

	/*
	 * Show windows for the new workspace.  If a window has never
	 * been seen by the browser, handleLayout will create it via
	 * createWindow() when the layout message arrives.
	 */
	TAILQ_FOREACH(w, &ws->winlist, entry) {
		if (!HIDDEN(w))
			send_show(WEB_WIN(w)->id);
	}

	layout_dirty = 1;
}

static void
action_spawn_term(void)
{
	struct web_win	*ww;

	ww = term_spawn(NULL);
	if (ww) {
		do_stack();
		send_spawn(ww->id);
		send_layout();
		send_bar();
		layout_dirty = 0;	/* already handled */
	}
}

static void
action_close_win(void)
{
	struct swm_screen	*s = &wscr.base;

	if (s->focus == NULL)
		return;

	/*
	 * Defer destruction to the main loop — we're inside an lws
	 * callback (CALLBACK_RECEIVE).  The main loop drains the
	 * pending-destroy queue and then recomputes layout.
	 */
	mark_dead(WEB_WIN(s->focus));
}

static void
action_focus_next(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (s->focus == NULL)
		return;

	w = TAILQ_NEXT(s->focus, entry);
	if (w == NULL)
		w = TAILQ_FIRST(&s->focus->ws->winlist);
	if (w == NULL || w == s->focus)
		return;

	set_focus(s, w);
	set_ws_focus(w->ws, w);
	send_layout();
	send_bar();
}

static void
action_focus_prev(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (s->focus == NULL)
		return;

	w = TAILQ_PREV(s->focus, swm_win_list, entry);
	if (w == NULL)
		w = TAILQ_LAST(&s->focus->ws->winlist, swm_win_list);
	if (w == NULL || w == s->focus)
		return;

	set_focus(s, w);
	set_ws_focus(w->ws, w);
	send_layout();
	send_bar();
}

static void
action_cycle_layout(void)
{
	extern struct swm_layout	*layout_order[];
	extern int			 layout_order_count;
	struct swm_workspace		*ws;
	int				 i;

	ws = wscr.base.r->ws;
	if (ws == NULL)
		return;

	/* Find current layout in order, advance to next. */
	for (i = 0; i < layout_order_count; i++) {
		if (ws->cur_layout == layout_order[i]) {
			i = (i + 1) % layout_order_count;
			ws->cur_layout = layout_order[i];
			break;
		}
	}

	layout_dirty = 1;
}

static void
action_swap_main(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*cur, *main_w;
	struct swm_workspace	*ws;

	if (s->focus == NULL)
		return;

	cur = s->focus;
	ws = cur->ws;
	main_w = TAILQ_FIRST(&ws->winlist);

	if (main_w == NULL || main_w == cur)
		return;

	/*
	 * Swap cur and main_w in the winlist.
	 * Save cur's successor before removing so we can insert
	 * main_w at cur's original position.
	 */
	{
	struct swm_win	*after_cur;

	after_cur = TAILQ_NEXT(cur, entry);

	TAILQ_REMOVE(&ws->winlist, cur, entry);
	TAILQ_REMOVE(&ws->winlist, main_w, entry);

	/* cur goes to head (main_w's old position). */
	TAILQ_INSERT_HEAD(&ws->winlist, cur, entry);

	/* main_w goes to cur's old position. */
	if (after_cur)
		TAILQ_INSERT_BEFORE(after_cur, main_w, entry);
	else
		TAILQ_INSERT_TAIL(&ws->winlist, main_w, entry);
	}

	layout_dirty = 1;
}

static void
action_master_grow(void)
{
	struct swm_workspace	*ws = wscr.base.r->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERGROW);
	layout_dirty = 1;
}

static void
action_master_shrink(void)
{
	struct swm_workspace	*ws = wscr.base.r->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERSHRINK);
	layout_dirty = 1;
}

static void
action_master_add(void)
{
	struct swm_workspace	*ws = wscr.base.r->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERADD);
	layout_dirty = 1;
}

static void
action_master_del(void)
{
	struct swm_workspace	*ws = wscr.base.r->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERDEL);
	layout_dirty = 1;
}

static void
action_layout_vertical(void)
{
	extern struct swm_layout	layouts[];
	struct swm_workspace		*ws = wscr.base.r->ws;

	if (ws == NULL)
		return;
	ws->cur_layout = &layouts[SWM_V_STACK];
	layout_dirty = 1;
}

static void
action_layout_horizontal(void)
{
	extern struct swm_layout	layouts[];
	struct swm_workspace		*ws = wscr.base.r->ws;

	if (ws == NULL)
		return;
	ws->cur_layout = &layouts[SWM_H_STACK];
	layout_dirty = 1;
}

static void
action_float_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w = s->focus;

	if (w == NULL)
		return;

	if (ABOVE(w))
		w->ewmh_flags &= ~SWM_F_ABOVE;
	else {
		store_float_geom(w);
		w->ewmh_flags |= SWM_F_ABOVE;
	}

	layout_dirty = 1;
}

static void
action_swap_next(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*sw, *w;
	struct swm_win_list	*wl;

	if (s->focus == NULL || FULLSCREEN(s->focus))
		return;

	sw = s->focus;
	wl = &sw->ws->winlist;

	/* Find next non-hidden window (matching spectrwm swapwin). */
	w = TAILQ_NEXT(sw, entry);
	while (w != NULL && HIDDEN(w))
		w = TAILQ_NEXT(w, entry);

	TAILQ_REMOVE(wl, sw, entry);
	if (w == NULL)
		TAILQ_INSERT_HEAD(wl, sw, entry);	/* wrap to head */
	else
		TAILQ_INSERT_AFTER(wl, w, sw, entry);

	layout_dirty = 1;
}

static void
action_swap_prev(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*sw, *w;
	struct swm_win_list	*wl;

	if (s->focus == NULL || FULLSCREEN(s->focus))
		return;

	sw = s->focus;
	wl = &sw->ws->winlist;

	/* Find previous non-hidden window (matching spectrwm swapwin). */
	w = TAILQ_PREV(sw, swm_win_list, entry);
	while (w != NULL && HIDDEN(w))
		w = TAILQ_PREV(w, swm_win_list, entry);

	TAILQ_REMOVE(wl, sw, entry);
	if (w == NULL)
		TAILQ_INSERT_TAIL(wl, sw, entry);	/* wrap to tail */
	else
		TAILQ_INSERT_BEFORE(w, sw, entry);

	layout_dirty = 1;
}

static void
action_ws_next(void)
{
	struct swm_region	*r = wscr.base.r;
	int			 next_idx;

	extern int	workspace_limit;

	if (r == NULL || r->ws == NULL)
		return;

	next_idx = (r->ws->idx + 1) % workspace_limit;
	action_switch_ws(next_idx);
}

static void
action_ws_prev(void)
{
	struct swm_region	*r = wscr.base.r;
	int			 prev_idx;

	extern int	workspace_limit;

	if (r == NULL || r->ws == NULL)
		return;

	prev_idx = (r->ws->idx + workspace_limit - 1) % workspace_limit;
	action_switch_ws(prev_idx);
}

static void
action_ws_prior(void)
{
	struct swm_region	*r = wscr.base.r;

	if (r == NULL || r->ws_prior == NULL)
		return;

	action_switch_ws(r->ws_prior->idx);
}

/*
 * Send focused window to a different workspace.
 * Matches spectrwm send_to_ws() / win_to_ws().
 */
static void
action_mvws(int ws_idx)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws, *old_ws;
	struct swm_win		*w, *nfw;

	if (s->focus == NULL)
		return;

	w = s->focus;
	old_ws = w->ws;
	ws = get_workspace(s, ws_idx);
	if (ws == NULL || old_ws == ws)
		return;

	/* Browser CSS handles bar space; don't double-count. */
	ws->bar_enabled = false;

	/* Find next window to focus on old workspace. */
	nfw = get_focus_other(w);

	/* Move window from old workspace to new. */
	TAILQ_REMOVE(&old_ws->winlist, w, entry);
	TAILQ_INSERT_TAIL(&ws->winlist, w, entry);
	w->ws = ws;

	/* Set focus on new workspace. */
	ws->focus = w;

	/* Update focus on old workspace. */
	if (old_ws->focus == w)
		old_ws->focus = nfw;
	set_focus(s, nfw);
	set_ws_focus(old_ws, nfw);

	/* Hide the moved window in the browser. */
	send_hide(WEB_WIN(w)->id);

	layout_dirty = 1;
}

/*
 * Toggle fullscreen on focused window.
 * Matches spectrwm fullscreen_toggle() — entering fullscreen clears
 * maximize; the browser renders the window over the entire viewport.
 */
static void
action_fullscreen_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w = s->focus;

	if (w == NULL)
		return;

	w->ewmh_flags ^= SWM_F_FULLSCREEN;

	/* Entering fullscreen clears maximize (matching spectrwm). */
	if (FULLSCREEN(w))
		w->ewmh_flags &= ~SWM_F_MAXIMIZED;

	layout_dirty = 1;
}

/*
 * Toggle maximize on focused window.
 * Matches spectrwm maximize_toggle() — skips fullscreen windows.
 */
static void
action_maximize_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w = s->focus;

	if (w == NULL || FULLSCREEN(w))
		return;

	w->ewmh_flags ^= SWM_F_MAXIMIZED;
	layout_dirty = 1;
}

/*
 * Iconify (minimize) the focused window.
 * Matches spectrwm iconify() — sets HIDDEN flag, adds to iconified
 * list, focuses the next window.
 */
static void
action_iconify(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w, *nfw;

	w = s->focus;
	if (w == NULL)
		return;

	/* Find next window to focus. */
	nfw = get_focus_other(w);

	/* Set HIDDEN flag. */
	w->ewmh_flags |= SWM_F_HIDDEN;

	/* Add to iconified list. */
	TAILQ_INSERT_HEAD(&s->iconified, w, iconify_entry);

	/*
	 * Update focus.  set_ws_focus() returns early when nfw is NULL,
	 * so explicitly clear ws->focus to avoid a dangling pointer
	 * when this was the last window on the workspace.
	 */
	if (w->ws->focus == w)
		w->ws->focus = nfw;
	set_focus(s, nfw);
	if (nfw)
		set_ws_focus(w->ws, nfw);

	/* Tell browser to hide the window. */
	send_hide(WEB_WIN(w)->id);

	layout_dirty = 1;
}

/*
 * Uniconify (restore) the most recently iconified window on the
 * current workspace.  Matches spectrwm uniconify_quick().
 */
static void
action_uniconify(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct swm_win		*w;

	if (wscr.base.r == NULL)
		return;

	ws = wscr.base.r->ws;

	/* Find first iconified window on current workspace. */
	TAILQ_FOREACH(w, &s->iconified, iconify_entry) {
		if (w->ws == ws)
			break;
	}

	if (w == NULL)
		return;

	/* Clear HIDDEN flag. */
	w->ewmh_flags &= ~SWM_F_HIDDEN;

	/* Remove from iconified list. */
	TAILQ_REMOVE(&s->iconified, w, iconify_entry);

	/* Focus the restored window. */
	set_focus(s, w);
	set_ws_focus(ws, w);

	/* Tell browser to show the window. */
	send_show(WEB_WIN(w)->id);

	layout_dirty = 1;
}

/* --- Handle incoming control messages ------------------------------------ */

static void
handle_control_msg(const char *msg, size_t len)
{
	/* Simple JSON parsing — messages are small and well-structured. */
	char		 action[64];
	int		 n, w, h;

	(void)len;

	if (sscanf(msg, "{\"type\":\"key\",\"action\":\"%63[^\"]\"}", action) == 1) {
		int	focus_id;

		if (strcmp(action, "spawn_term") == 0)
			action_spawn_term();
		else if (sscanf(action, "focus_win,%d", &focus_id) == 1) {
			struct web_win		*fw;
			struct swm_screen	*s = &wscr.base;

			fw = find_web_win(focus_id);
			if (fw && s->focus != &fw->w) {
				set_focus(s, &fw->w);
				set_ws_focus(fw->w.ws, &fw->w);
				send_layout();
				send_bar();
			}
		} else if (strcmp(action, "focus_next") == 0)
			action_focus_next();
		else if (strcmp(action, "focus_prev") == 0)
			action_focus_prev();
		else if (strcmp(action, "cycle_layout") == 0)
			action_cycle_layout();
		else if (strcmp(action, "close_win") == 0)
			action_close_win();
		else if (strcmp(action, "swap_main") == 0)
			action_swap_main();
		else if (strcmp(action, "master_grow") == 0)
			action_master_grow();
		else if (strcmp(action, "master_shrink") == 0)
			action_master_shrink();
		else if (strcmp(action, "master_add") == 0)
			action_master_add();
		else if (strcmp(action, "master_del") == 0)
			action_master_del();
		else if (strcmp(action, "layout_vertical") == 0)
			action_layout_vertical();
		else if (strcmp(action, "layout_horizontal") == 0)
			action_layout_horizontal();
		else if (strcmp(action, "float_toggle") == 0)
			action_float_toggle();
		else if (strcmp(action, "swap_next") == 0)
			action_swap_next();
		else if (strcmp(action, "swap_prev") == 0)
			action_swap_prev();
		else if (strcmp(action, "fullscreen_toggle") == 0)
			action_fullscreen_toggle();
		else if (strcmp(action, "maximize_toggle") == 0)
			action_maximize_toggle();
		else if (strcmp(action, "iconify") == 0)
			action_iconify();
		else if (strcmp(action, "uniconify") == 0)
			action_uniconify();
		else if (strcmp(action, "bar_toggle") == 0) {
			extern bool	bar_enabled;
			bar_enabled = !bar_enabled;
			send_config();
			layout_dirty = 1;
		} else if (strcmp(action, "quit") == 0)
			running = 0;
		else if (strncmp(action, "mvws_", 5) == 0)
			action_mvws(atoi(action + 5));
		else if (strncmp(action, "ws_", 3) == 0) {
			if (strcmp(action + 3, "next") == 0)
				action_ws_next();
			else if (strcmp(action + 3, "prev") == 0)
				action_ws_prev();
			else if (strcmp(action + 3, "prior") == 0)
				action_ws_prior();
			else
				action_switch_ws(atoi(action + 3));
		} else
			warnx("unknown action: %s", action);
	} else if ((n = sscanf(msg, "{\"type\":\"resize\",\"w\":%d,\"h\":%d}",
	    &w, &h)) == 2) {
		if (w > 0 && h > 0) {
			screen_w = w;
			screen_h = h;
			WIDTH(wscr.base.r) = w;
			HEIGHT(wscr.base.r) = h;
			wscr.base.r->g_usable = wscr.base.r->g;
			layout_dirty = 1;
		}
	}
}

/* --- WebSocket callbacks ------------------------------------------------- */

static int
callback_http(struct lws *wsi, enum lws_callback_reasons reason,
    void *user, void *in, size_t len)
{
	(void)wsi;
	(void)user;
	(void)in;
	(void)len;

	switch (reason) {
	case LWS_CALLBACK_HTTP:
		/* Handled by the mount. */
		break;
	default:
		break;
	}
	return (0);
}

static int
callback_control(struct lws *wsi, enum lws_callback_reasons reason,
    void *user, void *in, size_t len)
{
	(void)user;

	switch (reason) {
	case LWS_CALLBACK_ESTABLISHED:
		/*
		 * Only one control client allowed — matches spectrwm's
		 * one-WM-per-display model.  Reject additional connections.
		 */
		if (ctrl_wsi != NULL) {
			warnx("control WebSocket rejected: already connected");
			return (-1);
		}
		warnx("control WebSocket connected");
		ctrl_wsi = wsi;
		/* Send config, then initial layout. */
		send_config();
		layout_dirty = 1;
		break;

	case LWS_CALLBACK_RECEIVE:
		handle_control_msg((const char *)in, len);
		break;

	case LWS_CALLBACK_SERVER_WRITEABLE:
		{
		struct ctrl_msg	*cm;

		cm = TAILQ_FIRST(&ctrl_msgs);
		if (cm) {
			lws_write(wsi, cm->data + LWS_PRE, cm->len,
			    LWS_WRITE_TEXT);
			TAILQ_REMOVE(&ctrl_msgs, cm, entry);
			free(cm->data);
			free(cm);
			/* More messages? Request another WRITEABLE. */
			if (!TAILQ_EMPTY(&ctrl_msgs))
				lws_callback_on_writable(wsi);
		}
		}
		break;

	case LWS_CALLBACK_CLOSED:
		warnx("control WebSocket disconnected");
		if (ctrl_wsi == wsi)
			ctrl_wsi = NULL;
		break;

	default:
		break;
	}
	return (0);
}

static int
callback_terminal(struct lws *wsi, enum lws_callback_reasons reason,
    void *user, void *in, size_t len)
{
	struct term_pss	*pss = (struct term_pss *)user;
	struct web_win	*ww;
	int		 id, cols, rows;

	switch (reason) {
	case LWS_CALLBACK_ESTABLISHED:
		pss->ww = NULL;
		break;

	case LWS_CALLBACK_RECEIVE:
		if (pss->ww == NULL) {
			/*
			 * First message: text frame with window ID.
			 * Format: {"id":N} or just the number.
			 */
			if (sscanf((const char *)in, "{\"id\":%d}", &id) == 1 ||
			    sscanf((const char *)in, "%d", &id) == 1) {
				ww = find_web_win(id);
				if (ww && ww->term_wsi != NULL) {
					warnx("terminal WebSocket: win %d "
					    "already attached, rejecting",
					    id);
					return (-1);
				}
				if (ww) {
					pss->ww = ww;
					ww->term_wsi = wsi;
					ww->term_pss = pss;
					warnx("terminal WebSocket attached "
					    "to win %d", id);
					/*
					 * Flush any data already buffered
					 * from the PTY (shell prompt etc.).
					 */
					if (ww->outlen > 0)
						lws_callback_on_writable(wsi);
				} else {
					warnx("terminal WebSocket: unknown "
					    "win %d", id);
					return (-1);
				}
			} else if (sscanf((const char *)in,
			    "{\"type\":\"resize\",\"cols\":%d,\"rows\":%d}",
			    &cols, &rows) == 2) {
				/* resize before attach — ignore */
			}
			break;
		}

		/* Check for resize message (text frame). */
		if (lws_frame_is_binary(wsi) == 0 &&
		    sscanf((const char *)in,
		    "{\"type\":\"resize\",\"cols\":%d,\"rows\":%d}",
		    &cols, &rows) == 2) {
			term_resize(pss->ww, cols, rows);
			break;
		}

		/* Terminal input: write to PTY. */
		if (pss->ww->pty_fd >= 0) {
			if (write(pss->ww->pty_fd, in, len) < 0 &&
			    errno != EAGAIN)
				warnx("write to pty failed");
		}
		break;

	case LWS_CALLBACK_SERVER_WRITEABLE:
		if (pss->ww == NULL)
			break;
		ww = pss->ww;
		if (ww->outlen > 0) {
			lws_write(wsi, ww->outbuf + LWS_PRE, ww->outlen,
			    LWS_WRITE_BINARY);
			ww->outlen = 0;
		}
		break;

	case LWS_CALLBACK_CLOSED:
		if (pss->ww) {
			warnx("terminal WebSocket detached from win %d",
			    pss->ww->id);
			pss->ww->term_wsi = NULL;
			pss->ww->term_pss = NULL;
			pss->ww = NULL;
		}
		break;

	default:
		break;
	}
	return (0);
}

/*
 * Raw PTY file descriptor callback.
 *
 * PTY master fds are adopted into the lws event loop.  When the PTY
 * has data, lws fires LWS_CALLBACK_RAW_RX_FILE immediately — zero
 * latency, no polling.  We buffer the data and request WRITEABLE on
 * the terminal WebSocket.
 */
static int
callback_raw_pty(struct lws *wsi, enum lws_callback_reasons reason,
    void *user, void *in, size_t len)
{
	struct web_win	*ww;
	size_t		 avail;
	ssize_t		 n;

	(void)user;
	(void)in;
	(void)len;

	switch (reason) {
	case LWS_CALLBACK_RAW_RX_FILE:
		/*
		 * PTY fd is readable.  lws does NOT read the data for
		 * raw file descriptors — len is always 0.  We must
		 * read() ourselves.
		 */
		ww = (struct web_win *)lws_get_opaque_user_data(wsi);
		if (ww == NULL || ww->dead || ww->pty_fd < 0)
			break;

		avail = ww->outsize - LWS_PRE - ww->outlen;
		if (avail == 0)
			break;	/* buffer full, drain first */

		n = read(ww->pty_fd, ww->outbuf + LWS_PRE + ww->outlen,
		    avail);
		if (n > 0) {
			ww->outlen += (size_t)n;
			if (ww->term_wsi)
				lws_callback_on_writable(ww->term_wsi);
		} else if (n == 0 || (n < 0 && errno != EAGAIN &&
		    errno != EINTR)) {
			/*
			 * EOF or error — child exited.
			 * Detach from lws (return -1 closes this
			 * wsi) and defer destruction to main loop.
			 */
			lws_set_opaque_user_data(wsi, NULL);
			ww->pty_wsi = NULL;
			ww->pty_fd = -1;
			mark_dead(ww);
			return (-1);
		}
		break;

	case LWS_CALLBACK_RAW_CLOSE_FILE:
		ww = (struct web_win *)lws_get_opaque_user_data(wsi);
		if (ww) {
			warnx("PTY raw fd closed for win %d", ww->id);
			ww->pty_wsi = NULL;
			ww->pty_fd = -1;
			mark_dead(ww);
		}
		break;

	default:
		break;
	}
	return (0);
}

/* --- Protocol table ------------------------------------------------------ */

static struct lws_protocols protocols[] = {
	{ "http",	callback_http,		0,			0, 0, NULL, 0 },
	{ "control",	callback_control,	sizeof(struct ctrl_pss),	WEB_CTRLBUF_SIZE, 0, NULL, 0 },
	{ "terminal",	callback_terminal,	sizeof(struct term_pss),	WEB_OUTBUF_SIZE, 0, NULL, 0 },
	{ "raw-pty",	callback_raw_pty,	0,			4096, 0, NULL, 0 },
	LWS_PROTOCOL_LIST_TERM
};

/* --- Signal handlers ----------------------------------------------------- */

static void
sig_handler(int sig)
{
	if (sig == SIGCHLD)
		got_sigchld = 1;
	else
		running = 0;
}

/* --- Screen / region setup ----------------------------------------------- */

static void
setup_screen(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r;

	s->idx = 0;

	if ((r = calloc(1, sizeof(struct web_region))) == NULL)
		err(1, "setup_screen: calloc region");

	TAILQ_INIT(&s->rl);
	TAILQ_INIT(&s->orl);
	RB_INIT(&s->workspaces);
	TAILQ_INIT(&s->priority);
	TAILQ_INIT(&s->fl);
	TAILQ_INIT(&s->iconified);
	TAILQ_INIT(&s->managed);

	X(r) = 0;
	Y(r) = 0;
	WIDTH(r) = screen_w;
	HEIGHT(r) = screen_h;
	r->g_usable = r->g;
	r->s = s;
	r->has_bar = false;	/* browser CSS handles bar space */

	TAILQ_INSERT_TAIL(&s->rl, r, entry);

	/* Assign workspace 0 to this region. */
	r->ws = get_workspace(s, 0);
	r->ws->r = r;
	{
		extern struct swm_layout	layouts[];
		r->ws->cur_layout = &layouts[SWM_V_STACK];
	}

	s->r = r;
	s->r_focus = r;
	s->focus = NULL;
	s->managed_count = 0;

	/* Wire ctx->screens. */
	ctx->screens = s;
	ctx->num_screens = 1;
}

/* --- Main ---------------------------------------------------------------- */

int
main(int argc, char **argv)
{
	struct lws_context_creation_info	info;
	struct sigaction			sa;
	int					ch;
	char					wwwpath[PATH_MAX];
	char					*p;

	while ((ch = getopt(argc, argv, "p:w:h:")) != -1) {
		switch (ch) {
		case 'p':
			listen_port = atoi(optarg);
			break;
		case 'w':
			screen_w = atoi(optarg);
			break;
		case 'h':
			screen_h = atoi(optarg);
			break;
		default:
			fprintf(stderr,
			    "usage: swm-web [-p port] [-w width] [-h height]\n");
			return (1);
		}
	}

	warnx("Welcome to " SWM_NAME " web backend V" SWM_VERSION);

	/* Signal handlers. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGCHLD, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	/* Initialize libswm. */
	ctx = swm_init(NULL, NULL, NULL);
	if (ctx == NULL)
		errx(1, "swm_init failed");

	/*
	 * Configure bar and workspace settings to match spectrwm defaults.
	 * Do NOT set bar_format — leave it NULL so bar_fmt() builds the
	 * same default format string spectrwm uses:
	 *   +N:+I +S <+D> {+M} clock +C:+T +F +64W +A +V
	 */
	{
		extern bool	bar_enabled;
		extern int	bar_height;
		extern int	bar_border_width;
		extern bool	stack_enabled;
		extern bool	clock_enabled;
		extern char	*clock_format;
		extern bool	window_class_enabled;
		extern bool	window_instance_enabled;
		extern bool	window_name_enabled;
		extern int	workspace_limit;

		bar_enabled = true;
		bar_border_width = 1;
		/* 18px line height + 2*(1 border + 2 padding) = 24px */
		bar_height = 18 + 2 * (bar_border_width + 2);

		/* Match spectrwm defaults. */
		stack_enabled = true;
		clock_enabled = true;
		window_class_enabled = true;
		window_instance_enabled = true;
		window_name_enabled = false;
		workspace_limit = 10;

		/* Clock format — copied from spectrwm load_defaults(). */
		free(clock_format);
		if ((clock_format = strdup("%a %b %d %R %Z %Y")) == NULL)
			err(1, "clock_format: strdup");

	}

	/* Set default mark strings (copied from X11 backend setup_marks). */
	{
		extern char	*stack_mark_vertical;
		extern char	*stack_mark_vertical_flip;
		extern char	*stack_mark_vertical_center;
		extern char	*stack_mark_vertical_center_flip;
		extern char	*stack_mark_horizontal;
		extern char	*stack_mark_horizontal_flip;
		extern char	*stack_mark_horizontal_center;
		extern char	*stack_mark_horizontal_center_flip;
		extern char	*stack_mark_max;
		extern char	*stack_mark_floating;
		extern char	*focus_mark_none;
		extern char	*focus_mark_normal;
		extern char	*focus_mark_floating;
		extern char	*focus_mark_free;
		extern char	*focus_mark_maximized;

#define SETMARK(var, val) do {					\
	if ((var) == NULL && ((var) = strdup(val)) == NULL)	\
		err(1, "setup_marks: strdup");			\
} while (0)

		SETMARK(stack_mark_floating, "[~]");
		SETMARK(stack_mark_max, "[ ]");
		SETMARK(stack_mark_vertical, "[|]");
		SETMARK(stack_mark_vertical_flip, "[>]");
		SETMARK(stack_mark_vertical_center, "(|)");
		SETMARK(stack_mark_vertical_center_flip, "(>)");
		SETMARK(stack_mark_horizontal, "[-]");
		SETMARK(stack_mark_horizontal_flip, "[v]");
		SETMARK(stack_mark_horizontal_center, "(-)");
		SETMARK(stack_mark_horizontal_center_flip, "(v)");
		SETMARK(focus_mark_none, "");
		SETMARK(focus_mark_normal, "");
		SETMARK(focus_mark_floating, "(f)");
		SETMARK(focus_mark_free, "(*)");
		SETMARK(focus_mark_maximized, "(m)");

#undef SETMARK
	}

	/* Set up screen and region. */
	setup_screen();

	/*
	 * Disable per-workspace bar reservation for all workspaces.
	 * The browser CSS already positions the terminal container below
	 * the status bar, so swm_stack() must not subtract bar_height
	 * again.  Must happen after setup_screen() which reinitialises
	 * the workspace tree.
	 */
	{
		extern int	workspace_limit;
		struct swm_workspace	*ws;
		int			 i;
		for (i = 0; i < workspace_limit; i++) {
			ws = get_workspace(&wscr.base, i);
			ws->bar_enabled = false;
		}
	}

	/* Determine www directory (same dir as binary). */
	strlcpy(wwwpath, argv[0], sizeof(wwwpath));
	p = strrchr(wwwpath, '/');
	if (p)
		snprintf(p + 1, sizeof(wwwpath) - (size_t)(p + 1 - wwwpath),
		    "www");
	else
		strlcpy(wwwpath, "./www", sizeof(wwwpath));

	warnx("serving %s on port %d (%dx%d)", wwwpath, listen_port,
	    screen_w, screen_h);

	/* Set up libwebsockets. */
	static struct lws_http_mount mount = {
		.mount_next = NULL,
		.mountpoint = "/",
		.def = "index.html",
		.origin_protocol = LWSMPRO_FILE,
		.mountpoint_len = 1,
	};
	mount.origin = wwwpath;

	memset(&info, 0, sizeof(info));
	info.port = listen_port;
	info.protocols = protocols;
	info.mounts = &mount;
	/* No strict CSP — we use inline <script> in index.html. */

	/* Suppress libwebsockets noise. */
	lws_set_log_level(LLL_ERR | LLL_WARN, NULL);

	ws_ctx = lws_create_context(&info);
	if (ws_ctx == NULL)
		errx(1, "lws_create_context failed");

	/* Get the default vhost for raw fd adoption. */
	ws_vhost = lws_get_vhost_by_name(ws_ctx, "default");
	if (ws_vhost == NULL)
		errx(1, "lws_get_vhost_by_name(\"default\") failed");

	warnx("listening on http://localhost:%d/", listen_port);

	/* Initialize bar timer. */
	last_bar_time = time(NULL);

	/*
	 * Main event loop.
	 *
	 * Fully event-driven: PTY fds are adopted into lws, so
	 * LWS_CALLBACK_RAW_RX_FILE fires immediately when a PTY has
	 * data.  No polling.  lws_service() blocks until an event
	 * occurs (socket data, timer, raw fd ready).
	 */
	while (running) {
		/* Reap zombies. */
		if (got_sigchld) {
			term_reap_children();
			got_sigchld = 0;
		}

		/*
		 * Drain the pending-destroy queue.  These were marked
		 * dead inside lws callbacks (RAW_CLOSE_FILE, RAW_RX_FILE
		 * EOF) where calling term_destroy() directly would
		 * corrupt lws's internal wsi iteration.
		 */
		{
			struct web_win	*dw;

			while ((dw = TAILQ_FIRST(&destroy_pending)) != NULL) {
				TAILQ_REMOVE(&destroy_pending, dw,
				    destroy_entry);
				term_destroy(dw);
			}
		}

		/* Recompute layout if dirty. */
		if (layout_dirty && ctrl_wsi) {
			do_stack();
			send_layout();
			send_bar();
			layout_dirty = 0;
		}

		/*
		 * Refresh the bar every second (matching spectrwm's
		 * 1-second poll timeout that drives bar_draw).
		 */
		{
			time_t	now;

			now = time(NULL);
			if (now - last_bar_time >= 1 && ctrl_wsi != NULL) {
				send_bar();
				last_bar_time = now;
			}
		}

		/*
		 * Service all events.  lws monitors our PTY fds
		 * alongside its own sockets — everything fires as
		 * callbacks, zero latency.
		 */
		lws_service(ws_ctx, 50);
	}

	warnx("shutting down");

	/* Destroy all terminals. */
	{
		struct swm_win	*w;

		while ((w = TAILQ_FIRST(&wscr.base.managed)) != NULL)
			term_destroy(WEB_WIN(w));
	}

	lws_context_destroy(ws_ctx);
	swm_shutdown(ctx);

	return (0);
}
