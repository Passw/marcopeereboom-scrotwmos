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
 * guest_frame -- a VM's frames as dma-bufs (guest_frame.h).
 *
 * The bus can outrun the guest's GPU work: a submit goes through the
 * virtqueue, the VMM and vmm-gfx, a BUF_FRAME through the console port
 * and the VMM's relay.  So a frame waits here, in build order, until its
 * fence is readable, and only then is it named; dom0's own poll of the
 * buffer finds it done.  A frame never passes an older one: BUF_FRAME's
 * damage is the change since the frame before.
 */

#include "bin/scrotwmd/guest_frame.h"

#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <virtgpu_drm.h>

const char *
gfr_why(const struct gfr_dev *dev, uint64_t rdev)
{
	if (rdev != 0)
		return ("dom0 names a render node, not the GPU device");
	if (!dev->native && !dev->nctx)
		return ("no fence to wait on a frame");
	return (NULL);
}

int
gfr_res(int drm, int dmabuf, uint32_t *res)
{
	struct drm_virtgpu_resource_info	 ri;
	uint32_t				 h;
	int					 rv;

	if (drmPrimeFDToHandle(drm, dmabuf, &h) != 0)
		return (-1);
	memset(&ri, 0, sizeof(ri));
	ri.bo_handle = h;
	rv = drmIoctl(drm, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &ri);
	/* The file is ours alone: no one else holds this handle. */
	(void)drmCloseBufferHandle(drm, h);
	if (rv != 0 || ri.res_handle == 0)
		return (-1);
	*res = ri.res_handle;
	return (0);
}

int
gfr_wait_fd(const struct gfr_dev *dev, int fence, int dmabuf)
{
	if (fence >= 0)
		return (fence);
	if (!dev->nctx)
		return (-1);
	/* The guest kernel's submit fence is on each buffer it names. */
	return (fcntl(dmabuf, F_DUPFD_CLOEXEC, 0));
}

int
gfr_push(struct gfr_queue *q, const struct gfr_frame *f)
{
	if (q->n == GFR_FRAMES)
		return (-1);
	q->f[(q->head + q->n) % GFR_FRAMES] = *f;
	q->n++;
	return (0);
}

int
gfr_head(const struct gfr_queue *q)
{
	return (q->n == 0 ? -1 : q->f[q->head].fd);
}

int
gfr_ready(struct gfr_queue *q, struct gfr_frame *f)
{
	struct pollfd	pfd;

	if (q->n == 0)
		return (0);
	pfd.fd = q->f[q->head].fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	/* An error or a hang-up is an end too: the loop would spin on it. */
	if (poll(&pfd, 1, 0) != 1)
		return (0);
	*f = q->f[q->head];
	(void)close(f->fd);
	f->fd = -1;
	q->head = (q->head + 1) % GFR_FRAMES;
	q->n--;
	return (1);
}

void
gfr_clear(struct gfr_queue *q, void (*drop)(void *))
{
	struct gfr_frame	*f;

	while (q->n > 0) {
		f = &q->f[q->head];
		(void)close(f->fd);
		drop(f->b);
		q->head = (q->head + 1) % GFR_FRAMES;
		q->n--;
	}
	q->head = 0;
}
