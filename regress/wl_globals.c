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
 * wl_globals -- print every global the compositor on WAYLAND_DISPLAY
 * offers, one interface name a line, then each wl_shm format as
 * "wl_shm.format 0x<fourcc>".
 *
 * usage: wl_globals
 */

#include <wayland-client.h>

#include <err.h>
#include <stdio.h>
#include <string.h>

static void
shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
	(void)data;
	(void)shm;
	printf("wl_shm.format 0x%08x\n", format);
}

static const struct wl_shm_listener shm_listener = {
	.format = shm_format,
};

static void
global(void *data, struct wl_registry *reg, uint32_t name,
    const char *interface, uint32_t version)
{
	struct wl_shm	*shm;

	(void)data;
	(void)version;
	printf("%s\n", interface);
	if (strcmp(interface, wl_shm_interface.name) == 0) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
		wl_shm_add_listener(shm, &shm_listener, NULL);
	}
}

static void
global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = global,
	.global_remove = global_remove,
};

int
main(void)
{
	struct wl_display	*dpy;
	struct wl_registry	*reg;

	if ((dpy = wl_display_connect(NULL)) == NULL)
		errx(1, "cannot connect to the compositor");
	if ((reg = wl_display_get_registry(dpy)) == NULL)
		errx(1, "no registry");
	wl_registry_add_listener(reg, &registry_listener, NULL);
	/* The globals, then the formats of the wl_shm bound among them. */
	if (wl_display_roundtrip(dpy) < 0 || wl_display_roundtrip(dpy) < 0)
		errx(1, "roundtrip failed");
	wl_display_disconnect(dpy);
	if (fflush(stdout) != 0 || ferror(stdout))
		errx(1, "cannot write the list");
	return (0);
}
