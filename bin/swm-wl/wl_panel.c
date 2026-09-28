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
 * wl_panel.c -- the dom0's panels:
 * MOD+F1..F12, drawn by the compositor over the focused output, never by
 * a client.  One is open at a time.  While it is, the input is the dom0's
 * (dom0_owns_input): every key press is the panel's, and a click reaches
 * nothing (guru_button).  MOD+Fn only opens its panel; Esc closes it, and
 * a panel a real keyboard opened only a real Esc closes, so no program can
 * take the user's panel away and leave its own fake showing.  Under the
 * lock only F9 and F10 open, above the lock, and the lock keeps its seat.
 * Built: F1 help, F9 about, F10 power; F2 to F8 are not yet, F11 and F12
 * reserved.  Its words are ours but the world's name, which is escaped.
 */

#include "wl.h"
#include "lib/libswm/safe_text.h"

#include <sys/utsname.h>

#include <err.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PANEL_NONE	(-1)	/* no panel open; 1..12 are */
#define PANEL_BORDER	6
#define PANEL_LINES	8
#define PANEL_LINE_H	16	/* a line's height when no font is up */
#define PANEL_W_MAX	960
#define PANEL_RAW	256	/* a line's words */
#define PANEL_ESC	(4 * PANEL_RAW)	/* safe_text: a byte at most \xNN */
#define PANEL_TEXT	(sizeof("+@stp;") - 1 + PANEL_ESC)

#define PANEL_GREEN	0xff33ff66U
#define PANEL_BLACK	0xff000000U

static struct wlr_scene_tree	*panel_tree;	/* above the lock */
static struct wlr_scene_tree	*sheet;		/* one open panel, drawn */
static struct wlr_output	*panel_output;
static struct wl_listener	 panel_output_destroy;
static int			 panel_open = PANEL_NONE;
static bool			 panel_real;	/* a real keyboard opened it */
static bool			 panel_drawn;	/* its words are on the glass */

static void	panel_close(void);

static void
argb_to_float(uint32_t argb, float c[4])
{
	c[0] = (float)((argb >> 16) & 0xff) / 255.0f;
	c[1] = (float)((argb >> 8) & 0xff) / 255.0f;
	c[2] = (float)(argb & 0xff) / 255.0f;
	c[3] = 1.0f;
}

/* Line idx of panel n into raw; "" for none. */
static void
panel_words(char *raw, size_t len, int n, int idx)
{
	static const char	*help[PANEL_LINES] = {
		"Panels",
		"",
		"MOD+F1     this help",
		"MOD+F9     about this machine",
		"MOD+F10    power off",
		"MOD+F2..F8 not yet",
		"",
		"Esc closes"
	};
	static const char	*power[PANEL_LINES] = {
		"Power",
		"",
		"Enter powers the machine off.",
		"",
		"Esc closes",
		"", "", ""
	};
	struct utsname		 u;
	char			 host[256];

	raw[0] = '\0';
	switch (n) {
	case 1:
		(void)snprintf(raw, len, "%s", help[idx]);
		break;
	case 10:
		(void)snprintf(raw, len, "%s", power[idx]);
		break;
	case 9:
		switch (idx) {
		case 0:
			(void)snprintf(raw, len, "About");
			break;
		case 2:
			(void)snprintf(raw, len, "%s %s", SWM_NAME,
			    SWM_VERSION);
			break;
		case 3:
			/* A build string only when it says more. */
			if (strcmp(buildstr, SWM_VERSION) != 0)
				(void)snprintf(raw, len, "build %s",
				    buildstr);
			break;
		case 4:
			if (uname(&u) == 0)
				(void)snprintf(raw, len, "kernel %s",
				    u.release);
			break;
		case 5:
			/* The world's name: outside words, escaped below. */
			if (gethostname(host, sizeof(host)) == 0) {
				host[sizeof(host) - 1] = '\0';
				(void)snprintf(raw, len, "world %s", host);
			}
			break;
		case 7:
			(void)snprintf(raw, len, "Esc closes");
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
}

/* The output the panel is drawn on: the focused region's. */
static struct wlr_output *
panel_where(void)
{
	struct swm_region	*r = wscr.base.r_focus;

	if (r == NULL)
		r = TAILQ_FIRST(&wscr.base.rl);
	return (r != NULL ? WL_REGION(r)->output : NULL);
}

static void
panel_output_destroy_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	panel_close();
}

static void
panel_watch(struct wlr_output *o)
{
	if (panel_output == o)
		return;
	if (panel_output != NULL)
		wl_list_remove(&panel_output_destroy.link);
	panel_output = o;
	if (o != NULL) {
		panel_output_destroy.notify = panel_output_destroy_handler;
		wl_signal_add(&o->events.destroy, &panel_output_destroy);
	}
}

/*
 * Draw the open panel: a black cover over its output, a green frame, and
 * its lines inside, each through safe_text and drawn with markup off.
 * Drawn anew on open and on a layout change, never otherwise.
 */
static void
panel_draw(void)
{
	struct wlr_output	*o;
	struct wlr_scene_buffer	*sb;
	struct wlr_scene_rect	*frame, *inner;
	struct wlr_buffer	*buf;
	struct wlr_box		 box;
	char			 raw[PANEL_RAW], esc[PANEL_ESC];
	char			 text[PANEL_TEXT];
	float			 green[4], black[4];
	int			 i, lh, bw, bh, px, py, iw;

	if (sheet != NULL)
		wlr_scene_node_destroy(&sheet->node);
	sheet = NULL;
	panel_drawn = false;
	if (panel_tree == NULL || panel_open == PANEL_NONE ||
	    (o = panel_where()) == NULL) {
		panel_watch(NULL);
		return;
	}
	panel_watch(o);
	wlr_output_layout_get_box(output_layout, o, &box);
	if (box.width <= 0 || box.height <= 0 ||
	    (sheet = wlr_scene_tree_create(panel_tree)) == NULL)
		return;
	wlr_scene_node_set_position(&sheet->node, box.x, box.y);
	argb_to_float(PANEL_GREEN, green);
	argb_to_float(PANEL_BLACK, black);

	lh = bar_font_ready() ? bar_font_height() : PANEL_LINE_H;
	if (lh < 1)
		lh = PANEL_LINE_H;
	bw = box.width - 4 * PANEL_BORDER;
	if (bw > PANEL_W_MAX)
		bw = PANEL_W_MAX;
	bh = (2 * PANEL_LINES + 1) * lh;
	px = (box.width - bw) / 2;
	py = (box.height - bh) / 2;
	if (py < 0)
		py = 0;
	(void)wlr_scene_rect_create(sheet, box.width, box.height, black);
	iw = bw - 4 * PANEL_BORDER;
	if (iw <= 0 || (frame = wlr_scene_rect_create(sheet, bw, bh,
	    green)) == NULL || (inner = wlr_scene_rect_create(sheet,
	    bw - 2 * PANEL_BORDER, bh - 2 * PANEL_BORDER, black)) == NULL)
		return;
	wlr_scene_node_set_position(&frame->node, px, py);
	wlr_scene_node_set_position(&inner->node, px + PANEL_BORDER,
	    py + PANEL_BORDER);
	for (i = 0; i < PANEL_LINES && bar_font_ready(); i++) {
		panel_words(raw, sizeof(raw), panel_open, i);
		if (raw[0] == '\0')
			continue;
		(void)safe_text(esc, sizeof(esc), raw);
		(void)snprintf(text, sizeof(text), "+@stp;%s", esc);
		if ((buf = bar_text_buffer(text, iw, lh, 0, PANEL_GREEN,
		    PANEL_BLACK)) == NULL)
			continue;
		sb = wlr_scene_buffer_create(sheet, buf);
		wlr_buffer_drop(buf);
		if (sb == NULL)
			continue;
		wlr_scene_node_set_position(&sb->node,
		    px + 2 * PANEL_BORDER, py + lh + i * 2 * lh);
		panel_drawn = true;
	}
}

bool
panel_shown(void)
{
	return (panel_open != PANEL_NONE);
}

static void
panel_close(void)
{
	if (panel_open == PANEL_NONE)
		return;
	warnx("panel %d: closed", panel_open);
	panel_open = PANEL_NONE;
	panel_draw();
	/* Refused while the lock or a dead end still has it. */
	seat_give_back();
}

/*
 * MOD+Fn: panel n opens; pressed again on the open one it only redraws
 * it (never a close: a program's fake could then take its place).  Under
 * the lock only F9 and F10, and the lock keeps its seat: the panel has
 * the keys without it.  real: a real keyboard pressed it, which the
 * panel keeps (panel_key).  A panel with nowhere to be drawn does not
 * open.
 */
void
panel_toggle(int n, bool real)
{
	bool	took;

	if (n == panel_open) {
		panel_real = panel_real || real;
		panel_draw();
		return;
	}
	/* A panel a real keyboard opened, a client neither closes nor swaps. */
	if (panel_open != PANEL_NONE && panel_real && !real) {
		warnx("panel %d: a client cannot swap a panel a keyboard "
		    "opened", panel_open);
		return;
	}
	if (session_locked() && n != 9 && n != 10) {
		warnx("panel %d: not under the lock", n);
		return;
	}
	if (n != 1 && n != 9 && n != 10) {
		warnx("panel %d: %s", n, n > 10 ? "reserved" : "not yet");
		return;
	}
	took = panel_open == PANEL_NONE && !session_locked();
	panel_open = n;
	panel_real = real;
	panel_draw();
	if (sheet == NULL) {
		warnx("panel %d: no output to draw it on", n);
		panel_open = PANEL_NONE;
		panel_watch(NULL);
		return;
	}
	warnx("panel %d: open", n);
	if (took)
		seat_take("under a panel");
}

/*
 * A key press while a panel is open.  Esc closes it, but a panel a real
 * keyboard opened only a real Esc.  On F10 Enter powers the machine off
 * only when a real keyboard both opened the panel and pressed Enter, and
 * its words were drawn: a program cannot open F10 and wait for the
 * user's next Enter, nor power off through a panel nobody could read.
 */
void
panel_key(xkb_keysym_t sym, bool real)
{
	if (sym == XKB_KEY_Escape) {
		if (panel_real && !real) {
			warnx("panel %d: a client's Esc cannot close a panel a "
			    "keyboard opened", panel_open);
			return;
		}
		panel_close();
		return;
	}
	if (panel_open != 10 ||
	    (sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter))
		return;
	if (!real || !panel_real) {
		warnx("panel 10: a client's keyboard cannot power off");
		return;
	}
	if (!panel_drawn) {
		warnx("panel 10: not drawn; no power off");
		return;
	}
	warnx("panel 10: powering off");
#ifdef SWM_DOM0
	action_poweroff();
#endif
}

/*
 * The lock came, or the layout changed: a panel the lock does not allow
 * closes, and the one open is drawn where its output now is.
 */
void
panel_refresh(void)
{
	if (panel_open == PANEL_NONE)
		return;
	if (session_locked() && panel_open != 9 && panel_open != 10) {
		panel_close();
		return;
	}
	panel_draw();
}

void
panel_setup(struct wlr_scene_tree *root)
{
	panel_tree = wlr_scene_tree_create(root);
	if (panel_tree == NULL)
		errx(1, "panel_setup: wlr_scene_tree_create failed");
}

/* Before the display goes; the tree goes with the scene. */
void
panel_cleanup(void)
{
	panel_open = PANEL_NONE;
	if (sheet != NULL)
		wlr_scene_node_destroy(&sheet->node);
	sheet = NULL;
	panel_watch(NULL);
	panel_tree = NULL;
}
