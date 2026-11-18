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
 * wl_f12.h -- F12 settings' rows and keys (doc/design-settings.md), with
 * no compositor in them: wl_panel.c draws them and takes the keys.
 *
 * The body: a failed save's line and a blank first, when there is one;
 * then POINTER and its six rows, a blank, KEYBOARD and its two.  + and -
 * step the selected row; Left/Right are the keys line's (wl_fscreen.h).
 */

#ifndef SWM_WL_F12_H
#define SWM_WL_F12_H

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libkeys/keys.h"		/* struct keys_settings */

#include <stdbool.h>
#include <stddef.h>

#define F12_SPEED	0
#define F12_PROFILE	1
#define F12_NATURAL	2
#define F12_TAP		3
#define F12_LEFT	4
#define F12_CURSOR	5
#define F12_DELAY	6
#define F12_RATE	7
#define F12_ROWS	8
#define F12_POINTER	6	/* the rows under POINTER, then KEYBOARD's */
/* The keys line, the failed save and its blank, two headers, a blank. */
#define F12_LINES	(1 + 2 + 2 + 1 + F12_ROWS)

/* F12's own keys: + and - on the selected row. */
extern const struct panel_keys	f12_keys;

/*
 * Line idx of F12 into raw ("" for none): s the values in force, sel the
 * row selected, msg a failed save's reason or "" for none.  Line 0 is the
 * keys line's, not F12's.
 */
void	f12_line(char *raw, size_t len, int idx, const struct keys_settings *s,
	    const char *msg);
/* Row sel's line, f12_line's: the one drawn inverse. */
int	f12_sel_line(int sel, bool msg);
/*
 * Row's value in s one step on, dir 1 (+) or -1 (-), in its range: an
 * on/off row on or off, acceleration adaptive or flat.
 */
void	f12_step(struct keys_settings *s, int row, int dir);

/* What f12_change did with a key. */
#define F12_NONE	0	/* not + or - (=, keypad): nothing */
#define F12_CHANGED	1	/* s stepped, to be saved */
#define F12_REFUSED	2	/* + or -, but not a real key on an F12 a
				 * real keyboard opened and drew */

/*
 * Key sym on row of s: + (or =, keypad +) steps it up, - (keypad -)
 * down (f12_step), only when panel_may_act lets key on an F12 opened by
 * a real keyboard (real) and drawn.
 */
int	f12_change(struct keys_settings *s, int row, xkb_keysym_t sym,
	    enum key_trust key, bool real, bool drawn);

#endif
