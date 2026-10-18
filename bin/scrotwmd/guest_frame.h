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

#ifndef _GUEST_FRAME_H_
#define _GUEST_FRAME_H_

/*
 * A VM's frames as dma-bufs on a 3D path
 * (doc/design-vm-frames.md): the guest's compositor names each buffer to
 * dom0 by its virtio-gpu resource id, with no descriptor (a VM's bus
 * carries none), and names a frame only once the frame's own fence has
 * signaled; the first frame of a buffer is the fence past its create.  No
 * wlroots and no EGL here: the caller makes the fences, watches the
 * descriptor gfr_head gives and sends what gfr_ready hands back, so a
 * test can play the guest's DRM.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libbus/bus_msg.h"

/* What the guest's renderer can wait on a frame with. */
struct gfr_dev {
	int	native;		/* EGL native fences (sync files) */
	int	nctx;		/* native context: its dma-bufs poll */
};

/*
 * Why a BUF_FORMATS of rdev leaves the guest copying, NULL: it need not.
 * rdev 0 is dom0's GPU through the device; any other keeps it copying.
 * Venus with no native fence copies: its submits name no buffer, so its
 * dma-buf is always ready.
 */
const char	*gfr_why(const struct gfr_dev *dev, uint64_t rdev);

/*
 * Native context on the device of drm, a render node file: its DRM
 * capset names the i915 context.  1, or 0.  EGL's driver name cannot
 * tell: it is virtio_gpu on either path.
 */
int		 gfr_nctx(int drm);

/*
 * The resource id of dmabuf, through drm, a render node file of the
 * device that no one else imports into (the handle it gives is closed
 * here): 0, or -1.  Id 0 is no resource.
 */
int		 gfr_res(int drm, int dmabuf, uint32_t *res);

/*
 * What a frame waits on, close-on-exec, the caller's to give gfr_push:
 * fence, its native fence, when >= 0; else, on native context, a copy of
 * dmabuf; else -1, nothing.
 */
int		 gfr_wait_fd(const struct gfr_dev *dev, int fence, int dmabuf);

/* Frames built, waiting on their fences: at most the swapchain's. */
#define GFR_FRAMES	BUS_BUF_LIVE

struct gfr_frame {
	void			*b;	/* the caller's buffer, locked */
	int			 fd;	/* readable: the frame is done */
	struct bus_buf_frame	 bf;	/* its damage; the serial at send */
};

struct gfr_queue {
	struct gfr_frame	 f[GFR_FRAMES];
	size_t			 head;
	size_t			 n;
};

/* f queued behind every frame built before it: 0, or -1 full. */
int	gfr_push(struct gfr_queue *q, const struct gfr_frame *f);
/* The descriptor to watch: the oldest frame's; -1, none waits. */
int	gfr_head(const struct gfr_queue *q);
/*
 * Never waiting: when the oldest frame's descriptor polls readable, it
 * is closed and the frame popped into *f, 1; else 0.  A frame never
 * passes one built before it.
 */
int	gfr_ready(struct gfr_queue *q, struct gfr_frame *f);
/* Every frame dropped, oldest first: its descriptor closed, drop(b). */
void	gfr_clear(struct gfr_queue *q, void (*drop)(void *));

#endif /* _GUEST_FRAME_H_ */
