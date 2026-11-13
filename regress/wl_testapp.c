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
 * wl_testapp: scriptable Wayland test instrument for scrotwmos.
 *
 * Replaces real applications (terminals, editors, browsers) in WM
 * tests: it renders a deterministic checkerboard with distinct corner
 * markers so pixel checks catch cropping, scaling, and offset errors;
 * it echoes every keystroke (xkbcommon keysym names) so input routing
 * is verifiable end to end; and it reports every configure/commit so
 * sizing is verifiable without trusting the compositor's own logs.
 *
 * Control channel: line-based commands on stdin and, with -S PATH, on
 * a unix listening socket (one client).  Events go to stdout and to
 * the connected socket client.
 *
 * Commands:
 *   transient WxH [checker|stripes|solid]   map a transient dialog
 *   close_transient                          unmap/destroy the dialog
 *   popup                                    open a menu that grabs the
 *                                            seat, as a real menu does
 *   submenu                                  open a submenu off the menu,
 *                                            grabbing too
 *   cursor                                   set its cursor image again
 *                                            (-C), as a window may at
 *                                            any time it has the pointer
 *   hide                                     hide the cursor: set_cursor
 *                                            with no surface, as Firefox
 *                                            does while one types
 *   shape default|crosshair|text             ask for a cursor shape by
 *                                            name (cursor-shape-v1)
 *   fullscreen 0|1                           request state
 *   maximize 0|1                             request state
 *   title TEXT                               set toplevel title
 *   report                                   dump current state
 *   focus                                    wait for the keyboard (-e: the
 *                                            next command waits for it)
 *   sync                                     wait until the compositor has
 *                                            sent all it had (-e: the next
 *                                            command waits for it)
 *   copy TEXT / pcopy TEXT                   own the clipboard / the primary
 *                                            selection, holding TEXT
 *   paste / ppaste                           read the clipboard / the primary
 *                                            selection: PASTE / PPASTE text,
 *                                            or none (-e: the next command
 *                                            waits for it)
 *   quit                                     exit
 *
 * Events (one per line):
 *   READY / MAPPED WxH / CONFIGURED WxH [flags] / COMMITTED WxH
 *   TRANSIENT_CONFIGURED WxH / TRANSIENT_MAPPED WxH
 *   FOCUS_IN / FOCUS_OUT / KEY press|release NAME code=N mods=M
 *   POINTER_ENTER main|dialog|popup|submenu / POINTER_LEAVE /
 *   BUTTON N press|release / AXIS A V
 *   POPUP_MAPPED / POPUP_DONE (the compositor ended the menu's grab)
 *   SUBMENU_MAPPED / SUBMENU_DONE (the same, for the submenu)
 *   PASTE text|none / PPASTE text|none
 *   CLOSED / OK cmd / ERR reason / DONE
 *
 * Corner markers (24px): TL red, TR green, BL blue, BR white.
 *
 * With -C RRGGBB it draws its own cursor, a flat square of that color,
 * so a screenshot shows whose cursor image is on the screen.
 *
 * Usage: wl_testapp [-t title] [-a app_id] [-c RRGGBB] [-C RRGGBB]
 *                   [-g grid] [-p pattern] [-d ms] [-S sockpath]
 *                   [-e "cmd[;cmd]"]
 */

#define _GNU_SOURCE	/* strlcpy, accept4, POSIX 2008 on glibc */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tally.h"
#include "lib/libcompat/strl.h"
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-protocol.h"
#include "primary-selection-protocol.h"
#include "cursor-shape-v1-protocol.h"

#define MARKER		24	/* corner marker size in px */

enum pattern {
	PAT_CHECKER,
	PAT_STRIPES,
	PAT_SOLID,
	PAT_CURSOR,	/* cursor_color, no corner markers */
};

#define CURSOR_SIZE	24
#define POPUP_W		200
#define POPUP_H		150
#define SUB_W		120
#define SUB_H		100

/* --- Globals ------------------------------------------------------------- */

static struct wl_display	*display;
static struct wl_registry	*registry;
static struct wl_compositor	*compositor;
static struct wl_shm		*shm;
static struct wl_seat		*seat;
static struct wl_keyboard	*keyboard;
static struct wl_pointer	*pointer;
static struct xdg_wm_base	*wm_base;

static struct wl_surface	*surface;
static struct xdg_surface	*xsurface;
static struct xdg_toplevel	*toplevel;

static struct wl_surface	*dlg_surface;
static struct xdg_surface	*dlg_xsurface;
static struct xdg_toplevel	*dlg_toplevel;

static struct wl_surface	*pop_surface;
static struct xdg_surface	*pop_xsurface;
static struct xdg_popup		*pop;
static bool			 pop_mapped;
static struct wl_surface	*sub_surface;	/* a submenu off the menu */
static struct xdg_surface	*sub_xsurface;
static struct xdg_popup		*sub;
static bool			 sub_mapped;
static uint32_t			 last_serial;	/* a grab needs one */

static struct wl_surface	*cursor_surface;
static uint32_t			 cursor_color;
static bool			 cursor_wanted;
static uint32_t			 enter_serial;	/* set_cursor needs it */

static struct xkb_context	*xkb_ctx;
static struct xkb_keymap	*xkb_map;
static struct xkb_state		*xkb_st;

static bool		 running = true;
static bool		 mapped;
static bool		 dlg_mapped;
static int		 conf_w, conf_h;
static int		 cur_w, cur_h;
static int		 dlg_req_w = 160, dlg_req_h = 120;
static int		 dlg_w, dlg_h;
static bool		 dlg_wanted;
static char		 conf_flags[128];
static uint32_t		 base_color = 0x336699;
static int		 grid = 32;
static enum pattern	 main_pattern = PAT_CHECKER;
static enum pattern	 dlg_pattern = PAT_STRIPES;
static int		 duration_ms;	/* 0 = run until quit/close */
static const char	*win_title = "wl_testapp";
static const char	*app_id = "wl_testapp";	/* -a: any bytes */
static const char	*sock_path;
static char		*startup_cmds;	/* -e: run once mapped */
static char		*startup_next;	/* -e: where it stopped, waiting */
static int		 listen_fd = -1;
static int		 client_fd = -1;

/*
 * The clipboard and the primary selection: what this window owns, the
 * offer it last saw, and a paste in flight (read from its pipe by the
 * main loop, so a paste of its own selection does not wait on itself).
 */
#define CLIP_MIME	"text/plain;charset=utf-8"
#define CLIP_TEXT_MAX	256
#define PASTE_MS	3000
static struct wl_data_device_manager		*ddm;
static struct wl_data_device			*ddev;
static struct zwp_primary_selection_device_manager_v1	*pdm;
static struct wp_cursor_shape_manager_v1	*shape_mgr;
static struct wp_cursor_shape_device_v1		*shape_dev;
static struct zwp_primary_selection_device_v1	*pdev;
static struct wl_data_offer			*clip_offer;
static struct zwp_primary_selection_offer_v1	*prim_offer;
static char		 clip_text[CLIP_TEXT_MAX];
static char		 prim_text[CLIP_TEXT_MAX];
static uint32_t		 kbd_serial;	/* a selection needs one */
static enum { WAIT_NONE, WAIT_FOCUS, WAIT_SYNC, WAIT_PASTE } waiting;
static bool		 has_focus;
static int		 paste_fd = -1;
static const char	*paste_tag;
static char		 paste_buf[CLIP_TEXT_MAX];
static size_t		 paste_len;
static long		 paste_deadline;

static void	run_startup_cmds(void);

/* --- Event output (stdout + socket client) -------------------------------- */

static void
emit(const char *fmt, ...)
{
	char	line[512];
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = (int)sizeof(line) - 2;
	line[n] = '\n';
	line[n + 1] = '\0';

	fputs(line, stdout);
	fflush(stdout);
	if (client_fd >= 0 &&
	    write(client_fd, line, (size_t)n + 1) < 0 &&
	    errno != EINTR && errno != EAGAIN) {
		close(client_fd);
		client_fd = -1;
	}
}

/* --- SHM + pattern rendering --------------------------------------------- */

static int
create_shm_file(size_t size)
{
	char	name[] = "/tmp/wl-testapp-XXXXXX";
	int	fd;

	fd = mkstemp(name);
	if (fd < 0)
		return (-1);
	unlink(name);
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return (-1);
	}
	return (fd);
}

static uint32_t
darken(uint32_t c)
{
	return (((c >> 1) & 0x7f7f7f));
}

static void
draw_pattern(uint32_t *px, int w, int h, enum pattern pat)
{
	uint32_t	a = 0xff000000 | base_color;
	uint32_t	b = 0xff000000 | darken(base_color);
	int		x, y;

	if (pat == PAT_CURSOR) {
		for (x = 0; x < w * h; x++)
			px[x] = 0xff000000 | cursor_color;
		return;
	}

	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			switch (pat) {
			case PAT_CHECKER:
				px[y * w + x] =
				    (((x / grid) ^ (y / grid)) & 1) ? b : a;
				break;
			case PAT_STRIPES:
				px[y * w + x] = ((y / 16) & 1) ? b : a;
				break;
			case PAT_SOLID:
			case PAT_CURSOR:
				px[y * w + x] = a;
				break;
			}
		}
	}

	/* Corner markers: TL red, TR green, BL blue, BR white. */
	for (y = 0; y < MARKER && y < h; y++) {
		for (x = 0; x < MARKER && x < w; x++) {
			px[y * w + x] = 0xffff0000;
			px[y * w + (w - 1 - x)] = 0xff00ff00;
			px[(h - 1 - y) * w + x] = 0xff0000ff;
			px[(h - 1 - y) * w + (w - 1 - x)] = 0xffffffff;
		}
	}
}

/*
 * Destroy buffers once the compositor releases them — a new buffer is
 * created per configure, and without this the proxies and their
 * backing memory accumulate for the instrument's whole runtime.
 */
static void
buffer_release(void *data, struct wl_buffer *buffer)
{
	(void)data;
	wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = {
	.release = buffer_release,
};

static struct wl_buffer *
create_buffer(int w, int h, enum pattern pat)
{
	struct wl_shm_pool	*pool;
	struct wl_buffer	*buffer;
	uint32_t		*data;
	size_t			 size;
	int			 stride, fd;

	if (w < 1 || h < 1 || w > 16384 || h > 16384)
		return (NULL);
	stride = w * 4;
	size = (size_t)stride * (size_t)h;
	fd = create_shm_file(size);
	if (fd < 0)
		return (NULL);

	data = mmap(NULL, size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return (NULL);
	}
	draw_pattern(data, w, h, pat);

	pool = wl_shm_create_pool(shm, fd, (int32_t)size);
	buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
	    WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	munmap(data, size);
	close(fd);
	if (buffer != NULL)
		wl_buffer_add_listener(buffer, &buffer_listener, NULL);
	return (buffer);
}

/* --- Keyboard (xkbcommon) ------------------------------------------------- */

static void
kbd_keymap(void *data, struct wl_keyboard *kbd, uint32_t format,
    int32_t fd, uint32_t size)
{
	char	*map;

	(void)data;
	(void)kbd;

	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return;
	}
	if (xkb_map != NULL)
		xkb_keymap_unref(xkb_map);
	if (xkb_st != NULL)
		xkb_state_unref(xkb_st);
	xkb_map = xkb_keymap_new_from_string(xkb_ctx, map,
	    XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	close(fd);
	xkb_st = (xkb_map != NULL) ? xkb_state_new(xkb_map) : NULL;
}

static const char *
surf_name(struct wl_surface *surf)
{
	if (surf == surface)
		return ("main");
	if (surf == dlg_surface)
		return ("dialog");
	if (surf == pop_surface)
		return ("popup");
	if (surf == sub_surface)
		return ("submenu");
	return ("other");
}

static void
kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
    struct wl_surface *surf, struct wl_array *keys)
{
	(void)data;
	(void)kbd;
	(void)keys;
	kbd_serial = serial;
	has_focus = true;
	emit("FOCUS_IN %s", surf_name(surf));
	if (waiting == WAIT_FOCUS) {
		waiting = WAIT_NONE;
		emit("OK focus");
	}
}

static void
kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
    struct wl_surface *surf)
{
	(void)data;
	(void)kbd;
	(void)serial;
	has_focus = false;
	emit("FOCUS_OUT %s", surf_name(surf));
}

static void
kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial,
    uint32_t time, uint32_t key, uint32_t state)
{
	char		 name[64] = "?";
	char		 mods[64] = "";
	xkb_keysym_t	 sym;

	(void)data;
	(void)kbd;
	(void)time;
	kbd_serial = serial;

	if (xkb_st != NULL) {
		sym = xkb_state_key_get_one_sym(xkb_st, key + 8);
		xkb_keysym_get_name(sym, name, sizeof(name));

		if (xkb_state_mod_name_is_active(xkb_st, XKB_MOD_NAME_SHIFT,
		    XKB_STATE_MODS_EFFECTIVE) > 0)
			strlcat(mods, "shift,", sizeof(mods));
		if (xkb_state_mod_name_is_active(xkb_st, XKB_MOD_NAME_CTRL,
		    XKB_STATE_MODS_EFFECTIVE) > 0)
			strlcat(mods, "ctrl,", sizeof(mods));
		if (xkb_state_mod_name_is_active(xkb_st, XKB_MOD_NAME_ALT,
		    XKB_STATE_MODS_EFFECTIVE) > 0)
			strlcat(mods, "alt,", sizeof(mods));
		if (xkb_state_mod_name_is_active(xkb_st, XKB_MOD_NAME_LOGO,
		    XKB_STATE_MODS_EFFECTIVE) > 0)
			strlcat(mods, "logo,", sizeof(mods));
		if (mods[0] != '\0')
			mods[strlen(mods) - 1] = '\0';
	}

	emit("KEY %s %s code=%u mods=%s",
	    state == WL_KEYBOARD_KEY_STATE_PRESSED ? "press" : "release",
	    name, key, mods);
}

static void
kbd_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
    uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
	(void)data;
	(void)kbd;
	(void)serial;

	if (xkb_st != NULL)
		xkb_state_update_mask(xkb_st, depressed, latched, locked,
		    0, 0, group);
}

static void
kbd_repeat_info(void *data, struct wl_keyboard *kbd, int32_t rate,
    int32_t delay)
{
	(void)data;
	(void)kbd;
	(void)rate;
	(void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = kbd_keymap,
	.enter = kbd_enter,
	.leave = kbd_leave,
	.key = kbd_key,
	.modifiers = kbd_modifiers,
	.repeat_info = kbd_repeat_info,
};

/* --- Pointer -------------------------------------------------------------- */

/*
 * Draw the -C cursor and ask for it, with the serial of the last enter.
 * False when there is none to ask for, or no buffer to draw it in.
 */
static bool
set_own_cursor(void)
{
	struct wl_buffer	*b;

	if (!cursor_wanted || pointer == NULL)
		return (false);
	if (cursor_surface == NULL)
		cursor_surface = wl_compositor_create_surface(compositor);
	if ((b = create_buffer(CURSOR_SIZE, CURSOR_SIZE, PAT_CURSOR)) == NULL)
		return (false);
	wl_surface_attach(cursor_surface, b, 0, 0);
	wl_surface_damage_buffer(cursor_surface, 0, 0, CURSOR_SIZE,
	    CURSOR_SIZE);
	wl_surface_commit(cursor_surface);
	wl_pointer_set_cursor(pointer, enter_serial, cursor_surface, 0, 0);
	return (true);
}

/*
 * Ask for a cursor shape by name, with the serial of the last enter.
 * False when the name is not known or there is no pointer or manager.
 */
static bool
set_shape(const char *name)
{
	static const struct {
		const char	*name;
		uint32_t	 shape;
	} shapes[] = {
		{ "default", WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT },
		{ "crosshair", WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR },
		{ "text", WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT },
	};
	size_t	i;

	if (name == NULL || pointer == NULL || shape_mgr == NULL)
		return (false);
	for (i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
		if (strcmp(name, shapes[i].name) == 0)
			break;
	if (i == sizeof(shapes) / sizeof(shapes[0]))
		return (false);
	if (shape_dev == NULL)
		shape_dev = wp_cursor_shape_manager_v1_get_pointer(shape_mgr,
		    pointer);
	wp_cursor_shape_device_v1_set_shape(shape_dev, enter_serial,
	    shapes[i].shape);
	return (true);
}

static void
ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data;
	(void)p;
	(void)sx;
	(void)sy;
	enter_serial = serial;
	emit("POINTER_ENTER %s", surf_name(surf));
	(void)set_own_cursor();
}

static void
ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *surf)
{
	(void)data;
	(void)p;
	(void)serial;
	(void)surf;
	emit("POINTER_LEAVE");
}

static void
ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
    wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data;
	(void)p;
	(void)time;
	(void)sx;
	(void)sy;
}

static void
ptr_button(void *data, struct wl_pointer *p, uint32_t serial,
    uint32_t time, uint32_t button, uint32_t state)
{
	(void)data;
	(void)p;
	(void)time;
	last_serial = serial;
	emit("BUTTON %u %s", button,
	    state == WL_POINTER_BUTTON_STATE_PRESSED ? "press" : "release");
}

static void
ptr_axis(void *data, struct wl_pointer *p, uint32_t time,
    uint32_t axis, wl_fixed_t value)
{
	(void)data;
	(void)p;
	(void)time;
	emit("AXIS %u %d", axis, wl_fixed_to_int(value));
}

static void
ptr_frame(void *data, struct wl_pointer *p)
{
	(void)data;
	(void)p;
}

static void
ptr_axis_source(void *data, struct wl_pointer *p, uint32_t source)
{
	(void)data;
	(void)p;
	(void)source;
}

static void
ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time,
    uint32_t axis)
{
	(void)data;
	(void)p;
	(void)time;
	(void)axis;
}

static void
ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
    int32_t discrete)
{
	(void)data;
	(void)p;
	(void)axis;
	(void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
	.frame = ptr_frame,
	.axis_source = ptr_axis_source,
	.axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete,
};

/* --- Seat ----------------------------------------------------------------- */

static void
seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{
	(void)data;

	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard == NULL) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && pointer == NULL) {
		pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(pointer, &pointer_listener, NULL);
	}
}

static void
seat_name(void *data, struct wl_seat *s, const char *name)
{
	(void)data;
	(void)s;
	(void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

/* --- Transient dialog ----------------------------------------------------- */

static void
dlg_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
	struct wl_buffer	*buffer;
	int			 w, h;

	(void)data;

	xdg_surface_ack_configure(xs, serial);

	/* Compositor size wins; 0x0 means the client picks. */
	w = (dlg_w > 0) ? dlg_w : dlg_req_w;
	h = (dlg_h > 0) ? dlg_h : dlg_req_h;

	buffer = create_buffer(w, h, dlg_pattern);
	if (buffer == NULL)
		return;
	wl_surface_attach(dlg_surface, buffer, 0, 0);
	wl_surface_damage_buffer(dlg_surface, 0, 0, w, h);
	wl_surface_commit(dlg_surface);

	if (!dlg_mapped) {
		dlg_mapped = true;
		emit("TRANSIENT_MAPPED %dx%d", w, h);
	}
}

static const struct xdg_surface_listener dlg_surface_listener = {
	.configure = dlg_configure,
};

static void
dlg_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
    struct wl_array *states)
{
	(void)data;
	(void)tl;
	(void)states;

	dlg_w = (int)w;
	dlg_h = (int)h;
	if (w > 0 && h > 0)
		emit("TRANSIENT_CONFIGURED %dx%d", w, h);
}

static void
dlg_tl_close(void *data, struct xdg_toplevel *tl)
{
	(void)data;
	(void)tl;
	emit("TRANSIENT_CLOSED");
	dlg_wanted = false;
}

static void
dlg_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h)
{
	(void)data;
	(void)tl;
	(void)w;
	(void)h;
}

static void
dlg_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps)
{
	(void)data;
	(void)tl;
	(void)caps;
}

static const struct xdg_toplevel_listener dlg_toplevel_listener = {
	.configure = dlg_tl_configure,
	.close = dlg_tl_close,
	.configure_bounds = dlg_tl_bounds,
	.wm_capabilities = dlg_tl_caps,
};

static void
destroy_transient(void)
{
	if (dlg_toplevel != NULL) {
		xdg_toplevel_destroy(dlg_toplevel);
		dlg_toplevel = NULL;
	}
	if (dlg_xsurface != NULL) {
		xdg_surface_destroy(dlg_xsurface);
		dlg_xsurface = NULL;
	}
	if (dlg_surface != NULL) {
		wl_surface_destroy(dlg_surface);
		dlg_surface = NULL;
	}
	dlg_mapped = false;
	dlg_w = dlg_h = 0;
}

static void
create_transient(void)
{
	dlg_surface = wl_compositor_create_surface(compositor);
	dlg_xsurface = xdg_wm_base_get_xdg_surface(wm_base, dlg_surface);
	xdg_surface_add_listener(dlg_xsurface, &dlg_surface_listener, NULL);
	dlg_toplevel = xdg_surface_get_toplevel(dlg_xsurface);
	xdg_toplevel_add_listener(dlg_toplevel, &dlg_toplevel_listener, NULL);
	xdg_toplevel_set_parent(dlg_toplevel, toplevel);
	xdg_toplevel_set_title(dlg_toplevel, "testapp_dialog");
	wl_surface_commit(dlg_surface);
}

/* --- Popup menu ---------------------------------------------------------- */

static void
destroy_submenu(void)
{
	if (sub != NULL) {
		xdg_popup_destroy(sub);
		sub = NULL;
	}
	if (sub_xsurface != NULL) {
		xdg_surface_destroy(sub_xsurface);
		sub_xsurface = NULL;
	}
	if (sub_surface != NULL) {
		wl_surface_destroy(sub_surface);
		sub_surface = NULL;
	}
	sub_mapped = false;
}

static void
destroy_popup(void)
{
	destroy_submenu();	/* the topmost menu goes first */
	if (pop != NULL) {
		xdg_popup_destroy(pop);
		pop = NULL;
	}
	if (pop_xsurface != NULL) {
		xdg_surface_destroy(pop_xsurface);
		pop_xsurface = NULL;
	}
	if (pop_surface != NULL) {
		wl_surface_destroy(pop_surface);
		pop_surface = NULL;
	}
	pop_mapped = false;
}

static void
pop_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
	struct wl_buffer	*b;

	(void)data;
	xdg_surface_ack_configure(xs, serial);
	if ((b = create_buffer(POPUP_W, POPUP_H, PAT_STRIPES)) == NULL)
		return;
	wl_surface_attach(pop_surface, b, 0, 0);
	wl_surface_damage_buffer(pop_surface, 0, 0, POPUP_W, POPUP_H);
	wl_surface_commit(pop_surface);
	if (!pop_mapped) {
		pop_mapped = true;
		emit("POPUP_MAPPED");
	}
}

static const struct xdg_surface_listener pop_xs_listener = {
	.configure = pop_xs_configure,
};

static void
pop_configure(void *data, struct xdg_popup *p, int32_t x, int32_t y,
    int32_t w, int32_t h)
{
	(void)data; (void)p; (void)x; (void)y; (void)w; (void)h;
}

static void
pop_done(void *data, struct xdg_popup *p)
{
	(void)data;
	(void)p;
	emit("POPUP_DONE");
	destroy_popup();
}

static const struct xdg_popup_listener pop_listener = {
	.configure = pop_configure,
	.popup_done = pop_done,
};

/* A menu off the main window that grabs the seat, as a real one does. */
static void
create_popup(void)
{
	struct xdg_positioner	*pos;

	pos = xdg_wm_base_create_positioner(wm_base);
	xdg_positioner_set_size(pos, POPUP_W, POPUP_H);
	xdg_positioner_set_anchor_rect(pos, 100, 100, 1, 1);
	pop_surface = wl_compositor_create_surface(compositor);
	pop_xsurface = xdg_wm_base_get_xdg_surface(wm_base, pop_surface);
	xdg_surface_add_listener(pop_xsurface, &pop_xs_listener, NULL);
	pop = xdg_surface_get_popup(pop_xsurface, xsurface, pos);
	xdg_popup_add_listener(pop, &pop_listener, NULL);
	xdg_popup_grab(pop, seat, last_serial);
	xdg_positioner_destroy(pos);
	wl_surface_commit(pop_surface);
}

static void
sub_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
	struct wl_buffer	*b;

	(void)data;
	xdg_surface_ack_configure(xs, serial);
	if ((b = create_buffer(SUB_W, SUB_H, PAT_STRIPES)) == NULL)
		return;
	wl_surface_attach(sub_surface, b, 0, 0);
	wl_surface_damage_buffer(sub_surface, 0, 0, SUB_W, SUB_H);
	wl_surface_commit(sub_surface);
	if (!sub_mapped) {
		sub_mapped = true;
		emit("SUBMENU_MAPPED");
	}
}

static const struct xdg_surface_listener sub_xs_listener = {
	.configure = sub_xs_configure,
};

static void
sub_done(void *data, struct xdg_popup *p)
{
	(void)data;
	(void)p;
	emit("SUBMENU_DONE");
	destroy_submenu();
}

static const struct xdg_popup_listener sub_listener = {
	.configure = pop_configure,
	.popup_done = sub_done,
};

/* A submenu off the open menu, at its right edge, grabbing too. */
static void
create_submenu(void)
{
	struct xdg_positioner	*pos;

	pos = xdg_wm_base_create_positioner(wm_base);
	xdg_positioner_set_size(pos, SUB_W, SUB_H);
	xdg_positioner_set_anchor_rect(pos, POPUP_W - 1, 10, 1, 1);
	sub_surface = wl_compositor_create_surface(compositor);
	sub_xsurface = xdg_wm_base_get_xdg_surface(wm_base, sub_surface);
	xdg_surface_add_listener(sub_xsurface, &sub_xs_listener, NULL);
	sub = xdg_surface_get_popup(sub_xsurface, pop_xsurface, pos);
	xdg_popup_add_listener(sub, &sub_listener, NULL);
	xdg_popup_grab(sub, seat, last_serial);
	xdg_positioner_destroy(pos);
	wl_surface_commit(sub_surface);
}

/* --- Main toplevel -------------------------------------------------------- */

static void
tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
    struct wl_array *states)
{
	enum xdg_toplevel_state	*st;

	(void)data;
	(void)tl;

	conf_flags[0] = '\0';
	wl_array_for_each(st, states) {
		switch (*st) {
		case XDG_TOPLEVEL_STATE_ACTIVATED:
			strlcat(conf_flags, "activated,",
			    sizeof(conf_flags));
			break;
		case XDG_TOPLEVEL_STATE_FULLSCREEN:
			strlcat(conf_flags, "fullscreen,",
			    sizeof(conf_flags));
			break;
		case XDG_TOPLEVEL_STATE_MAXIMIZED:
			strlcat(conf_flags, "maximized,",
			    sizeof(conf_flags));
			break;
		case XDG_TOPLEVEL_STATE_TILED_LEFT:
		case XDG_TOPLEVEL_STATE_TILED_RIGHT:
		case XDG_TOPLEVEL_STATE_TILED_TOP:
		case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
			if (strstr(conf_flags, "tiled") == NULL)
				strlcat(conf_flags, "tiled,",
				    sizeof(conf_flags));
			break;
		default:
			break;
		}
	}
	if (conf_flags[0] != '\0')
		conf_flags[strlen(conf_flags) - 1] = '\0';

	if (w > 0 && h > 0) {
		conf_w = (int)w;
		conf_h = (int)h;
	}
	emit("CONFIGURED %dx%d %s", conf_w, conf_h, conf_flags);
}

static void
tl_close(void *data, struct xdg_toplevel *tl)
{
	(void)data;
	(void)tl;
	emit("CLOSED");
	running = false;
}

static void
tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h)
{
	(void)data;
	(void)tl;
	(void)w;
	(void)h;
}

static void
tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps)
{
	(void)data;
	(void)tl;
	(void)caps;
}

static const struct xdg_toplevel_listener tl_listener = {
	.configure = tl_configure,
	.close = tl_close,
	.configure_bounds = tl_bounds,
	.wm_capabilities = tl_caps,
};

static void
surf_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
	struct wl_buffer	*buffer;
	int			 w, h;

	(void)data;

	xdg_surface_ack_configure(xs, serial);

	w = (conf_w > 0) ? conf_w : 640;
	h = (conf_h > 0) ? conf_h : 480;

	buffer = create_buffer(w, h, main_pattern);
	if (buffer == NULL)
		return;
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, w, h);
	wl_surface_commit(surface);

	cur_w = w;
	cur_h = h;
	if (!mapped) {
		mapped = true;
		emit("MAPPED %dx%d", w, h);
		if (dlg_wanted)
			create_transient();
		run_startup_cmds();
	} else
		emit("COMMITTED %dx%d", w, h);
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surf_configure,
};

/* --- Registry ------------------------------------------------------------- */

static void
wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = wm_base_ping,
};

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
    const char *iface, uint32_t version)
{
	(void)data;
	(void)version;

	if (strcmp(iface, wl_compositor_interface.name) == 0)
		compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 4);
	else if (strcmp(iface, wl_shm_interface.name) == 0)
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (strcmp(iface, wl_seat_interface.name) == 0) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
		wm_base = wl_registry_bind(reg, name,
		    &xdg_wm_base_interface, 2);
		xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
	} else if (strcmp(iface, wl_data_device_manager_interface.name) == 0)
		ddm = wl_registry_bind(reg, name,
		    &wl_data_device_manager_interface, 3);
	else if (strcmp(iface,
	    zwp_primary_selection_device_manager_v1_interface.name) == 0)
		pdm = wl_registry_bind(reg, name,
		    &zwp_primary_selection_device_manager_v1_interface, 1);
	else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0)
		shape_mgr = wl_registry_bind(reg, name,
		    &wp_cursor_shape_manager_v1_interface, 1);
}

static void
registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* --- The clipboard and the primary selection ------------------------------ */

/* An owner's source asked for its text: write it and close. */
static void
put_text(int32_t fd, const char *text)
{
	size_t	off, len;
	ssize_t	n;

	len = strlen(text);
	for (off = 0; off < len; off += (size_t)n) {
		n = write(fd, text + off, len - off);
		if (n <= 0)
			break;
	}
	close(fd);
}

static void
src_target(void *data, struct wl_data_source *src, const char *mime)
{
	(void)data;
	(void)src;
	(void)mime;
}

static void
src_send(void *data, struct wl_data_source *src, const char *mime,
    int32_t fd)
{
	(void)data;
	(void)src;
	(void)mime;
	put_text(fd, clip_text);
}

/* Another owns the clipboard now. */
static void
src_cancelled(void *data, struct wl_data_source *src)
{
	(void)data;
	wl_data_source_destroy(src);
	emit("CLIP_LOST");
}

static const struct wl_data_source_listener src_listener = {
	.target = src_target,
	.send = src_send,
	.cancelled = src_cancelled,
};

static void
psrc_send(void *data, struct zwp_primary_selection_source_v1 *src,
    const char *mime, int32_t fd)
{
	(void)data;
	(void)src;
	(void)mime;
	put_text(fd, prim_text);
}

static void
psrc_cancelled(void *data, struct zwp_primary_selection_source_v1 *src)
{
	(void)data;
	zwp_primary_selection_source_v1_destroy(src);
	emit("PRIM_LOST");
}

static const struct zwp_primary_selection_source_v1_listener psrc_listener = {
	.send = psrc_send,
	.cancelled = psrc_cancelled,
};

/*
 * The text types, as a toolkit offers them and in the order one takes
 * them: an X11 owner (xwayland-satellite, the xwm) names its own.  An
 * offer keeps the ones it was offered as a mask, its user data.
 */
static const char *const text_mimes[] = { CLIP_MIME, "UTF8_STRING",
    "text/plain", "STRING", "TEXT" };
#define N_TEXT_MIMES	(sizeof(text_mimes) / sizeof(text_mimes[0]))

static unsigned
mime_bit(const char *mime)
{
	size_t	i;

	for (i = 0; i < N_TEXT_MIMES; i++)
		if (strcmp(mime, text_mimes[i]) == 0)
			return (1U << i);
	return (0);
}

/* The best text type in mask, or NULL. */
static const char *
mime_pick(const unsigned *mask)
{
	size_t	i;

	for (i = 0; mask != NULL && i < N_TEXT_MIMES; i++)
		if (*mask & (1U << i))
			return (text_mimes[i]);
	return (NULL);
}

static void
doffer_offer(void *data, struct wl_data_offer *offer, const char *mime)
{
	(void)offer;
	*(unsigned *)data |= mime_bit(mime);
}

static void
doffer_source_actions(void *data, struct wl_data_offer *offer, uint32_t a)
{
	(void)data;
	(void)offer;
	(void)a;
}

static void
doffer_action(void *data, struct wl_data_offer *offer, uint32_t a)
{
	(void)data;
	(void)offer;
	(void)a;
}

static const struct wl_data_offer_listener doffer_listener = {
	.offer = doffer_offer,
	.source_actions = doffer_source_actions,
	.action = doffer_action,
};

static void
poffer_offer(void *data, struct zwp_primary_selection_offer_v1 *offer,
    const char *mime)
{
	(void)offer;
	*(unsigned *)data |= mime_bit(mime);
}

static const struct zwp_primary_selection_offer_v1_listener poffer_listener = {
	.offer = poffer_offer,
};

static void
drop_doffer(struct wl_data_offer *offer)
{
	free(wl_data_offer_get_user_data(offer));
	wl_data_offer_destroy(offer);
}

static void
ddev_data_offer(void *data, struct wl_data_device *dev,
    struct wl_data_offer *offer)
{
	unsigned	*mask;

	(void)data;
	(void)dev;
	if ((mask = calloc(1, sizeof(*mask))) == NULL)
		err(1, "calloc");
	wl_data_offer_add_listener(offer, &doffer_listener, mask);
}

static void
ddev_enter(void *data, struct wl_data_device *dev, uint32_t serial,
    struct wl_surface *surf, wl_fixed_t x, wl_fixed_t y,
    struct wl_data_offer *offer)
{
	(void)data;
	(void)dev;
	(void)serial;
	(void)surf;
	(void)x;
	(void)y;
	if (offer != NULL)
		drop_doffer(offer);
}

static void
ddev_leave(void *data, struct wl_data_device *dev)
{
	(void)data;
	(void)dev;
}

static void
ddev_motion(void *data, struct wl_data_device *dev, uint32_t time,
    wl_fixed_t x, wl_fixed_t y)
{
	(void)data;
	(void)dev;
	(void)time;
	(void)x;
	(void)y;
}

static void
ddev_drop(void *data, struct wl_data_device *dev)
{
	(void)data;
	(void)dev;
}

/* The clipboard as this window sees it now: an offer, or none. */
static void
ddev_selection(void *data, struct wl_data_device *dev,
    struct wl_data_offer *offer)
{
	(void)data;
	(void)dev;
	if (clip_offer != NULL)
		drop_doffer(clip_offer);
	clip_offer = offer;
}

static const struct wl_data_device_listener ddev_listener = {
	.data_offer = ddev_data_offer,
	.enter = ddev_enter,
	.leave = ddev_leave,
	.motion = ddev_motion,
	.drop = ddev_drop,
	.selection = ddev_selection,
};

static void
pdev_data_offer(void *data, struct zwp_primary_selection_device_v1 *dev,
    struct zwp_primary_selection_offer_v1 *offer)
{
	unsigned	*mask;

	(void)data;
	(void)dev;
	if ((mask = calloc(1, sizeof(*mask))) == NULL)
		err(1, "calloc");
	zwp_primary_selection_offer_v1_add_listener(offer, &poffer_listener,
	    mask);
}

static void
pdev_selection(void *data, struct zwp_primary_selection_device_v1 *dev,
    struct zwp_primary_selection_offer_v1 *offer)
{
	(void)data;
	(void)dev;
	if (prim_offer != NULL) {
		free(zwp_primary_selection_offer_v1_get_user_data(prim_offer));
		zwp_primary_selection_offer_v1_destroy(prim_offer);
	}
	prim_offer = offer;
}

static const struct zwp_primary_selection_device_v1_listener pdev_listener = {
	.data_offer = pdev_data_offer,
	.selection = pdev_selection,
};

/* sync: the compositor answered, so all it sent before is in. */
static void
sync_done(void *data, struct wl_callback *cb, uint32_t serial)
{
	(void)data;
	(void)serial;
	wl_callback_destroy(cb);
	if (waiting == WAIT_SYNC)
		waiting = WAIT_NONE;
	emit("OK sync");
}

static const struct wl_callback_listener sync_listener = {
	.done = sync_done,
};

/* copy or pcopy: own the selection, holding text. */
static void
own_selection(bool primary, const char *text)
{
	struct wl_data_source			*src;
	struct zwp_primary_selection_source_v1	*psrc;
	size_t					 i;

	if (primary ? pdev == NULL : ddev == NULL) {
		emit("ERR %s: no %s device", primary ? "pcopy" : "copy",
		    primary ? "primary selection" : "data");
		return;
	}
	if (primary) {
		(void)strlcpy(prim_text, text, sizeof(prim_text));
		psrc = zwp_primary_selection_device_manager_v1_create_source(
		    pdm);
		zwp_primary_selection_source_v1_add_listener(psrc,
		    &psrc_listener, NULL);
		for (i = 0; i < N_TEXT_MIMES; i++)
			zwp_primary_selection_source_v1_offer(psrc,
			    text_mimes[i]);
		zwp_primary_selection_device_v1_set_selection(pdev, psrc,
		    kbd_serial);
	} else {
		(void)strlcpy(clip_text, text, sizeof(clip_text));
		src = wl_data_device_manager_create_data_source(ddm);
		wl_data_source_add_listener(src, &src_listener, NULL);
		for (i = 0; i < N_TEXT_MIMES; i++)
			wl_data_source_offer(src, text_mimes[i]);
		wl_data_device_set_selection(ddev, src, kbd_serial);
	}
	emit("OK %s", primary ? "pcopy" : "copy");
}

/*
 * paste or ppaste: ask the selection's owner for its text into a pipe
 * the main loop reads; PASTE (PPASTE) text.  Nothing there, or nothing
 * read, is asked again until PASTE_MS is out, then none: a bridge (the
 * sync, xwayland-satellite) may still be filling the selection in.
 */
static bool	paste_primary;
static long	paste_retry_at;

static void
paste_try(void)
{
	const char	*mime;
	int		 p[2];

	if (paste_primary)
		mime = prim_offer == NULL ? NULL : mime_pick(
		    zwp_primary_selection_offer_v1_get_user_data(prim_offer));
	else
		mime = clip_offer == NULL ? NULL :
		    mime_pick(wl_data_offer_get_user_data(clip_offer));
	if (mime == NULL) {
		if (now_ms() < paste_deadline) {
			paste_retry_at = now_ms() + 100;
			return;			/* still WAIT_PASTE */
		}
		waiting = WAIT_NONE;
		emit("%s none", paste_tag);
		return;
	}
	if (pipe(p) != 0) {
		waiting = WAIT_NONE;
		emit("ERR %s: pipe", paste_tag);
		return;
	}
	if (paste_primary)
		zwp_primary_selection_offer_v1_receive(prim_offer, mime, p[1]);
	else
		wl_data_offer_receive(clip_offer, mime, p[1]);
	close(p[1]);
	wl_display_flush(display);
	paste_fd = p[0];
	paste_len = 0;
}

static void
start_paste(bool primary)
{
	if (waiting == WAIT_PASTE) {
		emit("ERR %s: a paste is in flight", paste_tag);
		return;
	}
	paste_tag = primary ? "PPASTE" : "PASTE";
	paste_primary = primary;
	paste_deadline = now_ms() + PASTE_MS;
	waiting = WAIT_PASTE;
	paste_try();
}

/* The pipe readable, or the paste out of time: say what came. */
static void
read_paste(bool timed_out)
{
	ssize_t	n;

	if (!timed_out) {
		n = read(paste_fd, paste_buf + paste_len,
		    sizeof(paste_buf) - 1 - paste_len);
		if (n > 0) {
			paste_len += (size_t)n;
			if (paste_len < sizeof(paste_buf) - 1)
				return;
		}
	}
	paste_buf[paste_len] = '\0';
	close(paste_fd);
	paste_fd = -1;
	if (!timed_out && paste_len == 0 && now_ms() < paste_deadline) {
		paste_retry_at = now_ms() + 100;
		return;				/* still WAIT_PASTE */
	}
	waiting = WAIT_NONE;
	if (timed_out)
		emit("%s timeout", paste_tag);
	else
		emit("%s %s", paste_tag, paste_len > 0 ? paste_buf : "none");
}

/* --- Command handling ------------------------------------------------------ */

static enum pattern
parse_pattern(const char *s, enum pattern fallback)
{
	if (s == NULL)
		return (fallback);
	if (strcmp(s, "checker") == 0)
		return (PAT_CHECKER);
	if (strcmp(s, "stripes") == 0)
		return (PAT_STRIPES);
	if (strcmp(s, "solid") == 0)
		return (PAT_SOLID);
	return (fallback);
}

static void
handle_command(char *line)
{
	char	*cmd, *arg, *sp;

	/* Strip trailing whitespace. */
	sp = line + strlen(line);
	while (sp > line && (sp[-1] == '\n' || sp[-1] == '\r' ||
	    sp[-1] == ' '))
		*--sp = '\0';
	if (line[0] == '\0')
		return;

	cmd = line;
	arg = strchr(line, ' ');
	if (arg != NULL) {
		*arg++ = '\0';
		while (*arg == ' ')
			arg++;
	}

	if (strcmp(cmd, "transient") == 0) {
		int	w, h;
		char	pat[16] = "";

		if (arg == NULL ||
		    sscanf(arg, "%dx%d %15s", &w, &h, pat) < 2 ||
		    w < 1 || h < 1 || w > 16384 || h > 16384) {
			emit("ERR transient WxH [pattern]");
			return;
		}
		if (!mapped) {
			emit("ERR not mapped yet");
			return;
		}
		if (dlg_surface != NULL)
			destroy_transient();
		dlg_req_w = w;
		dlg_req_h = h;
		dlg_pattern = parse_pattern(pat[0] ? pat : NULL,
		    PAT_STRIPES);
		dlg_wanted = true;
		create_transient();
		emit("OK transient");
	} else if (strcmp(cmd, "popup") == 0) {
		if (!mapped) {
			emit("ERR not mapped yet");
			return;
		}
		if (pop != NULL)
			destroy_popup();
		create_popup();
		emit("OK popup");
	} else if (strcmp(cmd, "submenu") == 0) {
		if (!pop_mapped) {
			emit("ERR no menu");
			return;
		}
		if (sub != NULL)
			destroy_submenu();
		create_submenu();
		emit("OK submenu");
	} else if (strcmp(cmd, "cursor") == 0) {
		if (set_own_cursor())
			emit("OK cursor");
		else
			emit("ERR cursor");
	} else if (strcmp(cmd, "hide") == 0) {
		if (pointer == NULL)
			emit("ERR hide");
		else {
			wl_pointer_set_cursor(pointer, enter_serial, NULL, 0, 0);
			emit("OK hide");
		}
	} else if (strcmp(cmd, "shape") == 0) {
		if (set_shape(arg))
			emit("OK shape");
		else
			emit("ERR shape");
	} else if (strcmp(cmd, "close_transient") == 0) {
		dlg_wanted = false;
		destroy_transient();
		emit("OK close_transient");
	} else if (strcmp(cmd, "fullscreen") == 0) {
		if (arg != NULL && arg[0] == '1')
			xdg_toplevel_set_fullscreen(toplevel, NULL);
		else
			xdg_toplevel_unset_fullscreen(toplevel);
		wl_surface_commit(surface);
		emit("OK fullscreen");
	} else if (strcmp(cmd, "maximize") == 0) {
		if (arg != NULL && arg[0] == '1')
			xdg_toplevel_set_maximized(toplevel);
		else
			xdg_toplevel_unset_maximized(toplevel);
		wl_surface_commit(surface);
		emit("OK maximize");
	} else if (strcmp(cmd, "title") == 0) {
		if (arg == NULL) {
			emit("ERR title TEXT");
			return;
		}
		xdg_toplevel_set_title(toplevel, arg);
		wl_surface_commit(surface);
		emit("OK title");
	} else if (strcmp(cmd, "report") == 0) {
		emit("REPORT size=%dx%d configured=%dx%d flags=%s "
		    "transient=%s %dx%d", cur_w, cur_h, conf_w, conf_h,
		    conf_flags[0] ? conf_flags : "-",
		    dlg_mapped ? "mapped" : "none", dlg_w, dlg_h);
	} else if (strcmp(cmd, "quit") == 0) {
		emit("OK quit");
		running = false;
	} else if (strcmp(cmd, "focus") == 0) {
		if (has_focus)
			emit("OK focus");
		else
			waiting = WAIT_FOCUS;
	} else if (strcmp(cmd, "sync") == 0) {
		wl_callback_add_listener(wl_display_sync(display),
		    &sync_listener, NULL);
		waiting = WAIT_SYNC;
	} else if (strcmp(cmd, "copy") == 0 || strcmp(cmd, "pcopy") == 0) {
		if (arg == NULL) {
			emit("ERR %s TEXT", cmd);
			return;
		}
		own_selection(cmd[0] == 'p', arg);
	} else if (strcmp(cmd, "paste") == 0)
		start_paste(false);
	else if (strcmp(cmd, "ppaste") == 0)
		start_paste(true);
	else
		emit("ERR unknown command '%s'", cmd);
}

/*
 * Accumulate stream data and dispatch complete lines.  Each channel
 * (stdin, socket client) keeps its own buffer.
 */
struct linebuf {
	char	buf[512];
	size_t	len;
	bool	discard;	/* dropping an oversized line */
};

static void
feed_lines(struct linebuf *lb, const char *data, ssize_t n)
{
	ssize_t	i;
	char	*nl;

	for (i = 0; i < n; i++) {
		/*
		 * An oversized line is discarded through its newline;
		 * silently dropping the newline instead would leave
		 * the buffer full and wedge the channel forever.
		 */
		if (!lb->discard && lb->len >= sizeof(lb->buf) - 1) {
			lb->discard = true;
			lb->len = 0;
		}
		if (lb->discard) {
			if (data[i] == '\n') {
				lb->discard = false;
				emit("ERR line too long");
			}
			continue;
		}
		lb->buf[lb->len++] = data[i];
	}
	lb->buf[lb->len] = '\0';

	while ((nl = strchr(lb->buf, '\n')) != NULL) {
		*nl = '\0';
		handle_command(lb->buf);
		lb->len -= (size_t)(nl - lb->buf) + 1;
		memmove(lb->buf, nl + 1, lb->len + 1);
	}
}

/*
 * -e startup commands, semicolon-separated, run once the main window
 * is mapped — lets a spawn line script the app where no command
 * channel reaches (e.g. inside a container session).  A command that
 * waits (focus, paste) holds the rest until it is done; the main loop
 * calls again.
 */
static void
run_startup_cmds(void)
{
	char	*cmd;

	if (startup_cmds == NULL)
		return;
	if (startup_next == NULL)
		startup_next = startup_cmds;

	while ((cmd = startup_next) != NULL && waiting == WAIT_NONE) {
		startup_next = strchr(cmd, ';');
		if (startup_next != NULL)
			*startup_next++ = '\0';
		while (*cmd == ' ')
			cmd++;
		if (*cmd != '\0')
			handle_command(cmd);
	}
	/* Every command issued: a last one still waiting holds no text. */
	if (startup_next == NULL) {
		free(startup_cmds);
		startup_cmds = NULL;
	}
}

/* --- Main ------------------------------------------------------------------ */

int
main(int argc, char **argv)
{
	struct linebuf	stdin_lb, sock_lb;
	struct pollfd	pfd[5];
	long		deadline;
	bool		stdin_open = true;
	int		ch, nfds, wl_fd, timeout;

	memset(&stdin_lb, 0, sizeof(stdin_lb));
	memset(&sock_lb, 0, sizeof(sock_lb));

	while ((ch = getopt(argc, argv, "t:a:c:C:g:p:d:S:e:")) != -1) {
		switch (ch) {
		case 't':
			win_title = optarg;
			break;
		case 'a':
			app_id = optarg;
			break;
		case 'e':
			startup_cmds = strdup(optarg);
			if (startup_cmds == NULL) {
				perror("strdup");
				return (1);
			}
			break;
		case 'c':
			base_color = (uint32_t)strtoul(optarg, NULL, 16) &
			    0xffffff;
			break;
		case 'C':
			cursor_color = (uint32_t)strtoul(optarg, NULL, 16) &
			    0xffffff;
			cursor_wanted = true;
			break;
		case 'g':
			grid = atoi(optarg);
			if (grid < 2)
				grid = 2;
			break;
		case 'p':
			main_pattern = parse_pattern(optarg, PAT_CHECKER);
			break;
		case 'd':
			duration_ms = atoi(optarg);
			break;
		case 'S':
			sock_path = optarg;
			break;
		default:
			fprintf(stderr, "usage: wl_testapp [-t title] [-a app_id]"
			    " [-c RRGGBB] [-C RRGGBB] [-g grid] [-p pattern]"
			    " [-d ms] [-S sockpath] [-e cmds]\n");
			return (1);
		}
	}

	if (sock_path != NULL) {
		struct sockaddr_un	sun;

		if (strlen(sock_path) >= sizeof(sun.sun_path)) {
			fprintf(stderr, "socket path too long\n");
			return (1);
		}
		listen_fd = socket(AF_UNIX,
		    SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (listen_fd < 0) {
			perror("socket");
			return (1);
		}
		memset(&sun, 0, sizeof(sun));
		sun.sun_family = AF_UNIX;
		strlcpy(sun.sun_path, sock_path, sizeof(sun.sun_path));
		unlink(sock_path);
		if (bind(listen_fd, (struct sockaddr *)&sun,
		    sizeof(sun)) < 0 || listen(listen_fd, 1) < 0) {
			perror("bind/listen");
			return (1);
		}
	}

	/*
	 * The socket client can vanish between poll iterations; a
	 * write into the dead peer must not kill the instrument.
	 */
	(void)signal(SIGPIPE, SIG_IGN);

	xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (xkb_ctx == NULL) {
		fprintf(stderr, "xkb_context_new failed\n");
		return (1);
	}

	display = wl_display_connect(NULL);
	if (display == NULL) {
		fprintf(stderr, "cannot connect to wayland display\n");
		return (1);
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);

	if (compositor == NULL || shm == NULL || wm_base == NULL) {
		fprintf(stderr, "missing wayland globals\n");
		return (1);
	}
	/* The selections: a compositor that offers none leaves copy and
	 * paste saying so. */
	if (seat != NULL && ddm != NULL) {
		ddev = wl_data_device_manager_get_data_device(ddm, seat);
		wl_data_device_add_listener(ddev, &ddev_listener, NULL);
	}
	if (seat != NULL && pdm != NULL) {
		pdev = zwp_primary_selection_device_manager_v1_get_device(pdm,
		    seat);
		zwp_primary_selection_device_v1_add_listener(pdev,
		    &pdev_listener, NULL);
	}

	surface = wl_compositor_create_surface(compositor);
	xsurface = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(xsurface, &surface_listener, NULL);
	toplevel = xdg_surface_get_toplevel(xsurface);
	xdg_toplevel_add_listener(toplevel, &tl_listener, NULL);
	xdg_toplevel_set_title(toplevel, win_title);
	xdg_toplevel_set_app_id(toplevel, app_id);
	wl_surface_commit(surface);

	emit("READY");

	wl_fd = wl_display_get_fd(display);
	deadline = duration_ms > 0 ? now_ms() + duration_ms : 0;

	while (running) {
		int	wl_i, in_i, ls_i, cl_i, pa_i;

		if (deadline != 0 && now_ms() >= deadline)
			break;

		wl_display_flush(display);

		nfds = 0;
		wl_i = nfds;
		pfd[nfds].fd = wl_fd;
		pfd[nfds].events = POLLIN;
		pfd[nfds++].revents = 0;
		in_i = -1;
		if (stdin_open) {
			in_i = nfds;
			pfd[nfds].fd = STDIN_FILENO;
			pfd[nfds].events = POLLIN;
			pfd[nfds++].revents = 0;
		}
		ls_i = -1;
		if (listen_fd >= 0) {
			ls_i = nfds;
			pfd[nfds].fd = listen_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds++].revents = 0;
		}
		cl_i = -1;
		if (client_fd >= 0) {
			cl_i = nfds;
			pfd[nfds].fd = client_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds++].revents = 0;
		}
		pa_i = -1;
		if (paste_fd >= 0) {
			pa_i = nfds;
			pfd[nfds].fd = paste_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds++].revents = 0;
		}

		timeout = 200;
		if (deadline != 0) {
			long left = deadline - now_ms();

			if (left < timeout)
				timeout = (left > 0) ? (int)left : 0;
		}
		if (poll(pfd, (nfds_t)nfds, timeout) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		if (pfd[wl_i].revents & POLLIN) {
			if (wl_display_dispatch(display) == -1)
				break;
		} else if (pfd[wl_i].revents & (POLLHUP | POLLERR))
			break;

		if (pa_i >= 0 && pfd[pa_i].revents != 0)
			read_paste(false);
		else if (paste_fd >= 0 && now_ms() >= paste_deadline)
			read_paste(true);
		else if (waiting == WAIT_PASTE && paste_fd < 0 &&
		    now_ms() >= paste_retry_at)
			paste_try();
		/* -e: what a focus or a paste held, once it is done. */
		if (mapped && startup_cmds != NULL && waiting == WAIT_NONE)
			run_startup_cmds();

		if (in_i >= 0 && pfd[in_i].revents != 0) {
			char	buf[256];
			ssize_t	n;

			n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n > 0)
				feed_lines(&stdin_lb, buf, n);
			else if (n == 0 || (pfd[in_i].revents &
			    (POLLHUP | POLLNVAL))) {
				/*
				 * EOF (or /dev/null under a spawn):
				 * stop polling stdin, or the loop
				 * spins at full speed forever.  The
				 * socket can still drive us.
				 */
				stdin_open = false;
			}
		}

		if (ls_i >= 0 && (pfd[ls_i].revents & POLLIN)) {
			int	fd;

			fd = accept4(listen_fd, NULL, NULL,
			    SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (fd >= 0) {
				if (client_fd >= 0)
					close(client_fd);
				client_fd = fd;
				sock_lb.len = 0;
				sock_lb.discard = false;
				/* Not part of this poll; revents for
				 * the new client would be stale. */
				continue;
			}
		}
		if (cl_i >= 0 && (pfd[cl_i].revents & (POLLIN | POLLHUP))) {
			char	buf[256];
			ssize_t	n;

			n = read(client_fd, buf, sizeof(buf));
			if (n > 0)
				feed_lines(&sock_lb, buf, n);
			else if (n == 0 ||
			    (n < 0 && errno != EINTR &&
			     errno != EAGAIN)) {
				close(client_fd);
				client_fd = -1;
			}
		}
	}

	emit("DONE");

	destroy_transient();
	if (toplevel != NULL)
		xdg_toplevel_destroy(toplevel);
	if (xsurface != NULL)
		xdg_surface_destroy(xsurface);
	if (surface != NULL)
		wl_surface_destroy(surface);
	if (client_fd >= 0)
		close(client_fd);
	if (listen_fd >= 0) {
		close(listen_fd);
		unlink(sock_path);
	}
	wl_display_disconnect(display);
	return (0);
}
