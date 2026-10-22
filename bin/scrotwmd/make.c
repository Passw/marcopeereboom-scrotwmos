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
 * swm-make -- the maker of a session's given buffers
 * (doc/design-gfx-all-vm.md, "Steps 2 and 3", decision 16): once swm-wl
 * has no GBM, a one-shot process makes them.  GBM alone: no EGL, no
 * GLES, no Wayland.  It holds no source and reads one fixed-size MAKE;
 * it makes each buffer, a new GEM object exported as it is made, sends
 * its dma-buf with BUF_ADD's payload, destroys its own handle, and
 * exits.  dom0 gives nothing before it has reaped it: its exit closes
 * every handle, mapping and fd it had.
 *
 * usage: swm-make	(fd 3: its bus to dom0, fd 4: a render node file)
 * Exit: 0 made; 1 the bus; 2 a MAKE refused; 3 a buffer not made.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <err.h>
#include <gbm.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAKE_BUS	3
#define MAKE_NODE	4

/* Buffer i of mk as BUF_ADD, its dma-buf sent beside it: 0, or -1. */
static int
make_one(struct bus_conn *c, struct gbm_device *dev,
    const struct bus_make *mk, uint64_t i)
{
	struct bus_msg	 m;
	struct gbm_bo	*bo;
	uint64_t	 mod = mk->modifier;
	int		 fd, p, n, rc = -1;

	bo = gbm_bo_create_with_modifiers2(dev, (uint32_t)mk->width,
	    (uint32_t)mk->height, (uint32_t)mk->format, &mod, 1,
	    GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT);
	if (bo == NULL)
		return (-1);
	n = gbm_bo_get_plane_count(bo);
	if (gbm_bo_get_modifier(bo) != mod || n < 1 || n > BUS_BUF_PLANES ||
	    (fd = gbm_bo_get_fd(bo)) < 0) {
		gbm_bo_destroy(bo);
		return (-1);
	}
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_ADD;
	m.hdr.len = sizeof(m.u.buf_add);
	m.u.buf_add.epoch = mk->epoch;
	m.u.buf_add.serial = i + 1;
	m.u.buf_add.width = mk->width;
	m.u.buf_add.height = mk->height;
	m.u.buf_add.format = mk->format;
	m.u.buf_add.modifier = mod;
	m.u.buf_add.planes = (uint64_t)n;
	for (p = 0; p < n; p++) {
		m.u.buf_add.offset[p] = gbm_bo_get_offset(bo, p);
		m.u.buf_add.stride[p] = gbm_bo_get_stride_for_plane(bo, p);
	}
	/* Its handle goes before it is sent: dom0 counts the rest. */
	gbm_bo_destroy(bo);
	if (bus_msg_validate_buf_add(&m.u.buf_add) == 0 &&
	    bus_conn_send_fd(c, &m, fd) == 0)
		rc = 0;
	(void)close(fd);
	return (rc);
}

int
main(void)
{
	struct bus_conn		 c;
	struct bus_msg		 m;
	struct gbm_device	*dev;
	uint64_t		 i;

	bus_conn_init(&c, MAKE_BUS, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&c) != 0 || bus_conn_recv(&c, &m) != 0)
		errx(1, "the bus");
	if (m.hdr.type != BUS_MSG_MAKE ||
	    bus_msg_validate_make(&m.u.make) != 0)
		errx(2, "a MAKE refused");
	if ((dev = gbm_create_device(MAKE_NODE)) == NULL)
		errx(3, "no GBM on the render node");
	for (i = 0; i < m.u.make.n; i++)
		if (make_one(&c, dev, &m.u.make, i) != 0) {
			gbm_device_destroy(dev);
			errx(3, "buffer %llu not made",
			    (unsigned long long)i + 1);
		}
	gbm_device_destroy(dev);
	return (0);
}
