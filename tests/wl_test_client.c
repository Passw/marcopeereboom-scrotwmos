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
 * and reports configuration events (position, size, state) to stdout
 * in a machine-parseable format.
 *
 * Usage: wl_test_client [-t title] [-w width] [-h height] [-d duration_ms]
 *
 * Output format (one event per line):
 *   CONFIGURED <width> <height>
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

#include "xdg-shell-protocol.h"

/* --- Globals ------------------------------------------------------------- */

static struct wl_display	*display;
static struct wl_registry	*registry;
static struct wl_compositor	*compositor;
static struct wl_shm		*shm;
static struct xdg_wm_base	*xdg_wm_base;

static struct wl_surface	*surface;
static struct xdg_surface	*xdg_surface;
static struct xdg_toplevel	*xdg_toplevel;

static int			 conf_width;
static int			 conf_height;
static bool			 configured;
static bool			 closed;
static int			 duration_ms = 2000;
static const char		*win_title = "wl_test";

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

	/* Fill with a solid color (dark blue). */
	{
		int	i;
		for (i = 0; i < width * height; i++)
			data[i] = 0xff003366;
	}

	pool = wl_shm_create_pool(shm, fd, size);
	buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
	    stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);

	munmap(data, (size_t)size);
	close(fd);

	return (buffer);
}

/* --- XDG listeners ------------------------------------------------------- */

static void
xdg_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
    int32_t width, int32_t height, struct wl_array *states)
{
	(void)data;
	(void)toplevel;
	(void)states;

	if (width > 0 && height > 0) {
		conf_width = width;
		conf_height = height;
		printf("CONFIGURED %d %d\n", width, height);
		fflush(stdout);
	}
}

static void
xdg_toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	(void)data;
	(void)toplevel;

	closed = true;
	printf("CLOSED\n");
	fflush(stdout);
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

	w = conf_width > 0 ? conf_width : 200;
	h = conf_height > 0 ? conf_height : 200;

	buffer = create_buffer(w, h);
	if (buffer != NULL) {
		wl_surface_attach(surface, buffer, 0, 0);
		wl_surface_damage_buffer(surface, 0, 0, w, h);
		wl_surface_commit(surface);

		if (!configured) {
			configured = true;
			printf("MAPPED\n");
			fflush(stdout);
		}
	}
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

static long
now_ms(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int
main(int argc, char **argv)
{
	struct pollfd	pfd;
	long		deadline;
	int		ch, ret, remaining;

	while ((ch = getopt(argc, argv, "t:d:")) != -1) {
		switch (ch) {
		case 't':
			win_title = optarg;
			break;
		case 'd':
			duration_ms = atoi(optarg);
			break;
		default:
			fprintf(stderr,
			    "usage: wl_test_client [-t title] [-d ms]\n");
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

	if (compositor == NULL || shm == NULL || xdg_wm_base == NULL) {
		fprintf(stderr, "missing required globals\n");
		wl_display_disconnect(display);
		return (1);
	}

	/* Create surface. */
	surface = wl_compositor_create_surface(compositor);
	xdg_surface = xdg_wm_base_get_xdg_surface(xdg_wm_base, surface);
	xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);

	xdg_toplevel = xdg_surface_get_toplevel(xdg_surface);
	xdg_toplevel_add_listener(xdg_toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(xdg_toplevel, win_title);
	xdg_toplevel_set_app_id(xdg_toplevel, "wl_test_client");

	wl_surface_commit(surface);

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
		remaining = (int)(deadline - now_ms());
		if (remaining <= 0)
			break;

		/* Flush pending requests. */
		while (wl_display_flush(display) == -1) {
			if (errno != EAGAIN)
				goto out;
			/* Wait for writable. */
			pfd.events = POLLOUT;
			poll(&pfd, 1, remaining);
			pfd.events = POLLIN;
			remaining = (int)(deadline - now_ms());
			if (remaining <= 0)
				goto out;
		}

		/* Dispatch any already-queued events. */
		ret = wl_display_dispatch_pending(display);
		if (ret < 0)
			break;

		/* Prepare read and poll. */
		while (wl_display_prepare_read(display) != 0)
			wl_display_dispatch_pending(display);

		remaining = (int)(deadline - now_ms());
		if (remaining <= 0) {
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
	xdg_toplevel_destroy(xdg_toplevel);
	xdg_surface_destroy(xdg_surface);
	wl_surface_destroy(surface);
	wl_display_disconnect(display);

	return (0);
}
