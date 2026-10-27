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
 * screen_d0 -- dom0 to a screen VM on the host's GPU, as swm-wl is to it
 * (wl_screen.c; doc/design-gfx-all-vm.md), for test_vm_gpu.sh: one
 * output of SCREEN_D0_W x SCREEN_D0_H on the linear modifier alone, so
 * its frames read back; a buffer of the host's GPU, linear, filled with
 * one color, imported into the screen's vmm-gfx on its import channel
 * (wl_import.c) and given as a source of the import kind; a scene of it
 * over the whole output, SCREEN_D0_FRAMES times, each frame's buffer
 * exported on the frame channel (wl_fchan.c) and its pixels read.  The
 * screen draws an import through the guest's own handle of it: a handle
 * that went away detached the resource from the guest's context, and
 * the host's native context then refused every draw that named it.
 * Lines on stdout, "WIRE SCREEN ...".
 */

#include "regress/screen_d0.h"
#include "bin/swm-wl/wl_fchan.h"
#include "bin/swm-wl/wl_import.h"
#include "lib/libbus/bus_msg.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <linux/dma-buf.h>

#define SCREEN_D0_W		256
#define SCREEN_D0_H		256
#define SCREEN_D0_FRAMES	3
#define SCREEN_D0_COLOR		0x00336699	/* XRGB */
#define SCREEN_D0_WAIT_MS	30000		/* a frame, at most */
#define SCREEN_D0_SRC		1		/* the import's id */

/* A message of the screen's in wait_ms: 0, or -1 (none, an end). */
static int
recv_wait(struct bus_conn *conn, struct bus_msg *m, int *fd, int wait_ms)
{
	struct pollfd	pfd;

	pfd.fd = conn->fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, wait_ms) != 1)
		return (-1);
	return (bus_conn_recv_fd(conn, m, fd));
}

/* The host's buffer of one color: its dma-buf, its stride, its size. */
static int
color_buf(struct gbm_device *gbm, struct gbm_bo **bo, uint32_t *stride,
    uint64_t *size)
{
	uint32_t	*px, st = 0, x, y;
	void		*map = NULL;
	off_t		 len;
	int		 fd;

	if ((*bo = gbm_bo_create(gbm, SCREEN_D0_W, SCREEN_D0_H,
	    GBM_FORMAT_XRGB8888, GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING)) ==
	    NULL)
		return (-1);
	if ((px = gbm_bo_map(*bo, 0, 0, SCREEN_D0_W, SCREEN_D0_H,
	    GBM_BO_TRANSFER_WRITE, &st, &map)) == NULL)
		return (-1);
	for (y = 0; y < SCREEN_D0_H; y++)
		for (x = 0; x < SCREEN_D0_W; x++)
			px[y * (st / 4) + x] = SCREEN_D0_COLOR;
	gbm_bo_unmap(*bo, map);
	*stride = gbm_bo_get_stride(*bo);
	if ((fd = gbm_bo_get_fd(*bo)) < 0)
		return (-1);
	if ((len = lseek(fd, 0, SEEK_END)) <= 0 || len % BUS_SRC_PAGE != 0) {
		(void)close(fd);
		return (-1);
	}
	*size = (uint64_t)len;
	return (fd);
}

/* The output: its epoch, linear alone. */
static int
send_output(struct bus_conn *conn, const char *node)
{
	struct bus_msg	m;
	struct stat	st;

	if (stat(node, &st) != 0)
		return (-1);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SCREEN_OUTPUT;
	m.hdr.len = sizeof(m.u.screen_output);
	m.u.screen_output.output = 1;
	m.u.screen_output.epoch = 1;
	m.u.screen_output.width = SCREEN_D0_W;
	m.u.screen_output.height = SCREEN_D0_H;
	m.u.screen_output.scale = 1000;
	m.u.screen_output.rdev = (uint64_t)st.st_rdev;
	m.u.screen_output.format = BUS_BUF_XRGB8888;
	m.u.screen_output.n = 1;
	m.u.screen_output.modifier[0] = DRM_FORMAT_MOD_LINEAR;
	return (bus_conn_send(conn, &m));
}

/* The import's SRC_ADD, no descriptor. */
static int
send_src(struct bus_conn *conn, uint32_t stride, uint64_t size)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SRC_ADD;
	m.hdr.len = sizeof(m.u.src_add);
	m.u.src_add.id = SCREEN_D0_SRC;
	m.u.src_add.kind = BUS_SRC_IMPORT;
	m.u.src_add.width = SCREEN_D0_W;
	m.u.src_add.height = SCREEN_D0_H;
	m.u.src_add.format = BUS_BUF_XRGB8888;
	m.u.src_add.modifier = DRM_FORMAT_MOD_LINEAR;
	m.u.src_add.planes = 1;
	m.u.src_add.stride[0] = stride;
	m.u.src_add.size = size;
	return (bus_conn_send(conn, &m));
}

/* Frame seq: the import over the whole output, the whole damaged. */
static int
send_scene(struct bus_conn *conn, uint64_t seq)
{
	struct bus_msg		 m;
	struct bus_scene_item	*it;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SCENE_ITEMS;
	m.hdr.len = sizeof(m.u.scene_items);
	m.u.scene_items.output = 1;
	m.u.scene_items.seq = seq;
	m.u.scene_items.n = 1;
	it = &m.u.scene_items.item[0];
	it->kind = BUS_ITEM_SRC;
	it->id = SCREEN_D0_SRC;
	it->sw = it->w = SCREEN_D0_W;
	it->sh = it->h = SCREEN_D0_H;
	it->alpha = 65535;
	it->opaque = 1;
	if (bus_conn_send(conn, &m) != 0)
		return (-1);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SCENE;
	m.hdr.len = sizeof(m.u.scene);
	m.u.scene.output = 1;
	m.u.scene.seq = seq;
	m.u.scene.items = 1;
	return (bus_conn_send(conn, &m));
}

/* The exported frame's pixel at its middle, or -1. */
static long long
frame_pixel(int fd, const struct bus_buf_add *ba)
{
	struct dma_buf_sync	 sy;
	const uint8_t		*p;
	uint32_t		 v;
	off_t			 len;

	if (ba->modifier != DRM_FORMAT_MOD_LINEAR ||
	    (len = lseek(fd, 0, SEEK_END)) <= 0 ||
	    (p = mmap(NULL, (size_t)len, PROT_READ, MAP_SHARED, fd, 0)) ==
	    MAP_FAILED)
		return (-1);
	sy.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
	(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &sy);
	memcpy(&v, p + ba->offset[0] + (SCREEN_D0_H / 2) * ba->stride[0] +
	    (SCREEN_D0_W / 2) * 4, sizeof(v));
	sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &sy);
	(void)munmap((void *)p, (size_t)len);
	return (v & 0x00ffffff);
}

/*
 * One frame: the scene sent, the screen's BUF_ADD (once a buffer) and
 * BUF_FRAME read, its buffer exported, its pixel; the buffer released.
 */
static int
frame(struct bus_conn *conn, struct fchan *fc, struct bus_buf_add *bufs,
    size_t *nbuf, uint64_t seq)
{
	struct bus_msg		 m;
	struct bus_buf_add	 ba;
	struct pollfd		 pfd;
	const char		*why;
	long long		 px;
	size_t			 i;
	int			 fd, rc;

	if (send_scene(conn, seq) != 0)
		return (-1);
	for (;;) {
		if (recv_wait(conn, &m, &fd, SCREEN_D0_WAIT_MS) != 0) {
			printf("WIRE SCREEN frame %llu: no BUF_FRAME\n",
			    (unsigned long long)seq);
			return (-1);
		}
		if (fd >= 0)
			(void)close(fd);
		if (m.hdr.type == BUS_MSG_BUF_ADD && *nbuf < 4) {
			bufs[(*nbuf)++] = m.u.buf_add;
			continue;
		}
		if (m.hdr.type == BUS_MSG_BUF_FRAME)
			break;
		if (m.hdr.type == BUS_MSG_PING) {
			memset(&m, 0, sizeof(m));
			m.hdr.type = BUS_MSG_PONG;
			(void)bus_conn_send(conn, &m);
		}
	}
	for (i = 0; i < *nbuf && bufs[i].serial != m.u.buf_frame.serial; i++)
		;
	if (i == *nbuf || fchan_export(fc, &bufs[i]) != 0)
		return (-1);
	pfd.fd = fc->fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, FCHAN_EXPORT_MS) != 1 ||
	    (rc = fchan_reply(fc, 1, &fd, &ba, &why)) != FCHAN_BUF) {
		printf("WIRE SCREEN frame %llu: not exported\n",
		    (unsigned long long)seq);
		return (-1);
	}
	px = frame_pixel(fd, &ba);
	(void)close(fd);
	printf("WIRE SCREEN frame %llu pixel 0x%06llx\n",
	    (unsigned long long)seq, px);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_RELEASE;
	m.hdr.len = sizeof(m.u.buf_release);
	m.u.buf_release.n = 1;
	m.u.buf_release.serial[0] = ba.serial;
	(void)bus_conn_send(conn, &m);
	return (px == SCREEN_D0_COLOR ? 0 : -1);
}

int
screen_d0(struct bus_conn *conn, const char *node)
{
	struct gbm_device	*gbm = NULL;
	struct gbm_bo		*bo = NULL;
	struct bus_buf_add	 bufs[4];
	struct pollfd		 pfd;
	struct fchan		 fc;
	struct imp		 im;
	const char		*why;
	uint64_t		 size, seq;
	uint32_t		 stride, id, code;
	size_t			 nbuf = 0;
	int			 nfd, buf = -1, rc = 1, good = 0;

	fchan_init(&fc, SCREEN_D0_FRAME);
	imp_init(&im, SCREEN_D0_IMPORT);
	if ((nfd = open(node, O_RDWR | O_CLOEXEC)) < 0 ||
	    (gbm = gbm_create_device(nfd)) == NULL ||
	    (buf = color_buf(gbm, &bo, &stride, &size)) < 0) {
		printf("WIRE SCREEN no buffer on %s\n", node);
		goto out;
	}
	if (imp_import(&im, SCREEN_D0_SRC, buf) != 0)
		goto out;
	pfd.fd = im.fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, SCREEN_D0_WAIT_MS) != 1 ||
	    imp_reply(&im, &id, &code, &why) != IMP_REPLY ||
	    id != SCREEN_D0_SRC || code != VGF_OK) {
		printf("WIRE SCREEN the import not held\n");
		goto out;
	}
	printf("WIRE SCREEN imported %llu bytes\n", (unsigned long long)size);
	if (send_output(conn, node) != 0 || send_src(conn, stride, size) != 0)
		goto out;
	for (seq = 1; seq <= SCREEN_D0_FRAMES; seq++)
		if (frame(conn, &fc, bufs, &nbuf, seq) == 0)
			good++;
	printf("WIRE SCREEN %d of %d frames the import's color\n", good,
	    SCREEN_D0_FRAMES);
	rc = good == SCREEN_D0_FRAMES ? 0 : 1;
out:
	(void)fflush(stdout);
	if (buf >= 0)
		(void)close(buf);
	if (bo != NULL)
		gbm_bo_destroy(bo);
	if (gbm != NULL)
		gbm_device_destroy(gbm);
	if (nfd >= 0)
		(void)close(nfd);
	return (rc);
}
