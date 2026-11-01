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

/* A frame's dma-buf as a wlroots buffer (wl_dmabuf.h). */

#include "wl_dmabuf.h"

#include <stdlib.h>
#include <poll.h>
#include <unistd.h>

void *
wl_dmabuf_new(size_t size, int fd, const struct bus_buf_add *ba,
    uint32_t format, const struct wlr_buffer_impl *impl,
    wl_notify_func_t released)
{
	struct wl_dmabuf	*d;
	uint64_t		 i;

	if (size < sizeof(*d) || (d = calloc(1, size)) == NULL) {
		(void)close(fd);
		return (NULL);
	}
	d->fd = fd;
	d->attr.width = (int)ba->width;
	d->attr.height = (int)ba->height;
	d->attr.format = format;
	d->attr.modifier = ba->modifier;
	d->attr.n_planes = (int)ba->planes;
	for (i = 0; i < ba->planes; i++) {
		d->attr.offset[i] = (uint32_t)ba->offset[i];
		d->attr.stride[i] = (uint32_t)ba->stride[i];
		d->attr.fd[i] = fd;
	}
	wlr_buffer_init(&d->base, impl, (int)ba->width, (int)ba->height);
	d->release.notify = released;
	wl_signal_add(&d->base.events.release, &d->release);
	return (d);
}

void
wl_dmabuf_destroy(struct wlr_buffer *wb)
{
	struct wl_dmabuf	*d = wl_container_of(wb, d, base);

	wl_dmabuf_unwatch(d);
	wl_list_remove(&d->release.link);
	wlr_buffer_finish(wb);
	(void)close(d->fd);
	free(d);
}

bool
wl_dmabuf_get_dmabuf(struct wlr_buffer *wb, struct wlr_dmabuf_attributes *a)
{
	struct wl_dmabuf	*d = wl_container_of(wb, d, base);

	*a = d->attr;
	return (true);
}

void
wl_dmabuf_lock(void *h)
{
	struct wl_dmabuf	*d = h;

	wlr_buffer_lock(&d->base);
}

void
wl_dmabuf_unlock(void *h)
{
	struct wl_dmabuf	*d = h;

	wlr_buffer_unlock(&d->base);
}

int
wl_dmabuf_busy(void *h)
{
	struct wl_dmabuf	*d = h;

	return (d->base.n_locks > 0);
}

int
wl_dmabuf_done(const struct wl_dmabuf *d)
{
	struct pollfd	pfd;

	pfd.fd = d->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	return (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
}

int
wl_dmabuf_watch(struct wl_dmabuf *d, struct wl_event_loop *loop,
    wl_event_loop_fd_func_t readable, void *data)
{
	d->watch = wl_event_loop_add_fd(loop, d->fd, WL_EVENT_READABLE,
	    readable, data);
	return (d->watch != NULL ? 0 : -1);
}

void
wl_dmabuf_unwatch(struct wl_dmabuf *d)
{
	if (d->watch != NULL) {
		wl_event_source_remove(d->watch);
		d->watch = NULL;
	}
}
