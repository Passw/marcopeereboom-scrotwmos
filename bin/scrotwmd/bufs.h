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
 * The buffers dom0 has of a swapchain: each goes once (BUF_ADD, under a
 * serial never used again), then by serial each frame (BUF_FRAME), and
 * is held -- locked -- from that frame to dom0's BUF_RELEASE of its
 * serial, so the swapchain never renders into one dom0 may still show.
 * scrotwmd's dma-buf mode (main.c) and the screen's outputs (screen.c)
 * keep one each; the messages between are built here too.
 */

#ifndef _SWD_BUFS_H_
#define _SWD_BUFS_H_

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <pixman.h>
#include <wlr/render/allocator.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_buffer.h>

#define BUFS_SLOTS	WLR_SWAPCHAIN_CAP

struct bufs {
	struct {
		struct wlr_buffer	*b;
		uint64_t		 serial;
		int			 held;	/* framed, locked till its release */
	} s[BUFS_SLOTS];
};

/* b's serial; 0: dom0 has it not. */
uint64_t	bufs_serial(const struct bufs *, const struct wlr_buffer *);

/* Whether a slot is free for one more. */
int	bufs_room(const struct bufs *);

/* b entered under serial, in a free slot: 0, or -1 with none free. */
int	bufs_add(struct bufs *, struct wlr_buffer *, uint64_t serial);

/* b held for dom0, locked till its release; once. */
void	bufs_hold(struct bufs *, struct wlr_buffer *);

/* The buffer of serial let go: 1, or 0 for none held under it. */
int	bufs_release(struct bufs *, uint64_t serial);

/* How many dom0 may still show. */
int	bufs_held(const struct bufs *);

/*
 * Every buffer gone: BUF_REMOVE of each on bus (NULL: none, the buffers
 * dom0's own), the held let go, the slots free.  The serials are never
 * used again; a release that comes after names one no longer held.
 */
void	bufs_drop(struct bufs *, struct bus_conn *);

/*
 * The BUF_ADD of b, its dma-buf a, under serial in epoch: res its
 * resource id for a bus that carries no fd (0: the fd goes beside it).
 */
void	bufs_add_msg(struct bus_msg *, uint64_t epoch, uint64_t serial,
	    const struct wlr_buffer *, const struct wlr_dmabuf_attributes *,
	    uint32_t res);

/*
 * A frame's damage into bf, the serial the caller's: dmg's rects, their
 * extents past BUS_BUF_DAMAGE of them; none (n 0) for a whole frame.
 */
void	bufs_damage(struct bus_buf_frame *, pixman_region32_t *dmg, int whole);

/* A swapchain of w by h in XRGB8888 on the n modifiers; NULL: none. */
struct wlr_swapchain	*bufs_swapchain(struct wlr_allocator *, int w, int h,
			    const uint64_t *mods, size_t n);

/* msg on bus, fd beside it (-1: none): 0, or -1, said. */
int	bufs_send(struct bus_conn *, const struct bus_msg *, int fd);

#endif
