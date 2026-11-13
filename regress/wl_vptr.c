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
 * A pointer button a test holds down while it says so.
 *
 * wlrctl clicks: a press and a release, gone.  A test of what a held
 * button does needs it down across other input, so this connects one
 * virtual pointer, says READY, and for each "press" or "release" line
 * on stdin sends the left button so, saying SENT press|release once
 * the compositor has answered.  EOF or "quit" disconnects the pointer.
 * The pointer moves by another (wlrctl): the seat's button is one.
 *
 * Usage: wl_vptr
 */

#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

#include <wayland-client.h>

#include "tally.h"
#include "wlr-virtual-pointer-unstable-v1-client.h"

static struct wl_seat				*seat;
static struct zwlr_virtual_pointer_manager_v1	*vptr_mgr;

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
    const char *iface, uint32_t version)
{
	(void)data; (void)version;

	if (strcmp(iface, wl_seat_interface.name) == 0 && seat == NULL)
		seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
	else if (strcmp(iface,
	    zwlr_virtual_pointer_manager_v1_interface.name) == 0)
		vptr_mgr = wl_registry_bind(reg, name,
		    &zwlr_virtual_pointer_manager_v1_interface, 1);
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
main(void)
{
	struct wl_display		*display;
	struct wl_registry		*registry;
	struct zwlr_virtual_pointer_v1	*ptr;
	char				 line[64];
	uint32_t			 state;

	if ((display = wl_display_connect(NULL)) == NULL) {
		fprintf(stderr, "wl_vptr: cannot connect\n");
		return (1);
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (seat == NULL || vptr_mgr == NULL) {
		fprintf(stderr, "wl_vptr: no seat or no virtual pointers\n");
		return (1);
	}
	ptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
	    vptr_mgr, seat);
	if (wl_display_roundtrip(display) == -1) {
		fprintf(stderr, "wl_vptr: compositor gone\n");
		return (1);
	}
	printf("READY\n");
	fflush(stdout);

	while (fgets(line, sizeof(line), stdin) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (strcmp(line, "quit") == 0)
			break;
		if (strcmp(line, "press") == 0)
			state = WL_POINTER_BUTTON_STATE_PRESSED;
		else if (strcmp(line, "release") == 0)
			state = WL_POINTER_BUTTON_STATE_RELEASED;
		else {
			printf("ERR %s\n", line);
			fflush(stdout);
			continue;
		}
		zwlr_virtual_pointer_v1_button(ptr, (uint32_t)now_ms(),
		    BTN_LEFT, state);
		zwlr_virtual_pointer_v1_frame(ptr);
		if (wl_display_roundtrip(display) == -1) {
			fprintf(stderr, "wl_vptr: compositor gone after %s\n",
			    line);
			return (1);
		}
		printf("SENT %s\n", line);
		fflush(stdout);
	}

	zwlr_virtual_pointer_v1_destroy(ptr);
	wl_display_roundtrip(display);
	wl_display_disconnect(display);
	return (0);
}
