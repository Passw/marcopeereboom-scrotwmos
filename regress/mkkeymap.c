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
 *
 * mkkeymap -- compile one keyboard layout to a self-contained xkb keymap.
 *
 * The installer knows the keyboard layout the operator chose (asked first),
 * so the dom0 UKI ships ONLY that layout, compiled once here into a keymap
 * string swm-wl loads at boot (xkb_keymap_new_from_string).  The compiled
 * keymap is a few tens of KB and needs no /usr/share/X11/xkb tree at runtime
 * -- that whole ~3MB data set stays on the build/install host, where this
 * runs against the host's libxkbcommon + xkeyboard-config.
 *
 * usage: mkkeymap [layout] [variant] [model] [options] > keymap.xkb
 *   layout defaults to "us"; the rules are evdev (the wlroots/libinput default).
 */
#include <xkbcommon/xkbcommon.h>

#include <err.h>
#include <stdio.h>
#include <stdlib.h>

int
main(int argc, char **argv)
{
	struct xkb_rule_names	 names;
	struct xkb_context	*ctx;
	struct xkb_keymap	*keymap;
	char			*str;

	names.rules = "evdev";
	names.model = argc > 3 && *argv[3] ? argv[3] : "pc105";
	names.layout = argc > 1 && *argv[1] ? argv[1] : "us";
	names.variant = argc > 2 && *argv[2] ? argv[2] : NULL;
	names.options = argc > 4 && *argv[4] ? argv[4] : NULL;

	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (ctx == NULL)
		errx(1, "xkb_context_new");
	keymap = xkb_keymap_new_from_names(ctx, &names,
	    XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap == NULL)
		errx(1, "xkb_keymap_new_from_names(layout=%s)", names.layout);
	str = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
	if (str == NULL)
		errx(1, "xkb_keymap_get_as_string");
	if (fputs(str, stdout) == EOF || fflush(stdout) != 0)
		err(1, "write");
	free(str);
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);
	return (0);
}
