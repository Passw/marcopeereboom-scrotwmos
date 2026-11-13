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
 * Minimal Wayland test client for scrotwmos integration tests.
 *
 * Creates an XDG toplevel surface, attaches a shared-memory buffer,
 * and reports events to stdout in a machine-parseable format.
 * Binds the wl_seat so keyboard focus and key events are observable.
 *
 * Usage: wl_test_client [-A] [-t title] [-d duration_ms]
 *
 * -d 0: no deadline; the client lives until it is killed or closed.
 *
 * -A animates: a new color at every frame callback.
 * -R: once shown, its first row red and its last blue, those damaged;
 *    "ROWS <w> <h>" said.
 *
 * Output format (one event per line):
 *   CONFIGURED <width> <height>
 *   ACTIVATED
 *   DEACTIVATED
 *   FOCUS_IN
 *   FOCUS_OUT
 *   KEY <keycode> pressed|released
 *   MODS <depressed>
 *   CLOSED
 *   MAPPED
 *   DONE
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "tally.h"
#include "xdg-shell-protocol.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include "xdg-activation-v1-client.h"
#include "xdg-decoration-unstable-v1-client.h"

/* --- Globals ------------------------------------------------------------- */

static struct wl_display	*display;
static struct wl_registry	*registry;
static struct wl_compositor	*compositor;
static struct wl_shm		*shm;
static struct wl_seat		*seat;
static struct wl_keyboard	*keyboard;
static struct xdg_wm_base	*xdg_wm_base;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct xdg_activation_v1	*xdg_activation;
static struct zxdg_decoration_manager_v1 *decoration_mgr;

static struct wl_surface	*surface;
static struct xdg_surface	*xdg_surface;
static struct xdg_toplevel	*xdg_toplevel;
static struct zwlr_layer_surface_v1 *layer_surface;

static int			 conf_width;
static int			 conf_height;
static bool			 configured;
static bool			 closed;
static bool			 has_focus;
static bool			 layer_mode;
/* Which zwlr_layer_shell_v1 layer -l asks for. */
static uint32_t			 layer_want = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
static bool			 activation_mode;
static bool			 activation_token_received;
static bool			 fullscreen_mode;
/* -A: a new color at every frame callback, as an animation draws. */
static bool			 animate_mode;
/* -R: once shown, its first row red and its last blue, those damaged. */
static bool			 rows_mode;
static bool			 rows_done;
static bool			 dialog_mode;
/* -Q: its close opens a second window, as a quit prompt; out on its. */
static bool			 quit_mode;
static bool			 quit_asked;
/* -U: a toplevel never mapped, no buffer.  -H: a close taken, ignored. */
static bool			 unmapped_mode;
static bool			 hung_mode;
static int			 duration_ms = 2000;
static const char		*win_title = "wl_test";
static int			 geom_inset;
static uint32_t			 fill_color = 0xff003366;

/* --- SHM buffer ---------------------------------------------------------- */

static int
create_shm_file(size_t size)
{
	char	name[] = "/tmp/wl-shm-XXXXXX";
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

static struct wl_buffer *
create_buffer(int width, int height)
{
	struct wl_shm_pool	*pool;
	struct wl_buffer	*buffer;
	int			 stride, size, fd;
	uint32_t		*data;

	stride = width * 4;
	size = stride * height;

	fd = create_shm_file((size_t)size);
	if (fd < 0)
		return (NULL);

	data = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return (NULL);
	}

	/* Fill with a solid color (-c, default dark blue). */
	{
		int	i;
		for (i = 0; i < width * height; i++)
			data[i] = fill_color;
	}

	pool = wl_shm_create_pool(shm, fd, size);
	buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
	    stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);

	munmap(data, (size_t)size);
	close(fd);

	return (buffer);
}

/* --- -A: an animation ---------------------------------------------------- */

/* Each frame's buffer goes once the compositor lets it go. */
static void
buffer_release(void *data, struct wl_buffer *buffer)
{
	(void)data;
	wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = {
	.release = buffer_release,
};

static void	anim_frame(void *, struct wl_callback *, uint32_t);

static const struct wl_callback_listener anim_listener = {
	.done = anim_frame,
};

/*
 * The next frame: a new color, drawn whole, and a frame callback asked
 * for.  A surface the compositor does not show gets no callback, and
 * then this draws nothing.
 */
static void
anim_frame(void *data, struct wl_callback *cb, uint32_t time)
{
	struct wl_buffer	*buffer;
	int			 w, h;

	(void)data;
	(void)time;
	if (cb != NULL)
		wl_callback_destroy(cb);
	w = conf_width > 0 ? conf_width : 200;
	h = conf_height > 0 ? conf_height : 200;
	fill_color = 0xff000000 | ((fill_color + 0x010101) & 0xffffff);
	if ((buffer = create_buffer(w, h)) == NULL)
		return;
	wl_buffer_add_listener(buffer, &buffer_listener, NULL);
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, w, h);
	wl_callback_add_listener(wl_surface_frame(surface), &anim_listener,
	    NULL);
	wl_surface_commit(surface);
}

/* --- -R: two rows ------------------------------------------------------- */

static void	rows_frame(void *, struct wl_callback *, uint32_t);

static const struct wl_callback_listener rows_listener = {
	.done = rows_frame,
};

/*
 * The frame after the first shown: the same fill, its first row red
 * (ff0000) and its last blue (0000ff), and only those two rows damaged,
 * as a cursor or a scroll damages a compositor's first and last rows.
 */
static void
rows_frame(void *data, struct wl_callback *cb, uint32_t time)
{
	struct wl_shm_pool	*pool;
	struct wl_buffer	*buffer;
	uint32_t		*px;
	int			 w, h, fd, i;
	size_t			 size;

	(void)data;
	(void)time;
	if (cb != NULL)
		wl_callback_destroy(cb);
	/* Once, and only at a size the compositor gave: the next configure's. */
	if (rows_done || conf_width <= 0 || conf_height <= 0)
		return;
	rows_done = true;
	w = conf_width;
	h = conf_height;
	size = (size_t)w * 4 * (size_t)h;
	if ((fd = create_shm_file(size)) < 0)
		return;
	px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (px == MAP_FAILED) {
		close(fd);
		return;
	}
	for (i = 0; i < w * h; i++)
		px[i] = fill_color;
	for (i = 0; i < w; i++) {
		px[i] = 0xffff0000;
		px[(h - 1) * w + i] = 0xff0000ff;
	}
	pool = wl_shm_create_pool(shm, fd, (int32_t)size);
	buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
	    WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	munmap(px, size);
	close(fd);
	wl_buffer_add_listener(buffer, &buffer_listener, NULL);
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, w, 1);
	wl_surface_damage_buffer(surface, 0, h - 1, w, 1);
	wl_surface_commit(surface);
	printf("ROWS %d %d\n", w, h);
	fflush(stdout);
}

/* --- Layer surface listeners ---------------------------------------------- */

static void
layer_surface_configure(void *data,
    struct zwlr_layer_surface_v1 *lsurface, uint32_t serial,
    uint32_t width, uint32_t height)
{
	struct wl_buffer	*buffer;

	(void)data;

	zwlr_layer_surface_v1_ack_configure(lsurface, serial);

	conf_width = (int)width;
	conf_height = (int)height;
	printf("CONFIGURED %d %d\n", conf_width, conf_height);
	fflush(stdout);

	if (conf_width > 0 && conf_height > 0) {
		buffer = create_buffer(conf_width, conf_height);
		if (buffer != NULL) {
			wl_surface_attach(surface, buffer, 0, 0);
			wl_surface_damage_buffer(surface, 0, 0,
			    conf_width, conf_height);
			wl_surface_commit(surface);

			if (!configured) {
				configured = true;
				printf("MAPPED\n");
				fflush(stdout);
			}
		}
	}
}

static void
layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *lsurface)
{
	(void)data;
	(void)lsurface;

	closed = true;
	printf("CLOSED\n");
	fflush(stdout);
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
	.configure = layer_surface_configure,
	.closed = layer_surface_closed,
};

/* --- XDG listeners ------------------------------------------------------- */

static void
xdg_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
    int32_t width, int32_t height, struct wl_array *states)
{
	enum xdg_toplevel_state	*state;
	bool			 activated = false;

	(void)data;
	(void)toplevel;

	wl_array_for_each(state, states) {
		if (*state == XDG_TOPLEVEL_STATE_ACTIVATED)
			activated = true;
	}

	if (activated) {
		printf("ACTIVATED\n");
		fflush(stdout);
	} else {
		printf("DEACTIVATED\n");
		fflush(stdout);
	}

	if (width > 0 && height > 0) {
		conf_width = width;
		conf_height = height;
		printf("CONFIGURED %d %d\n", width, height);
		fflush(stdout);
	}
}

static void	create_dialog(void);

static void
xdg_toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	(void)data;
	(void)toplevel;

	printf("CLOSED\n");
	fflush(stdout);
	if (quit_mode && !quit_asked) {
		quit_asked = true;
		create_dialog();
		return;
	}
	if (!hung_mode)
		closed = true;
}

static void
xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *toplevel,
    int32_t width, int32_t height)
{
	(void)data;
	(void)toplevel;
	(void)width;
	(void)height;
}

static void
xdg_toplevel_wm_capabilities(void *data, struct xdg_toplevel *toplevel,
    struct wl_array *capabilities)
{
	(void)data;
	(void)toplevel;
	(void)capabilities;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = xdg_toplevel_configure,
	.close = xdg_toplevel_close,
	.configure_bounds = xdg_toplevel_configure_bounds,
	.wm_capabilities = xdg_toplevel_wm_capabilities,
};

static void
xdg_surface_configure(void *data, struct xdg_surface *xdg_surf,
    uint32_t serial)
{
	struct wl_buffer	*buffer;
	int			 w, h;

	(void)data;

	xdg_surface_ack_configure(xdg_surf, serial);
	if (unmapped_mode) {
		wl_surface_commit(surface);
		printf("UNMAPPED\n");
		fflush(stdout);
		return;
	}

	w = conf_width > 0 ? conf_width : 200;
	h = conf_height > 0 ? conf_height : 200;

	buffer = create_buffer(w, h);
	if (buffer != NULL) {
		wl_surface_attach(surface, buffer, 0, 0);
		wl_surface_damage_buffer(surface, 0, 0, w, h);
		/*
		 * -g N insets the xdg window geometry by N on every side,
		 * the way a CSD client (firefox) excludes its shadow: the
		 * buffer is w x h but the logical window is the inner rect.
		 * The compositor tiles and slices by that inner rect, so this
		 * exercises the geometry-offset path a solid SSD window does
		 * not.
		 */
		if (geom_inset > 0 && w > 2 * geom_inset && h > 2 * geom_inset)
			xdg_surface_set_window_geometry(xdg_surf, geom_inset,
			    geom_inset, w - 2 * geom_inset, h - 2 * geom_inset);
		wl_surface_commit(surface);
		if (rows_mode && !rows_done)
			wl_callback_add_listener(wl_surface_frame(surface),
			    &rows_listener, NULL);

		if (!configured) {
			configured = true;
			printf("MAPPED\n");
			fflush(stdout);

			/*
			 * Open the transient dialog only once the main
			 * window is mapped — wlroots drops a parent
			 * that is not mapped yet, and real file
			 * choosers open from a mapped window anyway.
			 */
			if (dialog_mode)
				create_dialog();
			if (animate_mode)
				anim_frame(NULL, NULL, 0);
		}
	}
}

/* --- Child dialog (transient toplevel, -C mode) -------------------------- */

static struct wl_surface	*dlg_surface;
static struct xdg_surface	*dlg_xdg_surface;
static struct xdg_toplevel	*dlg_toplevel;

/* -Q's prompt: its close is the main window's. */
static void
dlg_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
    int32_t width, int32_t height, struct wl_array *states)
{
	(void)data;
	(void)toplevel;
	(void)width;
	(void)height;
	(void)states;
}

static const struct xdg_toplevel_listener dlg_toplevel_listener = {
	.configure = dlg_toplevel_configure,
	.close = xdg_toplevel_close,
	.configure_bounds = xdg_toplevel_configure_bounds,
	.wm_capabilities = xdg_toplevel_wm_capabilities,
};

static void
dlg_surface_configure(void *data, struct xdg_surface *xdg_surf,
    uint32_t serial)
{
	struct wl_buffer	*buffer;

	(void)data;
	xdg_surface_ack_configure(xdg_surf, serial);

	buffer = create_buffer(160, 120);
	if (buffer != NULL) {
		wl_surface_attach(dlg_surface, buffer, 0, 0);
		wl_surface_damage_buffer(dlg_surface, 0, 0, 160, 120);
		wl_surface_commit(dlg_surface);
	}
}

static const struct xdg_surface_listener dlg_surface_listener = {
	.configure = dlg_surface_configure,
};

/*
 * Create a transient dialog parented to the main toplevel, the way
 * an application file chooser is: xdg_toplevel.set_parent.
 */
static void
create_dialog(void)
{
	dlg_surface = wl_compositor_create_surface(compositor);
	dlg_xdg_surface = xdg_wm_base_get_xdg_surface(xdg_wm_base,
	    dlg_surface);
	xdg_surface_add_listener(dlg_xdg_surface, &dlg_surface_listener,
	    NULL);
	dlg_toplevel = xdg_surface_get_toplevel(dlg_xdg_surface);
	if (quit_mode)
		xdg_toplevel_add_listener(dlg_toplevel, &dlg_toplevel_listener,
		    NULL);
	xdg_toplevel_set_parent(dlg_toplevel, xdg_toplevel);
	xdg_toplevel_set_title(dlg_toplevel, "dialog");
	wl_surface_commit(dlg_surface);
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void
xdg_wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = xdg_wm_base_ping,
};

/* --- Keyboard listener --------------------------------------------------- */

static void
kbd_keymap(void *data, struct wl_keyboard *kbd, uint32_t format,
    int32_t fd, uint32_t size)
{
	(void)data;
	(void)kbd;
	(void)format;
	(void)size;
	close(fd);
}

static void
kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
    struct wl_surface *surf, struct wl_array *keys)
{
	(void)data;
	(void)kbd;
	(void)serial;
	(void)surf;
	(void)keys;

	has_focus = true;
	printf("FOCUS_IN\n");
	fflush(stdout);
}

static void
kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
    struct wl_surface *surf)
{
	(void)data;
	(void)kbd;
	(void)serial;
	(void)surf;

	has_focus = false;
	printf("FOCUS_OUT\n");
	fflush(stdout);
}

static void
kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial,
    uint32_t time, uint32_t key, uint32_t state)
{
	(void)data;
	(void)kbd;
	(void)serial;
	(void)time;

	printf("KEY %u %s\n", key,
	    state == WL_KEYBOARD_KEY_STATE_PRESSED ? "pressed" : "released");
	fflush(stdout);
}

static void
kbd_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
    uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked,
    uint32_t group)
{
	(void)data;
	(void)kbd;
	(void)serial;
	(void)mods_latched;
	(void)mods_locked;
	(void)group;
	printf("MODS %u\n", mods_depressed);
	fflush(stdout);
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

static const struct wl_keyboard_listener kbd_listener = {
	.keymap = kbd_keymap,
	.enter = kbd_enter,
	.leave = kbd_leave,
	.key = kbd_key,
	.modifiers = kbd_modifiers,
	.repeat_info = kbd_repeat_info,
};

/* --- Pointer listener ---------------------------------------------------- */
/*
 * Reports pointer events with surface-local coordinates, so a test can
 * inject a click at a known screen position and assert where the client
 * received it — the coordinate transform from the host cursor through
 * the bus to a guest surface, which nothing else observes.
 */
static struct wl_pointer	*pointer;

static void
ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data; (void)p; (void)serial; (void)surf;
	printf("PTR enter %d %d\n", wl_fixed_to_int(sx), wl_fixed_to_int(sy));
	fflush(stdout);
}

static void
ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *surf)
{
	(void)data; (void)p; (void)serial; (void)surf;
	printf("PTR leave\n");
	fflush(stdout);
}

static void
ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
    wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data; (void)p; (void)time;
	printf("PTR motion %d %d\n", wl_fixed_to_int(sx), wl_fixed_to_int(sy));
	fflush(stdout);
}

static void
ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
    uint32_t button, uint32_t state)
{
	(void)data; (void)p; (void)serial; (void)time;
	printf("PTR button %u %s\n", button,
	    state == WL_POINTER_BUTTON_STATE_PRESSED ? "pressed" : "released");
	fflush(stdout);
}

static void
ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
    wl_fixed_t value)
{
	(void)data; (void)p; (void)time; (void)axis; (void)value;
}

static void
ptr_frame(void *data, struct wl_pointer *p)
{
	(void)data; (void)p;
}

static void
ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src)
{
	(void)data; (void)p; (void)src;
}

static void
ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
	(void)data; (void)p; (void)time; (void)axis;
}

static void
ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
    int32_t discrete)
{
	(void)data; (void)p; (void)axis; (void)discrete;
}

static void
ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis,
    int32_t value120)
{
	(void)data; (void)p; (void)axis; (void)value120;
}

static void
ptr_axis_relative_direction(void *data, struct wl_pointer *p, uint32_t axis,
    uint32_t direction)
{
	(void)data; (void)p; (void)axis; (void)direction;
}

static const struct wl_pointer_listener ptr_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
	.frame = ptr_frame,
	.axis_source = ptr_axis_source,
	.axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete,
	.axis_value120 = ptr_axis_value120,
	.axis_relative_direction = ptr_axis_relative_direction,
};

/* --- Seat listener ------------------------------------------------------- */

static void
seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{
	(void)data;

	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard == NULL) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &kbd_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && pointer == NULL) {
		pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(pointer, &ptr_listener, NULL);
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

/* --- XDG Activation ------------------------------------------------------ */

static void
activation_token_done(void *data, struct xdg_activation_token_v1 *token,
    const char *tok_str)
{
	(void)data;

	printf("ACTIVATION_TOKEN %s\n", tok_str);
	fflush(stdout);
	activation_token_received = true;
	xdg_activation_token_v1_destroy(token);
}

static const struct xdg_activation_token_v1_listener activation_token_listener = {
	.done = activation_token_done,
};

/* --- Registry ------------------------------------------------------------ */

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
    const char *interface, uint32_t version)
{
	(void)data;

	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 4);
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
		xdg_wm_base = wl_registry_bind(reg, name,
		    &xdg_wm_base_interface, version < 6 ? version : 6);
		xdg_wm_base_add_listener(xdg_wm_base, &wm_base_listener,
		    NULL);
	} else if (strcmp(interface, wl_seat_interface.name) == 0) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface,
		    version < 5 ? version : 5);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (strcmp(interface,
	    zwlr_layer_shell_v1_interface.name) == 0) {
		layer_shell = wl_registry_bind(reg, name,
		    &zwlr_layer_shell_v1_interface,
		    version < 4 ? version : 4);
	} else if (strcmp(interface,
	    xdg_activation_v1_interface.name) == 0) {
		xdg_activation = wl_registry_bind(reg, name,
		    &xdg_activation_v1_interface, 1);
	} else if (strcmp(interface,
	    zxdg_decoration_manager_v1_interface.name) == 0) {
		decoration_mgr = wl_registry_bind(reg, name,
		    &zxdg_decoration_manager_v1_interface, 1);
	}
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

/* --- Main ---------------------------------------------------------------- */

/* The ms left before deadline: 0 past it, -1 (poll's forever) with -d 0. */
static int
time_left(long deadline)
{
	long	left;

	if (duration_ms == 0)
		return (-1);
	left = deadline - now_ms();
	return (left > 0 ? (int)left : 0);
}

int
main(int argc, char **argv)
{
	struct pollfd	pfd;
	long		deadline;
	int		ch, ret, remaining;

	while ((ch = getopt(argc, argv, "AaCFHQRUl:c:t:d:g:")) != -1) {
		switch (ch) {
		case 'A':
			animate_mode = true;
			break;
		case 'a':
			activation_mode = true;
			break;
		case 'C':
			dialog_mode = true;
			break;
		case 'F':
			fullscreen_mode = true;
			break;
		case 'H':
			hung_mode = true;
			break;
		case 'Q':
			quit_mode = true;
			break;
		case 'U':
			unmapped_mode = true;
			break;
		case 'R':
			rows_mode = true;
			break;
		case 'l':
			layer_mode = true;
			layer_want = (uint32_t)strtoul(optarg, NULL, 10);
			if (layer_want > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
				fprintf(stderr, "layer %s is not one of "
				    "0..3\n", optarg);
				return (1);
			}
			break;
		case 'c':
			fill_color = 0xff000000 |
			    (uint32_t)strtoul(optarg, NULL, 16);
			break;
		case 't':
			win_title = optarg;
			break;
		case 'd':
			duration_ms = atoi(optarg);
			break;
		case 'g':
			geom_inset = atoi(optarg);
			break;
		default:
			fprintf(stderr,
			    "usage: wl_test_client [-A] [-a] [-C] [-F] [-H]"
			    " [-Q] [-R] [-U]"
			    " [-l layer] [-c RRGGBB] [-t title] [-d ms]"
			    " [-g inset]\n");
			return (1);
		}
	}

	display = wl_display_connect(NULL);
	if (display == NULL) {
		fprintf(stderr, "cannot connect to wayland display\n");
		return (1);
	}

	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);

	if (compositor == NULL || shm == NULL) {
		fprintf(stderr, "missing required globals\n");
		wl_display_disconnect(display);
		return (1);
	}

	if (activation_mode && xdg_activation == NULL) {
		fprintf(stderr, "xdg_activation_v1 not available\n");
		wl_display_disconnect(display);
		return (1);
	}
	if (layer_mode && layer_shell == NULL) {
		fprintf(stderr, "layer shell not available\n");
		wl_display_disconnect(display);
		return (1);
	}
	if (!layer_mode && xdg_wm_base == NULL) {
		fprintf(stderr, "xdg_wm_base not available\n");
		wl_display_disconnect(display);
		return (1);
	}

	/* Create surface. */
	surface = wl_compositor_create_surface(compositor);

	if (layer_mode) {
		layer_surface = zwlr_layer_shell_v1_get_layer_surface(
		    layer_shell, surface, NULL,
		    layer_want, "wl_test_layer");
		zwlr_layer_surface_v1_set_size(layer_surface, 0, 28);
		zwlr_layer_surface_v1_set_anchor(layer_surface,
		    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		    ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		    ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
		zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface,
		    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
		zwlr_layer_surface_v1_add_listener(layer_surface,
		    &layer_surface_listener, NULL);
		wl_surface_commit(surface);
	} else {
		xdg_surface = xdg_wm_base_get_xdg_surface(xdg_wm_base,
		    surface);
		xdg_surface_add_listener(xdg_surface, &xdg_surface_listener,
		    NULL);

		xdg_toplevel = xdg_surface_get_toplevel(xdg_surface);
		xdg_toplevel_add_listener(xdg_toplevel, &toplevel_listener,
		    NULL);
		xdg_toplevel_set_title(xdg_toplevel, win_title);
		xdg_toplevel_set_app_id(xdg_toplevel, "wl_test_client");

		/* Request SSD — exercises xdg_decoration before initial commit. */
		if (decoration_mgr != NULL) {
			struct zxdg_toplevel_decoration_v1 *deco;

			deco = zxdg_decoration_manager_v1_get_toplevel_decoration(
			    decoration_mgr, xdg_toplevel);
			zxdg_toplevel_decoration_v1_set_mode(deco,
			    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
		}

		wl_surface_commit(surface);
	}

	/* Request activation token if in activation mode. */
	if (activation_mode) {
		struct xdg_activation_token_v1 *token;

		token = xdg_activation_v1_get_activation_token(xdg_activation);
		xdg_activation_token_v1_set_surface(token, surface);
		xdg_activation_token_v1_add_listener(token,
		    &activation_token_listener, NULL);
		xdg_activation_token_v1_commit(token);
	}

	/* Request fullscreen like F11 in a real application. */
	if (fullscreen_mode && xdg_toplevel != NULL)
		xdg_toplevel_set_fullscreen(xdg_toplevel, NULL);


	/*
	 * Hand a launcher-provided activation token back, like real
	 * toolkits do at startup.  This is how the compositor's spawn
	 * workspace placement finds us.
	 */
	if (xdg_activation != NULL) {
		const char	*envtok = getenv("XDG_ACTIVATION_TOKEN");

		if (envtok != NULL && envtok[0] != '\0')
			xdg_activation_v1_activate(xdg_activation,
			    envtok, surface);
	}

	/*
	 * Event loop with poll()-based timeout.
	 *
	 * Cannot rely on SIGALRM because libwayland-client internally
	 * retries on EINTR.  Instead, drive the event loop manually:
	 * flush, prepare_read, poll with deadline, read_events, dispatch.
	 */
	deadline = now_ms() + (long)duration_ms;

	pfd.fd = wl_display_get_fd(display);
	pfd.events = POLLIN;

	while (!closed) {
		remaining = time_left(deadline);
		if (remaining == 0)
			break;

		/* Flush pending requests. */
		while (wl_display_flush(display) == -1) {
			if (errno != EAGAIN)
				goto out;
			/* Wait for writable. */
			pfd.events = POLLOUT;
			poll(&pfd, 1, remaining);
			pfd.events = POLLIN;
			remaining = time_left(deadline);
			if (remaining == 0)
				goto out;
		}

		/* Dispatch any already-queued events. */
		ret = wl_display_dispatch_pending(display);
		if (ret < 0)
			break;

		/* Prepare read and poll. */
		while (wl_display_prepare_read(display) != 0)
			wl_display_dispatch_pending(display);

		remaining = time_left(deadline);
		if (remaining == 0) {
			wl_display_cancel_read(display);
			break;
		}

		ret = poll(&pfd, 1, remaining);
		if (ret > 0)
			wl_display_read_events(display);
		else
			wl_display_cancel_read(display);

		/* Dispatch received events. */
		wl_display_dispatch_pending(display);
	}

out:
	printf("DONE\n");
	fflush(stdout);

	/* Cleanup. */
	if (keyboard != NULL)
		wl_keyboard_destroy(keyboard);
	if (seat != NULL)
		wl_seat_destroy(seat);
	if (layer_surface != NULL)
		zwlr_layer_surface_v1_destroy(layer_surface);
	if (xdg_toplevel != NULL)
		xdg_toplevel_destroy(xdg_toplevel);
	if (xdg_surface != NULL)
		xdg_surface_destroy(xdg_surface);
	if (xdg_activation != NULL)
		xdg_activation_v1_destroy(xdg_activation);
	wl_surface_destroy(surface);
	wl_display_disconnect(display);

	if (activation_mode && !activation_token_received) {
		fprintf(stderr, "activation token never received\n");
		return (1);
	}

	return (0);
}
