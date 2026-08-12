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

#include <fontconfig/fontconfig.h>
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

/* Left margin for text. */
#define BAR_TEXT_PAD	4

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

static struct wlr_scene_rect	*bar_rect;
static struct wlr_scene_rect	*bar_border[4];	/* top, bottom, left, right */
static struct wlr_scene_tree	*bar_tree;
static struct wlr_scene_buffer	*bar_scbuf;

/* FreeType state. */
static FT_Library		 ft_lib;
static FT_Face			 ft_face;
static bool			 ft_ready;
static bool			 fc_inited;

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
		return (2);
	}
	if ((p[0] & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 &&
	    (p[2] & 0xc0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x0f) << 12) |
		    ((uint32_t)(p[1] & 0x3f) << 6) |
		    (uint32_t)(p[2] & 0x3f);
		return (3);
	}
	if ((p[0] & 0xf8) == 0xf0 && (p[1] & 0xc0) == 0x80 &&
	    (p[2] & 0xc0) == 0x80 && (p[3] & 0xc0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x07) << 18) |
		    ((uint32_t)(p[1] & 0x3f) << 12) |
		    ((uint32_t)(p[2] & 0x3f) << 6) |
		    (uint32_t)(p[3] & 0x3f);
		return (4);
	}
	*cp = 0xfffd;
	return (1);
}

/* --- Text rendering ------------------------------------------------------ */

/*
 * Render a UTF-8 string into a pixel buffer using FreeType.
 * Returns a new bar_pixbuf with the bar background and white text.
 */
static struct bar_pixbuf *
render_text(const char *text, int width, int height)
{
	struct bar_pixbuf	*pb;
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

	pb = bar_pixbuf_create(width, height);

	if (!ft_ready)
		return (pb);

	/* Compute baseline for vertical centering. */
	asc = (int)(ft_face->size->metrics.ascender >> 6);
	desc = (int)(ft_face->size->metrics.descender >> 6);
	font_h = asc - desc;
	y_base = (height - font_h) / 2 + asc;

	x_off = BAR_TEXT_PAD;
	p = (const unsigned char *)text;

	while (*p != '\0') {
		/* Skip markup: +@....; sequences. */
		if (p[0] == '+' && p[1] == '@') {
			p += 2;
			while (*p != '\0' && *p != ';')
				p++;
			if (*p == ';')
				p++;
			continue;
		}

		/* Unescape "++" to single "+". */
		if (p[0] == '+' && p[1] == '+') {
			p++;
			/* fall through to render this '+' */
		}

		len = utf8_decode(p, &cp);
		p += len;

		glyph_idx = FT_Get_Char_Index(ft_face, cp);
		if (FT_Load_Glyph(ft_face, glyph_idx, FT_LOAD_RENDER) != 0)
			continue;

		slot = ft_face->glyph;
		bmp = &slot->bitmap;
		gx = x_off + slot->bitmap_left;
		gy = y_base - slot->bitmap_top;

		for (row = 0; row < bmp->rows; row++) {
			for (col = 0; col < bmp->width; col++) {
				px = gx + (int)col;
				py = gy + (int)row;
				if (px < 0 || px >= width ||
				    py < 0 || py >= height)
					continue;

				if (bmp->pixel_mode == FT_PIXEL_MODE_MONO) {
					/*
					 * 1-bit mono bitmap: each byte holds
					 * 8 pixels, MSB first.  Pixel is
					 * either fully on or off.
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
				 * Blend text color onto background color.
				 * All pixels remain fully opaque (A=0xff).
				 */
				r = ((uint32_t)bar_fg_r * alpha +
				    (uint32_t)bar_bg_r * (255u - alpha)) / 255u;
				g = ((uint32_t)bar_fg_g * alpha +
				    (uint32_t)bar_bg_g * (255u - alpha)) / 255u;
				b = ((uint32_t)bar_fg_b * alpha +
				    (uint32_t)bar_bg_b * (255u - alpha)) / 255u;
				pb->data[py * width + px] =
				    0xff000000u | (r << 16) | (g << 8) | b;
			}
		}

		x_off += (int)(slot->advance.x >> 6);
		if (x_off >= width - BAR_TEXT_PAD)
			break;
	}

	return (pb);
}

/* --- Font initialization ------------------------------------------------- */

/*
 * Extract "pixelsize=NN" from an Xft/fontconfig pattern string.
 * Returns the value, or 0 if not found.
 */
static int
parse_pixelsize(const char *pattern)
{
	const char	*p;

	p = pattern;
	while ((p = strstr(p, "pixelsize=")) != NULL) {
		char	*ep;
		long	 lval;

		/* Make sure we're at a key boundary (start or after ':'). */
		if (p != pattern && p[-1] != ':') {
			p++;
			continue;
		}
		lval = strtol(p + strlen("pixelsize="), &ep, 10);
		if (ep != p + strlen("pixelsize=") && lval > 0 &&
		    lval <= INT_MAX)
			return ((int)lval);
		p++;
	}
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

static void
bar_font_init(void)
{
	extern char	*bar_fonts;
	extern int	bar_height;
	extern int	bar_border_width;
	FcPattern	*pattern, *match;
	FcResult	 result;
	FcChar8		*font_file;
	const char	*font_pattern;
	char		*bitmap_path = NULL;
	int		 pixel_size, conf_pixel_size, font_h;
	bool		 font_loaded = false;

	/*
	 * Use bar_fonts from config if set, otherwise default to a
	 * monospace font matching spectrwm's default appearance.
	 */
	font_pattern = (bar_fonts != NULL && bar_fonts[0] != '\0') ?
	    bar_fonts : "monospace:pixelsize=14";

	/* Extract pixelsize from the pattern (if specified). */
	conf_pixel_size = parse_pixelsize(font_pattern);

	if (FT_Init_FreeType(&ft_lib) != 0) {
		warnx("bar: FreeType init failed");
		return;
	}

	/*
	 * Try fontconfig first.  This handles scalable fonts (TTF/OTF)
	 * and any bitmap fonts not rejected by the system config.
	 *
	 * Verify the match is the requested font, not a random fallback.
	 * If the user asked for "Terminus" and fontconfig returns "DejaVu
	 * Sans" because bitmap fonts are rejected, that's a miss — fall
	 * through to the direct-load path below.
	 */
	if (FcInit()) {
		fc_inited = true;
		pattern = FcNameParse((const FcChar8 *)font_pattern);
		if (pattern != NULL) {
			FcChar8		*req_family = NULL;
			FcChar8		*match_family = NULL;

			FcPatternGetString(pattern, FC_FAMILY, 0, &req_family);

			FcConfigSubstitute(NULL, pattern, FcMatchPattern);
			FcDefaultSubstitute(pattern);

			match = FcFontMatch(NULL, pattern, &result);
			FcPatternDestroy(pattern);

			if (match != NULL) {
				FcPatternGetString(match, FC_FAMILY, 0,
				    &match_family);

				/*
				 * Accept the match only if the family is
				 * what we asked for, or if the pattern was
				 * generic (monospace, sans, etc. — no
				 * explicit family).
				 */
				/*
				 * Accept the match if:
				 *  - no family was requested,
				 *  - fontconfig returned no family,
				 *  - families match exactly, or
				 *  - the request was a generic alias
				 *    (monospace, sans-serif, etc.) that
				 *    fontconfig resolved to a real family.
				 */
				if (req_family == NULL ||
				    match_family == NULL ||
				    FcStrCmpIgnoreCase(req_family,
				    match_family) == 0 ||
				    FcStrCmpIgnoreCase(req_family,
				    (const FcChar8 *)"monospace") == 0 ||
				    FcStrCmpIgnoreCase(req_family,
				    (const FcChar8 *)"sans-serif") == 0 ||
				    FcStrCmpIgnoreCase(req_family,
				    (const FcChar8 *)"sans") == 0 ||
				    FcStrCmpIgnoreCase(req_family,
				    (const FcChar8 *)"serif") == 0 ||
				    FcStrCmpIgnoreCase(req_family,
				    (const FcChar8 *)"system-ui") == 0) {
					if (FcPatternGetString(match, FC_FILE,
					    0, &font_file) == FcResultMatch) {
						if (FT_New_Face(ft_lib,
						    (const char *)font_file, 0,
						    &ft_face) == 0)
							font_loaded = true;
						else
							warnx("bar: cannot "
							    "load font %s",
							    font_file);
					}
				}
				FcPatternDestroy(match);
			}
		}
	}

	/*
	 * Fontconfig failed or returned a fallback (bitmap fonts rejected
	 * by 70-no-bitmaps-except-emoji.conf).  Try loading the font file
	 * directly, which bypasses fontconfig's rejection rules.
	 */
	if (!font_loaded) {
		char		family[256];
		const char	*p;
		size_t		len;

		/* Extract family name (everything before first ':'). */
		p = strchr(font_pattern, ':');
		len = (p != NULL) ? (size_t)(p - font_pattern) :
		    strlen(font_pattern);
		if (len >= sizeof(family))
			len = sizeof(family) - 1;
		memcpy(family, font_pattern, len);
		family[len] = '\0';

		/* Remove "xos4 " prefix if present (Terminus convention). */
		{
			const char	*fam = family;
			if (strncasecmp(fam, "xos4 ", 5) == 0)
				fam += 5;

			bitmap_path = find_bitmap_font(fam,
			    conf_pixel_size > 0 ? conf_pixel_size : 14);
		}

		if (bitmap_path != NULL) {
			if (FT_New_Face(ft_lib, bitmap_path, 0, &ft_face) == 0)
				font_loaded = true;
			else
				warnx("bar: cannot load bitmap font %s",
				    bitmap_path);
			free(bitmap_path);
		}
	}

	if (!font_loaded) {
		warnx("bar: no usable font found for '%s'", font_pattern);
		FT_Done_FreeType(ft_lib);
		if (fc_inited) {
			FcFini();
			fc_inited = false;
		}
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
	 */
	if (FT_IS_SCALABLE(ft_face)) {
		if (FT_Set_Pixel_Sizes(ft_face, 0, (FT_UInt)pixel_size) != 0) {
			warnx("bar: FreeType set pixel sizes failed");
			FT_Done_Face(ft_face);
			FT_Done_FreeType(ft_lib);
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
			return;
		}
		pixel_size =
		    ft_face->available_sizes[best_idx].height;
		warnx("bar: bitmap font, selected strike %d (size %d)",
		    best_idx, pixel_size);
	} else {
		warnx("bar: font has no scalable or fixed sizes");
		FT_Done_Face(ft_face);
		FT_Done_FreeType(ft_lib);
		return;
	}

	ft_ready = true;

	warnx("bar: font loaded: %s, pixel_size=%d",
	    ft_face->family_name ? ft_face->family_name : "(unknown)",
	    pixel_size);

	/*
	 * If bar_height was not set, derive it from font metrics
	 * (ascender + descender + border + padding), matching
	 * spectrwm's behavior.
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

	warnx("bar: bar_height=%d", bar_height);
}

static void
bar_font_cleanup(void)
{
	if (ft_ready) {
		FT_Done_Face(ft_face);
		FT_Done_FreeType(ft_lib);
		ft_ready = false;
	}
	if (fc_inited) {
		FcFini();
		fc_inited = false;
	}
}

/* --- Internal helpers ---------------------------------------------------- */

/*
 * Reposition and resize the bar rect to match the current output geometry.
 */
static void
bar_reposition(void)
{
	extern bool	bar_at_bottom;
	extern int	bar_height;
	extern int	bar_border_width;
	struct swm_region	*r;
	int			 y, bw, w, h;

	if (bar_rect == NULL)
		return;

	r = wscr.base.r;
	if (r == NULL)
		return;

	bw = bar_border_width;
	w = WIDTH(r);
	h = bar_height;

	/* Clamp border width to avoid negative inner dimensions. */
	if (w - 2 * bw < 1 || h - 2 * bw < 1)
		bw = 0;

	/* Background rect sits inside the border. */
	wlr_scene_rect_set_size(bar_rect, w - 2 * bw, h - 2 * bw);
	wlr_scene_node_set_position(&bar_rect->node, bw, bw);

	/* Border rects: top, bottom, left, right. */
	if (bar_border[0] != NULL) {
		wlr_scene_rect_set_size(bar_border[0], w, bw);          /* top */
		wlr_scene_node_set_position(&bar_border[0]->node, 0, 0);

		wlr_scene_rect_set_size(bar_border[1], w, bw);          /* bottom */
		wlr_scene_node_set_position(&bar_border[1]->node, 0, h - bw);

		wlr_scene_rect_set_size(bar_border[2], bw, h - 2 * bw); /* left */
		wlr_scene_node_set_position(&bar_border[2]->node, 0, bw);

		wlr_scene_rect_set_size(bar_border[3], bw, h - 2 * bw); /* right */
		wlr_scene_node_set_position(&bar_border[3]->node, w - bw, bw);
	}

	if (bar_at_bottom)
		y = Y(r) + HEIGHT(r) - h;
	else
		y = Y(r);

	wlr_scene_node_set_position(&bar_tree->node, X(r), y);
}

/*
 * Build the bar status text using libswm's format engine.
 */
static void
bar_build_text(char *out, size_t sz)
{
	extern bool		bar_action_expand;
	struct swm_region	*r;
	struct bar_section	*bsect;
	char			 fmtexp[SWM_BAR_MAX];
	char			 fmtnew[SWM_BAR_MAX];
	char			 fmtact[SWM_BAR_MAX * 2];
	int			 i, numsect;
	size_t			 off;

	*out = '\0';
	r = wscr.base.r;
	if (r == NULL || r->ws == NULL)
		return;

	/* Expand strftime sequences. */
	bar_fmt_expand(fmtexp, sizeof(fmtexp));

	/* Build the format string from config. */
	bar_fmt(fmtexp, fmtnew, r, sizeof(fmtnew));

	/* Split into sections and expand +X sequences. */
	if (bar_action_expand) {
		bar_replace_action(fmtnew, fmtact, r, sizeof(fmtact));
		bar_split_format(fmtact);
	} else
		bar_split_format(fmtnew);

	bsect = bar_get_sections(&numsect);
	for (i = 0; i < numsect; i++)
		bar_replace(bsect[i].fmtsplit, bsect[i].fmtrep, r,
		    sizeof(bsect[i].fmtrep));

	/* Concatenate all sections into a single output string. */
	off = 0;
	for (i = 0; i < numsect; i++) {
		if (i > 0 && off < sz - 1)
			out[off++] = ' ';
		strlcpy(out + off, bsect[i].fmtrep, sz - off);
		off = strlen(out);
	}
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
	extern bool	bar_enabled;
	float		color[4];

	/* Create a scene subtree for the bar so it layers above tiles. */
	bar_tree = wlr_scene_tree_create(root);
	if (bar_tree == NULL)
		errx(1, "bar_setup: wlr_scene_tree_create");

	/* Border rects (created first so they're behind the bg rect). */
	{
		float	bc[4];
		int	i;

		bc[0] = (float)bar_border_r / 255.0f;
		bc[1] = (float)bar_border_g / 255.0f;
		bc[2] = (float)bar_border_b / 255.0f;
		bc[3] = 1.0f;
		for (i = 0; i < 4; i++) {
			bar_border[i] = wlr_scene_rect_create(bar_tree,
			    1, 1, bc);
			if (bar_border[i] == NULL)
				errx(1, "bar_setup: border rect %d", i);
		}
	}

	color[0] = (float)bar_bg_r / 255.0f;
	color[1] = (float)bar_bg_g / 255.0f;
	color[2] = (float)bar_bg_b / 255.0f;
	color[3] = 1.0f;

	/* Background rect (inside the border). */
	bar_rect = wlr_scene_rect_create(bar_tree, 1, 1, color);
	if (bar_rect == NULL)
		errx(1, "bar_setup: wlr_scene_rect_create");

	wlr_scene_node_raise_to_top(&bar_tree->node);

	if (!bar_enabled)
		wlr_scene_node_set_enabled(&bar_tree->node, false);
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

void
bar_update(void)
{
	extern bool		bar_enabled;
	extern bool		maximize_hide_bar;
	extern int		bar_height;
	struct swm_region	*r;
	struct swm_win		*focus;
	struct bar_pixbuf	*pb;
	char			 text[SWM_BAR_MAX * 2];
	int			 w, bw;

	if (bar_rect == NULL)
		return;

	r = wscr.base.r;

	/*
	 * Hide bar when disabled, or when maximize_hide_bar is set and
	 * the focused window is maximized (matches spectrwm behavior).
	 */
	if (!bar_enabled) {
		wlr_scene_node_set_enabled(&bar_tree->node, false);
		return;
	}

	if (maximize_hide_bar && r != NULL && r->ws != NULL) {
		focus = r->ws->focus;
		if (focus != NULL && MAXIMIZED(focus)) {
			wlr_scene_node_set_enabled(&bar_tree->node, false);
			return;
		}
	}

	wlr_scene_node_set_enabled(&bar_tree->node, true);
	bar_reposition();

	/* Update bar_rect and border colors in case config changed. */
	{
		extern int	bar_border_width;
		float		color[4];
		int		i;

		color[0] = (float)bar_bg_r / 255.0f;
		color[1] = (float)bar_bg_g / 255.0f;
		color[2] = (float)bar_bg_b / 255.0f;
		color[3] = 1.0f;
		wlr_scene_rect_set_color(bar_rect, color);

		color[0] = (float)bar_border_r / 255.0f;
		color[1] = (float)bar_border_g / 255.0f;
		color[2] = (float)bar_border_b / 255.0f;
		color[3] = 1.0f;
		for (i = 0; i < 4; i++)
			if (bar_border[i] != NULL)
				wlr_scene_rect_set_color(bar_border[i], color);

		bw = bar_border_width;
	}

	if (r == NULL || r->ws == NULL)
		return;

	/* Build the status text. */
	bar_build_text(text, sizeof(text));

	/*
	 * Render text into a pixel buffer.  The text area is inside
	 * the border, so subtract border width from both dimensions.
	 */
	w = WIDTH(r) - 2 * bw;
	if (w < 1)
		w = 1;
	{
		int	th;

		th = bar_height - 2 * bw;
		if (th < 1)
			th = 1;
		pb = render_text(text, w, th);
	}

	/* Create or update the scene buffer. */
	if (bar_scbuf == NULL) {
		bar_scbuf = wlr_scene_buffer_create(bar_tree, &pb->base);
		if (bar_scbuf == NULL) {
			wlr_buffer_drop(&pb->base);
			return;
		}
		/* Position text inside border. */
		wlr_scene_node_set_position(&bar_scbuf->node, bw, bw);
	} else {
		wlr_scene_buffer_set_buffer(bar_scbuf, &pb->base);
		/* Reposition in case bar_border_width changed. */
		wlr_scene_node_set_position(&bar_scbuf->node, bw, bw);
	}

	/* The scene holds a lock; release our reference. */
	wlr_buffer_drop(&pb->base);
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

void
bar_cleanup(void)
{
	bar_font_cleanup();

	if (bar_tree != NULL) {
		wlr_scene_node_destroy(&bar_tree->node);
		bar_tree = NULL;
		bar_rect = NULL;
		bar_scbuf = NULL;
		memset(bar_border, 0, sizeof(bar_border));
	}
}
