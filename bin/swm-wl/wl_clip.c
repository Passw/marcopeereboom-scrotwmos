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

/* A seat's clipboard: see wl_clip.h. */

#include "wl_clip.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>

static struct wl_display	*clip_dpy;
static struct wlr_seat		*clip_seat;
static bool			(*clip_refuse)(void);
static const int		*clip_sync;
static bool			 syncing_selection;

static struct wl_listener	request_set_selection_listener;
static struct wl_listener	request_set_primary_selection_listener;
static struct wl_listener	set_selection_listener;
static struct wl_listener	set_primary_selection_listener;

/*
 * Selection requests.  wlroots requires the compositor to approve
 * selection changes by calling the corresponding set function.
 * Without these, clipboard and primary selection are never stored on
 * the seat, and paste (Ctrl+V, middle-click, Mod-V) silently does
 * nothing.
 *
 * refuse() is swm-wl's lock: a pre-lock client could overwrite the
 * selection with attacker-controlled content that the user pastes
 * after unlocking.  The data-control protocol bypasses serial
 * validation, so the guard is required.
 */
static void
request_set_selection(struct wl_listener *listener, void *data)
{
	struct wlr_seat_request_set_selection_event *event = data;

	(void)listener;
	if (clip_refuse != NULL && clip_refuse())
		return;
	wlr_seat_set_selection(clip_seat, event->source, event->serial);
}

static void
request_set_primary_selection(struct wl_listener *listener, void *data)
{
	struct wlr_seat_request_set_primary_selection_event *event = data;

	(void)listener;
	if (clip_refuse != NULL && clip_refuse())
		return;
	wlr_seat_set_primary_selection(clip_seat, event->source,
	    event->serial);
}

/*
 * The sync (*clip_sync nonzero).
 *
 * Wayland separates PRIMARY (select-to-copy, middle-click paste) from
 * CLIPBOARD (Ctrl-C/Ctrl-V) into entirely different protocol objects
 * with no built-in synchronization.  X11 had autocutsel; Wayland has
 * nothing.  Bridge sources proxy between the two so that selecting text
 * in any window makes it available to both paste mechanisms.
 *
 * When the PRIMARY selection changes, we create a wlr_data_source that
 * forwards send() calls to the PRIMARY source, and set it as CLIPBOARD.
 * When the CLIPBOARD changes, we do the reverse.  A recursion guard
 * prevents the obvious infinite loop.
 */

/* Bridge: PRIMARY source wrapped as a CLIPBOARD data source. */
struct clip_bridge {
	struct wlr_data_source			base;
	struct wlr_primary_selection_source	*origin;
	struct wl_listener			origin_destroy;
};

static void
clip_bridge_send(struct wlr_data_source *source, const char *mime_type,
    int32_t fd)
{
	struct clip_bridge	*b;

	b = wl_container_of(source, b, base);
	if (b->origin != NULL)
		wlr_primary_selection_source_send(b->origin, mime_type, fd);
	else
		close(fd);
}

static void
clip_bridge_destroy(struct wlr_data_source *source)
{
	struct clip_bridge	*b;

	b = wl_container_of(source, b, base);
	wl_list_remove(&b->origin_destroy.link);
	free(b);
}

static const struct wlr_data_source_impl clip_bridge_impl = {
	.send = clip_bridge_send,
	.destroy = clip_bridge_destroy,
};

static void
clip_bridge_origin_destroyed(struct wl_listener *listener, void *data)
{
	struct clip_bridge	*b;

	(void)data;
	b = wl_container_of(listener, b, origin_destroy);
	b->origin = NULL;
	/* Unlink from the now-dead source's signal list; re-init so
	 * clip_bridge_destroy's wl_list_remove is a safe no-op. */
	wl_list_remove(&b->origin_destroy.link);
	wl_list_init(&b->origin_destroy.link);
}

/* Bridge: CLIPBOARD source wrapped as a PRIMARY selection source. */
struct pri_bridge {
	struct wlr_primary_selection_source	base;
	struct wlr_data_source			*origin;
	struct wl_listener			origin_destroy;
};

static void
pri_bridge_send(struct wlr_primary_selection_source *source,
    const char *mime_type, int fd)
{
	struct pri_bridge	*b;

	b = wl_container_of(source, b, base);
	if (b->origin != NULL)
		wlr_data_source_send(b->origin, mime_type, fd);
	else
		close(fd);
}

static void
pri_bridge_destroy(struct wlr_primary_selection_source *source)
{
	struct pri_bridge	*b;

	b = wl_container_of(source, b, base);
	wl_list_remove(&b->origin_destroy.link);
	free(b);
}

static const struct wlr_primary_selection_source_impl pri_bridge_impl = {
	.send = pri_bridge_send,
	.destroy = pri_bridge_destroy,
};

static void
pri_bridge_origin_destroyed(struct wl_listener *listener, void *data)
{
	struct pri_bridge	*b;

	(void)data;
	b = wl_container_of(listener, b, origin_destroy);
	b->origin = NULL;
	/* Unlink from the now-dead source's signal list; re-init so
	 * pri_bridge_destroy's wl_list_remove is a safe no-op. */
	wl_list_remove(&b->origin_destroy.link);
	wl_list_init(&b->origin_destroy.link);
}

/*
 * Copy mime types from a wl_array of char* pointers.  The source array
 * contains pointers to strings; each must be strdup'd into the target.
 */
static int
copy_mime_types(struct wl_array *dst, const struct wl_array *src)
{
	char	**sp, **dp;

	wl_array_for_each(sp, src) {
		dp = wl_array_add(dst, sizeof(char *));
		if (dp == NULL)
			return (-1);
		*dp = strdup(*sp);
		if (*dp == NULL)
			return (-1);
	}
	return (0);
}

/* PRIMARY changed → sync to CLIPBOARD. */
static void
primary_changed(struct wl_listener *listener, void *data)
{
	struct clip_bridge			*b;
	struct wlr_primary_selection_source	*ps;

	(void)listener;
	(void)data;

	if (clip_sync == NULL || *clip_sync == 0 || syncing_selection)
		return;

	ps = clip_seat->primary_selection_source;
	if (ps == NULL) {
		/* PRIMARY cleared — clear CLIPBOARD too. */
		syncing_selection = true;
		wlr_seat_set_selection(clip_seat, NULL,
		    wl_display_next_serial(clip_dpy));
		syncing_selection = false;
		return;
	}

	b = calloc(1, sizeof(*b));
	if (b == NULL)
		return;

	wlr_data_source_init(&b->base, &clip_bridge_impl);
	if (copy_mime_types(&b->base.mime_types, &ps->mime_types) == -1) {
		wlr_data_source_destroy(&b->base);
		return;
	}

	b->origin = ps;
	b->origin_destroy.notify = clip_bridge_origin_destroyed;
	wl_signal_add(&ps->events.destroy, &b->origin_destroy);

	syncing_selection = true;
	wlr_seat_set_selection(clip_seat, &b->base,
	    wl_display_next_serial(clip_dpy));
	syncing_selection = false;
}

/* CLIPBOARD changed → sync to PRIMARY. */
static void
selection_changed(struct wl_listener *listener, void *data)
{
	struct pri_bridge	*b;
	struct wlr_data_source	*ds;

	(void)listener;
	(void)data;

	if (clip_sync == NULL || *clip_sync == 0 || syncing_selection)
		return;

	ds = clip_seat->selection_source;
	if (ds == NULL) {
		/* CLIPBOARD cleared — clear PRIMARY too. */
		syncing_selection = true;
		wlr_seat_set_primary_selection(clip_seat, NULL,
		    wl_display_next_serial(clip_dpy));
		syncing_selection = false;
		return;
	}

	b = calloc(1, sizeof(*b));
	if (b == NULL)
		return;

	wlr_primary_selection_source_init(&b->base, &pri_bridge_impl);
	if (copy_mime_types(&b->base.mime_types, &ds->mime_types) == -1) {
		wlr_primary_selection_source_destroy(&b->base);
		return;
	}

	b->origin = ds;
	b->origin_destroy.notify = pri_bridge_origin_destroyed;
	wl_signal_add(&ds->events.destroy, &b->origin_destroy);

	syncing_selection = true;
	wlr_seat_set_primary_selection(clip_seat, &b->base,
	    wl_display_next_serial(clip_dpy));
	syncing_selection = false;
}

void
wl_clip_init(struct wl_display *dpy, struct wlr_seat *seat,
    bool (*refuse)(void), const int *sync)
{
	clip_dpy = dpy;
	clip_seat = seat;
	clip_refuse = refuse;
	clip_sync = sync;

	request_set_selection_listener.notify = request_set_selection;
	wl_signal_add(&seat->events.request_set_selection,
	    &request_set_selection_listener);
	request_set_primary_selection_listener.notify =
	    request_set_primary_selection;
	wl_signal_add(&seat->events.request_set_primary_selection,
	    &request_set_primary_selection_listener);

	/* The PRIMARY and CLIPBOARD bridge. */
	set_selection_listener.notify = selection_changed;
	wl_signal_add(&seat->events.set_selection, &set_selection_listener);
	set_primary_selection_listener.notify = primary_changed;
	wl_signal_add(&seat->events.set_primary_selection,
	    &set_primary_selection_listener);
}

void
wl_clip_fini(void)
{
	if (clip_seat == NULL)
		return;
	wl_list_remove(&request_set_selection_listener.link);
	wl_list_remove(&request_set_primary_selection_listener.link);
	wl_list_remove(&set_selection_listener.link);
	wl_list_remove(&set_primary_selection_listener.link);
	clip_seat = NULL;
}
