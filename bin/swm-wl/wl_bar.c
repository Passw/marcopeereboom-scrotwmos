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
 * Wayland backend status bar.
 *
 * Renders a solid-color rectangle as the bar background using the wlroots
 * scene graph API, overlaid with text rendered via FreeType2/fontconfig.
 *
 * The text pipeline:
 * 1. fontconfig resolves a font pattern to a font file.
 * 2. FreeType loads the font and renders glyphs to bitmaps.
 * 3. Glyphs are composited into an ARGB8888 pixel buffer.
 * 4. The pixel buffer is wrapped in a wlr_buffer and displayed
 *    via a wlr_scene_buffer in the scene graph.
 *
 * swm_stack() already adjusts the tiling geometry for bar_height when
 * bar_enabled && ws->bar_enabled, so this file only manages the visual
 * bar and its position/visibility.
 */

#include "wl.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>

/*
 * Bar background color: black by default (matches spectrwm).  Overridden
 * by setconfcolor()/setconfcolorlist() (stubs.c) from bar_color.
 */
uint8_t		bar_bg_r = 0x00;
uint8_t		bar_bg_g = 0x00;
uint8_t		bar_bg_b = 0x00;
#define BAR_BG_PIXEL	(0xff000000u | ((uint32_t)bar_bg_r << 16) |	\
			    ((uint32_t)bar_bg_g << 8) | (uint32_t)bar_bg_b)

/*
 * Bar text color: light gray by default (matches spectrwm rgb:a0/a0/a0).
 * Overridden from bar_font_color.
 */
uint8_t		bar_fg_r = 0xa0;
uint8_t		bar_fg_g = 0xa0;
uint8_t		bar_fg_b = 0xa0;

/*
 * Bar border color: teal by default (matches spectrwm rgb:00/80/80).
 * Overridden from bar_border color config.
 */
uint8_t		bar_border_r = 0x00;
uint8_t		bar_border_g = 0x80;
uint8_t		bar_border_b = 0x80;

/*
 * Bar border unfocused color (matches spectrwm rgb:00/40/40).
 */
uint8_t		bar_border_unfocus_r = 0x00;
uint8_t		bar_border_unfocus_g = 0x40;
uint8_t		bar_border_unfocus_b = 0x40;

/*
 * Bar background color for unfocused workspace (same default as bar_bg).
 */
uint8_t		bar_bg_unfocus_r = 0x00;
uint8_t		bar_bg_unfocus_g = 0x00;
uint8_t		bar_bg_unfocus_b = 0x00;

/*
 * Bar text color for unfocused workspace (same default as bar_fg).
 */
uint8_t		bar_fg_unfocus_r = 0xa0;
uint8_t		bar_fg_unfocus_g = 0xa0;
uint8_t		bar_fg_unfocus_b = 0xa0;

/*
 * Bar background color for free (floating focus) workspace
 * (same default as bar_bg).
 */
uint8_t		bar_bg_free_r = 0x00;
uint8_t		bar_bg_free_g = 0x00;
uint8_t		bar_bg_free_b = 0x00;

/*
 * Bar text color for free (floating focus) workspace
 * (same default as bar_fg).
 */
uint8_t		bar_fg_free_r = 0xa0;
uint8_t		bar_fg_free_g = 0xa0;
uint8_t		bar_fg_free_b = 0xa0;

/*
 * Bar border color for free (floating focus) workspace
 * (same default as bar_border).
 */
uint8_t		bar_border_free_r = 0x00;
uint8_t		bar_border_free_g = 0x80;
uint8_t		bar_border_free_b = 0x80;

/*
 * Bar selected background color (matches spectrwm rgb:00/80/80).
 * Used for the current workspace indicator.
 */
uint8_t		bar_bg_sel_r = 0x00;
uint8_t		bar_bg_sel_g = 0x80;
uint8_t		bar_bg_sel_b = 0x80;

/*
 * Bar selected font color (matches spectrwm default: black).
 */
uint8_t		bar_fg_sel_r = 0x00;
uint8_t		bar_fg_sel_g = 0x00;
uint8_t		bar_fg_sel_b = 0x00;

/* Default bar height when libswm hasn't set one yet. */
#define BAR_HEIGHT_DEFAULT	24

/*
 * Get the effective output scale for bar rendering.
 * Returns wayland_scale if set, otherwise 1.
 */
static float
bar_get_scale(void)
{
	extern float	wayland_scale;

	return ((wayland_scale > 0) ? wayland_scale : 1.0f);
}

/* --- Custom wlr_buffer for pixel data ------------------------------------ */

struct bar_pixbuf {
	struct wlr_buffer	base;
	uint32_t		*data;
	size_t			stride;
};

static void
bar_pixbuf_destroy(struct wlr_buffer *buf)
{
	struct bar_pixbuf	*pb;

	pb = wl_container_of(buf, pb, base);
	free(pb->data);
	free(pb);
}

static bool
bar_pixbuf_begin_data_ptr_access(struct wlr_buffer *buf, uint32_t flags,
    void **data, uint32_t *format, size_t *stride)
{
	struct bar_pixbuf	*pb;

	(void)flags;
	pb = wl_container_of(buf, pb, base);
	*data = pb->data;
	*format = DRM_FORMAT_ARGB8888;
	*stride = pb->stride;
	return (true);
}

static void
bar_pixbuf_end_data_ptr_access(struct wlr_buffer *buf)
{
	/* Nothing to do; pixel data stays valid until destroy. */
	(void)buf;
}

static const struct wlr_buffer_impl bar_pixbuf_impl = {
	.destroy = bar_pixbuf_destroy,
	.begin_data_ptr_access = bar_pixbuf_begin_data_ptr_access,
	.end_data_ptr_access = bar_pixbuf_end_data_ptr_access,
};

/*
 * Allocate a pixel buffer with the given dimensions, filled with the
 * bar background color.
 */
static struct bar_pixbuf *
bar_pixbuf_create(int w, int h)
{
	struct bar_pixbuf	*pb;
	size_t			 npx;
	size_t			 i;

	if (w <= 0 || h <= 0)
		errx(1, "bar_pixbuf_create: invalid dimensions %dx%d", w, h);

	pb = calloc(1, sizeof(*pb));
	if (pb == NULL)
		err(1, "bar_pixbuf_create: calloc");

	npx = (size_t)w * (size_t)h;
	pb->data = calloc(npx, sizeof(uint32_t));
	if (pb->data == NULL)
		err(1, "bar_pixbuf_create: pixel data");

	pb->stride = (size_t)w * sizeof(uint32_t);

	for (i = 0; i < npx; i++)
		pb->data[i] = BAR_BG_PIXEL;

	wlr_buffer_init(&pb->base, &bar_pixbuf_impl, w, h);
	return (pb);
}

/* --- Static state -------------------------------------------------------- */

/*
 * One bar per region, spectrwm-style.  Instances are created lazily by
 * bar_update() for every region in the screen's region list and torn
 * down when their region disappears (output removal).  All bar trees
 * live under bar_root so blanking/z-order is a single node toggle.
 */
struct wl_bar {
	TAILQ_ENTRY(wl_bar)	 entry;
	struct swm_region	*r;		/* owning region */
	struct wlr_scene_tree	*tree;
	struct wlr_scene_rect	*rect;		/* background */
	struct wlr_scene_rect	*border[4];	/* top, bottom, left, right */
	struct wlr_scene_buffer	*scbuf;		/* text buffer */
};
static TAILQ_HEAD(wl_bar_list, wl_bar) bars = TAILQ_HEAD_INITIALIZER(bars);
static struct wlr_scene_tree	*bar_root;

/* FreeType state. */
static FT_Library		 ft_lib;
static FT_Face			 ft_face;
static bool			 ft_ready;

/* True while a menu (wmenu) is active; prevents bar_update from re-enabling. */
static bool			 bar_blanked;

/* Actual font pixel size after bitmap strike selection. */
int				 bar_font_pixel_size;

/* Resolved font family name from fontconfig match (for Pango/wmenu). */
char				 bar_font_family[256];

/* --- UTF-8 decoder ------------------------------------------------------- */

/*
 * Decode one UTF-8 character from *p.  Returns the number of bytes
 * consumed and writes the codepoint to *cp.  On invalid input, returns
 * 1 and sets *cp to U+FFFD.
 */
static int
utf8_decode(const unsigned char *p, uint32_t *cp)
{
	if (p[0] < 0x80) {
		*cp = p[0];
		return (1);
	}
	if ((p[0] & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x1f) << 6) |
		    (uint32_t)(p[1] & 0x3f);
		if (*cp < 0x80)
			goto bad;	/* overlong */
		return (2);
	}
	if ((p[0] & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 &&
	    (p[2] & 0xc0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x0f) << 12) |
		    ((uint32_t)(p[1] & 0x3f) << 6) |
		    (uint32_t)(p[2] & 0x3f);
		if (*cp < 0x800 || (*cp >= 0xd800 && *cp <= 0xdfff))
			goto bad;	/* overlong or surrogate */
		return (3);
	}
	if ((p[0] & 0xf8) == 0xf0 && (p[1] & 0xc0) == 0x80 &&
	    (p[2] & 0xc0) == 0x80 && (p[3] & 0xc0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x07) << 18) |
		    ((uint32_t)(p[1] & 0x3f) << 12) |
		    ((uint32_t)(p[2] & 0x3f) << 6) |
		    (uint32_t)(p[3] & 0x3f);
		if (*cp < 0x10000 || *cp > 0x10ffff)
			goto bad;	/* overlong or out of range */
		return (4);
	}
bad:
	*cp = 0xfffd;
	return (1);
}

/* --- Text measurement and rendering -------------------------------------- */

/*
 * FreeType glyph load flags: use FT_LOAD_TARGET_MONO for bitmap fonts
 * to get crisp 1-bit rendering; scalable fonts use the default anti-aliased
 * mode.
 */
#define FT_GLYPH_FLAGS	(FT_LOAD_RENDER | \
			    (FT_IS_SCALABLE(ft_face) ? 0 : FT_LOAD_TARGET_MONO))

/*
 * Measure the pixel width of a UTF-8 string rendered with FreeType.
 * Skips +@...; markup sequences and collapses "++" to a single "+".
 */
static int
measure_text_width(const char *text)
{
	const unsigned char	*p;
	uint32_t		 cp;
	int			 len, width;
	FT_UInt			 glyph_idx;
	bool			 stop;

	if (!ft_ready)
		return (0);

	width = 0;
	stop = false;
	p = (const unsigned char *)text;

	while (*p != '\0') {
		/* Skip markup: +@....; sequences. */
		if (!stop && p[0] == '+' && p[1] == '@') {
			if (p[2] == 's' && p[3] == 't' &&
			    p[4] == 'p' && p[5] == ';') {
				p += 6;
				stop = true;
				continue;
			}
			p += 2;
			while (*p != '\0' && *p != ';')
				p++;
			if (*p == ';')
				p++;
			continue;
		}

		/* Unescape "++" to single "+". */
		if (!stop && p[0] == '+' && p[1] == '+')
			p++;

		len = utf8_decode(p, &cp);
		p += len;

		glyph_idx = FT_Get_Char_Index(ft_face, cp);
		if (FT_Load_Glyph(ft_face, glyph_idx,
		    FT_LOAD_DEFAULT | (FT_IS_SCALABLE(ft_face) ? 0 :
		    FT_LOAD_TARGET_MONO)) != 0)
			continue;

		width += (int)(ft_face->glyph->advance.x >> 6);
	}

	return (width);
}

/*
 * Render a UTF-8 string into an existing pixel buffer at a given X offset.
 * Glyphs are clipped to [x_clip_min, x_clip_max) horizontally.
 * Skips +@...; markup and collapses "++" to "+".
 */
static void
render_text_into(struct bar_pixbuf *pb, const char *text, int x_start,
    int x_clip_min, int x_clip_max, int buf_width, int buf_height)
{
	const unsigned char	*p;
	uint32_t		 cp;
	int			 len, x_off, y_base;
	int			 asc, desc, font_h;
	FT_UInt			 glyph_idx;
	FT_GlyphSlot		 slot;
	FT_Bitmap		*bmp;
	unsigned int		 row, col;
	int			 gx, gy, px, py;
	uint8_t			 alpha;
	uint32_t		 r, g, b;
	uint8_t			 fg_r, fg_g, fg_b;
	uint8_t			 bg_r, bg_g, bg_b;
	bool			 stop_markup;

	if (!ft_ready)
		return;

	/* Current foreground/background (may change via +@ markup). */
	fg_r = bar_fg_r;
	fg_g = bar_fg_g;
	fg_b = bar_fg_b;
	bg_r = bar_bg_r;
	bg_g = bar_bg_g;
	bg_b = bar_bg_b;
	stop_markup = false;

	/* Compute baseline for vertical centering. */
	asc = (int)(ft_face->size->metrics.ascender >> 6);
	desc = (int)(ft_face->size->metrics.descender >> 6);
	font_h = asc - desc;
	y_base = (buf_height - font_h) / 2 + asc;

	x_off = x_start;
	p = (const unsigned char *)text;

	while (*p != '\0') {
		/* Parse +@...; markup sequences (unless stopped). */
		if (!stop_markup && p[0] == '+' && p[1] == '@') {
			const unsigned char	*m = p + 2;

			/*
			 * +@fg=N; — switch foreground color.
			 *   N=0: default bar font color.
			 *   N>0: selected bar font color.
			 * +@bg=N; — switch background color.
			 *   N=0: default bar background.
			 *   N>0: selected bar background.
			 * +@fn=N; — switch font (single font, ignored).
			 * +@stp;  — stop markup processing for
			 *           the rest of this section.
			 */
			if (m[0] == 'f' && m[1] == 'g' && m[2] == '=') {
				int	idx;

				idx = (int)strtol((const char *)m + 3,
				    NULL, 10);
				if (idx > 0) {
					fg_r = bar_fg_sel_r;
					fg_g = bar_fg_sel_g;
					fg_b = bar_fg_sel_b;
				} else {
					fg_r = bar_fg_r;
					fg_g = bar_fg_g;
					fg_b = bar_fg_b;
				}
			} else if (m[0] == 'b' && m[1] == 'g' &&
			    m[2] == '=') {
				int	idx;

				idx = (int)strtol((const char *)m + 3,
				    NULL, 10);
				if (idx > 0) {
					bg_r = bar_bg_sel_r;
					bg_g = bar_bg_sel_g;
					bg_b = bar_bg_sel_b;
				} else {
					bg_r = bar_bg_r;
					bg_g = bar_bg_g;
					bg_b = bar_bg_b;
				}
			} else if (m[0] == 's' && m[1] == 't' &&
			    m[2] == 'p' && m[3] == ';') {
				/* Stop markup processing. */
				p = m + 4;
				stop_markup = true;
				continue;
			}
			/* Skip to end of markup. */
			while (*m != '\0' && *m != ';')
				m++;
			if (*m == ';')
				m++;
			p = m;
			continue;
		}

		/* Unescape "++" to single "+". */
		if (!stop_markup && p[0] == '+' && p[1] == '+')
			p++;

		len = utf8_decode(p, &cp);
		p += len;

		glyph_idx = FT_Get_Char_Index(ft_face, cp);
		if (FT_Load_Glyph(ft_face, glyph_idx, FT_GLYPH_FLAGS) != 0)
			continue;

		slot = ft_face->glyph;
		bmp = &slot->bitmap;
		gx = x_off + slot->bitmap_left;
		gy = y_base - slot->bitmap_top;

		/*
		 * When +@bg=N; changed the background, fill the glyph's
		 * advance columns with the new bg color before blending
		 * text on top, matching the X11 backend's filled rectangle.
		 */
		if (bg_r != bar_bg_r || bg_g != bar_bg_g ||
		    bg_b != bar_bg_b) {
			uint32_t	bgpx;
			int		adv, cx, cy;

			bgpx = 0xff000000u | ((uint32_t)bg_r << 16) |
			    ((uint32_t)bg_g << 8) | (uint32_t)bg_b;
			adv = (int)(slot->advance.x >> 6);
			for (cx = x_off; cx < x_off + adv; cx++) {
				if (cx < x_clip_min || cx >= x_clip_max)
					continue;
				for (cy = 0; cy < buf_height; cy++)
					pb->data[cy * buf_width + cx] = bgpx;
			}
		}

		for (row = 0; row < bmp->rows; row++) {
			for (col = 0; col < bmp->width; col++) {
				px = gx + (int)col;
				py = gy + (int)row;
				if (px < x_clip_min || px >= x_clip_max ||
				    py < 0 || py >= buf_height)
					continue;

				if (bmp->pixel_mode == FT_PIXEL_MODE_MONO) {
					/*
					 * 1-bit mono bitmap: each byte holds
					 * 8 pixels, MSB first.
					 */
					unsigned int byte_idx, bit_idx;

					byte_idx = row *
					    (unsigned int)abs(bmp->pitch) +
					    col / 8;
					bit_idx = 7 - (col % 8);
					if (!(bmp->buffer[byte_idx] &
					    (1u << bit_idx)))
						continue;
					alpha = 255;
				} else {
					/* 8-bit gray bitmap. */
					alpha = bmp->buffer[
					    row *
					    (unsigned int)abs(bmp->pitch) +
					    col];
					if (alpha == 0)
						continue;
				}

				/*
				 * Blend text color onto current background.
				 * All pixels remain fully opaque (A=0xff).
				 */
				r = ((uint32_t)fg_r * alpha +
				    (uint32_t)bg_r * (255u - alpha)) / 255u;
				g = ((uint32_t)fg_g * alpha +
				    (uint32_t)bg_g * (255u - alpha)) / 255u;
				b = ((uint32_t)fg_b * alpha +
				    (uint32_t)bg_b * (255u - alpha)) / 255u;
				pb->data[py * buf_width + px] =
				    0xff000000u | (r << 16) | (g << 8) | b;
			}
		}

		x_off += (int)(slot->advance.x >> 6);
		if (x_off >= x_clip_max)
			break;
	}
}

/* --- Font initialization ------------------------------------------------- */

/*
 * Extract pixelsize from a fontconfig pattern string using FcNameParse.
 * Returns the value, or 0 if not found.
 */
static int
parse_pixelsize(const char *pattern)
{
	const char	*p;
	long		 v;

	/*
	 * The tree's font idiom is "Family:...:pixelsize=N" or ":size=N"
	 * (points, but the bar treats them as pixels here).  pixelsize wins;
	 * parse it by hand -- no fontconfig on the dom0.
	 */
	if ((p = strstr(pattern, "pixelsize=")) != NULL)
		p += sizeof("pixelsize=") - 1;
	else if ((p = strstr(pattern, "size=")) != NULL)
		p += sizeof("size=") - 1;
	else
		return (0);

	v = strtol(p, NULL, 10);
	if (v > 0 && v <= INT_MAX)
		return ((int)v);
	return (0);
}

/*
 * Try to find a bitmap font file directly when fontconfig rejects it
 * (e.g. Terminus OTB files blocked by 70-no-bitmaps-except-emoji.conf).
 *
 * Scans common font directories for files matching the family name.
 * Returns a strdup'd path on success, NULL on failure.
 */
static char *
find_bitmap_font(const char *family, int pixel_size)
{
	static const char *font_dirs[] = {
		"/usr/share/fonts",
		"/usr/local/share/fonts",
		"/usr/share/X11/fonts",
		NULL
	};
	char		 path[PATH_MAX];
	char		 lc_family[256];
	const char	*d;
	size_t		 i;
	int		 n;

	/* Lowercase the family name for directory matching. */
	for (i = 0; i < sizeof(lc_family) - 1 && family[i] != '\0'; i++)
		lc_family[i] = (char)tolower((unsigned char)family[i]);
	lc_family[i] = '\0';

	for (i = 0; font_dirs[i] != NULL; i++) {
		d = font_dirs[i];

		/* Try: <fontdir>/<family>/ter-u<size>n.otb (Terminus convention). */
		n = snprintf(path, sizeof(path),
		    "%s/%s/ter-u%dn.otb", d, lc_family, pixel_size);
		if (n > 0 && (size_t)n < sizeof(path) && access(path, R_OK) == 0)
			return (strdup(path));

		/* Try bold variant too. */
		n = snprintf(path, sizeof(path),
		    "%s/%s/ter-u%db.otb", d, lc_family, pixel_size);
		if (n > 0 && (size_t)n < sizeof(path) && access(path, R_OK) == 0)
			return (strdup(path));

		/* Generic: pick largest available OTB matching pixel size. */
		n = snprintf(path, sizeof(path),
		    "%s/%s/", d, lc_family);
		if (n > 0 && (size_t)n < sizeof(path)) {
			DIR		*dp;
			struct dirent	*de;
			char		 best_name[NAME_MAX + 1];
			int		 best_ps = 0;

			best_name[0] = '\0';
			dp = opendir(path);
			if (dp == NULL)
				continue;

			while ((de = readdir(dp)) != NULL) {
				int	 ps;
				char	*ep;

				/* Look for ter-uNNn.otb or ter-uNNb.otb */
				if (strncmp(de->d_name, "ter-u", 5) != 0)
					continue;
				ps = (int)strtol(de->d_name + 5, &ep, 10);
				if (ps <= 0 || ep == de->d_name + 5)
					continue;

				/* Pick exact match or closest smaller. */
				if (ps == pixel_size) {
					strlcpy(best_name, de->d_name,
					    sizeof(best_name));
					best_ps = ps;
					break;
				}
				if (ps <= pixel_size && ps > best_ps) {
					strlcpy(best_name, de->d_name,
					    sizeof(best_name));
					best_ps = ps;
				}
			}
			closedir(dp);
			if (best_name[0] != '\0') {
				char	 full[PATH_MAX];
				n = snprintf(full, sizeof(full),
				    "%s%s", path, best_name);
				if (n > 0 && (size_t)n < sizeof(full))
					return (strdup(full));
			}
		}
	}
	return (NULL);
}

static void	bar_font_cleanup(void);

/*
 * isxlfd: return true if the string looks like an X Logical Font
 * Description (14 hyphens, e.g. "-misc-fixed-medium-r-*-*-12-*-*-*-*-*-*-*").
 * XLFD strings require X11's font infrastructure and cannot be used with
 * fontconfig/FreeType directly.
 */
static bool
isxlfd(const char *s)
{
	int	count = 0;

	while ((s = strchr(s, '-')) != NULL) {
		count++;
		s++;
	}
	return (count == 14);
}

/*
 * Try to load a single font pattern via fontconfig, then FreeType.
 * Returns true if a font face was loaded into ft_face.
 */
static bool
try_load_font(const char *pattern, int pixel_size)
{
	char		*bitmap_path;
	bool		 loaded = false;

	/*
	 * Freetype-only: the dom0 links no fontconfig.  fontconfig only
	 * ever pulled freetype + expat (both dropped from the dom0 static
	 * stack), so the bar finds its Terminus bitmap file directly via
	 * find_bitmap_font() below -- the path fontconfig took only as a
	 * fallback before.  The XLFD foundry strip ("xos4 Terminus" ->
	 * "Terminus") is done in that block.
	 */

	/*
	 * Fontconfig failed — try loading a bitmap font file directly,
	 * bypassing fontconfig's rejection rules.
	 */
	{
		char		family[256];
		const char	*p;
		size_t		len;
		const char	*fam;

		p = strchr(pattern, ':');
		len = (p != NULL) ? (size_t)(p - pattern) : strlen(pattern);
		if (len >= sizeof(family))
			len = sizeof(family) - 1;
		memcpy(family, pattern, len);
		family[len] = '\0';

		fam = family;
		if (strncasecmp(fam, "xos4 ", 5) == 0)
			fam += 5;

		strlcpy(bar_font_family, fam, sizeof(bar_font_family));
		bitmap_path = find_bitmap_font(fam,
		    pixel_size > 0 ? pixel_size : 14);
	}

	if (bitmap_path != NULL) {
		if (FT_New_Face(ft_lib, bitmap_path, 0, &ft_face) == 0)
			loaded = true;
		free(bitmap_path);
	}

	return (loaded);
}

static void
bar_font_init(void)
{
	extern char	*bar_fonts;
	extern int	bar_height;
	extern int	bar_border_width;
	const char	*font_list;
	char		*copy, *sp, *tok;
	int		 pixel_size, conf_pixel_size, font_h;
	bool		 font_loaded = false;

	/*
	 * Use bar_fonts from config if set, otherwise default to a
	 * monospace font matching spectrwm's default appearance.
	 */
	font_list = (bar_fonts != NULL && bar_fonts[0] != '\0') ?
	    bar_fonts : "monospace:pixelsize=14";

	/* Extract pixelsize from the first pattern that has one. */
	conf_pixel_size = parse_pixelsize(font_list);

	DNPRINTF(SWM_D_BAR, "bar_font_init: pattern='%s' conf_pixel_size=%d "
	    "bar_height=%d\n", font_list, conf_pixel_size, bar_height);

	/* Clean up previous state on reload. */
	bar_font_cleanup();

	if (FT_Init_FreeType(&ft_lib) != 0) {
		warnx("bar: FreeType init failed");
		return;
	}

	/*
	 * Split the font list on commas (spectrwm convention: comma-separated
	 * fallback list) and try each entry in order until one loads.
	 * XLFD strings (14 hyphens) are X11-only; skip them with a warning.
	 */
	if ((sp = copy = strdup(font_list)) == NULL)
		err(1, "bar_font_init: strdup");

	while ((tok = strsep(&sp, ",")) != NULL) {
		/* Strip leading whitespace. */
		while (*tok == ' ' || *tok == '\t')
			tok++;
		if (*tok == '\0')
			continue;

		if (isxlfd(tok)) {
			DNPRINTF(SWM_D_BAR, "skipping XLFD font: %s\n", tok);
			continue;
		}

		/* Get pixelsize from this specific entry if available. */
		if (conf_pixel_size <= 0)
			conf_pixel_size = parse_pixelsize(tok);

		if (try_load_font(tok, conf_pixel_size)) {
			font_loaded = true;
			break;
		}
	}
	free(copy);

	if (!font_loaded) {
		warnx("bar: no usable font found for '%s'", font_list);
		FT_Done_FreeType(ft_lib);
		ft_lib = NULL;
		return;
	}

	/*
	 * Determine pixel size:
	 * 1. Use pixelsize from config pattern if specified.
	 * 2. If bar_height is set, size font to fit within it.
	 * 3. Otherwise default to 14px.
	 */
	if (conf_pixel_size > 0)
		pixel_size = conf_pixel_size;
	else if (bar_height > 0) {
		pixel_size = bar_height * 2 / 3;
		if (pixel_size < 10)
			pixel_size = 10;
		if (pixel_size > bar_height - 4)
			pixel_size = bar_height - 4;
	} else
		pixel_size = 14;

	/*
	 * For scalable fonts (TTF/OTF), FT_Set_Pixel_Sizes works.
	 * For bitmap-only fonts (Terminus OTB), the font has a fixed
	 * set of embedded sizes and FT_Set_Pixel_Sizes fails unless
	 * the exact size is available.  Use FT_Select_Size to pick
	 * the closest available bitmap strike.
	 *
	 * First load at the LOGICAL pixel_size to compute bar_height
	 * from font metrics.  Then reload at the scaled size for
	 * crisp rendering into the physical-resolution buffer.
	 */
	if (FT_IS_SCALABLE(ft_face)) {
		if (FT_Set_Pixel_Sizes(ft_face, 0, (FT_UInt)pixel_size) != 0) {
			warnx("bar: FreeType set pixel sizes failed");
			FT_Done_Face(ft_face);
			FT_Done_FreeType(ft_lib);
			ft_face = NULL;
			ft_lib = NULL;
			return;
		}
	} else if (FT_HAS_FIXED_SIZES(ft_face)) {
		int	best_idx = 0;
		int	best_diff = INT_MAX;
		int	si;

		for (si = 0; si < ft_face->num_fixed_sizes; si++) {
			int	sz = ft_face->available_sizes[si].height;
			int	diff = abs(sz - pixel_size);
			if (diff < best_diff) {
				best_diff = diff;
				best_idx = si;
			}
		}
		if (FT_Select_Size(ft_face, best_idx) != 0) {
			warnx("bar: FT_Select_Size failed for strike %d",
			    best_idx);
			FT_Done_Face(ft_face);
			FT_Done_FreeType(ft_lib);
			ft_face = NULL;
			ft_lib = NULL;
			return;
		}
		pixel_size =
		    ft_face->available_sizes[best_idx].height;
		DNPRINTF(SWM_D_BAR, "bitmap font, selected strike %d "
		    "(size %d)\n", best_idx, pixel_size);
	} else {
		warnx("bar: font has no scalable or fixed sizes");
		FT_Done_Face(ft_face);
		FT_Done_FreeType(ft_lib);
		ft_face = NULL;
		ft_lib = NULL;
		return;
	}

	ft_ready = true;
	bar_font_pixel_size = pixel_size;

	DNPRINTF(SWM_D_BAR, "font loaded: %s, pixel_size=%d\n",
	    ft_face->family_name ? ft_face->family_name : "(unknown)",
	    pixel_size);

	/*
	 * If bar_height was not set, derive it from font metrics
	 * (ascender + descender + border + padding), matching
	 * spectrwm's behavior.  Use LOGICAL (unscaled) metrics so
	 * bar_height is in logical pixels for the layout engine.
	 */
	if (bar_height <= 0) {
		extern int	bar_padding_vertical;

		font_h = (int)(ft_face->size->metrics.height >> 6);
		if (font_h < 1)
			font_h = pixel_size;
		bar_height = font_h +
		    2 * (bar_border_width + bar_padding_vertical);
		if (bar_height < 1)
			bar_height = 1;
	}

	/*
	 * Now scale the font to physical resolution for crisp rendering.
	 * Bitmap fonts can't scale; they render at their native size and
	 * the compositor handles the upscale (inherently blurry).
	 */
	{
		float	scale = bar_get_scale();
		if (scale > 1.0f && FT_IS_SCALABLE(ft_face)) {
			int	phys_size;

			phys_size = (int)(pixel_size * scale + 0.5f);
			FT_Set_Pixel_Sizes(ft_face, 0, (FT_UInt)phys_size);
		}
	}

	DNPRINTF(SWM_D_BAR, "bar_height=%d\n", bar_height);
}

static void
bar_font_cleanup(void)
{
	if (ft_ready) {
		FT_Done_Face(ft_face);
		FT_Done_FreeType(ft_lib);
		ft_ready = false;
	}
	ft_face = NULL;
	ft_lib = NULL;
	/*
	 * Do not call FcFini(); re-initializing fontconfig after FcFini()
	 * is undefined behavior in older versions and has caused crashes
	 * in sway/wlroots.  FcInit() is called once and stays active.
	 */
}

/* --- Internal helpers ---------------------------------------------------- */

/*
 * Reposition and resize the bar rect to match the current output geometry.
 */
static void
bar_reposition(struct wl_bar *b)
{
	extern bool	bar_at_bottom;
	extern int	bar_height;
	extern int	bar_border_width;
	struct swm_region	*r;
	int			 y, bw, w, h;

	r = b->r;
	if (r == NULL)
		return;

	bw = bar_border_width;
	w = WIDTH(r);
	h = bar_height;

	/* Clamp border width to avoid negative inner dimensions. */
	if (w - 2 * bw < 1 || h - 2 * bw < 1)
		bw = 0;

	/* Background rect sits inside the border. */
	wlr_scene_rect_set_size(b->rect, w - 2 * bw, h - 2 * bw);
	wlr_scene_node_set_position(&b->rect->node, bw, bw);

	/* Border rects: top, bottom, left, right. */
	if (b->border[0] != NULL) {
		wlr_scene_rect_set_size(b->border[0], w, bw);           /* top */
		wlr_scene_node_set_position(&b->border[0]->node, 0, 0);

		wlr_scene_rect_set_size(b->border[1], w, bw);           /* bottom */
		wlr_scene_node_set_position(&b->border[1]->node, 0, h - bw);

		wlr_scene_rect_set_size(b->border[2], bw, h - 2 * bw);  /* left */
		wlr_scene_node_set_position(&b->border[2]->node, 0, bw);

		wlr_scene_rect_set_size(b->border[3], bw, h - 2 * bw);  /* right */
		wlr_scene_node_set_position(&b->border[3]->node, w - bw, bw);
	}

	if (bar_at_bottom)
		y = Y(r) + HEIGHT(r) - h;
	else
		y = Y(r);

	wlr_scene_node_set_position(&b->tree->node, X(r), y);
}

/*
 * Build bar sections and compute section layout.
 *
 * Calls the shared format expansion and layout functions in bar_fmt.c,
 * then measures text widths with the Wayland FreeType2 font.
 *
 * Returns the section array and count via bar_get_sections().
 */
static void
bar_build_sections(struct swm_region *r, int avail_width)
{
	struct bar_section	*bs;
	int			 i, n;

	if (r == NULL || r->ws == NULL)
		return;

	/* Expand format string and split into sections. */
	bar_expand_format(r);

	/* Measure each section's text width with FreeType2. */
	bs = bar_get_sections(&n);
	for (i = 0; i < n; i++)
		bs[i].text_width = measure_text_width(bs[i].fmtrep);

	/* Distribute width and position sections. */
	bar_layout_sections(avail_width);
}

/*
 * Render all sections into a pixel buffer, using the layout computed by
 * bar_build_sections().
 */
static struct bar_pixbuf *
render_bar(int width, int height)
{
	struct bar_pixbuf	*pb;
	struct bar_section	*bsect;
	int			 i, numsect, clip_min, clip_max;

	pb = bar_pixbuf_create(width, height);

	if (!ft_ready)
		return (pb);

	bsect = bar_get_sections(&numsect);
	for (i = 0; i < numsect; i++) {
		/* Clip each section to its allocated column. */
		clip_min = bsect[i].start;
		clip_max = bsect[i].start + bsect[i].width;
		if (clip_min < 0)
			clip_min = 0;
		if (clip_max > width)
			clip_max = width;

		render_text_into(pb, bsect[i].fmtrep,
		    bsect[i].text_start, clip_min, clip_max,
		    width, height);
	}

	return (pb);
}

/* --- Reusable text rendering (shared with the lock screen) --------------- */

/*
 * True once a font face is loaded.  Callers that render their own text
 * (the compositor-native lock screen) must check this first: with no font,
 * bar_text_buffer() returns NULL and they fall back to a blank surface.
 */
bool
bar_font_ready(void)
{
	return (ft_ready);
}

/* Pixel width of a UTF-8 string in the loaded font (0 if none). */
int
bar_text_width(const char *text)
{
	return (measure_text_width(text));
}

/* One line's height in pixels (font line advance), 0 if no font. */
int
bar_font_height(void)
{
	int	h;

	if (!ft_ready)
		return (0);
	h = (int)(ft_face->size->metrics.height >> 6);
	if (h < 1)
		h = bar_font_pixel_size;
	return (h);
}

/*
 * Render one line of UTF-8 text -- fg on bg, both ARGB8888 -- into a fresh
 * w*h pixel buffer, with the first glyph placed at x_start and the text
 * vertically centred.  Returns a wlr_buffer whose single reference belongs
 * to the caller (wrap it in a wlr_scene_buffer, then wlr_buffer_drop() the
 * caller's reference), or NULL if no font is loaded.
 *
 * This reuses the bar's FreeType glyph pipeline verbatim by borrowing the
 * bar_fg/bar_bg color globals for the duration, exactly as bar_update_one()
 * does, so the lock screen never reimplements font handling.
 */
struct wlr_buffer *
bar_text_buffer(const char *text, int w, int h, int x_start,
    uint32_t fg_argb, uint32_t bg_argb)
{
	struct bar_pixbuf	*pb;
	uint8_t			 sv_fg_r, sv_fg_g, sv_fg_b;
	uint8_t			 sv_bg_r, sv_bg_g, sv_bg_b;

	if (!ft_ready || w <= 0 || h <= 0)
		return (NULL);

	sv_fg_r = bar_fg_r; sv_fg_g = bar_fg_g; sv_fg_b = bar_fg_b;
	sv_bg_r = bar_bg_r; sv_bg_g = bar_bg_g; sv_bg_b = bar_bg_b;

	bar_fg_r = (uint8_t)((fg_argb >> 16) & 0xff);
	bar_fg_g = (uint8_t)((fg_argb >> 8) & 0xff);
	bar_fg_b = (uint8_t)(fg_argb & 0xff);
	bar_bg_r = (uint8_t)((bg_argb >> 16) & 0xff);
	bar_bg_g = (uint8_t)((bg_argb >> 8) & 0xff);
	bar_bg_b = (uint8_t)(bg_argb & 0xff);

	/* bar_pixbuf_create() pre-fills with BAR_BG_PIXEL == our bg. */
	pb = bar_pixbuf_create(w, h);
	render_text_into(pb, text, x_start, 0, w, w, h);

	bar_fg_r = sv_fg_r; bar_fg_g = sv_fg_g; bar_fg_b = sv_fg_b;
	bar_bg_r = sv_bg_r; bar_bg_g = sv_bg_g; bar_bg_b = sv_bg_b;

	return (&pb->base);
}

/* --- Public API ---------------------------------------------------------- */

/*
 * bar_setup: create scene graph nodes for the bar.  Called early during
 * startup to get the right z-order in the scene tree.  Does NOT init the
 * font — call bar_font_setup() after load_config() so user bar_height
 * and font settings take effect.
 */
void
bar_setup(struct wlr_scene_tree *root)
{
	/* Container for all per-region bars; creation order gives it
	 * its z-slot above the tile tree.  Individual bars are
	 * created lazily by bar_update() once regions exist. */
	bar_root = wlr_scene_tree_create(root);
	if (bar_root == NULL)
		errx(1, "bar_setup: wlr_scene_tree_create");
}

/*
 * Create the scene nodes for one region's bar.  Runs from
 * bar_update() at any point in the compositor's life, so allocation
 * failure only costs this region its bar, never the session.
 */
static struct wl_bar *
bar_create(struct swm_region *r)
{
	struct wl_bar	*b;
	float		 color[4];
	int		 i;

	b = calloc(1, sizeof(*b));
	if (b == NULL) {
		warn("bar_create");
		return (NULL);
	}
	b->r = r;

	b->tree = wlr_scene_tree_create(bar_root);
	if (b->tree == NULL) {
		warnx("bar_create: wlr_scene_tree_create");
		free(b);
		return (NULL);
	}

	/* Border rects (created first so they're behind the bg rect). */
	color[0] = (float)bar_border_r / 255.0f;
	color[1] = (float)bar_border_g / 255.0f;
	color[2] = (float)bar_border_b / 255.0f;
	color[3] = 1.0f;
	for (i = 0; i < 4; i++) {
		b->border[i] = wlr_scene_rect_create(b->tree, 1, 1, color);
		if (b->border[i] == NULL) {
			warnx("bar_create: border rect %d", i);
			wlr_scene_node_destroy(&b->tree->node);
			free(b);
			return (NULL);
		}
	}

	color[0] = (float)bar_bg_r / 255.0f;
	color[1] = (float)bar_bg_g / 255.0f;
	color[2] = (float)bar_bg_b / 255.0f;
	color[3] = 1.0f;

	/* Background rect (inside the border). */
	b->rect = wlr_scene_rect_create(b->tree, 1, 1, color);
	if (b->rect == NULL) {
		warnx("bar_create: wlr_scene_rect_create");
		wlr_scene_node_destroy(&b->tree->node);
		free(b);
		return (NULL);
	}

	TAILQ_INSERT_TAIL(&bars, b, entry);
	return (b);
}

static void
bar_destroy(struct wl_bar *b)
{
	TAILQ_REMOVE(&bars, b, entry);
	wlr_scene_node_destroy(&b->tree->node);
	free(b);
}

/*
 * Find the bar for a region, creating it on first use.
 */
static struct wl_bar *
bar_for_region(struct swm_region *r)
{
	struct wl_bar	*b;

	TAILQ_FOREACH(b, &bars, entry)
		if (b->r == r)
			return (b);
	return (bar_create(r));
}

/*
 * Destroy bars whose region is no longer in the screen's region list
 * (output removed / region detached).
 */
static void
bar_gc(void)
{
	struct wl_bar		*b, *tmp;
	struct swm_region	*r;

	TAILQ_FOREACH_SAFE(b, &bars, entry, tmp) {
		TAILQ_FOREACH(r, &wscr.base.rl, entry)
			if (r == b->r)
				break;
		if (r == NULL)
			bar_destroy(b);
	}
}

/*
 * bar_font_setup: initialize the font and compute bar_height from font
 * metrics (like spectrwm).  Must be called AFTER load_config() so user
 * settings (bar_height, bar_font, etc.) are applied first.
 */
void
bar_font_setup(void)
{
	extern int	bar_height;

	bar_font_init();

	/* Fallback if font init didn't set bar_height. */
	if (bar_height <= 0)
		bar_height = BAR_HEIGHT_DEFAULT;
}

/*
 * Render one region's bar: colors by focus state, per-region format
 * expansion, text render, scene buffer update.
 */
static void
bar_update_one(struct wl_bar *b)
{
	extern bool		bar_enabled;
	extern bool		maximize_hide_bar;
	extern int		bar_height;
	extern int		bar_border_width;
	struct swm_region	*r;
	struct swm_win		*focus;
	struct bar_pixbuf	*pb;
	uint8_t			 act_bg_r, act_bg_g, act_bg_b;
	uint8_t			 act_fg_r, act_fg_g, act_fg_b;
	uint8_t			 act_bd_r, act_bd_g, act_bd_b;
	uint8_t			 sv_bg_r, sv_bg_g, sv_bg_b;
	uint8_t			 sv_fg_r, sv_fg_g, sv_fg_b;
	int			 w, bw;

	r = b->r;

	/*
	 * Hide bar when disabled globally, per-workspace, or when
	 * maximize_hide_bar is set and the focused window is maximized.
	 */
	if (!bar_enabled || (r != NULL && r->ws != NULL &&
	    !r->ws->bar_enabled)) {
		wlr_scene_node_set_enabled(&b->tree->node, false);
		return;
	}

	if (maximize_hide_bar && r != NULL && r->ws != NULL) {
		focus = r->ws->focus;
		if (focus != NULL && MAXIMIZED(focus)) {
			wlr_scene_node_set_enabled(&b->tree->node, false);
			return;
		}
	}

	wlr_scene_node_set_enabled(&b->tree->node, true);
	bar_reposition(b);

	bw = bar_border_width;

	if (r == NULL || r->ws == NULL)
		return;

	/* Select bar colors based on focus state. */
	switch (bar_focus_state(r)) {
	case BAR_FOCUS_FREE:
		act_bg_r = bar_bg_free_r;
		act_bg_g = bar_bg_free_g;
		act_bg_b = bar_bg_free_b;
		act_fg_r = bar_fg_free_r;
		act_fg_g = bar_fg_free_g;
		act_fg_b = bar_fg_free_b;
		act_bd_r = bar_border_free_r;
		act_bd_g = bar_border_free_g;
		act_bd_b = bar_border_free_b;
		break;
	case BAR_FOCUS_NORMAL:
		act_bg_r = bar_bg_r;
		act_bg_g = bar_bg_g;
		act_bg_b = bar_bg_b;
		act_fg_r = bar_fg_r;
		act_fg_g = bar_fg_g;
		act_fg_b = bar_fg_b;
		act_bd_r = bar_border_r;
		act_bd_g = bar_border_g;
		act_bd_b = bar_border_b;
		break;
	case BAR_FOCUS_UNFOCUSED:
		act_bg_r = bar_bg_unfocus_r;
		act_bg_g = bar_bg_unfocus_g;
		act_bg_b = bar_bg_unfocus_b;
		act_fg_r = bar_fg_unfocus_r;
		act_fg_g = bar_fg_unfocus_g;
		act_fg_b = bar_fg_unfocus_b;
		act_bd_r = bar_border_unfocus_r;
		act_bd_g = bar_border_unfocus_g;
		act_bd_b = bar_border_unfocus_b;
		break;
	}

	/* Update background rect and border colors. */
	{
		float	color[4];
		int	i;

		color[0] = (float)act_bg_r / 255.0f;
		color[1] = (float)act_bg_g / 255.0f;
		color[2] = (float)act_bg_b / 255.0f;
		color[3] = 1.0f;
		wlr_scene_rect_set_color(b->rect, color);

		color[0] = (float)act_bd_r / 255.0f;
		color[1] = (float)act_bd_g / 255.0f;
		color[2] = (float)act_bd_b / 255.0f;
		color[3] = 1.0f;
		for (i = 0; i < 4; i++) {
			if (b->border[i] != NULL) {
				wlr_scene_rect_set_color(b->border[i], color);
				/* Ensure enabled. */
				wlr_scene_node_set_enabled(
				    &b->border[i]->node, true);
			}
		}
	}

	/*
	 * Set bar_bg/bar_fg globals to the active focus-state colors
	 * so bar_pixbuf_create() and render_text_into() use them.
	 * Restore after rendering.
	 */
	sv_bg_r = bar_bg_r;
	sv_bg_g = bar_bg_g;
	sv_bg_b = bar_bg_b;
	sv_fg_r = bar_fg_r;
	sv_fg_g = bar_fg_g;
	sv_fg_b = bar_fg_b;
	bar_bg_r = act_bg_r;
	bar_bg_g = act_bg_g;
	bar_bg_b = act_bg_b;
	bar_fg_r = act_fg_r;
	bar_fg_g = act_fg_g;
	bar_fg_b = act_fg_b;

	/*
	 * Compute the text area and build the section layout.
	 *
	 * For scalable fonts, work in physical pixels so the font
	 * renders at the higher resolution.  For bitmap fonts, work
	 * in logical pixels — they can't scale, so upscaling just
	 * makes them blurry and bigger for no benefit.
	 */
	w = WIDTH(r) - 2 * bw;
	if (w < 1)
		w = 1;

	{
		float	scale;
		bool	use_scale;
		int	rw, rh, th;

		scale = bar_get_scale();
		use_scale = (scale > 1.0f && ft_ready &&
		    FT_IS_SCALABLE(ft_face));

		th = bar_height - 2 * bw;
		if (th < 1)
			th = 1;

		if (use_scale) {
			rw = (int)(w * scale + 0.5f);
			rh = (int)(th * scale + 0.5f);
		} else {
			rw = w;
			rh = th;
		}
		if (rw < 1)
			rw = 1;
		if (rh < 1)
			rh = 1;

		bar_build_sections(r, rw);
		pb = render_bar(rw, rh);

		/* Restore config globals. */
		bar_bg_r = sv_bg_r;
		bar_bg_g = sv_bg_g;
		bar_bg_b = sv_bg_b;
		bar_fg_r = sv_fg_r;
		bar_fg_g = sv_fg_g;
		bar_fg_b = sv_fg_b;

		/* Create or update the scene buffer. */
		if (b->scbuf == NULL) {
			b->scbuf = wlr_scene_buffer_create(b->tree,
			    &pb->base);
			if (b->scbuf == NULL) {
				wlr_buffer_drop(&pb->base);
				return;
			}
			wlr_scene_node_set_position(&b->scbuf->node,
			    bw, bw);
		} else {
			wlr_scene_buffer_set_buffer(b->scbuf, &pb->base);
			wlr_scene_node_set_position(&b->scbuf->node,
			    bw, bw);
		}

		/*
		 * For scaled buffers, tell the compositor the logical
		 * size so it maps physical pixels 1:1 with the output.
		 * For unscaled (bitmap) buffers, set dest_size to the
		 * buffer dimensions so the compositor doesn't rescale.
		 */
		if (use_scale)
			wlr_scene_buffer_set_dest_size(b->scbuf, w, th);
		else
			wlr_scene_buffer_set_dest_size(b->scbuf, rw, rh);
	}

	wlr_scene_node_set_enabled(&b->scbuf->node, true);

	/* The scene holds a lock; release our reference. */
	wlr_buffer_drop(&pb->base);
}

void
bar_update(void)
{
	struct swm_region	*r;

	if (bar_root == NULL)
		return;

	/* Don't render the bar while locked or while a menu is active;
	 * bar_lock_hide()/bar_blank() disabled bar_root, re-enabling
	 * here would fight that. */
	if (session_locked() || bar_blanked)
		return;

	/* Re-enable after bar_blank()/bar_lock_hide(). */
	wlr_scene_node_set_enabled(&bar_root->node, true);

	/* Drop bars for removed regions, then draw one per region. */
	bar_gc();
	TAILQ_FOREACH(r, &wscr.base.rl, entry) {
		struct wl_bar	*b;

		b = bar_for_region(r);
		if (b != NULL)
			bar_update_one(b);
	}
}

/*
 * Hide the bar completely before spawning wmenu.
 *
 * Disables the entire bar scene tree (background rect, borders, text
 * buffer) so wmenu's layer surface occupies the bar area cleanly
 * without height mismatches — wmenu sizes itself from Pango metrics
 * which may differ from our FreeType-derived bar_height by a pixel.
 *
 * bar_update() (called via do_stack() when wmenu exits) re-enables
 * the bar tree and redraws everything.
 */
void
bar_blank(void)
{
	bar_blanked = true;
	if (bar_root != NULL)
		wlr_scene_node_set_enabled(&bar_root->node, false);
}

void
bar_unblank(void)
{
	bar_blanked = false;
	bar_update();
}

void
bar_toggle(void)
{
	extern bool	bar_enabled;

	bar_enabled = !bar_enabled;
	bar_update();

	/* Retile windows to reclaim or yield bar space. */
	do_stack();
}

/*
 * Toggle bar visibility for the current workspace only.
 * Matches the X11 backend's SWM_ARG_ID_BAR_TOGGLE_WS behavior:
 * - If the global bar is enabled, toggle the per-workspace flag.
 * - If the global bar is disabled, enable both global and workspace.
 */
void
bar_toggle_ws(void)
{
	extern bool		bar_enabled;
	struct swm_region	*r;

	r = wscr.base.r_focus;
	if (r == NULL || r->ws == NULL)
		return;

	if (bar_enabled)
		r->ws->bar_enabled = !r->ws->bar_enabled;
	else
		bar_enabled = r->ws->bar_enabled = true;

	bar_update();
	do_stack();
}

void
bar_lock_hide(void)
{
	if (bar_root != NULL)
		wlr_scene_node_set_enabled(&bar_root->node, false);
}

void
bar_lock_show(void)
{
	extern bool	bar_enabled;

	/* Re-enable only if the bar is globally enabled;
	 * bar_update() handles per-workspace bar_enabled. */
	if (bar_root != NULL && bar_enabled)
		wlr_scene_node_set_enabled(&bar_root->node, true);
}

void
bar_cleanup(void)
{
	struct wl_bar	*b;

	bar_font_cleanup();

	while ((b = TAILQ_FIRST(&bars)) != NULL)
		bar_destroy(b);

	if (bar_root != NULL) {
		wlr_scene_node_destroy(&bar_root->node);
		bar_root = NULL;
	}
}
