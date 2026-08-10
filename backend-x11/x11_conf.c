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
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <pwd.h>

/* Backend cancel key globals. */
uint32_t		cancel_key = 0xff1b;	/* XK_Escape */
uint32_t		cancel_keycode = 0;

/* --- Color helpers ------------------------------------------------------- */

/*
 * parse_rgba: parse "rgba:rr/gg/bb/aa" into components.
 * Returns 0 on success, 1 on failure.
 */
static int
parse_rgba(const char *rgba, uint16_t *rr, uint16_t *gg, uint16_t *bb,
    uint16_t *aa)
{
	unsigned int	r, g, b, a;

	if (sscanf(rgba, "rgba:%x/%x/%x/%x", &r, &g, &b, &a) != 4)
		return (1);

	r &= 0xff;
	g &= 0xff;
	b &= 0xff;
	a &= 0xff;

	*rr = r | r << 8;
	*gg = g | g << 8;
	*bb = b | b << 8;
	*aa = a | a << 8;
	return (0);
}

/*
 * parse_rgb: parse "rgb:rr/gg/bb" or "#rrggbb" into components.
 * Returns 0 on success, 1 on failure.
 */
static int
parse_rgb(const char *rgb, uint16_t *rr, uint16_t *gg, uint16_t *bb)
{
	unsigned int	r, g, b;

	if (sscanf(rgb, "rgb:%x/%x/%x", &r, &g, &b) != 3) {
		if (*rgb != '#' ||
		    sscanf(rgb + 1, "%02x%02x%02x", &r, &g, &b) != 3)
			return (1);
	} else {
		/* Clamp rgb: components to 8-bit range. */
		r &= 0xff;
		g &= 0xff;
		b &= 0xff;
	}

	*rr = r | r << 8;
	*gg = g | g << 8;
	*bb = b | b << 8;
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

/* --- conf_load / scan_config --------------------------------------------- */

/*
 * conf_load: parse a spectrwm configuration file.
 *
 * Uses getline() for portability (no fparseln dependency).
 */
int
conf_load(const char *filename)
{
	FILE		*config;
	char		*line = NULL, *cp, *optsub, *optval;
	size_t		 linesize = 0;
	ssize_t		 linelen;
	int		 lineno = 0;
	int		 i, wordlen, optidx;
	char		*emsg = NULL;
	uint8_t		 asop;

	DNPRINTF(SWM_D_CONF, "file: %s\n", filename);

	if ((config = fopen(filename, "r")) == NULL) {
		warnx("conf_load: fopen: %s", filename);
		return (1);
	}

	while ((linelen = getline(&line, &linesize, config)) != -1) {
		lineno++;

		/* Strip trailing newline. */
		if (linelen > 0 && line[linelen - 1] == '\n')
			line[--linelen] = '\0';

		/* Handle line continuation. */
		while (linelen > 0 && line[linelen - 1] == '\\') {
			char	*more = NULL;
			size_t	 moresize = 0;
			ssize_t	 morelen;

			line[--linelen] = '\0';
			morelen = getline(&more, &moresize, config);
			if (morelen <= 0) {
				free(more);
				break;
			}
			lineno++;
			/* Append to line. */
			if ((size_t)(linelen + morelen + 1) > linesize) {
				linesize = linelen + morelen + 1;
				line = realloc(line, linesize);
				if (line == NULL)
					err(1, "conf_load: realloc");
			}
			memcpy(line + linelen, more, morelen + 1);
			linelen += morelen;
			free(more);
			if (line[linelen - 1] == '\n')
				line[--linelen] = '\0';
		}

		/* Skip blank lines and comments. */
		cp = line;
		cp += strspn(cp, SWM_CONF_WHITESPACE);
		if (*cp == '\0' || *cp == '#')
			continue;

		/* Get option name (stop at '[' for selector). */
		wordlen = strcspn(cp, SWM_CONF_WHITESPACE "=+-[");
		if (wordlen == 0) {
			warnx("%s: line %d: syntax error", filename, lineno);
			continue;
		}

		/* Look up the option before we clobber the string. */
		optidx = -1;
		for (i = 0; i < configopt_count; i++) {
			if (strncasecmp(configopt[i].name, cp,
			    wordlen) == 0 &&
			    (int)strlen(configopt[i].name) == wordlen) {
				optidx = i;
				break;
			}
		}
		if (optidx == -1) {
			cp[wordlen] = '\0';
			warnx("%s: line %d: unknown option: %s",
			    filename, lineno, cp);
			continue;
		}
		cp += wordlen;
		cp += strspn(cp, SWM_CONF_WHITESPACE);

		/* Get [selector] if any. */
		optsub = NULL;
		if (*cp == '[') {
			char	*ce;
			int	 count = 1;

			for (ce = ++cp; *ce != '\0'; ++ce) {
				if (*ce == ']' && *(ce - 1) != '\\') {
					--count;
					break;
				}
			}
			if (count > 0) {
				warnx("%s: line %d: unterminated selector",
				    filename, lineno);
				continue;
			}
			*ce = '\0';
			optsub = cp;
			cp = ce + 1;
		}
		cp += strspn(cp, SWM_CONF_WHITESPACE);

		/* Parse assignment operator. */
		if (*cp == '+' && *(cp + 1) == '=') {
			asop = SWM_ASOP_ADD;
			cp += 2;
		} else if (*cp == '-' && *(cp + 1) == '=') {
			asop = SWM_ASOP_SUBTRACT;
			cp += 2;
		} else if (*cp == '=') {
			asop = SWM_ASOP_BASIC;
			cp++;
		} else {
			warnx("%s: line %d: expected '='", filename, lineno);
			continue;
		}

		/* Get option value, trim trailing whitespace. */
		cp += strspn(cp, SWM_CONF_WHITESPACE);
		optval = cp;
		{
			char *ce = optval + strlen(optval) - 1;
			while (ce > optval && isspace((unsigned char)*ce))
				--ce;
			*(ce + 1) = '\0';
		}

		/* Dispatch — pass selector (optsub) as second arg. */
		emsg = NULL;
		if (configopt[optidx].func &&
		    configopt[optidx].func(asop, optsub,
		    optval, configopt[optidx].flags, &emsg)) {
			warnx("%s: line %d: %s: %s",
			    filename, lineno, configopt[optidx].name,
			    emsg ? emsg : "error");
			free(emsg);
		}
	}

	free(line);
	fclose(config);
	return (0);
}

/*
 * scan_config: search for config file in standard locations.
 *
 * Returns allocated string with path, or NULL if not found.
 */
char *
scan_config(void)
{
	struct stat	 sb;
	char		*home, *conf;
	struct passwd	*pw;

	/* Try $HOME/.spectrwm.conf */
	home = getenv("HOME");
	if (home == NULL) {
		pw = getpwuid(getuid());
		if (pw)
			home = pw->pw_dir;
	}

	if (home) {
		if (asprintf(&conf, "%s/.spectrwm.conf", home) == -1)
			err(1, "scan_config: asprintf");
		if (stat(conf, &sb) == 0)
			return (conf);
		free(conf);
	}

	/* Try /etc/spectrwm.conf */
	if (stat("/etc/spectrwm.conf", &sb) == 0)
		return (strdup("/etc/spectrwm.conf"));

	return (NULL);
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

	if (getenv("SWM_STARTED") || getenv("SWM_RESTART"))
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
		setsid();
		execvp(argv[0], argv);
		_exit(1);
	}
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

	if (getenv("SWM_STARTED"))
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
