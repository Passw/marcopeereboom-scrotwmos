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
 * wl_f10.h -- F10 power's words (wl_panel.c acts): its keys, l lock, s
 * sleep, r reboot, p power off; its one status line, the last sleep's;
 * the box r and p ask in.  No compositor in them (regress/test_fscreen.c
 * renders them as text).
 */

#ifndef SWM_WL_F10_H
#define SWM_WL_F10_H

#include "bin/swm-wl/wl_fscreen.h"

#include <stdbool.h>
#include <stddef.h>

extern const struct panel_keys	f10_keys;
#define F10_S_UNLOCKED	PANEL_S_OWN(0)	/* no lock up: l locks */
#define F10_S_POWER	PANEL_S_OWN(1)	/* the dom0's build: s, r, p act */

/*
 * The status line: "last sleep", then what woke the machine, a word from
 * last, the monitor's line of why the last sleep ended or was refused;
 * last itself, its parentheses made commas, when the word is not known;
 * "none since boot" for "".
 */
void	f10_status(char *raw, size_t len, const char *last);

/* r or p: the box, its words in its own buffers. */
struct f10_end {
	bool			reboot;		/* r; else p */
	char			ask[32];
	char			cost[48];
	struct panel_popup	p;
};

/* e's words for a reboot or a power off with n sessions running. */
void	f10_end_confirm(struct f10_end *e, bool reboot, int n);

#endif
