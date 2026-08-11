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

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>

/*
 * Bar background color: dark gray, fully opaque by default.  Overridden
 * by setconfcolor()/setconfcolorlist() (stubs.c) from bar_color.
 */
uint8_t		bar_bg_r = 0x1a;
uint8_t		bar_bg_g = 0x1a;
uint8_t		bar_bg_b = 0x1a;
#define BAR_BG_PIXEL	(0xff000000u | ((uint32_t)bar_bg_r << 16) |	\
			    ((uint32_t)bar_bg_g << 8) | (uint32_t)bar_bg_b)

/*
 * Bar text color: white by default.  Overridden from bar_font_color.
 */
uint8_t		bar_fg_r = 0xff;
uint8_t		bar_fg_g = 0xff;
uint8_t		bar_fg_b = 0xff;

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
static struct wlr_scene_tree	*bar_tree;
static struct wlr_scene_buffer	*bar_scbuf;

/* FreeType state. */
static FT_Library		 ft_lib;
static FT_Face			 ft_face;
static bool			 ft_ready;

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

				alpha = bmp->buffer[
				    row * (unsigned int)abs(bmp->pitch) +
				    col];
				if (alpha == 0)
					continue;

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

static void
bar_font_init(void)
{
	extern int	bar_height;
	FcPattern	*pattern, *match;
	FcResult	 result;
	FcChar8		*font_file;
	int		 pixel_size;

	if (!FcInit()) {
		warnx("bar: fontconfig init failed");
		return;
	}

	pattern = FcNameParse((const FcChar8 *)"monospace:size=12");
	if (pattern == NULL) {
		warnx("bar: fontconfig bad pattern");
		return;
	}

	FcConfigSubstitute(NULL, pattern, FcMatchPattern);
	FcDefaultSubstitute(pattern);

	match = FcFontMatch(NULL, pattern, &result);
	FcPatternDestroy(pattern);

	if (match == NULL) {
		warnx("bar: fontconfig no matching font");
		return;
	}

	if (FcPatternGetString(match, FC_FILE, 0, &font_file) !=
	    FcResultMatch) {
		warnx("bar: fontconfig no file for matched font");
		FcPatternDestroy(match);
		return;
	}

	if (FT_Init_FreeType(&ft_lib) != 0) {
		warnx("bar: FreeType init failed");
		FcPatternDestroy(match);
		return;
	}

	if (FT_New_Face(ft_lib, (const char *)font_file, 0, &ft_face) != 0) {
		warnx("bar: cannot load font %s", font_file);
		FcPatternDestroy(match);
		FT_Done_FreeType(ft_lib);
		return;
	}

	FcPatternDestroy(match);

	/* Size the font to fit the bar, with some vertical padding. */
	pixel_size = bar_height * 2 / 3;
	if (pixel_size < 10)
		pixel_size = 10;
	if (pixel_size > bar_height - 4)
		pixel_size = bar_height - 4;

	if (FT_Set_Pixel_Sizes(ft_face, 0, (FT_UInt)pixel_size) != 0) {
		warnx("bar: FreeType set pixel sizes failed");
		FT_Done_Face(ft_face);
		FT_Done_FreeType(ft_lib);
		return;
	}

	ft_ready = true;
}

static void
bar_font_cleanup(void)
{
	if (!ft_ready)
		return;
	FT_Done_Face(ft_face);
	FT_Done_FreeType(ft_lib);
	FcFini();
	ft_ready = false;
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
	struct swm_region	*r;
	int			 y;

	if (bar_rect == NULL)
		return;

	r = wscr.base.r;
	if (r == NULL)
		return;

	wlr_scene_rect_set_size(bar_rect, WIDTH(r), bar_height);

	if (bar_at_bottom)
		y = Y(r) + HEIGHT(r) - bar_height;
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

void
bar_setup(struct wlr_scene_tree *root)
{
	extern bool	bar_enabled;
	extern int	bar_height;
	float		color[4];

	/* Set bar_height if libswm left it at zero. */
	if (bar_height == 0)
		bar_height = BAR_HEIGHT_DEFAULT;

	/* Create a scene subtree for the bar so it layers above tiles. */
	bar_tree = wlr_scene_tree_create(root);
	if (bar_tree == NULL)
		errx(1, "bar_setup: wlr_scene_tree_create");

	color[0] = (float)bar_bg_r / 255.0f;
	color[1] = (float)bar_bg_g / 255.0f;
	color[2] = (float)bar_bg_b / 255.0f;
	color[3] = 1.0f;

	bar_rect = wlr_scene_rect_create(bar_tree, 1, bar_height, color);
	if (bar_rect == NULL)
		errx(1, "bar_setup: wlr_scene_rect_create");

	wlr_scene_node_raise_to_top(&bar_tree->node);

	bar_reposition();

	if (!bar_enabled)
		wlr_scene_node_set_enabled(&bar_tree->node, false);

	/* Initialize FreeType/fontconfig for text rendering. */
	bar_font_init();
}

void
bar_update(void)
{
	extern bool		bar_enabled;
	extern int		bar_height;
	struct swm_region	*r;
	struct bar_pixbuf	*pb;
	char			 text[SWM_BAR_MAX * 2];
	int			 w;

	if (bar_rect == NULL)
		return;

	if (!bar_enabled) {
		wlr_scene_node_set_enabled(&bar_tree->node, false);
		return;
	}

	wlr_scene_node_set_enabled(&bar_tree->node, true);
	bar_reposition();

	/* Update bar_rect color in case config changed. */
	{
		float	color[4];
		color[0] = (float)bar_bg_r / 255.0f;
		color[1] = (float)bar_bg_g / 255.0f;
		color[2] = (float)bar_bg_b / 255.0f;
		color[3] = 1.0f;
		wlr_scene_rect_set_color(bar_rect, color);
	}

	r = wscr.base.r;
	if (r == NULL || r->ws == NULL)
		return;

	/* Build the status text. */
	bar_build_text(text, sizeof(text));

	/* Render text into a pixel buffer. */
	w = WIDTH(r);
	if (w < 1)
		w = 1;

	pb = render_text(text, w, bar_height);

	/* Create or update the scene buffer. */
	if (bar_scbuf == NULL) {
		bar_scbuf = wlr_scene_buffer_create(bar_tree, &pb->base);
		if (bar_scbuf == NULL) {
			wlr_buffer_drop(&pb->base);
			return;
		}
	} else {
		wlr_scene_buffer_set_buffer(bar_scbuf, &pb->base);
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
	}
}
