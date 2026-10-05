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
 * operations (XCB color allocation, region setup, autorun, etc.).
 *
 * Also contains conf_load() and scan_config() — file I/O that
 * doesn't belong in the pure library.
 */

#include "x11.h"

#include <ctype.h>
#include <limits.h>

/* Backend cancel key globals. */
uint32_t		cancel_key = 0xff1b;	/* XK_Escape */
uint32_t		cancel_keycode = 0;

/* --- Color helpers ------------------------------------------------------- */

/*
 * expand_component: replicate hex digits to fill 16 bits per X11 spec.
 *
 * The X11 color specification says components are scaled by replication:
 *   1 hex digit  (4 bits):  h    -> hhhh   (val * 0x1111)
 *   2 hex digits (8 bits):  hh   -> hhhh   (val | val << 8)
 *   3 hex digits (12 bits): hhh  -> hhhh   ((val << 4) | (val >> 8))
 *   4 hex digits (16 bits): hhhh -> hhhh   (val as-is)
 */
static uint16_t
expand_component(unsigned int val, int ndigits)
{
	switch (ndigits) {
	case 1:
		return ((uint16_t)(val * 0x1111));
	case 2:
		return ((uint16_t)(val | val << 8));
	case 3:
		return ((uint16_t)((val << 4) | (val >> 8)));
	case 4:
		return ((uint16_t)val);
	default:
		return (0);
	}
}

/*
 * count_hex_digits: count hex digits in str up to the next '/' or '\0'.
 */
static int
count_hex_digits(const char *str)
{
	int	n = 0;

	while (*str != '\0' && *str != '/') {
		if ((*str >= '0' && *str <= '9') ||
		    (*str >= 'a' && *str <= 'f') ||
		    (*str >= 'A' && *str <= 'F'))
			n++;
		else
			break;
		str++;
	}
	return (n);
}

/*
 * parse_rgba: parse "rgba:rr/gg/bb/aa" into components.
 * Returns 0 on success, 1 on failure.
 */
static int
parse_rgba(const char *rgba, uint16_t *rr, uint16_t *gg, uint16_t *bb,
    uint16_t *aa)
{
	const char	*p;
	unsigned int	r, g, b, a;
	int		nr, ng, nb, na;

	if (sscanf(rgba, "rgba:%x/%x/%x/%x", &r, &g, &b, &a) != 4)
		return (1);

	/* Count digits per component for proper expansion. */
	p = rgba + 5;	/* skip "rgba:" */
	nr = count_hex_digits(p);
	p += nr + 1;	/* skip digits + '/' */
	ng = count_hex_digits(p);
	p += ng + 1;
	nb = count_hex_digits(p);
	p += nb + 1;
	na = count_hex_digits(p);

	if (nr < 1 || nr > 4 || ng < 1 || ng > 4 ||
	    nb < 1 || nb > 4 || na < 1 || na > 4)
		return (1);

	*rr = expand_component(r, nr);
	*gg = expand_component(g, ng);
	*bb = expand_component(b, nb);
	*aa = expand_component(a, na);
	return (0);
}

/*
 * parse_rgb: parse "rgb:rr/gg/bb" or "#rrggbb" into components.
 * Returns 0 on success, 1 on failure.
 */
static int
parse_rgb(const char *rgb, uint16_t *rr, uint16_t *gg, uint16_t *bb)
{
	const char	*p;
	unsigned int	r, g, b;
	int		nr, ng, nb;

	if (sscanf(rgb, "rgb:%x/%x/%x", &r, &g, &b) != 3) {
		if (*rgb != '#' ||
		    sscanf(rgb + 1, "%02x%02x%02x", &r, &g, &b) != 3)
			return (1);
		/* "#rrggbb" is always 2 digits per component. */
		*rr = expand_component(r, 2);
		*gg = expand_component(g, 2);
		*bb = expand_component(b, 2);
		return (0);
	}

	/* Count digits per component for proper expansion. */
	p = rgb + 4;	/* skip "rgb:" */
	nr = count_hex_digits(p);
	p += nr + 1;	/* skip digits + '/' */
	ng = count_hex_digits(p);
	p += ng + 1;
	nb = count_hex_digits(p);

	if (nr < 1 || nr > 4 || ng < 1 || ng > 4 || nb < 1 || nb > 4)
		return (1);

	*rr = expand_component(r, nr);
	*gg = expand_component(g, ng);
	*bb = expand_component(b, nb);
	return (0);
}

/*
 * setscreencolor: allocate and set a color for a screen's color slot.
 *
 * Uses xcb_lookup_color() for named colors, matching spectrwm.
 */
void
setscreencolor(struct swm_screen *s, const char *val, int cidx, int index)
{
	struct x11_screen		*xs = X11_SCREEN(s);
	struct swm_color		*c;
	xcb_screen_t			*scr;
	xcb_visualtype_t		*vis;
	xcb_alloc_color_reply_t		*cr;
	xcb_lookup_color_reply_t	*lcr;
	uint32_t			mask;
	uint16_t			rr, gg, bb, aa;
	int				rgbdepth = 0;

	if ((c = calloc(1, sizeof(*c))) == NULL)
		err(1, "setscreencolor: calloc");

	/* Try rgba, then rgb, then named color via xcb_lookup_color. */
	aa = 0xffff;
	if (parse_rgba(val, &rr, &gg, &bb, &aa) != 0 &&
	    parse_rgb(val, &rr, &gg, &bb) != 0) {
		/* Named color — use xcb_lookup_color like spectrwm. */
		lcr = xcb_lookup_color_reply(conn, xcb_lookup_color(conn,
		    xs->colormap, strlen(val), val), NULL);
		if (lcr) {
			rr = lcr->exact_red;
			gg = lcr->exact_green;
			bb = lcr->exact_blue;
			free(lcr);
		} else {
			warnx("color '%s' not found", val);
			free(c);
			return;
		}
	}

	c->r = c->r_orig = rr;
	c->g = c->g_orig = gg;
	c->b = c->b_orig = bb;
	c->a = aa;
	c->manual = false;

	scr = get_screen(s->idx);
	vis = (scr != NULL) ?
	    xcb_aux_find_visual_by_id(scr, xs->visual) : NULL;

	if (vis != NULL) {
		/* Count RGB bits to detect alpha channel. */
		mask = vis->red_mask | vis->green_mask | vis->blue_mask;
		while (mask) {
			if (mask & 0x1)
				rgbdepth++;
			mask >>= 1;
		}

		if (xs->depth <= rgbdepth)
			c->a = 0xffff;
	}

	if (vis != NULL && vis->_class == XCB_VISUAL_CLASS_TRUE_COLOR) {
		/*
		 * Roll our own pixel — xcb_alloc_color doesn't set
		 * alpha bits for 32-bit ARGB visuals.
		 */

		/* Premultiply alpha. */
		c->r = (uint32_t)(c->r * (double)c->a / 0xffff);
		c->g = (uint32_t)(c->g * (double)c->a / 0xffff);
		c->b = (uint32_t)(c->b * (double)c->a / 0xffff);

#define FITMASK(cv, m)	((uint32_t)((double)(cv)/0xffff * (m)) & (m))
		c->pixel = FITMASK(c->r, vis->red_mask) |
		    FITMASK(c->g, vis->green_mask) |
		    FITMASK(c->b, vis->blue_mask);

		if (xs->depth > rgbdepth) {
			/* Extra bits are alpha. */
			mask = ~(vis->red_mask | vis->green_mask |
			    vis->blue_mask);
			c->pixel |= FITMASK(c->a, mask);
		}
#undef FITMASK
	} else {
		/* Non-TrueColor: get pixel from server. */
		cr = xcb_alloc_color_reply(conn,
		    xcb_alloc_color(conn, xs->colormap, rr, gg, bb), NULL);
		if (cr) {
			c->pixel = cr->pixel;
			free(cr);
		}
	}

#ifdef HAVE_XFT
	c->xft_color.pixel = c->pixel;
	c->xft_color.color.red = c->r;
	c->xft_color.color.green = c->g;
	c->xft_color.color.blue = c->b;
	c->xft_color.color.alpha = c->a;
#endif

	/* Grow the color array as needed. */
	if (index >= xs->c[cidx].count) {
		xs->c[cidx].colors = reallocarray(xs->c[cidx].colors,
		    index + 1, sizeof(struct swm_color *));
		if (xs->c[cidx].colors == NULL)
			err(1, "setscreencolor: reallocarray");
		/* Zero new slots. */
		while (xs->c[cidx].count <= index) {
			xs->c[cidx].colors[xs->c[cidx].count] = NULL;
			xs->c[cidx].count++;
		}
	}

	free(xs->c[cidx].colors[index]);
	xs->c[cidx].colors[index] = c;
}

/*
 * freecolortype: free all colors in a screen's color slot.
 */
void
freecolortype(struct swm_screen *s, int cidx)
{
	struct x11_screen	*xs = X11_SCREEN(s);
	int			i;

	for (i = 0; i < xs->c[cidx].count; i++)
		free(xs->c[cidx].colors[i]);
	free(xs->c[cidx].colors);
	xs->c[cidx].colors = NULL;
	xs->c[cidx].count = 0;
}

/* --- Backend config handlers --------------------------------------------- */

/*
 * parseconfcolor: shared implementation for setconfcolor/setconfcolorlist.
 */
static int
parseconfcolor(uint8_t asop, const char *selector, const char *value,
    int flags, bool multi, char **emsg)
{
	int		first, last, i, n;
	char		*b, *str, *sp;

	first = 0;
	last = num_screens - 1;

	/* Screen indices begin at 1; handle values <= 0 as 'all screens.' */
	if (selector && strlen(selector)) {
		i = (int)strtol(selector, NULL, 10);
		if (i > num_screens) {
			ALLOCSTR(emsg, "invalid screen index: %d", i);
			return (1);
		}
		if (i > 0)
			first = last = i - 1;
	}

	if ((sp = str = strdup(value)) == NULL)
		err(1, "parseconfcolor: strdup");

	if (asop == SWM_ASOP_BASIC)
		for (i = first; i <= last; ++i)
			freecolortype(&screens[i].base, flags);

	n = 0;
	while ((b = strsep(&sp, SWM_CONF_DELIMLIST)) != NULL) {
		while (isblank((unsigned char)*b)) b++;
		if (*b == '\0')
			continue;

		if (n > 0 && !multi) {
			ALLOCSTR(emsg, "option value must be a single color");
			free(str);
			return (1);
		}
		/* Append color. */
		for (i = first; i <= last; ++i) {
			setscreencolor(&screens[i].base, b, flags,
			    X11_SCREEN(&screens[i].base)->c[flags].count);
		}
		n++;
	}
	free(str);

	return (0);
}

int
setconfcolor(uint8_t asop, const char *name, const char *val,
    int flags, char **emsg)
{
	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	return (parseconfcolor(asop, name, val, flags, false, emsg));
}

int
setconfcolorlist(uint8_t asop, const char *name, const char *val,
    int flags, char **emsg)
{
	if (asopcheck(asop, SWM_ASOP_BASIC | SWM_ASOP_ADD, emsg))
		return (1);

	return (parseconfcolor(asop, name, val, flags, true, emsg));
}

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
 * setautorun: handle autorun config option.
 *
 * Forks and spawns a command on a specified workspace.
 */
int
setautorun(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct pid_e		*p;
	int			ws_id, argc = 0, n;
	pid_t			pid;
	char			*ap, *sp, *str;
	char			**argv = NULL;

	(void)selector;
	(void)flags;

	if (swm_started() || getenv("SWM_RESTART"))
		return (0);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	n = 0;
	if (sscanf(value, "ws[%d]:%n", &ws_id, &n) != 1 || n == 0 ||
	    value[n] == '\0') {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	value += n;
	if (ws_id > 0)
		ws_id--;
	if (ws_id < -1 || ws_id >= workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
		return (1);
	}

	if ((sp = str = expand_tilde(value)) == NULL)
		err(1, "setautorun: expand_tilde");

	while ((ap = strsep(&sp, " \t")) != NULL) {
		if (*ap == '\0')
			continue;
		DNPRINTF(SWM_D_SPAWN, "arg [%s]\n", ap);
		argc++;
		if ((argv = realloc(argv, argc * sizeof(char *))) == NULL)
			err(1, "setautorun: realloc");
		argv[argc - 1] = ap;
	}

	if ((argv = realloc(argv, (argc + 1) * sizeof(char *))) == NULL)
		err(1, "setautorun: realloc");
	argv[argc] = NULL;

	if ((pid = fork()) == 0) {
		/* child */
		close(xcb_get_file_descriptor(conn));
		setsid();
		if (signal(SIGPIPE, SIG_DFL) == SIG_ERR) {
			warn("autorun: signal");
			_exit(1);
		}
		{
			sigset_t set;
			sigemptyset(&set);
			sigprocmask(SIG_SETMASK, &set, NULL);
		}
		closefrom(STDERR_FILENO + 1);
		execvp(argv[0], argv);
		warn("autorun: execvp %s", argv[0]);
		_exit(1);
	}
	if (pid < 0)
		warn("autorun: fork");
	free(argv);
	free(str);

	if (pid > 0) {
		/* parent */
		p = calloc(1, sizeof(*p));
		if (p == NULL)
			return (1);
		TAILQ_INSERT_TAIL(&pidlist, p, entry);
		p->pid = pid;
		p->ws = ws_id;
	}

	return (0);
}

/*
 * setlayout: handle layout config option.
 *
 * Format: ws[N]:mg:ma:si:ar:layout_name
 */
int
setlayout(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_workspace	*ws;
	int			ws_id, i, x, mg, ma, si, ar, n;
	int			st = SWM_V_STACK;
	bool			c = false, f = false;

	(void)selector;
	(void)flags;

	if (swm_started())
		return (0);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	n = 0;
	if (sscanf(value, "ws[%d]:%d:%d:%d:%d:%n",
	    &ws_id, &mg, &ma, &si, &ar, &n) != 5 || n == 0 ||
	    value[n] == '\0') {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	value += n;
	ws_id--;
	if (ws_id < 0 || ws_id >= workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
		return (1);
	}

	if (strcasecmp(value, "vertical") == 0)
		st = SWM_V_STACK;
	else if (strcasecmp(value, "vertical_flip") == 0) {
		st = SWM_V_STACK;
		f = true;
	} else if (strcasecmp(value, "vertical_center") == 0) {
		st = SWM_V_STACK;
		c = true;
	} else if (strcasecmp(value, "vertical_center_flip") == 0) {
		st = SWM_V_STACK;
		c = true;
		f = true;
	} else if (strcasecmp(value, "horizontal") == 0)
		st = SWM_H_STACK;
	else if (strcasecmp(value, "horizontal_flip") == 0) {
		st = SWM_H_STACK;
		f = true;
	} else if (strcasecmp(value, "horizontal_center") == 0) {
		st = SWM_H_STACK;
		c = true;
	} else if (strcasecmp(value, "horizontal_center_flip") == 0) {
		st = SWM_H_STACK;
		c = true;
		f = true;
	} else if (strcasecmp(value, "max") == 0 ||
	    strcasecmp(value, "fullscreen") == 0)
		st = SWM_MAX_STACK;
	else if (strcasecmp(value, "floating") == 0)
		st = SWM_FLOATING_STACK;
	else {
		ALLOCSTR(emsg, "invalid layout: %s", value);
		return (1);
	}

	for (i = 0; i < num_screens; i++) {
		ws = get_workspace(&screens[i].base, ws_id);
		if (ws == NULL)
			continue;

		ws->cur_layout = &layouts[st];
		ws->always_raise = (ar != 0);

		if (ws->cur_layout->l_config == NULL ||
		    st == SWM_MAX_STACK)
			continue;

		ws->cur_layout->l_config(ws, SWM_ARG_ID_STACKINIT);

		/* master grow */
		for (x = 0; x < abs(mg); x++) {
			ws->cur_layout->l_config(ws, mg >= 0 ?
			    SWM_ARG_ID_MASTERGROW : SWM_ARG_ID_MASTERSHRINK);
		}
		/* master add */
		for (x = 0; x < abs(ma); x++) {
			ws->cur_layout->l_config(ws, ma >= 0 ?
			    SWM_ARG_ID_MASTERADD : SWM_ARG_ID_MASTERDEL);
		}
		/* stack inc */
		for (x = 0; x < abs(si); x++) {
			ws->cur_layout->l_config(ws, si >= 0 ?
			    SWM_ARG_ID_STACKINC : SWM_ARG_ID_STACKDEC);
		}
		/* Apply flip */
		if (f)
			ws->cur_layout->l_config(ws, SWM_ARG_ID_FLIPLAYOUT);
		/* Apply center */
		if (c)
			ws->cur_layout->l_config(ws, SWM_ARG_ID_CENTERLAYOUT);
	}

	return (0);
}

/*
 * setkeymapping: handle keyboard_mapping config option.
 *
 * Loads a file that contains only "bind" directives.
 */
int
setkeymapping(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	char	*keymapping_file;

	(void)selector;
	(void)flags;

	DNPRINTF(SWM_D_KEY, "enter\n");

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((keymapping_file = expand_tilde(value)) == NULL)
		err(1, "setkeymapping: expand_tilde");

	clear_keybindings();
	/* load new key bindings; if it fails, revert to default bindings */
	if (conf_load(keymapping_file)) {
		ALLOCSTR(emsg, "failed to load '%s'", keymapping_file);
		free(keymapping_file);
		clear_keybindings();
		setup_keybindings();
		return (1);
	}

	free(keymapping_file);

	DNPRINTF(SWM_D_KEY, "leave\n");
	return (0);
}

/*
 * setconfcancelkey: handle cancel_key config option.
 */
int
setconfcancelkey(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	uint32_t	ks;
	char		*name, *cp;

	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((cp = name = strdup(value)) == NULL)
		err(1, "setconfcancelkey: strdup");

	cp += strcspn(cp, SWM_CONF_WHITESPACE);
	*cp = '\0';

	if ((ks = get_string_keysym(name)) == SWM_NO_SYMBOL) {
		ALLOCSTR(emsg, "invalid key");
		free(name);
		return (1);
	}
	free(name);

	cancel_key = ks;
	DNPRINTF(SWM_D_KEY, "cancel_key = %u\n", cancel_key);

	return (0);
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
