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
 * scrotwmd — headless wlroots compositor (session daemon).
 *
 * Runs inside a session container (or standalone for testing).
 * Provides a Wayland server for apps to connect to, captures
 * their surface pixels, and ships them to the host compositor
 * over the bus protocol.
 *
 * Input events (keyboard, pointer) arrive from the host compositor
 * via the bus and are injected into the local wlr_seat.
 *
 * Usage: scrotwmd [-f fd] [-s socket_path]
 *
 *   -f fd           Pre-connected bus fd (from session driver).
 *   -s socket_path  Listen for bus connection on unix socket.
 *
 * The Wayland server socket is created automatically; its name
 * is exported as WAYLAND_DISPLAY.
 */

#include "bus/bus_conn.h"
#include "bus/bus_msg.h"

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

/* --- constants ----------------------------------------------------------- */

#define DEFAULT_SOCK_PATH	"/tmp/scrotwmd.sock"
#define DEFAULT_WIDTH		1920
#define DEFAULT_HEIGHT		1080
#define SHM_REGION_SIZE		(64ULL * 1024 * 1024)	/* 64 MiB */

/* --- per-surface state --------------------------------------------------- */

struct swd_surface {
	uint64_t		 surface_id;
	uint64_t		 shm_offset;	/* offset in shared region */
	uint64_t		 shm_len;	/* allocated bytes */
	uint32_t		 width;
	uint32_t		 height;
	int			 mapped;

	struct wlr_xdg_toplevel	*toplevel;
	struct wlr_scene_tree	*scene_tree;

	struct wl_listener	 map;
	struct wl_listener	 unmap;
	struct wl_listener	 commit;
	struct wl_listener	 destroy;
	struct wl_listener	 set_title;
	struct wl_listener	 set_app_id;

	struct wl_list		 link;		/* in surfaces list */
};

/* --- globals ------------------------------------------------------------- */

static struct wl_display		*wl_dpy;
static struct wlr_backend		*wl_backend;
static struct wlr_renderer		*wl_renderer;
static struct wlr_allocator		*wl_allocator;
static struct wlr_scene			*scene;
static struct wlr_scene_tree		*surface_tree;
static struct wlr_scene_output_layout	*scene_layout;
static struct wlr_output_layout		*output_layout;
static struct wlr_xdg_shell		*xdg_shell;
static struct wlr_seat			*seat;
static struct wlr_output		*headless_output;
static struct wlr_scene_output		*scene_output;

/*
 * Bus keyboard — created via wlr_keyboard_init() (no headless
 * input device in wlroots-0.20).  Set on the seat so clients
 * receive a keymap.  Key injection goes directly through
 * wlr_seat_keyboard_notify_key().
 */
static struct wlr_keyboard		 bus_keyboard;
static const struct wlr_keyboard_impl	 bus_keyboard_impl = {
	.name = "bus-keyboard",
};

static struct bus_conn			 bus;
static int				 bus_fd = -1;
static struct wl_event_source		*bus_source;

/* Shared memory region. */
static void				*shm_base;
static int				 shm_memfd = -1;
static uint64_t				 shm_size;
static uint64_t				 shm_alloc_off;	/* bump allocator */

static uint64_t				 next_surface_id = 1;
static struct wl_list			 surfaces;

/* Listeners declared at file scope (wl_signal_add needs stable addresses). */
static struct wl_listener		 new_toplevel_listener;
static struct wl_listener		 new_popup_listener;
static struct wl_listener		 new_output_listener;
static struct wl_listener		 output_frame_listener;
static struct wl_listener		 output_destroy_listener;

/* --- utility ------------------------------------------------------------- */

static uint32_t
now_msec(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
}

/* --- SHM management ------------------------------------------------------ */

/*
 * Allocate space in the shared region.  Bump allocator; no free.
 * Returns offset on success, UINT64_MAX if the region is full.
 */
static uint64_t
shm_alloc(uint64_t len)
{
	uint64_t	off;

	if (len == 0)
		return (UINT64_MAX);

	/* Guard against bug in bump allocator. */
	if (shm_alloc_off > shm_size)
		return (UINT64_MAX);

	/* Overflow check before addition. */
	if (len > shm_size - shm_alloc_off)
		return (UINT64_MAX);

	off = shm_alloc_off;
	shm_alloc_off += len;
	return (off);
}

static int
shm_setup(void)
{
	shm_size = SHM_REGION_SIZE;
	shm_memfd = memfd_create("scrotwmd-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (shm_memfd < 0)
		return (-1);

	if (ftruncate(shm_memfd, (off_t)shm_size) != 0) {
		close(shm_memfd);
		shm_memfd = -1;
		return (-1);
	}

	shm_base = mmap(NULL, (size_t)shm_size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, shm_memfd, 0);
	if (shm_base == MAP_FAILED) {
		close(shm_memfd);
		shm_memfd = -1;
		shm_base = NULL;
		return (-1);
	}

	shm_alloc_off = 0;
	return (0);
}

static void
shm_cleanup(void)
{
	if (shm_base != NULL && shm_base != MAP_FAILED)
		munmap(shm_base, (size_t)shm_size);
	shm_base = NULL;

	if (shm_memfd >= 0)
		close(shm_memfd);
	shm_memfd = -1;
}

/*
 * Send SHM_CREATE over bus with the memfd via SCM_RIGHTS.
 * Called once during setup, before switching to nonblocking.
 */
static int
send_shm_create(void)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = shm_size;

	return (bus_conn_send_fd(&bus, &msg, shm_memfd));
}

/* --- bus message sending ------------------------------------------------- */

static int
send_surface_create(struct swd_surface *ss)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = ss->surface_id;
	msg.u.surface_create.width = ss->width;
	msg.u.surface_create.height = ss->height;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;

	return (bus_conn_send(&bus, &msg));
}

static int
send_surface_damage(struct swd_surface *ss, int x, int y,
    int w, int h)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DAMAGE;
	msg.hdr.len = sizeof(msg.u.surface_damage);
	msg.u.surface_damage.surface_id = ss->surface_id;
	msg.u.surface_damage.x = (uint64_t)x;
	msg.u.surface_damage.y = (uint64_t)y;
	msg.u.surface_damage.w = (uint64_t)w;
	msg.u.surface_damage.h = (uint64_t)h;
	msg.u.surface_damage.buf_offset = ss->shm_offset;
	msg.u.surface_damage.buf_len = ss->shm_len;

	return (bus_conn_send(&bus, &msg));
}

static int
send_surface_resize(struct swd_surface *ss)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_RESIZE;
	msg.hdr.len = sizeof(msg.u.surface_resize);
	msg.u.surface_resize.surface_id = ss->surface_id;
	msg.u.surface_resize.width = ss->width;
	msg.u.surface_resize.height = ss->height;

	return (bus_conn_send(&bus, &msg));
}

static int
send_surface_destroy(struct swd_surface *ss)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DESTROY;
	msg.hdr.len = sizeof(msg.u.surface_destroy);
	msg.u.surface_destroy.surface_id = ss->surface_id;

	return (bus_conn_send(&bus, &msg));
}

/* --- pixel capture ------------------------------------------------------- */

/*
 * Copy pixel data from a wlr_surface buffer into the shared region.
 * Returns 0 on success, -1 if the buffer cannot be read.
 */
static int
capture_surface_pixels(struct swd_surface *ss, struct wlr_surface *surface)
{
	struct wlr_client_buffer	*cbuf;
	void				*data;
	uint32_t			 fmt;
	size_t				 stride, copy_len;
	uint8_t				*dst;
	int				 y;

	/* Bounds check: verify the SHM region can hold this surface. */
	if (ss->shm_offset + ss->shm_len > shm_size) {
		wlr_log(WLR_ERROR, "surface %llu shm region out of bounds "
		    "(off=%llu len=%llu size=%llu)",
		    (unsigned long long)ss->surface_id,
		    (unsigned long long)ss->shm_offset,
		    (unsigned long long)ss->shm_len,
		    (unsigned long long)shm_size);
		return (-1);
	}

	cbuf = surface->buffer;
	if (cbuf == NULL)
		return (-1);

	if (!wlr_buffer_begin_data_ptr_access(&cbuf->base,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride))
		return (-1);

	/*
	 * Copy pixel rows.  The source stride may include padding;
	 * pack rows tightly (width * 4) in the shared region so the
	 * compositor can read them without stride metadata.
	 */
	copy_len = (size_t)ss->width * 4;

	/* Validate source dimensions before pixel copy. */
	if (stride < copy_len || ss->height > (uint32_t)cbuf->base.height) {
		wlr_buffer_end_data_ptr_access(&cbuf->base);
		return (-1);
	}

	dst = (uint8_t *)shm_base + ss->shm_offset;
	for (y = 0; y < (int)ss->height; y++) {
		memcpy(dst + (size_t)y * copy_len,
		    (const uint8_t *)data + (size_t)y * stride,
		    copy_len);
	}

	wlr_buffer_end_data_ptr_access(&cbuf->base);
	return (0);
}

/* --- surface lookup ------------------------------------------------------ */

static struct swd_surface *
surface_find(uint64_t surface_id)
{
	struct swd_surface	*ss;

	wl_list_for_each(ss, &surfaces, link) {
		if (ss->surface_id == surface_id)
			return (ss);
	}
	return (NULL);
}

/* --- xdg toplevel lifecycle ---------------------------------------------- */

static void
toplevel_handle_commit(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;
	struct wlr_surface	*surface;
	uint32_t		 new_w, new_h;
	uint64_t		 new_len, off;

	ss = wl_container_of(listener, ss, commit);
	surface = ss->toplevel->base->surface;

	/* Initial commit: send configure with 0x0 (client picks size). */
	if (ss->toplevel->base->initial_commit) {
		if (ss->toplevel->base->initialized)
			wlr_xdg_toplevel_set_size(ss->toplevel, 0, 0);
		return;
	}

	if (!ss->mapped || surface->buffer == NULL)
		return;

	/* Detect resize. */
	new_w = (uint32_t)surface->current.buffer_width;
	new_h = (uint32_t)surface->current.buffer_height;

	if (new_w == 0 || new_h == 0)
		return;

	/* Reject absurd dimensions from malicious clients. */
	if (new_w > BUS_SURFACE_MAX_DIM || new_h > BUS_SURFACE_MAX_DIM)
		return;

	if (new_w != ss->width || new_h != ss->height) {
		/* Reallocate SHM space for new dimensions. */
		new_len = (uint64_t)new_w * (uint64_t)new_h * 4;
		off = shm_alloc(new_len);
		if (off == UINT64_MAX) {
			wlr_log(WLR_ERROR, "shm full, cannot resize "
			    "surface %llu to %ux%u",
			    (unsigned long long)ss->surface_id, new_w, new_h);
			return;
		}
		ss->shm_offset = off;
		ss->shm_len = new_len;
		ss->width = new_w;
		ss->height = new_h;

		if (send_surface_resize(ss) != 0)
			wlr_log(WLR_ERROR, "bus send resize failed for "
			    "surface %llu",
			    (unsigned long long)ss->surface_id);
	}

	/* Copy pixels and notify compositor. */
	if (capture_surface_pixels(ss, surface) == 0) {
		if (send_surface_damage(ss, 0, 0,
		    (int)ss->width, (int)ss->height) != 0)
			wlr_log(WLR_ERROR, "bus send damage failed for "
			    "surface %llu",
			    (unsigned long long)ss->surface_id);
	}
}

static void
toplevel_handle_map(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;
	struct wlr_surface	*surface;
	uint64_t		 len, off;

	ss = wl_container_of(listener, ss, map);
	surface = ss->toplevel->base->surface;

	/* Determine initial dimensions from the buffer. */
	ss->width = (uint32_t)surface->current.buffer_width;
	ss->height = (uint32_t)surface->current.buffer_height;

	if (ss->width == 0 || ss->height == 0) {
		/* Client mapped with no buffer — use requested size. */
		ss->width = ss->width ? ss->width : DEFAULT_WIDTH;
		ss->height = ss->height ? ss->height : DEFAULT_HEIGHT;
	}

	/* Reject absurd dimensions from malicious clients. */
	if (ss->width > BUS_SURFACE_MAX_DIM ||
	    ss->height > BUS_SURFACE_MAX_DIM) {
		wlr_log(WLR_ERROR, "surface %llu dimensions %ux%u exceed max",
		    (unsigned long long)ss->surface_id,
		    ss->width, ss->height);
		return;
	}

	len = (uint64_t)ss->width * (uint64_t)ss->height * 4;
	off = shm_alloc(len);
	if (off == UINT64_MAX) {
		wlr_log(WLR_ERROR, "shm full, cannot map surface %llu (%ux%u)",
		    (unsigned long long)ss->surface_id, ss->width, ss->height);
		return;
	}
	ss->shm_offset = off;
	ss->shm_len = len;
	ss->mapped = 1;

	/* Create scene tree node for frame-done callbacks. */
	ss->scene_tree = wlr_scene_xdg_surface_create(
	    surface_tree, ss->toplevel->base);
	if (ss->scene_tree != NULL)
		ss->scene_tree->node.data = ss;

	wlr_log(WLR_INFO, "surface %llu mapped %ux%u",
	    (unsigned long long)ss->surface_id, ss->width, ss->height);

	if (send_surface_create(ss) != 0) {
		wlr_log(WLR_ERROR, "bus send create failed for surface %llu",
		    (unsigned long long)ss->surface_id);
		return;
	}

	/* Send initial pixels if available. */
	if (surface->buffer != NULL &&
	    capture_surface_pixels(ss, surface) == 0) {
		if (send_surface_damage(ss, 0, 0,
		    (int)ss->width, (int)ss->height) != 0)
			wlr_log(WLR_ERROR, "bus send damage failed for "
			    "surface %llu",
			    (unsigned long long)ss->surface_id);
	}
}

static void
toplevel_handle_unmap(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	ss = wl_container_of(listener, ss, unmap);
	ss->mapped = 0;

	if (ss->scene_tree != NULL) {
		wlr_scene_node_destroy(&ss->scene_tree->node);
		ss->scene_tree = NULL;
	}

	wlr_log(WLR_INFO, "surface %llu unmapped",
	    (unsigned long long)ss->surface_id);

	if (send_surface_destroy(ss) != 0)
		wlr_log(WLR_ERROR, "bus send destroy failed for surface %llu",
		    (unsigned long long)ss->surface_id);
}

static void
toplevel_handle_destroy(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	ss = wl_container_of(listener, ss, destroy);

	if (ss->mapped) {
		if (send_surface_destroy(ss) != 0)
			wlr_log(WLR_ERROR, "bus send destroy failed for "
			    "surface %llu",
			    (unsigned long long)ss->surface_id);
	}

	wl_list_remove(&ss->map.link);
	wl_list_remove(&ss->unmap.link);
	wl_list_remove(&ss->commit.link);
	wl_list_remove(&ss->destroy.link);
	wl_list_remove(&ss->set_title.link);
	wl_list_remove(&ss->set_app_id.link);
	wl_list_remove(&ss->link);

	if (ss->scene_tree != NULL)
		wlr_scene_node_destroy(&ss->scene_tree->node);

	wlr_log(WLR_INFO, "surface %llu destroyed",
	    (unsigned long long)ss->surface_id);

	free(ss);
}

static void
toplevel_handle_set_title(struct wl_listener *listener, void *data)
{
	/* Could forward to compositor in the future. */
}

static void
toplevel_handle_set_app_id(struct wl_listener *listener, void *data)
{
	/* Could forward to compositor in the future. */
}

static void
new_toplevel_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel	*toplevel = data;
	struct swd_surface	*ss;

	ss = calloc(1, sizeof(*ss));
	if (ss == NULL) {
		wlr_log(WLR_ERROR, "calloc swd_surface failed");
		return;
	}

	ss->surface_id = next_surface_id++;
	if (next_surface_id == 0)
		next_surface_id = 1;	/* 0 is invalid per protocol */
	ss->toplevel = toplevel;
	toplevel->base->data = ss;

	ss->map.notify = toplevel_handle_map;
	wl_signal_add(&toplevel->base->surface->events.map, &ss->map);

	ss->unmap.notify = toplevel_handle_unmap;
	wl_signal_add(&toplevel->base->surface->events.unmap, &ss->unmap);

	ss->commit.notify = toplevel_handle_commit;
	wl_signal_add(&toplevel->base->surface->events.commit, &ss->commit);

	ss->destroy.notify = toplevel_handle_destroy;
	wl_signal_add(&toplevel->events.destroy, &ss->destroy);

	ss->set_title.notify = toplevel_handle_set_title;
	wl_signal_add(&toplevel->events.set_title, &ss->set_title);

	ss->set_app_id.notify = toplevel_handle_set_app_id;
	wl_signal_add(&toplevel->events.set_app_id, &ss->set_app_id);

	wl_list_insert(&surfaces, &ss->link);

	wlr_log(WLR_INFO, "new toplevel, assigned surface id %llu",
	    (unsigned long long)ss->surface_id);
}

static void
new_popup_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_popup	*popup = data;

	/*
	 * For now, let the scene graph handle popups.  They render
	 * as part of their parent surface's subtree and get frame-done
	 * callbacks through the scene graph.
	 *
	 * Future: forward popup geometry to compositor for proper
	 * positioning when the parent is tiled on the host side.
	 */
	(void)popup;
}

/* --- bus input handling --------------------------------------------------- */

static void
bus_handle_key(struct bus_msg *msg)
{
	struct wlr_keyboard_modifiers	 mods;
	uint32_t			 keycode, state;

	keycode = (uint32_t)msg->u.key.keycode;
	state = (msg->u.key.state == BUS_KEY_PRESSED) ?
	    WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;

	/*
	 * Update the xkb state machine so modifier keys (Ctrl, Shift,
	 * Alt) are tracked.  Without this, clients see raw keycodes
	 * without modifiers applied.
	 */
	xkb_state_update_key(bus_keyboard.xkb_state,
	    keycode + 8,	/* evdev → xkb offset */
	    state == WL_KEYBOARD_KEY_STATE_PRESSED ?
	    XKB_KEY_DOWN : XKB_KEY_UP);

	mods.depressed = xkb_state_serialize_mods(bus_keyboard.xkb_state,
	    XKB_STATE_MODS_DEPRESSED);
	mods.latched = xkb_state_serialize_mods(bus_keyboard.xkb_state,
	    XKB_STATE_MODS_LATCHED);
	mods.locked = xkb_state_serialize_mods(bus_keyboard.xkb_state,
	    XKB_STATE_MODS_LOCKED);
	mods.group = xkb_state_serialize_layout(bus_keyboard.xkb_state,
	    XKB_STATE_LAYOUT_EFFECTIVE);

	wlr_seat_keyboard_notify_modifiers(seat, &mods);
	wlr_seat_keyboard_notify_key(seat, now_msec(), keycode, state);
}

static void
bus_handle_pointer(struct bus_msg *msg)
{
	uint32_t	button, state;

	button = (uint32_t)msg->u.pointer.button;

	if (button == 0) {
		wlr_seat_pointer_notify_motion(seat, now_msec(),
		    (double)msg->u.pointer.x, (double)msg->u.pointer.y);
		wlr_seat_pointer_notify_frame(seat);
	} else {
		/* Button event at position. */
		state = (msg->u.pointer.state == BUS_BTN_PRESSED) ?
		    WL_POINTER_BUTTON_STATE_PRESSED :
		    WL_POINTER_BUTTON_STATE_RELEASED;
		wlr_seat_pointer_notify_motion(seat, now_msec(),
		    (double)msg->u.pointer.x, (double)msg->u.pointer.y);
		wlr_seat_pointer_notify_button(seat, now_msec(),
		    button, state);
		wlr_seat_pointer_notify_frame(seat);
	}
}

static void
bus_handle_enter(struct bus_msg *msg)
{
	struct swd_surface		*ss;
	struct wlr_surface		*surface;
	struct wlr_keyboard_modifiers	 mods;

	ss = surface_find(msg->u.enter_leave.surface_id);
	if (ss == NULL || !ss->mapped)
		return;

	surface = ss->toplevel->base->surface;

	memset(&mods, 0, sizeof(mods));
	wlr_seat_keyboard_notify_enter(seat, surface, NULL, 0, &mods);

	/* Pointer focus (center of surface). */
	wlr_seat_pointer_notify_enter(seat, surface,
	    (double)ss->width / 2.0, (double)ss->height / 2.0);
	wlr_seat_pointer_notify_frame(seat);
}

static void
bus_handle_leave(struct bus_msg *msg)
{
	wlr_seat_keyboard_notify_clear_focus(seat);
	wlr_seat_pointer_notify_clear_focus(seat);
	wlr_seat_pointer_notify_frame(seat);
}

static void
bus_handle_scroll(struct bus_msg *msg)
{
	double	delta;
	int64_t	d;

	d = (int64_t)msg->u.scroll.delta;
	delta = (double)d / 256.0;

	wlr_seat_pointer_notify_axis(seat, now_msec(),
	    (enum wl_pointer_axis)msg->u.scroll.orientation,
	    delta,
	    (int32_t)(int64_t)msg->u.scroll.delta_discrete,
	    (enum wl_pointer_axis_source)msg->u.scroll.source,
	    WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
	wlr_seat_pointer_notify_frame(seat);
}

static void
bus_handle_configure(struct bus_msg *msg)
{
	struct swd_surface	*ss;
	uint32_t		 w, h;

	ss = surface_find(msg->u.surface_configure.surface_id);
	if (ss == NULL || !ss->mapped)
		return;

	w = (uint32_t)msg->u.surface_configure.width;
	h = (uint32_t)msg->u.surface_configure.height;

	if (w == 0 || h == 0 || w > BUS_SURFACE_MAX_DIM ||
	    h > BUS_SURFACE_MAX_DIM)
		return;

	wlr_log(WLR_INFO, "surface %llu configure %ux%u",
	    (unsigned long long)ss->surface_id, w, h);

	wlr_xdg_toplevel_set_size(ss->toplevel, w, h);
}

static void
bus_handle_shutdown(void)
{
	wlr_log(WLR_INFO, "bus shutdown received");
	wl_display_terminate(wl_dpy);
}

static void
bus_handle_msg(struct bus_msg *msg)
{
	switch (msg->hdr.type) {
	case BUS_MSG_PING:
		{
			struct bus_msg	reply;

			memset(&reply, 0, sizeof(reply));
			reply.hdr.type = BUS_MSG_PONG;
			reply.hdr.len = 0;
			if (bus_conn_send(&bus, &reply) != 0)
				wlr_log(WLR_ERROR, "bus send PONG failed");
		}
		break;
	case BUS_MSG_KEY:
		bus_handle_key(msg);
		break;
	case BUS_MSG_POINTER:
		bus_handle_pointer(msg);
		break;
	case BUS_MSG_ENTER:
		bus_handle_enter(msg);
		break;
	case BUS_MSG_LEAVE:
		bus_handle_leave(msg);
		break;
	case BUS_MSG_SCROLL:
		bus_handle_scroll(msg);
		break;
	case BUS_MSG_SURFACE_CONFIGURE:
		bus_handle_configure(msg);
		break;
	case BUS_MSG_SHUTDOWN:
		bus_handle_shutdown();
		break;
	default:
		wlr_log(WLR_DEBUG, "bus: unhandled message type 0x%04x",
		    (unsigned)msg->hdr.type);
		break;
	}
}

/*
 * Called by wl_event_loop when the bus fd is readable.
 * Drives the nonblocking receive state machine.
 */
static int
bus_readable(int fd, uint32_t mask, void *data)
{
	struct bus_msg	msg;
	int		rv;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		wlr_log(WLR_ERROR, "bus fd hangup/error");
		wl_display_terminate(wl_dpy);
		return (0);
	}

	for (;;) {
		rv = bus_conn_recv_nb(&bus, &msg);
		if (rv == 0) {
			bus_handle_msg(&msg);
			continue;
		}
		if (rv == 1)
			break;	/* incomplete, wait for more data */

		/* rv == -1: error or EOF. */
		wlr_log(WLR_ERROR, "bus recv error, shutting down");
		wl_display_terminate(wl_dpy);
		break;
	}

	return (0);
}

/* --- output handling ----------------------------------------------------- */

static void
output_frame_handler(struct wl_listener *listener, void *data)
{
	struct timespec	now;

	/*
	 * Commit the scene to the headless output.  This is required
	 * for wlroots to send frame-done callbacks to surfaces — without
	 * it, clients stop drawing after the first frame.
	 */
	wlr_scene_output_commit(scene_output, NULL);

	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
}

static void
output_destroy_handler(struct wl_listener *listener, void *data)
{
	headless_output = NULL;
	scene_output = NULL;
	wlr_log(WLR_INFO, "headless output destroyed");
}

static void
new_output_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output		*output = data;
	struct wlr_output_state		 state;
	struct wlr_output_layout_output	*lo;

	wlr_output_init_render(output, wl_allocator, wl_renderer);

	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	wlr_output_state_set_custom_mode(&state,
	    DEFAULT_WIDTH, DEFAULT_HEIGHT, 60000);
	if (!wlr_output_commit_state(output, &state)) {
		wlr_log(WLR_ERROR, "wlr_output_commit_state failed");
		wlr_output_state_finish(&state);
		return;
	}
	wlr_output_state_finish(&state);

	headless_output = output;

	output_frame_listener.notify = output_frame_handler;
	wl_signal_add(&output->events.frame, &output_frame_listener);

	output_destroy_listener.notify = output_destroy_handler;
	wl_signal_add(&output->events.destroy, &output_destroy_listener);

	lo = wlr_output_layout_add_auto(output_layout, output);
	if (lo == NULL) {
		wlr_log(WLR_ERROR, "wlr_output_layout_add_auto failed");
		return;
	}

	scene_output = wlr_scene_output_create(scene, output);
	if (scene_output == NULL) {
		wlr_log(WLR_ERROR, "wlr_scene_output_create failed");
		return;
	}

	wlr_scene_output_layout_add_output(scene_layout, lo, scene_output);

	wlr_log(WLR_INFO, "headless output created %dx%d",
	    DEFAULT_WIDTH, DEFAULT_HEIGHT);
}

/* --- keyboard setup ------------------------------------------------------ */

/*
 * Initialize the bus keyboard — a backend-less wlr_keyboard created
 * via the wlr interfaces API.  Set it on the seat so clients receive
 * a keymap.  Key injection goes through wlr_seat_keyboard_notify_key().
 */
static int
setup_bus_keyboard(void)
{
	struct xkb_context	*xkb_ctx;
	struct xkb_keymap	*keymap;

	wlr_keyboard_init(&bus_keyboard, &bus_keyboard_impl, "bus-keyboard");

	xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (xkb_ctx == NULL) {
		wlr_log(WLR_ERROR, "xkb_context_new failed");
		return (-1);
	}
	keymap = xkb_keymap_new_from_names(xkb_ctx, NULL,
	    XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap == NULL) {
		wlr_log(WLR_ERROR, "xkb_keymap_new_from_names failed");
		xkb_context_unref(xkb_ctx);
		return (-1);
	}
	wlr_keyboard_set_keymap(&bus_keyboard, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(xkb_ctx);

	wlr_keyboard_set_repeat_info(&bus_keyboard, 25, 600);
	wlr_seat_set_keyboard(seat, &bus_keyboard);
	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);

	wlr_log(WLR_INFO, "bus keyboard initialized");
	return (0);
}

/* --- signal handling ----------------------------------------------------- */

static int
sig_handler(int signum, void *data)
{
	wlr_log(WLR_INFO, "signal %d received, shutting down", signum);
	wl_display_terminate(wl_dpy);
	return (0);
}

/* --- bus socket setup ---------------------------------------------------- */

/*
 * Bind a unix listen socket.  If bind fails because the path exists,
 * probe with connect: if someone answers, they own it — die.  If
 * nobody answers (ECONNREFUSED), the socket is stale — reap and retry.
 */
static int
listen_unix(const char *path)
{
	struct sockaddr_un	sun;
	mode_t			old_umask;
	int			fd, probe;

	if (strlen(path) >= sizeof(sun.sun_path))
		errx(1, "socket path too long: %s", path);

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		err(1, "socket");

	old_umask = umask(0077);
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		if (errno != EADDRINUSE)
			err(1, "bind: %s", path);

		probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (probe < 0)
			err(1, "socket");
		if (connect(probe, (struct sockaddr *)&sun,
		    sizeof(sun)) == 0) {
			close(probe);
			errx(1, "already running on %s", path);
		}
		close(probe);

		warnx("reaping stale socket %s", path);
		(void)unlink(path);

		if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
			err(1, "bind: %s", path);
	}
	(void)umask(old_umask);

	if (listen(fd, 1) != 0)
		err(1, "listen");

	return (fd);
}

/* --- main ---------------------------------------------------------------- */

static void __attribute__((__noreturn__))
usage(void)
{
	fprintf(stderr, "usage: scrotwmd [-f fd | -s socket_path]\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct wl_event_loop	*event_loop;
	const char		*sock_path = DEFAULT_SOCK_PATH;
	const char		*wl_socket;
	char			*endptr;
	long			 lval;
	int			 ch, listen_fd, client_fd;
	int			 preconn_fd = -1;

	wlr_log_init(WLR_INFO, NULL);
	wl_list_init(&surfaces);

	while ((ch = getopt(argc, argv, "f:s:")) != -1) {
		switch (ch) {
		case 'f':
			errno = 0;
			lval = strtol(optarg, &endptr, 10);
			if (*optarg == '\0' || *endptr != '\0')
				errx(1, "invalid fd: %s", optarg);
			if (errno == ERANGE || lval < 0 || lval > INT_MAX)
				errx(1, "fd out of range: %s", optarg);
			preconn_fd = (int)lval;
			break;
		case 's':
			sock_path = optarg;
			break;
		default:
			usage();
		}
	}

	/* Ignore SIGPIPE before any write(). */
	{
		struct sigaction	sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = SIG_IGN;
		(void)sigaction(SIGPIPE, &sa, NULL);
	}

	/*
	 * Get bus connection.
	 * Pre-connected mode: compositor passed a socketpair fd.
	 * Listen mode: bind a unix socket and accept one connection.
	 */
	if (preconn_fd >= 0) {
		bus_fd = preconn_fd;
		wlr_log(WLR_INFO, "using pre-connected bus fd %d", bus_fd);
	} else {
		listen_fd = listen_unix(sock_path);
		wlr_log(WLR_INFO, "waiting for bus connection on %s",
		    sock_path);

		client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (client_fd < 0)
			err(1, "accept");
		close(listen_fd);
		bus_fd = client_fd;
		wlr_log(WLR_INFO, "bus client connected");
	}

	/* Bus handshake (blocking). */
	bus_conn_init(&bus, bus_fd, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&bus) != 0)
		errx(1, "bus handshake failed");
	wlr_log(WLR_INFO, "bus handshake ok (peer v%llu.%llu)",
	    (unsigned long long)bus.peer_major,
	    (unsigned long long)bus.peer_minor);

	/* Shared memory region. */
	if (shm_setup() != 0)
		errx(1, "shm setup failed");
	if (send_shm_create() != 0)
		errx(1, "send SHM_CREATE failed");
	wlr_log(WLR_INFO, "shm region created (%llu bytes, memfd %d)",
	    (unsigned long long)shm_size, shm_memfd);

	/* Switch bus to nonblocking for event loop integration. */
	if (bus_conn_set_nonblock(&bus) != 0)
		errx(1, "bus set_nonblock failed");

	/*
	 * wlroots compositor setup.
	 */
	wl_dpy = wl_display_create();
	if (wl_dpy == NULL)
		errx(1, "wl_display_create failed");

	event_loop = wl_display_get_event_loop(wl_dpy);

	/* Signal handling via event loop. */
	if (wl_event_loop_add_signal(event_loop, SIGINT,
	    sig_handler, NULL) == NULL)
		errx(1, "wl_event_loop_add_signal SIGINT failed");
	if (wl_event_loop_add_signal(event_loop, SIGTERM,
	    sig_handler, NULL) == NULL)
		errx(1, "wl_event_loop_add_signal SIGTERM failed");

	/* Headless backend (no DRM, no session). */
	wl_backend = wlr_headless_backend_create(event_loop);
	if (wl_backend == NULL)
		errx(1, "wlr_headless_backend_create failed");

	wl_renderer = wlr_renderer_autocreate(wl_backend);
	if (wl_renderer == NULL)
		errx(1, "wlr_renderer_autocreate failed");
	wlr_renderer_init_wl_shm(wl_renderer, wl_dpy);

	wl_allocator = wlr_allocator_autocreate(wl_backend, wl_renderer);
	if (wl_allocator == NULL)
		errx(1, "wlr_allocator_autocreate failed");

	/* Wayland globals. */
	wlr_compositor_create(wl_dpy, 6, wl_renderer);
	wlr_subcompositor_create(wl_dpy);
	wlr_data_device_manager_create(wl_dpy);

	/* Scene graph — needed for frame-done callbacks. */
	scene = wlr_scene_create();
	surface_tree = wlr_scene_tree_create(&scene->tree);

	output_layout = wlr_output_layout_create(wl_dpy);
	scene_layout = wlr_scene_attach_output_layout(scene, output_layout);

	/* XDG shell. */
	xdg_shell = wlr_xdg_shell_create(wl_dpy, 6);

	new_toplevel_listener.notify = new_toplevel_handler;
	wl_signal_add(&xdg_shell->events.new_toplevel,
	    &new_toplevel_listener);

	new_popup_listener.notify = new_popup_handler;
	wl_signal_add(&xdg_shell->events.new_popup, &new_popup_listener);

	/* Seat. */
	seat = wlr_seat_create(wl_dpy, "seat0");

	/* Wire output listener. */
	new_output_listener.notify = new_output_handler;
	wl_signal_add(&wl_backend->events.new_output, &new_output_listener);

	/* Bus keyboard (no headless input devices in wlroots-0.20). */
	if (setup_bus_keyboard() != 0)
		errx(1, "setup_bus_keyboard failed");

	/* Start backend. */
	if (!wlr_backend_start(wl_backend))
		errx(1, "wlr_backend_start failed");

	/* Add bus fd to event loop. */
	bus_source = wl_event_loop_add_fd(event_loop, bus_fd,
	    WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
	    bus_readable, NULL);
	if (bus_source == NULL)
		errx(1, "wl_event_loop_add_fd failed");

	/* Create headless output (triggers new_output_handler). */
	wlr_headless_add_output(wl_backend, DEFAULT_WIDTH, DEFAULT_HEIGHT);

	wl_socket = wl_display_add_socket_auto(wl_dpy);
	if (wl_socket == NULL)
		errx(1, "wl_display_add_socket_auto failed");
	setenv("WAYLAND_DISPLAY", wl_socket, 1);
	wlr_log(WLR_INFO, "wayland socket: %s", wl_socket);

	/*
	 * Enter event loop.  Wayland client events and bus messages
	 * are both dispatched through wl_display_run().
	 */
	wlr_log(WLR_INFO, "entering event loop");
	wl_display_run(wl_dpy);

	/*
	 * Cleanup — reverse order.
	 */
	wlr_log(WLR_INFO, "shutting down");

	if (bus_source != NULL)
		wl_event_source_remove(bus_source);

	/*
	 * Remove all listeners before wl_display_destroy().
	 * wlroots asserts that listener lists are empty when
	 * globals are torn down.
	 */
	wl_list_remove(&new_toplevel_listener.link);
	wl_list_remove(&new_popup_listener.link);
	wl_list_remove(&new_output_listener.link);
	if (headless_output != NULL) {
		wl_list_remove(&output_frame_listener.link);
		wl_list_remove(&output_destroy_listener.link);
	}

	wlr_keyboard_finish(&bus_keyboard);
	wl_display_destroy_clients(wl_dpy);
	wl_display_destroy(wl_dpy);

	shm_cleanup();

	if (bus_fd >= 0)
		close(bus_fd);

	/* Remove listen socket if we were in listen mode. */
	if (preconn_fd < 0)
		(void)unlink(sock_path);

	wlr_log(WLR_INFO, "exiting");
	return (0);
}
