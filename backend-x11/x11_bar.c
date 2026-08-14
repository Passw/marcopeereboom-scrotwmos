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
 * Bar rendering for the X11 backend.
 *
 * The bar format engine (bar_fmt, bar_replace, etc.) lives in libswm's
 * bar_fmt.c.  This file handles the XCB side: creating bar windows,
 * rendering text with Xft/XftFont, managing pixmap buffers.
 *
 * Extracted from spectrwm.c:
 *   bar_setup()          5469   create bar window + pixmap
 *   bar_cleanup()        5578   destroy bar resources
 *   bar_draw()           5003   render formatted text to pixmap
 *   bar_update()         (thin wrapper around bar_draw for all screens)
 *   bar_extra_setup()    5145   fork external bar script
 *   bar_extra_stop()     4072   kill external bar script
 *   bar_extra_update()   5055   read stdin into bar_ext
 *   update_bars()        4994   per-screen bar update
 */

#include "x11.h"

#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <signal.h>
#include <sys/socket.h>

#ifndef SWM_WM_CLASS_BAR
#define SWM_WM_CLASS_BAR	"scrotwmos-bar"
#endif
#ifndef SWM_WM_CLASS_INSTANCE
#define SWM_WM_CLASS_INSTANCE	"scrotwmos"
#endif

/* Legacy (XFontSet) vs. UTF-8 string drawing/measuring. */
#ifdef X_HAVE_UTF8_STRING
#define DRAWSTRING(x...)	Xutf8DrawString(x)
#define TEXTEXTENTS(x...)	Xutf8TextExtents(x)
#else
#define DRAWSTRING(x...)	XmbDrawString(x)
#define TEXTEXTENTS(x...)	XmbTextExtents(x)
#endif

#define SWM_BAR_OFFSET		(4)

/* Bar font / config globals defined in main.c or libswm, not yet in x11.h. */
extern XFontSet		 bar_fs;
extern int			 num_xftfonts;
extern int			 font_pua_index;
extern int			 bar_justify;
extern int			 bar_padding_horizontal;
extern bool			 bar_action_expand;
extern char			*startup_exception;

/* Bar external script state. */
static pid_t	bar_pid = 0;

/*
 * Socket helper to set non-blocking mode.
 */
static void
socket_setnonblock(int fd)
{
	int	flags;

	if ((flags = fcntl(fd, F_GETFL, 0)) == -1)
		err(1, "fcntl F_GETFL");
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1)
		err(1, "fcntl F_SETFL");
}

/* --- bar_setup ----------------------------------------------------------- */

/*
 * bar_setup: Create the bar window and pixmap for a region.
 */
void
bar_setup(struct swm_region *r)
{
	struct x11_screen	*xs;
	struct x11_bar		*bar;
	uint32_t		 wa[4];

	if (r == NULL || X11_REGION(r)->bar)
		return;

	xs = X11_SCREEN(r->s);
	DNPRINTF(SWM_D_BAR, "screen %d\n", r->s->idx);

	if ((bar = calloc(1, sizeof(struct x11_bar))) == NULL)
		err(1, "bar_setup: bar calloc");

	if ((bar->st = calloc(1, sizeof(struct swm_stackable))) == NULL)
		err(1, "bar_setup: st calloc");

	bar->st->type = STACKABLE_BAR;
	bar->st->bar = bar;
	bar->st->layer = SWM_LAYER_BAR;
	bar->st->s = r->s;

	bar->r = r;
	bar->g.x = r->g.x + bar_border_width;
	bar->g.y = bar_at_bottom ?
	    (r->g.y + (int32_t)r->g.h - bar_height + bar_border_width) :
	    r->g.y + bar_border_width;
	bar->g.w = r->g.w - 2 * bar_border_width;
	bar->g.h = bar_height - 2 * bar_border_width;
	bar->disabled = false;

	/* Create bar window. */
	bar->id = xcb_generate_id(conn);
	wa[0] = getcolorpixel(r->s, SWM_S_COLOR_BAR_UNFOCUS, 0);
	wa[1] = getcolorpixel(r->s, SWM_S_COLOR_BAR_BORDER_UNFOCUS, 0);
	wa[2] = XCB_EVENT_MASK_BUTTON_PRESS |
	    XCB_EVENT_MASK_BUTTON_RELEASE |
	    XCB_EVENT_MASK_ENTER_WINDOW |
	    XCB_EVENT_MASK_LEAVE_WINDOW |
	    XCB_EVENT_MASK_POINTER_MOTION |
	    XCB_EVENT_MASK_POINTER_MOTION_HINT |
	    XCB_EVENT_MASK_EXPOSURE |
	    XCB_EVENT_MASK_FOCUS_CHANGE;
	wa[3] = xs->colormap;

	xcb_create_window(conn, xs->depth, bar->id, xs->root,
	    bar->g.x - bar_border_width, bar->g.y - bar_border_width,
	    bar->g.w + 2 * bar_border_width,
	    bar->g.h + 2 * bar_border_width, 0,
	    XCB_WINDOW_CLASS_INPUT_OUTPUT, xs->visual,
	    XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
	    XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, wa);

	/* Create backing pixmap. */
	bar->buffer = xcb_generate_id(conn);
	xcb_create_pixmap(conn, xs->depth, bar->buffer, bar->id,
	    bar->g.w + 2 * bar_border_width,
	    bar->g.h + 2 * bar_border_width);

	if (bar_enabled)
		xcb_map_window(conn, bar->id);

	X11_REGION(r)->bar = bar;
	r->has_bar = true;

	DNPRINTF(SWM_D_BAR, "win %#x, (%d,%d) %dx%d\n",
	    bar->id, bar->g.x, bar->g.y, bar->g.w, bar->g.h);

	bar_extra_setup();
}

/* --- bar_cleanup --------------------------------------------------------- */

void
bar_cleanup(struct swm_region *r)
{
	struct x11_bar	*bar;

	if (r == NULL || X11_REGION(r)->bar == NULL)
		return;

	bar = X11_REGION(r)->bar;
	xcb_destroy_window(conn, bar->id);
	xcb_free_pixmap(conn, bar->buffer);
	free_stackable(bar->st);
	free(bar);
	X11_REGION(r)->bar = NULL;
	r->has_bar = false;
}

/* --- bar_print / bar_print_legacy ----------------------------------------
 *
 * Simple single-string renderers, used only for the startup_exception
 * message (no sections, no markup).  The multi-section, markup-aware
 * path is bar_print_layout() below.
 */

static void
bar_print_legacy(struct swm_region *r, const char *s)
{
	struct x11_screen	*xs = X11_SCREEN(r->s);
	struct x11_bar		*bar = X11_REGION(r)->bar;
	xcb_rectangle_t		rect;
	uint32_t		gcv[1];
	XGCValues		gcvd;
	int			x = 0, fg_type, bg_type;
	size_t			len;
	XRectangle		ibox, lbox;
	GC			draw;

	len = strlen(s);
	TEXTEXTENTS(bar_fs, s, len, &ibox, &lbox);

	switch (bar_justify) {
	case SWM_BAR_JUSTIFY_LEFT:
		x = SWM_BAR_OFFSET;
		break;
	case SWM_BAR_JUSTIFY_CENTER:
		x = (WIDTH(r) - lbox.width) / 2;
		break;
	case SWM_BAR_JUSTIFY_RIGHT:
		x = WIDTH(r) - lbox.width - SWM_BAR_OFFSET;
		break;
	}

	if (x < SWM_BAR_OFFSET)
		x = SWM_BAR_OFFSET;

	/* Setup default fg/bg index type */
	if (win_free(r->s->focus) && r->s->r_focus == r) {
		fg_type = SWM_S_COLOR_BAR_FONT_FREE;
		bg_type = SWM_S_COLOR_BAR_FREE;
	} else if (ws_focused(r->ws)) {
		fg_type = SWM_S_COLOR_BAR_FONT;
		bg_type = SWM_S_COLOR_BAR;
	} else {
		fg_type = SWM_S_COLOR_BAR_FONT_UNFOCUS;
		bg_type = SWM_S_COLOR_BAR_UNFOCUS;
	}

	/* clear back buffer */
	rect.x = 0;
	rect.y = 0;
	rect.width = WIDTH(bar);
	rect.height = HEIGHT(bar);

	gcv[0] = getcolorpixel(r->s, bg_type, 0);
	xcb_change_gc(conn, xs->gc, XCB_GC_FOREGROUND, gcv);
	xcb_poly_fill_rectangle(conn, bar->buffer, xs->gc, 1, &rect);

	/* draw back buffer */
	gcvd.graphics_exposures = 0;
	draw = XCreateGC(display, bar->buffer, GCGraphicsExposures, &gcvd);
	XSetForeground(display, draw, getcolorpixel(r->s, fg_type, 0));
	DRAWSTRING(display, bar->buffer, bar_fs, draw,
	    x, (bar_fs_extents->max_logical_extent.height - lbox.height) / 2 -
	    lbox.y, s, len);
	XFreeGC(display, draw);

	/* blt */
	XFlush(display);
	xcb_copy_area(conn, bar->buffer, bar->id, xs->gc, 0, 0,
	    0, 0, WIDTH(bar), HEIGHT(bar));
}

static void
bar_print(struct swm_region *r, const char *s)
{
	struct x11_screen	*xs = X11_SCREEN(r->s);
	struct x11_bar		*bar = X11_REGION(r)->bar;
	size_t			 len;
	xcb_rectangle_t		 rect;
	uint32_t		 gcv[1];
	int32_t			 x = 0;
	XGlyphInfo		 info;
	XftDraw			*draw;
	XftFont			*xf;

	len = strlen(s);
	xf = xs->bar_xftfonts[0];

	XftTextExtentsUtf8(display, xf, (FcChar8 *)s, len, &info);

	switch (bar_justify) {
	case SWM_BAR_JUSTIFY_LEFT:
		x = SWM_BAR_OFFSET;
		break;
	case SWM_BAR_JUSTIFY_CENTER:
		x = (WIDTH(r) - info.xOff) / 2;
		break;
	case SWM_BAR_JUSTIFY_RIGHT:
		x = WIDTH(r) - info.xOff - SWM_BAR_OFFSET;
		break;
	}

	if (x < SWM_BAR_OFFSET)
		x = SWM_BAR_OFFSET;

	/* clear back buffer */
	rect.x = 0;
	rect.y = 0;
	rect.width = WIDTH(bar) + 2 * bar_border_width;
	rect.height = HEIGHT(bar) + 2 * bar_border_width;

	gcv[0] = getcolorpixel(r->s, SWM_S_COLOR_BAR, 0);
	xcb_change_gc(conn, xs->gc, XCB_GC_FOREGROUND, gcv);
	xcb_poly_fill_rectangle(conn, bar->buffer, xs->gc, 1, &rect);

	/* draw back buffer */
	draw = XftDrawCreate(display, bar->buffer, xs->xvisual, xs->colormap);
	if (draw == NULL)
		return;

	XftDrawStringUtf8(draw, getcolorxft(r->s, SWM_S_COLOR_BAR_FONT, 0), xf,
	    x, (HEIGHT(bar) + xf->height) / 2 - xf->descent, (FcChar8 *)s,
	    len);

	XftDrawDestroy(draw);

	/* blt */
	XFlush(display);
	xcb_copy_area(conn, bar->buffer, bar->id, xs->gc, 0, 0, 0, 0,
	    WIDTH(bar) + 2 * bar_border_width,
	    HEIGHT(bar) + 2 * bar_border_width);
}

/* --- bar_parse_markup ------------------------------------------------------
 *
 * Markup sequences recognized inside a section's expanded text (fmtrep):
 *   +@bg=N;   switch fragment background to color index N
 *   +@fg=N;   switch fragment foreground to color index N
 *   +@fn=N;   switch fragment font to index N (Xft only)
 *   +@stp;    stop markup parsing for the remainder of the section
 *   ++        literal '+'
 * Everything else is plain text, split into per-font/color fragments so
 * bar_print_layout() can draw each with the right font/pixel color.
 */

static bool
scan_markup(struct swm_screen *s, char *f, int *n, size_t *size)
{
	struct x11_screen	*xs = X11_SCREEN(s);
	char			*c = f, *t;

	*size = 0;
	if (*c != '+')
		return (false);
	c++;
	if (*c != '@')
		return (false);
	c++;
	if ((*c == 'b') && (*(c + 1) == 'g') && (*(c + 2) == '=')) {
		*n = strtol((c + 3), &t, 10);
		*size = t - f + 1;
		if (*t == ';' && *n >= 0 && *n < xs->c[SWM_S_COLOR_BAR].count)
			return (true);
		else
			return (false);
	}

	if ((*c == 'f') && (*(c + 1) == 'g') && (*(c + 2) == '=')) {
		*n = strtol((c + 3), &t, 10);
		*size = t - f + 1;
		if (*t == ';' && *n >= 0 &&
		    *n < xs->c[SWM_S_COLOR_BAR_FONT].count)
			return (true);
		else
			return (false);
	}

	if ((*c == 'f') && (*(c + 1) == 'n') && (*(c + 2) == '=')) {
		if (bar_font_legacy)
			return (false);
		*n = strtol((c + 3), &t, 10);
		*size = t - f + 1;
		if (*t == ';' && *n >= 0 && *n < num_xftfonts)
			return (true);
		else
			return (false);
	}

	if ((*c == 's') && (*(c + 1) == 't') && (*(c + 2) == 'p') &&
	    (*(c + 3) == ';')) {
		*size = 6;
		return (true);
	}

	return (false);
}

static int
get_character_font(struct swm_screen *s, FcChar32 c, int pref)
{
	struct x11_screen	*xs = X11_SCREEN(s);
	int			 i;

	if (bar_font_legacy)
		return (0);

	/* Try special font for PUA codepoints. */
	if (font_pua_index && xs->bar_xftfonts[font_pua_index] &&
	    ((0xe000 <= c && c <= 0xf8ff) || (0xf0000 <= c && c <= 0xffffd) ||
	    (0x100000 <= c && c <= 0x10fffd)) &&
	    XftCharExists(display, xs->bar_xftfonts[font_pua_index], c))
		return (font_pua_index);

	if (pref >= num_xftfonts)
		pref = -1;

	/* Try specified font. */
	if (pref >= 0 && xs->bar_xftfonts[pref] &&
	    XftCharExists(display, xs->bar_xftfonts[pref], c))
		return (pref);

	/* Search the rest, from the top. */
	for (i = 0; i < num_xftfonts; i++)
		if (i != pref && xs->bar_xftfonts[i] &&
		    XftCharExists(display, xs->bar_xftfonts[i], c))
			return (i);

	/* Fallback to the specified font, if valid. */
	if (pref >= 0)
		return (pref);

	return (0);
}

static void
bar_parse_markup(struct swm_screen *s, struct bar_section *sect)
{
	struct x11_screen	*xs = X11_SCREEN(s);
	XRectangle		ibox, lbox;
	XGlyphInfo		info;
	struct text_fragment	*frag;
	int			i = 0, len = 0, stop = 0, fmtlen, termfrag = 0;
	int			idx, fn, fg, bg;
	FcChar32		c;
	char			*fmt;
	size_t			sz;

	sect->text_width = 0;
	sect->nfrags = 0;
	frag = sect->frag;
	frag[0].text = sect->fmtrep;
	frag[0].length = 0;
	frag[0].font = fn = 0;
	frag[0].width = 0;
	frag[0].bg = bg = 0;
	frag[0].fg = fg = 0;

	fmt = sect->fmtrep;
	fmtlen = strlen(fmt);

	if (bar_font_legacy) {
		TEXTEXTENTS(bar_fs, fmt, fmtlen, &ibox, &lbox);
		sect->height = lbox.height;
		sect->ypos = lbox.y;
	}

	while (*fmt != '\0') {
		/* Handle markup sequences. */
		if (*fmt == '+' && !stop) {
			if (*(fmt+1) == '@' && scan_markup(s, fmt, &idx, &sz)) {
				if ((*(fmt+2) == 'f') && (*(fmt+3) == 'n'))
					fn = idx;
				else if ((*(fmt+2) == 'f') && (*(fmt+3) == 'g'))
					fg = idx;
				else if ((*(fmt+2) == 'b') && (*(fmt+3) == 'g'))
					bg = idx;
				else if ((*(fmt+2) == 's') && (*(fmt+3) == 't')
				    && (*(fmt+4) == 'p'))
					stop = 1;

				/* Eat markup. */
				fmt += sz;
				fmtlen -= sz;
				termfrag = 1;
				continue;
			} else if (*(fmt+1) == '+') {
				/* Eat escape. */
				fmt++;
				fmtlen--;
				termfrag = 1;
			}
		}

		/* Decode current character. */
		len = FcUtf8ToUcs4((FcChar8 *)fmt, &c, fmtlen);
		if (len <= 0)
			break;

		idx = get_character_font(s, c, fn);
		if (idx != frag[i].font || termfrag) {
			/* Terminate current fragment. */
			if (frag[i].length > 0) {
				if (bar_font_legacy) {
					TEXTEXTENTS(bar_fs, frag[i].text,
					    frag[i].length, &ibox, &lbox);
					frag[i].width = lbox.width;
				} else {
					XftTextExtentsUtf8(display,
					    xs->bar_xftfonts[frag[i].font],
					    (FcChar8 *)frag[i].text,
					    frag[i].length, &info);
					frag[i].width = info.xOff;
				}
				sect->text_width += frag[i].width;
				i++;
				if (i == SWM_TEXTFRAGS_MAX)
					break;
			}

			/* Begin new fragment. */
			frag[i].text = fmt;
			frag[i].length = 0;
			frag[i].font = idx;
			frag[i].fg = fg;
			frag[i].bg = bg;
			termfrag = 0;
		}

		frag[i].length += len;
		fmt += len;
		fmtlen -= len;
	}

	if ((frag[i].length > 0) && (i < SWM_TEXTFRAGS_MAX)) {
		/* Process last text fragment */
		if (bar_font_legacy) {
			TEXTEXTENTS(bar_fs, frag[i].text, frag[i].length, &ibox,
			    &lbox);
			frag[i].width = lbox.width;
		} else {
			XftTextExtentsUtf8(display,
			    xs->bar_xftfonts[frag[i].font],
			    (FcChar8 *)frag[i].text, frag[i].length, &info);
			frag[i].width = info.xOff;
		}
		sect->text_width += frag[i].width;
		i++;
	}

	sect->nfrags = i;
}

/* --- bar_print_layout ------------------------------------------------------
 *
 * Multi-section, markup-aware renderer.  Lays out bsect[] (produced by
 * bar_split_format()/bar_replace()) left to right across the bar width,
 * parses markup in each section, then draws every fragment with its
 * resolved font/color.
 */
static void
bar_print_layout(struct swm_region *r)
{
	struct x11_screen	*xs = X11_SCREEN(r->s);
	struct x11_bar		*bar = X11_REGION(r)->bar;
	struct bar_section	*bsect;
	struct text_fragment	*frag;
	xcb_rectangle_t		rect;
	xcb_point_t		points[5];
	XftDraw			*xft_draw = NULL;
	XRectangle		x_rect;
	XftFont			*xf;
	GC			draw = 0;
	XGCValues		gcvd;
	uint32_t		gcv[2];
	int			xpos, i, j, numsect;
	int			bd_type, bg, bg_type, fg, fg_type, fn;
	int			space, remain, weight;

	bsect = bar_get_sections(&numsect);

	space = WIDTH(r) - 2 * (bar_border_width + bar_padding_horizontal);
	weight = 0;

	/* Parse markup sequences in each section  */
	for (i = 0; i < numsect; i++) {
		bar_parse_markup(r->s, bsect + i);
		if (bsect[i].fit_to_text) {
			bsect[i].width = bsect[i].text_width + 2 *
			    SWM_BAR_OFFSET;
			space -= bsect[i].width;
		} else
			weight += bsect[i].weight;
	}

	/* Calculate width for each text justified section  */
	remain = space;
	j = -1;
	for (i = 0; i < numsect; i++)
		if (!bsect[i].fit_to_text && weight > 0) {
			bsect[i].width = bsect[i].weight * space / weight;
			remain -= bsect[i].width;
			j = i;
		}

	/* Add any space that was rounded off to the last section. */
	if (j != -1)
		bsect[j].width += remain;

	/* Calculate starting position of each section and text */
	xpos = bar_padding_horizontal;
	for (i = 0; i < numsect; i++) {
		bsect[i].start = xpos;
		if (bsect[i].fit_to_text)
			bsect[i].text_start = bsect[i].start + SWM_BAR_OFFSET;
		else {
			if (bsect[i].justify == SWM_BAR_JUSTIFY_LEFT)
				bsect[i].text_start = bsect[i].start +
				    SWM_BAR_OFFSET;
			else if (bsect[i].justify ==  SWM_BAR_JUSTIFY_RIGHT)
				bsect[i].text_start = bsect[i].start +
				    bsect[i].width -
				    bsect[i].text_width - SWM_BAR_OFFSET;
			else
				bsect[i].text_start = bsect[i].start +
				    (bsect[i].width - bsect[i].text_width) / 2;
		}

		/* Don't overflow text to the left */
		if (bsect[i].text_start < (bsect[i].start + SWM_BAR_OFFSET))
			bsect[i].text_start = bsect[i].start + SWM_BAR_OFFSET;

		xpos += bsect[i].width;
	}

	/* Create drawing context */
	if (bar_font_legacy) {
		gcvd.graphics_exposures = 0;
		draw = XCreateGC(display, bar->buffer, GCGraphicsExposures,
		    &gcvd);
	} else {
		xft_draw = XftDrawCreate(display, bar->buffer, xs->xvisual,
		    xs->colormap);
		if (xft_draw == NULL)
			return;
	}

	/* Setup default fg/bg index type */
	if (win_free(r->s->focus) && r->s->r_focus == r) {
		fg_type = SWM_S_COLOR_BAR_FONT_FREE;
		bg_type = SWM_S_COLOR_BAR_FREE;
		bd_type = SWM_S_COLOR_BAR_BORDER_FREE;
	} else if (ws_focused(r->ws)) {
		fg_type = SWM_S_COLOR_BAR_FONT;
		bg_type = SWM_S_COLOR_BAR;
		bd_type = SWM_S_COLOR_BAR_BORDER;
	} else {
		fg_type = SWM_S_COLOR_BAR_FONT_UNFOCUS;
		bg_type = SWM_S_COLOR_BAR_UNFOCUS;
		bd_type = SWM_S_COLOR_BAR_BORDER_UNFOCUS;
	}

	/* Paint entire bar with default background color */
	rect.x = bar_border_width;
	rect.y = bar_border_width;
	rect.width = WIDTH(bar);
	rect.height = HEIGHT(bar);
	gcv[0] = getcolorpixel(r->s, bg_type, 0);
	xcb_change_gc(conn, xs->gc, XCB_GC_FOREGROUND, gcv);
	xcb_poly_fill_rectangle(conn, bar->buffer, xs->gc, 1, &rect);

	/* Draw border. */
	if (bar_border_width > 0) {
		points[0].x = points[0].y = bar_border_width / 2;
		points[1].x = bar_border_width + WIDTH(bar) + points[0].x;
		points[1].y = points[0].y;
		points[2].x = points[1].x;
		points[2].y = bar_border_width + HEIGHT(bar) + points[0].y;
		points[3].x = points[0].x;
		points[3].y = points[2].y;
		points[4] = points[0];
		gcv[0] = getcolorpixel(r->s, bd_type, 0);
		gcv[1] = bar_border_width;
		xcb_change_gc(conn, xs->gc,
		    XCB_GC_FOREGROUND | XCB_GC_LINE_WIDTH, gcv);
		xcb_poly_line(conn, XCB_COORD_MODE_ORIGIN, bar->buffer,
		    xs->gc, 5, points);
	}

	/* Display the text for each section */
	for (i = 0; i < numsect; i++) {
		rect.x = bar_border_width + bsect[i].start;
		rect.y = bar_border_width;
		rect.width = bsect[i].width;
		rect.height = HEIGHT(bar);

		/* No space to draw that section */
		if (rect.width < 1)
			continue;

		/* No space to draw anything else */
		if (rect.width < SWM_BAR_OFFSET)
			continue;

		/* Set the clip rectangle to avoid text overflow */
		x_rect.x = rect.x;
		x_rect.y = rect.y;
		x_rect.width = rect.width;
		x_rect.height = rect.height;
		if (bar_font_legacy)
			XSetClipRectangles(display, draw, 0, 0, &x_rect, 1,
			    YXBanded);
		else
			XftDrawSetClipRectangles(xft_draw, 0, 0, &x_rect, 1);

		/* Draw the text fragments in the current section */
		xpos = bar_border_width + bsect[i].text_start;
		for (j = 0; j < bsect[i].nfrags; j++) {
			frag = bsect[i].frag + j;
			fn = frag->font;
			fg = frag->fg;
			bg = frag->bg;

			/* Paint background color of the text fragment  */
			if (bg != 0) {
				rect.x = xpos;
				rect.width = frag->width;
				gcv[0] = getcolorpixel(r->s, bg_type, bg);
				xcb_change_gc(conn, xs->gc, XCB_GC_FOREGROUND,
				    gcv);
				xcb_poly_fill_rectangle(conn, bar->buffer,
				    xs->gc, 1, &rect);
			}

			/* Draw text  */
			if (bar_font_legacy) {
				XSetForeground(display, draw,
				    getcolorpixel(r->s, fg_type, fg));
				DRAWSTRING(display, bar->buffer, bar_fs,
				    draw, xpos, bar_border_width +
				    (bar_fs_extents->max_logical_extent.height
				    - bsect[i].height) / 2 - bsect[i].ypos,
				    frag->text, frag->length);
			} else {
				xf = xs->bar_xftfonts[fn];
				XftDrawStringUtf8(xft_draw, getcolorxft(r->s,
				    fg_type, fg), xf, xpos, bar_border_width +
				    (HEIGHT(bar) + xf->height) / 2
				    - xf->descent, (FcChar8 *)frag->text,
				    frag->length);
			}

			xpos += frag->width;
		}
	}

	if (bar_font_legacy)
		XFreeGC(display, draw);
	else
		XftDrawDestroy(xft_draw);

	/* blt */
	XFlush(display);
	xcb_copy_area(conn, bar->buffer, bar->id, xs->gc, 0, 0, 0, 0,
	    WIDTH(bar) + 2 * bar_border_width,
	    HEIGHT(bar) + 2 * bar_border_width);
}

/* --- bar_draw ------------------------------------------------------------ */

/*
 * bar_draw: Render a bar's content.
 *
 * Expands the format string (bar_fmt_expand/bar_fmt/bar_replace, all in
 * libswm's bar_fmt.c), splits it into sections (bar_split_format()), then
 * renders each section's text with bar_print_layout() (Xft or legacy
 * XFontSet, depending on bar_font_legacy).
 */
void
bar_draw(struct x11_bar *bar)
{
	struct swm_region	*r;
	struct bar_section	*bsect;
	char			 fmtexp[SWM_BAR_MAX], fmtnew[SWM_BAR_MAX];
	char			 fmtact[SWM_BAR_MAX * 2];
	int			 i, numsect;

	if (bar == NULL)
		return;

	r = bar->r;

	if (!bar_enabled || !r->ws->bar_enabled || bar->disabled) {
		xcb_unmap_window(conn, bar->id);
		return;
	}

	/* expand the format by first passing it through strftime(3) */
	bar_fmt_expand(fmtexp, sizeof fmtexp);

	xcb_map_window(conn, bar->id);

	if (startup_exception) {
		snprintf(fmtexp, sizeof fmtexp, "exception: %s",
		    startup_exception);
		if (bar_font_legacy)
			bar_print_legacy(r, fmtexp);
		else
			bar_print(r, fmtexp);
		return;
	}

	bar_fmt(fmtexp, fmtnew, r, sizeof fmtnew);
	if (bar_action_expand) {
		bar_replace_action(fmtnew, fmtact, r, sizeof fmtact);
		bar_split_format(fmtact);
	} else
		bar_split_format(fmtnew);

	bsect = bar_get_sections(&numsect);
	for (i = 0; i < numsect; i++)
		bar_replace(bsect[i].fmtsplit, bsect[i].fmtrep, r,
		    sizeof bsect[i].fmtrep);

	bar_print_layout(r);

	DNPRINTF(SWM_D_BAR, "win %#x\n", bar->id);
}

/* --- bar_update ---------------------------------------------------------- */

void
bar_update(void)
{
	int	i;

	for (i = 0; i < num_screens; i++) {
		struct swm_region	*r;
		TAILQ_FOREACH(r, &screens[i].base.rl, entry)
			if (X11_REGION(r)->bar)
				bar_draw(X11_REGION(r)->bar);
	}
}

/* --- bar_extra ----------------------------------------------------------- */

static void
kill_bar_extra_atexit(void)
{
	if (bar_pid)
		kill(bar_pid, SIGTERM);
}

void
bar_extra_setup(void)
{
	int	fd, bar_pipe[2];

	/* Do this here because the conf file is in memory. */
	if (!bar_extra && bar_argv[0]) {
		/* Launch external status app. */
		bar_extra = true;
		if (pipe(bar_pipe) == -1)
			err(1, "pipe error");
		/* Read must not block or the WM will hang. */
		socket_setnonblock(bar_pipe[0]);

		if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
			err(1, "could not disable SIGPIPE");

		switch (bar_pid = fork()) {
		case -1:
			warn("cannot fork");
			close(bar_pipe[0]);
			close(bar_pipe[1]);
			return;
		case 0: /* child */
			close(bar_pipe[0]);

			/* Isolate stdin. */
			if ((fd = open(_PATH_DEVNULL, O_RDONLY, 0)) == -1) {
				warn("open /dev/null");
				_exit(1);
			}
			if (dup2(fd, STDIN_FILENO) == -1) {
				warn("dup2 stdin");
				_exit(1);
			}
			if (fd > STDERR_FILENO)
				close(fd);

			/* Reassign stdout to write end of pipe. */
			if (dup2(bar_pipe[1], STDOUT_FILENO) == -1) {
				warn("dup2 stdout");
				_exit(1);
			}
			if (bar_pipe[1] > STDERR_FILENO)
				close(bar_pipe[1]);

			setsid();
			signal(SIGPIPE, SIG_DFL);
			{
				sigset_t	set;
				sigemptyset(&set);
				sigprocmask(SIG_SETMASK, &set, NULL);
			}
			closefrom(STDERR_FILENO + 1);

			execvp(bar_argv[0], bar_argv);
			warn("%s external app failed", bar_argv[0]);
			_exit(1);
			break;
		default: /* parent */
			close(bar_pipe[1]);

			/* Reassign stdin to read end of pipe. */
			if (dup2(bar_pipe[0], STDIN_FILENO) == -1)
				err(1, "dup2");
			if (bar_pipe[0] > STDERR_FILENO)
				close(bar_pipe[0]);
			break;
		}

		atexit(kill_bar_extra_atexit);
	}
}

void
bar_extra_stop(void)
{
	if (bar_pid) {
		kill(bar_pid, SIGTERM);
		bar_pid = 0;
	}
	bar_ext[0] = '\0';
	bar_extra = false;
}

/*
 * bar_extra_update: Read external script output from stdin.
 *
 * Returns 1 if bar_ext was updated; otherwise 0.
 */
int
bar_extra_update(void)
{
	size_t	len;
	char	b[SWM_BAR_MAX];
	bool	changed = false;

	if (!bar_extra)
		return (changed);

	while (fgets(b, sizeof(b), stdin) != NULL) {
		if (bar_enabled) {
			len = strlen(b);
			if (len > 0 && b[len - 1] == '\n') {
				b[--len] = '\0';

				/* Clear and update bar_ext. */
				bar_ext[0] = '\0';
				strlcat(bar_ext, b, SWM_BAR_MAX);
				changed = true;
			}
		}
	}

	if (errno != EAGAIN) {
		warn("bar_action failed");
		bar_extra_stop();
		changed = true;
	}

	return (changed);
}
