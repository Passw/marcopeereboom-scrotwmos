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
 *
 * The pointer the same way: PTR_ENTER, PTR_LEAVE, BUTTON N press|release
 * and AXIS, so a test can tell a click the lock screen got from one that
 * went to a window behind it.  With -u it unlocks when its time is up
 * and says UNLOCKED once the compositor has answered; without, it
 * leaves as a crashed locker does and the session stays locked.  With
 * -w it draws its surface only when a line comes on stdin, and says
 * DRAWN: a slow locker, whose surface maps well after the lock is up,
 * at the moment the test chooses.
 */

#include <errno.h>
#include <poll.h>
#include <stdarg.h>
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
static struct wl_pointer		*ptr;	/* while the seat has one */
static int				 finished;
static int				 draw_on_cue;	/* -w */
static struct wl_surface		*pending_surf;	/* drawn on cue */
static uint32_t				 pending_w, pending_h;

static void	say(const char *, ...) __attribute__((format(printf, 1, 2)));

/* One line on stdout, flushed: the test reads it as it comes. */
static void
say(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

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
	say("KBD_ENTER");
}

static void
kb_leave(void *d, struct wl_keyboard *k, uint32_t serial,
    struct wl_surface *surf)
{
	(void)d; (void)k; (void)serial; (void)surf;
	say("KBD_LEAVE");
}

static void
kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t,
    uint32_t key, uint32_t state)
{
	(void)d; (void)k; (void)serial; (void)t; (void)state;
	say("KEY %u", key);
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

/* Has a line come on stdin?  Reads what is there; never waits. */
static int
cue(void)
{
	struct pollfd	pfd = { .fd = STDIN_FILENO, .events = POLLIN };
	char		buf[64];
	ssize_t		n;

	if (poll(&pfd, 1, 0) != 1)
		return (0);
	n = read(STDIN_FILENO, buf, sizeof(buf));
	return (n > 0 && memchr(buf, '\n', (size_t)n) != NULL);
}

/* Attach a buffer of the configured size: the surface maps. */
static void
draw(struct wl_surface *surf, uint32_t width, uint32_t height)
{
	struct wl_buffer	*buf;

	buf = create_buffer((int)width, (int)height);
	if (buf == NULL) {
		say("ERR draw %ux%u", width, height);
		return;
	}
	wl_surface_attach(surf, buf, 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, (int)width, (int)height);
	wl_surface_commit(surf);
	say("DRAWN");
}

static void
lock_surface_configure(void *data, struct ext_session_lock_surface_v1 *ls,
    uint32_t serial, uint32_t width, uint32_t height)
{
	struct wl_surface	*surf = data;

	ext_session_lock_surface_v1_ack_configure(ls, serial);
	if (draw_on_cue) {
		pending_surf = surf;
		pending_w = width;
		pending_h = height;
		return;
	}
	draw(surf, width, height);
}

static void
ptr_enter(void *d, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *surf, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)p; (void)serial; (void)surf; (void)x; (void)y;
	say("PTR_ENTER");
}

static void
ptr_leave(void *d, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *surf)
{
	(void)d; (void)p; (void)serial; (void)surf;
	say("PTR_LEAVE");
}

static void
ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x,
    wl_fixed_t y)
{
	(void)d; (void)p; (void)t; (void)x; (void)y;
}

static void
ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t,
    uint32_t button, uint32_t state)
{
	(void)d; (void)p; (void)serial; (void)t;
	say("BUTTON %u %s", button,
	    state == WL_POINTER_BUTTON_STATE_PRESSED ? "press" : "release");
}

static void
ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis,
    wl_fixed_t value)
{
	(void)d; (void)p; (void)t;
	say("AXIS %u %d", axis, wl_fixed_to_int(value));
}

/* The seat is bound at version 5: every event it can send needs one. */
static void
ptr_frame(void *d, struct wl_pointer *p)
{
	(void)d; (void)p;
}

static void
ptr_axis_source(void *d, struct wl_pointer *p, uint32_t source)
{
	(void)d; (void)p; (void)source;
}

static void
ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis)
{
	(void)d; (void)p; (void)t; (void)axis;
}

static void
ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t axis,
    int32_t discrete)
{
	(void)d; (void)p; (void)axis; (void)discrete;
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
};

/*
 * The pointer is taken when the seat says it has one, not at start:
 * a pointer asked for while the seat has none is inert, and a test's
 * virtual pointer comes and goes with each command it runs.
 */
static void
seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && ptr == NULL) {
		ptr = wl_seat_get_pointer(s);
		wl_pointer_add_listener(ptr, &ptr_listener, NULL);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && ptr != NULL) {
		wl_pointer_release(ptr);
		ptr = NULL;
	}
}

static void
seat_name(void *d, struct wl_seat *s, const char *name)
{
	(void)d; (void)s; (void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_caps,
	.name = seat_name,
};

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {
	.configure = lock_surface_configure,
};

static void
lock_locked(void *data, struct ext_session_lock_v1 *l)
{
	(void)data; (void)l;
	say("LOCKED");
}

static void
lock_finished(void *data, struct ext_session_lock_v1 *l)
{
	(void)data; (void)l;
	say("FINISHED");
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
	int					 unlock = 0;

	while ((ch = getopt(argc, argv, "d:uw")) != -1) {
		switch (ch) {
		case 'd':
			duration_ms = atoi(optarg);
			break;
		case 'w':
			draw_on_cue = 1;
			break;
		case 'u':
			unlock = 1;
			break;
		default:
			fprintf(stderr,
			    "usage: wl_lock_client [-uw] [-d ms]\n");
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
		wl_seat_add_listener(wl_seat, &seat_listener, NULL);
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
		if (pending_surf != NULL && cue()) {
			draw(pending_surf, pending_w, pending_h);
			pending_surf = NULL;
		}
		if (wl_display_prepare_read(display) == 0) {
			wl_display_read_events(display);
			wl_display_dispatch_pending(display);
		} else
			wl_display_dispatch_pending(display);
	}

	if (unlock && !finished) {
		ext_session_lock_v1_unlock_and_destroy(lock_obj);
		/* Only an answer says it took: a dead compositor says none. */
		if (wl_display_roundtrip(display) != -1)
			say("UNLOCKED");
	}
	wl_display_disconnect(display);
	return (0);
}
