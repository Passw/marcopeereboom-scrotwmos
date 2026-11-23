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
 * keys_layout -- the keyboard layouts a password is typed in, one table
 * for every reader: the boot stub, which gets the firmware's keys as US;
 * the install stick's console; the check that a password can be typed
 * at the boot.  Generated from the same xkb compile as the keymaps swm-wl
 * loads (regress/mkkeymap -t, keys_layout_tab.h), so the lock reads the
 * layout as they do.  Freestanding: the stub links it too.
 */
#ifndef KEYS_LAYOUT_H
#define KEYS_LAYOUT_H

#include <stddef.h>

#include "lib/libkeys/keys.h"	/* KEYS_LAYOUT_NAME_MAX */

#define KEYS_LAYOUT_KEYS	128	/* evdev keycodes 0-127 */
#define KEYS_LAYOUT_LEVELS	4	/* plain, Shift, AltGr, Shift+AltGr */

struct keys_layout {
	const char	*name;
	/* Each key's Latin-1 character at each level; 0, none. */
	unsigned char	 key[KEYS_LAYOUT_LEVELS][KEYS_LAYOUT_KEYS];
};

/* The layout of the len bytes at name, or NULL. */
const struct keys_layout *keys_layout_find(const char *name, size_t len);
/* The i'th layout the table holds, NULL past the last. */
const struct keys_layout *keys_layout_at(int i);

/*
 * The character l types where the firmware, keying as US, says c: the
 * key and level US types c at, plain or Shift, then l's there.  0 for
 * one l does not type as printable ASCII (a dead key, past ASCII), or a
 * c US does not type.  l NULL: c.
 */
int	keys_layout_char(const struct keys_layout *l, int c);

/*
 * Whether the stub reads each byte of s in l: printable ASCII some key
 * types, plain or with Shift, that the firmware gives as US
 * (keys_layout_char).  Not AltGr, a dead key, nor a key US has not (the
 * ISO key's < on de).
 */
int	keys_layout_typeable(const struct keys_layout *l, const char *s);

#endif /* KEYS_LAYOUT_H */
