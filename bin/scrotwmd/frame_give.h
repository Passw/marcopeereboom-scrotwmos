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

#ifndef _FRAME_GIVE_H_
#define _FRAME_GIVE_H_

/*
 * The buffers dom0 gives (doc/design-dom0-buffers.md): at minor
 * 7 a container's scrotwmd renders into dma-bufs dom0 made, never its
 * own.  Here is what it keeps of them, with no wlroots: the epoch, the
 * modifier it picked, each buffer's fd and layout, whether a wlr_buffer
 * wraps it now and whether dom0 holds it.  The fds stay here until the
 * next epoch, apart from the wlr_buffers that wrap them, each with a
 * copy of its own: a renderer lost and rebuilt wraps the same buffers
 * again, under the same serials.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libbus/bus_msg.h"

/* The buffers dom0 gives an epoch. */
#define FGV_BUFS	BUS_BUF_LIVE

struct fgv_buf {
	struct bus_buf_add	 ba;	/* its BUF_GIVE; serial 0: none */
	int			 fd;	/* its dma-buf; -1: none */
	int			 wrapped;	/* a wlr_buffer of it lives */
	int			 dom0;	/* framed, till dom0 releases it */
};

struct fgv {
	struct bus_buf_formats	 bf;	/* the epoch's BUF_FORMATS */
	int			 answered;	/* its BUF_PICK sent */
	int			 picked;	/* with n 1, modifier */
	uint64_t		 modifier;
	uint64_t		 last;	/* the highest serial given */
	struct fgv_buf		 b[FGV_BUFS];
};

void	 fgv_init(struct fgv *g);
/* A new epoch, nothing picked: the old buffers' fds closed. */
void	 fgv_epoch(struct fgv *g, const struct bus_buf_formats *bf);
/*
 * BUF_GIVE ba, fd beside it: NULL, the fd now the store's; else why it
 * is not, the fd closed.  A buffer is the epoch's, its size, XRGB8888,
 * on the modifier picked, res 0, its serial above every one before; at
 * most FGV_BUFS an epoch.
 */
const char *fgv_take(struct fgv *g, const struct bus_buf_add *ba, int fd);
/*
 * A buffer to wrap at w by h on mod: one not wrapped and not held by
 * dom0, marked wrapped; NULL, none.
 */
struct fgv_buf *fgv_next(struct fgv *g, int w, int h, uint64_t mod);
/* The wlr_buffer of serial went; framed, sent to dom0; released by it. */
void	 fgv_unwrapped(struct fgv *g, uint64_t serial);
void	 fgv_framed(struct fgv *g, uint64_t serial);
void	 fgv_released(struct fgv *g, uint64_t serial);
/*
 * A frame that found no buffer finds one later: a buffer is still to be
 * given, or dom0 holds one.  1 or 0.
 */
int	 fgv_waiting(const struct fgv *g);

#endif /* _FRAME_GIVE_H_ */
