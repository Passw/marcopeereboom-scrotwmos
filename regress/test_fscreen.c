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
 * (bin/swm-wl/wl_fscreen.c), on F2's own keys and popup (wl_f2.c): the
 * common keys in their order and only where they act, a screen's own
 * by its state, typed input's apart; Esc and h pinned while Left/Right
 * scroll the keys between them; the help page from the same table, every
 * state's keys; the popup's box centred, held to its rows and its width
 * as drawn, its keys routed; a line cut with its mark; the title bar's
 * alerts and world; and no parenthesis in any F2 screen text.
 *
 * test_fscreen -r prints F2 as text, a screen per state, for a reviewer
 * to read: wl_f2.c's rows in the frame wl_panel.c draws, 112 x 30.  A
 * '#' left of the frame marks the selected row, drawn inverse; the
 * popup's dimmed background is not shown.
 */

#include "bin/swm-wl/wl_f2.h"
#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libsession/gpu_top.h"
#include "regress/tally.h"

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define RAW	256
#define COLS	112	/* PANEL_COLS */
#define ROWS	30
#define WIDTH	(COLS - 6)	/* the keys line's and the body's */
#define BODY	(ROWS - 6)	/* the body's rows, inside its border */

static char	scr[ROWS][COLS + 1];
static int	sel = -1;	/* the selected row, -1 none */
static int	parens;		/* screen text with ( or ) */
static bool	print;		/* -r: the screens printed */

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

/* wl_panel.c's frame: the title bar, the tabs, the border round the body. */
static void
frame(const char *world)
{
	static const char	*tabs = " F1   F2 top   F3   F4   F5   F6   "
				    "F7   F8   F9   F10   F11   F12 ";
	char			 right[RAW];
	int			 r;

	for (r = 0; r < ROWS; r++) {
		memset(scr[r], ' ', COLS);
		scr[r][COLS] = '\0';
	}
	put(0, 0, " scrotwmos   MOD+F2 top");
	panel_title_right(right, sizeof(right), 0, world, "12:00:00 UTC");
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
	printf("\n=== F2: %s ===\n", what);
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
	panel_help_keys(raw, sizeof(raw), n > BODY - 1 ? PANEL_S_SCROLLS : 0);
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
	panel_popup_keys(raw, sizeof(raw), &e.p);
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
	    "Esc close    Up/Down select    Enter open    d remove    "
	    "h help") == 0, "list: common keys first, then F2's, h last");
	tally_check(strcmp(keys(&f2_keys_list, list_state | PANEL_S_SCROLLS,
	    WIDTH, &first), "Esc close    Up/Down select    "
	    "PgUp/PgDn scroll    Enter open    d remove    h help") == 0,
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
	    strstr(raw, "remove selected session") != NULL,
	    "help: d, from F2's own table");
	(void)panel_help_line(raw, sizeof(raw), &f2_keys_list, list_state,
	    WIDTH, 6);
	tally_check(strncmp(raw, "  h ", 4) == 0, "help: h last");
	n = panel_help_line(raw, sizeof(raw), &noted, 0, WIDTH, 0);
	(void)panel_help_line(raw, sizeof(raw), &noted, 0, WIDTH, n - 1);
	tally_check(strcmp(raw, "  Speed: -1.0 slow, 1.0 fast") == 0,
	    "help: a note under the keys");
	panel_help_keys(raw, sizeof(raw), 0);
	panel_help_keys(up, sizeof(up), PANEL_S_SCROLLS);
	tally_check(strcmp(raw, "Esc back") == 0 && strcmp(up, "Esc back    "
	    "Up/Down scroll    PgUp/PgDn scroll") == 0,
	    "help page's keys: its scroll keys while it scrolls");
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
	int			 body;

	f2_end_confirm(&e, "work", 42, 2048);
	panel_popup_box(&b, &e.p, COLS - 4, BODY);
	for (i = 0; i < b.n; i++) {
		if ((int)strlen(b.line[i]) != b.w)
			same = 0;
		if (strstr(b.line[i], "CAUTION: Save work first") != NULL)
			caution = i;
	}
	tally_check(same && b.line[0][0] == '+' && b.line[b.n - 1][0] == '+' &&
	    strstr(b.line[2], "Remove session \"work\"?") != NULL,
	    "popup: a box, the question first");
	tally_check(caution > 0 && strstr(b.line[b.n - 3],
	    "y remove    any other key cancels") != NULL && caution < b.n - 3,
	    "popup: CAUTION before the keys, in the keys line's words");
	panel_box_at(&b, BODY, COLS, &r, &c);
	tally_check(r == (BODY - b.n) / 2 && c == (COLS - b.w) / 2,
	    "popup: centred across and down the body");
	panel_popup_box(&b, &e.p, 30, BODY);
	for (same = 1, i = 0; i < b.n; i++)
		if ((int)strlen(b.line[i]) > 30)
			same = 0;
	tally_check(same && b.w <= 30, "popup: wrapped to its width");
	panel_popup_box(&b, &e.p, COLS - 4, 7);
	for (ask = key = caution = body = 0, i = 0; i < b.n; i++) {
		ask |= strstr(b.line[i], "Remove session") != NULL;
		key |= strstr(b.line[i], "y remove") != NULL;
		caution |= strstr(b.line[i], "CAUTION") != NULL;
		body |= strstr(b.line[i], "Stops:") != NULL;
	}
	tally_check(b.n == 7 && ask && key && caution && !body,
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
	panel_popup_keys(keys, sizeof(keys), &p);
	tally_check(strcmp(keys, "Enter remove    Esc cancels") == 0 &&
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
	panel_popup_keys(keys, sizeof(keys), &p);
	tally_check(strcmp(keys, "o old points    a all points    any other "
	    "key cancels") == 0 && press(&p, XKB_KEY_a, "a") == 1 &&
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

/* The popup at every small size: inside it, its tail kept. */
static void
test_small(void)
{
	struct f2_end		 e;
	struct panel_box	 b;
	int			 cols, rows, i, ok = 1, keys, ask;

	f2_end_confirm(&e, "work", 42, 2048);
	for (cols = 8; cols <= 16; cols++)
		for (rows = 1; rows <= 24; rows++) {
			panel_popup_box(&b, &e.p, cols, rows);
			for (keys = ask = 0, i = 0; i < b.n; i++) {
				keys |= strstr(b.line[i], "y") != NULL;
				ask |= strstr(b.line[i], "Remove") != NULL;
			}
			if (b.n < 1 || b.n > rows || !keys ||
			    (cols == 16 && rows >= 9 && !ask)) {
				tally_detail("%d x %d: %d lines", cols, rows,
				    b.n);
				ok = 0;
			}
		}
	tally_check(ok, "popup 8..16 wide, 1..24 high: within its rows, "
	    "its keys always, its question when there is room");
	panel_popup_box(&b, &e.p, COLS - 4, 2);
	tally_check(b.n == 2 && strstr(b.line[1], "y remove") != NULL &&
	    strstr(b.line[0], "Remove") != NULL,
	    "popup 2 rows high: its question and its keys, no edges");
}

int
main(int argc, char *argv[])
{
	int	ch;

	while ((ch = getopt(argc, argv, "r")) != -1)
		if (ch == 'r')
			print = true;
	tally_plan(41);
	test_keys();
	test_help();
	test_popup();
	test_cut();
	test_title();
	test_narrow();
	test_small();
	render();
	tally_check(parens == 0, "no parenthesis in F2's screen text");
	return (tally_done());
}
