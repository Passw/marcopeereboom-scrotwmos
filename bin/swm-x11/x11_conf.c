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
 * Backend config handlers — these resolve the extern symbols that
 * libswm's configopt[] dispatch table references.
 *
 * Each function handles a config option that requires platform-specific
 * operations (region setup, autorun, etc.).  The color ops libswm asks
 * of the backend (a name, a pixel) are here too.
 *
 * Also contains conf_load() and scan_config() — file I/O that
 * doesn't belong in the pure library.
 */

#include "x11.h"

#include <ctype.h>
#include <limits.h>

/* cancel_key's keycode on this server (update_keycodes). */
uint32_t		cancel_keycode = 0;

/* --- Colors -------------------------------------------------------------- */

/*
 * x11_color_lookup: a color name from the server's database, as
 * spectrwm's parse_color() asks it: the color the screen's visual shows.
 */
int
x11_color_lookup(struct swm_screen *s, const char *name, struct swm_color *c)
{
	xcb_lookup_color_reply_t	*lcr;

	lcr = xcb_lookup_color_reply(conn, xcb_lookup_color(conn,
	    X11_SCREEN(s)->colormap, strlen(name), name), NULL);
	if (lcr == NULL)
		return (1);
	c->r = lcr->visual_red;
	c->g = lcr->visual_green;
	c->b = lcr->visual_blue;
	free(lcr);
	return (0);
}

/*
 * x11_color_pixel: the screen's pixel for a color, from spectrwm's
 * setscreencolor().  Only a TrueColor visual with bits beyond its RGB
 * has an alpha; on any other the color is opaque.
 */
int
x11_color_pixel(struct swm_screen *s, struct swm_color *c)
{
	struct x11_screen		*xs = X11_SCREEN(s);
	xcb_screen_t			*scr;
	xcb_visualtype_t		*vis;
	xcb_alloc_color_reply_t		*cr;
	uint32_t			 mask, r, g, b;
	int				 rgbdepth = 0;

	if ((scr = get_screen(s->idx)) == NULL ||
	    (vis = xcb_aux_find_visual_by_id(scr, xs->visual)) == NULL)
		return (1);

	/* Count RGB bits. */
	mask = vis->red_mask | vis->green_mask | vis->blue_mask;
	while (mask) {
		if (mask & 0x1)
			rgbdepth++;
		mask >>= 1;
	}

	if (vis->_class != XCB_VISUAL_CLASS_TRUE_COLOR || xs->depth <= rgbdepth)
		/* No extra bits for alpha. */
		c->a = 0xffff;

	if (vis->_class == XCB_VISUAL_CLASS_TRUE_COLOR) {
		/* Roll our own pixel, alpha premultiplied. */
		r = (uint32_t)(c->r * (double)c->a / 0xffff);
		g = (uint32_t)(c->g * (double)c->a / 0xffff);
		b = (uint32_t)(c->b * (double)c->a / 0xffff);

		/* Fit color values into pixel masks. */
#define FITMASK(cv, m)	((uint32_t)((double)(cv)/0xffff * (m)) & (m))
		c->pixel = FITMASK(r, vis->red_mask) |
		    FITMASK(g, vis->green_mask) |
		    FITMASK(b, vis->blue_mask);

		if (xs->depth > rgbdepth) {
			/* Assume extra bits are for alpha. */
			mask = ~(vis->red_mask | vis->green_mask |
			    vis->blue_mask);
			c->pixel |= FITMASK(c->a, mask);
		}
#undef FITMASK
		return (0);
	}

	/* Get pixel from server. */
	cr = xcb_alloc_color_reply(conn, xcb_alloc_color(conn, xs->colormap,
	    c->r, c->g, c->b), NULL);
	if (cr == NULL)
		return (1);
	c->pixel = cr->pixel;
	free(cr);
	return (0);
}

/* --- Backend config handlers --------------------------------------------- */

/*
 * setconfregion: handle region config option.
 */
int
setconfregion(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	unsigned int		x, y, w, h;
	int			sidx;
	xcb_screen_t		*screen;

	(void)selector;
	(void)flags;

	DNPRINTF(SWM_D_CONF, "%s\n", value);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (sscanf(value, "screen[%d]:%ux%u+%u+%u",
	    &sidx, &w, &h, &x, &y) != 5) {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	if (sidx < 1 || sidx > num_screens) {
		ALLOCSTR(emsg, "invalid screen index: %d", sidx);
		return (1);
	}
	sidx--;

	screen = get_screen(sidx);
	if (screen == NULL)
		errx(1, "ERROR: unable to get screen %d.", sidx);

	if (w < 1 || h < 1) {
		ALLOCSTR(emsg, "invalid size: %ux%u", w, h);
		return (1);
	}

	if (x > screen->width_in_pixels ||
	    y > screen->height_in_pixels ||
	    w + x > screen->width_in_pixels ||
	    h + y > screen->height_in_pixels) {
		ALLOCSTR(emsg, "geometry exceeds screen boundary: %ux%u+%u+%u",
		    w, h, x, y);
		return (1);
	}

	/* This config syntax carries no rotation; always use the default. */
	new_region(&screens[sidx].base, x, y, w, h, SWM_ROTATION_DEFAULT);

	return (0);
}

/*
 * Set at the start (main.c) and kept across restart(), which re-execs:
 * only the environment crosses an exec.  A reload in place finds it
 * set too.
 */
int
swm_started(void)
{
	return (getenv("SWM_STARTED") != NULL);
}

/*
 * An autorun's command, spectrwm's way: spawn() with the spawn_flags in
 * force, the workspace and pid stamped unless they say nospawnws.
 */
void
autorun_spawn(int ws_id, char **argv)
{
	struct pid_e	*p;
	union swm_arg	a;
	unsigned int	sf;
	pid_t		pid;

	sf = spawn_flags | SWM_SPAWN_CLOSE_FD;
	if (!(sf & SWM_SPAWN_NOSPAWNWS))
		sf |= SWM_SPAWN_WS | SWM_SPAWN_PID;

	memset(&a, 0, sizeof(a));
	a.argv = argv;
	if ((pid = fork()) == 0) {
		spawn(ws_id, &a, sf);
		/* NOTREACHED */
		_exit(1);
	}
	if (pid < 0) {
		warn("autorun: fork");
		return;
	}
	if (sf & SWM_SPAWN_PID) {
		if ((p = find_pid(pid)) == NULL) {
			if ((p = calloc(1, sizeof(*p))) == NULL)
				err(1, "autorun: calloc");
			TAILQ_INSERT_TAIL(&pidlist, p, entry);
		}
		p->pid = pid;
		p->ws = ws_id;
	}
}

/* --- get_string_keysym --------------------------------------------------- */

/*
 * get_string_keysym: resolve a keysym name string to a keysym value.
 *
 * This uses XStringToKeysym which requires Xlib — hence it lives
 * in the backend.
 */
uint32_t
get_string_keysym(const char *name)
{
	KeySym	ks;

	ks = XStringToKeysym(name);
	if (ks == NoSymbol)
		return (SWM_NO_SYMBOL);
	return ((uint32_t)ks);
}

/* The inverse, for the chords: XKeysymToString's name, or -1. */
int
get_keysym_string(uint32_t ks, char *buf, size_t len)
{
	const char	*s;

	if (len == 0 || ks == SWM_NO_SYMBOL ||
	    (s = XKeysymToString((KeySym)ks)) == NULL ||
	    strlcpy(buf, s, len) >= len) {
		if (len > 0)
			buf[0] = '\0';
		return (-1);
	}
	return (0);
}

/* Session config is Wayland-only; stub for X11 backend. */
int
setconfsession(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	static int	warned;

	if (!warned) {
		warned = 1;
		warnx("session_* options are ignored on the X11 backend");
	}
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}
