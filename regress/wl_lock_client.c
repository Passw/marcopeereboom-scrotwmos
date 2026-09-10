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
 * A screen locker, for the one question no other client can answer:
 * does the lock surface still hold the keyboard?
 *
 * It locks, draws, and then says on stdout every time the seat gives
 * it the keyboard and every time the seat takes it away.  KBD_LEAVE
 * after LOCKED means the compositor handed the seat somewhere else or
 * to nobody, and a lock screen that cannot be typed into is a locked
 * out user.  Nothing else in the suite locks, so nothing else can see
 * that happen.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <wayland-client.h>

#include "ext-session-lock-v1-client.h"

static struct wl_compositor		*compositor;
static struct wl_shm			*shm;
static struct wl_seat			*wl_seat;
static struct ext_session_lock_manager_v1 *lock_mgr;
static struct ext_session_lock_v1	*lock_obj;
static struct wl_output			*output;
static int				 finished;

static int
create_shm_file(size_t size)
{
	char	name[] = "/tmp/wl-lock-XXXXXX";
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
	uint32_t		*data;
	int			 stride, size, fd, i;

	stride = width * 4;
	size = stride * height;
	fd = create_shm_file((size_t)size);
	if (fd < 0)
		return (NULL);
	data = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return (NULL);
	}
	for (i = 0; i < width * height; i++)
		data[i] = 0xff202040;
	pool = wl_shm_create_pool(shm, fd, size);
	buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
	    WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	munmap(data, (size_t)size);
	close(fd);
	return (buffer);
}

static void
kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t s)
{
	(void)d; (void)k; (void)f; (void)s;
	close(fd);
}

static void
kb_enter(void *d, struct wl_keyboard *k, uint32_t serial,
    struct wl_surface *surf, struct wl_array *keys)
{
	(void)d; (void)k; (void)serial; (void)surf; (void)keys;
	printf("KBD_ENTER\n");
	fflush(stdout);
}

static void
kb_leave(void *d, struct wl_keyboard *k, uint32_t serial,
    struct wl_surface *surf)
{
	(void)d; (void)k; (void)serial; (void)surf;
	printf("KBD_LEAVE\n");
	fflush(stdout);
}

static void
kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t,
    uint32_t key, uint32_t state)
{
	(void)d; (void)k; (void)serial; (void)t; (void)state;
	printf("KEY %u\n", key);
	fflush(stdout);
}

static void
kb_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
    uint32_t lat, uint32_t lock, uint32_t grp)
{
	(void)d; (void)k; (void)serial; (void)dep; (void)lat; (void)lock;
	(void)grp;
}

static void
kb_rep(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
	(void)d; (void)k; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kb_listener = {
	.keymap = kb_keymap,
	.enter = kb_enter,
	.leave = kb_leave,
	.key = kb_key,
	.modifiers = kb_mods,
	.repeat_info = kb_rep,
};

static void
lock_surface_configure(void *data, struct ext_session_lock_surface_v1 *ls,
    uint32_t serial, uint32_t width, uint32_t height)
{
	struct wl_surface	*surf = data;
	struct wl_buffer	*buf;

	ext_session_lock_surface_v1_ack_configure(ls, serial);
	buf = create_buffer((int)width, (int)height);
	if (buf == NULL)
		return;
	wl_surface_attach(surf, buf, 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, (int)width, (int)height);
	wl_surface_commit(surf);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {
	.configure = lock_surface_configure,
};

static void
lock_locked(void *data, struct ext_session_lock_v1 *l)
{
	(void)data; (void)l;
	printf("LOCKED\n");
	fflush(stdout);
}

static void
lock_finished(void *data, struct ext_session_lock_v1 *l)
{
	(void)data; (void)l;
	printf("FINISHED\n");
	fflush(stdout);
	finished = 1;
}

static const struct ext_session_lock_v1_listener lock_listener = {
	.locked = lock_locked,
	.finished = lock_finished,
};

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
    const char *iface, uint32_t version)
{
	(void)data; (void)version;

	if (strcmp(iface, wl_compositor_interface.name) == 0)
		compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 4);
	else if (strcmp(iface, wl_shm_interface.name) == 0)
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (strcmp(iface, wl_seat_interface.name) == 0)
		wl_seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
	else if (strcmp(iface, wl_output_interface.name) == 0) {
		if (output == NULL)
			output = wl_registry_bind(reg, name,
			    &wl_output_interface, 2);
	} else if (strcmp(iface,
	    ext_session_lock_manager_v1_interface.name) == 0)
		lock_mgr = wl_registry_bind(reg, name,
		    &ext_session_lock_manager_v1_interface, 1);
}

static void
registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_remove,
};

int
main(int argc, char *argv[])
{
	struct wl_display			*display;
	struct wl_registry			*registry;
	struct wl_surface			*surface;
	struct ext_session_lock_surface_v1	*lock_surface;
	struct wl_keyboard			*kb;
	int					 duration_ms = 8000, ch;

	while ((ch = getopt(argc, argv, "d:")) != -1) {
		switch (ch) {
		case 'd':
			duration_ms = atoi(optarg);
			break;
		default:
			fprintf(stderr, "usage: wl_lock_client [-d ms]\n");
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

	if (compositor == NULL || shm == NULL || lock_mgr == NULL ||
	    output == NULL) {
		fprintf(stderr, "missing globals\n");
		return (1);
	}

	if (wl_seat != NULL) {
		kb = wl_seat_get_keyboard(wl_seat);
		if (kb != NULL)
			wl_keyboard_add_listener(kb, &kb_listener, NULL);
	}

	lock_obj = ext_session_lock_manager_v1_lock(lock_mgr);
	ext_session_lock_v1_add_listener(lock_obj, &lock_listener, NULL);

	surface = wl_compositor_create_surface(compositor);
	lock_surface = ext_session_lock_v1_get_lock_surface(lock_obj,
	    surface, output);
	ext_session_lock_surface_v1_add_listener(lock_surface,
	    &lock_surface_listener, surface);
	wl_display_roundtrip(display);

	while (!finished && duration_ms > 0) {
		if (wl_display_dispatch_pending(display) < 0)
			break;
		if (wl_display_flush(display) < 0 && errno != EAGAIN)
			break;
		usleep(50000);
		duration_ms -= 50;
		if (wl_display_prepare_read(display) == 0) {
			wl_display_read_events(display);
			wl_display_dispatch_pending(display);
		} else
			wl_display_dispatch_pending(display);
	}

	wl_display_disconnect(display);
	return (0);
}
