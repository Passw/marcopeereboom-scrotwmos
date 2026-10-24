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
 * wl_cursor.c -- the pointer's shape and its tag (doc/design-gfx-all-vm.md,
 * "The trusted path", decision 8).  Beside the arrow dom0 draws a tag: the
 * first two letters of the session that has the keyboard, on a color of
 * a fixed palette by the session's slot, the configured sessions' order.
 * Both go in the one buffer the cursor plane shows, which the screen
 * cannot draw on, so the tag names who takes the keys even when the
 * screen draws a false border or one session's pixels in another's box.
 * No session has the keyboard -- none focused, a local client, or dom0's
 * lock, band or panel -- and the shape is the theme's alone.
 *
 * The buffer fits the smallest cursor plane, CURSOR_PLANE_MAX square.  If
 * the kernel still refuses the plane on the output under the pointer, the
 * cursor is drawn into the frame there and the tag is lost: one band
 * names that output (ALERT_CURSOR_PLANE), once a boot.
 */

#include "wl.h"
#include "lib/libsession/alert.h"

#include <wlr/backend/drm.h>

#include <ctype.h>
#include <err.h>
#include <string.h>

#define CURSOR_PLANE_MAX	64	/* px: every KMS driver's cursor */
#define CURSOR_TAG_LETTERS	2
#define CURSOR_TAG_PAD		2	/* px each side of the letters */
#define CURSOR_TAG_INK		0xff000000u

/* The tag's colors by slot: none black, each readable under black ink. */
static const uint32_t	tag_colours[] = {
	0xffff4040u, 0xffff9933u, 0xffffee44u, 0xff44eeffu,
	0xff5588ffu, 0xffbb66ffu, 0xffff66ccu, 0xffffffffu,
};
#define CURSOR_TAG_COLOURS	(sizeof(tag_colours) / sizeof(tag_colours[0]))

static char		 shape[64] = "default";
static bool		 ours = true;	/* the shape is ours, no client's */
static char		 tag[CURSOR_TAG_LETTERS + 1];	/* shown; "" none */
static int		 tag_slot = -1;
static float		 scale = 1;
static struct wlr_output *checked;	/* under the pointer, last check */
/* The outputs whose refusal was said this boot, by name. */
#define CURSOR_SAID_MAX		16
static char		 said[CURSOR_SAID_MAX][32];
static int		 nsaid;

/*
 * The session that has the keyboard: its first letters into buf and its
 * slot, or -1 and "" when none has it.
 */
static int
tag_now(char buf[CURSOR_TAG_LETTERS + 1])
{
	struct swm_session	*ss;
	struct wl_win		*ww;
	const char		*name;
	int			 i, slot;

	buf[0] = '\0';
	if (dom0_owns_input() || wscr.base.focus == NULL)
		return (-1);
	ww = WL_WIN(wscr.base.focus);
	if (!wl_win_is_bus(ww) || ww->bus_session == NULL)
		return (-1);
	name = bus_session_name(ww->bus_session);
	slot = 0;
	TAILQ_FOREACH(ss, &wscr.base.sessions, entry) {
		if (strcmp(ss->name, name) == 0)
			break;
		slot++;
	}
	if (ss == NULL)
		return (-1);
	for (i = 0; i < CURSOR_TAG_LETTERS && name[i] != '\0'; i++)
		buf[i] = (char)toupper((unsigned char)name[i]);
	buf[i] = '\0';
	return (slot);
}

/*
 * Whether the kernel refused the cursor plane on the output under the
 * pointer: a KMS output showing our shape with no hardware cursor.  Said
 * by one band an output, once a boot (the guru merges the rest).
 */
static void
plane_check(void)
{
	struct wlr_output	*o;
	int			 i;

	o = wlr_output_layout_output_at(output_layout, cursor->x, cursor->y);
	checked = o;
	if (o == NULL || !o->enabled || !wlr_output_is_drm(o) ||
	    o->hardware_cursor != NULL)
		return;
	for (i = 0; i < nsaid; i++)
		if (strcmp(said[i], o->name) == 0)
			return;
	if (nsaid < CURSOR_SAID_MAX)
		strlcpy(said[nsaid++], o->name, sizeof(said[0]));
	warnx("cursor: output %s refused the cursor plane; no tag there",
	    o->name);
	guru_raise(ALERT_CURSOR_PLANE, ALERT_OBJ_NONE, o->name, 1);
	guru_refresh();
}

/*
 * The theme's image of the shape, the tag drawn over its lower right,
 * where an arrow is empty, all in one buffer clipped to the plane.
 */
static void
draw(void)
{
	struct wlr_xcursor	*xc;
	struct wlr_xcursor_image *img;
	struct wlr_buffer	*tb, *cb;
	uint32_t		*px, *tp;
	void			*data;
	uint32_t		 fmt;
	size_t			 stride;
	int			 max, tw, th, tx, ty, w, h, x, y;

	xc = wlr_xcursor_manager_get_xcursor(cursor_mgr, shape, scale);
	if (tag[0] == '\0' || xc == NULL || xc->image_count == 0 ||
	    !bar_font_ready()) {
		wlr_cursor_set_xcursor(cursor, cursor_mgr, shape);
		return;
	}
	img = xc->images[0];
	max = (int)(CURSOR_PLANE_MAX * scale);
	tw = bar_text_width(tag) + 2 * CURSOR_TAG_PAD;
	th = bar_font_height();
	tx = (int)img->width / 2;
	ty = (int)img->height / 2;
	w = tx + tw > (int)img->width ? tx + tw : (int)img->width;
	h = ty + th > (int)img->height ? ty + th : (int)img->height;
	if (w > max)
		w = max;
	if (h > max)
		h = max;
	tb = bar_text_buffer(tag, tw, th, CURSOR_TAG_PAD, CURSOR_TAG_INK,
	    tag_colours[tag_slot % CURSOR_TAG_COLOURS]);
	if (tb == NULL) {
		wlr_cursor_set_xcursor(cursor, cursor_mgr, shape);
		return;
	}
	cb = bar_pixels(w, h, &px);
	memset(px, 0, (size_t)w * (size_t)h * sizeof(*px));
	for (y = 0; y < (int)img->height && y < h; y++)
		for (x = 0; x < (int)img->width && x < w; x++)
			memcpy(&px[y * w + x], &img->buffer[(y *
			    (int)img->width + x) * 4], sizeof(*px));
	if (wlr_buffer_begin_data_ptr_access(tb,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride)) {
		for (y = 0; y < th && ty + y < h; y++) {
			tp = (uint32_t *)((uint8_t *)data + (size_t)y * stride);
			for (x = 0; x < tw && tx + x < w; x++)
				px[(ty + y) * w + tx + x] = tp[x];
		}
		wlr_buffer_end_data_ptr_access(tb);
	}
	wlr_buffer_drop(tb);
	wlr_cursor_set_buffer(cursor, cb, (int32_t)img->hotspot_x,
	    (int32_t)img->hotspot_y, scale);
	wlr_buffer_drop(cb);
}

/* The tag now, said when it changed: true then. */
static bool
tag_update(void)
{
	char	now[CURSOR_TAG_LETTERS + 1];
	int	slot;

	slot = tag_now(now);
	if (slot == tag_slot && strcmp(now, tag) == 0)
		return (false);
	strlcpy(tag, now, sizeof(tag));
	tag_slot = slot;
	if (slot == -1)
		warnx("cursor: no tag");
	else
		warnx("cursor: tag %s, slot %d", tag, slot);
	return (true);
}

void
cursor_shape(const char *name)
{
	strlcpy(shape, name, sizeof(shape));
	ours = true;
	(void)tag_update();
	draw();
	plane_check();
}

void
cursor_client(void)
{
	ours = false;
}

void
cursor_scale(float s)
{
	if (s > scale)
		scale = s;
}

void
cursor_tag_refresh(void)
{
	if (!ours)
		return;
	if (!tag_update()) {
		/* The pointer onto another output: its plane, once. */
		if (wlr_output_layout_output_at(output_layout, cursor->x,
		    cursor->y) != checked)
			plane_check();
		return;
	}
	draw();
	plane_check();
}
