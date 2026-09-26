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
 * A keyboard a test holds and types on when it says so.
 *
 * wtype connects a keyboard, types, and goes; a test that needs the same
 * keyboard there before an event and typing after it has only a timer
 * to put between them.  This connects one virtual keyboard, says READY,
 * and types a key for each "key NAME" line on stdin (an xkb keysym name,
 * a press and a release), saying SENT NAME once the compositor has
 * answered.  EOF or "quit" disconnects the keyboard.
 *
 * Usage: wl_vkbd
 */

#define _GNU_SOURCE	/* memfd_create */

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client.h"

static struct wl_seat				*seat;
static struct zwp_virtual_keyboard_manager_v1	*vkbd_mgr;

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
    const char *iface, uint32_t version)
{
	(void)data; (void)version;

	if (strcmp(iface, wl_seat_interface.name) == 0 && seat == NULL)
		seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
	else if (strcmp(iface,
	    zwp_virtual_keyboard_manager_v1_interface.name) == 0)
		vkbd_mgr = wl_registry_bind(reg, name,
		    &zwp_virtual_keyboard_manager_v1_interface, 1);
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

/* The evdev keycode (xkb less 8) that types sym at level 0, or -1. */
static int
keycode_of(struct xkb_keymap *map, xkb_keysym_t sym)
{
	const xkb_keysym_t	*syms;
	xkb_keycode_t		 kc;
	int			 n, i;

	for (kc = xkb_keymap_min_keycode(map);
	    kc <= xkb_keymap_max_keycode(map); kc++) {
		n = xkb_keymap_key_get_syms_by_level(map, kc, 0, 0, &syms);
		for (i = 0; i < n; i++)
			if (syms[i] == sym)
				return ((int)kc - 8);
	}
	return (-1);
}

static uint32_t
now_ms(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
}

int
main(void)
{
	struct wl_display		*display;
	struct wl_registry		*registry;
	struct zwp_virtual_keyboard_v1	*kbd;
	struct xkb_context		*ctx;
	struct xkb_keymap		*map;
	struct xkb_rule_names		 names = { .layout = "us" };
	char				*km, line[128], *name;
	size_t				 len;
	xkb_keysym_t			 sym;
	int				 fd, kc;

	if ((display = wl_display_connect(NULL)) == NULL) {
		fprintf(stderr, "wl_vkbd: cannot connect\n");
		return (1);
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (seat == NULL || vkbd_mgr == NULL) {
		fprintf(stderr, "wl_vkbd: no seat or no virtual keyboards\n");
		return (1);
	}

	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	map = ctx != NULL ? xkb_keymap_new_from_names(ctx, &names,
	    XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
	km = map != NULL ? xkb_keymap_get_as_string(map,
	    XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
	if (km == NULL) {
		fprintf(stderr, "wl_vkbd: no keymap\n");
		return (1);
	}
	len = strlen(km) + 1;
	if ((fd = memfd_create("wl_vkbd-keymap", MFD_CLOEXEC)) < 0) {
		warn("wl_vkbd: memfd_create");
		return (1);
	}
	if (write(fd, km, len) != (ssize_t)len) {
		warn("wl_vkbd: write keymap");
		return (1);
	}

	kbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(
	    vkbd_mgr, seat);
	zwp_virtual_keyboard_v1_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
	    fd, (uint32_t)len);
	close(fd);
	if (wl_display_roundtrip(display) == -1) {
		warnx("wl_vkbd: compositor gone after the keymap");
		return (1);
	}
	printf("READY\n");
	fflush(stdout);

	while (fgets(line, sizeof(line), stdin) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (strcmp(line, "quit") == 0)
			break;
		if (strncmp(line, "key ", 4) != 0) {
			printf("ERR %s\n", line);
			fflush(stdout);
			continue;
		}
		name = line + 4;
		sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
		if (sym == XKB_KEY_NoSymbol || (kc = keycode_of(map, sym)) < 0) {
			printf("ERR %s\n", name);
			fflush(stdout);
			continue;
		}
		zwp_virtual_keyboard_v1_key(kbd, now_ms(), (uint32_t)kc,
		    WL_KEYBOARD_KEY_STATE_PRESSED);
		zwp_virtual_keyboard_v1_key(kbd, now_ms(), (uint32_t)kc,
		    WL_KEYBOARD_KEY_STATE_RELEASED);
		if (wl_display_roundtrip(display) == -1) {
			warnx("wl_vkbd: compositor gone after key %s", name);
			return (1);
		}
		printf("SENT %s\n", name);
		fflush(stdout);
	}

	zwp_virtual_keyboard_v1_destroy(kbd);
	wl_display_roundtrip(display);
	free(km);
	xkb_keymap_unref(map);
	xkb_context_unref(ctx);
	wl_display_disconnect(display);
	return (0);
}
