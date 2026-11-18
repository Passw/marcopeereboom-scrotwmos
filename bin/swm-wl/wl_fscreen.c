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
 * wl_fscreen.c -- every F screen's keys line, help page and confirm box
 * (wl_fscreen.h).
 */

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libcompat/strl.h"
#include "lib/libswm/safe_text.h"

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define SEP		"    "	/* between two keys */
#define SEP_W		4
#define LEFT		"<"	/* more keys to the left */
#define RIGHT		">"
#define KEYS_MAX	32	/* a state's keys, the common ones in */
#define KEYS_RAW	512	/* the keys between Esc and h, written */
#define PANEL_TEXT_RAW	1024	/* a run of words between two cut marks */

static const struct panel_key	k_close = { "Esc", "close", "close screen", 0 };
static const struct panel_key	k_back = { "Esc", "back", "back one level", 0 };
static const struct panel_key	k_select = { "Up/Down", "select", "select row",
				    0 };
static const struct panel_key	k_lines = { "Up/Down", "scroll",
				    "scroll one line", 0 };
static const struct panel_key	k_page = { "PgUp/PgDn", "scroll",
				    "scroll one page", 0 };
static const struct panel_key	k_rows = { "PgUp/PgDn", "scroll",
				    "move selection one page", 0 };
static const struct panel_key	k_cut = { "Left/Right", NULL,
				    "scroll keys line", 0 };
static const struct panel_key	k_help = { PANEL_HELP_KEY, PANEL_HELP_LABEL,
				    "show this page", 0 };

/* Whether a screen's own key acts in state: typed input's apart. */
static bool
key_acts(const struct panel_key *key, int state)
{
	return ((state & key->when) == key->when &&
	    (key->when & PANEL_S_PROMPT) == (state & PANEL_S_PROMPT));
}

/*
 * add onto key[*n] for the help page, acts whether it acts in the state
 * now: a key once in each mode, typed input's and the rest, the one of
 * its name that acts, else the first.
 */
static void
help_add(const struct panel_key **key, bool *acting, int *n,
    const struct panel_key *add, bool acts)
{
	int	j;

	for (j = 0; j < *n; j++)
		if (strcmp(key[j]->key, add->key) == 0 &&
		    (key[j]->when & PANEL_S_PROMPT) == (add->when &
		    PANEL_S_PROMPT)) {
			if (!acting[j] && acts) {
				key[j] = add;
				acting[j] = true;
			}
			return;
		}
	key[*n] = add;
	acting[(*n)++] = acts;
}

/*
 * The keys in the keys line's order into key: Esc first, Up/Down,
 * PgUp/PgDn, the screen's own, h last.  For the keys line, those that act
 * in state, typed input's its own alone; for the help page (help), every
 * key of the states k can be in, each name once, as it acts in state
 * (help_add), and Left/Right before h with cut.  Their count.
 */
static int
keys_all(const struct panel_keys *k, int state, bool help, bool cut,
    const struct panel_key **key)
{
	bool	acting[KEYS_MAX];
	bool	typing = (state & PANEL_S_PROMPT) != 0;
	int	i, n = 0, s = help ? k->states : state;

	if (help || !typing) {
		key[n] = state & PANEL_S_BACK ? &k_back : &k_close;
		acting[n++] = !typing;
		if (s & PANEL_S_ROWS)
			key[n] = &k_select;
		else if (s & PANEL_S_SCROLLS)
			key[n] = &k_lines;
		if (s & (PANEL_S_ROWS | PANEL_S_SCROLLS))
			acting[n++] = true;
		if (s & PANEL_S_SCROLLS) {
			key[n] = s & PANEL_S_ROWS ? &k_rows : &k_page;
			acting[n++] = true;
		}
	}
	for (i = 0; i < k->n && n < KEYS_MAX - 2; i++)
		if (help)
			help_add(key, acting, &n, &k->key[i],
			    key_acts(&k->key[i], state));
		else if (key_acts(&k->key[i], state))
			key[n++] = &k->key[i];
	if (help && cut)
		key[n++] = &k_cut;
	if (help || !typing)
		key[n++] = &k_help;
	return (n);
}

static int
key_w(const struct panel_key *key)
{
	return ((int)(strlen(key->key) + 1 + strlen(key->label)));
}

/* The columns of keys lo..hi - 1, a SEP apart. */
static int
keys_w(const struct panel_key **key, int lo, int hi)
{
	int	i, w = 0;

	for (i = lo; i < hi; i++)
		w += (i > lo ? SEP_W : 0) + key_w(key[i]);
	return (w);
}

/*
 * The last of the keys lo..hi - 1 shown from first in room: as many as
 * fit, with "<" before them past lo and ">" after while one is still to
 * come; first - 1 when none does.
 */
static int
keys_fit(const struct panel_key **key, int lo, int hi, int first, int room)
{
	int	i, at = first > lo ? 1 + SEP_W : 0;

	for (i = first; i < hi; i++) {
		at += (i > first ? SEP_W : 0) + key_w(key[i]);
		if (at + (i < hi - 1 ? SEP_W + 1 : 0) > room)
			break;
	}
	return (i - 1);
}

/* The columns s takes: its bytes but UTF-8's continuations. */
static int
cols_of(const char *s)
{
	int	n = 0;

	for (; *s != '\0'; s++)
		n += ((unsigned char)*s & 0xc0) != 0x80;
	return (n);
}

/* Words onto raw at *at, a SEP after the first. */
static void
keys_put(char *raw, size_t len, size_t *at, const char *a, const char *b)
{
	if (*at >= len)
		return;
	*at += (size_t)snprintf(raw + *at, len - *at, "%s%s%s%s",
	    *at > 0 ? SEP : "", a, b != NULL ? " " : "", b != NULL ? b : "");
}

/*
 * The keys lo..hi - 1 from first'th that fit in room, with their marks
 * (more the right one), onto mid.  None fits: the first, its label cut,
 * or its name alone; the marks alone only when its name does not fit
 * either, and none if they do not.  *first is clamped to the keys there
 * are.  The last shown.
 */
static int
keys_mid(char *mid, size_t len, const struct panel_key **key, int lo,
    int hi, int room, const char *more, int *first)
{
	char	part[KEYS_RAW];
	size_t	at = 0;
	int	i, last, cut;

	mid[0] = '\0';
	if (*first > hi - lo - 1)
		*first = hi - lo - 1;
	if (*first < 0)
		*first = 0;
	if (hi <= lo)		/* Esc and h alone: none between */
		return (hi - 1);
	/* Wider now: back while the rest still fits. */
	while (*first > 0 && keys_fit(key, lo, hi, lo + *first - 1, room) ==
	    hi - 1)
		(*first)--;
	last = keys_fit(key, lo, hi, lo + *first, room);

	if (*first > 0)
		keys_put(mid, len, &at, LEFT, NULL);
	if (last < lo + *first) {
		i = lo + *first;
		cut = room - (*first > 0 ? 1 + SEP_W : 0) -
		    (i < hi - 1 ? SEP_W + 1 : 0) - (int)strlen(key[i]->key) - 1;
		if (cut >= 2) {
			(void)snprintf(part, sizeof(part), "%.*s" PANEL_CUT,
			    cut - 1, key[i]->label);
			keys_put(mid, len, &at, key[i]->key, part);
			last = i;
		} else if (cut >= -1) {
			keys_put(mid, len, &at, key[i]->key, NULL);
			last = i;
		}
	} else
		for (i = lo + *first; i <= last; i++)
			keys_put(mid, len, &at, key[i]->key, key[i]->label);
	if (last < hi - 1)
		keys_put(mid, len, &at, more, NULL);
	if (cols_of(mid) > room)
		mid[0] = '\0';
	return (last);
}

/*
 * key[0..n - 1] as a keys line into raw, at most width columns: key[0]
 * pinned first with head, key[n - 1] last with tail, the keys between
 * from the first'th (keys_mid).  Too narrow for the pinned: the first's
 * label goes, then the first; never the last, but its label when it
 * alone is too wide, and its name cut when that is.  more marks keys
 * still to the right: ">" where Right scrolls them, else PANEL_CUT.  The
 * keys still to the right: 0 none.
 */
static int
keys_line(char *raw, size_t len, const struct panel_key **key, int n,
    bool head, bool tail, const char *more, int width, int *first)
{
	char	mid[KEYS_RAW];
	size_t	at = 0;
	int	i, lo, hi, room, last, escw, hw;
	bool	short_tail;

	raw[0] = '\0';
	if (keys_w(key, 0, n) <= width) {
		*first = 0;
		for (i = 0; i < n; i++)
			keys_put(raw, len, &at, key[i]->key, key[i]->label);
		return (0);
	}
	lo = head && n >= 1 + tail ? 1 : 0;
	hi = tail && n >= 1 + lo ? n - 1 : n;
	escw = lo == 1 ? key_w(key[0]) : 0;
	/* The last alone too wide: its name alone. */
	short_tail = hi < n && key_w(key[n - 1]) > width;
	hw = hi == n ? 0 : (short_tail ? (int)strlen(key[n - 1]->key) :
	    key_w(key[n - 1])) + SEP_W;
	if (lo == 1 && escw + hw > width)
		escw = (int)strlen(key[0]->key);
	if (lo == 1 && escw + hw > width)
		escw = -SEP_W;
	room = width - (lo == 1 ? escw + SEP_W : 0) - hw;
	last = keys_mid(mid, sizeof(mid), key, lo, hi, room, more, first);
	if (lo == 1 && escw > 0)
		keys_put(raw, len, &at, key[0]->key, escw > (int)strlen(
		    key[0]->key) ? key[0]->label : NULL);
	if (mid[0] != '\0')
		keys_put(raw, len, &at, mid, NULL);
	if (hi < n)
		keys_put(raw, len, &at, key[n - 1]->key, short_tail ? NULL :
		    key[n - 1]->label);
	/* Its name alone still too wide: cut, as any line. */
	if (cols_of(raw) > width)
		panel_cut(raw, len, width);
	return (hi - 1 - last);
}

int
panel_keys_line(char *raw, size_t len, const struct panel_keys *k,
    int state, int width, int *first)
{
	const struct panel_key	*key[KEYS_MAX];
	bool			 pin;
	int			 n;

	n = keys_all(k, state, false, false, key);
	/* Esc and h pinned at the ends; typed input's keys all scroll. */
	pin = !(state & PANEL_S_PROMPT) && n >= 2;
	return (keys_line(raw, len, key, n, pin, pin, RIGHT, width, first));
}

#define HELP_ROW	"  %-12s %s"

int
panel_help_line(char *raw, size_t len, const struct panel_keys *k,
    int state, int width, int idx)
{
	const struct panel_key	*key[KEYS_MAX];
	int			 n;

	n = keys_all(k, state, false, false, key);
	n = keys_all(k, state, true, keys_w(key, 0, n) > width, key);
	raw[0] = '\0';
	if (idx == 0)
		(void)snprintf(raw, len, HELP_ROW, "Key", "Action");
	else if (idx <= n)
		(void)snprintf(raw, len, HELP_ROW, key[idx - 1]->key,
		    key[idx - 1]->help);
	else if (idx > n + 1 && idx - n - 2 < k->nnote)
		(void)snprintf(raw, len, "  %s", k->note[idx - n - 2]);
	return (1 + n + (k->nnote > 0 ? 1 + k->nnote : 0));
}

int
panel_step(int n, int d, int most)
{
	n += d;
	if (n > most)
		n = most;
	return (n > 0 ? n : 0);
}

/*
 * The bytes and columns of the character at s, as drawn: an escape
 * safe_text wrote (every backslash starts one) four columns, a UTF-8
 * character, PANEL_CUT, one.
 */
static size_t
char_at(const char *s, int *cols)
{
	unsigned char	c = (unsigned char)s[0];
	size_t		n = 1;

	*cols = 1;
	if (c == '\\' && s[1] != '\0' && s[2] != '\0' && s[3] != '\0') {
		*cols = 4;
		return (4);
	}
	if (c >= 0xc0)
		n = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
	while (n > 1 && ((unsigned char)s[n - 1] & 0xc0) != 0x80)
		n--;
	return (n);
}

void
panel_cut(char *s, size_t len, int width)
{
	size_t	at = 0, n;
	int	col = 0, w;

	if (width < 1 || cols_of(s) <= width || len < sizeof(PANEL_CUT))
		return;
	/* Whole characters, never into an escape, to width - 1. */
	while (s[at] != '\0') {
		n = char_at(s + at, &w);
		if (col + w > width - 1 || at + n > len - sizeof(PANEL_CUT))
			break;
		col += w;
		at += n;
	}
	s[at] = '\0';
	(void)strlcat(s, PANEL_CUT, len);
}

void
panel_text(char *out, size_t len, const char *raw, int width)
{
	char		 seg[PANEL_TEXT_RAW];
	const char	*p = raw, *c;
	size_t		 n, at = 0;

	if (len == 0)
		return;
	out[0] = '\0';
	while (*p != '\0' && at < len - 1) {
		c = strstr(p, PANEL_CUT);
		n = c != NULL ? (size_t)(c - p) : strlen(p);
		if (n >= sizeof(seg))
			n = sizeof(seg) - 1;
		memcpy(seg, p, n);
		seg[n] = '\0';
		(void)safe_text(out + at, len - at, seg);
		at = strlen(out);
		if (c == NULL)
			break;
		(void)strlcat(out, PANEL_CUT, len);
		at = strlen(out);
		p = c + sizeof(PANEL_CUT) - 1;
	}
	panel_cut(out, len, width);
}

void
panel_help_keys(char *raw, size_t len, int state, int width)
{
	const struct panel_key	*key[3] = { &k_back, &k_lines, &k_page };
	int			 first = 0;

	/* No Left/Right here: keys past the width cut, no ">". */
	(void)keys_line(raw, len, key, state & PANEL_S_SCROLLS ? 3 : 1, true,
	    false, PANEL_CUT, width, &first);
}

void
panel_title_right(char *raw, size_t len, int alerts, const char *world,
    const char *clock)
{
	char	a[32] = "", w[96] = "";

	if (alerts > 0)
		(void)snprintf(a, sizeof(a), "%d alert%s waiting   ", alerts,
		    alerts == 1 ? "" : "s");
	if (world[0] != '\0')
		(void)snprintf(w, sizeof(w), "world %.64s   ", world);
	(void)snprintf(raw, len, "%s%s%s ", a, w, clock);
}

/* Whether p is Enter's: its key, or a field, which takes the letters. */
static bool
popup_enter(const struct panel_popup *p)
{
	return (p->field != NULL ||
	    (p->key != NULL && strcmp(p->key, "Enter") == 0));
}

void
panel_prompt(char *raw, size_t len, const char *label, const char *typed)
{
	(void)snprintf(raw, len, "  %s: %s_", label, typed);
}

int
panel_status_in(char *raw, size_t len, int indent, const char *label,
    const char *value)
{
	if (value == NULL)
		return (snprintf(raw, len, "%*s%s", indent, "", label));
	return (snprintf(raw, len, "%*s%-*s  %s", indent, "", PANEL_STATUS_W,
	    label, value));
}

int
panel_status(char *raw, size_t len, const char *label, const char *value)
{
	return (panel_status_in(raw, len, PANEL_STATUS_IN, label, value));
}

void
panel_popup_keys(char *raw, size_t len, const struct panel_popup *p,
    int width)
{
	static const struct panel_key	 k_cancel = { "Esc", "cancel", NULL,
					    0 };
	struct panel_key		 own[1 + PANEL_POPUP_PICKS];
	const struct panel_key		*key[2 + PANEL_POPUP_PICKS];
	bool				 enter = popup_enter(p);
	int				 i, n = 0, first = 0;

	/* Its answer first, pinned; the picks; Esc last, never cut. */
	if (p->key != NULL || enter) {
		own[n].key = enter ? "Enter" : p->key;
		own[n].label = p->label;
		key[n] = &own[n];
		n++;
	}
	for (i = 0; p->field == NULL && i < PANEL_POPUP_PICKS &&
	    p->pick[i].key != NULL; i++, n++) {
		own[n].key = p->pick[i].key;
		own[n].label = p->pick[i].label;
		key[n] = &own[n];
	}
	key[n++] = &k_cancel;
	/* No Left/Right in a popup: Right cancels a y popup. */
	(void)keys_line(raw, len, key, n, p->key != NULL || enter, true,
	    PANEL_CUT, width, &first);
}

/*
 * A popup's lines before they are a box, each with its rank: the lowest
 * kept first when the rows are short.
 */
#define DRAFT_LINES	64
enum { RANK_KEYS, RANK_ASK, RANK_FIELD, RANK_CAUTION, RANK_BODY, RANK_GAP,
    RANKS };

struct box_draft {
	int	n;
	int	rank[DRAFT_LINES];
	char	line[DRAFT_LINES][PANEL_BOX_COLS + 1];
};

/* A line of d's words, "" blank, of rank; full, the rest dropped. */
static void
box_add(struct box_draft *d, int rank, const char *words)
{
	if (d->n >= DRAFT_LINES)
		return;
	d->rank[d->n] = rank;
	(void)strlcpy(d->line[d->n++], words, sizeof(d->line[0]));
}

/* The columns n bytes of s take as panel_put draws them (panel_text). */
static int
disp_w(const char *s, size_t n)
{
	char	raw[4 * PANEL_BOX_COLS], esc[16 * PANEL_BOX_COLS];

	if (n >= sizeof(raw))
		n = sizeof(raw) - 1;
	memcpy(raw, s, n);
	raw[n] = '\0';
	panel_text(esc, sizeof(esc), raw, INT_MAX);
	return (cols_of(esc));
}

/*
 * words, after a label ("" none), onto b: as they are when they fit, else
 * wrapped to iw columns a space apart, a word longer than a line on the
 * lines after.
 */
static void
box_wrap(struct box_draft *d, int rank, const char *label, const char *words,
    int iw)
{
	char		 all[4 * PANEL_BOX_COLS], line[PANEL_BOX_COLS + 1];
	const char	*p, *sp;
	size_t		 at = 0, w;
	int		 aw = 0, room;

	(void)snprintf(all, sizeof(all), "%s%s", label, words);
	if (disp_w(all, strlen(all)) <= iw) {	/* its own spaces kept */
		box_add(d, rank, all);
		return;
	}
	for (p = all; *p == ' '; p++)
		;
	line[0] = '\0';
	while (*p != '\0') {
		if ((sp = strchr(p, ' ')) == NULL)
			sp = p + strlen(p);
		w = (size_t)(sp - p);
		if (at > 0 && aw + 1 + disp_w(p, w) > iw) {
			box_add(d, rank, line);
			at = 0;
			aw = 0;
		}
		/* Longer than a line: the rest of it on the next. */
		room = iw - (at > 0 ? aw + 1 : 0);
		while (w > 1 && disp_w(p, w) > room)
			w--;
		if (w < (size_t)(sp - p))
			sp = p + w;
		at += (size_t)snprintf(line + at, sizeof(line) - at, "%s%.*s",
		    at > 0 ? " " : "", (int)w, p);
		aw += (aw > 0 ? 1 : 0) + disp_w(p, w);
		for (p = sp; *p == ' '; p++)
			;
	}
	if (at > 0)
		box_add(d, rank, line);
}

/* A box's line into out: words, pad spaces after them, edges round. */
static void
box_edge(char *out, size_t len, const char *words, int pad, bool edges)
{
	(void)strlcpy(out, edges ? "|  " : "", len);
	(void)strlcat(out, words, len);
	while (pad-- > 0)
		(void)strlcat(out, " ", len);
	if (edges)
		(void)strlcat(out, "  |", len);
}

void
panel_popup_box(struct panel_box *b, const struct panel_popup *p, int cols,
    int rows)
{
	struct box_draft	 d, t;
	char			 keys[PANEL_BOX_COLS + 1];
	char			 edge[PANEL_BOX_COLS + 1];
	int			 i, iw, w, lw, edges, room, cut, k, n;

	if (cols > PANEL_BOX_COLS)
		cols = PANEL_BOX_COLS;
	if (rows > PANEL_BOX_LINES)
		rows = PANEL_BOX_LINES;
	if (rows < 1)
		rows = 1;
	iw = cols - 6 > 1 ? cols - 6 : 1;	/* "|  " and "  |" */

	/*
	 * Its tail first, CAUTION, the field and keys, so a draft full of
	 * its head never drops it.  A blank line between two groups.
	 */
	t.n = 0;
	if (p->caution != NULL) {
		box_add(&t, RANK_GAP, "");
		box_wrap(&t, RANK_CAUTION, "CAUTION: ", p->caution, iw);
	}
	if (p->field != NULL) {
		box_add(&t, RANK_GAP, "");
		box_wrap(&t, RANK_FIELD, "", p->field, iw);
	}
	box_add(&t, RANK_GAP, "");
	panel_popup_keys(keys, sizeof(keys), p, INT_MAX);
	box_wrap(&t, RANK_KEYS, "", keys, iw);
	box_add(&t, RANK_GAP, "");
	d.n = 0;
	box_add(&d, RANK_GAP, "");
	box_wrap(&d, RANK_ASK, "", p->ask, iw);
	if (p->body[0] != NULL)
		box_add(&d, RANK_GAP, "");
	for (i = 0; i < PANEL_POPUP_BODY && p->body[i] != NULL; i++)
		box_wrap(&d, RANK_BODY, "", p->body[i], iw);
	if (d.n > DRAFT_LINES - t.n)
		d.n = DRAFT_LINES - t.n;
	for (i = 0; i < t.n; i++)
		box_add(&d, t.rank[i], t.line[i]);

	/*
	 * Its rows: its edges and every line when they fit; short, the
	 * lines of the lowest ranks, the rest of the next rank's first in
	 * what is left, and no edges under 3 rows.  Never more than rows,
	 * so it never covers the keys line.
	 */
	edges = rows >= 3;
	room = rows - (edges ? 2 : 0);
	for (cut = 0, n = 0; cut < RANKS; cut++) {
		for (k = 0, i = 0; i < d.n; i++)
			k += d.rank[i] <= cut;
		if (k > room)
			break;
		n = k;
	}
	b->n = edges;
	for (i = 0; i < d.n; i++) {
		if (d.rank[i] > cut || (d.rank[i] == cut && n >= room))
			continue;
		if (d.rank[i] == cut)
			n++;
		(void)strlcpy(b->line[b->n++], d.line[i], sizeof(b->line[0]));
	}

	/* Every line as wide as its widest, drawn; its edges round them. */
	for (w = 0, i = edges; i < b->n; i++)
		if ((lw = disp_w(b->line[i], strlen(b->line[i]))) > w)
			w = lw;
	if (w > PANEL_BOX_COLS - 6)
		w = PANEL_BOX_COLS - 6;
	for (i = edges; i < b->n; i++) {
		lw = disp_w(b->line[i], strlen(b->line[i]));
		(void)strlcpy(keys, b->line[i], sizeof(keys));
		box_edge(b->line[i], sizeof(b->line[0]), keys, lw < w ?
		    w - lw : 0, edges);
	}
	b->w = edges ? w + 6 : w;
	if (!edges)
		return;
	memset(edge, '-', (size_t)w + 4);
	edge[w + 4] = '\0';
	(void)snprintf(b->line[0], sizeof(b->line[0]), "+%.*s+",
	    PANEL_BOX_COLS - 2, edge);
	(void)snprintf(b->line[b->n++], sizeof(b->line[0]), "+%.*s+",
	    PANEL_BOX_COLS - 2, edge);
}

void
panel_box_at(const struct panel_box *b, int rows, int cols, int *row,
    int *col)
{
	*row = rows > b->n ? (rows - b->n) / 2 : 0;
	*col = cols > b->w ? (cols - b->w) / 2 : 0;
}

void
panel_popup_key(const struct panel_popup *p, xkb_keysym_t sym,
    const char *utf8, size_t len, enum key_trust trust)
{
	bool	enter = popup_enter(p);
	int	i;

	/* No picks while a field takes the letters. */
	for (i = 0; p->field == NULL && len == 1 && i < PANEL_POPUP_PICKS &&
	    p->pick[i].key != NULL; i++)
		if (utf8[0] == p->pick[i].key[0] && p->pick[i].key[1] == '\0') {
			p->answer(PANEL_PICK, p->pick[i].key, 1, trust, p->arg);
			return;
		}
	if ((p->key != NULL || enter) && (enter ? sym == XKB_KEY_Return ||
	    sym == XKB_KEY_KP_Enter : sym == XKB_KEY_y))
		p->answer(PANEL_YES, NULL, 0, trust, p->arg);
	else if (sym == XKB_KEY_Escape || !enter)
		p->answer(PANEL_CANCEL, NULL, 0, trust, p->arg);
	else if (p->field != NULL && sym == XKB_KEY_BackSpace)
		p->answer(PANEL_ERASE, NULL, 0, trust, p->arg);
	else if (p->field != NULL && len > 0 && (unsigned char)utf8[0] >= ' ' &&
	    utf8[0] != 0x7f)
		p->answer(PANEL_TYPED, utf8, len, trust, p->arg);
}
