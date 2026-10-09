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
#error "SWM_VERSION: the Makefile sets it from release/VERSION"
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

/* Config WebSocket (separate protocol for config.html). */
static struct lws		*cfg_wsi;

/* Forward declarations. */
static void	send_keybinds(void);

/* Web-specific config: colors (not in libswm, browser-only). */
static char	cfg_color_focus[64] = "red";
static char	cfg_color_unfocus[64] = "#888888";
static char	cfg_bar_color[64] = "black";
static char	cfg_bar_font_color[64] = "#a0a0a0";
static char	cfg_bar_border_color[64] = "#008080";
static char	cfg_modkey[16] = "Mod1";	/* Alt, matching spectrwm default */

/* Control message queue (FIFO, drained in WRITEABLE). */
struct ctrl_msg {
	TAILQ_ENTRY(ctrl_msg)	entry;
	unsigned char		*data;		/* LWS_PRE + payload */
	size_t			 len;		/* payload length after LWS_PRE */
};
TAILQ_HEAD(ctrl_msg_list, ctrl_msg);
static struct ctrl_msg_list	ctrl_msgs = TAILQ_HEAD_INITIALIZER(ctrl_msgs);
static struct ctrl_msg_list	cfg_msgs = TAILQ_HEAD_INITIALIZER(cfg_msgs);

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

	swm_stack(ctx, wscr.base.r_focus);

	/* Resize PTYs to match computed geometry. */
	TAILQ_FOREACH(w, &wscr.base.r_focus->ws->winlist, entry) {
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
wsi_queue(struct lws *wsi, struct ctrl_msg_list *queue, const char *msg,
    size_t len)
{
	struct ctrl_msg	*cm;

	if (wsi == NULL || len > WEB_CTRLBUF_SIZE)
		return;

	if ((cm = malloc(sizeof(*cm))) == NULL)
		return;
	if ((cm->data = malloc(LWS_PRE + len)) == NULL) {
		free(cm);
		return;
	}
	memcpy(cm->data + LWS_PRE, msg, len);
	cm->len = len;
	TAILQ_INSERT_TAIL(queue, cm, entry);
	lws_callback_on_writable(wsi);
}

static void
ctrl_queue(const char *msg, size_t len)
{
	wsi_queue(ctrl_wsi, &ctrl_msgs, msg, len);
}

static void
cfg_queue(const char *msg, size_t len)
{
	wsi_queue(cfg_wsi, &cfg_msgs, msg, len);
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

	TAILQ_FOREACH(w, &wscr.base.r_focus->ws->winlist, entry) {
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

	char	buf[1024];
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
	    "\"bar_enabled\":%s,"
	    "\"color_focus\":\"%s\","
	    "\"color_unfocus\":\"%s\","
	    "\"bar_color\":\"%s\","
	    "\"bar_font_color\":\"%s\","
	    "\"bar_border_color\":\"%s\","
	    "\"modkey\":\"%s\"}",
	    border_width, tile_gap,
	    18 + 2 * (bar_border_width + 2),
	    bar_border_width,
	    bar_enabled ? "true" : "false",
	    cfg_color_focus, cfg_color_unfocus,
	    cfg_bar_color, cfg_bar_font_color, cfg_bar_border_color,
	    cfg_modkey);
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
static void	json_escape(const char *, char *, size_t);

static void
send_bar(void)
{
	char	fmtexp[SWM_BAR_MAX];
	char	fmtnew[SWM_BAR_MAX];
	char	bar[SWM_BAR_MAX];
	char	buf[SWM_BAR_MAX * 2 + 128];
	int	n, ws_idx;

	extern bool	bar_enabled;

	if (wscr.base.r_focus == NULL || ctrl_wsi == NULL)
		return;

	if (!bar_enabled)
		return;

	/* Refresh the stacker string. */
	if (wscr.base.r_focus->ws && wscr.base.r_focus->ws->cur_layout &&
	    wscr.base.r_focus->ws->cur_layout->l_string)
		wscr.base.r_focus->ws->cur_layout->l_string(wscr.base.r_focus->ws);

	/*
	 * Same chain as bar_draw() in x11_bar.c:
	 * 1. bar_fmt_expand: expand strftime sequences (%H:%M etc.)
	 * 2. bar_fmt: build default format or use bar_format
	 * 3. bar_replace: expand +L, +S, +W etc.
	 */
	bar_fmt_expand(fmtexp, sizeof(fmtexp));
	bar_fmt(fmtexp, fmtnew, wscr.base.r_focus, sizeof(fmtnew));
	bar[0] = '\0';
	bar_replace(fmtnew, bar, wscr.base.r_focus, sizeof(bar));

	/* Current workspace index. */
	ws_idx = wscr.base.r_focus->ws ? wscr.base.r_focus->ws->idx : 0;

	/* Escape the bar text for JSON. */
	{
		char	escaped[SWM_BAR_MAX * 2];

		json_escape(bar, escaped, sizeof(escaped));
		n = snprintf(buf, sizeof(buf),
		    "{\"type\":\"bar\",\"text\":\"%s\",\"ws\":%d}",
		    escaped, ws_idx);
	}

	if (n > 0 && (size_t)n < sizeof(buf))
		ctrl_queue(buf, (size_t)n);
}

/* --- Keybind protocol ---------------------------------------------------- */

/*
 * Convert an X11 keysym to a browser KeyboardEvent.code string.
 * Returns a pointer to a static buffer for letters/digits, or a
 * string literal for special keys.  Returns NULL for unsupported keysyms.
 */
static const char *
keysym_to_code(uint32_t ks)
{
	static char	buf[8];

	/* Lowercase letters a-z → "KeyA"-"KeyZ" */
	if (ks >= 0x61 && ks <= 0x7a) {
		snprintf(buf, sizeof(buf), "Key%c", (char)(ks - 0x61 + 'A'));
		return (buf);
	}

	/* Digits 0-9 → "Digit0"-"Digit9" */
	if (ks >= 0x30 && ks <= 0x39) {
		snprintf(buf, sizeof(buf), "Digit%c", (char)ks);
		return (buf);
	}

	/* Function keys F1-F12 */
	if (ks >= 0xffbe && ks <= 0xffc9) {
		snprintf(buf, sizeof(buf), "F%d", (int)(ks - 0xffbe + 1));
		return (buf);
	}

	/* Special keys — static strings. */
	switch (ks) {
	case 0xff0d:	return ("Enter");
	case 0xff09:	return ("Tab");
	case 0xffff:	return ("Delete");
	case 0x20:	return ("Space");
	case 0xff51:	return ("ArrowLeft");
	case 0xff52:	return ("ArrowUp");
	case 0xff53:	return ("ArrowRight");
	case 0xff54:	return ("ArrowDown");
	case 0x2c:	return ("Comma");
	case 0x2e:	return ("Period");
	case 0x2d:	return ("Minus");
	case 0x3d:	return ("Equal");
	case 0x2f:	return ("Slash");
	case 0x5c:	return ("Backslash");
	case 0x5b:	return ("BracketLeft");
	case 0x5d:	return ("BracketRight");
	case 0x60:	return ("Backquote");
	case 0xff95:	return ("Numpad7");
	case 0xff96:	return ("Numpad4");
	case 0xff97:	return ("Numpad8");
	case 0xff98:	return ("Numpad6");
	case 0xff99:	return ("Numpad2");
	case 0xff9a:	return ("Numpad9");
	case 0xff9b:	return ("Numpad3");
	case 0xff9c:	return ("Numpad1");
	case 0xff9d:	return ("Numpad5");
	default:	return (NULL);
	}
}

/*
 * Map a binding's action to the web backend action name string.
 * Returns NULL for actions the web backend doesn't support.
 * For numbered actions (ws_N, mvws_N), writes to abuf.
 */
static const char *
web_action_name(struct swm_binding *bp, char *abuf, size_t abufsz)
{
	switch (bp->action) {
	case FN_FOCUS_NEXT:		return ("focus_next");
	case FN_FOCUS_PREV:		return ("focus_prev");
	case FN_FOCUS_MAIN:		return ("focus_main");
	case FN_CYCLE_LAYOUT:		return ("cycle_layout");
	case FN_LAYOUT_VERTICAL:	return ("layout_vertical");
	case FN_LAYOUT_HORIZONTAL:	return ("layout_horizontal");
	case FN_SWAP_MAIN:		return ("swap_main");
	case FN_SWAP_NEXT:		return ("swap_next");
	case FN_SWAP_PREV:		return ("swap_prev");
	case FN_MASTER_GROW:		return ("master_grow");
	case FN_MASTER_SHRINK:		return ("master_shrink");
	case FN_MASTER_ADD:		return ("master_add");
	case FN_MASTER_DEL:		return ("master_del");
	case FN_FLOAT_TOGGLE:		return ("float_toggle");
	case FN_FULLSCREEN_TOGGLE:	return ("fullscreen_toggle");
	case FN_MAXIMIZE_TOGGLE:	return ("maximize_toggle");
	case FN_ICONIFY:		return ("iconify");
	case FN_UNICONIFY:		return ("uniconify");
	case FN_BAR_TOGGLE:		return ("bar_toggle");
	case FN_BAR_TOGGLE_WS:		return ("bar_toggle_ws");
	case FN_WIND_DEL:		return ("close_win");
	case FN_WIND_KILL:		return ("close_win");
	case FN_QUIT:			return ("quit");
	case FN_WS_NEXT:		return ("ws_next");
	case FN_WS_PREV:		return ("ws_prev");
	case FN_WS_PRIOR:		return ("ws_prior");
	case FN_WS_N:
		/* 1-based in libswm → 0-based for web handler. */
		snprintf(abuf, abufsz, "ws_%d", bp->num - 1);
		return (abuf);
	case FN_MVWS_N:
		snprintf(abuf, abufsz, "mvws_%d", bp->num - 1);
		return (abuf);
	case FN_WS_NEXT_ALL:		return ("ws_next_all");
	case FN_WS_PREV_ALL:		return ("ws_prev_all");
	case FN_WS_NEXT_MOVE:		return ("ws_next_move");
	case FN_WS_PREV_MOVE:		return ("ws_prev_move");
	case FN_FOCUS_PRIOR:		return ("focus_prior");
	case FN_FOCUS_URGENT:		return ("focus_urgent");
	case FN_FOCUS_FREE:		return ("focus_free");
	case FN_FREE_TOGGLE:		return ("free_toggle");
	case FN_BELOW_TOGGLE:		return ("below_toggle");
	case FN_RAISE:			return ("raise");
	case FN_RAISE_TOGGLE:		return ("raise_toggle");
	case FN_UNICONIFY_QUICK:	return ("uniconify_quick");
	case FN_VERSION:		return ("version");
	case FN_STACK_INC:		return ("stack_inc");
	case FN_STACK_DEC:		return ("stack_dec");
	case FN_STACK_BALANCE:		return ("stack_balance");
	case FN_STACK_RESET:		return ("stack_reset");
	case FN_FLIP_LAYOUT:		return ("flip_layout");
	case FN_CENTER_LAYOUT:		return ("center_layout");
	case FN_LAYOUT_MAX:		return ("layout_max");
	case FN_LAYOUT_FLOATING:	return ("layout_floating");
	case FN_PRIOR_LAYOUT:		return ("prior_layout");
	case FN_SPAWN_CUSTOM:
		if (bp->spawn_name &&
		    strcmp(bp->spawn_name, "term") == 0)
			return ("spawn_term");
		return (NULL);
	default:
		return (NULL);
	}
}

/*
 * Send the keybind table to the browser.
 *
 * Walks the libswm binding RB tree, converts each KEYBIND entry to a
 * {code, mod, action} triple using browser KeyboardEvent.code names
 * and SWM_MOD_* modifier mask values.  The browser stores this table
 * and uses it for data-driven key dispatch.
 */
static void
send_keybinds(void)
{
	extern struct swm_binding_tree	 bindings;
	struct swm_binding		*bp;
	char				*buf, *p;
	size_t				 bufsz = 16384;
	int				 rem, n;
	int				 first = 1;

	if ((buf = malloc(bufsz)) == NULL)
		return;

	p = buf;
	rem = (int)bufsz;

	n = snprintf(p, rem, "{\"type\":\"keybinds\",\"bindings\":[");
	if (n < 0 || n >= rem) { free(buf); return; }
	p += n; rem -= n;

	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		const char	*code, *action;
		char		 abuf[64];

		if (bp->type != KEYBIND)
			continue;

		code = keysym_to_code(bp->value);
		if (code == NULL)
			continue;

		action = web_action_name(bp, abuf, sizeof(abuf));
		if (action == NULL)
			continue;

		if (!first) {
			if (rem < 2) break;
			*p++ = ',';
			rem--;
		}
		first = 0;

		n = snprintf(p, rem,
		    "{\"code\":\"%s\",\"mod\":%u,\"action\":\"%s\"}",
		    code, bp->mod, action);
		if (n < 0 || n >= rem) break;
		p += n; rem -= n;
	}

	n = snprintf(p, rem, "]}");
	if (n >= 0 && n < rem) {
		p += n;
		ctrl_queue(buf, (size_t)(p - buf));
	}
	free(buf);
}

/* --- Config protocol ----------------------------------------------------- */

static void
send_config_ack(const char *key, const char *value)
{
	char	buf[512];
	char	kesc[128], vesc[256];
	int	n;

	json_escape(key, kesc, sizeof(kesc));
	json_escape(value, vesc, sizeof(vesc));
	n = snprintf(buf, sizeof(buf),
	    "{\"type\":\"config_ack\",\"key\":\"%s\",\"value\":\"%s\"}",
	    kesc, vesc);
	if (n > 0 && (size_t)n < sizeof(buf))
		cfg_queue(buf, (size_t)n);
}

static void
send_config_error(const char *key, const char *message)
{
	char	buf[512];
	char	kesc[128], mesc[256];
	int	n;

	json_escape(key, kesc, sizeof(kesc));
	json_escape(message, mesc, sizeof(mesc));
	n = snprintf(buf, sizeof(buf),
	    "{\"type\":\"config_error\",\"key\":\"%s\",\"message\":\"%s\"}",
	    kesc, mesc);
	if (n > 0 && (size_t)n < sizeof(buf))
		cfg_queue(buf, (size_t)n);
}

static int
valid_color(const char *s)
{
	size_t	len = strlen(s);

	if (len == 0 || len >= 64)
		return (0);
	while (*s) {
		if (*s == '"' || *s == '\\' || *s == '<' || *s == '>' ||
		    (unsigned char)*s < 0x20)
			return (0);
		s++;
	}
	return (1);
}

static int
parse_config_set(const char *msg, char *key, size_t keysz,
    char *value, size_t valsz)
{
	const char	*kp, *ke, *vp, *ve;

	kp = strstr(msg, "\"key\":\"");
	if (kp == NULL)
		return (0);
	kp += 7;
	ke = strchr(kp, '"');
	if (ke == NULL || (size_t)(ke - kp) >= keysz)
		return (0);

	vp = strstr(msg, "\"value\":\"");
	if (vp == NULL)
		return (0);
	vp += 9;
	/* Skip escaped characters to find the real closing quote. */
	ve = vp;
	while (*ve != '\0') {
		if (*ve == '\\' && *(ve + 1) != '\0') {
			ve += 2;
			continue;
		}
		if (*ve == '"')
			break;
		ve++;
	}
	if (*ve != '"' || (size_t)(ve - vp) >= valsz)
		return (0);

	memcpy(key, kp, (size_t)(ke - kp));
	key[ke - kp] = '\0';
	memcpy(value, vp, (size_t)(ve - vp));
	value[ve - vp] = '\0';

	return (1);
}

/*
 * Escape a string for JSON embedding.
 */
static void
json_escape(const char *src, char *dst, size_t dstsz)
{
	char	*dp = dst;

	if (src == NULL)
		src = "";
	/* Need up to 6 bytes per char for \uXXXX escapes. */
	while (*src && dp < dst + dstsz - 7) {
		if (*src == '"' || *src == '\\') {
			*dp++ = '\\';
			*dp++ = *src++;
		} else if (*src == '\n') {
			*dp++ = '\\'; *dp++ = 'n'; src++;
		} else if (*src == '\r') {
			*dp++ = '\\'; *dp++ = 'r'; src++;
		} else if (*src == '\t') {
			*dp++ = '\\'; *dp++ = 't'; src++;
		} else if ((unsigned char)*src < 0x20) {
			dp += snprintf(dp, 7, "\\u%04x",
			    (unsigned char)*src);
			src++;
		} else {
			*dp++ = *src++;
		}
	}
	*dp = '\0';
}

/*
 * Emit one key-value pair into a JSON buffer.
 * Returns bytes written, or 0 on overflow.
 */
static int
json_kv(char **pp, int *remp, const char *key, const char *val)
{
	int	n;

	n = snprintf(*pp, *remp, "\"%s\":\"%s\",", key, val);
	if (n < 0 || n >= *remp)
		return (0);
	*pp += n;
	*remp -= n;
	return (n);
}

static void
handle_config_dump(void)
{
	extern int	border_width;
	extern int	tile_gap;
	extern bool	bar_enabled;
	extern bool	bar_at_bottom;
	extern int	bar_border_width;
	extern int	bar_justify;
	extern int	bar_padding_horizontal;
	extern int	bar_padding_vertical;
	extern int	bar_workspace_limit;
	extern char	*bar_format;
	extern bool	disable_border;
	extern bool	disable_border_always;
	extern bool	disable_padding;
	extern bool	disable_padding_always;
	extern int	region_padding;
	extern bool	maximize_hide_bar;
	extern bool	maximize_hide_other;
	extern bool	max_layout_maximize;
	extern bool	fullscreen_hide_other;
	extern int	fullscreen_unfocus;
	extern int	maximized_unfocus;
	extern bool	clock_enabled;
	extern char	*clock_format;
	extern bool	stack_enabled;
	extern bool	iconic_enabled;
	extern bool	urgent_enabled;
	extern bool	urgent_collapse;
	extern bool	window_class_enabled;
	extern bool	window_instance_enabled;
	extern bool	window_name_enabled;
	extern int	workspace_limit;
	extern bool	workspace_autorotate;
	extern bool	workspace_clamp;
	extern uint32_t	workspace_indicator;
	extern bool	cycle_empty;
	extern bool	cycle_visible;
	extern int	focus_close;
	extern bool	focus_close_wrap;
	extern int	focus_default;
	extern int	spawn_position;
	extern int	uniconify_order;
	extern double	dialog_ratio;
	extern bool	center_adaptive;
	extern bool	center_autobalance;
	extern bool	center_noautostack;
	extern bool	center_nowrap;
	/* Mark strings. */
	extern char	*focus_mark_none;
	extern char	*focus_mark_normal;
	extern char	*focus_mark_floating;
	extern char	*focus_mark_free;
	extern char	*focus_mark_maximized;
	extern char	*workspace_mark_current;
	extern char	*workspace_mark_current_suffix;
	extern char	*workspace_mark_urgent;
	extern char	*workspace_mark_urgent_suffix;
	extern char	*workspace_mark_active;
	extern char	*workspace_mark_active_suffix;
	extern char	*workspace_mark_empty;
	extern char	*workspace_mark_empty_suffix;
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

	char	buf[8192];
	char	esc[256];
	char	*p = buf;
	int	rem = sizeof(buf);
	int	n;

	n = snprintf(p, rem, "{\"type\":\"config_dump\",\"values\":{");
	if (n < 0 || n >= rem) return;
	p += n; rem -= n;

	/* Appearance. */
	snprintf(esc, sizeof(esc), "%d", border_width);
	json_kv(&p, &rem, "border_width", esc);
	json_kv(&p, &rem, "color_focus", cfg_color_focus);
	json_kv(&p, &rem, "color_unfocus", cfg_color_unfocus);
	snprintf(esc, sizeof(esc), "%d", disable_border ? 1 : 0);
	json_kv(&p, &rem, "disable_border", esc);
	snprintf(esc, sizeof(esc), "%d", disable_border_always ? 1 : 0);
	json_kv(&p, &rem, "disable_border_always", esc);
	snprintf(esc, sizeof(esc), "%d", disable_padding ? 1 : 0);
	json_kv(&p, &rem, "disable_padding", esc);
	snprintf(esc, sizeof(esc), "%d", disable_padding_always ? 1 : 0);
	json_kv(&p, &rem, "disable_padding_always", esc);

	/* Layout. */
	snprintf(esc, sizeof(esc), "%d", tile_gap);
	json_kv(&p, &rem, "tile_gap", esc);
	snprintf(esc, sizeof(esc), "%d", region_padding);
	json_kv(&p, &rem, "region_padding", esc);
	snprintf(esc, sizeof(esc), "%d", maximize_hide_bar ? 1 : 0);
	json_kv(&p, &rem, "maximize_hide_bar", esc);
	snprintf(esc, sizeof(esc), "%d", maximize_hide_other ? 1 : 0);
	json_kv(&p, &rem, "maximize_hide_other", esc);
	snprintf(esc, sizeof(esc), "%d", max_layout_maximize ? 1 : 0);
	json_kv(&p, &rem, "max_layout_maximize", esc);
	snprintf(esc, sizeof(esc), "%d", fullscreen_hide_other ? 1 : 0);
	json_kv(&p, &rem, "fullscreen_hide_other", esc);
	snprintf(esc, sizeof(esc), "%d", fullscreen_unfocus);
	json_kv(&p, &rem, "fullscreen_unfocus", esc);
	snprintf(esc, sizeof(esc), "%d", maximized_unfocus);
	json_kv(&p, &rem, "maximized_unfocus", esc);
	snprintf(esc, sizeof(esc), "%.2f", dialog_ratio);
	json_kv(&p, &rem, "dialog_ratio", esc);
	snprintf(esc, sizeof(esc), "%d", spawn_position);
	json_kv(&p, &rem, "spawn_position", esc);

	/* Center layout. */
	snprintf(esc, sizeof(esc), "%d", center_adaptive ? 1 : 0);
	json_kv(&p, &rem, "center_adaptive", esc);
	snprintf(esc, sizeof(esc), "%d", center_autobalance ? 1 : 0);
	json_kv(&p, &rem, "center_autobalance", esc);
	snprintf(esc, sizeof(esc), "%d", center_noautostack ? 1 : 0);
	json_kv(&p, &rem, "center_noautostack", esc);
	snprintf(esc, sizeof(esc), "%d", center_nowrap ? 1 : 0);
	json_kv(&p, &rem, "center_nowrap", esc);

	/* Status bar. */
	snprintf(esc, sizeof(esc), "%d", bar_enabled ? 1 : 0);
	json_kv(&p, &rem, "bar_enabled", esc);
	snprintf(esc, sizeof(esc), "%d", bar_at_bottom ? 1 : 0);
	json_kv(&p, &rem, "bar_at_bottom", esc);
	snprintf(esc, sizeof(esc), "%d", bar_border_width);
	json_kv(&p, &rem, "bar_border_width", esc);
	snprintf(esc, sizeof(esc), "%d", bar_justify);
	json_kv(&p, &rem, "bar_justify", esc);
	snprintf(esc, sizeof(esc), "%d", bar_padding_horizontal);
	json_kv(&p, &rem, "bar_padding_horizontal", esc);
	snprintf(esc, sizeof(esc), "%d", bar_padding_vertical);
	json_kv(&p, &rem, "bar_padding_vertical", esc);
	snprintf(esc, sizeof(esc), "%d", bar_workspace_limit);
	json_kv(&p, &rem, "bar_workspace_limit", esc);
	json_kv(&p, &rem, "bar_color", cfg_bar_color);
	json_kv(&p, &rem, "bar_font_color", cfg_bar_font_color);
	json_kv(&p, &rem, "bar_border_color", cfg_bar_border_color);
	json_escape(bar_format, esc, sizeof(esc));
	json_kv(&p, &rem, "bar_format", esc);
	snprintf(esc, sizeof(esc), "%d", clock_enabled ? 1 : 0);
	json_kv(&p, &rem, "clock_enabled", esc);
	json_escape(clock_format, esc, sizeof(esc));
	json_kv(&p, &rem, "clock_format", esc);
	snprintf(esc, sizeof(esc), "%d", stack_enabled ? 1 : 0);
	json_kv(&p, &rem, "stack_enabled", esc);
	snprintf(esc, sizeof(esc), "%d", iconic_enabled ? 1 : 0);
	json_kv(&p, &rem, "iconic_enabled", esc);
	snprintf(esc, sizeof(esc), "%d", urgent_enabled ? 1 : 0);
	json_kv(&p, &rem, "urgent_enabled", esc);
	snprintf(esc, sizeof(esc), "%d", urgent_collapse ? 1 : 0);
	json_kv(&p, &rem, "urgent_collapse", esc);
	snprintf(esc, sizeof(esc), "%d", window_class_enabled ? 1 : 0);
	json_kv(&p, &rem, "window_class_enabled", esc);
	snprintf(esc, sizeof(esc), "%d", window_instance_enabled ? 1 : 0);
	json_kv(&p, &rem, "window_instance_enabled", esc);
	snprintf(esc, sizeof(esc), "%d", window_name_enabled ? 1 : 0);
	json_kv(&p, &rem, "window_name_enabled", esc);

	/* Focus. */
	snprintf(esc, sizeof(esc), "%d", focus_close);
	json_kv(&p, &rem, "focus_close", esc);
	snprintf(esc, sizeof(esc), "%d", focus_close_wrap ? 1 : 0);
	json_kv(&p, &rem, "focus_close_wrap", esc);
	snprintf(esc, sizeof(esc), "%d", focus_default);
	json_kv(&p, &rem, "focus_default", esc);
	snprintf(esc, sizeof(esc), "%d", uniconify_order);
	json_kv(&p, &rem, "uniconify_order", esc);

	/* Workspaces. */
	snprintf(esc, sizeof(esc), "%d", workspace_limit);
	json_kv(&p, &rem, "workspace_limit", esc);
	snprintf(esc, sizeof(esc), "%d", cycle_empty ? 1 : 0);
	json_kv(&p, &rem, "cycle_empty", esc);
	snprintf(esc, sizeof(esc), "%d", cycle_visible ? 1 : 0);
	json_kv(&p, &rem, "cycle_visible", esc);
	snprintf(esc, sizeof(esc), "%d", workspace_autorotate ? 1 : 0);
	json_kv(&p, &rem, "workspace_autorotate", esc);
	snprintf(esc, sizeof(esc), "%d", workspace_clamp ? 1 : 0);
	json_kv(&p, &rem, "workspace_clamp", esc);
	snprintf(esc, sizeof(esc), "%u", workspace_indicator);
	json_kv(&p, &rem, "workspace_indicator", esc);

	/* Mark strings. */
#define DUMP_MARK(var, name) do {				\
	json_escape((var), esc, sizeof(esc));			\
	json_kv(&p, &rem, (name), esc);				\
} while (0)
	DUMP_MARK(focus_mark_none, "focus_mark_none");
	DUMP_MARK(focus_mark_normal, "focus_mark_normal");
	DUMP_MARK(focus_mark_floating, "focus_mark_floating");
	DUMP_MARK(focus_mark_free, "focus_mark_free");
	DUMP_MARK(focus_mark_maximized, "focus_mark_maximized");
	DUMP_MARK(workspace_mark_current, "workspace_mark_current");
	DUMP_MARK(workspace_mark_current_suffix, "workspace_mark_current_suffix");
	DUMP_MARK(workspace_mark_urgent, "workspace_mark_urgent");
	DUMP_MARK(workspace_mark_urgent_suffix, "workspace_mark_urgent_suffix");
	DUMP_MARK(workspace_mark_active, "workspace_mark_active");
	DUMP_MARK(workspace_mark_active_suffix, "workspace_mark_active_suffix");
	DUMP_MARK(workspace_mark_empty, "workspace_mark_empty");
	DUMP_MARK(workspace_mark_empty_suffix, "workspace_mark_empty_suffix");
	DUMP_MARK(stack_mark_vertical, "stack_mark_vertical");
	DUMP_MARK(stack_mark_vertical_flip, "stack_mark_vertical_flip");
	DUMP_MARK(stack_mark_vertical_center, "stack_mark_vertical_center");
	DUMP_MARK(stack_mark_vertical_center_flip, "stack_mark_vertical_center_flip");
	DUMP_MARK(stack_mark_horizontal, "stack_mark_horizontal");
	DUMP_MARK(stack_mark_horizontal_flip, "stack_mark_horizontal_flip");
	DUMP_MARK(stack_mark_horizontal_center, "stack_mark_horizontal_center");
	DUMP_MARK(stack_mark_horizontal_center_flip, "stack_mark_horizontal_center_flip");
	DUMP_MARK(stack_mark_max, "stack_mark_max");
	DUMP_MARK(stack_mark_floating, "stack_mark_floating");
#undef DUMP_MARK

	/* Modkey (web-specific). */
	json_kv(&p, &rem, "modkey", cfg_modkey);

	/* Remove trailing comma, close. */
	if (p > buf && *(p - 1) == ',')
		p--;
	n = snprintf(p, rem, "}}");
	if (n < 0 || n >= rem) return;
	p += n;

	cfg_queue(buf, (size_t)(p - buf));
}

/*
 * Set a bool extern.  Returns 1 on success, 0 on bad value.
 */
static int
set_bool(const char *key, const char *value, bool *var)
{
	if (strcmp(value, "0") != 0 && strcmp(value, "1") != 0) {
		send_config_error(key, "must be 0 or 1");
		return (0);
	}
	*var = value[0] == '1';
	return (1);
}

/*
 * Set an int extern.  Returns 1 on success, 0 on bad value.
 */
static int
set_int(const char *key, const char *value, int *var, int min, int max)
{
	char	*ep;
	long	 val;

	val = strtol(value, &ep, 10);
	if (ep == value || *ep != '\0' || val < min || val > max) {
		char	msg[64];
		snprintf(msg, sizeof(msg), "must be %d-%d", min, max);
		send_config_error(key, msg);
		return (0);
	}
	*var = (int)val;
	return (1);
}

/*
 * Set a strdup'd extern string.
 */
static int
set_str(const char *key, const char *value, char **var, size_t maxlen)
{
	char	*s;

	if (strlen(value) > maxlen) {
		send_config_error(key, "too long");
		return (0);
	}
	if ((s = strdup(value)) == NULL)
		err(1, "%s: strdup", key);
	free(*var);
	*var = s;
	return (1);
}

static void
handle_config_set(const char *key, const char *value)
{
	extern int	border_width;
	extern int	tile_gap;
	extern bool	bar_enabled;
	extern bool	bar_at_bottom;
	extern int	bar_border_width;
	extern int	bar_height;
	extern int	bar_justify;
	extern int	bar_padding_horizontal;
	extern int	bar_padding_vertical;
	extern int	bar_workspace_limit;
	extern char	*bar_format;
	extern bool	disable_border;
	extern bool	disable_border_always;
	extern bool	disable_padding;
	extern bool	disable_padding_always;
	extern int	region_padding;
	extern bool	maximize_hide_bar;
	extern bool	maximize_hide_other;
	extern bool	max_layout_maximize;
	extern bool	fullscreen_hide_other;
	extern int	fullscreen_unfocus;
	extern int	maximized_unfocus;
	extern bool	clock_enabled;
	extern char	*clock_format;
	extern bool	stack_enabled;
	extern bool	iconic_enabled;
	extern bool	urgent_enabled;
	extern bool	urgent_collapse;
	extern bool	window_class_enabled;
	extern bool	window_instance_enabled;
	extern bool	window_name_enabled;
	extern int	workspace_limit;
	extern bool	workspace_autorotate;
	extern bool	workspace_clamp;
	extern uint32_t	workspace_indicator;
	extern bool	cycle_empty;
	extern bool	cycle_visible;
	extern int	focus_close;
	extern bool	focus_close_wrap;
	extern int	focus_default;
	extern int	spawn_position;
	extern int	uniconify_order;
	extern double	dialog_ratio;
	extern bool	center_adaptive;
	extern bool	center_autobalance;
	extern bool	center_noautostack;
	extern bool	center_nowrap;
	extern char	*focus_mark_none;
	extern char	*focus_mark_normal;
	extern char	*focus_mark_floating;
	extern char	*focus_mark_free;
	extern char	*focus_mark_maximized;
	extern char	*workspace_mark_current;
	extern char	*workspace_mark_current_suffix;
	extern char	*workspace_mark_urgent;
	extern char	*workspace_mark_urgent_suffix;
	extern char	*workspace_mark_active;
	extern char	*workspace_mark_active_suffix;
	extern char	*workspace_mark_empty;
	extern char	*workspace_mark_empty_suffix;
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

	int	needs_layout = 0;
	int	needs_bar = 0;
	int	needs_config = 0;
	int	needs_keybinds = 0;

	/* --- Appearance --- */

	if (strcmp(key, "border_width") == 0) {
		if (!set_int(key, value, &border_width, 0, 100)) return;
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "tile_gap") == 0) {
		if (!set_int(key, value, &tile_gap, -1000, 1000)) return;
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "region_padding") == 0) {
		if (!set_int(key, value, &region_padding, 0, 1000)) return;
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "disable_border") == 0) {
		if (!set_bool(key, value, &disable_border)) return;
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "disable_border_always") == 0) {
		if (!set_bool(key, value, &disable_border_always)) return;
		needs_layout = 1;
	} else if (strcmp(key, "disable_padding") == 0) {
		if (!set_bool(key, value, &disable_padding)) return;
		needs_layout = 1;
	} else if (strcmp(key, "disable_padding_always") == 0) {
		if (!set_bool(key, value, &disable_padding_always)) return;
		needs_layout = 1;
	} else if (strcmp(key, "color_focus") == 0) {
		if (!valid_color(value)) {
			send_config_error(key, "invalid color"); return;
		}
		strlcpy(cfg_color_focus, value, sizeof(cfg_color_focus));
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "color_unfocus") == 0) {
		if (!valid_color(value)) {
			send_config_error(key, "invalid color"); return;
		}
		strlcpy(cfg_color_unfocus, value, sizeof(cfg_color_unfocus));
		needs_layout = needs_config = 1;

	/* --- Layout --- */

	} else if (strcmp(key, "maximize_hide_bar") == 0) {
		if (!set_bool(key, value, &maximize_hide_bar)) return;
		needs_layout = 1;
	} else if (strcmp(key, "maximize_hide_other") == 0) {
		if (!set_bool(key, value, &maximize_hide_other)) return;
		needs_layout = 1;
	} else if (strcmp(key, "max_layout_maximize") == 0) {
		if (!set_bool(key, value, &max_layout_maximize)) return;
		needs_layout = 1;
	} else if (strcmp(key, "fullscreen_hide_other") == 0) {
		if (!set_bool(key, value, &fullscreen_hide_other)) return;
		needs_layout = 1;
	} else if (strcmp(key, "fullscreen_unfocus") == 0) {
		if (!set_int(key, value, &fullscreen_unfocus, 0, 5)) return;
	} else if (strcmp(key, "maximized_unfocus") == 0) {
		if (!set_int(key, value, &maximized_unfocus, 0, 5)) return;
	} else if (strcmp(key, "dialog_ratio") == 0) {
		char	*ep;
		double	 d = strtod(value, &ep);
		if (ep == value || *ep != '\0' || !(d > 0.3 && d <= 1.0)) {
			send_config_error(key, "must be >0.3 and <=1.0");
			return;
		}
		dialog_ratio = d;
	} else if (strcmp(key, "spawn_position") == 0) {
		if (!set_int(key, value, &spawn_position, 0, 3)) return;

	/* --- Center layout --- */

	} else if (strcmp(key, "center_adaptive") == 0) {
		if (!set_bool(key, value, &center_adaptive)) return;
		needs_layout = 1;
	} else if (strcmp(key, "center_autobalance") == 0) {
		if (!set_bool(key, value, &center_autobalance)) return;
		needs_layout = 1;
	} else if (strcmp(key, "center_noautostack") == 0) {
		if (!set_bool(key, value, &center_noautostack)) return;
		needs_layout = 1;
	} else if (strcmp(key, "center_nowrap") == 0) {
		if (!set_bool(key, value, &center_nowrap)) return;
		needs_layout = 1;

	/* --- Status bar --- */

	} else if (strcmp(key, "bar_enabled") == 0) {
		if (!set_bool(key, value, &bar_enabled)) return;
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "bar_at_bottom") == 0) {
		if (!set_bool(key, value, &bar_at_bottom)) return;
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "bar_border_width") == 0) {
		if (!set_int(key, value, &bar_border_width, 0, 100)) return;
		bar_height = 18 + 2 * (bar_border_width + 2);
		needs_layout = needs_config = 1;
	} else if (strcmp(key, "bar_justify") == 0) {
		if (!set_int(key, value, &bar_justify, 0, 2)) return;
		needs_bar = 1;
	} else if (strcmp(key, "bar_padding_horizontal") == 0) {
		if (!set_int(key, value, &bar_padding_horizontal, 0, 200))
			return;
		needs_bar = 1;
	} else if (strcmp(key, "bar_padding_vertical") == 0) {
		if (!set_int(key, value, &bar_padding_vertical, 0, 200))
			return;
		needs_bar = 1;
	} else if (strcmp(key, "bar_workspace_limit") == 0) {
		if (!set_int(key, value, &bar_workspace_limit, 0, 22)) return;
		needs_bar = 1;
	} else if (strcmp(key, "bar_format") == 0) {
		if (!set_str(key, value, &bar_format, 512)) return;
		needs_bar = 1;
	} else if (strcmp(key, "bar_color") == 0) {
		if (!valid_color(value)) {
			send_config_error(key, "invalid color"); return;
		}
		strlcpy(cfg_bar_color, value, sizeof(cfg_bar_color));
		needs_config = 1;
	} else if (strcmp(key, "bar_font_color") == 0) {
		if (!valid_color(value)) {
			send_config_error(key, "invalid color"); return;
		}
		strlcpy(cfg_bar_font_color, value, sizeof(cfg_bar_font_color));
		needs_config = 1;
	} else if (strcmp(key, "bar_border_color") == 0) {
		if (!valid_color(value)) {
			send_config_error(key, "invalid color"); return;
		}
		strlcpy(cfg_bar_border_color, value,
		    sizeof(cfg_bar_border_color));
		needs_config = 1;
	} else if (strcmp(key, "clock_enabled") == 0) {
		if (!set_bool(key, value, &clock_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "clock_format") == 0) {
		if (!set_str(key, value, &clock_format, 128)) return;
		needs_bar = 1;
	} else if (strcmp(key, "stack_enabled") == 0) {
		if (!set_bool(key, value, &stack_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "iconic_enabled") == 0) {
		if (!set_bool(key, value, &iconic_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "urgent_enabled") == 0) {
		if (!set_bool(key, value, &urgent_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "urgent_collapse") == 0) {
		if (!set_bool(key, value, &urgent_collapse)) return;
		needs_bar = 1;
	} else if (strcmp(key, "window_class_enabled") == 0) {
		if (!set_bool(key, value, &window_class_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "window_instance_enabled") == 0) {
		if (!set_bool(key, value, &window_instance_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "window_name_enabled") == 0) {
		if (!set_bool(key, value, &window_name_enabled)) return;
		needs_bar = 1;

	/* --- Focus --- */

	} else if (strcmp(key, "focus_close") == 0) {
		if (!set_int(key, value, &focus_close, 0, 4)) return;
	} else if (strcmp(key, "focus_close_wrap") == 0) {
		if (!set_bool(key, value, &focus_close_wrap)) return;
	} else if (strcmp(key, "focus_default") == 0) {
		if (!set_int(key, value, &focus_default, 0, 1)) return;
	} else if (strcmp(key, "uniconify_order") == 0) {
		if (!set_int(key, value, &uniconify_order, 0, 2)) return;

	/* --- Workspaces --- */

	} else if (strcmp(key, "workspace_limit") == 0) {
		if (!set_int(key, value, &workspace_limit, 1, 22)) return;
	} else if (strcmp(key, "cycle_empty") == 0) {
		if (!set_bool(key, value, &cycle_empty)) return;
	} else if (strcmp(key, "cycle_visible") == 0) {
		if (!set_bool(key, value, &cycle_visible)) return;
	} else if (strcmp(key, "workspace_autorotate") == 0) {
		if (!set_bool(key, value, &workspace_autorotate)) return;
	} else if (strcmp(key, "workspace_clamp") == 0) {
		if (!set_bool(key, value, &workspace_clamp)) return;
	} else if (strcmp(key, "workspace_indicator") == 0) {
		char	*ep;
		unsigned long v = strtoul(value, &ep, 0);
		if (ep == value || *ep != '\0' || v > UINT32_MAX) {
			send_config_error(key, "must be 0-4294967295");
			return;
		}
		workspace_indicator = (uint32_t)v;
		needs_bar = 1;

	/* --- Mark strings --- */

#define SET_MARK(var, name)						\
	} else if (strcmp(key, name) == 0) {				\
		if (!set_str(key, value, &(var), 64)) return;		\
		needs_bar = 1

	SET_MARK(focus_mark_none, "focus_mark_none");
	SET_MARK(focus_mark_normal, "focus_mark_normal");
	SET_MARK(focus_mark_floating, "focus_mark_floating");
	SET_MARK(focus_mark_free, "focus_mark_free");
	SET_MARK(focus_mark_maximized, "focus_mark_maximized");
	SET_MARK(workspace_mark_current, "workspace_mark_current");
	SET_MARK(workspace_mark_current_suffix, "workspace_mark_current_suffix");
	SET_MARK(workspace_mark_urgent, "workspace_mark_urgent");
	SET_MARK(workspace_mark_urgent_suffix, "workspace_mark_urgent_suffix");
	SET_MARK(workspace_mark_active, "workspace_mark_active");
	SET_MARK(workspace_mark_active_suffix, "workspace_mark_active_suffix");
	SET_MARK(workspace_mark_empty, "workspace_mark_empty");
	SET_MARK(workspace_mark_empty_suffix, "workspace_mark_empty_suffix");
	SET_MARK(stack_mark_vertical, "stack_mark_vertical");
	SET_MARK(stack_mark_vertical_flip, "stack_mark_vertical_flip");
	SET_MARK(stack_mark_vertical_center, "stack_mark_vertical_center");
	SET_MARK(stack_mark_vertical_center_flip, "stack_mark_vertical_center_flip");
	SET_MARK(stack_mark_horizontal, "stack_mark_horizontal");
	SET_MARK(stack_mark_horizontal_flip, "stack_mark_horizontal_flip");
	SET_MARK(stack_mark_horizontal_center, "stack_mark_horizontal_center");
	SET_MARK(stack_mark_horizontal_center_flip, "stack_mark_horizontal_center_flip");
	SET_MARK(stack_mark_max, "stack_mark_max");
	SET_MARK(stack_mark_floating, "stack_mark_floating");
#undef SET_MARK

	/* --- Modkey (web-specific) --- */

	} else if (strcmp(key, "modkey") == 0) {
		uint16_t	newmod;

		/*
		 * Web backend only: Mod2/Mod3/Mod5 have no browser
		 * key event mapping, so restrict to usable modifiers.
		 */
		if (strcmp(value, "Mod1") == 0)
			newmod = SWM_MOD_1;
		else if (strcmp(value, "Mod4") == 0)
			newmod = SWM_MOD_4;
		else if (strcmp(value, "Control") == 0)
			newmod = SWM_MOD_CONTROL;
		else {
			send_config_error(key,
			    "must be Mod1, Mod4, or Control");
			return;
		}
		update_modkey(newmod);
		strlcpy(cfg_modkey, value, sizeof(cfg_modkey));
		needs_config = 1;
		needs_keybinds = 1;

	/* --- Keybind customization --- */

	} else if (strncmp(key, "bind[", 5) == 0) {
		/*
		 * bind[action_name] = MOD+key
		 * Uses libswm's setconfbinding() for full spectrwm compat.
		 */
		char	 selector[64];
		char	*emsg = NULL;
		char	*end;

		strlcpy(selector, key + 5, sizeof(selector));
		end = strchr(selector, ']');
		if (end == NULL) {
			send_config_error(key, "missing ]");
			return;
		}
		*end = '\0';

		if (setconfbinding(SWM_ASOP_BASIC, selector, value, 0,
		    &emsg) != 0) {
			send_config_error(key, emsg ? emsg : "invalid binding");
			free(emsg);
			return;
		}
		free(emsg);
		needs_keybinds = 1;

	} else if (strcmp(key, "unbind") == 0) {
		/*
		 * unbind = MOD+key
		 * Empty selector means unbind (remove binding for that key).
		 */
		char	*emsg = NULL;

		if (setconfbinding(SWM_ASOP_BASIC, "", value, 0, &emsg) != 0) {
			send_config_error(key, emsg ? emsg : "invalid key");
			free(emsg);
			return;
		}
		free(emsg);
		needs_keybinds = 1;

	/* --- Deprecated aliases --- */

	} else if (strcmp(key, "title_class_enabled") == 0) {
		if (!set_bool(key, value, &window_class_enabled)) return;
		needs_bar = 1;
	} else if (strcmp(key, "title_name_enabled") == 0) {
		/* spectrwm maps this to window_instance_enabled. */
		if (!set_bool(key, value, &window_instance_enabled)) return;
		needs_bar = 1;

	/* --- Unknown --- */

	} else {
		send_config_error(key, "unknown config key");
		return;
	}

	if (needs_config)
		send_config();
	if (needs_keybinds)
		send_keybinds();
	if (needs_layout)
		layout_dirty = 1;
	if (needs_bar)
		send_bar();

	send_config_ack(key, value);
}

static void
handle_config_reset(void)
{
	extern int	border_width;
	extern int	tile_gap;
	extern bool	bar_enabled;
	extern bool	bar_at_bottom;
	extern int	bar_border_width;
	extern int	bar_height;
	extern int	bar_justify;
	extern int	bar_padding_horizontal;
	extern int	bar_padding_vertical;
	extern int	bar_workspace_limit;
	extern char	*bar_format;
	extern bool	disable_border;
	extern bool	disable_border_always;
	extern bool	disable_padding;
	extern bool	disable_padding_always;
	extern int	region_padding;
	extern bool	maximize_hide_bar;
	extern bool	maximize_hide_other;
	extern bool	max_layout_maximize;
	extern bool	fullscreen_hide_other;
	extern int	fullscreen_unfocus;
	extern int	maximized_unfocus;
	extern bool	clock_enabled;
	extern char	*clock_format;
	extern bool	stack_enabled;
	extern bool	iconic_enabled;
	extern bool	urgent_enabled;
	extern bool	urgent_collapse;
	extern bool	window_class_enabled;
	extern bool	window_instance_enabled;
	extern bool	window_name_enabled;
	extern int	workspace_limit;
	extern bool	workspace_autorotate;
	extern bool	workspace_clamp;
	extern uint32_t	workspace_indicator;
	extern bool	cycle_empty;
	extern bool	cycle_visible;
	extern int	focus_close;
	extern bool	focus_close_wrap;
	extern int	focus_default;
	extern int	spawn_position;
	extern int	uniconify_order;
	extern double	dialog_ratio;
	extern bool	center_adaptive;
	extern bool	center_autobalance;
	extern bool	center_noautostack;
	extern bool	center_nowrap;

	/* Spectrwm defaults. */
	border_width = 1;
	tile_gap = 0;
	region_padding = 0;
	disable_border = false;
	disable_border_always = false;
	disable_padding = false;
	disable_padding_always = false;

	bar_enabled = true;
	bar_at_bottom = false;
	bar_border_width = 1;
	bar_height = 18 + 2 * (1 + 2);
	bar_justify = 0;
	bar_padding_horizontal = 0;
	bar_padding_vertical = 0;
	bar_workspace_limit = 0;
	free(bar_format);
	bar_format = NULL;

	maximize_hide_bar = false;
	maximize_hide_other = false;
	max_layout_maximize = true;
	fullscreen_hide_other = false;
	fullscreen_unfocus = 0;
	maximized_unfocus = 1;
	dialog_ratio = 0.6;
	spawn_position = 0;

	center_adaptive = false;
	center_autobalance = false;
	center_noautostack = false;
	center_nowrap = false;

	clock_enabled = true;
	free(clock_format);
	if ((clock_format = strdup("%a %b %d %R %Z %Y")) == NULL)
		err(1, "clock_format: strdup");
	stack_enabled = true;
	iconic_enabled = false;
	urgent_enabled = false;
	urgent_collapse = false;
	/* Web backend shows class:instance by default. */
	window_class_enabled = true;
	window_instance_enabled = true;
	window_name_enabled = false;

	focus_close = 3;	/* SWM_STACK_BELOW */
	focus_close_wrap = true;
	focus_default = 0;
	uniconify_order = 0;

	workspace_limit = 10;
	cycle_empty = false;
	cycle_visible = false;
	workspace_autorotate = false;
	workspace_clamp = false;
	workspace_indicator = 0x001 | 0x002 | 0x200 | 0x2000;

	strlcpy(cfg_color_focus, "red", sizeof(cfg_color_focus));
	strlcpy(cfg_color_unfocus, "#888888", sizeof(cfg_color_unfocus));
	strlcpy(cfg_bar_color, "black", sizeof(cfg_bar_color));
	strlcpy(cfg_bar_font_color, "#a0a0a0", sizeof(cfg_bar_font_color));
	strlcpy(cfg_bar_border_color, "#008080", sizeof(cfg_bar_border_color));
	strlcpy(cfg_modkey, "Mod1", sizeof(cfg_modkey));
	update_modkey(SWM_MOD_1);

	/* Reset mark strings to match main() init / setup_marks. */
	{
	extern char	*focus_mark_none;
	extern char	*focus_mark_normal;
	extern char	*focus_mark_floating;
	extern char	*focus_mark_free;
	extern char	*focus_mark_maximized;
	extern char	*workspace_mark_current;
	extern char	*workspace_mark_current_suffix;
	extern char	*workspace_mark_urgent;
	extern char	*workspace_mark_urgent_suffix;
	extern char	*workspace_mark_active;
	extern char	*workspace_mark_active_suffix;
	extern char	*workspace_mark_empty;
	extern char	*workspace_mark_empty_suffix;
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

#define RESETMARK(var, val) do {			\
	free(var);					\
	if (((var) = strdup(val)) == NULL)		\
		err(1, "reset: strdup");		\
} while (0)
	RESETMARK(focus_mark_none, "");
	RESETMARK(focus_mark_normal, "");
	RESETMARK(focus_mark_floating, "(f)");
	RESETMARK(focus_mark_free, "(*)");
	RESETMARK(focus_mark_maximized, "(m)");
	RESETMARK(workspace_mark_current, "*");
	RESETMARK(workspace_mark_current_suffix, "");
	RESETMARK(workspace_mark_urgent, "!");
	RESETMARK(workspace_mark_urgent_suffix, "");
	RESETMARK(workspace_mark_active, "^");
	RESETMARK(workspace_mark_active_suffix, "");
	RESETMARK(workspace_mark_empty, "-");
	RESETMARK(workspace_mark_empty_suffix, "");
	RESETMARK(stack_mark_vertical, "[|]");
	RESETMARK(stack_mark_vertical_flip, "[>]");
	RESETMARK(stack_mark_vertical_center, "(|)");
	RESETMARK(stack_mark_vertical_center_flip, "(>)");
	RESETMARK(stack_mark_horizontal, "[-]");
	RESETMARK(stack_mark_horizontal_flip, "[v]");
	RESETMARK(stack_mark_horizontal_center, "(-)");
	RESETMARK(stack_mark_horizontal_center_flip, "(v)");
	RESETMARK(stack_mark_max, "[ ]");
	RESETMARK(stack_mark_floating, "[~]");
#undef RESETMARK
	}

	send_config();
	handle_config_dump();
	layout_dirty = 1;
}

static void
handle_config_msg(const char *msg, size_t len)
{
	char	ckey[64], cval[256];

	(void)len;

	if (strstr(msg, "\"type\":\"config_set\"") != NULL &&
	    parse_config_set(msg, ckey, sizeof(ckey), cval, sizeof(cval)))
		handle_config_set(ckey, cval);
	else if (strstr(msg, "\"type\":\"config_dump\"") != NULL)
		handle_config_dump();
	else if (strstr(msg, "\"type\":\"config_reset\"") != NULL)
		handle_config_reset();
	else
		warnx("unknown config message");
}

/* --- Actions ------------------------------------------------------------- */

static void
action_switch_ws(int ws_idx)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r = s->r_focus;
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
action_focus_main(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct swm_win		*w;

	if (s->r_focus == NULL || s->r_focus->ws == NULL)
		return;

	ws = s->r_focus->ws;

	/* Find the master window via libswm helper. */
	w = get_main_window(ws);
	if (w == NULL)
		return;

	/*
	 * If already on main, toggle back to previously focused
	 * window (matching spectrwm focus_main behavior).
	 */
	if (w == s->focus) {
		w = get_ws_focus_prev(ws);
		if (w == NULL || w == s->focus)
			return;
	}

	set_focus(s, w);
	set_ws_focus(ws, w);
	send_layout();
	send_bar();
}

static void
action_focus_next(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;

	if (s->focus == NULL)
		return;

	/* Skip hidden (iconified) windows. */
	w = TAILQ_NEXT(s->focus, entry);
	while (w != NULL && HIDDEN(w))
		w = TAILQ_NEXT(w, entry);
	if (w == NULL) {
		w = TAILQ_FIRST(&s->focus->ws->winlist);
		while (w != NULL && HIDDEN(w))
			w = TAILQ_NEXT(w, entry);
	}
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

	/* Skip hidden (iconified) windows. */
	w = TAILQ_PREV(s->focus, swm_win_list, entry);
	while (w != NULL && HIDDEN(w))
		w = TAILQ_PREV(w, swm_win_list, entry);
	if (w == NULL) {
		w = TAILQ_LAST(&s->focus->ws->winlist, swm_win_list);
		while (w != NULL && HIDDEN(w))
			w = TAILQ_PREV(w, swm_win_list, entry);
	}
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

	ws = wscr.base.r_focus->ws;
	if (ws == NULL)
		return;

	/* Find current layout in order, advance to next. */
	for (i = 0; i < layout_order_count; i++) {
		if (ws->cur_layout == layout_order[i]) {
			i = (i + 1) % layout_order_count;
			ws->prev_layout = ws->cur_layout;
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

	if (s->focus == NULL || FULLSCREEN(s->focus))
		return;

	ws = s->focus->ws;
	if (ws_maxstack(ws))
		return;

	cur = s->focus;
	main_w = get_main_window(ws);

	if (main_w == NULL)
		return;

	/*
	 * Matching spectrwm: if already master, swap with the
	 * previously-focused window (toggle-back behavior).
	 */
	if (main_w == cur) {
		cur = get_ws_focus_prev(ws);
		if (cur == NULL)
			return;
		main_w = s->focus;
	}

	/*
	 * Swap cur and main_w in the winlist.
	 * After removal, cur goes to HEAD (master position),
	 * main_w goes to cur's old position.
	 */
	{
	struct swm_win	*prev_cur;

	/* Find cur's predecessor to place main_w after removal. */
	prev_cur = TAILQ_PREV(cur, swm_win_list, entry);

	TAILQ_REMOVE(&ws->winlist, cur, entry);
	TAILQ_REMOVE(&ws->winlist, main_w, entry);

	/* cur goes to head (main_w's old position). */
	TAILQ_INSERT_HEAD(&ws->winlist, cur, entry);

	/*
	 * main_w goes to cur's old position.
	 * Use prev_cur: if it's still in the list, insert after it;
	 * if it was main_w (already removed), insert after cur
	 * (which is now at HEAD); if NULL, cur was second element,
	 * so insert after cur at HEAD.
	 */
	if (prev_cur != NULL && prev_cur != main_w)
		TAILQ_INSERT_AFTER(&ws->winlist, prev_cur, main_w, entry);
	else
		TAILQ_INSERT_AFTER(&ws->winlist, cur, main_w, entry);
	}

	layout_dirty = 1;
}

static void
action_master_grow(void)
{
	struct swm_workspace	*ws = wscr.base.r_focus->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERGROW);
	layout_dirty = 1;
}

static void
action_master_shrink(void)
{
	struct swm_workspace	*ws = wscr.base.r_focus->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERSHRINK);
	layout_dirty = 1;
}

static void
action_master_add(void)
{
	struct swm_workspace	*ws = wscr.base.r_focus->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERADD);
	layout_dirty = 1;
}

static void
action_master_del(void)
{
	struct swm_workspace	*ws = wscr.base.r_focus->ws;

	if (ws && ws->cur_layout && ws->cur_layout->l_config)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_MASTERDEL);
	layout_dirty = 1;
}

static void
action_layout_vertical(void)
{
	extern struct swm_layout	layouts[];
	struct swm_workspace		*ws = wscr.base.r_focus->ws;

	if (ws == NULL)
		return;
	ws->prev_layout = ws->cur_layout;
	ws->cur_layout = &layouts[SWM_V_STACK];
	layout_dirty = 1;
}

static void
action_layout_horizontal(void)
{
	extern struct swm_layout	layouts[];
	struct swm_workspace		*ws = wscr.base.r_focus->ws;

	if (ws == NULL)
		return;
	ws->prev_layout = ws->cur_layout;
	ws->cur_layout = &layouts[SWM_H_STACK];
	layout_dirty = 1;
}

static void
action_float_toggle(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w = s->focus;

	if (w == NULL || FULLSCREEN(w))
		return;

	if (ABOVE(w)) {
		/*
		 * Going tiled: save float geometry (ABOVE is still set
		 * so store_float_geom's guard passes), then clear flags.
		 */
		store_float_geom(w);
		w->ewmh_flags &= ~(SWM_F_ABOVE | SWM_F_MAXIMIZED |
		    SWM_F_BELOW);
	} else if (MAXIMIZED(w) || BELOW(w)) {
		/*
		 * MAXIMIZED/BELOW: just clear those without setting
		 * ABOVE (matching spectrwm).
		 */
		w->ewmh_flags &= ~(SWM_F_MAXIMIZED | SWM_F_BELOW);
	} else {
		/*
		 * Going floating: save current tiled geometry directly.
		 * store_float_geom() would bail because ABOVE is not
		 * yet set, so save g_float by hand.
		 */
		w->g_float = w->g;
		w->g_float.x -= w->g_grav.x;
		w->g_float.y -= w->g_grav.y;
		if (w->ws->r) {
			w->g_floatref = w->ws->r->g;
			w->g_floatref_root = false;
		}
		w->g_float_xy_valid = true;
		w->ewmh_flags |= SWM_F_ABOVE;
		w->ewmh_flags &= ~(SWM_F_MAXIMIZED | SWM_F_BELOW);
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
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r = s->r_focus;
	struct swm_workspace	*nws;
	int			 idx, start;

	extern int	workspace_limit;
	extern bool	cycle_empty;

	if (r == NULL || r->ws == NULL)
		return;

	start = r->ws->idx;
	idx = start;
	do {
		idx = (idx + 1) % workspace_limit;
		if (idx == start)
			return;	/* wrapped without finding one */
		if (cycle_empty)
			break;
		nws = get_workspace(s, idx);
		/* Skip empty, non-visible workspaces. */
		if (nws != NULL && (!TAILQ_EMPTY(&nws->winlist) ||
		    nws->r != NULL))
			break;
	} while (1);

	action_switch_ws(idx);
}

static void
action_ws_prev(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r = s->r_focus;
	struct swm_workspace	*nws;
	int			 idx, start;

	extern int	workspace_limit;
	extern bool	cycle_empty;

	if (r == NULL || r->ws == NULL)
		return;

	start = r->ws->idx;
	idx = start;
	do {
		idx = (idx + workspace_limit - 1) % workspace_limit;
		if (idx == start)
			return;
		if (cycle_empty)
			break;
		nws = get_workspace(s, idx);
		if (nws != NULL && (!TAILQ_EMPTY(&nws->winlist) ||
		    nws->r != NULL))
			break;
	} while (1);

	action_switch_ws(idx);
}

static void
action_ws_prior(void)
{
	struct swm_region	*r = wscr.base.r_focus;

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
 * Send list of iconified windows to the browser for a picker UI.
 * Matches spectrwm uniconify() which uses dmenu — the web backend
 * shows a modal in the browser instead.
 */
static void
action_uniconify(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct swm_win		*w;
	struct web_win		*ww;
	char			 buf[WEB_CTRLBUF_SIZE];
	char			*p = buf;
	int			 rem = sizeof(buf);
	int			 n, first = 1;

	if (wscr.base.r_focus == NULL)
		return;

	ws = wscr.base.r_focus->ws;

	n = snprintf(p, rem, "{\"type\":\"uniconify_list\",\"windows\":[");
	if (n >= rem)
		return;
	p += n; rem -= n;

	TAILQ_FOREACH(w, &s->iconified, iconify_entry) {
		if (w->ws != ws)
			continue;
		ww = WEB_WIN(w);
		if (!first) {
			if (rem < 2)
				return;
			*p++ = ',';
			rem--;
		}
		first = 0;

		/* Escape window name for JSON. */
		{
			char	ename[128];

			json_escape(w->win_name ? w->win_name : "terminal",
			    ename, sizeof(ename));
			n = snprintf(p, rem,
			    "{\"id\":%d,\"name\":\"%s\"}",
			    ww->id, ename);
		}
		if (n >= rem)
			return;
		p += n; rem -= n;
	}

	n = snprintf(p, rem, "]}");
	if (n >= rem)
		return;
	p += n;

	ctrl_queue(buf, (size_t)(p - buf));
}

/*
 * Uniconify a specific window by ID.
 * Called when the user picks from the browser's uniconify list.
 */
static void
action_uniconify_win(int id)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct web_win		*ww;
	struct swm_win		*w;

	ww = find_web_win(id);
	if (ww == NULL)
		return;

	w = &ww->w;
	if (!HIDDEN(w))
		return;

	ws = w->ws;

	/* Clear HIDDEN flag. */
	w->ewmh_flags &= ~SWM_F_HIDDEN;

	/* Remove from iconified list. */
	TAILQ_REMOVE(&s->iconified, w, iconify_entry);

	/* Focus the restored window. */
	set_focus(s, w);
	set_ws_focus(ws, w);

	/* Tell browser to show the window. */
	send_show(ww->id);

	layout_dirty = 1;
}

/* --- Handle incoming control messages ------------------------------------ */

static void
handle_control_msg(const char *msg, size_t len)
{
	extern int	workspace_limit;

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
			if (fw != NULL && fw->w.ws == s->r_focus->ws &&
			    !HIDDEN(&fw->w) && s->focus != &fw->w) {
				set_focus(s, &fw->w);
				set_ws_focus(fw->w.ws, &fw->w);
				send_layout();
				send_bar();
			}
		} else if (strcmp(action, "focus_next") == 0)
			action_focus_next();
		else if (strcmp(action, "focus_prev") == 0)
			action_focus_prev();
		else if (strcmp(action, "focus_main") == 0)
			action_focus_main();
		else if (strcmp(action, "cycle_layout") == 0)
			action_cycle_layout();
		else if (strcmp(action, "close_win") == 0 ||
		    strcmp(action, "wind_del") == 0 ||
		    strcmp(action, "wind_kill") == 0)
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
		else if (strncmp(action, "uniconify_win,", 14) == 0) {
			char	*ep;
			long	 v = strtol(action + 14, &ep, 10);
			if (*ep == '\0' && v >= 0)
				action_uniconify_win((int)v);
		} else if (strcmp(action, "bar_toggle") == 0) {
			extern bool	bar_enabled;
			bar_enabled = !bar_enabled;
			send_config();
			layout_dirty = 1;
		} else if (strcmp(action, "quit") == 0)
			running = 0;
		else if (strncmp(action, "mvws_", 5) == 0) {
			char	*ep;
			long	 v = strtol(action + 5, &ep, 10);
			if (*ep == '\0' && v >= 0 && v < workspace_limit)
				action_mvws((int)v);
		} else if (strncmp(action, "ws_", 3) == 0) {
			if (strcmp(action + 3, "next") == 0)
				action_ws_next();
			else if (strcmp(action + 3, "prev") == 0)
				action_ws_prev();
			else if (strcmp(action + 3, "prior") == 0)
				action_ws_prior();
			else {
				char	*ep;
				long	 v = strtol(action + 3, &ep, 10);
				if (*ep == '\0' && v >= 0 && v < workspace_limit)
					action_switch_ws((int)v);
			}
		} else
			warnx("unknown action: %s", action);
	} else if ((n = sscanf(msg, "{\"type\":\"resize\",\"w\":%d,\"h\":%d}",
	    &w, &h)) == 2) {
		if (w > 0 && w <= 32767 && h > 0 && h <= 32767) {
			screen_w = w;
			screen_h = h;
			WIDTH(wscr.base.r_focus) = w;
			HEIGHT(wscr.base.r_focus) = h;
			wscr.base.r_focus->g_usable = wscr.base.r_focus->g;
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
		/* Send config and keybinds, then initial layout. */
		send_config();
		send_keybinds();
		layout_dirty = 1;
		/*
		 * A fresh session is empty but for the splash; open a few
		 * terminals so the page is usable the moment a browser
		 * connects and the tiling is visible straight away, the way a
		 * web shell is expected to work.
		 */
		if (wscr.base.focus == NULL) {
			int i;
			for (i = 0; i < 3; i++)
				action_spawn_term();
		}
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
		if (ctrl_wsi == wsi) {
			struct ctrl_msg	*cm;

			ctrl_wsi = NULL;
			/* Drain stale messages to avoid leaks. */
			while ((cm = TAILQ_FIRST(&ctrl_msgs)) != NULL) {
				TAILQ_REMOVE(&ctrl_msgs, cm, entry);
				free(cm->data);
				free(cm);
			}
		}
		break;

	default:
		break;
	}
	return (0);
}

static int
callback_config(struct lws *wsi, enum lws_callback_reasons reason,
    void *user, void *in, size_t len)
{
	(void)user;

	switch (reason) {
	case LWS_CALLBACK_ESTABLISHED:
		if (cfg_wsi != NULL) {
			warnx("config WebSocket rejected: already connected");
			return (-1);
		}
		warnx("config WebSocket connected");
		cfg_wsi = wsi;
		/* Send initial config dump. */
		handle_config_dump();
		break;

	case LWS_CALLBACK_RECEIVE:
		handle_config_msg((const char *)in, len);
		break;

	case LWS_CALLBACK_SERVER_WRITEABLE:
		{
		struct ctrl_msg	*cm;

		cm = TAILQ_FIRST(&cfg_msgs);
		if (cm) {
			lws_write(wsi, cm->data + LWS_PRE, cm->len,
			    LWS_WRITE_TEXT);
			TAILQ_REMOVE(&cfg_msgs, cm, entry);
			free(cm->data);
			free(cm);
			if (!TAILQ_EMPTY(&cfg_msgs))
				lws_callback_on_writable(wsi);
		}
		}
		break;

	case LWS_CALLBACK_CLOSED:
		warnx("config WebSocket disconnected");
		if (cfg_wsi == wsi) {
			struct ctrl_msg	*cm;

			cfg_wsi = NULL;
			/* Drain stale messages to avoid leaks. */
			while ((cm = TAILQ_FIRST(&cfg_msgs)) != NULL) {
				TAILQ_REMOVE(&cfg_msgs, cm, entry);
				free(cm->data);
				free(cm);
			}
		}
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
			if (cols < 1) cols = 1;
			if (rows < 1) rows = 1;
			term_resize(pss->ww, cols, rows);
			break;
		}

		/*
		 * Check for title change message (text frame).
		 * xterm.js fires onTitleChange when the shell sets the
		 * window title via OSC escape sequences; the browser
		 * relays it here so win_name stays current for the bar
		 * (+W format) and the uniconify picker.
		 *
		 * Use sscanf for parsing — handles optional whitespace
		 * from different JSON encoders (browser JSON.stringify
		 * produces compact JSON, other clients may not).
		 */
		if (lws_frame_is_binary(wsi) == 0 && len > 0) {
			char	 ttype[16], ttitle[256];

			if (sscanf((const char *)in,
			    " { \"type\" : \"%15[^\"]\" , \"title\" : \"%255[^\"]\" }",
			    ttype, ttitle) == 2 &&
			    strcmp(ttype, "title") == 0) {
				free(pss->ww->w.win_name);
				pss->ww->w.win_name = strdup(ttitle);
				send_bar();
				break;
			}
		}

		/* Terminal input: write to PTY. */
		if (pss->ww->pty_fd >= 0) {
			const unsigned char	*bp = in;
			size_t			 rem = len;
			ssize_t			 nw;

			while (rem > 0) {
				nw = write(pss->ww->pty_fd, bp, rem);
				if (nw < 0) {
					if (errno == EAGAIN || errno == EINTR)
						break;
					warnx("write to pty failed");
					break;
				}
				bp += nw;
				rem -= (size_t)nw;
			}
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
	{ "config",	callback_config,	0,			WEB_CTRLBUF_SIZE, 0, NULL, 0 },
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

/* libswm's list of the screens: the one, wscr. */
static struct swm_screen	*screen_list[1];

static void
setup_screen(void)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_region	*r, *rr;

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

	/*
	 * The screen's root region, the shape swm-x11 and swm-wl both
	 * have.  libswm asks about it by name — win_free() is "on the
	 * root workspace" — so pointing s->r at the one live region
	 * made every window on the workspace being shown report free,
	 * and put that region at index 1 rather than 0 in
	 * get_region_index.  It is not in s->rl: it is no monitor.
	 */
	if ((rr = calloc(1, sizeof(struct web_region))) == NULL)
		err(1, "setup_screen: calloc root region");
	s->r = rr;
	s->r->s = s;
	X(s->r) = 0;
	Y(s->r) = 0;
	WIDTH(s->r) = screen_w;
	HEIGHT(s->r) = screen_h;
	s->r->g_usable = s->r->g;
	s->r->ws = get_workspace(s, -1);
	s->r->ws->r = s->r;
	{
		extern struct swm_layout	layouts[];
		s->r->ws->cur_layout = &layouts[SWM_FLOATING_STACK];
	}

	s->r_focus = r;
	s->focus = NULL;
	s->managed_count = 0;

	screen_list[0] = s;
	ctx->screens = screen_list;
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
		char	*ep;
		long	 val;

		switch (ch) {
		case 'p':
			val = strtol(optarg, &ep, 10);
			if (ep == optarg || *ep != '\0' ||
			    val < 1 || val > 65535)
				errx(1, "invalid port: %s", optarg);
			listen_port = (int)val;
			break;
		case 'w':
			val = strtol(optarg, &ep, 10);
			if (ep == optarg || *ep != '\0' ||
			    val < 1 || val > 32767)
				errx(1, "invalid width: %s", optarg);
			screen_w = (int)val;
			break;
		case 'h':
			val = strtol(optarg, &ep, 10);
			if (ep == optarg || *ep != '\0' ||
			    val < 1 || val > 32767)
				errx(1, "invalid height: %s", optarg);
			screen_h = (int)val;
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
	 * Override spectrwm keybindings for the web backend.
	 * - Mod+Q: close window (spectrwm: restart)
	 * - Mod+Shift+Q: close window (spectrwm: quit)
	 * - Mod+T: layout_vertical (spectrwm: float_toggle)
	 * - Mod+Y: layout_horizontal (spectrwm: unbound)
	 * - Mod+F: float_toggle (spectrwm: search_win)
	 */
	{
		extern uint16_t	 mod_key;

		setbinding(mod_key, KEYBIND, SWM_XK_q, 0,
		    FN_WIND_DEL, 0, NULL);
		setbinding(mod_key | SWM_MOD_SHIFT, KEYBIND, SWM_XK_q, 0,
		    FN_WIND_DEL, 0, NULL);
		setbinding(mod_key, KEYBIND, SWM_XK_t, 0,
		    FN_LAYOUT_VERTICAL, 0, NULL);
		setbinding(mod_key, KEYBIND, 0x79 /* y */, 0,
		    FN_LAYOUT_HORIZONTAL, 0, NULL);
		setbinding(mod_key, KEYBIND, SWM_XK_f, 0,
		    FN_FLOAT_TOGGLE, 0, NULL);
	}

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

	/* Set default mark strings (matches spectrwm load_defaults). */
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
		extern char	*workspace_mark_current;
		extern char	*workspace_mark_current_suffix;
		extern char	*workspace_mark_urgent;
		extern char	*workspace_mark_urgent_suffix;
		extern char	*workspace_mark_active;
		extern char	*workspace_mark_active_suffix;
		extern char	*workspace_mark_empty;
		extern char	*workspace_mark_empty_suffix;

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
		SETMARK(workspace_mark_current, "*");
		SETMARK(workspace_mark_current_suffix, "");
		SETMARK(workspace_mark_urgent, "!");
		SETMARK(workspace_mark_urgent_suffix, "");
		SETMARK(workspace_mark_active, "^");
		SETMARK(workspace_mark_active_suffix, "");
		SETMARK(workspace_mark_empty, "-");
		SETMARK(workspace_mark_empty_suffix, "");

#undef SETMARK
	}

	/*
	 * Load config file.  Follows spectrwm convention:
	 * ~/.scrotwmos.conf, simple key = value format.
	 */
	{
		char	 confpath[PATH_MAX];
		char	 line[512], ckey[64], cval[256];
		FILE	*fp;

		snprintf(confpath, sizeof(confpath), "%s/.scrotwmos.conf",
		    getenv("HOME") ? getenv("HOME") : ".");
		fp = fopen(confpath, "r");
		if (fp != NULL) {
			warnx("loading config: %s", confpath);
			while (fgets(line, sizeof(line), fp) != NULL) {
				/* Skip comments and blank lines. */
				if (line[0] == '#' || line[0] == '\n')
					continue;
				/* Strip trailing newline/whitespace. */
				line[strcspn(line, "\n")] = '\0';
				{
				char	*ep;
				ep = line + strlen(line) - 1;
				while (ep >= line && (*ep == ' ' || *ep == '\t'))
					*ep-- = '\0';
				}
				/*
				 * Parse "key = value" or "key=value".
				 * Also handle "key =" with empty value.
				 * The key pattern includes brackets for
				 * bind[action] syntax.
				 */
				if (sscanf(line, " %63[]a-z_0-9[] = %255[^\n]",
				    ckey, cval) == 2) {
					handle_config_set(ckey, cval);
				} else if (sscanf(line,
				    " %63[]a-z_0-9[] =",
				    ckey) == 1 && strchr(line, '=')) {
					handle_config_set(ckey, "");
				}
			}
			fclose(fp);
		}
	}

	/* Set up screen and region. */
	setup_screen();

	/*
	 * Disable per-workspace bar reservation for all workspaces.
	 * The browser CSS already positions the terminal container below
	 * the status bar, so swm_stack() must not subtract bar_height
	 * again.  Must happen after setup_screen() which reinitializes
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
			got_sigchld = 0;
			term_reap_children();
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
