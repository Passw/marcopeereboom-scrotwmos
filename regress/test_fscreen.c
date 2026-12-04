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
 * test_fscreen -- every F screen's keys line, help page and popup
 * (bin/swm-wl/wl_fscreen.c), on F2's own keys and popup (wl_f2.c), on
 * F3's keys, prompt row and line count (wl_f3.c), on F10's (wl_f10.c)
 * and on F12's keys and rows (wl_f12.c): the common keys in their order
 * and only where they act, a screen's own by its state, typed input's
 * apart; Esc and h pinned while Left/Right scroll the keys between them;
 * the help page from the same table, every state's keys; the popup's box
 * centred, held to its rows and its width as drawn, its keys routed; a
 * line cut with its mark; the title bar's alerts and world; F7's keys
 * per state; and no parenthesis in any F screen's text.
 *
 * test_fscreen -r prints F1 to F12 as text, a screen per state,
 * for a person to read: each screen's rows from its wl_fN.c in the
 * frame wl_panel.c draws, 112 x 30; F7's device detail and popups from a
 * fake sysfs made here.  A '#' left of the frame marks the selected row,
 * drawn inverse; the popup's dimmed background and F6's graphs are not
 * shown.
 */

#include "bin/swm-wl/wl_f1.h"
#include "bin/swm-wl/wl_f10.h"
#include "bin/swm-wl/wl_f11.h"	/* panel_net_head, panel_net_row */
#include "bin/swm-wl/wl_f12.h"
#include "bin/swm-wl/wl_f2.h"
#include "bin/swm-wl/wl_f3.h"
#include "bin/swm-wl/wl_f4.h"
#include "bin/swm-wl/wl_f5.h"
#include "bin/swm-wl/wl_f6.h"
#include "bin/swm-wl/wl_f7.h"
#include "bin/swm-wl/wl_f8.h"
#include "bin/swm-wl/wl_f9.h"
#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/gpu_top.h"
#include "lib/libsession/mon_points.h"	/* POINTS_* */
#include "lib/libsession/session.h"	/* NET_TRUNK_NAME */
#include "regress/tally.h"

#include <sys/stat.h>

#include <arpa/inet.h>

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAW	256
#define COLS	112	/* PANEL_COLS */
#define ROWS	30
#define WIDTH	(COLS - 6)	/* the keys line's and the body's */
#define BODY	(ROWS - 6)	/* the body's rows, inside its border */
#define NITEMS(a)	(sizeof(a) / sizeof((a)[0]))
#define SWEEP_STEPS	32	/* offsets tried, past any screen's keys */

static char	scr[ROWS][COLS + 1];
static int	sel = -1;	/* the selected row, -1 none */
static int	parens;		/* screen text with ( or ) */
static bool	print;		/* -r: the screens printed */
static const char	*screen = "F2";	/* the one printed */
static const char	*title = " scrotwmos   MOD+F2 top";
static int		waiting;	/* the title bar's alerts */
static const char	*tabs = " F1   F2 top   F3   F4   F5   F6   F7   F8   "
			    "F9   F10   F11   F12 ";

/* The columns s takes on the glass: UTF-8's continuations none. */
static int
cols_of(const char *s)
{
	int	n = 0;

	for (; *s != '\0'; s++)
		n += ((unsigned char)*s & 0xc0) != 0x80;
	return (n);
}

/* The columns s takes as panel_put draws it: panel_text's. */
static int
drawn(const char *s)
{
	char	esc[4 * RAW];

	panel_text(esc, sizeof(esc), s, INT_MAX);
	return (cols_of(esc));
}

/* Whether a box line has no words: edges and spaces. */
static bool
blank(const char *s)
{
	return (s[strspn(s, "| ")] == '\0');
}

/* Words at (row, col) on the screen, cut at its edge. */
static void
put(int row, int col, const char *s)
{
	size_t	n = strlen(s);

	if (row < 0 || row >= ROWS || col >= COLS)
		return;
	if (strchr(s, '(') != NULL || strchr(s, ')') != NULL) {
		tally_detail("parenthesis: %s", s);
		parens++;
	}
	if (n > (size_t)(COLS - col))
		n = (size_t)(COLS - col);
	memcpy(&scr[row][col], s, n);
}

/*
 * wl_panel.c's frame for screen: the title bar, the tabs, the border round
 * the body.
 */
static void
frame(const char *world)
{
	char	right[RAW];
	int	r;

	for (r = 0; r < ROWS; r++) {
		memset(scr[r], ' ', COLS);
		scr[r][COLS] = '\0';
	}
	put(0, 0, title);
	panel_title_right(right, sizeof(right), waiting, world, "12:00:00 UTC");
	put(0, COLS - (int)strlen(right), right);
	put(2, 2, tabs);
	for (r = 3; r <= ROWS - 2; r++)
		scr[r][0] = scr[r][COLS - 1] = '|';
	memset(&scr[3][0], '-', COLS);
	memset(&scr[ROWS - 2][0], '-', COLS);
	scr[3][0] = scr[3][COLS - 1] = '+';
	scr[ROWS - 2][0] = scr[ROWS - 2][COLS - 1] = '+';
	sel = -1;
}

/* F1's frame: F2's, its title and its tab F1's. */
static void
frame1(void)
{
	frame("");
	screen = "F1";
	memset(scr[0], ' ', 30);
	put(0, 0, " scrotwmos   MOD+F1 help");
	memset(scr[2], ' ', COLS);
	put(2, 2, " F1 help   F2   F3   F4   F5   F6   F7   F8   F9   F10   "
	    "F11   F12 ");
}

/* Body line i, from row 5. */
static void
body(int i, const char *s)
{
	put(5 + i, 3, s);
}

static void
keysline(const char *s)
{
	put(ROWS - 1, 2, s);
}

static void
show(const char *what)
{
	int	r;

	if (!print)
		return;
	printf("\n=== %s: %s ===\n", screen, what);
	for (r = 0; r < ROWS; r++)
		printf("%c %s\n", r == sel ? '#' : ' ', scr[r]);
}

/* F2's list, wl_f2.c's rows: two sessions, an engine, dom0. */
static void
f2_list(int at)
{
	static const struct f2_cols	work = { "work", "vm", "1000", "up",
					    "12.5", "3.0", "2048", "42",
					    "0d 03:12" };
	static const struct f2_cols	web = { "web", "container", "1001",
					    "up", "0.4", "-", "311", "9",
					    "1d 00:05" };
	char				raw[RAW];

	f2_head(raw, sizeof(raw));
	body(0, raw);
	f2_row(raw, sizeof(raw), &work);
	body(1, raw);
	f2_row(raw, sizeof(raw), &web);
	body(2, raw);
	f2_gpu_row(raw, sizeof(raw), ' ', "engine", "gpu %", true);
	body(4, raw);
	f2_gpu_row(raw, sizeof(raw), PANEL_DRILL, "rcs0", "4.1", false);
	body(5, raw);
	f2_gpu_row(raw, sizeof(raw), ' ', "dom0", "1.2", false);
	body(6, raw);
	sel = 5 + at;
}

static const char *
keys(const struct panel_keys *k, int state, int width, int *first)
{
	static char	raw[RAW];

	(void)panel_keys_line(raw, sizeof(raw), k, state, width, first);
	return (raw);
}

static const int	list_state = PANEL_S_ROWS | F2_S_ENDS;

/* The help page of k in state, at width. */
static void
help_page(const struct panel_keys *k, int state, int width)
{
	char	raw[RAW];
	int	i, n;

	n = panel_help_line(raw, sizeof(raw), k, state, width, 0);
	for (i = 0; i < n; i++) {
		(void)panel_help_line(raw, sizeof(raw), k, state, width, i);
		body(i, raw);
	}
	panel_help_keys(raw, sizeof(raw), n > BODY - 1 ? PANEL_S_SCROLLS : 0,
	    WIDTH);
	keysline(raw);
}

/* F2 opened on a session: wl_f2.c's lines, vm or container. */
static void
f2_open(bool vm)
{
	static const char	*proc[3][5] = {
		{ "311", "12.5", "88.0 MiB", "firefox", "0d 03:10" },
		{ "305", "0.4", "12.0 MiB", "foot", "0d 03:12" },
		{ "301", "-", "4.0 MiB", "sh", "0d 03:12" },
	};
	/* The list's work and web: the same numbers. */
	struct f2d		 d = { vm ? "vm" : "container",
				    vm ? "1000" : "1001", vm ? "42" : "9",
				    vm ? "2048" : "311", "0", vm ? "4096" : "-",
				    true, vm, 3 };
	char			 raw[RAW];
	int			 i;

	for (i = 1; i < 6; i++) {
		f2d_line(raw, sizeof(raw), i, &d, vm ? "work" : "web");
		body(i - 1, raw);
	}
	for (i = 0; !vm && i < 3; i++) {
		f2d_proc(raw, sizeof(raw), proc[i][0], proc[i][1], proc[i][2],
		    proc[i][3], proc[i][4]);
		body(4 + i, raw);
	}
	sel = vm ? -1 : 9;
}

/* F2 opened on an engine: wl_f2.c's f2e_line on two samples. */
static void
f2_engine(void)
{
	static struct helper_gpu_top	 was, now;
	struct helper_gpu_proc		*p;
	char				 raw[RAW];
	int				 i;

	memset(&was, 0, sizeof(was));
	memset(&now, 0, sizeof(now));
	was.ns = 1000000000ULL;
	now.ns = 2000000000ULL;
	now.dt = 1000000000ULL;
	was.neng = now.neng = 1;
	(void)snprintf(was.eng[0].name, 8, "rcs0");
	now.eng[0] = was.eng[0];
	now.eng[0].busy = 41000000;
	p = &now.p[now.nc++];
	(void)snprintf(p->owner, sizeof(p->owner), "work");
	(void)snprintf(p->comm, sizeof(p->comm), "mpv");
	p->pid = 20;
	p->cls = 0x1;
	p->busy[0] = 41000000;
	for (i = 1; i < F2E_ROW0 + 1; i++) {
		f2e_line(raw, sizeof(raw), i, "rcs0", &was, &now, 0);
		body(i - 1, raw);
	}
}

static void
render(void)
{
	struct f2_end		 e;
	struct panel_box	 b;
	char			 raw[RAW], what[64];
	int			 i, r, c, first = 0, right;

	frame("");
	f2_list(1);
	keysline(keys(&f2_keys_list, list_state, WIDTH, &first));
	show("list, dom0 focused");

	frame("work");
	f2_list(1);
	keysline(keys(&f2_keys_list, list_state, WIDTH, &first));
	show("list, a world focused");

	frame("");
	help_page(&f2_keys_list, list_state, WIDTH);
	show("help page, h on list");

	frame("");
	f2_list(1);
	f2_end_confirm(&e, "work", 42, 2048);
	panel_popup_box(&b, &e.p, COLS - 4, BODY);
	panel_box_at(&b, BODY, COLS, &r, &c);
	for (i = 0; i < b.n; i++)
		put(4 + r + i, c, b.line[i]);
	panel_popup_keys(raw, sizeof(raw), &e.p, WIDTH);
	keysline(raw);
	show("popup, d on work");

	frame("");
	f2_open(false);
	keysline(keys(&f2_keys_session, PANEL_S_BACK | PANEL_S_ROWS, WIDTH,
	    &first));
	show("session web opened, container");

	frame("");
	f2_open(true);
	keysline(keys(&f2_keys_session, PANEL_S_BACK, WIDTH, &first));
	show("session work opened, vm");

	frame("");
	f2_engine();
	keysline(keys(&f2_keys_engine, PANEL_S_BACK, WIDTH, &first));
	show("engine rcs0 opened");

	frame("");
	help_page(&f2_keys_list, list_state, 40);
	show("help page, keys line cut at 40");

	for (first = 0, right = 1, i = 0; right > 0; i++, first++) {
		frame("");
		f2_list(1);
		right = panel_keys_line(raw, sizeof(raw), &f2_keys_list,
		    list_state | PANEL_S_SCROLLS, 50, &first);
		keysline(raw);
		(void)snprintf(what, sizeof(what), "list, keys line cut to 50, "
		    "Right %d time%s", i, i == 1 ? "" : "s");
		show(what);
	}
}

/*
 * F1 drawn by wl_f1.c as wl_panel.c draws it: the body's F1_BODY lines
 * from f1_line, the selected row, the keys line, and on the border a
 * page's count or the index's more.  A page's lines are from f1_lines.
 */
#define F1_BODY		(ROWS - 7)	/* wl_panel.c's panel_body */
#define F1_BOUND	85	/* the keys page's lines, more than a body */

static const char *const	*f1_lines;

static const char *
f1_line_k(int k)
{
	return (f1_lines[k]);
}

static void
f1_draw(const struct f1_view *v, const char *what)
{
	const struct panel_keys	*k;
	char			 raw[RAW], foot[RAW + 2];
	bool			 above, below;
	int			 idx, state, first = 0;

	frame1();
	for (idx = 1; idx <= v->rows; idx++) {
		f1_line(raw, sizeof(raw), idx, v);
		body(idx - 1, raw);
	}
	if ((idx = f1_sel_line(v)) > 0)
		sel = 4 + idx;
	k = f1_keys(v, &state);
	keysline(keys(k, state, WIDTH, &first));
	foot[0] = '\0';
	if (f1_foot(raw, sizeof(raw), v) == 0)
		(void)snprintf(foot, sizeof(foot), " %s ", raw);
	else if (!v->page) {
		f1_index_more(v, &above, &below);
		if (above || below)
			(void)snprintf(foot, sizeof(foot), " more %s%s%s ",
			    above ? "above" : "", above && below ? " and " : "",
			    below ? "below" : "");
	}
	if (foot[0] != '\0')
		put(ROWS - 2, COLS - 3 - (int)strlen(foot), foot);
	show(what);
}

/* v opened on section sec, its n lines lines. */
static void
f1_open(struct f1_view *v, int sec, const char *const *lines, int n)
{
	memset(v, 0, sizeof(*v));
	v->rows = F1_BODY;
	v->page = true;
	v->sel = sec;
	v->n = n;
	v->text = f1_line_k;
	f1_lines = lines;
}

static void
render_f1(void)
{
	/* wl_panel.c builds these from the live bindings and the system. */
	static const char *const	 bound[] = {
		"MOD+Shift+Return        term",
		"MOD+j                   Focus the next window.",
		"MOD+k                   Focus the previous window.",
		"MOD+Return              Make the window the main window.",
	};
	static const char *const	 tutor[] = {
		" 1  Open a terminal.                       MOD+Shift+Return",
		" 2  Open a second terminal.                MOD+Shift+Return",
		" 3  Move the focus to the first terminal.  MOD+j",
		" 4  Make it the main window.               MOD+Return",
		" 5  Change to the next layout.             MOD+space",
		" 6  Make the master area larger.           MOD+l",
		" 7  Send the window to workspace 3.        MOD+Shift+3",
		" 8  Follow the window to workspace 3.      MOD+3",
		" 9  Close the window.                      MOD+x",
		"10  Go back to workspace 1.                MOD+1",
	};
	static const char *const	 about[][2] = {
		{ "version", "0.0.1+g1ba5d10a3fa9" }, { "built", "2026-11-18" },
		{ "kernel", "6.12.9" }, { "bios", "1.21.0" },
		{ "microcode", "0x2c" },
	};
	static const char		*line[F1_BOUND];
	static char			 rows[NITEMS(about)][RAW];
	struct f1_view			 v;
	const struct panel_keys		*k;
	char				 raw[RAW];
	int				 i, n, state;

	memset(&v, 0, sizeof(v));
	v.rows = F1_BODY;
	f1_draw(&v, "index");

	frame1();
	k = f1_keys(&v, &state);
	help_page(k, state, WIDTH);
	show("help page, h on index");

	for (n = 0; n < F1_BOUND; n++)
		line[n] = bound[n % NITEMS(bound)];
	f1_open(&v, F1_KEYS_SEC, line, F1_BOUND);
	f1_draw(&v, "keys page, Enter on keys");
	f1_move(&v, f1_page_step(&v));
	f1_draw(&v, "keys page, PgDn");

	f1_open(&v, F1_TUTOR_SEC, tutor, (int)NITEMS(tutor));
	f1_draw(&v, "tutorial page");

	for (i = 0; i < F1_SECTIONS; i++) {
		if ((n = f1_text_n(i)) == 0)
			continue;
		for (state = 0; state < n && state < F1_BOUND; state++)
			line[state] = f1_text(i, state);
		f1_open(&v, i, line, n);
		(void)snprintf(raw, sizeof(raw), "%s page", f1_name(i));
		f1_draw(&v, raw);
	}

	for (i = 0; i < (int)NITEMS(about); i++) {
		f1_about_row(rows[i], RAW, about[i][0], about[i][1]);
		line[i] = rows[i];
	}
	f1_open(&v, F1_ABOUT, line, (int)NITEMS(about));
	f1_draw(&v, "about page");

	/* A body of 6 lines: the index scrolls to About. */
	memset(&v, 0, sizeof(v));
	v.rows = 6;
	f1_move(&v, F1_SECTIONS - 1);
	f1_draw(&v, "index, a body of 6 lines, About selected");
}

static void
test_f1(void)
{
	const struct panel_keys	*k;
	struct f1_view		 v;
	const char		*one[] = { "x" };
	char			 raw[RAW], line[RAW];
	bool			 above, below;
	int			 i, state, first = 0, drill = 1;

	memset(&v, 0, sizeof(v));
	v.rows = F1_BODY;
	k = f1_keys(&v, &state);
	tally_check(strcmp(keys(k, state, WIDTH, &first),
	    "Esc close    Up/Down select    Enter open    h help") == 0,
	    "F1 index: Esc close, Up/Down select, Enter open, h help");
	f1_open(&v, F1_KEYS_SEC, one, 1);
	k = f1_keys(&v, &state);
	(void)strlcpy(line, keys(k, state, WIDTH, &first), sizeof(line));
	v.n = F1_BOUND;
	k = f1_keys(&v, &state);
	tally_check(strcmp(line, "Esc back    h help") == 0 &&
	    strcmp(keys(k, state, WIDTH, &first), "Esc back    Up/Down "
	    "scroll    PgUp/PgDn scroll    h help") == 0,
	    "F1 page: Esc back; Up/Down and PgUp/PgDn only while it scrolls");
	for (i = 0; i < F1_SECTIONS; i++) {
		f1_index_row(raw, sizeof(raw), i);
		if (raw[0] != PANEL_DRILL || strstr(raw, f1_name(i)) == NULL)
			drill = 0;
	}
	f1_index_row(raw, sizeof(raw), F1_SECTIONS);
	tally_check(drill && raw[0] == '\0',
	    "F1 index: a row a section, each a drill-down, none past them");
	f1_head(raw, sizeof(raw), 3);
	tally_check(strcmp(raw, "WINDOW STATES") == 0 &&
	    f1_text(F1_KEYS_SEC, 0) == NULL && f1_text_n(F1_ABOUT) == 0 &&
	    f1_text(5, f1_text_n(5)) == NULL,
	    "F1 page: its name as header; built sections have no text");
	f1_lines = one;
	v.text = f1_line_k;
	f1_move(&v, f1_page_step(&v));
	tally_check(f1_foot(raw, sizeof(raw), &v) == 0 &&
	    strcmp(raw, "lines 21-41 of 85") == 0,
	    "F1 foot: PgDn, the lines shown and the total");

	memset(&v, 0, sizeof(v));
	v.rows = 6;
	(void)f1_keys(&v, &state);
	f1_move(&v, F1_SECTIONS - 1);
	f1_index_more(&v, &above, &below);
	tally_check(v.sel == F1_ABOUT && f1_sel_line(&v) == 6 && above &&
	    !below && (state & PANEL_S_SCROLLS) != 0,
	    "F1 index, a short body: it scrolls, About selected and shown");
}

/* The bottom border's status, right, as wl_panel.c's panel_foot puts it. */
static void
foot(const char *s)
{
	char	raw[RAW + 2];

	(void)snprintf(raw, sizeof(raw), " %s ", s);
	put(ROWS - 2, COLS - 3 - (int)strlen(raw), raw);
}

/*
 * F3's body: rows log lines, numbered to last, of total, then its count
 * on the border; with match, each line holds it, and the border names it
 * but while it is typed.
 */
static void
f3_body(int rows, uint32_t boot, uint32_t last, uint32_t total,
    const char *match, bool typing)
{
	char		raw[RAW], count[RAW];
	int		i;

	for (i = 0; i < rows; i++) {
		(void)snprintf(raw, sizeof(raw), "  Nov 18 10:%02u:%02u dom0 "
		    "swm-monitor: %s line %u", (last - rows + 1 + i) / 60 % 60,
		    (last - rows + 1 + i) % 60, match[0] != '\0' ? match :
		    "a", last - rows + 1 + i);
		body(i, raw);
	}
	f3_foot(count, sizeof(count), boot, last - rows + 1, rows, total,
	    typing ? "" : match);
	foot(count);
}

/* F3, as wl_panel.c draws it, in each state; the frame's words F3's. */
static void
render_f3(void)
{
	const char	*s = screen, *ti = title, *ta = tabs;
	char		 raw[RAW];
	int		 first = 0, body_rows = ROWS - 7;
	int		 view = F3_S_VIEW | F3_S_LOG | PANEL_S_SCROLLS |
			    F3_S_OLDER;

	screen = "F3";
	title = " scrotwmos   MOD+F3 log";
	tabs = " F1   F2   F3 log   F4   F5   F6   F7   F8   F9   F10   F11   "
	    "F12 ";
	frame("");
	f3_body(body_rows, 0, 812, 812, "", false);
	put(ROWS - 1, 2, keys(&f3_keys, view, WIDTH, &first));
	show("this boot, at the newest line");

	frame("");
	f3_body(body_rows, 2, 23, 40, "usb", false);
	put(ROWS - 1, 2, keys(&f3_keys, view | F3_S_PAST, WIDTH, &first));
	show("b twice, filter usb kept, scrolled to the oldest");

	frame("");
	f3_body(body_rows - 2, 0, 30, 30, "us", true);
	panel_prompt(raw, sizeof(raw), F3_PROMPT, "us");
	body(body_rows - 1, raw);
	put(ROWS - 1, 2, keys(&f3_keys, PANEL_S_PROMPT, WIDTH, &first));
	show("/ and us typed");

	frame("");
	body(0, F3_NO_REPLY);
	put(ROWS - 1, 2, keys(&f3_keys, F3_S_VIEW | F3_S_OLDER, WIDTH,
	    &first));
	show("no reply from monitor");

	frame("");
	help_page(&f3_keys, view | F3_S_PAST, WIDTH);
	show("help page, h");
	screen = s;
	title = ti;
	tabs = ta;
}

/* Whether k's help page in state has a line with s. */
static bool
help_has(const struct panel_keys *k, int state, const char *s)
{
	char	raw[RAW];
	int	i, n;

	n = panel_help_line(raw, sizeof(raw), k, state, WIDTH, 0);
	for (i = 0; i < n; i++) {
		(void)panel_help_line(raw, sizeof(raw), k, state, WIDTH, i);
		if (strstr(raw, s) != NULL)
			return (true);
	}
	return (false);
}

/* F3's keys by its state, its prompt and its count. */
static void
test_f3(void)
{
	char	raw[RAW];
	int	first = 0;

	tally_check(f3_state_of(true, true, 812, 23, 1) == PANEL_S_PROMPT,
	    "f3_state: typing, typed input alone");
	tally_check(f3_state_of(false, false, 0, 23, 0) ==
	    (F3_S_VIEW | F3_S_OLDER) &&
	    strcmp(keys(&f3_keys, f3_state_of(false, false, 0, 23, 0), WIDTH,
	    &first), "Esc close    h help") == 0,
	    "f3_state: no reply, no / and no b on the line");
	tally_check(f3_state_of(false, true, 812, 23, HELPER_LOG_BOOTS - 1) ==
	    (F3_S_VIEW | F3_S_LOG | PANEL_S_SCROLLS | F3_S_PAST) &&
	    f3_state_of(false, true, 23, 23, 0) == (F3_S_VIEW | F3_S_LOG |
	    F3_S_OLDER), "f3_state: the oldest boot no b; a page no scroll");
	tally_check(strcmp(keys(&f3_keys, F3_S_VIEW | F3_S_LOG |
	    PANEL_S_SCROLLS | F3_S_OLDER, WIDTH, &first), "Esc close    "
	    "Up/Down scroll    PgUp/PgDn scroll    / filter    b older boot    "
	    "h help") == 0,
	    "F3, this boot: scroll keys, / and b, no l");
	tally_check(strcmp(keys(&f3_keys, F3_S_VIEW | F3_S_LOG | F3_S_PAST,
	    WIDTH, &first), "Esc close    / filter    l this boot    h help") ==
	    0, "F3, the oldest boot, a page: no b, no scroll keys");
	tally_check(strcmp(keys(&f3_keys, F3_S_VIEW | F3_S_OLDER | F3_S_PAST,
	    WIDTH, &first), "Esc close    l this boot    h help") == 0,
	    "F3, no reply: no / and no b, l still back to this boot");
	tally_check(strcmp(keys(&f3_keys, PANEL_S_PROMPT, WIDTH, &first),
	    "Esc clear    Enter keep    Backspace erase") == 0,
	    "F3 typing: Esc, Enter and Backspace alone");
	tally_check(help_has(&f3_keys, F3_S_VIEW, "close screen") &&
	    help_has(&f3_keys, F3_S_VIEW, "typing filter: clear it") &&
	    help_has(&f3_keys, F3_S_VIEW, "typing filter: erase last letter"),
	    "F3 help: Esc close and typing's Esc clear, each its row");
	panel_prompt(raw, sizeof(raw), F3_PROMPT, "usb");
	tally_check(strcmp(raw, "  filter: usb_") == 0, "F3's prompt row");
	f3_foot(raw, sizeof(raw), 0, 790, 23, 812, "");
	tally_check(strcmp(raw, "lines 790-812 of 812") == 0,
	    "F3's count, this boot");
	f3_foot(raw, sizeof(raw), 1, 1, 0, 0, "xyz");
	tally_check(strcmp(raw, "1 boot older   filter \"xyz\"   no lines") ==
	    0, "F3's count, a boot before, no line with the word");
}

/* F7's fake sysfs: a stick in use and a keyboard blocked. */
static char	f7_root[200];

/* f7_root/rel holding val; NULL a directory, its parents made.  0, -1. */
static int
f7_fake(const char *rel, const char *val)
{
	char	path[PATH_MAX], *p;
	FILE	*f;

	if (snprintf(path, sizeof(path), "%s/%s", f7_root, rel) >=
	    (int)sizeof(path))
		return (-1);
	for (p = path + strlen(f7_root) + 1; (p = strchr(p, '/')) != NULL;
	    p++) {
		*p = '\0';
		if (mkdir(path, 0755) != 0 && errno != EEXIST)
			return (-1);
		*p = '/';
	}
	if (val == NULL)
		return (mkdir(path, 0755) != 0 && errno != EEXIST ? -1 : 0);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	(void)fputs(val, f);
	return (fclose(f));
}

static int
f7_sysfs(void)
{
	static const char *const	kv[] = {
		"2-1/authorized", "1\n", "2-1/idVendor", "0781\n",
		"2-1/idProduct", "5583\n", "2-1/bcdDevice", "0100\n",
		"2-1/manufacturer", "SanDisk\n", "2-1/product", "Ultra Fit\n",
		"2-1/speed", "5000\n", "2-1/version", " 3.20\n",
		"2-1/bDeviceClass", "00\n",
		"2-1/power/connected_duration", "3723000\n",
		"2-1/2-1:1.0/bInterfaceClass", "08\n",
		"1-3/authorized", "0\n", "1-3/idVendor", "03eb\n",
		"1-3/idProduct", "2401\n", "1-3/product", "HID Keyboard\n",
		"1-3/bDeviceClass", "03\n",
	};
	/* A device, a configuration of 224 mA, one mass storage interface. */
	static const unsigned char	desc[] = {
		18, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		9, 0x02, 0, 0, 0, 0, 0, 0x80, 112,
		9, 0x04, 0, 0, 0, 0x08, 0, 0, 0,
	};
	const char	*tmp = getenv("TMPDIR");
	char		 rel[PATH_MAX];
	FILE		*f;
	size_t		 i;
	int		 rv = 0;

	(void)snprintf(f7_root, sizeof(f7_root), "%s/test_fscreen.XXXXXX",
	    tmp != NULL && tmp[0] != '\0' ? tmp : "/var/tmp");
	if (mkdtemp(f7_root) == NULL)
		return (-1);
	for (i = 0; i + 1 < sizeof(kv) / sizeof(kv[0]); i += 2) {
		(void)snprintf(rel, sizeof(rel), "bus/usb/devices/%s", kv[i]);
		rv |= f7_fake(rel, kv[i + 1]);
	}
	rv |= f7_fake("bus/usb/devices/2-1/2-1:1.0/host0/block/sda", NULL);
	(void)snprintf(rel, sizeof(rel), "%s/bus/usb/devices/2-1/descriptors",
	    f7_root);
	if ((f = fopen(rel, "w")) == NULL ||
	    fwrite(desc, 1, sizeof(desc), f) != sizeof(desc))
		rv = -1;
	if (f != NULL && fclose(f) != 0)
		rv = -1;
	(void)snprintf(rel, sizeof(rel), "%s/bus/usb/devices/2-1/driver",
	    f7_root);
	rv |= symlink("../../../bus/usb/drivers/usb", rel);
	(void)snprintf(rel, sizeof(rel),
	    "%s/bus/usb/devices/2-1/2-1:1.0/driver", f7_root);
	rv |= symlink("../../../../bus/usb/drivers/usb-storage", rel);
	return (rv);
}

/* F7's list, wl_f7.c's rows, laid out as wl_panel.c's f7_layout. */
static void
f7_list(bool scan, int at)
{
	char	raw[RAW];
	int	l = 0, usb;

	(void)panel_status(raw, sizeof(raw), "blocked", "1-3");
	body(l++, raw);
	(void)panel_status(raw, sizeof(raw), "new devices",
	    "blocked until scan");
	body(l++, raw);
	if (scan) {
		(void)panel_status(raw, sizeof(raw), "scan", "27 s left");
		body(l++, raw);
	}
	l++;
	f7_in_head(raw, sizeof(raw));
	body(l++, raw);
	f7_in_row(raw, sizeof(raw), "in use", "keyboard", "1-1",
	    "Dell KB216 Wired Keyboard");
	body(l++, raw);
	f7_in_row(raw, sizeof(raw), "in use", "pointer", "1-2",
	    "Logitech USB Optical Mouse");
	body(l++, raw);
	f7_in_row(raw, sizeof(raw), "gone", "keyboard", "-", "ATMEL HID");
	body(l++, raw);
	l++;
	f7_usb_head(raw, sizeof(raw));
	body(l++, raw);
	usb = l;
	f7_usb_row(raw, sizeof(raw), "1-3", 0x03eb, 0x2401, "blocked",
	    "human interface");
	body(l++, raw);
	f7_usb_row(raw, sizeof(raw), "1-1", 0x413c, 0x2113, "accepted",
	    "human interface");
	body(l++, raw);
	f7_usb_row(raw, sizeof(raw), "2-1", 0x0781, 0x5583, "accepted",
	    "mass storage");
	body(l++, raw);
	l++;
	f7_out_head(raw, sizeof(raw));
	body(l++, raw);
	f7_out_row(raw, sizeof(raw), "eDP-1", "BOE 0x0BCA", 2256, 1504, 60,
	    1.5, true);
	body(l++, raw);
	sel = 5 + usb + at;
}

static const int	f7_idle = PANEL_S_ROWS | F7_S_CAN_SCAN | F7_S_ACCEPTED;
static const int	f7_scan = PANEL_S_ROWS | F7_S_SCAN | F7_S_BLOCKED;

/* p as wl_panel.c draws it, over F7's list. */
static void
f7_popup(const struct panel_popup *p)
{
	struct panel_box	b;
	char			raw[RAW];
	int			i, r, c;

	panel_popup_box(&b, p, COLS - 4, BODY);
	panel_box_at(&b, BODY, COLS, &r, &c);
	for (i = 0; i < b.n; i++)
		put(4 + r + i, c, b.line[i]);
	panel_popup_keys(raw, sizeof(raw), p, WIDTH);
	keysline(raw);
}

/* F7 as text: its frame's words F7's while it prints, then back. */
static void
render_f7(void)
{
	const char		*s = screen, *ti = title, *ta = tabs;
	struct f7_detail	 d;
	struct f7_ask		 a;
	char			 raw[RAW], rm[sizeof(f7_root) + 16];
	int			 i, n, first = 0;

	screen = "F7";
	title = " scrotwmos   MOD+F7 usb";
	tabs = " F1   F2   F3   F4   F5   F6   F7 usb   F8   F9   F10   F11   "
	    "F12 ";
	frame("");
	f7_list(false, 2);
	keysline(keys(&f7_keys_list, f7_idle, WIDTH, &first));
	show("list, 2-1 selected");
	tally_check(strcmp(keys(&f7_keys_list, f7_idle, WIDTH, &first),
	    "Esc close    Up/Down select    Enter open    r scan    "
	    "d remove    h help") == 0 &&
	    strcmp(keys(&f7_keys_list, f7_scan, WIDTH, &first),
	    "Esc close    Up/Down select    a accept    s stop scan    "
	    "Enter open    h help") == 0 &&
	    strcmp(keys(&f7_keys_list, PANEL_S_ROWS | F7_S_SCAN |
	    F7_S_ACCEPTED, WIDTH, &first), "Esc close    Up/Down select    "
	    "s stop scan    Enter open    d remove    h help") == 0 &&
	    strcmp(keys(&f7_keys_list, PANEL_S_ROWS | F7_S_BLOCKED, WIDTH,
	    &first), "Esc close    Up/Down select    Enter open    h help") ==
	    0 && strcmp(keys(&f7_keys_open, PANEL_S_BACK | PANEL_S_SCROLLS,
	    WIDTH, &first), "Esc back    Up/Down scroll    PgUp/PgDn scroll"
	    "    h help") == 0, "F7: its keys where they act");

	frame("");
	f7_list(true, 0);
	keysline(keys(&f7_keys_list, f7_scan, WIDTH, &first));
	show("list in a scan, blocked 1-3 selected");

	frame("");
	help_page(&f7_keys_list, f7_idle, WIDTH);
	show("help page, h on list");

	if (f7_sysfs() != 0) {
		tally_detail("fake sysfs: %s", strerror(errno));
		tally_check(false, "F7: detail and popups on a fake sysfs");
		return;
	}
	frame("");
	(void)f7_detail_open(&d, "2-1");
	f7_detail_fill(&d, f7_root, NULL, 0, false, F7_KEPT);
	for (i = 1; i <= d.n; i++) {
		f7_detail_line(&d, i, raw, sizeof(raw));
		body(i - 1, raw);
	}
	keysline(keys(&f7_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("2-1 opened");

	frame("");
	f7_list(false, 2);
	n = f7_ask_fill(&a, f7_root, "2-1", 0x07815583, NULL, 0, false);
	f7_popup(&a.p);
	show("popup, d on 2-1");

	frame("");
	f7_list(true, 0);
	n |= f7_ask_fill(&a, f7_root, "1-3", 0x03eb2401, NULL, 0, true);
	f7_popup(&a.p);
	show("popup, a on 1-3 in a scan");
	tally_check(n == 0, "F7: detail and popups on a fake sysfs");

	(void)snprintf(rm, sizeof(rm), "rm -rf -- '%s'", f7_root);
	if (system(rm) != 0)
		tally_detail("%s left", f7_root);
	screen = s;
	title = ti;
	tabs = ta;
}

/*
 * F9 as wl_panel.c lays it out, wl_f9.c's words: a box with a GPU whose
 * ROM waits, a NIC measured, a Wi-Fi card that waits for its measure, a
 * NIC in the net VM; two VT-d units, three records: the NIC's ROM's, no
 * image, and its own, both made at install.  Line k of its body at
 * body(k - 1): the approval on 1, the fixed lines from 3, the scrolled
 * lines a line under the gpus line: the units, the ME's note, the
 * records, the table, a line apart.
 */
static const struct {
	const char	*addr;
	unsigned int	 vendor, device, cls;
	int		 group;
	const char	*drv;
} f9fn[] = {
	{ "0000:00:00.0", 0x8086, 0x7d14, 0x060000, 1, "" },
	{ "0000:00:02.0", 0x8086, 0x7d55, 0x030000, 0, "i915" },
	{ "0000:00:14.0", 0x8086, 0x7e7d, 0x0c0330, 7, "xhci_hcd" },
	{ "0000:00:14.3", 0x8086, 0x7e40, 0x028000, 7, "" },
	{ "0000:01:00.0", 0x10de, 0x2684, 0x030000, 16, "vfio-pci" },
	{ "0000:58:00.0", 0x8086, 0x125c, 0x020000, 13, "pci-stub" },
	{ "0000:59:00.0", 0x8086, 0x15f3, 0x020000, 14, "vfio-pci" },
};
#define F9FN		(sizeof(f9fn) / sizeof(f9fn[0]))
#define F9_BODY		(ROWS - 7)	/* panel_body */
#define F9_DEV0		8	/* the scrolled lines: the groups said */
#define F9_ROWS		(F9_BODY - F9_DEV0 + 1)

static struct gpu_fn			f9g[F9FN];
static struct helper_gpu_status		f9gs;
static struct helper_gpu_roms		f9roms;
static struct helper_net_status		f9ns;
static struct f9_table			f9t;
static struct f9_view			f9v;
static struct f9_detail			f9d;

static struct helper_gpu *
f9_gs(const char *addr, uint8_t cls, uint8_t where, uint8_t net)
{
	struct helper_gpu	*h = &f9gs.g[f9gs.n++];
	size_t			 p;

	memset(h, 0, sizeof(*h));
	(void)snprintf(h->addr, sizeof(h->addr), "%s", addr);
	h->cls = cls;
	h->where = where;
	h->net = net;
	h->first = 0;
	for (p = 0; p < HELPER_GPU_PATHS; p++)
		h->row[p] = GPU_ROW_NONE;
	return (h);
}

static void
f9_box(void)
{
	struct helper_gpu	*h;
	struct helper_gpu_rom	*r;
	size_t			 i;

	memset(f9g, 0, sizeof(f9g));
	for (i = 0; i < F9FN; i++) {
		(void)snprintf(f9g[i].addr, sizeof(f9g[i].addr), "%s",
		    f9fn[i].addr);
		f9g[i].vendor = f9fn[i].vendor;
		f9g[i].device = f9fn[i].device;
		f9g[i].cls = f9fn[i].cls;
		f9g[i].cls_ok = 1;
		f9g[i].group = f9fn[i].group;
		(void)snprintf(f9g[i].drv, sizeof(f9g[i].drv), "%s",
		    f9fn[i].drv);
	}
	memset(&f9gs, 0, sizeof(f9gs));
	f9gs.box = GPU_BOX_READ;
	h = f9_gs("0000:00:02.0", GPU_CLASS_DISPLAY, GPU_DISPLAY, 0);
	h->paths = GPU_NCTX | GPU_GFXVM;
	h = f9_gs("0000:01:00.0", GPU_CLASS_DISPLAY, GPU_SECOND, 0);
	h->vendor = 0x10de;
	h->device = 0x2684;
	h->held = 1;
	h->paths = GPU_VFIO;
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	h->rom_src = GPU_ROM_SRC_CARD;
	h->rom_kib = 62;
	h->bar_kib = 1024;
	for (i = 0; i < gpu_nrows; i++)
		if (gpu_rows[i].vendor == PCI_VENDOR_NVIDIA &&
		    gpu_rows[i].where == GPU_SECOND &&
		    gpu_rows[i].state == GPU_ALLOWED &&
		    (gpu_rows[i].paths & GPU_VFIO) && h->row[2] == GPU_ROW_NONE)
			h->row[2] = (uint16_t)i;
	h = f9_gs("0000:00:14.3", GPU_CLASS_NETWORK, GPU_NET,
	    HELPER_NET_UPLINK_UNMEASURED);
	h->wifi = 1;
	h = f9_gs("0000:58:00.0", GPU_CLASS_NETWORK, GPU_NET,
	    HELPER_NET_UPLINK_NOT);
	h->held = 1;
	h = f9_gs("0000:59:00.0", GPU_CLASS_NETWORK, GPU_NET,
	    HELPER_NET_UPLINK_HELD);
	h->held = 1;
	h->hand = GPU_HAND_IN_USE;
	(void)snprintf(h->user, sizeof(h->user), "%s", NET_TRUNK_NAME);
	memset(&f9ns, 0, sizeof(f9ns));
	f9ns.uplink = HELPER_NET_UPLINK_HELD;
	(void)snprintf(f9ns.measure_addr, sizeof(f9ns.measure_addr),
	    "0000:58:00.0");
	f9ns.measure_step = HELPER_NICM_STEP_OK;
	f9ns.measure_ends = 3;
	memset(&f9roms, 0, sizeof(f9roms));
	f9roms.status = HELPER_ROMS_OK;
	r = &f9roms.r[f9roms.n++];
	(void)snprintf(r->addr, sizeof(r->addr), "0000:03:00.0");
	r->vendor = 0x1002;
	r->device = 0x73bf;
	r->kind = HELPER_ROM_KIND_ROM;
	r->src = GPU_ROM_SRC_CARD;
	r->when = 1793000000;
	r = &f9roms.r[f9roms.n++];
	(void)snprintf(r->addr, sizeof(r->addr), "0000:59:00.0");
	r->vendor = 0x8086;
	r->device = 0x15f3;
	r->kind = HELPER_ROM_KIND_ROM;
	r->src = GPU_ROM_SRC_NONE;
	r->how = GPU_ROM_HOW_INSTALL;
	r->when = 1793000000;
	r = &f9roms.r[f9roms.n++];
	(void)snprintf(r->addr, sizeof(r->addr), "0000:59:00.0");
	r->vendor = 0x8086;
	r->device = 0x15f3;
	r->kind = HELPER_ROM_KIND_NIC;
	r->how = GPU_ROM_HOW_INSTALL;
	r->when = 1793000000;
	f9_table_fill(&f9t, f9g, F9FN, &f9gs, &f9roms, &f9ns);
}

/* The ME's note, as wl_panel.c's f9_note: this box's Intel ME. */
static void
f9_note(char *note, size_t len)
{
	f9_me_note(note, len, true, "Intel ME", "15.0.56.2834");
}

/* The note's lines, wrapped as wl_panel.c wraps it. */
static int
f9_note_n(void)
{
	char	note[F9_ME_NOTE];

	f9_note(note, sizeof(note));
	return (f9_wrap_n(note, WIDTH - 2, 2));
}

/* F9's part: two VT-d units, the ME's note, the records, a line under each. */
static int
f9_part(void)
{
	return (2 + 2 + f9_note_n() + 1 + f9_rom_lines(&f9roms) + 1);
}

static void
f9_part_at(int i, char *raw, size_t len)
{
	static const char	*unit[] = { "dmar0", "dmar1" };
	char			 note[F9_ME_NOTE];

	raw[0] = '\0';
	if (i == 0)
		f9_unit_line(raw, len, NULL, false, 0, 0);
	else if (i <= 2)
		f9_unit_line(raw, len, unit[i - 1], false, 1ULL << 59,
		    1ULL << 1 | 1ULL << 3 | 1ULL << 6);
	else if (i > 3 && i - 4 < f9_note_n()) {
		f9_note(note, sizeof(note));
		f9_wrap(note, WIDTH - 2, 2, i - 4, raw, len);
	} else if (i > 4 + f9_note_n())
		f9_rom_line(&f9roms, &f9t, i - 5 - f9_note_n(), raw, len);
}

/* F9's table, the selection's row marked; its keys line under it. */
static void
f9_list(void)
{
	static const int	types[F9_GTYPES] = { 12, 1, 1, 0, 0 };
	char			raw[RAW];
	char			gp[128];
	int			i, j, rows = F9_ROWS, first = 0, s;

	f9_view_fix(&f9v, &f9t, rows, f9_part());
	f9_appr_line(raw, sizeof(raw), &f9t, &f9gs, "APPROVE", "");
	body(0, raw);
	f9_cpu_line(raw, sizeof(raw), "VT-x");
	body(2, raw);
	f9_iommu_line(raw, sizeof(raw), "VT-d", 2);
	body(3, raw);
	f9_groups_line(raw, sizeof(raw), 14, types);
	body(4, raw);
	f9_gpus_line(&f9gs, gp, sizeof(gp));
	(void)panel_status(raw, sizeof(raw), "gpus", gp);
	body(5, raw);
	for (i = 0; i < rows; i++) {
		if ((j = f9_view_line(&f9v, &f9t, rows, f9_part(), i, raw,
		    sizeof(raw))) >= 0)
			f9_part_at(j, raw, sizeof(raw));
		body(F9_DEV0 - 1 + i, raw);
	}
	s = f9_view_sel(&f9v, &f9t, rows, f9_part());
	sel = s >= 0 ? 4 + F9_DEV0 + s : -1;
	put(ROWS - 1, 2, keys(&f9_keys_list, f9_view_state(&f9v, &f9t, rows,
	    f9_part()), WIDTH, &first));
}

/* Device addr opened, its lines in the body; its keys line. */
static void
f9_open(const char *addr)
{
	char	raw[RAW];
	int	i, first = 0;

	for (i = 0; i < f9t.n && strcmp(f9t.d[i].addr, addr) != 0; i++)
		;
	(void)f9_detail_open(&f9d, &f9t, i);
	f9_detail_fill(&f9d, &f9t, &f9gs, &f9roms, NULL, NULL, NULL, NULL);
	for (i = 0; i < F9_BODY; i++) {
		f9_detail_line(&f9d, WIDTH, F9_BODY, i, raw, sizeof(raw));
		body(i, raw);
	}
	put(ROWS - 1, 2, keys(&f9_keys_open, f9_detail_state(&f9d, WIDTH,
	    F9_BODY), WIDTH, &first));
}

/* p over what is drawn, its keys on the keys line. */
static void
f9_popup(const struct panel_popup *p)
{
	struct panel_box	b;
	char			raw[RAW];
	int			i, r, c;

	panel_popup_box(&b, p, COLS - 4, BODY);
	panel_box_at(&b, ROWS - 6, COLS, &r, &c);
	for (i = 0; i < b.n; i++)
		put(4 + r + i, c, b.line[i]);
	panel_popup_keys(raw, sizeof(raw), p, WIDTH);
	memset(&scr[ROWS - 1][2], ' ', COLS - 2);
	put(ROWS - 1, 2, raw);
}

/* The selection moved to device addr's row. */
static void
f9_select(const char *addr)
{
	int	i;

	f9v.sel = f9t.nrec;
	for (i = 0; i < f9t.n && strcmp(f9t.d[i].addr, addr) != 0; i++)
		(void)f9_view_key(&f9v, &f9t, F9_ROWS, f9_part(),
		    F9_DOWN);
}

/* F9 as text: its frame's words F9's while it prints, then back. */
static void
render_f9(void)
{
	const char	*s = screen, *ti = title, *ta = tabs;
	struct f9_pop	 p;
	int		 first = 0;

	screen = "F9";
	title = " scrotwmos   MOD+F9 iommu";
	tabs = " F1   F2   F3   F4   F5   F6   F7   F8   F9 iommu   F10   F11   "
	    "F12 ";
	f9_box();
	memset(&f9v, 0, sizeof(f9v));

	frame("");
	f9_list();
	show("table, a record selected");
	tally_check(strcmp(keys(&f9_keys_list, f9_view_state(&f9v, &f9t,
	    F9_ROWS, f9_part()), WIDTH, &first), "Esc close    "
	    "Up/Down select    PgUp/PgDn scroll    "
	    "Enter open    d delete    h help") == 0,
	    "F9 on a record: Enter open, d delete, h help");

	frame("");
	f9_select("0000:00:14.3");
	f9_list();
	show("table, a Wi-Fi card that waits for its measure selected");
	first = 0;
	tally_check(strcmp(keys(&f9_keys_list, f9_view_state(&f9v, &f9t,
	    F9_ROWS, f9_part()), WIDTH, &first), "Esc close    "
	    "Up/Down select    PgUp/PgDn scroll    "
	    "Enter open    m measure    h help") == 0,
	    "F9 on a card that waits: m measure, no d");

	frame("");
	help_page(&f9_keys_list, PANEL_S_ROWS | PANEL_S_SCROLLS, WIDTH);
	show("help page, h on the table");

	frame("");
	f9_open("0000:00:14.3");
	show("drill-down, Wi-Fi card that waits for its measure");
	tally_check(strcmp(keys(&f9_keys_open, f9_detail_state(&f9d, WIDTH,
	    F9_BODY), WIDTH, &first), "Esc back    Enter measure    h help") ==
	    0, "F9 drill-down: Esc back, Enter its act");

	frame("");
	f9_open("0000:00:14.3");
	f9d.ask = true;
	f9d.ask_act = F9_ACT_MEASURE;
	f9_pop_ask(&p, &f9d, &f9t, &f9gs);
	f9_popup(&p.p);
	show("popup, Enter on the Wi-Fi card: measure");

	frame("");
	f9_open("0000:58:00.0");
	show("drill-down, network card measured");
	frame("");
	f9_open("0000:58:00.0");
	f9d.ask = true;
	f9d.ask_act = F9_ACT_NIC;
	f9_pop_ask(&p, &f9d, &f9t, &f9gs);
	f9_popup(&p.p);
	show("popup, Enter on the card measured: approve, 3 sessions");

	frame("");
	f9_open("0000:01:00.0");
	show("drill-down, GPU whose ROM waits");
	frame("");
	f9_open("0000:01:00.0");
	f9d.ask = true;
	f9d.ask_act = F9_ACT_ROM;
	(void)ans_pass_key(&f9d.pw, ANS_PASS_CHAR, "s", 1);
	(void)ans_pass_key(&f9d.pw, ANS_PASS_CHAR, "e", 1);
	(void)ans_pass_key(&f9d.pw, ANS_PASS_CHAR, "c", 1);
	f9_pop_ask(&p, &f9d, &f9t, &f9gs);
	f9_popup(&p.p);
	show("popup, Enter on the GPU: its ROM, the password typed");
	ans_pass_clear(&f9d.pw);

	frame("");
	memset(&f9v, 0, sizeof(f9v));
	f9_list();
	f9_pop_delete(&p, &f9roms.r[0]);
	f9_popup(&p.p);
	show("popup, d on the ROM record");
	frame("");
	f9v.sel = 2;
	f9_list();
	f9_pop_delete(&p, &f9roms.r[2]);
	f9_popup(&p.p);
	show("popup, d on the NIC record");
	screen = s;
	title = ti;
	tabs = ta;
}


/* F11's gate: every key a real keyboard's. */
static bool
f11_allow(struct f11 *g, uint32_t mode, void *arg)
{
	(void)g;
	(void)mode;
	(void)arg;
	return (true);
}

#define F11_NOW_T	((time_t)1793188800)	/* 2026-10-28 12:00 UTC */

/*
 * F11 drawn as wl_panel.c draws it: its lines from 1 in the body, the
 * selected one inverse, its keys line; that line into keys, for a check.
 */
static void
f11_frame(const struct f11 *f, const char *what, char *kl, size_t len)
{
	const struct panel_keys	*k;
	char			 raw[RAW];
	int			 i, st, first = 0;

	frame("");
	for (i = 1; i < F11_LINES && i <= BODY; i++) {
		f11_line(f, F11_NOW_T, i, raw, sizeof(raw));
		body(i - 1, raw);
	}
	if ((i = f11_sel_line(f)) > 0)
		sel = 5 + i - 1;
	k = f11_keys_now(f, &st);
	(void)snprintf(kl, len, "%s", keys(k, st, WIDTH, &first));
	keysline(kl);
	show(what);
}

/* Session marco: points on, 3 an hour apart, the newest mounted. */
static void
f11_world(struct f11 *f)
{
	uint32_t	i;

	memset(f, 0, sizeof(*f));
	(void)snprintf(f->session, sizeof(f->session), "marco");
	f11_reset(f);
	f->ok = true;
	f->st.home = 1;
	f->st.on = 1;
	f->st.room = POINTS_ROOM_OK;
	f->st.store_size = 200ULL << 30;
	f->st.store_free = 41ULL << 30;
	f->st.home_bytes = 18ULL << 30;
	f->st.last = POINTS_TAKEN + 1;
	f->st.npoints = 3;
	for (i = 0; i < 3; i++) {
		f->st.hours[i] = F11_NOW_T - 3600 - (int64_t)i * 3600;
		f->st.bytes[i] = (18ULL << 30) + ((uint64_t)i << 27);
	}
	f->st.mounted[0] = 1;
	f->ds_ok = true;
	f11_sampled(f);
}

/*
 * F11's points and a point's details: Enter on a point's row opens its
 * page, Esc back to the list on that row.
 */
static void
render_f11(void)
{
	static struct f11	 f;
	const struct panel_keys	*k;
	const char		*s = screen, *ti = title, *ta = tabs;
	char			 top[RAW], det[RAW], mnt[RAW], raw[RAW];
	int			 st, i, ok;

	(void)setenv("TZ", "UTC", 1);
	tzset();
	screen = "F11";
	title = " scrotwmos   MOD+F11 time travel";
	tabs = " F1   F2   F3   F4   F5   F6   F7   F8   F9   F10   "
	    "F11 time travel   F12 ";
	f11_world(&f);
	(void)f11_press(&f, XKB_KEY_Down, NULL, 0, f11_allow, NULL);
	f11_frame(&f, "points, second point selected", top, sizeof(top));
	ok = f11_press(&f, XKB_KEY_Return, NULL, 0, f11_allow, NULL) ==
	    F11_DRAW && f.level == F11_POINT;
	f11_frame(&f, "details, Enter on second point", det, sizeof(det));
	f11_line(&f, F11_NOW_T, 1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session marco > Wed 28 Oct 10:00") == 0;
	for (i = F11_FIELD; i <= F11_FIELD_END; i++) {
		f11_line(&f, F11_NOW_T, i, raw, sizeof(raw));
		ok = ok && strcmp(raw, i == F11_FIELD ? "  Taken           "
		    "Wed 28 Oct 10:00" : i == F11_FIELD + 1 ? "  Holds        "
		    "   home" : i == F11_FIELD + 2 ? "  Size            18.1 GiB" :
		    i == F11_FIELD + 3 ? "  Mounted         no" : "") == 0;
	}
	k = f11_keys_now(&f, &st);
	frame("");
	help_page(k, st, WIDTH);
	show("help page, h on details");
	ok = ok && f11_back(&f) && f.level == F11_TOP && f.sel == 1 &&
	    f11_press(&f, XKB_KEY_Up, NULL, 0, f11_allow, NULL) == F11_DRAW &&
	    f11_press(&f, XKB_KEY_Return, NULL, 0, f11_allow, NULL) ==
	    F11_DRAW && f.level == F11_POINT;
	f11_frame(&f, "details, Enter on mounted point", mnt, sizeof(mnt));
	f11_line(&f, F11_NOW_T, F11_FIELD + 3, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Mounted         /points/20261028T11Z") == 0;
	tally_check(ok && strstr(top, "Enter open") != NULL &&
	    strcmp(det, "Esc back    b browse    m mount    h help") == 0 &&
	    strcmp(mnt, "Esc back    b browse    u unmount    h help") == 0,
	    "F11: Enter on a point its details, Taken, Holds, Size, Mounted; "
	    "Esc back, its own keys, h help; Esc to the list on its row");
	screen = s;
	title = ti;
	tabs = ta;
}

/* F12 at its defaults: wl_f12.c's lines, msg a failed save's or "". */
static const struct keys_settings	f12_s = { 21, KEYS_SET_ADAPTIVE,
					    KEYS_SET_OFF, KEYS_SET_OFF,
					    KEYS_SET_OFF, 25, 600, 24, 0, 0 };

static void
f12_body(int at, const char *msg)
{
	char	raw[RAW];
	int	i;

	frame("");
	for (i = 1; i < F12_LINES; i++) {
		f12_line(raw, sizeof(raw), i, &f12_s, msg);
		body(i - 1, raw);
	}
	sel = 5 + f12_sel_line(at, msg[0] != '\0') - 1;
}

static void
render_f12(void)
{
	int	first = 0;

	screen = "F12";
	title = " scrotwmos   MOD+F12 settings";
	tabs = " F1   F2   F3   F4   F5   F6   F7   F8   F9   F10   F11   "
	    "F12 settings ";
	f12_body(0, "");
	keysline(keys(&f12_keys, PANEL_S_ROWS, WIDTH, &first));
	show("settings");

	f12_body(F12_DELAY, "busy, press again");
	keysline(keys(&f12_keys, PANEL_S_ROWS, WIDTH, &first));
	show("settings, a save failed, repeat delay selected");

	frame("");
	help_page(&f12_keys, PANEL_S_ROWS, WIDTH);
	show("help page, h on settings");
}

static void
test_f12(void)
{
	struct keys_settings	 s = f12_s;
	char			 raw[RAW];
	int			 first = 0, row, ok = 1;

	tally_check(strcmp(keys(&f12_keys, PANEL_S_ROWS, WIDTH, &first),
	    "Esc close    Up/Down select    + increase    - decrease    "
	    "h help") == 0, "F12: common keys, + and -, h last");
	for (row = 0; row < F12_ROWS; row++) {
		f12_line(raw, sizeof(raw), f12_sel_line(row, false), &s, "");
		if (strncmp(raw, "  ", 2) != 0 || raw[2] == ' ')
			ok = 0;
		f12_line(raw, sizeof(raw), f12_sel_line(row, true), &s, "x");
		if (strncmp(raw, "  ", 2) != 0 || raw[2] == ' ')
			ok = 0;
	}
	f12_line(raw, sizeof(raw), 1, &s, "busy, press again");
	tally_check(ok && strcmp(raw, "  save            failed: busy, press "
	    "again") == 0,
	    "F12: the selected line is a row's, a failed save first");
	f12_step(&s, F12_TAP, 1);
	f12_step(&s, F12_NATURAL, -1);
	f12_step(&s, F12_PROFILE, -1);
	f12_step(&s, F12_SPEED, 1);
	tally_check(s.tap == KEYS_SET_ON && s.natural == KEYS_SET_OFF &&
	    s.profile == KEYS_SET_FLAT && s.speed == KEYS_SET_SPEED_MAX,
	    "F12: + on, - off, - flat, + stops at its top");
	f12_step(&s, F12_CURSOR, 1);
	f12_step(&s, F12_DELAY, -1);
	f12_step(&s, F12_RATE, 1);
	tally_check(s.cursor == 32 && s.delay == 550 && s.rate == 30,
	    "F12: cursor, delay and rate a step each");

	s = f12_s;
	tally_check(f12_change(&s, F12_TAP, XKB_KEY_plus, KEY_REAL, true,
	    true) == F12_CHANGED && s.tap == KEYS_SET_ON &&
	    f12_change(&s, F12_TAP, XKB_KEY_minus, KEY_REAL, true, true) ==
	    F12_CHANGED && s.tap == KEYS_SET_OFF &&
	    f12_change(&s, F12_TAP, XKB_KEY_Left, KEY_REAL, true, true) ==
	    F12_NONE, "F12: + and - from a real key change the row, Left not");
	s = f12_s;
	tally_check(f12_change(&s, F12_DELAY, XKB_KEY_equal, KEY_REAL, true,
	    true) == F12_CHANGED && s.delay == f12_s.delay + 50 &&
	    f12_change(&s, F12_DELAY, XKB_KEY_KP_Add, KEY_REAL, true, true) ==
	    F12_CHANGED && s.delay == f12_s.delay + 100 &&
	    f12_change(&s, F12_DELAY, XKB_KEY_KP_Subtract, KEY_REAL, true,
	    true) == F12_CHANGED && s.delay == f12_s.delay + 50,
	    "F12: = and keypad + up, keypad - down, from a real key");
	tally_check(f12_change(&s, F12_DELAY, XKB_KEY_equal, KEY_PROGRAM, true,
	    true) == F12_REFUSED && f12_change(&s, F12_DELAY, XKB_KEY_KP_Add,
	    KEY_REAL, false, true) == F12_REFUSED &&
	    f12_change(&s, F12_DELAY, XKB_KEY_KP_Subtract, KEY_REAL, true,
	    false) == F12_REFUSED && s.delay == f12_s.delay + 50,
	    "F12: a program's =, keypad + or - on an F12 not real or not "
	    "drawn, refused");
	tally_check(help_has(&f12_keys, PANEL_S_ROWS, "also: = and keypad "
	    "+ / -") && strcmp(keys(&f12_keys, PANEL_S_ROWS, WIDTH,
	    &first), "Esc close    Up/Down select    + increase    - decrease"
	    "    h help") == 0, "F12: keys line + and -, help says = and "
	    "the keypad");
	tally_check(f12_change(&s, F12_TAP, XKB_KEY_plus, KEY_PROGRAM, true,
	    true) == F12_REFUSED && f12_change(&s, F12_TAP, XKB_KEY_minus,
	    KEY_PROGRAM, false, true) == F12_REFUSED &&
	    f12_change(&s, F12_TAP, XKB_KEY_plus, KEY_REAL, true, false) ==
	    F12_REFUSED && s.tap == KEYS_SET_OFF,
	    "F12: a program's + or -, or one on an F12 not drawn, refused");
}

/* An answer, as a screen's callback has it. */
static enum panel_answer	got;
static enum key_trust		got_trust;
static int			ngot;
static char			typed[8];

static void
answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	(void)arg;
	got = a;
	got_trust = trust;
	ngot++;
	typed[0] = '\0';
	if (utf8 != NULL && len < sizeof(typed)) {
		memcpy(typed, utf8, len);
		typed[len] = '\0';
	}
}

/* sym on p, a key of trust: the answers it gave, the last in got. */
static int
press_as(struct panel_popup *p, xkb_keysym_t sym, const char *utf8,
    enum key_trust trust)
{
	ngot = 0;
	panel_popup_key(p, sym, utf8, utf8 != NULL ? strlen(utf8) : 0, trust);
	return (ngot);
}

static int
press(struct panel_popup *p, xkb_keysym_t sym, const char *utf8)
{
	return (press_as(p, sym, utf8, KEY_REAL));
}

static void
test_keys(void)
{
	static const struct panel_key	 own[] = {
		{ "/", "filter", "filter lines", 0 },
		{ "Esc", "clear", "clear filter", PANEL_S_PROMPT },
		{ "Enter", "keep", "keep filter", PANEL_S_PROMPT },
	};
	static const struct panel_keys	 typing = { own, 3, NULL, 0,
					    PANEL_S_SCROLLS | PANEL_S_PROMPT };
	const char			*s;
	char				 raw[RAW];
	int				 first = 0, right, ok, at;

	tally_check(strcmp(keys(&f2_keys_list, list_state, WIDTH, &first),
	    "Esc close    Up/Down select    Enter open    d stop    "
	    "h help") == 0, "list: common keys first, then F2's, h last");
	tally_check(strcmp(keys(&f2_keys_list, list_state | PANEL_S_SCROLLS,
	    WIDTH, &first), "Esc close    Up/Down select    "
	    "PgUp/PgDn scroll    Enter open    d stop    h help") == 0,
	    "PgUp/PgDn only while the body scrolls");
	tally_check(strcmp(keys(&f2_keys_list, 0, WIDTH, &first),
	    "Esc close    h help") == 0 &&
	    strcmp(keys(&f2_keys_list, PANEL_S_ROWS, WIDTH, &first),
	    "Esc close    Up/Down select    Enter open    h help") == 0,
	    "no rows: no Up/Down, no Enter, no d; an engine's row: no d");
	tally_check(strcmp(keys(&f2_keys_engine, PANEL_S_BACK | PANEL_S_SCROLLS,
	    WIDTH, &first), "Esc back    Up/Down scroll    PgUp/PgDn scroll"
	    "    h help") == 0, "drill-down text page: Esc back, Up/Down "
	    "scroll");
	tally_check(strcmp(keys(&typing, PANEL_S_PROMPT, WIDTH, &first),
	    "Esc clear    Enter keep") == 0 &&
	    strcmp(keys(&typing, PANEL_S_SCROLLS, WIDTH, &first),
	    "Esc close    Up/Down scroll    PgUp/PgDn scroll    / filter    "
	    "h help") == 0,
	    "typed input: its own keys alone, and those nowhere else");

	first = 0;
	right = panel_keys_line(raw, sizeof(raw), &f2_keys_list,
	    list_state | PANEL_S_SCROLLS, 50, &first);
	tally_check(right > 0 && strncmp(raw, "Esc close    Up/Down", 20) ==
	    0 && cols_of(raw) <= 50 && (s = strstr(raw, ">    h help")) !=
	    NULL && s[11] == '\0', "too wide: Esc first, '>' before h last");
	for (ok = 1, at = 0; right > 0 && at < 16 && ok; at++) {
		first++;
		right = panel_keys_line(raw, sizeof(raw), &f2_keys_list,
		    list_state | PANEL_S_SCROLLS, 50, &first);
		s = strstr(raw, "h help");
		ok = strncmp(raw, "Esc close    <    ", 18) == 0 &&
		    cols_of(raw) <= 50 && s != NULL && s[6] == '\0';
	}
	tally_check(ok && right == 0 && strstr(raw, ">") == NULL,
	    "every offset: Esc and h stay, '<' after Esc, the end reached");
	(void)panel_keys_line(raw, sizeof(raw), &f2_keys_list, list_state,
	    WIDTH, &first);
	tally_check(first == 0 && strchr(raw, '<') == NULL,
	    "wider again: from the first");
}

static void
test_help(void)
{
	static const char *const	 notes[] = {
		"Speed: -1.0 slow, 1.0 fast"
	};
	static const struct panel_keys	 noted = { NULL, 0, notes, 1, 0 };
	static struct f11		 f11z;
	const struct panel_keys		*k11;
	char				 raw[RAW], up[RAW], h[RAW];
	int				 n;

	n = panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state,
	    WIDTH, 0);
	tally_check(n == 7 && strcmp(raw, "  Key          Action") == 0,
	    "help: a header, every key of every state, no Left/Right uncut");
	(void)panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state,
	    WIDTH, 1);
	(void)panel_help_line(up, sizeof(up), &f2_keys_engine, PANEL_S_BACK,
	    WIDTH, 1);
	(void)panel_help_line(h, sizeof(h), &f2_keys_engine, PANEL_S_BACK,
	    WIDTH, 2);
	tally_check(strcmp(raw, "  Esc          close screen") == 0 &&
	    strcmp(up, "  Esc          back one level") == 0 &&
	    strcmp(h, "  Up/Down      scroll one line") == 0,
	    "help: a common key's help for the states it acts in");
	n = panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state, 40,
	    0);
	(void)panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state, 40,
	    n - 2);
	tally_check(n == 8 && strncmp(raw, "  Left/Right ", 13) == 0,
	    "help: Left/Right when the keys line is cut");
	(void)panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state,
	    WIDTH, 5);
	tally_check(strncmp(raw, "  d ", 4) == 0 &&
	    strstr(raw, "stop selected session") != NULL,
	    "help: d, from F2's own table");
	(void)panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state,
	    WIDTH, 6);
	tally_check(strncmp(raw, "  h ", 4) == 0, "help: h last");
	n = panel_help_line(raw, sizeof(raw), &noted, 0, WIDTH, 0);
	(void)panel_help_line(raw, sizeof(raw), &noted, 0, WIDTH, n - 1);
	tally_check(strcmp(raw, "  Speed: -1.0 slow, 1.0 fast") == 0,
	    "help: a note under the keys");
	panel_help_keys(raw, sizeof(raw), 0, WIDTH);
	panel_help_keys(up, sizeof(up), PANEL_S_SCROLLS, WIDTH);
	tally_check(strcmp(raw, "Esc back") == 0 && strcmp(up, "Esc back    "
	    "Up/Down scroll    PgUp/PgDn scroll") == 0,
	    "help page's keys: its scroll keys while it scrolls");

	/* F11's table has deeper levels: Esc as it acts where h was. */
	k11 = f11_keys_now(&f11z, &n);
	(void)panel_help_line(raw, sizeof(raw), k11, 0, WIDTH, 1);
	(void)panel_help_line(up, sizeof(up), k11, PANEL_S_BACK | PANEL_S_ROWS,
	    WIDTH, 1);
	tally_check((k11->states & PANEL_S_BACK) && strcmp(raw,
	    "  Esc          close screen") == 0 &&
	    strcmp(up, "  Esc          back one level") == 0,
	    "help: Esc close screen at the top, back one level below, on a "
	    "table with both");
}

static void
test_popup(void)
{
	static const char	*odd[] = { "caf\xc3\xa9", "a\\b" };
	struct f2_end		 e;
	struct panel_popup	 p;
	struct panel_box	 b;
	char			 keys[PANEL_BOX_COLS + 1];
	int			 i, j, r, c, same = 1, caution = 0, ask, key;
	int			 body, field;

	f2_end_confirm(&e, "work", 42, 2048);
	tally_check(strcmp(e.p.body[0], "Stops: 42 tasks") == 0 &&
	    strcmp(e.p.body[1], "Frees: 2048 MiB") == 0 &&
	    e.p.body[2] == NULL && e.p.caution == NULL,
	    "F2 d: Stops and Frees alone, no Kept, no CAUTION");
	f2_end_confirm(&e, "work", 1, 0);
	tally_check(strcmp(e.p.body[0], "Stops: 1 task") == 0 &&
	    e.p.body[1] == NULL, "F2 d: one task; 0 MiB, no Frees line");
	f2_end_confirm(&e, "work", -1, -1);
	tally_check(e.p.body[0] == NULL, "F2 d: counts not known, no lines");

	/* The box's own rules on F2's words, a CAUTION added. */
	f2_end_confirm(&e, "work", 42, 2048);
	e.p.caution = "unmount its disk first";
	panel_popup_box(&b, &e.p, COLS - 4, BODY);
	for (i = 0; i < b.n; i++) {
		if ((int)strlen(b.line[i]) != b.w)
			same = 0;
		if (strstr(b.line[i], "CAUTION: unmount its disk") != NULL)
			caution = i;
	}
	tally_check(same && b.line[0][0] == '+' && b.line[b.n - 1][0] == '+' &&
	    strstr(b.line[2], "Stop session \"work\"?") != NULL,
	    "popup: a box, the question first");
	tally_check(caution > 0 && strstr(b.line[b.n - 3],
	    "y stop    Esc cancel") != NULL && caution < b.n - 3,
	    "popup: CAUTION before the keys, in the keys line's words");
	panel_box_at(&b, BODY, COLS, &r, &c);
	tally_check(r == (BODY - b.n) / 2 && c == (COLS - b.w) / 2,
	    "popup: centred across and down the body");
	panel_popup_box(&b, &e.p, 30, BODY);
	for (same = 1, i = 0; i < b.n; i++)
		if ((int)strlen(b.line[i]) > 30)
			same = 0;
	tally_check(same && b.w <= 30, "popup: wrapped to its width");
	panel_popup_box(&b, &e.p, COLS - 4, 5);
	for (ask = key = caution = body = 0, i = 0; i < b.n; i++) {
		ask |= strstr(b.line[i], "Stop session") != NULL;
		key |= strstr(b.line[i], "y stop") != NULL;
		caution |= strstr(b.line[i], "CAUTION") != NULL;
		body |= strstr(b.line[i], "Stops:") != NULL;
	}
	tally_check(b.n == 5 && ask && key && caution && !body,
	    "popup: short of rows, its body goes, never ask, CAUTION, keys");
	for (same = 1, j = 0; j < 2; j++) {
		f2_end_confirm(&e, odd[j], 1, 1);
		panel_popup_box(&b, &e.p, 30, BODY);
		for (i = 0; i < b.n; i++)
			if (drawn(b.line[i]) != b.w)
				same = 0;
	}
	tally_check(same, "popup: a UTF-8 or a \\ name drawn as wide as "
	    "its box");

	/* No body: one blank line between question and keys, not two. */
	memset(&p, 0, sizeof(p));
	p.ask = "Lock screen?";
	p.key = "y";
	p.label = "lock";
	panel_popup_box(&b, &p, COLS - 4, BODY);
	for (same = 1, i = 2; i < b.n - 1; i++)
		if (blank(b.line[i]) && blank(b.line[i - 1]))
			same = 0;
	tally_check(same && b.n == 7 && strstr(b.line[2], "Lock screen?") !=
	    NULL && strstr(b.line[4], "y lock") != NULL,
	    "popup with no body: one blank line between its groups");

	/* A field: CAUTION read before it, the field after, then keys. */
	p.body[0] = "Approves ROM for this machine.";
	p.caution = "A bad ROM runs in the GPU.";
	p.field = "Password: ***";
	p.key = "Enter";
	p.label = "approve";
	for (j = 0; j < 3; j++) {
		panel_popup_box(&b, &p, COLS - 4, j == 0 ? BODY : j == 1 ? 6 :
		    5);
		for (ask = key = caution = body = field = -1, i = 0; i < b.n;
		    i++) {
			if (strstr(b.line[i], "Lock screen?") != NULL)
				ask = i;
			if (strstr(b.line[i], "Approves ROM") != NULL)
				body = i;
			if (strstr(b.line[i], "CAUTION: A bad ROM") != NULL)
				caution = i;
			if (strstr(b.line[i], "Password: ***") != NULL)
				field = i;
			if (strstr(b.line[i], "Enter approve") != NULL)
				key = i;
		}
		if (j == 0)
			tally_check(ask >= 0 && ask < body && body < caution &&
			    caution < field && field < key,
			    "popup with a field: question, body, CAUTION, "
			    "field, keys");
		else if (j == 1)
			tally_check(b.n <= 6 && body < 0 && ask >= 0 &&
			    ask < caution && caution < field && field < key,
			    "popup with a field short of rows: its body goes, "
			    "never question, CAUTION, field or keys");
		else
			tally_check(b.n <= 5 && body < 0 && caution < 0 &&
			    ask >= 0 && ask < field && field < key,
			    "popup with a field shorter still: CAUTION goes "
			    "before the field, never the field");
	}

	f2_end_confirm(&e, "work", 42, 2048);
	p = e.p;
	p.answer = answer;
	tally_check(press(&p, XKB_KEY_y, "y") == 1 && got == PANEL_YES &&
	    press(&p, XKB_KEY_n, "n") == 1 && got == PANEL_CANCEL &&
	    press(&p, XKB_KEY_Return, "\r") == 1 && got == PANEL_CANCEL,
	    "y popup: y yes, any other key cancels");
	tally_check(press_as(&p, XKB_KEY_y, "y", KEY_PROGRAM) == 1 &&
	    got_trust == KEY_PROGRAM, "popup: a key's trust reaches answer");
	p.key = "Enter";
	p.field = "Password: ***";
	tally_check(press(&p, XKB_KEY_Return, "\r") == 1 && got == PANEL_YES &&
	    press(&p, XKB_KEY_Escape, NULL) == 1 && got == PANEL_CANCEL &&
	    press(&p, XKB_KEY_BackSpace, "\b") == 1 && got == PANEL_ERASE &&
	    press(&p, XKB_KEY_a, "a") == 1 && got == PANEL_TYPED &&
	    strcmp(typed, "a") == 0 && press(&p, XKB_KEY_F1, NULL) == 0,
	    "Enter popup with a field: Enter, Esc, Backspace, typed");
	p.key = "y";
	panel_popup_keys(keys, sizeof(keys), &p, WIDTH);
	tally_check(strcmp(keys, "Enter stop    Esc cancel") == 0 &&
	    press(&p, XKB_KEY_y, "y") == 1 && got == PANEL_TYPED &&
	    press(&p, XKB_KEY_Return, "\r") == 1 && got == PANEL_YES,
	    "a field's popup is Enter's whatever its key");

	p.key = NULL;
	p.field = NULL;
	p.pick[0].key = "o";
	p.pick[0].label = "old points";
	p.pick[1].key = "a";
	p.pick[1].label = "all points";
	p.pick[2].key = NULL;
	panel_popup_keys(keys, sizeof(keys), &p, WIDTH);
	tally_check(strcmp(keys, "o old points    a all points    "
	    "Esc cancel") == 0 && press(&p, XKB_KEY_a, "a") == 1 &&
	    got == PANEL_PICK && strcmp(typed, "a") == 0 &&
	    press(&p, XKB_KEY_o, "o") == 1 && got == PANEL_PICK &&
	    strcmp(typed, "o") == 0 && press(&p, XKB_KEY_y, "y") == 1 &&
	    got == PANEL_CANCEL,
	    "picks popup: o and a answer, any other key cancels");
	p.field = "Name: o";
	tally_check(press(&p, XKB_KEY_o, "o") == 1 && got == PANEL_TYPED,
	    "picks ignored while a field takes the letters");
}

/* The full path: a keys line cut, then panel_text as panel_put has it. */
static bool
text_drawn(void)
{
	char	raw[RAW], out[4 * RAW];
	int	first = 0;
	bool	ok;

	(void)panel_keys_line(raw, sizeof(raw), &f2_keys_list,
	    list_state | PANEL_S_SCROLLS, 40, &first);
	panel_text(out, sizeof(out), raw, WIDTH);
	ok = strstr(out, PANEL_CUT) != NULL && strstr(out, "\\xe2") ==
	    NULL && strcmp(out, raw) == 0;
	if (!ok)
		tally_detail("keys line drawn: \"%s\"", out);
	panel_text(out, sizeof(out), "caf\xc3\xa9 \\ \x1b[2J", WIDTH);
	ok = ok && strcmp(out, "caf\\xc3\\xa9 \\x5c \\x1b[2J") == 0;
	if (!ok)
		tally_detail("untrusted drawn: \"%s\"", out);
	panel_text(out, sizeof(out), "Up/Down sel" PANEL_CUT "    >", 12);
	ok = ok && strcmp(out, "Up/Down sel" PANEL_CUT) == 0 &&
	    cols_of(out) == 12;
	panel_text(out, sizeof(out), "ab\xc3\xa9" "cdef", 6);
	ok = ok && strcmp(out, "ab" PANEL_CUT) == 0;
	if (!ok)
		tally_detail("cut drawn: \"%s\"", out);
	return (ok);
}

static void
test_cut(void)
{
	char	s[16] = "abcdef";

	panel_cut(s, sizeof(s), 4);
	tally_check(strcmp(s, "abc" PANEL_CUT) == 0, "a cut line ends in "
	    "its mark");
	(void)snprintf(s, sizeof(s), "ab\\x41cdef");
	panel_cut(s, sizeof(s), 5);
	tally_check(strcmp(s, "ab" PANEL_CUT) == 0, "a cut never inside "
	    "an escape");
	tally_check(text_drawn(), "drawn: a cut mark as itself, the rest "
	    "escaped, a cut by columns");
	tally_check(panel_step(3, 5, 4) == 4 && panel_step(1, -5, 4) == 0 &&
	    panel_step(2, 1, -1) == 0, "a step held to 0..most");
}

static void
test_title(void)
{
	char	raw[RAW];

	panel_title_right(raw, sizeof(raw), 0, "", "12:00:00 UTC");
	tally_check(strcmp(raw, "12:00:00 UTC ") == 0,
	    "title: no alert, dom0's own: the clock alone");
	panel_title_right(raw, sizeof(raw), 2, "work", "12:00:00 UTC");
	tally_check(strcmp(raw, "2 alerts waiting   world work   12:00:00 "
	    "UTC ") == 0, "title: the alerts waiting, the world open");
}

/* Esc and h at every width, wider and narrower; the back-loop. */
static void
test_narrow(void)
{
	char	raw[RAW], *s;
	int	w, first, right, ok = 1, esc = 1, back, step, empty = 1;

	for (w = 6; w <= 60; w++)
		for (first = 0, step = 0; step < 8; step++, first++) {
			right = panel_keys_line(raw, sizeof(raw), &f2_keys_list,
			    list_state | PANEL_S_SCROLLS, w, &first);
			s = strstr(raw, "h help");
			if (cols_of(raw) > w || s == NULL || s[6] != '\0') {
				tally_detail("width %d: \"%s\"", w, raw);
				ok = 0;
			}
			/* From 42 the longest key's name fits between. */
			if (w >= 42 && (strstr(raw, "<    >") != NULL ||
			    strstr(raw, "close    >") != NULL)) {
				tally_detail("width %d: empty: \"%s\"", w,
				    raw);
				empty = 0;
			}
			if (w >= 13 && strncmp(raw, "Esc", 3) != 0)
				esc = 0;
			if (right == 0)
				break;
		}
	tally_check(ok, "keys line: within its width, h help last, at "
	    "every width 6..60 and every offset");
	tally_check(esc, "keys line: Esc first from 13 columns, its label "
	    "the first to go");
	tally_check(empty, "keys line: never \"<    >\" while a key's name "
	    "fits between, its label cut instead");
	first = 0;
	(void)panel_keys_line(raw, sizeof(raw), &f2_keys_list,
	    list_state | PANEL_S_SCROLLS, 40, &first);
	tally_check(strcmp(raw, "Esc close    Up/Down sel" PANEL_CUT "    >    "
	    "h help") == 0, "keys line at 40: the next key, its label cut");
	first = 3;
	(void)panel_keys_line(raw, sizeof(raw), &f2_keys_list,
	    list_state | PANEL_S_SCROLLS, 50, &first);
	back = first;
	(void)panel_keys_line(raw, sizeof(raw), &f2_keys_list,
	    list_state | PANEL_S_SCROLLS, 70, &first);
	tally_check(back == 2 && first == 1 &&
	    strstr(raw, "h help") != NULL && strchr(raw, '>') == NULL,
	    "wider now: back as far as the rest still fits");
}

/* b's words, its edges, padding and spaces out: its text, wrapped or not. */
static void
box_words(const struct panel_box *b, char *out, size_t len)
{
	const char	*p;
	size_t		 at = 0;
	int		 i;

	for (i = 0; i < b->n; i++)
		for (p = b->line[i]; *p != '\0' && at < len - 1; p++)
			if (strchr(" |+-", *p) == NULL)
				out[at++] = *p;
	out[at] = '\0';
}

/*
 * The popup at every small size: inside its rows and columns, its keys
 * always, whole when there is room, and only then its question.
 */
static void
test_small(void)
{
	static const char	 keys[] = "ystopEsccancel";
	struct f2_end		 e;
	struct panel_box	 b;
	char			 w[PANEL_BOX_LINES * (PANEL_BOX_COLS + 1)];
	size_t			 n;
	int			 cols, rows, i, ok = 1, wide = 1, ask, whole;

	f2_end_confirm(&e, "work", 42, 2048);
	for (cols = 8; cols <= 16; cols++)
		for (rows = 1; rows <= 24; rows++) {
			panel_popup_box(&b, &e.p, cols, rows);
			for (i = 0; i < b.n; i++)
				if (drawn(b.line[i]) > cols) {
					tally_detail("%d x %d: \"%s\"", cols,
					    rows, b.line[i]);
					wide = 0;
				}
			box_words(&b, w, sizeof(w));
			n = strlen(w);
			whole = n >= sizeof(keys) - 1 &&
			    strcmp(w + n - (sizeof(keys) - 1), keys) == 0;
			ask = strstr(w, "Stopsession\"work\"?") != NULL;
			/* Keys cut short: nothing but their start. */
			if (b.n < 1 || b.n > rows || (!whole && (n == 0 ||
			    strncmp(keys, w, n) != 0)) || (ask && !whole) ||
			    (cols == 16 && rows >= 9 && !ask)) {
				tally_detail("%d x %d: %d lines \"%s\"", cols,
				    rows, b.n, w);
				ok = 0;
			}
		}
	tally_check(ok, "popup 8..16 wide, 1..24 high: within its rows, "
	    "its keys always, the question only after them");
	tally_check(wide, "popup 8..16 wide: no line wider than its columns");
	panel_popup_box(&b, &e.p, COLS - 4, 2);
	tally_check(b.n == 2 &&
	    strcmp(b.line[1], "y stop    Esc cancel") == 0 &&
	    strstr(b.line[0], "Stop session") != NULL,
	    "popup 2 rows high: its question and its keys, no edges");
}

/* Every screen's keys, its tables a screen may show: SWEEP_TABLES. */
#define SWEEP_TABLES	20
static const struct panel_keys *
sweep_keys(int i)
{
	static struct f1_view	 v1;
	static struct f11	 v11;
	int			 state;

	switch (i) {
	case 0:
		v1.page = false;
		return (f1_keys(&v1, &state));
	case 1:
		v1.page = true;
		return (f1_keys(&v1, &state));
	case 2:
		return (&f2_keys_list);
	case 3:
		return (&f2_keys_session);
	case 4:
		return (&f2_keys_engine);
	case 5:
		return (&f3_keys);
	case 6:
		return (&f4_keys_list);
	case 7:
		return (&f4_keys_open);
	case 8:
		return (&f5_keys);
	case 9:
		return (&f6_keys_list);
	case 10:
		return (&f6_keys_open);
	case 11:
		return (&f7_keys_list);
	case 12:
		return (&f7_keys_open);
	case 13:
		return (&f8_keys_list);
	case 14:
		return (&f8_keys_open);
	case 15:
		return (&f9_keys_list);
	case 16:
		return (&f9_keys_open);
	case 17:
		return (&f10_keys);
	case 18:
		return (f11_keys_now(&v11, &state));
	case 19:
		return (&f12_keys);
	default:
		return (NULL);
	}
}

/*
 * k's keys line in state at every width 1..60 and every offset: within
 * its width, h last from 6 columns, Esc first from 13; typed input's
 * within it.
 * Its fails.
 */
static int
sweep_one(const struct panel_keys *k, int state)
{
	char	raw[RAW];
	size_t	n;
	int	w, first, step, right, bad = 0;
	bool	prompt = (state & PANEL_S_PROMPT) != 0;

	for (w = 1; w <= 60; w++)
		for (first = 0, step = 0; step <= SWEEP_STEPS; step++,
		    first++) {
			right = panel_keys_line(raw, sizeof(raw), k, state, w,
			    &first);
			n = strlen(raw);
			if (cols_of(raw) > w || (!prompt && w >= 6 && (n < 6 ||
			    strcmp(raw + n - 6, "h help") != 0)) || (!prompt &&
			    w >= 13 && strncmp(raw, "Esc ", 4) != 0)) {
				if (bad++ < 4)
					tally_detail("state %#x width %d: "
					    "\"%s\"", state, w, raw);
			}
			if (right == 0)
				break;
		}
	return (bad);
}

/*
 * Every screen's keys tables, F1 to F12, in every state they can be in:
 * each set of the common states with none of its own, all, or each key's.
 */
static void
test_sweep(void)
{
	const struct panel_keys	*k;
	struct f2_end		 e;
	struct panel_popup	 p;
	char			 raw[RAW];
	size_t			 n;
	int			 i, j, c, w, own, common, bad = 0, tables = 0;
	struct panel_popup	 none;

	for (i = 0; (k = sweep_keys(i)) != NULL; i++, tables++) {
		common = k->states & (PANEL_S_OWN(0) - 1);
		for (c = common; ; c = (c - 1) & common) {
			bad += sweep_one(k, c);
			bad += sweep_one(k, c | (k->states & ~common));
			for (j = 0; j < k->n; j++) {
				own = k->key[j].when & ~(PANEL_S_OWN(0) - 1);
				if (own != 0)
					bad += sweep_one(k, c | own);
			}
			if (c == 0)
				break;
		}
	}
	tally_check(bad == 0 && tables == SWEEP_TABLES, "every screen's keys "
	    "line, every state, width 1..60, every offset: within its width, h "
	    "last, Esc first from 13 columns");

	/*
	 * The help page's keys and a popup's: the same fit, their ends
	 * kept, no "<" or ">" (no Left/Right there), at every width from 1.
	 * Popups: y's, y's with a pick, one with no key (any key cancels).
	 */
	f2_end_confirm(&e, "work", 42, 2048);
	p = e.p;
	p.pick[0].key = "o";
	p.pick[0].label = "old points";
	memset(&none, 0, sizeof(none));
	none.ask = "Gone.";
	for (bad = 0, w = 1; w <= 60; w++) {
		panel_help_keys(raw, sizeof(raw), PANEL_S_SCROLLS, w);
		if (cols_of(raw) > w || strpbrk(raw, "<>") != NULL ||
		    (w >= 8 && strncmp(raw, "Esc back", 8) != 0)) {
			tally_detail("help keys %d: \"%s\"", w, raw);
			bad++;
		}
		for (j = 0; j < 3; j++) {
			panel_popup_keys(raw, sizeof(raw), j == 0 ? &e.p :
			    j == 1 ? &p : &none, w);
			n = strlen(raw);
			if (cols_of(raw) > w || strpbrk(raw, "<>") != NULL ||
			    (w >= 10 && (n < 10 ||
			    strcmp(raw + n - 10, "Esc cancel") != 0)) ||
			    (w >= 3 && w < 10 && strcmp(raw + n - 3, "Esc") !=
			    0) || (j < 2 && w >= 16 &&
			    strncmp(raw, "y ", 2) != 0)) {
				tally_detail("popup keys %d: \"%s\"", w, raw);
				bad++;
			}
		}
	}
	tally_check(bad == 0, "help page's and popup's keys, width 1..60: "
	    "within it, no < or >, Esc back first, the answer first, Esc "
	    "cancel last, its name alone under 10 columns");
}

/* F4's alerts, as guru_list gives them: waiting, the lost line, done. */
static struct guru_alert	f4a[3];
static const bool		f4w[3] = { true, true, false };

static void
f4_alerts(void)
{
	memset(f4a, 0, sizeof(f4a));
	f4a[0].code = ALERT_END_OOM;
	f4a[0].object = 3;
	f4a[0].count = 3;
	(void)snprintf(f4a[0].name, sizeof(f4a[0].name), "work");
	f4a[1].code = ALERT_LOST;
	f4a[1].object = ALERT_END_OOM;
	f4a[1].count = 12;
	f4a[2].code = ALERT_END_CRASH;
	f4a[2].object = 2;
	f4a[2].count = 1;
	(void)snprintf(f4a[2].name, sizeof(f4a[2].name), "dev");
}

/* The dom0's alerts alone, each once, all continued: no count, no session. */
static struct guru_alert	f4s[3];
static const bool		f4sw[3] = { false, false, false };

static void
f4_system(void)
{
	memset(f4s, 0, sizeof(f4s));
	f4s[0].code = ALERT_GPU_SETUP_FAILED;
	f4s[0].object = 1;
	f4s[0].count = 1;
	f4s[1] = f4s[0];
	f4s[1].object = 2;
	f4s[2].code = ALERT_NET_FAILED;
	f4s[2].count = 1;
}

/* f4_get's alerts: f4_use's. */
static const struct guru_alert	*f4l;
static const bool		*f4lw;
static int			 f4ln;

static int
f4_get(int i, struct guru_alert *a, bool *w)
{
	if (i < 0 || i >= f4ln)
		return (0);
	*a = f4l[i];
	*w = f4lw[i];
	return (1);
}

/* l's n alerts the list's, waiting as w; their columns into *c. */
static void
f4_use(const struct guru_alert *l, const bool *w, int n, struct f4_cols *c)
{
	f4l = l;
	f4lw = w;
	f4ln = n;
	f4_cols(c, f4_get);
}

/* F4's list of l, wl_f4.c's rows, the selected one's what to do under. */
static void
f4_list(const struct guru_alert *l, const bool *w, int n, int at)
{
	struct f4_cols	c;
	char		raw[RAW];
	int		i;

	f4_use(l, w, n, &c);
	f4_head(raw, sizeof(raw), &c);
	body(0, raw);
	for (i = 0; i < n; i++) {
		f4_row(raw, sizeof(raw), &l[i], w[i], &c);
		body(1 + i, raw);
	}
	f4_todo(raw, sizeof(raw), &l[at], false, &c);
	body(n + 2, raw);
	sel = 6 + at;
}

/* Each of l's rows: what happened under its header, in 1 to WIDTH. */
static bool
f4_aligned(const struct guru_alert *l, const bool *w, int n)
{
	struct f4_cols	 c;
	char		 head[RAW], raw[RAW];
	const char	*h, *s;
	int		 i;

	f4_use(l, w, n, &c);
	f4_head(head, sizeof(head), &c);
	h = strstr(head, "what happened");
	if (h == NULL)
		return (false);
	for (i = 0; i < n; i++) {
		f4_row(raw, sizeof(raw), &l[i], w[i], &c);
		/* What happened, or a GPU's address before it. */
		s = strstr(raw, alert_words(l[i].code)->what);
		if (s == NULL || strlen(raw) > WIDTH ||
		    (s - raw != h - head && (!alert_obj_is_gpu(l[i].code) ||
		    strncmp(raw + (h - head), "gpu ", 4) != 0)))
			return (false);
	}
	return (true);
}

static const char *
f4_text_has(const struct f4_text *t, const char *s)
{
	int	i;

	for (i = 0; i < t->n; i++)
		if (strstr(t->line[i], s) != NULL)
			return (t->line[i]);
	return (NULL);
}

static void
test_f4(void)
{
	struct guru_alert	 a;
	struct f4_text		 t;
	struct f4_cols		 c;
	char			 head[RAW], raw[RAW], row2[RAW];
	const char		*w;
	int			 first = 0;

	f4_alerts();
	tally_check(strcmp(keys(&f4_keys_list, PANEL_S_ROWS, WIDTH, &first),
	    "Esc close    Up/Down select    Enter open    h help") == 0 &&
	    strcmp(keys(&f4_keys_list, 0, WIDTH, &first),
	    "Esc close    h help") == 0, "F4 list: Enter open with rows; "
	    "none: Esc and h alone, no waiting count");
	tally_check(strcmp(keys(&f4_keys_open, PANEL_S_BACK | PANEL_S_SCROLLS,
	    WIDTH, &first), "Esc back    Up/Down scroll    PgUp/PgDn scroll"
	    "    h help") == 0 && strcmp(keys(&f4_keys_open, PANEL_S_BACK,
	    WIDTH, &first), "Esc back    h help") == 0,
	    "F4 opened: Esc back; scroll keys only when it scrolls");

	f4_use(f4a, f4w, 3, &c);
	f4_head(head, sizeof(head), &c);
	f4_row(raw, sizeof(raw), &f4a[0], true, &c);
	w = strstr(raw, "session out of memory");
	tally_check(raw[0] == PANEL_DRILL && strstr(raw, "waiting") != NULL &&
	    strstr(raw, " 3  work") != NULL && w != NULL &&
	    strstr(head, "status     count  session  what happened") != NULL &&
	    f4_aligned(f4a, f4w, 3) && strchr(raw, '#') == NULL,
	    "F4 row: > first, status, count, session as wide as its widest, "
	    "what happened under its header, no id");
	f4_row(raw, sizeof(raw), &f4a[2], false, &c);
	tally_check(strstr(raw, "continued      1  dev") != NULL,
	    "F4 row: continued; once is 1 when another came more");
	f4_row(raw, sizeof(raw), &f4a[1], true, &c);
	tally_check(strstr(raw, " 12  system ") != NULL,
	    "F4 row: no session's alert is the system's");

	f4_system();
	f4_use(f4s, f4sw, 3, &c);
	f4_head(head, sizeof(head), &c);
	tally_check(!c.count && c.name == 0 &&
	    strcmp(head, "  status      what happened") == 0 &&
	    f4_aligned(f4s, f4sw, 3), "F4 list, system alerts each once: "
	    "no count, no session column");
	f4_row(raw, sizeof(raw), &f4s[0], false, &c);
	f4_row(row2, sizeof(row2), &f4s[1], false, &c);
	tally_check(strstr(raw, "   gpu 0000:00:00.1  VM GPU") != NULL &&
	    strstr(row2, "   gpu 0000:00:00.2  VM GPU") != NULL,
	    "F4 row: two GPUs' alerts of one code, each its GPU");
	{
		const struct alert_words	*tb;
		struct guru_alert		 g;
		struct f4_cols			 wide = { true, 16 };	/* F4_NAME */
		size_t				 tn, k;
		int				 fit = 1;

		/* The widest columns: a GPU's address within 80 all the same. */
		tb = alert_table(&tn);
		memset(&g, 0, sizeof(g));
		g.object = 0x00ffffffU;
		g.count = 99999;
		for (k = 0; k < tn; k++) {
			if (!alert_obj_is_gpu(tb[k].code))
				continue;
			g.code = tb[k].code;
			f4_row(row2, sizeof(row2), &g, true, &wide);
			if ((w = strstr(row2, "gpu 00ff:ff:1f.7")) == NULL ||
			    w - row2 + 16 > 80)
				fit = 0;
		}
		tally_check(fit, "F4 row: a GPU's address within 80 columns, "
		    "count and session columns at their widest");
	}
	f4_todo(raw, sizeof(raw), &f4s[0], false, &c);
	w = strstr(raw, alert_words(f4s[0].code)->todo);
	tally_check(strncmp(raw, "  what to do  ", 14) == 0 && w != NULL &&
	    w - raw == strstr(head, "what happened") - head,
	    "F4 what to do: its words under what happened");
	f4s[2].count = 4;
	f4_use(f4s, f4sw, 3, &c);
	f4_head(head, sizeof(head), &c);
	tally_check(c.count && c.name == 0 &&
	    strcmp(head, "  status     count  what happened") == 0 &&
	    f4_aligned(f4s, f4sw, 3), "F4 list, system alerts, one 4 times: "
	    "count, no session column");
	f4s[2].count = 1;
	f4s[2].code = ALERT_END_CRASH;
	(void)snprintf(f4s[2].name, sizeof(f4s[2].name), "dev");
	f4_use(f4s, f4sw, 3, &c);
	f4_head(head, sizeof(head), &c);
	f4_row(raw, sizeof(raw), &f4s[0], false, &c);
	tally_check(!c.count && c.name == 7 &&
	    strcmp(head, "  status      session  what happened") == 0 &&
	    strstr(raw, "continued   system   gpu 0000:00:00.1  VM GPU") != NULL &&
	    f4_aligned(f4s, f4sw, 3), "F4 list, a session's among system "
	    "alerts: session column, system on the rest, no count");

	a = f4a[0];
	(void)snprintf(a.name, sizeof(a.name), "a-very-long-session-name");
	f4_use(&a, f4w, 1, &c);
	f4_head(head, sizeof(head), &c);
	f4_row(raw, sizeof(raw), &a, true, &c);
	w = strstr(raw, "session out of memory");
	tally_check(c.name == 16 && strstr(raw, PANEL_CUT) != NULL &&
	    w != NULL && w - raw == strstr(head, "what happened") - head +
	    (int)strlen(PANEL_CUT) - 1, "F4 row: a long session cut at 16 "
	    "with its mark, what happened still under its header");

	f4_detail(&t, &f4a[2], false, false);
	tally_check(t.n <= F4_DLINES && strstr(t.line[0], "ALERT  #") != NULL &&
	    f4_text_has(&t, "log             F3 log") != NULL &&
	    f4_text_has(&t, alert_words(ALERT_END_CRASH)->todo) != NULL &&
	    f4_text_has(&t, "status          continued") != NULL &&
	    f4_text_has(&t, "count ") == NULL &&
	    f4_text_has(&t, "session         dev") != NULL &&
	    strstr(t.line[t.n - 1], "0: Recoverable Alert, amber") != NULL,
	    "F4 opened: what to do, session, status, log F3, code apart; "
	    "no count for once");
	f4_detail(&t, &f4a[2], false, true);
	tally_check(f4_text_has(&t, ALERT_BYOL_LOG) != NULL &&
	    f4_text_has(&t, alert_byol_todo(ALERT_END_CRASH)) != NULL &&
	    f4_text_has(&t, alert_words(ALERT_END_CRASH)->todo) == NULL,
	    "F4 on a byol: byol's what to do and its log file");
	f4_todo(raw, sizeof(raw), &f4a[2], true, &c);
	tally_check(strstr(raw, alert_byol_todo(ALERT_END_CRASH)) != NULL,
	    "F4 list on a byol: byol's what to do");
	f4_detail(&t, &f4a[1], true, false);
	tally_check(f4_text_has(&t, "session ") == NULL,
	    "F4 opened, the lost line: no session line");
	a = f4a[0];
	a.code |= ALERT_DEAD;
	f4_detail(&t, &a, true, false);
	tally_check(strstr(t.line[t.n - 1], "8: Software Failure, red") !=
	    NULL, "F4 opened, a dead end: the band's words");
}

/* F4's list for f4_place: a guru set waiting, then those continued. */
static struct guru_set		fset;
static struct guru_alert	fdone[4];
static int			fdone_n;

static int
flist(int i, struct guru_alert *a, bool *w)
{
	if (i < fset.n) {
		*a = fset.a[i];
		*w = true;
		return (1);
	}
	i -= fset.n;
	if (i < fdone_n) {
		*a = fdone[i];
		*w = false;
		return (1);
	}
	return (0);
}

/* The alert waiting first continued: newest first in fdone, as wl_guru's. */
static void
fcontinue(void)
{
	memmove(&fdone[1], &fdone[0], sizeof(fdone[0]) * 3);
	(void)guru_set_head(&fset, &fdone[0]);
	(void)guru_set_dismiss(&fset);
	if (fdone_n < 4)
		fdone_n++;
}

static void
test_f4_place(void)
{
	struct guru_alert	pick, g;
	bool			w;

	memset(&fset, 0, sizeof(fset));
	fdone_n = 0;
	(void)guru_set_raise(&fset, ALERT_END_CRASH, 2, "dev", 1, &g);
	fcontinue();
	(void)guru_set_raise(&fset, ALERT_END_CRASH, 2, "dev", 1, &g);
	fcontinue();
	(void)guru_set_raise(&fset, ALERT_END_OOM, 3, "work", 1, &g);
	/* waiting work, then dev twice: the older dev selected */
	(void)flist(2, &pick, &w);
	(void)guru_set_raise(&fset, ALERT_END_KILLED, 3, "work", 1, &g);
	tally_check(f4_place(&pick, true, 2, flist) == 3 &&
	    pick.serial == fdone[1].serial, "F4: a new alert moves the rows; "
	    "the selection stays on its alert, not its twin");
	fdone_n = 1;
	tally_check(f4_place(&pick, true, 3, flist) == 2 &&
	    f4_place(&pick, false, 0, flist) == 0,
	    "F4: its alert gone, the selection holds its place in the rows");
	tally_check(help_has(&f4_keys_list, PANEL_S_ROWS | PANEL_S_SCROLLS,
	    "PgUp/PgDn    move selection one page") &&
	    help_has(&f4_keys_open, PANEL_S_BACK | PANEL_S_SCROLLS,
	    "PgUp/PgDn    scroll one page"), "F4 help: PgUp/PgDn moves the "
	    "selection on the list, scrolls an alert opened");
}

/* F4 as text: its frame's words F4's while it prints, then back. */
static void
f4_render(void)
{
	const char	*s = screen, *ti = title, *ta = tabs;
	struct f4_text	 t;
	char		 raw[RAW];
	int		 i, first = 0;

	screen = "F4";
	title = " scrotwmos   MOD+F4 alerts";
	waiting = 2;
	tabs = " F1   F2   F3   F4 alerts   F5   F6   F7   F8   F9   F10   "
	    "F11   F12 ";
	f4_alerts();

	frame("");
	f4_list(f4a, f4w, 3, 0);
	keysline(keys(&f4_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("list, sessions' and system's");

	waiting = 0;
	f4_system();
	frame("");
	f4_list(f4s, f4sw, 3, 0);
	keysline(keys(&f4_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("list, system's alone, each once");

	f4s[1].code = ALERT_END_CRASH;
	(void)snprintf(f4s[1].name, sizeof(f4s[1].name), "dev");
	frame("");
	f4_list(f4s, f4sw, 3, 1);
	keysline(keys(&f4_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("list, a session's among system's, each once");

	waiting = 0;
	frame("");
	f4_none(raw, sizeof(raw));
	body(0, raw);
	keysline(keys(&f4_keys_list, 0, WIDTH, &first));
	show("none this boot");

	waiting = 2;
	frame("");
	f4_detail(&t, &f4a[0], true, false);
	for (i = 0; i < t.n; i++)
		body(i, t.line[i]);
	keysline(keys(&f4_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("Enter on work's alert");

	frame("");
	f4_detail(&t, &f4a[2], false, true);
	for (i = 0; i < t.n; i++)
		body(i, t.line[i]);
	keysline(keys(&f4_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("Enter on dev's alert, on a byol");

	frame("");
	help_page(&f4_keys_list, PANEL_S_ROWS, WIDTH);
	show("help page, h on list");

	frame("");
	help_page(&f4_keys_open, PANEL_S_BACK, WIDTH);
	show("help page, h on an alert opened");
	screen = s;
	title = ti;
	tabs = ta;
	waiting = 0;
}

/*
 * F5's world: wired carries the Internet, Wi-Fi joined and standing by,
 * three sessions on the switch; a scan of three, one of them saved, and
 * one saved out of range, then the Other row; two rows of the top.
 */
static struct net_relay		f5r;
static struct helper_net_status	f5s;
static struct f5_net		f5n[5];

static void
f5_world(struct f5_view *v)
{
	static const char *const	name[] = { "Neighbour5G",
					    "Zero Bark Thirty", "cafe",
					    "Office" };
	static const int		sec[] = {
		BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE, BUS_WIFI_SEC_PSK,
		BUS_WIFI_SEC_OPEN, BUS_WIFI_SEC_PSK
	};
	static const int		dbm[] = { -55, -65, -78, 0 };
	size_t				i;

	memset(&f5r, 0, sizeof(f5r));
	memset(&f5s, 0, sizeof(f5s));
	memset(f5n, 0, sizeof(f5n));
	f5r.uplink.state = BUS_NET_UPLINK_LEASE;
	f5r.uplink.kind = BUS_NET_UPLINK_WIRED;
	f5r.uplink.addr = htonl(0xc0a8014d);	/* 192.168.1.77 */
	f5r.uplink.mask = htonl(0xffffff00);
	f5r.uplink.router = htonl(0xc0a80101);
	f5r.uplink.serve = htonl(0x0a000201);
	f5r.wifi_link.state = BUS_WIFI_LINK_UP;
	f5r.wifi_scan.n = 3;
	for (i = 0; i < 4; i++) {
		f5n[i].net.ssid_len = (uint8_t)strlen(name[i]);
		memcpy(f5n[i].net.ssid, name[i], f5n[i].net.ssid_len);
		f5n[i].net.sec = (uint8_t)sec[i];
		f5n[i].net.signal = (int8_t)dbm[i];
		f5n[i].seen = i < 3;
		f5n[i].known = i == 1 || i == 3;
	}
	f5n[4].other = true;
	f5r.wifi_link.net = f5n[1].net;
	f5s.uplink = HELPER_NET_UPLINK_HELD;
	f5s.trunk = HELPER_NET_TRUNK_READY;
	f5s.wifi = HELPER_NET_UPLINK_HELD;
	f5s.on_switch = 3;
	v->r = &f5r;
	v->s = &f5s;
	v->ok = true;
	v->wifi_off = false;
	v->mode = BUS_NET_MODE_WIRED;
	v->devvm = -1;
	v->run = "host";
}

/* F5's state, as wl_panel.c's f5_state asks it: row pick selected. */
static int
f5_state_of(const struct f5_view *v, size_t pick)
{
	return (f5_keys_state(true, f5n[pick].other || (f5n[pick].seen &&
	    (f5n[pick].net.sec & (BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE))),
	    f5n[pick].known,
	    v->r->wifi_link.state != 0, v->wifi_off, false, v->devvm));
}

/* wl_panel.c's frame, F5 open. */
static void
f5_frame(void)
{
	frame("");
	put(0, 0, " scrotwmos   MOD+F5 network");
	put(2, 2, " F1   F2   F3   F4   F5 network   F6   F7   F8   F9   "
	    "F10   F11   F12      ");
}

/*
 * F5's body as wl_panel.c lays it out: the head, a line apart the
 * networks, a line apart the result when there is one, a line apart the
 * top; row pick selected.
 */
static void
f5_body(const struct f5_view *v, size_t nnet, size_t pick,
    const char *result)
{
	static const struct net_rate	up = { 12, 3, 40, 22, 0, 1 };
	static const struct net_rate	ws = { 2, 1, 6, 4, 0, 2 };
	enum f5_head			kind[F5_HEADS];
	struct f5_layout		l;
	char				raw[RAW];
	int				i, n;

	f5_frame();
	n = f5_heads(v, kind);
	for (i = 0; i < n; i++) {
		f5_head_line(raw, sizeof(raw), v, kind[i]);
		body(i, raw);
	}
	/* body(k - 1, ...): wl_panel.c's line k. */
	f5_layout(&l, n, v->r->wifi_link.state != 0 || nnet > 0, nnet,
	    result != NULL);
	if (l.list > 0) {
		f5_net_head(raw, sizeof(raw), v, nnet);
		body(l.list - 1, raw);
		for (i = 0; i < (int)nnet; i++) {
			f5_net_row(raw, sizeof(raw), v, &f5n[i]);
			body(l.list + i, raw);
		}
		if (nnet > 0)
			sel = 5 + l.list + (int)pick;
	}
	if (l.result > 0) {
		f5_result(raw, sizeof(raw), result);
		body(l.result - 1, raw);
	}
	panel_net_head(raw, sizeof(raw));
	body(l.top - 1, raw);
	panel_net_row(raw, sizeof(raw), "0000:03:00.0", "uplink", &up);
	body(l.top, raw);
	panel_net_row(raw, sizeof(raw), "work", "session", &ws);
	body(l.top + 1, raw);
}

/* The popup p over the screen, its keys on the keys line. */
static void
f5_popup(const struct panel_popup *p)
{
	struct panel_box	b;
	char			raw[RAW];
	int			i, r, c;

	panel_popup_box(&b, p, COLS - 4, BODY);
	panel_box_at(&b, ROWS - 6, COLS, &r, &c);
	for (i = 0; i < b.n; i++)
		put(4 + r + i, c, b.line[i]);
	panel_popup_keys(raw, sizeof(raw), p, WIDTH);
	memset(&scr[ROWS - 1][0], ' ', COLS);
	put(ROWS - 1, 2, raw);
}

static void
f5_render(void)
{
	struct f5_view	v;
	struct f5_pop	e;
	char		msg[160];
	int		first = 0;

	screen = "F5";
	f5_world(&v);
	f5_body(&v, 5, 0, NULL);
	put(ROWS - 1, 2, keys(&f5_keys, f5_state_of(&v, 0), WIDTH, &first));
	show("normal, wired carries, Neighbour5G selected");

	f5_frame();
	help_page(&f5_keys, f5_state_of(&v, 1), WIDTH);
	show("help page, h on a saved network");

	f5_body(&v, 5, 0, NULL);
	f5_pass_box(&e, "Neighbour5G", false, 9);
	f5_popup(&e.p);
	show("Enter on Neighbour5G, nine characters typed");

	/* Enter on a saved one, the radio on, none joined: no box. */
	f5r.wifi_link.state = BUS_WIFI_LINK_OFF;
	memset(&f5r.wifi_link.net, 0, sizeof(f5r.wifi_link.net));
	(void)f5_enter(msg, sizeof(msg), &v, &f5n[1]);
	f5_body(&v, 5, 1, msg);
	first = 0;
	put(ROWS - 1, 2, keys(&f5_keys, f5_state_of(&v, 1), WIDTH, &first));
	show("Enter on Zero Bark Thirty, saved, none joined");
	f5_world(&v);

	f5_body(&v, 5, 4, NULL);
	f5_name_box(&e, "Attic");
	f5_popup(&e.p);
	show("Enter on Other network, Attic typed");

	f5_body(&v, 5, 3, NULL);
	f5_delete_box(&e, "Office");
	f5_popup(&e.p);
	show("d on Office");

	f5n[3] = f5n[4];	/* Office gone, Other under the scan */
	f5_body(&v, 4, 1, "deleted: Office");
	first = 0;
	put(ROWS - 1, 2, keys(&f5_keys, f5_state_of(&v, 1), WIDTH, &first));
	show("after y on Office");

	f5_world(&v);

	f5r.uplink.kind = BUS_NET_UPLINK_WIFI;
	f5_body(&v, 5, 1, NULL);
	f5_stop_box(&e, &v, F5_RADIO_OFF);
	f5_popup(&e.p);
	show("Wi-Fi carries, w");

	v.mode = BUS_NET_MODE_WIFI;
	f5_body(&v, 5, 1, NULL);
	f5_stop_box(&e, &v, BUS_NET_MODE_WIRED_ONLY);
	f5_popup(&e.p);
	show("Wi-Fi carries, mode Wi-Fi first, u");

	v.mode = BUS_NET_MODE_BOTH;
	f5r.uplink.kind = BUS_NET_UPLINK_WIRED;
	f5r.uplink.sb_kind = BUS_NET_UPLINK_WIFI;
	f5r.uplink.sb_addr = htonl(0xc0a8010a);
	f5r.uplink.sb_mask = htonl(0xffffff00);
	f5r.uplink.sb_router = htonl(0xc0a80101);
	f5_body(&v, 5, 0, NULL);
	first = 0;
	put(ROWS - 1, 2, keys(&f5_keys, f5_state_of(&v, 0), 70, &first));
	show("mode both, keys line cut to 70 columns");

	/* No Wi-Fi card, the NIC not measured: the Internet says so. */
	memset(&f5r, 0, sizeof(f5r));
	f5s.uplink = HELPER_NET_UPLINK_UNMEASURED;
	(void)strlcpy(f5s.up.name, "0000:03:00.0", sizeof(f5s.up.name));
	f5s.wifi = 0;
	f5s.on_switch = 0;
	f5s.without = 3;
	v.mode = BUS_NET_MODE_WIRED;
	f5_body(&v, 0, 0, NULL);
	first = 0;
	put(ROWS - 1, 2, keys(&f5_keys, 0, WIDTH, &first));
	show("no Wi-Fi card, network card not measured");
}

static void
test_f5(void)
{
	struct f5_view	v;
	struct f5_layout l, l2;
	struct f5_pop	e;
	char		raw[RAW];
	int		first = 0;

	f5_world(&v);
	tally_check(strcmp(keys(&f5_keys, f5_state_of(&v, 1) | PANEL_S_SCROLLS,
	    200, &first), "Esc close    Up/Down select    PgUp/PgDn scroll    "
	    "Enter join    d delete    w Wi-Fi off    u next uplink    "
	    "h help") == 0,
	    "f5: common keys, then Enter, d, w, u, h help last");
	tally_check(strstr(keys(&f5_keys, f5_state_of(&v, 0), 200, &first),
	    "d delete") == NULL && strstr(keys(&f5_keys, 0, 200, &first),
	    "Enter") == NULL, "f5: d on a saved network alone, Enter on rows");
	tally_check(strstr(keys(&f5_keys, f5_state_of(&v, 2), 200, &first),
	    "Enter") == NULL && strstr(keys(&f5_keys, f5_state_of(&v, 3), 200,
	    &first), "Enter") == NULL && strstr(keys(&f5_keys,
	    f5_state_of(&v, 4), 200, &first), "Enter join") != NULL,
	    "f5: Enter join on a row it joins, not open, not out of range");
	tally_check(f5_enter(raw, sizeof(raw), &v, &f5n[0]) == F5_ENTER_TYPE &&
	    raw[0] == '\0' && f5_enter(raw, sizeof(raw), &v, &f5n[4]) ==
	    F5_ENTER_OTHER && f5_enter(raw, sizeof(raw), &v, &f5n[2]) ==
	    F5_ENTER_NONE && strcmp(raw, "cafe: not WPA2 or WPA3") == 0 &&
	    f5_enter(raw, sizeof(raw), &v, &f5n[3]) == F5_ENTER_NONE &&
	    strcmp(raw, "Office: not in range") == 0,
	    "f5: Enter on another asks its passphrase, Other its name; open "
	    "or out of range, why not");
	tally_check(f5_enter(raw, sizeof(raw), &v, &f5n[1]) == F5_ENTER_NONE &&
	    strcmp(raw, "joined: Zero Bark Thirty") == 0,
	    "f5: Enter on the saved network joined now: said, not joined "
	    "again");
	f5r.wifi_link.net = f5n[0].net;
	tally_check(f5_enter(raw, sizeof(raw), &v, &f5n[1]) == F5_ENTER_PICK &&
	    strcmp(raw, "joining: Zero Bark Thirty") == 0,
	    "f5: Enter on a saved network in range: joined, no box");
	f5r.wifi_link.net = f5n[1].net;
	v.wifi_off = true;
	tally_check(strstr(keys(&f5_keys, f5_state_of(&v, 0), 200, &first),
	    "w Wi-Fi on") != NULL, "f5: radio off, w turns it on");
	v.wifi_off = false;

	tally_check(!f5_stops(&v, F5_RADIO_OFF) &&
	    !f5_stops(&v, BUS_NET_MODE_WIRED_ONLY) &&
	    f5_stops(&v, BUS_NET_MODE_WIFI_ONLY) &&
	    !f5_stops(&v, BUS_NET_MODE_BOTH),
	    "f5: wired carries: only Wi-Fi only stops it");
	f5r.uplink.kind = BUS_NET_UPLINK_WIFI;
	tally_check(f5_stops(&v, F5_RADIO_OFF) &&
	    f5_stops(&v, BUS_NET_MODE_WIRED_ONLY) &&
	    !f5_stops(&v, BUS_NET_MODE_WIFI),
	    "f5: Wi-Fi carries: w and wired only stop it");
	f5r.uplink.state = 0;
	tally_check(!f5_stops(&v, F5_RADIO_OFF) &&
	    !f5_stops(&v, BUS_NET_MODE_WIRED_ONLY),
	    "f5: no lease: nothing to stop, no box");
	f5r.uplink.state = BUS_NET_UPLINK_LEASE;

	f5_stop_box(&e, &v, F5_RADIO_OFF);
	panel_popup_keys(raw, sizeof(raw), &e.p, WIDTH);
	tally_check(strcmp(raw, "y Wi-Fi off    Esc cancel") == 0 &&
	    strcmp(e.p.ask, "Turn Wi-Fi off?") == 0,
	    "f5: w's box: its question, y in the keys line's words");
	tally_check(strcmp(e.p.body[0], "Unused: Wi-Fi") == 0 &&
	    strcmp(e.p.body[1], "Fallback: wired, if it gets an address") ==
	    0 && strcmp(e.p.body[2], "No network: 3 sessions") == 0 &&
	    e.p.body[3] == NULL && e.p.caution == NULL,
	    "f5: w's box: Unused, Fallback, No network; no Kept");
	v.mode = BUS_NET_MODE_WIFI_ONLY;
	f5s.on_switch = 0;
	f5_stop_box(&e, &v, F5_RADIO_OFF);
	tally_check(strcmp(e.p.body[1], "Fallback: none") == 0 &&
	    e.p.body[2] == NULL,
	    "f5: w in Wi-Fi only, no session on it: no fallback, no count");
	f5r.uplink.kind = BUS_NET_UPLINK_WIRED;
	f5_stop_box(&e, &v, BUS_NET_MODE_WIFI_ONLY);
	tally_check(strcmp(e.p.body[0], "Unused: wired") == 0 &&
	    strcmp(e.p.body[1], "Fallback: Wi-Fi, if it gets an address") ==
	    0 && e.p.body[2] == NULL,
	    "f5: u to Wi-Fi only: wired unused, Wi-Fi the fallback");
	f5r.uplink.kind = BUS_NET_UPLINK_WIFI;
	f5s.on_switch = 3;
	v.mode = BUS_NET_MODE_WIRED;
	f5_delete_box(&e, "Office");
	panel_popup_keys(raw, sizeof(raw), &e.p, WIDTH);
	tally_check(strcmp(raw, "y delete    Esc cancel") == 0 &&
	    strcmp(e.p.ask, "Delete \"Office\"?") == 0 &&
	    e.p.body[0] == NULL && e.p.caution == NULL,
	    "f5: d's box: the question alone, y delete");
	f5_pass_box(&e, "x", false, 3);
	tally_check(strcmp(e.p.field, "Passphrase  ***_") == 0 &&
	    strcmp(e.p.body[0], "Security: WPA2") == 0 &&
	    strcmp(e.p.body[1], "Minimum: 8 characters") == 0 &&
	    e.p.body[2] == NULL &&
	    strcmp(e.p.key, "Enter") == 0, "f5: passphrase box: stars alone, "
	    "security, minimum while short");
	f5_pass_box(&e, "x", true, 8);
	tally_check(strcmp(e.p.body[0], "Security: WPA3") == 0 &&
	    e.p.body[1] == NULL, "f5: passphrase box: at 8, no minimum");
	f5_name_box(&e, "Attic");
	tally_check(strcmp(e.p.ask, "Join hidden network?") == 0 &&
	    strcmp(e.p.body[0], "Security: WPA2 only") == 0 &&
	    e.p.body[1] == NULL, "f5: hidden network box: question, security");

	f5_layout(&l, 7, true, 5, true);
	f5_layout(&l2, 4, false, 0, false);
	tally_check(l.list == 9 && l.result == 16 && l.top == 18 &&
	    l2.list == 0 && l2.result == 0 && l2.top == 6,
	    "f5: a line apart: list, result, top; none: top under the head");
	f5_world(&v);
	f5r.wifi_scan.n = 0;
	f5_net_head(raw, sizeof(raw), &v, 2);
	tally_check(strcmp(raw, "  Networks        none in range") == 0,
	    "f5: radio on, nothing scanned: none in range");

	f5_world(&v);
	f5r.uplink.state = 0;
	f5_head_line(raw, sizeof(raw), &v, F5_INTERNET);
	tally_check(f5_heads(&v, (enum f5_head[F5_HEADS]){ 0 }) == 4 &&
	    strcmp(raw, "  Internet        no address: asking for one") == 0,
	    "f5: no lease: no Address, Route, DNS; Internet says why");

	f5_world(&v);
	v.devvm = 1;
	f5_head_line(raw, sizeof(raw), &v, F5_DEVVM);
	tally_check(f5_heads(&v, (enum f5_head[F5_HEADS]){ 0 }) == 8 &&
	    strcmp(raw, "  dev.vm          link first") == 0 &&
	    (f5_state_of(&v, 0) & F5_S_DVFIRST) != 0,
	    "f5: dev.vm's link consented to: its line, first, and v");
	v.devvm = -1;
	tally_check(f5_heads(&v, (enum f5_head[F5_HEADS]){ 0 }) == 7 &&
	    (f5_state_of(&v, 0) & (F5_S_DVFIRST | F5_S_DVLAST)) == 0,
	    "f5: no consent: no dev.vm line, no v");
}

/* F6's title and tab, over frame's F2's. */
static void
frame6(void)
{
	frame("dom0");
	put(0, 0, " scrotwmos   MOD+F6 disks");
	put(2, 2, " F1   F2   F3   F4   F5   F6 disks   F7   F8   F9   F10   "
	    "F11   F12   ");
}

/* F6's mounts, the list's and an opened disk's. */
static const struct f6_mount	boot = { "nvme0n1p1", "/boot", "vfat", 512, 61,
				    451 };
static const struct f6_mount	data = { "nvme0n1p2", "/swmdata", "ext4",
				    471142, 83251, 363929 };

/*
 * F6's disks as DISK_STATUS says them: nvme0n1 this machine's, sdb one
 * that may be added, sda on USB.
 */
static struct helper_disk_status	f6ds;

static void
f6_devs(void)
{
	static const struct {
		const char	*name;
		uint32_t	 use;
		const char	*why;
	} d[] = {
		{ "nvme0n1", HELPER_DEV_SYSTEM, "" },
		{ "sdb", HELPER_DEV_NEW, "" },
		{ "sda", HELPER_DEV_NOT, "a USB disk: a pulled cable would "
		    "stop this machine" },
	};
	size_t	i;

	memset(&f6ds, 0, sizeof(f6ds));
	for (i = 0; i < NITEMS(d); i++) {
		(void)snprintf(f6ds.devs[i].name, sizeof(f6ds.devs[i].name),
		    "%s", d[i].name);
		(void)snprintf(f6ds.devs[i].why, sizeof(f6ds.devs[i].why),
		    "%s", d[i].why);
		f6ds.devs[i].use = d[i].use;
		f6ds.devs[i].seq = i + 1;
	}
	f6ds.ndevs = NITEMS(d);
}

/*
 * F6's list, wl_f6.c's rows, as wl_panel.c's f6_layout lays them out: a's
 * line first while it has one; at the disk selected.
 */
static void
f6_list(bool answers, const struct f6_add *a, int at)
{
	struct f6_img	im;
	char		raw[RAW];
	int		l = 0;

	if (f6_add_shown(a)) {
		f6_add_line(raw, sizeof(raw), a);
		body(l, raw);
		l += 2;
	}
	(void)panel_status(raw, sizeof(raw), "Backup of work", "NOT enabled");
	body(l, raw);
	l += 2;
	f6_disk_head(raw, sizeof(raw));
	body(l++, raw);
	sel = 5 + l + at;
	f6_disk_line(raw, sizeof(raw), "nvme0n1", 488386, 312, 1433, false,
	    f6_use(f6_dev_of(&f6ds, "nvme0n1"), a, "nvme0n1"));
	body(l++, raw);
	f6_disk_line(raw, sizeof(raw), "sdb", 953869, 0, 0, false,
	    f6_use(f6_dev_of(&f6ds, "sdb"), a, "sdb"));
	body(l++, raw);
	f6_disk_line(raw, sizeof(raw), "sda", 29510, 0, 0, true,
	    f6_use(f6_dev_of(&f6ds, "sda"), a, "sda"));
	body(l++, raw);
	l++;
	f6_mount_head(raw, sizeof(raw));
	body(l++, raw);
	f6_mount_line(raw, sizeof(raw), &boot);
	body(l++, raw);
	f6_mount_line(raw, sizeof(raw), &data);
	body(l++, raw);
	l++;
	if (!answers) {
		(void)panel_status(raw, sizeof(raw), "Images",
		    "monitor does not answer");
		body(l, raw);
		return;
	}
	f6_img_head(raw, sizeof(raw), false);
	body(l++, raw);
	memset(&im, 0, sizeof(im));
	(void)snprintf(im.session, sizeof(im.session), "work");
	im.kind = HELPER_DISK_VM;
	im.which = F6_IMG_ROOT;
	im.mib = 22937;
	im.kib[0] = 12;
	im.kib[1] = 40;
	im.rd = 2048LL * 1229;
	im.wr = 2048LL * 880;
	f6_img_line(raw, sizeof(raw), &im, 0, false);
	body(l++, raw);
	im.which = F6_IMG_HOME;
	im.mib = 9318;
	im.kib[0] = 0;
	im.kib[1] = 4;
	im.rd = 2048LL * 210;
	im.wr = 2048LL * 96;
	f6_img_line(raw, sizeof(raw), &im, 0, false);
	body(l++, raw);
}

static void
render6(void)
{
	struct helper_disk_add_state	st;
	struct panel_popup		p;
	struct f6_add			a;
	struct f6_ask			q;
	char				raw[RAW];
	int				first = 0;

	screen = "F6";
	f6_devs();
	f6_add_open(&a);
	memset(&q, 0, sizeof(q));
	frame6();
	f6_list(true, &a, 0);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("list");

	frame6();
	f6_list(true, &a, 1);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS | F6_S_ADD, WIDTH,
	    &first));
	show("list, a new disk selected");

	f6_ask_add(&q, f6_dev_of(&f6ds, "sdb"), &a, "sdb", 953869,
	    "WDC WD10EZEX-08W", false);
	(void)f6_pop_answered(&q, PANEL_TYPED, "x", 1);
	(void)f6_pop_answered(&q, PANEL_TYPED, "y", 1);
	(void)f6_popup(&q, &p);
	f5_popup(&p);
	show("a on sdb, the password half typed");
	f6_ask_end(&q);

	frame6();
	f6_list(true, &a, 2);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS | F6_S_WHY, WIDTH,
	    &first));
	show("list, a disk that may not be added selected");

	f6_ask_add(&q, f6_dev_of(&f6ds, "sda"), &a, "sda", 29510,
	    "Extreme", true);
	(void)f6_popup(&q, &p);
	f5_popup(&p);
	show("a on sda, a USB disk");
	f6_ask_end(&q);

	f6_add_sent(&a, "sdb", HELPER_ADD_SPACE);
	frame6();
	f6_list(true, &a, 1);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("adding sdb");

	memset(&st, 0, sizeof(st));
	st.state = HELPER_ADD_DONE;
	(void)snprintf(st.name, sizeof(st.name), "sdb");
	st.sectors = 953869ULL * 2048;
	f6_add_answer(&a, 0, NULL);
	f6_add_status(&a, &st);
	f6ds.devs[1].use = HELPER_DEV_SYSTEM;
	frame6();
	f6_list(true, &a, 1);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("sdb added");

	(void)snprintf(st.why, sizeof(st.why), "its space comes at the next "
	    "start");
	f6_add_status(&a, &st);
	frame6();
	f6_list(true, &a, 1);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("sdb added, XFS not grown");

	f6_add_sent(&a, "sdb", HELPER_ADD_SPACE);
	f6_add_answer(&a, -1, "the password is wrong");
	f6ds.devs[1].use = HELPER_DEV_NEW;
	frame6();
	f6_list(true, &a, 1);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS | F6_S_ADD, WIDTH,
	    &first));
	show("sdb not added, the monitor refused it");

	/* Hot-plug. */
	f6_add_open(&a);
	f6ds.devs[1].hot = f6ds.devs[2].hot = HELPER_HOT_OTHER;
	f6ds.n = 2;
	(void)snprintf(f6ds.s[0].name, sizeof(f6ds.s[0].name), "work");
	f6ds.s[0].kind = HELPER_DISK_VM;
	(void)snprintf(f6ds.s[1].name, sizeof(f6ds.s[1].name), "mail");
	f6ds.s[1].kind = HELPER_DISK_CONTAINER;
	frame6();
	f6_list(true, &a, 1);
	f6_ask_add(&q, f6_dev_of(&f6ds, "sdb"), &a, "sdb", 953869,
	    "WDC WD10EZEX-08W", false);
	(void)f6_popup(&q, &p);
	f5_popup(&p);
	show("a on sdb, for either: how");
	f6_ask_end(&q);

	frame6();
	f6_list(true, &a, 2);
	f6_ask_add(&q, f6_dev_of(&f6ds, "sda"), &a, "sda", 29510,
	    "Extreme", true);
	(void)f6_popup(&q, &p);
	f5_popup(&p);
	show("a on sda, a USB disk: its hot-plug erase");
	f6_ask_end(&q);

	f6ds.devs[2].hot = HELPER_HOT_YOURS;
	frame6();
	f6_list(true, &a, 2);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS | F6_S_GIVE, WIDTH,
	    &first));
	show("sda yours, selected");

	f6_ask_give(&q, f6_dev_of(&f6ds, "sda"), &f6ds, "sda");
	(void)f6_popup(&q, &p);
	f5_popup(&p);
	show("g on sda: to which session");
	f6_ask_end(&q);

	f6ds.devs[2].hot = HELPER_HOT_GIVEN;
	(void)snprintf(f6ds.devs[2].who, sizeof(f6ds.devs[2].who), "work");
	f6_said(&a, "sda given to work.");
	frame6();
	f6_list(true, &a, 2);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS | F6_S_EJECT, WIDTH,
	    &first));
	show("sda given to work");

	f6ds.devs[2].hot = HELPER_HOT_SAFE;
	f6_said(&a, "sda is safe to remove.");
	frame6();
	f6_list(true, &a, 2);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS | F6_S_GIVE, WIDTH,
	    &first));
	show("sda ejected");

	f6_add_open(&a);
	f6ds.ndevs = 0;		/* no answer: no use */
	frame6();
	f6_list(false, &a, 0);
	put(ROWS - 1, 2, keys(&f6_keys_list, PANEL_S_ROWS, WIDTH, &first));
	show("list, monitor not answering");

	frame6();
	help_page(&f6_keys_list, PANEL_S_ROWS | PANEL_S_SCROLLS | F6_S_ADD,
	    WIDTH);
	show("help page, h on a list that scrolls");

	frame6();
	f6_open_head(raw, sizeof(raw), "nvme0n1", 488386, false);
	body(0, raw);
	f6_rate_line(raw, sizeof(raw), "read/s", 312);
	body(1, raw);
	f6_rate_line(raw, sizeof(raw), "write/s", 1433);
	body(2, raw);
	f6_part_head(raw, sizeof(raw));
	body(4, raw);
	f6_part_line(raw, sizeof(raw), "nvme0n1p1", 512, &boot);
	body(5, raw);
	f6_part_line(raw, sizeof(raw), "nvme0n1p2", 487362, &data);
	body(6, raw);
	f6_part_line(raw, sizeof(raw), "nvme0n1p3", 512, NULL);
	body(7, raw);
	put(ROWS - 1, 2, keys(&f6_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("disk opened, Enter on nvme0n1");

	frame6();
	(void)panel_status(raw, sizeof(raw), "sda", "removed");
	body(0, raw);
	put(ROWS - 1, 2, keys(&f6_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("disk opened, then unplugged");
}

static void
test_f6(void)
{
	char	raw[RAW];
	int	first = 0;

	tally_check(strcmp(keys(&f6_keys_list, PANEL_S_ROWS, WIDTH, &first),
	    "Esc close    Up/Down select    Enter open    h help") == 0 &&
	    strcmp(keys(&f6_keys_list, PANEL_S_ROWS | PANEL_S_SCROLLS, WIDTH,
	    &first), "Esc close    Up/Down select    PgUp/PgDn scroll    "
	    "Enter open    h help") == 0 &&
	    strcmp(keys(&f6_keys_list, 0, WIDTH, &first),
	    "Esc close    h help") == 0, "F6 list: Enter open on disks, "
	    "PgUp/PgDn while it scrolls");
	tally_check(strcmp(keys(&f6_keys_list, PANEL_S_ROWS | F6_S_ADD, WIDTH,
	    &first), "Esc close    Up/Down select    Enter open    a add    "
	    "h help") == 0 && strcmp(keys(&f6_keys_list, PANEL_S_ROWS |
	    F6_S_WHY, WIDTH, &first), "Esc close    Up/Down select    Enter "
	    "open    a why    h help") == 0, "F6 list: a add only on a new "
	    "disk, a why on one that may not be added");
	tally_check(strcmp(keys(&f6_keys_open, PANEL_S_BACK, WIDTH, &first),
	    "Esc back    h help") == 0, "F6 disk opened: Esc back, h help");
	f6_disk_line(raw, sizeof(raw), "sda", 1024, -1, 0, true, "");
	tally_check(raw[0] == PANEL_DRILL && strstr(raw, "  -  ") != NULL &&
	    strstr(raw, "  yes") != NULL, "F6 disk row: > first, an unread "
	    "rate -, removable yes");
	f6_part_line(raw, sizeof(raw), "sda1", 1024, NULL);
	tally_check(strcmp(raw, "  sda1            1.0 GiB  -      "
	    "not mounted") == 0, "F6 partition not mounted: nothing read "
	    "from it");
}

/*
 * F8: a laptop's pass, as the monitor answers SENSOR_STATUS and
 * FW_STATUS; and a desktop's, more hwmons than the body holds.
 */
static struct helper_sensor_status	f8_ss;
static struct helper_fw_status		f8_fw;
static struct helper_power		f8_bat = { 87, 1, 87, 0, 6200, 221,
					    "Discharging" };

static void
f8_add(const char *name, uint32_t hwmon, uint32_t kind, uint32_t chan,
    int64_t value)
{
	struct helper_sensor	*s = &f8_ss.s[f8_ss.n++];

	memset(s, 0, sizeof(*s));
	(void)snprintf(s->name, sizeof(s->name), "%s", name);
	s->hwmon = hwmon;
	s->kind = kind;
	s->chan = chan;
	s->value = value;
}

static void
f8_laptop(void)
{
	memset(&f8_ss, 0, sizeof(f8_ss));
	f8_add("nuc_ec", 1, HELPER_SENSOR_FAN, 1, 1317);
	f8_add("nuc_ec", 1, HELPER_SENSOR_TEMP, 1, 73000);
	f8_add("nuc_ec", 1, HELPER_SENSOR_TEMP, 2, 57000);
	f8_add("coretemp", 2, HELPER_SENSOR_TEMP, 1, 57000);
	f8_add("coretemp", 2, HELPER_SENSOR_TEMP, 2, 55000);
	f8_add("coretemp", 2, HELPER_SENSOR_TEMP, 3, 54000);
	f8_add("nvme", 3, HELPER_SENSOR_TEMP, 1, 41850);
	f8_add("nvme", 3, HELPER_SENSOR_TEMP, 2, 38000);
	f8_add("iwlwifi_1", 4, HELPER_SENSOR_TEMP, 1, HELPER_SENSOR_ASLEEP);
	f8_add("package-0", HELPER_SENSOR_POWERCAP, HELPER_SENSOR_POWER, 0,
	    4100000);
	f8_add("core", HELPER_SENSOR_POWERCAP, HELPER_SENSOR_POWER, 0,
	    500000);
	f8_add("uncore", HELPER_SENSOR_POWERCAP, HELPER_SENSOR_POWER, 0, 0);
	f8_add("psys", HELPER_SENSOR_POWERCAP, HELPER_SENSOR_POWER, 0,
	    14000000);
	memset(&f8_fw, 0, sizeof(f8_fw));
	f8_fw.n = 3;
	(void)snprintf(f8_fw.f[0].what, sizeof(f8_fw.f[0].what), "bios");
	(void)snprintf(f8_fw.f[0].ver, sizeof(f8_fw.f[0].ver),
	    "PATGL357.0045");
	(void)snprintf(f8_fw.f[0].about, sizeof(f8_fw.f[0].about),
	    "Intel Corporation, 2024-03-12");
	(void)snprintf(f8_fw.f[1].what, sizeof(f8_fw.f[1].what), "microcode");
	(void)snprintf(f8_fw.f[1].ver, sizeof(f8_fw.f[1].ver), "0xb6");
	(void)snprintf(f8_fw.f[2].what, sizeof(f8_fw.f[2].what), "nvme0");
	(void)snprintf(f8_fw.f[2].ver, sizeof(f8_fw.f[2].ver), "GXA7801Q");
	(void)snprintf(f8_fw.f[2].about, sizeof(f8_fw.f[2].about),
	    "Samsung SSD 980 1TB");
}

static void
f8_desktop(void)
{
	char		name[16];
	uint32_t	h;

	memset(&f8_ss, 0, sizeof(f8_ss));
	f8_add("k10temp", 1, HELPER_SENSOR_TEMP, 1, 48500);
	for (h = 2; h < 20; h++) {
		(void)snprintf(name, sizeof(name), "nct6775_%u", h);
		f8_add(name, h, HELPER_SENSOR_FAN, 1, 800 + h);
		f8_add(name, h, HELPER_SENSOR_IN, 1, 1032);
		f8_add(name, h, HELPER_SENSOR_IN, 2, 3312);
	}
}

static const struct f8_head	f8_now = { "11th Gen Intel(R) Core(TM) "
				    "i7-1165G7 @ 2.80GHz", 8, 123, 572, 15770,
				    12500, 8192, 8192, 187980, &f8_bat };

/* F8's head, its graphs and bars marked, then the list from top. */
static int
f8_body(const struct f8_head *h, const struct f8_sensors *s,
    const struct helper_fw_status *fw, int top)
{
	char	raw[RAW];
	int	i, n, nl, room;

	n = f8_head_lines(h);
	for (i = 1; i <= n; i++) {
		f8_head_line(raw, sizeof(raw), h, i);
		body(i - 1, raw);
	}
	put(4 + F8_L_USE, 3 + F8_GRAPH_COL - 3, "[cpu graph, last 60 s]");
	put(4 + F8_L_THREADS, 3 + F8_GRAPH_COL - 3, "[a bar for each thread]");
	put(4 + F8_L_TEMP, 3 + F8_GRAPH_COL - 3, "[temperature graph]");
	put(4 + F8_L_MEM, 3 + F8_GRAPH_COL - 3, "[used bar]");
	nl = f8_list_lines(s, fw);
	room = ROWS - 7 - n;
	for (i = 0; i < room && top + i < nl; i++) {
		f8_list_line(raw, sizeof(raw), s, fw, top + i);
		panel_cut(raw, sizeof(raw), WIDTH);
		body(n + i, raw);
	}
	if (top + room < nl)
		put(ROWS - 2, COLS - 3 - 12, " more below ");
	return (n);
}

/* F8's state as wl_panel.c gives it: rows when a hwmon was read. */
static int
f8_state(const struct f8_sensors *s, int scrolls)
{
	return ((f8_drills(s) > 0 ? PANEL_S_ROWS : 0) | scrolls);
}

/* F8 as text: its frame's words F8's while it prints, then back. */
static void
f8_render(void)
{
	const char		*sc = screen, *ti = title, *ta = tabs;
	struct f8_sensors	 s;
	struct f8_head		 h = f8_now;
	char			 raw[RAW];
	int			 i, n, first = 0;

	screen = "F8";
	title = " scrotwmos   MOD+F8 machine";
	tabs = " F1   F2   F3   F4   F5   F6   F7   F8 machine   F9   F10   "
	    "F11   F12 ";

	f8_laptop();
	f8_sensors_rows(&s, &f8_ss);
	frame("");
	n = f8_body(&h, &s, &f8_fw, 0);
	sel = 5 + n + 1;
	put(ROWS - 1, 2, keys(&f8_keys_list, f8_state(&s, 0), WIDTH, &first));
	show("laptop, cpu row selected");

	frame("");
	for (i = 0; i < f8_sensor_lines(&s, 1); i++) {
		f8_sensor_line(raw, sizeof(raw), &s, 1, i);
		body(i, raw);
	}
	put(ROWS - 1, 2, keys(&f8_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("Enter on cpu");

	frame("");
	for (i = 0; i < f8_sensor_lines(&s, 4); i++) {
		f8_sensor_line(raw, sizeof(raw), &s, 4, i);
		body(i, raw);
	}
	put(ROWS - 1, 2, keys(&f8_keys_open, PANEL_S_BACK, WIDTH, &first));
	show("Enter on power");

	frame("");
	n = panel_help_line(raw, sizeof(raw), &f8_keys_list,
	    f8_state(&s, PANEL_S_SCROLLS), WIDTH, 0);
	for (i = 0; i < n; i++) {
		(void)panel_help_line(raw, sizeof(raw), &f8_keys_list,
		    f8_state(&s, PANEL_S_SCROLLS), WIDTH, i);
		body(i, raw);
	}
	panel_help_keys(raw, sizeof(raw), 0, WIDTH);
	put(ROWS - 1, 2, raw);
	show("help page, h on list");

	f8_desktop();
	f8_sensors_rows(&s, &f8_ss);
	h.bat = NULL;
	h.temp = 485;
	h.swap = 0;
	h.model = "AMD Ryzen 7 5800X 8-Core Processor";
	h.cpus = 16;
	h.up = 3000;
	frame("");
	n = f8_body(&h, &s, &f8_fw, 0);
	sel = 5 + n;
	put(ROWS - 1, 2, keys(&f8_keys_list, f8_state(&s, PANEL_S_SCROLLS),
	    WIDTH, &first));
	show("desktop, no battery, more sensors than fit");

	f8_sensors_rows(&s, NULL);
	frame("");
	(void)f8_body(&h, &s, NULL, 0);
	put(ROWS - 1, 2, keys(&f8_keys_list, f8_state(&s, 0), WIDTH, &first));
	show("monitor did not answer");
	screen = sc;
	title = ti;
	tabs = ta;
}

static void
test_f8(void)
{
	struct f8_sensors	 s;
	struct f8_head		 h = f8_now;
	struct helper_power	 full = { 100, 0, 100, 0, -1, -1, "Full" };
	char			 raw[RAW];
	int			 first = 0;

	f8_laptop();
	f8_sensors_rows(&s, &f8_ss);
	tally_check(strcmp(keys(&f8_keys_list, f8_state(&s, 0), WIDTH,
	    &first), "Esc close    Up/Down select    Enter open    h help") ==
	    0 && strcmp(keys(&f8_keys_list, f8_state(&s, PANEL_S_SCROLLS),
	    WIDTH, &first), "Esc close    Up/Down select    PgUp/PgDn scroll"
	    "    Enter open    h help") == 0,
	    "F8 list: Enter open after the common keys");
	tally_check(strcmp(keys(&f8_keys_open, PANEL_S_BACK, WIDTH, &first),
	    "Esc back    h help") == 0, "F8 sensor opened: Esc back");
	f8_sensors_rows(&s, NULL);
	tally_check(f8_drills(&s) == 0 && strcmp(keys(&f8_keys_list,
	    f8_state(&s, 0), WIDTH, &first), "Esc close    h help") == 0,
	    "F8 not read: no row to select, no Enter");

	f8_sensors_rows(&s, &f8_ss);
	tally_check(s.n == 5 && f8_head_lines(&h) == 13,
	    "F8: a row each hwmon; the head with power use 13 lines");
	f8_head_line(raw, sizeof(raw), &h, 1);
	tally_check(strstr(raw, "Intel Core i7-1165G7 @ 2.80GHz, 8 threads") !=
	    NULL, "F8 cpu: its model without its marks");
	f8_head_line(raw, sizeof(raw), &h, 9);
	tally_check(strcmp(raw, "  battery         87 %, 3 h 41 min left") == 0,
	    "F8 battery: its charge and its time left");
	f8_head_line(raw, sizeof(raw), &h, 12);
	tally_check(strcmp(raw, "  uptime          2 days 4 h") == 0,
	    "F8 uptime in words");
	h.bat = &full;
	tally_check(f8_head_lines(&h) == 13,
	    "F8 battery full: its use \"-\", the list unmoved");
	h.bat = NULL;
	tally_check(f8_head_lines(&h) == 10, "F8 no battery: no battery lines");
	f8_head_line(raw, sizeof(raw), &h, F8_L_MEM);
	tally_check(strcmp(raw, "  memory          3.1 GiB of 15.4 GiB used") ==
	    0 && (int)strlen(raw) <= F8_GRAPH_COL - 4,
	    "F8 memory: used of total, clear of its bar");
	h.mem = 1048500;	/* MiB: 1023.9 GiB, four digits */
	h.avail = 0;
	f8_head_line(raw, sizeof(raw), &h, F8_L_MEM);
	tally_check(strcmp(raw, "  memory          1023.9 GiB of 1023.9 GiB "
	    "used") == 0 && (int)strlen(raw) <= F8_GRAPH_COL - 4,
	    "F8 memory: the widest, clear of its bar");

	f8_list_line(raw, sizeof(raw), &s, &f8_fw, 1);
	tally_check(raw[0] == PANEL_DRILL && strstr(raw, "cpu          "
	    "temperature 57 55 54 C") != NULL,
	    "F8 sensor row: drills, coretemp worded cpu");
	f8_sensor_line(raw, sizeof(raw), &s, 2, F8_SENSOR_HEAD);
	tally_check(f8_sensor_lines(&s, 2) == F8_SENSOR_HEAD + 2 &&
	    strcmp(raw, "  temperature 1   42 C") == 0,
	    "F8 sensor opened: a reading a line");
	f8_sensor_line(raw, sizeof(raw), &s, 3, F8_SENSOR_HEAD);
	tally_check(strcmp(raw, "  readings        asleep") == 0,
	    "F8 sensor asleep: that word");
}

/*
 * F8's view, wl_f8.c's, as wl_panel.c drives it: the laptop's five
 * sensor rows, a blank and three firmware rows under a 13-line head, in
 * a body of 16: three list lines shown.
 */
static void
test_f8_view(void)
{
	struct f8_sensors	 s;
	struct f8_view		 v;
	struct f8_over		 o;
	enum f8_did		 did;
	int			 state, ok;

	f8_laptop();
	f8_sensors_rows(&s, &f8_ss);
	o.s = &s;
	o.fw = &f8_fw;
	o.head = 13;
	o.body = 16;
	f8_view_reset(&v);
	f8_view_clamp(&v, &o);
	(void)f8_view_keys(&v, &o, &state);
	tally_check(f8_view_shown(&v, &o) == 3 && state == (PANEL_S_ROWS |
	    PANEL_S_SCROLLS) && f8_view_sel_line(&v, &o) == 14,
	    "F8 view: first row selected, three shown, the list scrolls");
	(void)f8_view_key(&v, &o, XKB_KEY_Down);
	(void)f8_view_key(&v, &o, XKB_KEY_Down);
	ok = v.sel == 2 && v.top == 0;
	(void)f8_view_key(&v, &o, XKB_KEY_Down);
	tally_check(ok && v.sel == 3 && v.top == 1,
	    "F8 view: Down selects, past the last shown it scrolls one");
	(void)f8_view_key(&v, &o, XKB_KEY_Next);
	ok = v.top == 4 && v.sel == 4 && f8_view_sel_shown(&v, &o);
	(void)f8_view_key(&v, &o, XKB_KEY_Next);
	(void)f8_view_keys(&v, &o, &state);
	did = f8_view_key(&v, &o, XKB_KEY_Return);
	tally_check(ok && v.top == 6 && !(state & PANEL_S_ROWS) &&
	    did == F8_DID_NOTHING && !v.opened,
	    "F8 view: PgDn to the firmware, no row shown, Enter opens nothing");
	(void)f8_view_key(&v, &o, XKB_KEY_Prior);
	(void)f8_view_key(&v, &o, XKB_KEY_Up);
	did = f8_view_key(&v, &o, XKB_KEY_Return);
	(void)f8_view_keys(&v, &o, &state);
	tally_check(did == F8_DID_OPEN && v.opened && v.sel == 3 &&
	    strcmp(v.open_name, "iwlwifi_1") == 0 && state == PANEL_S_BACK &&
	    f8_view_lines(&v, &o) == 1 + F8_SENSOR_HEAD + 1,
	    "F8 view: PgUp, Up, Enter opens the row selected, by its name");
	f8_sensors_rows(&s, NULL);
	f8_view_clamp(&v, &o);
	tally_check(f8_view_row(&v, &o) == 0 && f8_view_lines(&v, &o) == 2 &&
	    f8_view_skip(&v) == 0 && f8_view_key(&v, &o, XKB_KEY_Return) ==
	    F8_DID_NOTHING, "F8 view: its sensor gone, \"gone\", no scroll");
}


/*
 * F10 power (wl_f10.c): l lock only with no lock up, s r p only in the
 * dom0's build, the last sleep's line with no parentheses, and r's and
 * p's box with the sessions that stop.
 */
static const int	f10_state = F10_S_UNLOCKED | F10_S_POWER;
static const char	f10_wake[] = "woken by irq 123 (xhci_hcd) after 0 s";

static void
test_f10(void)
{
	struct f10_end		 e;
	struct panel_box	 b;
	char			 raw[RAW];
	int			 i, n, first = 0, caution;

	tally_check(strcmp(keys(&f10_keys, f10_state, WIDTH, &first),
	    "Esc close    l lock    s sleep    r reboot    p power off    "
	    "h help") == 0, "F10: Esc, its four keys, h; no Up/Down");
	tally_check(strcmp(keys(&f10_keys, F10_S_POWER, WIDTH, &first),
	    "Esc close    s sleep    r reboot    p power off    h help") == 0,
	    "F10 under the lock: no l");
	tally_check(strcmp(keys(&f10_keys, F10_S_UNLOCKED, WIDTH, &first),
	    "Esc close    l lock    h help") == 0,
	    "F10 not the dom0's: no s, r, p");
	n = panel_help_line(raw, sizeof(raw), &f10_keys, f10_state, WIDTH, 0);
	(void)panel_help_line(raw, sizeof(raw), &f10_keys, f10_state, WIDTH,
	    n - 1);
	tally_check(n == 9 && strcmp(raw, "  Keys a program sends do "
	    "nothing here.") == 0, "F10 help: its keys, then its note");

	f10_status(raw, sizeof(raw), f10_wake);
	tally_check(strcmp(raw, "  last sleep      woke by USB") == 0,
	    "F10: the last sleep, its wake source a word");
	f10_status(raw, sizeof(raw), "woken by irq 9 (acpi) after 2 s");
	tally_check(strcmp(raw, "  last sleep      woke by power button") ==
	    0, "F10: ACPI's own irq, no GPE, is the power button");
	f10_status(raw, sizeof(raw), "woken by irq 9 (acpi, gpe 6D) after 0 s");
	tally_check(strcmp(raw, "  last sleep      woken by irq 9, acpi, "
	    "gpe 6D, after 0 s") == 0, "F10: a source not known, the "
	    "monitor's line, its parentheses made commas");
	f10_status(raw, sizeof(raw), "(acpi) after 3 s");
	tally_check(strcmp(raw, "  last sleep      acpi, after 3 s") == 0,
	    "F10: a parenthesis first keeps the label's column");
	f10_status(raw, sizeof(raw), "");
	tally_check(strcmp(raw, "  last sleep      none since boot") == 0,
	    "F10: no sleep yet");

	f10_end_confirm(&e, true, 3);
	panel_popup_box(&b, &e.p, COLS - 4, BODY);
	for (caution = 0, i = 0; i < b.n; i++)
		if (strstr(b.line[i], "CAUTION") != NULL ||
		    strstr(b.line[i], "Kept") != NULL ||
		    strstr(b.line[i], "starts again") != NULL)
			caution = i;
	tally_check(strstr(b.line[2], "Reboot machine?") != NULL &&
	    strstr(b.line[4], "Stops: 3 sessions") != NULL && caution == 0 &&
	    b.n == 9 && strstr(b.line[b.n - 3], "y reboot    Esc cancel") !=
	    NULL, "F10 r: the question, the sessions that stop, y; no Kept, "
	    "no CAUTION");
	f10_end_confirm(&e, false, 1);
	tally_check(strcmp(e.cost, "Stops: 1 session") == 0 &&
	    e.p.body[0] == e.cost && e.p.body[1] == NULL &&
	    strcmp(e.p.label, "power off") == 0 && e.p.caution == NULL &&
	    !e.reboot, "F10 p: one session, power off");
	f10_end_confirm(&e, true, 0);
	tally_check(e.p.body[0] == NULL &&
	    e.p.caution == NULL, "F10 r, no sessions: the question alone");
}

/* F10's frame: F2's, its title and tab. */
static void
f10_frame(const char *last)
{
	char	raw[RAW];

	frame("");
	put(0, 0, " scrotwmos   MOD+F10 power");
	put(2, 2, " F1   F2   F3   F4   F5   F6   F7   F8   F9   F10 power   "
	    "F11   F12 ");
	if (last == NULL)		/* the help page: no status line */
		return;
	f10_status(raw, sizeof(raw), last);
	body(0, raw);
}

static void
f10_box(bool reboot, int n, const char *what)
{
	struct f10_end		 e;
	struct panel_box	 b;
	char			 raw[RAW];
	int			 i, r, c;

	f10_frame(f10_wake);
	f10_end_confirm(&e, reboot, n);
	panel_popup_box(&b, &e.p, COLS - 4, BODY);
	panel_box_at(&b, BODY, COLS, &r, &c);
	for (i = 0; i < b.n; i++)
		put(4 + r + i, c, b.line[i]);
	panel_popup_keys(raw, sizeof(raw), &e.p, WIDTH);
	keysline(raw);
	show(what);
}

static void
f10_render(void)
{
	int	first = 0;

	screen = "F10";
	f10_frame(f10_wake);
	keysline(keys(&f10_keys, f10_state, WIDTH, &first));
	show("unlocked");
	f10_frame("");
	keysline(keys(&f10_keys, F10_S_POWER, WIDTH, &first));
	show("under the lock, no sleep yet");

	f10_frame(NULL);
	help_page(&f10_keys, f10_state, WIDTH);
	show("help page, h");

	f10_box(true, 3, "r, 3 sessions");
	f10_box(false, 1, "p, 1 session");
	f10_box(true, 0, "r, no sessions");
}

int
main(int argc, char *argv[])
{
	int	ch;

	while ((ch = getopt(argc, argv, "r")) != -1)
		if (ch == 'r')
			print = true;
	tally_plan(163);
	test_keys();
	test_help();
	test_popup();
	test_cut();
	test_title();
	test_narrow();
	test_small();
	test_sweep();
	test_f1();
	test_f3();
	test_f4();
	test_f4_place();
	test_f6();
	test_f8();
	test_f8_view();
	test_f10();
	test_f12();
	render();
	render_f1();
	render_f3();
	f4_render();
	test_f5();
	f5_render();
	render6();
	render_f7();
	f8_render();
	render_f9();
	f10_render();
	render_f11();
	render_f12();
	tally_check(parens == 0, "no parenthesis in any F screen's text");
	return (tally_done());
}
