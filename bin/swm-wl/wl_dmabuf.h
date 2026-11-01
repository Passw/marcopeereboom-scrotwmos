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
 * wl_dmabuf -- a frame's dma-buf as a wlroots buffer: a session's
 * (wl_session.c) and the screen's composited frame (wl_screen.c), one
 * descriptor for every plane.  Its owner's struct holds it first, so
 * its destroy frees the whole; each owner names an impl of its own, its
 * destroy and get_dmabuf these, by which its buffers are told apart.
 */

#ifndef WL_DMABUF_H
#define WL_DMABUF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_buffer.h>

#include "lib/libbus/bus_msg.h"

struct wl_dmabuf {
	struct wlr_buffer		 base;
	struct wlr_dmabuf_attributes	 attr;
	int				 fd;
	struct wl_event_source		*watch;	/* while pending */
	struct wl_listener		 release;
};

/*
 * The owner's struct, size bytes, zeroed, its wl_dmabuf first: fd (taken:
 * the buffer's, or closed) as ba lays it out, in format; released at its
 * last unlock.  NULL.
 */
void	*wl_dmabuf_new(size_t size, int fd, const struct bus_buf_add *ba,
	    uint32_t format, const struct wlr_buffer_impl *impl,
	    wl_notify_func_t released);
void	 wl_dmabuf_destroy(struct wlr_buffer *);
bool	 wl_dmabuf_get_dmabuf(struct wlr_buffer *,
	    struct wlr_dmabuf_attributes *);

/* fbuf_ops' lock, unlock and busy: h a wl_dmabuf, held by anything. */
void	 wl_dmabuf_lock(void *h);
void	 wl_dmabuf_unlock(void *h);
int	 wl_dmabuf_busy(void *h);
/* Whether the dma-buf's writer is done: it polls readable now. */
int	 wl_dmabuf_done(const struct wl_dmabuf *);

/* Its writer's end awaited: readable(data) when its fd is.  0, or -1. */
int	 wl_dmabuf_watch(struct wl_dmabuf *, struct wl_event_loop *,
	    wl_event_loop_fd_func_t readable, void *data);
void	 wl_dmabuf_unwatch(struct wl_dmabuf *);

#endif
