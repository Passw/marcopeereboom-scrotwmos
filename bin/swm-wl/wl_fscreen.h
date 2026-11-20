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
 * wl_fscreen.h -- what every F screen shares (wl_panel.c draws it): the
 * keys line at the foot, the help page, the confirm box.  A screen says
 * its keys once, in a struct panel_keys; the keys line and the help page
 * are both made from it, so they cannot disagree.  No compositor in it
 * (regress/test_fscreen.c renders it as text).
 *
 * The screen tells the helper its state now (PANEL_*: a drill-down, rows
 * to select, a body that scrolls, typed input); the helper picks the
 * common keys that act in it, in one order on every screen: Esc close or
 * Esc back; Up/Down select with rows, Up/Down scroll with none but a body
 * that scrolls; PgUp/PgDn scroll while it scrolls.  Then the screen's own
 * keys, most used first, each only in the state it needs (its when), then
 * h help.  Too many for the width: Esc and h stay at the ends, and
 * Left/Right scroll the keys between them; a "<" after Esc or a ">"
 * before h marks the side that has more.  No screen binds Left/Right to
 * anything else.  While a screen takes typed input (PANEL_S_PROMPT) the
 * line has that mode's keys alone, those whose when has PANEL_S_PROMPT,
 * and no other key shows; the prompt is on the body's last row, never on
 * the keys line.  The help page lists every key the screen has, in every
 * state it can be in (its states), each key once in each mode, typed
 * input's and the rest, as it acts now: Esc "close screen" at the top,
 * "back one level" below it, and typed input's Esc on its own row.
 *
 * A destructive act's key is always d, never Delete or Backspace: its
 * label "delete" when data is gone after it, "remove" when nothing is
 * erased, "stop" when a running thing stops; a popup (panel_popup_box)
 * asks first.
 *
 * Screen text has no parentheses: one plain word, "8 threads", "vmx".
 *
 * Rows: PANEL_DRILL first marks a row Enter drills down from; the
 * selected row is drawn inverse (wl_panel.c's panel_sel_line), never
 * marked in its words.  A line too long for its width ends in PANEL_CUT
 * (panel_cut).  The body's bottom border holds a status string at its
 * right (wl_panel.c's panel_foot): "more below", or a screen's own.
 */

#ifndef SWM_WL_FSCREEN_H
#define SWM_WL_FSCREEN_H

#include "bin/swm-wl/wl_gate.h"	/* enum key_trust */

#include <stddef.h>

#include <xkbcommon/xkbcommon.h>	/* xkb_keysym_t, XKB_KEY_* */

/* The help page's key, in one place: on every keys line, last. */
#define PANEL_HELP_KEY		"h"
#define PANEL_HELP_LABEL	"help"

/* A screen's state now: the keys that act in it. */
#define PANEL_S_BACK	0x01	/* a drill-down: "Esc back", not "Esc close" */
#define PANEL_S_ROWS	0x02	/* rows to select: "Up/Down select" */
#define PANEL_S_SCROLLS	0x04	/* the body has more than it shows */
#define PANEL_S_PROMPT	0x08	/* typed input: its own keys alone, no h */
#define PANEL_S_OWN(n)	(0x100 << (n))	/* a screen's own, its keys' when */

#define PANEL_DRILL	'>'		/* a row's first column: Enter opens */
#define PANEL_CUT	"\xe2\x80\xa6"	/* U+2026, a line cut short */

/* One of a screen's own keys. */
struct panel_key {
	const char	*key;	/* its name: "d", "Enter" */
	const char	*label;	/* the keys line's: one short action */
	const char	*help;	/* the help page's: what it does */
	int		 when;	/* the PANEL_S_* it acts in, all of them;
				 * 0 any but typed input; with
				 * PANEL_S_PROMPT, typed input's alone */
};

/* A screen's own keys, most used first, and its help page's notes. */
struct panel_keys {
	const struct panel_key	*key;
	int			 n;
	const char *const	*note;	/* under the keys, a line each */
	int			 nnote;
	int			 states;	/* the PANEL_S_* it can be in */
};

/*
 * The keys line of k in state into raw, at most width columns: Esc first,
 * h last, and the keys between them from the first'th (Left/Right move
 * it).  *first is clamped to the keys there are.  No key between fits:
 * the next one with its label cut, or its name alone; the marks alone
 * only when its name does not fit.  Esc and h do not fit: Esc's label
 * goes, then Esc, never h.  The keys still to the right, for Right: 0 none.
 */
int	panel_keys_line(char *raw, size_t len, const struct panel_keys *k,
	    int state, int width, int *first);
/*
 * Line idx of k's help page into raw ("" past it and between): a header,
 * every key k has in its states, Esc as it acts in state, Left/Right
 * when state's keys line is cut at width, then a blank line and k's
 * notes.  Its lines.
 */
int	panel_help_line(char *raw, size_t len, const struct panel_keys *k,
	    int state, int width, int idx);
/* A selection or a scroll n moved by d, held to 0..most. */
int	panel_step(int n, int d, int most);
/*
 * s, drawn text (panel_text's), cut to width columns, its last PANEL_CUT,
 * when longer; whole characters, never inside a \xNN escape.
 */
void	panel_cut(char *s, size_t len, int width);
/*
 * raw as panel_put draws it into out: through safe_text, every byte but
 * PANEL_CUT's, which is a cut mark and passes as itself; then cut to
 * width columns.
 */
void	panel_text(char *out, size_t len, const char *raw, int width);
/*
 * The help page's own keys line, at most width columns (as
 * panel_keys_line, but keys past it cut, no ">"): Esc back, the scroll
 * keys when it does.
 */
void	panel_help_keys(char *raw, size_t len, int state, int width);
/*
 * The title bar's right end: the alerts waiting when there are any, the
 * world open when one is ("" none: dom0's own), the clock.
 */
void	panel_title_right(char *raw, size_t len, int alerts,
	    const char *world, const char *clock);
/*
 * The prompt row of a screen taking typed input (PANEL_S_PROMPT): label,
 * then what is typed and a cursor, on the body's last row, alone.
 */
void	panel_prompt(char *raw, size_t len, const char *label,
	    const char *typed);
/*
 * A status line: label, then value at PANEL_STATUS_COL on every screen
 * while the label fits PANEL_STATUS_W, the longest label; two spaces
 * after a longer one.  value NULL: the label alone.  snprintf's count.
 * panel_status_in: indent spaces before the label, not PANEL_STATUS_IN,
 * for a line its caller indents itself.
 */
#define PANEL_STATUS_IN		2	/* a body line's first cell */
#define PANEL_STATUS_W		14	/* "natural scroll" */
#define PANEL_STATUS_COL	(PANEL_STATUS_IN + PANEL_STATUS_W + 2)
int	panel_status(char *raw, size_t len, const char *label,
	    const char *value);
int	panel_status_in(char *raw, size_t len, int indent, const char *label,
	    const char *value);

/*
 * A popup: every confirm and every typed-input box.  A box centred across
 * and down over the body, what is behind it dimmed: the question first,
 * then the body lines, "Label: value" facts a user cannot guess, a
 * CAUTION line for a hazard that is not obvious, a text field when it
 * takes typed input, read after the CAUTION, and the keys in the keys
 * line's words: "y <label>    Esc cancel", "Enter <label>    Esc
 * cancel"; with no Enter any other key cancels too.  A question with
 * more than one answer adds picks, one letter each: "o old points    a
 * all points    Esc cancel".  A popup with a field is Enter's, whatever
 * its key: the field takes the letters.
 * Its keys come back to the screen through answer alone (panel_popup_key).
 */
enum panel_answer {
	PANEL_YES,	/* y, or Enter */
	PANEL_CANCEL,	/* Esc; for y, any other key */
	PANEL_TYPED,	/* the field's: utf8 typed */
	PANEL_ERASE,	/* the field's: Backspace */
	PANEL_PICK,	/* a pick's key: utf8 is that key */
};

#define PANEL_POPUP_BODY	8
#define PANEL_POPUP_PICKS	4

/* One more answer of a popup: a one-letter key and its action. */
struct panel_pick {
	const char	*key;		/* "o"; NULL ends the picks */
	const char	*label;		/* "old points" */
};

struct panel_popup {
	const char	*ask;			/* "Stop session \"work\"?" */
	const char	*body[PANEL_POPUP_BODY];	/* NULL ends them */
	const char	*field;		/* the text field's words, its
					 * secret starred by the screen;
					 * NULL: no field */
	const char	*caution;	/* the data lost, after "CAUTION: " */
	const char	*key;		/* "y" or "Enter", or NULL: the picks
					 * alone */
	const char	*label;		/* its action, the keys line's word */
	struct panel_pick pick[PANEL_POPUP_PICKS];	/* more answers */
	void		(*answer)(enum panel_answer, const char *utf8,
			    size_t len, enum key_trust, void *arg);
	void		*arg;
};

#define PANEL_BOX_LINES	24
#define PANEL_BOX_COLS	80	/* the widest box, its edges in */

struct panel_box {
	int	n;	/* its lines */
	int	w;	/* its columns, every line that wide */
	char	line[PANEL_BOX_LINES][PANEL_BOX_COLS + 1];
};

/*
 * p as box b, at most cols wide and never more than rows high, so it
 * never covers the keys line; its words wrapped to fit as panel_put
 * draws them, escaped.  Short of rows it drops, in order: its blank
 * lines, its body, CAUTION, the field, then the question; its keys last,
 * and its edges under 3 rows.
 */
void	panel_popup_box(struct panel_box *b, const struct panel_popup *p,
	    int cols, int rows);
/*
 * p's keys at most width columns (as panel_keys_line, its answer and Esc
 * pinned, keys past it cut, no "<" or ">": Right cancels a y popup):
 * the box's last line, INT_MAX wide and wrapped, and the keys line's
 * while it is up.
 */
void	panel_popup_keys(char *raw, size_t len, const struct panel_popup *p,
	    int width);
/* Where b goes on a body of rows x cols: centred across and down. */
void	panel_box_at(const struct panel_box *b, int rows, int cols, int *row,
	    int *col);
/*
 * A key on p, to p's answer: a pick's letter PANEL_PICK, the letter as
 * utf8; y or Enter PANEL_YES; Esc, and with no Enter any other key,
 * PANEL_CANCEL; with a field, Backspace PANEL_ERASE and a printable utf8
 * PANEL_TYPED (no picks with a field); any other key nothing.  trust is
 * the key's, for answer to judge it by.
 */
void	panel_popup_key(const struct panel_popup *p, xkb_keysym_t sym,
	    const char *utf8, size_t len, enum key_trust trust);

#endif
