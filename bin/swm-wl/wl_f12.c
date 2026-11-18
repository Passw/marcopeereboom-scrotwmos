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
 * wl_f12.c -- F12 settings' rows and keys (wl_f12.h).
 */

#include "bin/swm-wl/wl_f12.h"
#include "bin/swm-wl/wl_gate.h"	/* panel_may_act */

#include <stdio.h>

#define F12_DELAY_STEP	50	/* ms */
#define F12_RATE_STEP	5	/* keys per second */

static const uint16_t	f12_cursors[] = { 16, 24, 32, 48 };

static const struct panel_key	f12_key[] = {
	{ "+", "increase", "increase selected setting; on/off: on, "
	    "acceleration: adaptive", PANEL_S_ROWS },
	{ "-", "decrease", "decrease selected setting; on/off: off, "
	    "acceleration: flat", PANEL_S_ROWS },
};

static const char *const	f12_note[] = {
	"A change saves at once.  Each world keeps its own settings.",
	"speed: -1.0 slow to 1.0 fast, in steps of 0.1",
	"cursor size: 16, 24, 32 or 48 px",
	"repeat delay: 100 to 2000 ms, in steps of 50",
	"repeat rate: 5 to 100 per second, in steps of 5",
	"also: = and keypad + / -",
};

const struct panel_keys	f12_keys = {
	f12_key, sizeof(f12_key) / sizeof(f12_key[0]),
	f12_note, sizeof(f12_note) / sizeof(f12_note[0]),
	PANEL_S_ROWS
};

static const char *const	f12_name[F12_ROWS] = {
	"speed", "acceleration", "natural scroll", "tap to click",
	"left-handed", "cursor size", "repeat delay", "repeat rate"
};

/* The first line of F12's own: past the failed save and its blank. */
static int
f12_top(bool msg)
{
	return (msg ? 3 : 1);
}

int
f12_sel_line(int sel, bool msg)
{
	return (f12_top(msg) + 1 + sel + (sel >= F12_POINTER ? 2 : 0));
}

static const char *
f12_on(uint8_t v)
{
	return (v == KEYS_SET_ON ? "on" : "off");
}

void
f12_line(char *raw, size_t len, int idx, const struct keys_settings *s,
    const char *msg)
{
	char	v[32], why[256];
	int	i, row;

	raw[0] = '\0';
	if (msg[0] != '\0' && idx == 1) {
		(void)snprintf(why, sizeof(why), "failed: %s", msg);
		(void)panel_status(raw, len, "save", why);
		return;
	}
	i = idx - f12_top(msg[0] != '\0');
	if (i == 0 || i == F12_POINTER + 2) {
		(void)snprintf(raw, len, "%s", i == 0 ? "POINTER" : "KEYBOARD");
		return;
	}
	row = i - 1 - (i > F12_POINTER + 2 ? 2 : 0);
	if (i < 0 || i == F12_POINTER + 1 || row >= F12_ROWS)
		return;
	switch (row) {
	case F12_SPEED:
		(void)snprintf(v, sizeof(v), "%+.1f", (s->speed - 11) / 10.0);
		break;
	case F12_PROFILE:
		(void)snprintf(v, sizeof(v), "%s", s->profile == KEYS_SET_FLAT ?
		    "flat" : "adaptive");
		break;
	case F12_NATURAL:
		(void)snprintf(v, sizeof(v), "%s", f12_on(s->natural));
		break;
	case F12_TAP:
		(void)snprintf(v, sizeof(v), "%s", f12_on(s->tap));
		break;
	case F12_LEFT:
		(void)snprintf(v, sizeof(v), "%s", f12_on(s->left));
		break;
	case F12_CURSOR:
		(void)snprintf(v, sizeof(v), "%u px", s->cursor);
		break;
	case F12_DELAY:
		(void)snprintf(v, sizeof(v), "%u ms", s->delay);
		break;
	default:
		(void)snprintf(v, sizeof(v), "%u per second", s->rate);
		break;
	}
	(void)panel_status(raw, len, f12_name[row], v);
}

void
f12_step(struct keys_settings *s, int row, int dir)
{
	size_t	i, n = sizeof(f12_cursors) / sizeof(f12_cursors[0]);
	uint8_t	on = dir > 0 ? KEYS_SET_ON : KEYS_SET_OFF;
	int	v;

	switch (row) {
	case F12_SPEED:
		v = s->speed + dir;
		s->speed = (uint8_t)(v < 1 ? 1 : v > KEYS_SET_SPEED_MAX ?
		    KEYS_SET_SPEED_MAX : v);
		break;
	case F12_PROFILE:
		s->profile = dir > 0 ? KEYS_SET_ADAPTIVE : KEYS_SET_FLAT;
		break;
	case F12_NATURAL:
		s->natural = on;
		break;
	case F12_TAP:
		s->tap = on;
		break;
	case F12_LEFT:
		s->left = on;
		break;
	case F12_CURSOR:
		/* The first size at or past it; down, the one before. */
		for (i = 0; i < n - 1 && f12_cursors[i] < s->cursor; i++)
			;
		if (dir < 0)
			i = i > 0 ? i - 1 : 0;
		else if (f12_cursors[i] == s->cursor && i < n - 1)
			i++;
		s->cursor = f12_cursors[i];
		break;
	case F12_DELAY:
		v = s->delay + dir * F12_DELAY_STEP;
		s->delay = (uint16_t)(v < KEYS_SET_DELAY_MIN ?
		    KEYS_SET_DELAY_MIN : v > KEYS_SET_DELAY_MAX ?
		    KEYS_SET_DELAY_MAX : v);
		break;
	default:
		v = s->rate + dir * F12_RATE_STEP;
		s->rate = (uint8_t)(v < F12_RATE_STEP ? F12_RATE_STEP :
		    v > KEYS_SET_RATE_MAX ? KEYS_SET_RATE_MAX : v);
		break;
	}
}

int
f12_change(struct keys_settings *s, int row, xkb_keysym_t sym,
    enum key_trust key, bool real, bool drawn)
{
	int	dir;

	/* = is + without Shift; the keypad's + and - the same. */
	if (sym == XKB_KEY_plus || sym == XKB_KEY_equal ||
	    sym == XKB_KEY_KP_Add)
		dir = 1;
	else if (sym == XKB_KEY_minus || sym == XKB_KEY_KP_Subtract)
		dir = -1;
	else
		return (F12_NONE);
	if (!panel_may_act(key, KEY_REAL, real, drawn))
		return (F12_REFUSED);
	f12_step(s, row, dir);
	return (F12_CHANGED);
}
