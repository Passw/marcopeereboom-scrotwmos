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
 * test_wl_screen -- dom0's link to the screen VM (bin/swm-wl/wl_screen.c,
 * and its import channel), the real code against a
 * fake screen on its bus and a fake vmm-gfx on its import channel, on a
 * headless output.  The three ends make the link, the handshake brings
 * it up; an output's epoch comes first; a session's dma-buf (a udmabuf
 * here) is imported, IMPORT with the buffer and its size, and named by
 * SRC_ADD only once vmm-gfx holds it, its item left out of the SCENE
 * until then; one SCENE in flight, the next only after its BUF_FRAME,
 * which is released at once; nothing changed, no SCENE; a buffer gone,
 * its SRC_DROP and DROP; a buffer gone while its IMPORT is out, its DROP
 * only at the reply; a refused IMPORT keeps its item out.  What the
 * screen may not do closes the link: a BUF_FRAME with no SCENE in
 * flight, a reply to no IMPORT.  A new start closes the old, and its ids
 * start over.  A buffer of pixels is copied into a dumb buffer of
 * dom0's: on an i915 card, only with -c, which opens it.
 */

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>

#include <err.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <linux/udmabuf.h>
#include <xf86drm.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#include "bin/swm-wl/wl_screen.h"
#include "lib/libbus/bus_conn.h"
#include "vmm/vgpu_frame.h"

/* What wl_screen.c needs of swm-wl. */
struct wl_display	*wl_dpy;
struct wlr_backend	*backend;
struct wlr_output_layout *output_layout;
struct wlr_scene_tree	*desktop_tree;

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

/* --- A backend that is only a KMS device's descriptor ------------------- */

static int	kms_fd = -1;

static int
fb_get_drm_fd(struct wlr_backend *b)
{
	(void)b;
	return (kms_fd);
}

static const struct wlr_backend_impl fake_backend_impl = {
	.get_drm_fd = fb_get_drm_fd,
};

/* --- Buffers: a udmabuf's, and one of pixels ---------------------------- */

struct dbuf {
	struct wlr_buffer	base;
	int			fd;
};

static void
dbuf_destroy(struct wlr_buffer *wb)
{
	struct dbuf	*b = wl_container_of(wb, b, base);

	wlr_buffer_finish(wb);
	(void)close(b->fd);
	free(b);
}

static bool
dbuf_get_dmabuf(struct wlr_buffer *wb, struct wlr_dmabuf_attributes *a)
{
	struct dbuf	*b = wl_container_of(wb, b, base);

	memset(a, 0, sizeof(*a));
	a->width = wb->width;
	a->height = wb->height;
	a->format = DRM_FORMAT_XRGB8888;
	a->modifier = DRM_FORMAT_MOD_LINEAR;
	a->n_planes = 1;
	a->fd[0] = b->fd;
	a->stride[0] = (uint32_t)wb->width * 4;
	return (true);
}

static const struct wlr_buffer_impl dbuf_impl = {
	.destroy = dbuf_destroy,
	.get_dmabuf = dbuf_get_dmabuf,
};

/* A w by h udmabuf as a session's dma-buf; NULL with no /dev/udmabuf. */
static struct dbuf *
dbuf_new(int w, int h)
{
	struct udmabuf_create	 uc;
	struct dbuf		*b;
	size_t			 len = ((size_t)w * (size_t)h * 4 + 4095) &
	    ~(size_t)4095;
	int			 dev, mfd, fd;

	if ((dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) < 0)
		return (NULL);
	if ((mfd = memfd_create("dbuf", MFD_ALLOW_SEALING | MFD_CLOEXEC)) < 0 ||
	    ftruncate(mfd, (off_t)len) != 0 ||
	    fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0)
		err(1, "memfd");
	memset(&uc, 0, sizeof(uc));
	uc.memfd = (uint32_t)mfd;
	uc.flags = UDMABUF_FLAGS_CLOEXEC;
	uc.size = len;
	fd = ioctl(dev, UDMABUF_CREATE, &uc);
	(void)close(mfd);
	(void)close(dev);
	if (fd < 0 || (b = calloc(1, sizeof(*b))) == NULL)
		return (NULL);
	b->fd = fd;
	wlr_buffer_init(&b->base, &dbuf_impl, w, h);
	return (b);
}

struct pbuf {
	struct wlr_buffer	 base;
	uint32_t		*px;
};

static void
pbuf_destroy(struct wlr_buffer *wb)
{
	struct pbuf	*b = wl_container_of(wb, b, base);

	wlr_buffer_finish(wb);
	free(b->px);
	free(b);
}

static bool
pbuf_begin(struct wlr_buffer *wb, uint32_t flags, void **data,
    uint32_t *format, size_t *stride)
{
	struct pbuf	*b = wl_container_of(wb, b, base);

	(void)flags;
	*data = b->px;
	*format = DRM_FORMAT_ARGB8888;
	*stride = (size_t)wb->width * 4;
	return (true);
}

static void
pbuf_end(struct wlr_buffer *wb)
{
	(void)wb;
}

static const struct wlr_buffer_impl pbuf_impl = {
	.destroy = pbuf_destroy,
	.begin_data_ptr_access = pbuf_begin,
	.end_data_ptr_access = pbuf_end,
};

static struct pbuf *
pbuf_new(int w, int h, uint32_t fill)
{
	struct pbuf	*b;
	int		 i;

	if ((b = calloc(1, sizeof(*b))) == NULL ||
	    (b->px = calloc((size_t)w * (size_t)h, 4)) == NULL)
		abort();
	for (i = 0; i < w * h; i++)
		b->px[i] = fill;
	wlr_buffer_init(&b->base, &pbuf_impl, w, h);
	return (b);
}

/* --- The rig: swm-wl's end, the screen's, vmm-gfx's ---------------------- */

static struct wlr_output	*out;
static struct bus_conn		 scr;		/* the fake screen */
static int			 imp_fd = -1;	/* the fake vmm-gfx */
static int			 frame_fd = -1;
static struct wl_event_loop	*loop;
static int			 inflight;	/* a SCENE not framed */

static void
pump(void)
{
	int	i;

	for (i = 0; i < 4; i++)
		(void)wl_event_loop_dispatch(loop, 10);
}

/* The screen's next message within a second: 0, -1 none. */
static int
scr_recv(struct bus_msg *m, int *fd)
{
	struct pollfd	p = { .fd = scr.fd, .events = POLLIN };
	int		rv, i;

	*fd = -1;
	for (i = 0; i < 100; i++) {
		if ((rv = bus_conn_recv_nb(&scr, m)) == 0) {
			*fd = bus_conn_take_fd(&scr);
			return (0);
		}
		if (rv == -1)
			return (-1);
		pump();
		(void)poll(&p, 1, 10);
	}
	return (-1);
}

/* Every message waiting, the types in t, the count; their fds closed. */
static int
scr_drain(uint64_t *t, int max, struct bus_msg *last)
{
	struct bus_msg	m;
	int		n = 0, fd;

	pump();
	while (bus_conn_recv_nb(&scr, &m) == 0) {
		if ((fd = bus_conn_take_fd(&scr)) >= 0)
			(void)close(fd);
		if (n < max)
			t[n] = m.hdr.type;
		n++;
		if (m.hdr.type == BUS_MSG_SCENE)
			inflight = 1;
		if (last != NULL)
			*last = m;
		pump();
	}
	return (n);
}

static void
scr_send(struct bus_msg *m)
{
	if (bus_conn_send(&scr, m) != 0)
		errx(1, "the fake screen's send");
	pump();
}

/* The screen frames the SCENE in flight, if one is, on serial 1. */
static void
settle(void)
{
	struct bus_msg	m;
	uint64_t	t[8];

	(void)scr_drain(t, 8, NULL);
	if (!inflight)
		return;
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_FRAME;
	m.hdr.len = sizeof(m.u.buf_frame);
	m.u.buf_frame.serial = 1;
	inflight = 0;
	scr_send(&m);
	(void)scr_drain(t, 8, NULL);
}

static int	imp_keep = -1;	/* the last IMPORT's buffer, kept */

/* vmm-gfx's next message: its type, *id, *seq, *nfd; 0 none. */
static uint32_t
imp_recv(uint32_t *id, uint64_t *seq, int *nfd, uint64_t *size)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*c;
	uint8_t		 buf[VGF_READ];
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(4 * sizeof(int))];
	}		 cm;
	struct vgf_import im;
	struct vgf_drop	 dr;
	ssize_t		 n;
	uint32_t	 type;
	int		 fd, k;

	pump();
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	*nfd = 0;
	if ((n = recvmsg(imp_fd, &mh, MSG_DONTWAIT)) <= 0)
		return (0);
	for (c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c))
		for (k = 0; (size_t)k < (c->cmsg_len - CMSG_LEN(0)) /
		    sizeof(int); k++) {
			memcpy(&fd, CMSG_DATA(c) + k * sizeof(int),
			    sizeof(int));
			if (size != NULL && *nfd == 0)
				*size = (uint64_t)lseek(fd, 0, SEEK_END);
			if (*nfd == 0) {
				if (imp_keep >= 0)
					(void)close(imp_keep);
				imp_keep = fd;
			} else
				(void)close(fd);
			(*nfd)++;
		}
	type = vgf_check(buf, (size_t)n);
	if (type == VGF_IMPORT) {
		memcpy(&im, buf, sizeof(im));
		*id = im.id;
		*seq = im.hdr.seq;
		if (size != NULL && *size != im.size)
			*size = 0;
	} else if (type == VGF_DROP) {
		memcpy(&dr, buf, sizeof(dr));
		*id = dr.id;
		*seq = dr.hdr.seq;
	}
	return (type);
}

static void
imp_answer(uint64_t seq, uint32_t id, uint32_t code)
{
	struct vgf_import_reply	r;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_IMPORT_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.id = id;
	r.code = code;
	if (write(imp_fd, &r, sizeof(r)) != (ssize_t)sizeof(r))
		err(1, "the fake vmm-gfx's reply");
	pump();
}

/* Three ends of start gen, and the handshake: the link up, 0. */
static int
link_up(uint64_t gen)
{
	int	bus[2], imp[2], frm[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, bus) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, imp) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, frm) != 0)
		err(1, "socketpair");
	if (scr.fd >= 0)
		bus_conn_close(&scr);
	if (imp_fd >= 0)
		(void)close(imp_fd);
	if (frame_fd >= 0)
		(void)close(frame_fd);
	imp_fd = imp[1];
	frame_fd = frm[1];
	screen_end(gen, 1, bus[0]);
	screen_end(gen, 2, frm[0]);
	screen_end(gen, 3, imp[0]);
	bus_conn_init(&scr, bus[1], BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&scr) != 0)
		return (-1);
	pump();
	return (bus_conn_set_nonblock(&scr));
}

/* The output's next frame: wlroots' frame event, as main.c's handler. */
static void
frame(void)
{
	screen_frame(out);
	pump();
}

static int
has(const uint64_t *t, int n, uint64_t type)
{
	int	i, k = 0;

	for (i = 0; i < n; i++)
		k += t[i] == type;
	return (k);
}

static void
test_link(int card)
{
	struct wlr_scene_rect	*r;
	struct wlr_scene_buffer	*sb, *sb2;
	struct dbuf		*db, *db2;
	struct bus_msg		 m, last;
	uint64_t		 t[64], seq, seq2, size, epoch;
	uint32_t		 id, id2, type;
	int			 n, nfd, fd;
	float			 red[4] = { 1, 0, 0, 1 };

	check(link_up(1) == 0, "the three ends and the handshake: the link");
	r = wlr_scene_rect_create(desktop_tree, 50, 40, red);
	frame();
	check(scr_recv(&m, &fd) == 0 && m.hdr.type == BUS_MSG_SCREEN_OUTPUT &&
	    m.u.screen_output.output == 1 && m.u.screen_output.width == 200 &&
	    m.u.screen_output.height == 160 &&
	    m.u.screen_output.scale == 1000 && m.u.screen_output.n == 0,
	    "the output's epoch first: its mode, its scale, no modifier "
	    "where the plane offers none");
	epoch = m.u.screen_output.epoch;
	n = scr_drain(t, 64, &last);
	check(n == 2 && t[0] == BUS_MSG_SCENE_ITEMS && t[1] == BUS_MSG_SCENE &&
	    last.u.scene.items == 1 && last.u.scene.n == 0 &&
	    last.u.scene.seq == 1, "then its first SCENE, whole: the "
	    "rectangle");

	if ((db = dbuf_new(64, 48)) == NULL) {
		printf("  SKIP: no /dev/udmabuf here: the dma-buf legs\n");
		return;
	}
	sb = wlr_scene_buffer_create(desktop_tree, &db->base);
	wlr_buffer_drop(&db->base);
	wlr_scene_node_set_position(&sb->node, 100, 60);
	frame();
	check(scr_drain(t, 64, NULL) == 0,
	    "one SCENE in flight: the next waits for its BUF_FRAME");
	/* The screen frames the first. */
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_ADD;
	m.hdr.len = sizeof(m.u.buf_add);
	m.u.buf_add.epoch = epoch;
	m.u.buf_add.serial = 1;
	m.u.buf_add.width = 200;
	m.u.buf_add.height = 160;
	m.u.buf_add.format = BUS_BUF_XRGB8888;
	m.u.buf_add.planes = 1;
	m.u.buf_add.stride[0] = 800;
	m.u.buf_add.res = 9;
	scr_send(&m);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_FRAME;
	m.hdr.len = sizeof(m.u.buf_frame);
	m.u.buf_frame.serial = 1;
	inflight = 0;
	scr_send(&m);
	n = scr_drain(t, 64, NULL);
	check(n >= 1 && t[0] == BUS_MSG_BUF_RELEASE,
	    "its BUF_FRAME released at once");
	frame();
	type = imp_recv(&id, &seq, &nfd, &size);
	check(type == VGF_IMPORT && id == 1 && nfd == 1 && size >= 64 * 48 * 4,
	    "a session's dma-buf: IMPORT, id 1, the buffer beside it, its "
	    "size");
	check(scr_drain(t, 64, NULL) == 0,
	    "its item out until vmm-gfx holds it: nothing else changed, "
	    "no SCENE");
	imp_answer(seq, id, VGF_OK);
	n = scr_drain(t, 64, &last);
	check(n == 1 && last.hdr.type == BUS_MSG_SRC_ADD &&
	    last.u.src_add.id == 1 && last.u.src_add.kind == BUS_SRC_IMPORT &&
	    last.u.src_add.width == 64 && last.u.src_add.size == size,
	    "held: SRC_ADD by id, an import, no descriptor");
	/* The next SCENE names the source; the screen frames it. */
	frame();
	n = scr_drain(t, 64, &last);
	check(n == 2 && last.u.scene.items == 2 && last.u.scene.n == 1 &&
	    last.u.scene.damage[0].x == 100 && last.u.scene.damage[0].w == 64,
	    "then in the SCENE, its box the damage");
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_FRAME;
	m.hdr.len = sizeof(m.u.buf_frame);
	m.u.buf_frame.serial = 1;
	settle();
	frame();
	check(scr_drain(t, 64, NULL) == 0, "nothing changed: no SCENE");

	/* The buffer gone: its SRC_DROP and DROP. */
	wlr_scene_node_destroy(&sb->node);
	n = scr_drain(t, 64, NULL);
	type = imp_recv(&id2, &seq2, &nfd, NULL);
	check(has(t, n, BUS_MSG_SRC_DROP) == 1 && type == VGF_DROP &&
	    id2 == 1 && nfd == 0, "a buffer gone: SRC_DROP and DROP");

	/* Gone while its IMPORT is out: the DROP waits for the reply. */
	(void)r;
	frame();
	settle();
	db2 = dbuf_new(32, 32);
	sb2 = wlr_scene_buffer_create(desktop_tree, &db2->base);
	wlr_buffer_drop(&db2->base);
	frame();
	type = imp_recv(&id2, &seq2, &nfd, NULL);
	wlr_scene_node_destroy(&sb2->node);
	check(type == VGF_IMPORT && id2 == 2 &&
	    imp_recv(&id, &seq, &nfd, NULL) == 0,
	    "a buffer gone while its IMPORT is out: no DROP yet");
	imp_answer(seq2, id2, VGF_OK);
	type = imp_recv(&id, &seq, &nfd, NULL);
	n = scr_drain(t, 64, NULL);
	check(type == VGF_DROP && id == 2 && has(t, n, BUS_MSG_SRC_ADD) == 0,
	    "its DROP at the reply, and no SRC_ADD");

	/* A refused IMPORT: its item stays out, nothing more asked. */
	settle();
	db2 = dbuf_new(32, 32);
	sb2 = wlr_scene_buffer_create(desktop_tree, &db2->base);
	wlr_buffer_drop(&db2->base);
	frame();
	type = imp_recv(&id2, &seq2, &nfd, NULL);
	imp_answer(seq2, id2, VGF_FULL);
	settle();
	wlr_scene_node_set_position(&sb2->node, 5, 5);
	frame();
	n = scr_drain(t, 64, &last);
	check(type == VGF_IMPORT && id2 == 3 &&
	    imp_recv(&id, &seq, &nfd, NULL) == 0 &&
	    has(t, n, BUS_MSG_SRC_ADD) == 0 && has(t, n, BUS_MSG_SCENE) == 0,
	    "a refused IMPORT: its item stays out, moved or not; asked no "
	    "more");
	wlr_scene_node_destroy(&sb2->node);
	(void)imp_recv(&id, &seq, &nfd, NULL);

	/* A buffer of pixels: its dumb copy, imported. */
	if (card) {
		struct pbuf	*pb = pbuf_new(40, 20, 0xff00ff00);

		settle();
		sb2 = wlr_scene_buffer_create(desktop_tree, &pb->base);
		wlr_buffer_drop(&pb->base);
		frame();
		type = imp_recv(&id2, &seq2, &nfd, &size);
		imp_answer(seq2, id2, VGF_OK);
		n = scr_drain(t, 64, &last);
		{
			uint32_t	*px;
			uint64_t	 pitch = last.u.src_add.stride[0];

			px = type == VGF_IMPORT && last.hdr.type ==
			    BUS_MSG_SRC_ADD ? mmap(NULL, (size_t)size,
			    PROT_READ, MAP_SHARED, imp_keep, 0) : MAP_FAILED;
			check(type == VGF_IMPORT && nfd == 1 &&
			    size >= 40 * 20 * 4 && px != MAP_FAILED &&
			    pitch >= 160 && px[0] == 0xff00ff00 &&
			    px[(19 * pitch + 39 * 4) / 4] == 0xff00ff00 &&
			    last.u.src_add.format == BUS_BUF_ARGB8888,
			    "a buffer of pixels: its dumb copy, its pixels "
			    "at its pitch, imported and named");
			if (px != MAP_FAILED)
				(void)munmap(px, (size_t)size);
		}
		wlr_scene_node_destroy(&sb2->node);
		(void)imp_recv(&id, &seq, &nfd, NULL);
	}

	/* What the screen may not send: a BUF_FRAME with none in flight. */
	settle();
	scr_send(&m);
	check(link_up(2) == 0, "a BUF_FRAME with no SCENE in flight closes "
	    "the link; a new start brings it up again");
	db = dbuf_new(16, 16);
	sb = wlr_scene_buffer_create(desktop_tree, &db->base);
	wlr_buffer_drop(&db->base);
	frame();
	type = imp_recv(&id, &seq, &nfd, NULL);
	check(type == VGF_IMPORT && id == 1,
	    "a new start's ids start over at 1");
	imp_answer(seq + 7, id, VGF_OK);
	n = scr_drain(t, 64, NULL);
	check(scr.fd >= 0 && bus_conn_recv_nb(&scr, &m) == -1,
	    "a reply to no IMPORT closes the link");
	wlr_scene_node_destroy(&sb->node);
	wlr_scene_node_destroy(&r->node);
}

int
main(int argc, char **argv)
{
	struct wlr_backend	*hb;
	struct wlr_renderer	*rd;
	struct wlr_allocator	*al;
	struct wlr_output_state	 st;
	struct wlr_scene	*sc;
	struct wlr_backend	 fake;
	int			 card = argc > 1 && strcmp(argv[1], "-c") == 0;

	wlr_log_init(WLR_SILENT, NULL);
	memset(&scr, 0, sizeof(scr));
	scr.fd = -1;
	if ((wl_dpy = wl_display_create()) == NULL ||
	    (hb = wlr_headless_backend_create(
	    wl_display_get_event_loop(wl_dpy))) == NULL ||
	    (rd = wlr_pixman_renderer_create()) == NULL ||
	    (al = wlr_allocator_autocreate(hb, rd)) == NULL ||
	    (out = wlr_headless_add_output(hb, 200, 160)) == NULL ||
	    !wlr_output_init_render(out, al, rd) || !wlr_backend_start(hb)) {
		printf("no headless output here\n");
		return (1);
	}
	loop = wl_display_get_event_loop(wl_dpy);
	wlr_output_state_init(&st);
	wlr_output_state_set_enabled(&st, true);
	if (!wlr_output_commit_state(out, &st))
		errx(1, "the output");
	wlr_output_state_finish(&st);
	output_layout = wlr_output_layout_create(wl_dpy);
	(void)wlr_output_layout_add_auto(output_layout, out);
	sc = wlr_scene_create();
	desktop_tree = wlr_scene_tree_create(&sc->tree);
	/* The KMS device: the host's i915 card, opened only with -c. */
	if (card && ((kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC)) <
	    0 || drmIsMaster(kms_fd))) {
		printf("  SKIP: card0 not open, or this would be its master\n");
		if (kms_fd >= 0)
			(void)close(kms_fd);
		kms_fd = -1;
		card = 0;
	}
	wlr_backend_init(&fake, &fake_backend_impl);
	backend = &fake;
	test_link(card);
	screen_close(NULL);
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures != 0);
}
