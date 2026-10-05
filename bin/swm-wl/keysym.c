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
 * Keysym resolution for the Wayland backend, on its own so that what
 * loads a configuration without the compositor (regress: conf_check,
 * test_libswm) resolves a key name exactly as swm-wl does.
 *
 * Uses xkb_keysym_from_name() which handles all standard X11 keysym
 * names (Return, Tab, F1, j, space, etc.) — the same namespace as
 * XStringToKeysym() but without Xlib.
 */

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"	/* get_string_keysym */

#include <stdint.h>

#include <xkbcommon/xkbcommon.h>

uint32_t
get_string_keysym(const char *name)
{
	xkb_keysym_t	sym;

	if (name == NULL || name[0] == '\0')
		return (SWM_NO_SYMBOL);

	sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
	if (sym == XKB_KEY_NoSymbol) {
		/* Try case-insensitive as fallback. */
		sym = xkb_keysym_from_name(name,
		    XKB_KEYSYM_CASE_INSENSITIVE);
	}

	if (sym == XKB_KEY_NoSymbol)
		return (SWM_NO_SYMBOL);

	return ((uint32_t)sym);
}

/*
 * The inverse, for F1's chords: xkb_keysym_get_name() gives the name's
 * length, or -1 for none; one that does not fit is refused, not cut.
 */
int
get_keysym_string(uint32_t ks, char *buf, size_t len)
{
	int	n;

	if (len == 0 || ks == SWM_NO_SYMBOL)
		return (-1);
	n = xkb_keysym_get_name((xkb_keysym_t)ks, buf, len);
	if (n <= 0 || (size_t)n >= len) {
		buf[0] = '\0';
		return (-1);
	}
	return (0);
}
