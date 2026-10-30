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
 * test_screen -- the screen
 * (bin/scrotwmd/screen.c) on this box's render node, as dom0 drives it:
 * an output offered LINEAR, a source in shared memory and one a dma-buf,
 * a SCENE of them over a rectangle answered with BUF_ADD of a frame
 * buffer, its dma-buf beside it, and BUF_FRAME of it, whose pixels read
 * back are the scene's; the next SCENE's BUF_FRAME carries its damage;
 * with every buffer held a SCENE waits, and a BUF_RELEASE draws it into
 * the buffer let go; a new epoch removes every buffer sent; a SCENE that
 * names an id not held is answered by nothing, the screen alive; a KEY
 * ends it with exit 2, a SHUTDOWN with 0.
 *
 * usage: test_screen swm-screen
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/dma-buf.h>

#define W	64
#define H	32

static int	failures, tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static const char	*screen;
static char		 node[32];

/* The screen on a new bus, its node at fd 4: its pid, the bus in c. */
static pid_t
spawn(struct bus_conn *c)
{
	pid_t	pid;
	int	sv[2], nfd;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    (nfd = open(node, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if ((pid = fork()) == 0) {
		if (dup2(sv[1], 3) < 0 || dup2(nfd, 4) < 0)
			_exit(127);
		execl(screen, screen, (char *)NULL);
		_exit(127);
	}
	(void)close(sv[1]);
	(void)close(nfd);
	bus_conn_init(c, sv[0], BUS_ROLE_COMPOSITOR);
	if (pid < 0 || bus_conn_handshake_client(c) != 0)
		return (-1);
	return (pid);
}

static int
reap(pid_t pid)
{
	int	st;

	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* A message within ms: 0, else -1 (none, or the bus ended). */
static int
recv_in(struct bus_conn *c, struct bus_msg *m, int *fd, int ms)
{
	struct pollfd	pfd;

	*fd = -1;
	pfd.fd = bus_conn_fd(c);
	pfd.events = POLLIN;
	if (poll(&pfd, 1, ms) != 1)
		return (-1);
	return (bus_conn_recv_fd(c, m, fd) == 0 ? 0 : -1);
}

static void
send_type(struct bus_conn *c, struct bus_msg *m, uint64_t type, uint64_t len,
    int fd)
{
	m->hdr.type = type;
	m->hdr.len = len;
	if (bus_conn_send_fd(c, m, fd) != 0)
		printf("  (a send failed)\n");
}

static void
output(struct bus_conn *c, uint64_t epoch)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.u.screen_output.output = 1;
	m.u.screen_output.epoch = epoch;
	m.u.screen_output.width = W;
	m.u.screen_output.height = H;
	m.u.screen_output.scale = 1000;
	m.u.screen_output.format = BUS_BUF_XRGB8888;
	m.u.screen_output.n = 1;	/* LINEAR */
	send_type(c, &m, BUS_MSG_SCREEN_OUTPUT, sizeof(m.u.screen_output), -1);
}

/* A 16x16 source in shared memory, all one color, read-only. */
static void
src_shm(struct bus_conn *c, uint64_t id, uint32_t px)
{
	struct bus_msg	 m;
	uint32_t	 p[16 * 16];
	char		 path[64];
	int		 fd, ro, i;

	for (i = 0; i < 16 * 16; i++)
		p[i] = px;
	if ((fd = memfd_create("src", MFD_CLOEXEC)) < 0 ||
	    write(fd, p, sizeof(p)) != (ssize_t)sizeof(p))
		abort();
	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	if ((ro = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		abort();
	(void)close(fd);
	memset(&m, 0, sizeof(m));
	m.u.src_add.id = id;
	m.u.src_add.kind = BUS_SRC_SHM;
	m.u.src_add.width = m.u.src_add.height = 16;
	m.u.src_add.format = BUS_BUF_XRGB8888;
	m.u.src_add.planes = 1;
	m.u.src_add.stride[0] = 16 * 4;
	send_type(c, &m, BUS_MSG_SRC_ADD, sizeof(m.u.src_add), ro);
	(void)close(ro);
}

/* A 16x16 LINEAR dma-buf source of this GPU's, all one color. */
static int
src_dmabuf(struct bus_conn *c, struct gbm_device *dev, uint64_t id,
    uint32_t px)
{
	struct bus_msg	 m;
	struct gbm_bo	*bo;
	uint64_t	 mod = 0;
	uint32_t	 stride, x, y;
	void		*md = NULL;
	char		*p;
	int		 fd;

	bo = gbm_bo_create_with_modifiers2(dev, 16, 16, GBM_FORMAT_XRGB8888,
	    &mod, 1, GBM_BO_USE_RENDERING);
	if (bo == NULL || (p = gbm_bo_map(bo, 0, 0, 16, 16,
	    GBM_BO_TRANSFER_WRITE, &stride, &md)) == NULL)
		return (-1);
	for (y = 0; y < 16; y++)
		for (x = 0; x < 16; x++)
			((uint32_t *)(void *)(p + y * stride))[x] = px;
	gbm_bo_unmap(bo, md);
	if ((fd = gbm_bo_get_fd(bo)) < 0)
		return (-1);
	memset(&m, 0, sizeof(m));
	m.u.src_add.id = id;
	m.u.src_add.kind = BUS_SRC_DMABUF;
	m.u.src_add.width = m.u.src_add.height = 16;
	m.u.src_add.format = BUS_BUF_XRGB8888;
	m.u.src_add.modifier = 0;
	m.u.src_add.planes = 1;
	m.u.src_add.stride[0] = stride;
	send_type(c, &m, BUS_MSG_SRC_ADD, sizeof(m.u.src_add), fd);
	(void)close(fd);
	gbm_bo_destroy(bo);
	return (0);
}

static struct bus_scene_item
item(uint64_t kind, uint64_t id, int x, int y, int w, int h, uint64_t color)
{
	struct bus_scene_item	it;

	memset(&it, 0, sizeof(it));
	it.kind = kind;
	it.id = id;
	if (kind == BUS_ITEM_SRC)
		it.sw = it.sh = 16;
	it.x = (uint64_t)x;
	it.y = (uint64_t)y;
	it.w = (uint64_t)w;
	it.h = (uint64_t)h;
	it.alpha = 65535;
	it.color = color;
	return (it);
}

/* A frame: its items, then its SCENE, its damage d (NULL: whole). */
static void
scene(struct bus_conn *c, uint64_t seq, const struct bus_scene_item *it,
    uint64_t n, const struct bus_buf_rect *d)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.u.scene_items.output = 1;
	m.u.scene_items.seq = seq;
	m.u.scene_items.n = n;
	memcpy(m.u.scene_items.item, it, n * sizeof(it[0]));
	send_type(c, &m, BUS_MSG_SCENE_ITEMS, sizeof(m.u.scene_items), -1);
	memset(&m, 0, sizeof(m));
	m.u.scene.output = 1;
	m.u.scene.seq = seq;
	m.u.scene.items = n;
	if (d != NULL) {
		m.u.scene.n = 1;
		m.u.scene.damage[0] = *d;
	}
	send_type(c, &m, BUS_MSG_SCENE, sizeof(m.u.scene), -1);
}

/* A driver that refuses mmap of a dma-buf (vmwgfx): the read through gbm. */
static uint32_t
pixel_gbm(struct gbm_device *dev, int fd, uint64_t stride, int x, int y)
{
	struct gbm_import_fd_data	 d = { fd, W, H, (uint32_t)stride,
					    GBM_FORMAT_XRGB8888 };
	struct gbm_bo			*bo;
	const char			*p;
	void				*md = NULL;
	uint32_t			 st, v = 0xdeadbeef;

	if ((bo = gbm_bo_import(dev, GBM_BO_IMPORT_FD, &d,
	    GBM_BO_USE_RENDERING)) == NULL)
		return (v);
	if ((p = gbm_bo_map(bo, 0, 0, W, H, GBM_BO_TRANSFER_READ, &st,
	    &md)) != NULL) {
		v = ((const uint32_t *)(const void *)(p + y * st))[x] &
		    0xffffff;
		gbm_bo_unmap(bo, md);
	}
	gbm_bo_destroy(bo);
	return (v);
}

/* The pixel at (x, y) of a LINEAR frame, its GPU work done first. */
static uint32_t
pixel(struct gbm_device *dev, int fd, uint64_t stride, int x, int y)
{
	struct dma_buf_sync	 s;
	struct pollfd		 pfd;
	const uint8_t		*p;
	size_t			 len = (size_t)stride * H;
	uint32_t		 v;

	pfd.fd = fd;
	pfd.events = POLLIN;
	(void)poll(&pfd, 1, 5000);
	if ((p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0)) == MAP_FAILED)
		return (pixel_gbm(dev, fd, stride, x, y));
	s.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
	(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
	v = ((const uint32_t *)(const void *)(p + (size_t)y * stride))[x];
	s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
	(void)munmap((void *)(uintptr_t)p, len);
	return (v & 0xffffff);
}

#define RED	0xffff00000000ffffULL

static void
drawn(struct gbm_device *dev)
{
	struct bus_scene_item	 it[3];
	struct bus_buf_rect	 d = { 8, 8, 16, 16 };
	struct bus_conn		 c;
	struct bus_msg		 m;
	uint64_t		 stride = 0, serial;
	pid_t			 pid;
	int			 fd = -1, fd2, ok, i, removed;

	printf("frames\n");
	if ((pid = spawn(&c)) < 0) {
		check(0, "the screen starts and says hello");
		return;
	}
	output(&c, 7);
	src_shm(&c, 1, 0x00ff00);
	check(src_dmabuf(&c, dev, 2, 0x0000ff) == 0, "a dma-buf source made");
	it[0] = item(BUS_ITEM_RECT, 0, 0, 0, W, H, RED);
	it[1] = item(BUS_ITEM_SRC, 1, 8, 8, 16, 16, 0);
	it[2] = item(BUS_ITEM_SRC, 2, 32, 8, 16, 16, 0);
	scene(&c, 1, it, 3, NULL);
	ok = recv_in(&c, &m, &fd, 5000) == 0 &&
	    m.hdr.type == BUS_MSG_BUF_ADD && fd >= 0 &&
	    m.u.buf_add.epoch == 7 && m.u.buf_add.serial == 1 &&
	    m.u.buf_add.width == W && m.u.buf_add.height == H &&
	    m.u.buf_add.modifier == 0 && m.u.buf_add.planes == 1;
	stride = m.u.buf_add.stride[0];
	check(ok && stride >= W * 4, "a SCENE: BUF_ADD of a LINEAR frame "
	    "buffer of the output's size, serial 1, its dma-buf beside it");
	check(recv_in(&c, &m, &fd2, 5000) == 0 &&
	    m.hdr.type == BUS_MSG_BUF_FRAME && m.u.buf_frame.serial == 1 &&
	    m.u.buf_frame.n == 0, "then BUF_FRAME of serial 1, whole");
	check(ok && pixel(dev, fd, stride, 1, 1) == 0xff0000 &&
	    pixel(dev, fd, stride, 10, 10) == 0x00ff00 &&
	    pixel(dev, fd, stride, 40, 10) == 0x0000ff &&
	    pixel(dev, fd, stride, 60, 30) == 0xff0000, "its pixels: the "
	    "rectangle, the shared-memory source, the dma-buf source");
	scene(&c, 2, it, 3, &d);
	ok = recv_in(&c, &m, &fd2, 5000) == 0 &&
	    m.hdr.type == BUS_MSG_BUF_ADD && m.u.buf_add.serial == 2;
	if (fd2 >= 0)
		(void)close(fd2);
	check(ok && recv_in(&c, &m, &fd2, 5000) == 0 &&
	    m.hdr.type == BUS_MSG_BUF_FRAME && m.u.buf_frame.serial == 2 &&
	    m.u.buf_frame.n == 1 && m.u.buf_frame.damage[0].x == 8 &&
	    m.u.buf_frame.damage[0].w == 16, "the next SCENE: a second "
	    "buffer, its BUF_FRAME with the SCENE's damage");
	for (serial = 3, ok = 1; serial <= 4; serial++) {
		scene(&c, serial, it, 3, &d);
		for (i = 0; i < 2; i++) {
			ok &= recv_in(&c, &m, &fd2, 5000) == 0;
			if (fd2 >= 0)
				(void)close(fd2);
		}
		ok &= m.hdr.type == BUS_MSG_BUF_FRAME &&
		    m.u.buf_frame.serial == serial;
	}
	check(ok, "two more: buffers 3 and 4");
	scene(&c, 5, it, 3, &d);
	check(recv_in(&c, &m, &fd2, 500) != 0, "every buffer held: a SCENE "
	    "waits");
	memset(&m, 0, sizeof(m));
	m.u.buf_release.n = 1;
	m.u.buf_release.serial[0] = 1;
	send_type(&c, &m, BUS_MSG_BUF_RELEASE, sizeof(m.u.buf_release), -1);
	check(recv_in(&c, &m, &fd2, 5000) == 0 &&
	    m.hdr.type == BUS_MSG_BUF_FRAME && m.u.buf_frame.serial == 1,
	    "serial 1 released: the SCENE drawn into it, no BUF_ADD again");
	it[0] = item(BUS_ITEM_SRC, 99, 0, 0, W, H, 0);
	scene(&c, 6, it, 1, NULL);
	check(recv_in(&c, &m, &fd2, 500) != 0, "a SCENE naming an id not "
	    "held: nothing drawn");
	memset(&m, 0, sizeof(m));
	send_type(&c, &m, BUS_MSG_PING, 0, -1);
	check(recv_in(&c, &m, &fd2, 5000) == 0 && m.hdr.type == BUS_MSG_PONG,
	    "the screen alive: PONG");
	output(&c, 8);
	for (removed = 0, i = 0; i < 4; i++)
		if (recv_in(&c, &m, &fd2, 5000) == 0 &&
		    m.hdr.type == BUS_MSG_BUF_REMOVE &&
		    m.u.buf_remove.serial >= 1 && m.u.buf_remove.serial <= 4)
			removed |= 1 << (m.u.buf_remove.serial - 1);
	check(removed == 0xf, "a new epoch: BUF_REMOVE of serials 1 to 4");
	memset(&m, 0, sizeof(m));
	send_type(&c, &m, BUS_MSG_SHUTDOWN, 0, -1);
	check(reap(pid) == 0, "SHUTDOWN: exit 0");
	if (fd >= 0)
		(void)close(fd);
	bus_conn_close(&c);
	(void)close(bus_conn_fd(&c));
}

/* A KEY: the screen takes no input, and ends with exit 2. */
static void
key(void)
{
	struct bus_conn	c;
	struct bus_msg	m;
	pid_t		pid;

	printf("input\n");
	if ((pid = spawn(&c)) < 0) {
		check(0, "the screen starts and says hello");
		return;
	}
	memset(&m, 0, sizeof(m));
	send_type(&c, &m, BUS_MSG_KEY, sizeof(m.u.key), -1);
	check(reap(pid) == 2, "a KEY: exit 2");
	bus_conn_close(&c);
	(void)close(bus_conn_fd(&c));
}

int
main(int argc, char *argv[])
{
	struct gbm_device	*dev;
	struct stat		 st;
	int			 i, nfd;

	printf("=== test_screen ===\n");
	if (argc != 2) {
		fprintf(stderr, "usage: test_screen swm-screen\n");
		return (2);
	}
	screen = argv[1];
	for (i = 128; i < 192; i++) {
		(void)snprintf(node, sizeof(node), "/dev/dri/renderD%d", i);
		if (stat(node, &st) == 0 && S_ISCHR(st.st_mode) &&
		    access(node, R_OK | W_OK) == 0)
			break;
	}
	if (i == 192) {
		printf("  SKIP: no render node\n");
		return (0);
	}
	if ((nfd = open(node, O_RDWR | O_CLOEXEC)) < 0 ||
	    (dev = gbm_create_device(nfd)) == NULL) {
		printf("  FAIL: no GBM on %s\n", node);
		return (1);
	}
	drawn(dev);
	key();
	gbm_device_destroy(dev);
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures > 0);
}
