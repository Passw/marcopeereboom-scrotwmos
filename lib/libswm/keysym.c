/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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
 * A key's name and its keysym, for every backend and for what loads a
 * configuration without one (regress: conf_check, test_libswm), through
 * xkbcommon: the X11 keysym names (Return, Tab, F1, j, space) and
 * numbers, without Xlib.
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
