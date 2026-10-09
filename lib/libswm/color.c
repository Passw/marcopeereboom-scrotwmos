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
 * Colors: one model for every backend.
 *
 * Each screen holds, per SWM_S_COLOR_* slot, the list of colors the
 * config gave it (a list for the bar's +@fg=n; and +@bg=n;, one color
 * for the rest), as spectrwm's screen does.  A slot left unset falls
 * back to another (getcolor), and setup_colors() gives the defaults,
 * spectrwm's both.  A backend reads a color's channels, or the pixel
 * it made for it (swm_backend_ops.color_pixel); it keeps no colors of
 * its own.
 *
 * Extracted from spectrwm.c: setscreencolor, freecolortype, getcolor,
 * color_to_rgb, setup_colors, clear_colors, parseconfcolor.
 */

#include "lib/libswm/swm_internal.h"

#include <ctype.h>
#include <err.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern struct swm_ctx	*ctx;

/* --- Parsing ------------------------------------------------------------- */

/*
 * The names a backend without a color database knows (swm-wl, swm-web,
 * the tests): a few of X's, with X's values.  swm-x11 asks the server,
 * which knows them all.
 */
static const struct {
	const char	*name;
	uint8_t		 r, g, b;
} color_names[] = {
	{ "black",		0x00, 0x00, 0x00 },
	{ "white",		0xff, 0xff, 0xff },
	{ "red",		0xff, 0x00, 0x00 },
	{ "green",		0x00, 0xff, 0x00 },
	{ "blue",		0x00, 0x00, 0xff },
	{ "cyan",		0x00, 0xff, 0xff },
	{ "magenta",		0xff, 0x00, 0xff },
	{ "yellow",		0xff, 0xff, 0x00 },
	{ "gray",		0xbe, 0xbe, 0xbe },
	{ "grey",		0xbe, 0xbe, 0xbe },
	{ "darkgray",		0xa9, 0xa9, 0xa9 },
	{ "darkgrey",		0xa9, 0xa9, 0xa9 },
	{ "lightgray",		0xd3, 0xd3, 0xd3 },
	{ "lightgrey",		0xd3, 0xd3, 0xd3 },
	{ "darkred",		0x8b, 0x00, 0x00 },
	{ "darkgreen",		0x00, 0x64, 0x00 },
	{ "darkblue",		0x00, 0x00, 0x8b },
	{ "darkcyan",		0x00, 0x8b, 0x8b },
	{ "darkmagenta",	0x8b, 0x00, 0x8b },
	{ "orange",		0xff, 0xa5, 0x00 },
	{ "darkorange",		0xff, 0x8c, 0x00 },
	{ "teal",		0x00, 0x80, 0x80 },
	{ "steelblue",		0x46, 0x82, 0xb4 },
	{ "slategray",		0x70, 0x80, 0x90 },
	{ "slategrey",		0x70, 0x80, 0x90 },
	{ "navy",		0x00, 0x00, 0x80 },
	{ "maroon",		0xb0, 0x30, 0x60 },
	{ "olive",		0x80, 0x80, 0x00 },
	{ "purple",		0xa0, 0x20, 0xf0 },
	{ "brown",		0xa5, 0x2a, 0x2a },
	{ "coral",		0xff, 0x7f, 0x50 },
	{ "gold",		0xff, 0xd7, 0x00 },
	{ "tomato",		0xff, 0x63, 0x47 },
	{ "wheat",		0xf5, 0xde, 0xb3 },
};

static unsigned int
hexval(unsigned char ch)
{
	return (isdigit(ch) ? (unsigned int)(ch - '0') :
	    (unsigned int)(tolower(ch) - 'a' + 10));
}

/*
 * One channel of an rgb: or rgba: color, 1 to 4 hex digits ended by
 * end, scaled to 16 bits the way X scales them: h is hhhh, hh is hhhh,
 * hhh is hhhh with its top digit again.  NULL if it is not one.
 */
static const char *
parse_channel(const char *p, char end, uint16_t *v)
{
	unsigned int	x = 0;
	int		n = 0;

	while (isxdigit((unsigned char)*p) && n < 4) {
		x = x << 4 | hexval((unsigned char)*p);
		p++;
		n++;
	}
	if (n == 0 || *p != end)
		return (NULL);

	switch (n) {
	case 1:
		*v = (uint16_t)(x * 0x1111);
		break;
	case 2:
		*v = (uint16_t)(x << 8 | x);
		break;
	case 3:
		*v = (uint16_t)(x << 4 | x >> 8);
		break;
	default:
		*v = (uint16_t)x;
		break;
	}
	return (p);
}

/*
 * color_parse: a color from the config into c: rgb:r/g/b,
 * rgba:r/g/b/a, #rrggbb, or a name.  Names go to the backend's
 * database when it has one (swm-x11: the server's), to color_names
 * otherwise.  s may be NULL (no screen yet: a check of the file).
 * Nonzero when it is no color.
 */
int
color_parse(struct swm_screen *s, const char *val, struct swm_color *c)
{
	const char	*p;
	int		 i;

	memset(c, 0, sizeof(*c));
	c->a = 0xffff;

	if (strncmp(val, "rgba:", 5) == 0) {
		p = val + 5;
		if ((p = parse_channel(p, '/', &c->r)) == NULL ||
		    (p = parse_channel(p + 1, '/', &c->g)) == NULL ||
		    (p = parse_channel(p + 1, '/', &c->b)) == NULL ||
		    parse_channel(p + 1, '\0', &c->a) == NULL)
			return (1);
		return (0);
	}
	if (strncmp(val, "rgb:", 4) == 0) {
		p = val + 4;
		if ((p = parse_channel(p, '/', &c->r)) == NULL ||
		    (p = parse_channel(p + 1, '/', &c->g)) == NULL ||
		    parse_channel(p + 1, '\0', &c->b) == NULL)
			return (1);
		return (0);
	}
	if (val[0] == '#') {
		for (i = 1; i < 7; i++)
			if (!isxdigit((unsigned char)val[i]))
				return (1);
		if (val[7] != '\0')
			return (1);
		c->r = (uint16_t)((hexval(val[1]) << 4 | hexval(val[2])) *
		    0x101);
		c->g = (uint16_t)((hexval(val[3]) << 4 | hexval(val[4])) *
		    0x101);
		c->b = (uint16_t)((hexval(val[5]) << 4 | hexval(val[6])) *
		    0x101);
		return (0);
	}

	if (s != NULL && ctx != NULL && ctx->ops != NULL &&
	    ctx->ops->color_lookup != NULL)
		return (ctx->ops->color_lookup(s, val, c));

	for (i = 0; i < LENGTH(color_names); i++)
		if (strcasecmp(val, color_names[i].name) == 0) {
			c->r = (uint16_t)(color_names[i].r << 8 |
			    color_names[i].r);
			c->g = (uint16_t)(color_names[i].g << 8 |
			    color_names[i].g);
			c->b = (uint16_t)(color_names[i].b << 8 |
			    color_names[i].b);
			return (0);
		}
	return (1);
}

/* --- A screen's colors --------------------------------------------------- */

/*
 * setscreencolor: color val as entry i of screen s's slot c, the list
 * growing to hold it.  A color the screen cannot show (swm-x11: no
 * colormap cell) is left out with a warning, as spectrwm does.
 */
void
setscreencolor(struct swm_screen *s, const char *val, int c, int i)
{
	struct swm_color	 parsed, *color;
	int			 j;

	if (s == NULL || val == NULL || c < 0 || c >= SWM_S_COLOR_MAX ||
	    i < 0)
		return;

	if (color_parse(s, val, &parsed) ||
	    (ctx != NULL && ctx->ops != NULL && ctx->ops->color_pixel != NULL &&
	    ctx->ops->color_pixel(s, &parsed))) {
		warnx("color '%s' not found", val);
		return;
	}
	if ((color = malloc(sizeof(*color))) == NULL)
		err(1, "setscreencolor: malloc");
	*color = parsed;

	if (i >= s->c[c].count) {
		s->c[c].colors = reallocarray(s->c[c].colors, i + 1,
		    sizeof(*s->c[c].colors));
		if (s->c[c].colors == NULL)
			err(1, "setscreencolor: reallocarray");

		/* Init new slots. */
		for (j = s->c[c].count; j < i + 1; j++)
			s->c[c].colors[j] = NULL;
		s->c[c].count = i + 1;
	}

	free(s->c[c].colors[i]);
	s->c[c].colors[i] = color;

	DNPRINTF(SWM_D_CONF, "set c[%d][%d] r:%#x g:%#x b:%#x a:%#x "
	    "pixel:%#x\n", c, i, color->r, color->g, color->b, color->a,
	    color->pixel);
}

void
freecolortype(struct swm_screen *s, int c)
{
	int	i;

	for (i = 0; i < s->c[c].count; i++)
		free(s->c[c].colors[i]);
	free(s->c[c].colors);

	s->c[c].colors = NULL;
	s->c[c].count = 0;
}

/*
 * getcolor: entry i of screen s's slot c, or of the slot it falls back
 * to when the config left it unset; NULL if neither has one.
 */
struct swm_color *
getcolor(struct swm_screen *s, int c, int i)
{
	if (c < 0 || c >= SWM_S_COLOR_MAX || i < 0)
		return (NULL);

	if (i < s->c[c].count && s->c[c].colors[i])
		return (s->c[c].colors[i]);

	/* Try fallbacks. */
	switch (c) {
	case SWM_S_COLOR_BAR_UNFOCUS:
	case SWM_S_COLOR_BAR_FREE:
		c = SWM_S_COLOR_BAR;
		break;
	case SWM_S_COLOR_BAR_SELECTED:
		c = SWM_S_COLOR_BAR_BORDER;
		break;
	case SWM_S_COLOR_BAR_FONT_UNFOCUS:
	case SWM_S_COLOR_BAR_FONT_FREE:
		c = SWM_S_COLOR_BAR_FONT;
		break;
	case SWM_S_COLOR_BAR_FONT_SELECTED:
		c = SWM_S_COLOR_BAR;
		break;
	case SWM_S_COLOR_FOCUS_MAXIMIZED:
		c = SWM_S_COLOR_FOCUS;
		break;
	case SWM_S_COLOR_UNFOCUS_MAXIMIZED:
		c = SWM_S_COLOR_UNFOCUS;
		break;
	case SWM_S_COLOR_URGENT_MAXIMIZED:
		c = SWM_S_COLOR_URGENT;
		if (i >= s->c[c].count || s->c[c].colors[i] == NULL)
			c = SWM_S_COLOR_UNFOCUS;
		break;
	case SWM_S_COLOR_FOCUS_MAXIMIZED_FREE:
		c = SWM_S_COLOR_FOCUS_FREE;
		break;
	case SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE:
		c = SWM_S_COLOR_UNFOCUS_FREE;
		break;
	case SWM_S_COLOR_URGENT_MAXIMIZED_FREE:
		c = SWM_S_COLOR_URGENT_FREE;
		if (i >= s->c[c].count || s->c[c].colors[i] == NULL)
			c = SWM_S_COLOR_UNFOCUS_FREE;
		break;
	case SWM_S_COLOR_URGENT:
		c = SWM_S_COLOR_UNFOCUS;
		break;
	case SWM_S_COLOR_URGENT_FREE:
		c = SWM_S_COLOR_UNFOCUS_FREE;
		break;
	default:
		DNPRINTF(SWM_D_BAR, "no fallback [%d][%d]\n", c, i);
		return (NULL);
	}

	if (i < s->c[c].count && s->c[c].colors[i])
		return (s->c[c].colors[i]);

	DNPRINTF(SWM_D_BAR, "missing fallback [%d][%d]\n", c, i);
	return (NULL);
}

/*
 * getcolorrgb: entry i of slot c as rgb:rrrr/gggg/bbbb, as the config
 * gave it; the caller frees it.  For a program's arguments ($bar_color).
 */
char *
getcolorrgb(struct swm_screen *s, int c, int i)
{
	struct swm_color	*color;
	char			*name;

	if ((color = getcolor(s, c, i)) == NULL)
		errx(1, "getcolorrgb: invalid color index");

	if (asprintf(&name, "rgb:%04x/%04x/%04x", color->r, color->g,
	    color->b) == -1)
		err(1, "getcolorrgb: asprintf");

	return (name);
}

/*
 * setup_colors: a screen's defaults, spectrwm's.  red, yellow and black
 * as rgb:, the values X gives the names, so a screen gets them without
 * asking a color database.
 */
void
setup_colors(struct swm_screen *s)
{
	setscreencolor(s, "rgb:ff/00/00", SWM_S_COLOR_FOCUS, 0);
	setscreencolor(s, "rgb:88/88/88", SWM_S_COLOR_UNFOCUS, 0);
	setscreencolor(s, "rgb:ff/ff/00", SWM_S_COLOR_FOCUS_FREE, 0);
	setscreencolor(s, "rgb:88/88/00", SWM_S_COLOR_UNFOCUS_FREE, 0);
	setscreencolor(s, "rgb:00/80/80", SWM_S_COLOR_BAR_BORDER, 0);
	setscreencolor(s, "rgb:80/80/00", SWM_S_COLOR_BAR_BORDER_FREE, 0);
	setscreencolor(s, "rgb:00/40/40", SWM_S_COLOR_BAR_BORDER_UNFOCUS, 0);
	setscreencolor(s, "rgb:00/00/00", SWM_S_COLOR_BAR, 0);
	setscreencolor(s, "rgb:40/40/00", SWM_S_COLOR_BAR_FREE, 0);
	setscreencolor(s, "rgb:a0/a0/a0", SWM_S_COLOR_BAR_FONT, 0);
	setscreencolor(s, "rgb:ff/ff/ff", SWM_S_COLOR_BAR_FONT_FREE, 0);
}

void
clear_colors(struct swm_screen *s)
{
	int	i;

	for (i = 0; i < SWM_S_COLOR_MAX; i++)
		freecolortype(s, i);
}

/* --- Config -------------------------------------------------------------- */

/* The next color of a list, blanks around it gone; NULL at the end. */
static char *
nextcolor(char **sp)
{
	char	*b, *e;

	while ((b = strsep(sp, SWM_CONF_DELIMLIST)) != NULL) {
		while (isblank((unsigned char)*b))
			b++;
		e = b + strlen(b);
		while (e > b && isblank((unsigned char)e[-1]))
			*--e = '\0';
		if (*b != '\0')
			return (b);
	}
	return (NULL);
}

/*
 * parseconfcolor: the color keys.  The selector is a screen number from
 * 1; none, or one below 1, is every screen.  Each color is checked
 * before any is set, so a bad one, or none at all, changes nothing.
 */
static int
parseconfcolor(uint8_t asop, const char *selector, const char *value,
    int flags, bool multi, char **emsg)
{
	struct swm_screen	*s;
	struct swm_color	 color;
	int			 first, last, i, n, num_screens;
	char			*b, *str, *sp;

	num_screens = ctx != NULL ? ctx->num_screens : 0;
	first = 0;
	last = num_screens - 1;

	/* Screen indices begin at 1; handle values <= 0 as 'all screens.' */
	if (selector && strlen(selector)) {
		i = atoi(selector);
		if (num_screens > 0 && i > num_screens) {
			ALLOCSTR(emsg, "invalid screen index: %d", i);
			return (1);
		}
		if (i > 0)
			first = last = i - 1;
	}

	if ((sp = str = strdup(value)) == NULL)
		err(1, "parseconfcolor: strdup");

	n = 0;
	while ((b = nextcolor(&sp)) != NULL) {
		if (n > 0 && !multi) {
			ALLOCSTR(emsg, "option value must be a single color");
			free(str);
			return (1);
		}
		if (color_parse(num_screens > 0 ? ctx->screens[first] : NULL,
		    b, &color)) {
			ALLOCSTR(emsg, "invalid color: %s", b);
			free(str);
			return (1);
		}
		n++;
	}
	free(str);

	/*
	 * No color: an empty value, or a #rrggbb the lexer took for a
	 * comment.  An emptied list would leave a slot nothing falls back
	 * from.
	 */
	if (n == 0) {
		ALLOCSTR(emsg, "missing color");
		return (1);
	}

	/* No screen yet: a check of the file, which is all it can be. */
	if (num_screens == 0)
		return (0);

	if (asop == SWM_ASOP_BASIC)
		for (i = first; i <= last; ++i)
			freecolortype(ctx->screens[i], flags);

	if ((sp = str = strdup(value)) == NULL)
		err(1, "parseconfcolor: strdup");
	while ((b = nextcolor(&sp)) != NULL) {
		/* Append color. */
		for (i = first; i <= last; ++i) {
			s = ctx->screens[i];
			setscreencolor(s, b, flags, s->c[flags].count);
		}
	}
	free(str);

	return (0);
}

int
setconfcolor(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	return (parseconfcolor(asop, selector, value, flags, false, emsg));
}

int
setconfcolorlist(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	if (asopcheck(asop, SWM_ASOP_BASIC | SWM_ASOP_ADD, emsg))
		return (1);

	return (parseconfcolor(asop, selector, value, flags, true, emsg));
}
