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
 * Backend stubs for unit tests.
 *
 * libswm's config.o and keybind.o reference functions that live in
 * a backend (regions, autorun, and so on).  These stubs satisfy the
 * linker for test builds.  Keysym resolution is not stubbed: the tests
 * link the Wayland backend's own (bin/swm-wl/keysym.c), so a key name
 * resolves as the compositor resolves it.
 */

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"

/* Global context pointer (normally in backend main.c). */
struct swm_ctx	*ctx;

/* Config option stubs — all return success without doing anything. */
int
setconfregion(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
swm_started(void)
{
	return (0);	/* the configuration is applied once */
}

int
setconfsession(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

/*
 * libswm's backend functions in libswm's forms; a test that watches a
 * layer or the workspaces published sets the stub's pointer.
 */
void	(*stub_win_layer)(struct swm_win *);
void	(*stub_workspaces)(struct swm_screen *);

void
update_win_layer(struct swm_win *w)
{
	if (stub_win_layer != NULL)
		stub_win_layer(w);
}

bool
unmap_window(struct swm_win *w)
{
	(void)w;
	return (false);
}

void
draw_frame(struct swm_win *w)
{
	(void)w;
}

void
update_workspaces(struct swm_screen *s)
{
	if (stub_workspaces != NULL)
		stub_workspaces(s);
}

int
color_lookup(struct swm_screen *s, const char *name, struct swm_color *c)
{
	(void)s;
	return (color_name_lookup(name, c));
}

int
color_pixel(struct swm_screen *s, struct swm_color *c)
{
	(void)s;
	(void)c;
	return (0);
}

char *
spawn_color(struct swm_screen *s, int c)
{
	return (getcolorrgb(s, c, 0));
}

char *
spawn_font(void)
{
	char	*f;

	if ((f = strdup(bar_fonts)) == NULL)
		err(1, "spawn_font: strdup");
	return (f);
}
