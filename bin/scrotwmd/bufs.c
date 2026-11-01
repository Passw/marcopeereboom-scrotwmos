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

/* The buffers dom0 has of a swapchain: see bufs.h. */

#include "bin/scrotwmd/bufs.h"

#include <string.h>

#include <drm_fourcc.h>
#include <wlr/util/log.h>

uint64_t
bufs_serial(const struct bufs *bs, const struct wlr_buffer *b)
{
	size_t	i;

	for (i = 0; i < BUFS_SLOTS; i++)
		if (bs->s[i].b == b)
			return (bs->s[i].serial);
	return (0);
}

int
bufs_room(const struct bufs *bs)
{
	size_t	i;

	for (i = 0; i < BUFS_SLOTS; i++)
		if (bs->s[i].b == NULL)
			return (1);
	return (0);
}

int
bufs_add(struct bufs *bs, struct wlr_buffer *b, uint64_t serial)
{
	size_t	i;

	for (i = 0; i < BUFS_SLOTS; i++)
		if (bs->s[i].b == NULL) {
			bs->s[i].b = b;
			bs->s[i].serial = serial;
			return (0);
		}
	return (-1);
}

void
bufs_hold(struct bufs *bs, struct wlr_buffer *b)
{
	size_t	i;

	for (i = 0; i < BUFS_SLOTS; i++)
		if (bs->s[i].b == b && !bs->s[i].held) {
			bs->s[i].held = 1;
			wlr_buffer_lock(b);
		}
}

int
bufs_release(struct bufs *bs, uint64_t serial)
{
	size_t	i;

	for (i = 0; i < BUFS_SLOTS; i++)
		if (bs->s[i].held && bs->s[i].serial == serial) {
			bs->s[i].held = 0;
			wlr_buffer_unlock(bs->s[i].b);
			return (1);
		}
	return (0);
}

int
bufs_held(const struct bufs *bs)
{
	size_t	i;
	int	n = 0;

	for (i = 0; i < BUFS_SLOTS; i++)
		n += bs->s[i].held;
	return (n);
}

void
bufs_drop(struct bufs *bs, struct bus_conn *bus)
{
	struct bus_msg	m;
	size_t		i;

	for (i = 0; i < BUFS_SLOTS; i++) {
		if (bs->s[i].b == NULL)
			continue;
		if (bus != NULL) {
			memset(&m, 0, sizeof(m));
			m.hdr.type = BUS_MSG_BUF_REMOVE;
			m.hdr.len = sizeof(m.u.buf_remove);
			m.u.buf_remove.serial = bs->s[i].serial;
			(void)bufs_send(bus, &m, -1);
		}
		if (bs->s[i].held)
			wlr_buffer_unlock(bs->s[i].b);
		memset(&bs->s[i], 0, sizeof(bs->s[i]));
	}
}

void
bufs_add_msg(struct bus_msg *m, uint64_t epoch, uint64_t serial,
    const struct wlr_buffer *b, const struct wlr_dmabuf_attributes *a,
    uint32_t res)
{
	int	p;

	memset(m, 0, sizeof(*m));
	m->hdr.type = BUS_MSG_BUF_ADD;
	m->hdr.len = sizeof(m->u.buf_add);
	m->u.buf_add.epoch = epoch;
	m->u.buf_add.serial = serial;
	m->u.buf_add.width = (uint64_t)b->width;
	m->u.buf_add.height = (uint64_t)b->height;
	m->u.buf_add.format = BUS_BUF_XRGB8888;
	m->u.buf_add.modifier = a->modifier;
	m->u.buf_add.planes = (uint64_t)a->n_planes;
	/* Every plane is in the first plane's object (Intel's GBM). */
	for (p = 0; p < a->n_planes && p < BUS_BUF_PLANES; p++) {
		m->u.buf_add.offset[p] = a->offset[p];
		m->u.buf_add.stride[p] = a->stride[p];
	}
	m->u.buf_add.res = res;
}

void
bufs_damage(struct bus_buf_frame *bf, pixman_region32_t *dmg, int whole)
{
	pixman_box32_t	*r;
	size_t		 i;
	int		 n;

	memset(bf, 0, sizeof(*bf));
	if (whole)
		return;
	r = pixman_region32_rectangles(dmg, &n);
	if (n > BUS_BUF_DAMAGE) {
		r = pixman_region32_extents(dmg);
		n = 1;
	}
	for (i = 0; i < (size_t)n; i++) {
		bf->damage[i].x = (uint64_t)r[i].x1;
		bf->damage[i].y = (uint64_t)r[i].y1;
		bf->damage[i].w = (uint64_t)(r[i].x2 - r[i].x1);
		bf->damage[i].h = (uint64_t)(r[i].y2 - r[i].y1);
	}
	bf->n = (uint64_t)n;
}

struct wlr_swapchain *
bufs_swapchain(struct wlr_allocator *alloc, int w, int h,
    const uint64_t *mods, size_t n)
{
	struct wlr_drm_format	fmt;
	uint64_t		copy[BUS_BUF_MODIFIERS];

	if (n == 0 || n > BUS_BUF_MODIFIERS)
		return (NULL);
	memcpy(copy, mods, n * sizeof(copy[0]));
	memset(&fmt, 0, sizeof(fmt));
	fmt.format = DRM_FORMAT_XRGB8888;
	fmt.len = fmt.capacity = n;
	fmt.modifiers = copy;
	return (wlr_swapchain_create(alloc, w, h, &fmt));
}

int
bufs_send(struct bus_conn *bus, const struct bus_msg *m, int fd)
{
	if (bus_conn_send_fd(bus, m, fd) == 0)
		return (0);
	wlr_log(WLR_ERROR, "bus: %s send failed", bus_msg_type_name(m->hdr.type));
	return (-1);
}
