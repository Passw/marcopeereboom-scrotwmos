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
 * doc/design-gfx-all-vm.md, decisions 4, 5, 7 and 10), the real code
 * against a fake screen on its bus, a fake vmm-gfx on its import and
 * frame channels, and a fake output whose primary plane offers LINEAR
 * and X tiling, whose tests the test refuses at will, and whose flips
 * the test makes.  The screen's frames are i915 buffers dom0's own
 * fbuf_make makes on this box's render node; with none, those legs
 * skip.
 *
 * The sources: the three ends and the handshake make the link;
 * an output's epoch comes first, with the plane's modifiers; a session's
 * dma-buf (a udmabuf) is imported, IMPORT with the buffer and its size,
 * and named by SRC_ADD only once vmm-gfx holds it; one SCENE in flight;
 * nothing changed, no SCENE; a buffer gone, SRC_DROP and DROP; gone
 * while its IMPORT is out, its DROP at the reply; a refused IMPORT keeps
 * its item out.
 *
 * The frames: a BUF_ADD with its buffer, or by resource id
 * EXPORTed by vmm-gfx, passes fbuf_check; its BUF_FRAME, ready, is
 * committed at once, its modifier's first commit tested, the wait a
 * timeline point already signaled; a frame shown while a flip is
 * pending waits for the flip; the buffer the flip left is released; no
 * SCENE while dom0's frame is up, and the last frame committed again
 * after; a modifier the plane refuses is left out of a new epoch, and
 * with LINEAR refused the screen has ended for the output.
 *
 * The modesets: with the screen's frame on the output a
 * modeset is held, the scene draws it, and it goes once that frame has
 * flipped; another mode is a new epoch, the last one's frames not
 * shown, and with no frame in a second the scene draws the output.
 *
 * Decision 17: a given buffer over the output whole, alone, is
 * committed by dom0 with no SCENE; one moved, or not given, is in the
 * SCENE; one whose modifier the plane refuses, from then on too.  A
 * frame
 * that fails fbuf_check, a BUF_FRAME with no SCENE in flight and a
 * reply to no IMPORT each close the link; a BUF_FRAME of no buffer held
 * is dropped; a new start's ids start over.  A window's new buffer: no
 * SCENE without it while its IMPORT is out, then one with it whole; an
 * IMPORT unanswered in a second ends the screen.  A buffer of pixels is
 * copied into a dumb buffer of dom0's: on the host's i915 card only
 * with -c, which opens it.
 */

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>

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
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#include "bin/swm-wl/wl_fbuf.h"
#include "bin/swm-wl/wl_screen.h"
#include "lib/libsession/privsep.h"
#include "lib/libbus/bus_conn.h"
#include "vmm/vgpu_frame.h"
#include "tally.h"

/* What wl_screen.c needs of swm-wl. */
struct wl_display	*wl_dpy;
struct wlr_backend	*backend;
struct wlr_output_layout *output_layout;
struct wlr_scene_tree	*desktop_tree;
static int		 dom0_up;	/* the lock, a band, a panel */

bool
dom0_frame_up(struct wlr_output *o)
{
	(void)o;
	return (dom0_up != 0);
}

/*
 * The session a buffer node is: the test's one named node.  A call with
 * a node already destroyed is counted: swm-wl's would read freed memory.
 */
static struct wlr_scene_buffer	*named_sb, *gone_sb;
static int			 gone_calls;

const char *
screen_node_session(struct wlr_scene_buffer *sb)
{
	if (sb != NULL && sb == gone_sb)
		gone_calls++;
	return (sb != NULL && sb == named_sb ? "work" : NULL);
}

/* The monitor told: the last names, how many times. */
static int	told_n = -1, told_calls;
static char	told_name[64];

void
privsep_async_screen_scene(const char *const *names, size_t n,
    privsep_done_fn done, void *arg)
{
	told_calls++;
	told_n = (int)n;
	(void)snprintf(told_name, sizeof(told_name), "%s", n > 0 ? names[0] :
	    "");
	done(0, "", arg);	/* the monitor's answer, at once */
}

int
privsep_async_pending(privsep_done_fn done)
{
	(void)done;
	return (0);
}

/* The sessions told the screen's drawing changed: how many times. */
static int	offer_calls;

void
session_bus_offer_changed(void)
{
	offer_calls++;
}

/* Step 2's allow list: the one buffer the test says dom0 gave. */
static struct wlr_buffer	*given;

const struct bus_session *
bus_buffer_given(struct wlr_buffer *b)
{
	return (b != NULL && b == given ? (const struct bus_session *)1 :
	    NULL);
}


/* --- A backend that is only a DRM device's descriptor -------------------- */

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

static struct wlr_backend	fake;

/* --- An output whose plane, tests and flips are the test's --------------- */

static struct wlr_output	 fo, fo2;
static struct wlr_drm_format_set fo_formats;
static uint64_t			 fo_refuse[2] = { DRM_FORMAT_MOD_INVALID,
    DRM_FORMAT_MOD_INVALID };	/* modifiers its test fails */
static int			 fo_tests, fo_commits, fo_waited;
static int			 fo_bare;	/* commits with no buffer */
static struct wlr_buffer	*fo_committed, *fo_shown;

static int
fo_refused(const struct wlr_output_state *st)
{
	struct wlr_dmabuf_attributes	a;

	return ((st->committed & WLR_OUTPUT_STATE_BUFFER) &&
	    st->buffer != NULL && wlr_buffer_get_dmabuf(st->buffer, &a) &&
	    (a.modifier == fo_refuse[0] || a.modifier == fo_refuse[1]));
}

static bool
fo_test(struct wlr_output *o, const struct wlr_output_state *st)
{
	(void)o;
	if (st->committed & WLR_OUTPUT_STATE_BUFFER)
		fo_tests++;
	return (!fo_refused(st));
}

static bool
fo_commit(struct wlr_output *o, const struct wlr_output_state *st)
{
	bool	signaled = false;

	(void)o;
	if (fo_refused(st))
		return (false);
	if (!(st->committed & WLR_OUTPUT_STATE_BUFFER) || st->buffer == NULL) {
		fo_bare++;
		return (true);
	}
	fo_commits++;
	/* The wait: a point of dom0's own, signaled before the commit. */
	if (st->wait_timeline != NULL &&
	    wlr_drm_syncobj_timeline_check(st->wait_timeline, st->wait_point,
	    0, &signaled) && signaled)
		fo_waited++;
	if (fo_committed != NULL)
		wlr_buffer_unlock(fo_committed);
	fo_committed = wlr_buffer_lock(st->buffer);
	return (true);
}

static const struct wlr_drm_format_set *
fo_primary(struct wlr_output *o, uint32_t caps)
{
	(void)o;
	return ((caps & WLR_BUFFER_CAP_DMABUF) ? &fo_formats : NULL);
}

static const struct wlr_output_impl fo_impl = {
	.test = fo_test,
	.commit = fo_commit,
	.get_primary_formats = fo_primary,
};

/* The flip: what was committed is shown, what was shown let go. */
static void
fo_flip(void)
{
	if (fo_shown != NULL && fo_shown != fo_committed) {
		wlr_buffer_unlock(fo_shown);
		fo_shown = NULL;
	}
	if (fo_shown == NULL && fo_committed != NULL)
		fo_shown = wlr_buffer_lock(fo_committed);
	wlr_output_send_frame(&fo);
}

/* The dma-buf a buffer is, by its inode; 0 none. */
static ino_t
buf_ino(struct wlr_buffer *b)
{
	struct wlr_dmabuf_attributes	a;
	struct stat			st;

	if (b == NULL || !wlr_buffer_get_dmabuf(b, &a) ||
	    fstat(a.fd[0], &st) != 0)
		return (0);
	return (st.st_ino);
}

static ino_t
fd_ino(int fd)
{
	struct stat	st;

	return (fstat(fd, &st) == 0 ? st.st_ino : 0);
}

/* --- Session buffers: a udmabuf's, and one of pixels --------------------- */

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

/* A udmabuf of len bytes: its fd, or -1 with no /dev/udmabuf. */
static int
udmabuf(size_t len)
{
	struct udmabuf_create	uc;
	int			dev, mfd, fd;

	len = (len + 4095) & ~(size_t)4095;
	if ((dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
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
	return (fd);
}

static struct dbuf *
dbuf_new(int w, int h)
{
	struct dbuf	*b;
	int		 fd;

	if ((fd = udmabuf((size_t)w * (size_t)h * 4)) < 0 ||
	    (b = calloc(1, sizeof(*b))) == NULL)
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

static struct bus_conn		 scr;		/* the fake screen */
static int			 imp_fd = -1;	/* the fake vmm-gfx's */
static int			 frame_fd = -1;
static struct wl_event_loop	*loop;
static int			 inflight;	/* a SCENE not framed */
static uint64_t			 epoch;		/* the output's last */
static uint64_t			 nmods;		/* its modifiers' count */
static uint64_t			 serial;	/* the screen's last */
static int			 render = -1;	/* i915's render node */

static void
pump(void)
{
	int	i;

	for (i = 0; i < 4; i++)
		(void)wl_event_loop_dispatch(loop, 10);
}

/*
 * Every message waiting: the types in t, the count, their fds closed; a
 * SCREEN_OUTPUT's epoch kept, a SCENE marks one in flight.
 */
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
		if (m.hdr.type == BUS_MSG_SCREEN_OUTPUT) {
			epoch = m.u.screen_output.epoch;
			nmods = m.u.screen_output.n;
			inflight = 0;
		}
		if (last != NULL)
			*last = m;
		pump();
	}
	return (n);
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
scr_send(struct bus_msg *m, int fd)
{
	if (bus_conn_send_fd(&scr, m, fd) != 0)
		errx(1, "the fake screen's send");
	pump();
}

/* An i915 buffer of the output's size in m's layout: its fd, or -1. */
static int
frame_buf(uint64_t m, struct bus_buf_add *ba)
{
	struct fbuf_layout	l;
	int			fd;

	if (render < 0 || fbuf_layout_of(200, 160, m, &l) != 0 ||
	    (fd = fbuf_make(render, &l)) < 0)
		return (-1);
	memset(ba, 0, sizeof(*ba));
	ba->epoch = epoch;
	ba->serial = ++serial;
	ba->width = 200;
	ba->height = 160;
	ba->format = BUS_BUF_XRGB8888;
	ba->modifier = m;
	ba->planes = 1;
	ba->stride[0] = l.stride[0];
	return (fd);
}

/* BUF_ADD of an i915 buffer in m's layout, beside it: its serial. */
static uint64_t
scr_add(uint64_t m, int *keep)
{
	struct bus_msg	msg;
	int		fd;

	memset(&msg, 0, sizeof(msg));
	if ((fd = frame_buf(m, &msg.u.buf_add)) < 0)
		return (0);
	msg.hdr.type = BUS_MSG_BUF_ADD;
	msg.hdr.len = sizeof(msg.u.buf_add);
	scr_send(&msg, fd);
	if (keep != NULL)
		*keep = fd;
	else
		(void)close(fd);
	return (msg.u.buf_add.serial);
}

static void
scr_frame(uint64_t s)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_FRAME;
	m.hdr.len = sizeof(m.u.buf_frame);
	m.u.buf_frame.serial = s;
	inflight = 0;
	scr_send(&m, -1);
}

static uint64_t	held;	/* a serial of the epoch the screen frames on */

/* The screen frames the SCENE in flight, if one is, on a held serial. */
static void
settle(void)
{
	uint64_t	t[8];

	(void)scr_drain(t, 8, NULL);
	if (!inflight || held == 0)
		return;
	scr_frame(held);
	if (fo.frame_pending)
		fo_flip();
	(void)scr_drain(t, 8, NULL);
}

static int	imp_keep = -1;	/* the last IMPORT's buffer, kept */

/* vmm-gfx's next message on fd: its type, *id, *seq, *nfd; 0 none. */
static uint32_t
vg_recv(int fd, uint32_t *id, uint64_t *seq, int *nfd, uint64_t *size)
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
	struct vgf_export ex;
	ssize_t		 n;
	uint32_t	 type;
	int		 rfd, k;

	pump();
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	*nfd = 0;
	if ((n = recvmsg(fd, &mh, MSG_DONTWAIT)) <= 0)
		return (0);
	for (c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c))
		for (k = 0; (size_t)k < (c->cmsg_len - CMSG_LEN(0)) /
		    sizeof(int); k++) {
			memcpy(&rfd, CMSG_DATA(c) + k * sizeof(int),
			    sizeof(int));
			if (size != NULL && *nfd == 0)
				*size = (uint64_t)lseek(rfd, 0, SEEK_END);
			if (*nfd == 0) {
				if (imp_keep >= 0)
					(void)close(imp_keep);
				imp_keep = rfd;
			} else
				(void)close(rfd);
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
	} else if (type == VGF_EXPORT) {
		memcpy(&ex, buf, sizeof(ex));
		*id = ex.res;
		*seq = ex.hdr.seq;
	}
	return (type);
}

static uint32_t
imp_recv(uint32_t *id, uint64_t *seq, int *nfd, uint64_t *size)
{
	return (vg_recv(imp_fd, id, seq, nfd, size));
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

/* EXPORT_REPLY OK with buf beside it. */
static void
export_answer(uint64_t seq, uint32_t res, int buf)
{
	struct vgf_export_reply	 r;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*c;
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}			 cm;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_EXPORT_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = VGF_OK;
	r.res = res;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	c = CMSG_FIRSTHDR(&mh);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &buf, sizeof(int));
	if (sendmsg(frame_fd, &mh, 0) != (ssize_t)sizeof(r))
		err(1, "the fake vmm-gfx's export reply");
	pump();
}

/*
 * Three ends of start gen, the VMM's prologue first on the bus when pro
 * (vmm/main.c's fb_announce: SHM_CREATE and its memfd, on a sequence of
 * its own), and the handshake: the link up, 0.
 */
static int
link_open(uint64_t gen, int pro)
{
	struct bus_conn	vmm;
	struct bus_msg	m;
	int		bus[2], imp[2], frm[2], mfd;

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
	inflight = 0;
	held = 0;
	if (pro) {
		if ((mfd = memfd_create("fb", MFD_CLOEXEC)) < 0 ||
		    ftruncate(mfd, 4096) != 0)
			err(1, "the fake VMM's window");
		memset(&m, 0, sizeof(m));
		m.hdr.type = BUS_MSG_SHM_CREATE;
		m.hdr.len = sizeof(m.u.shm_create);
		m.u.shm_create.shm_id = 1;
		m.u.shm_create.size = 4096;
		bus_conn_init(&vmm, bus[1], BUS_ROLE_SESSION);
		if (bus_conn_send_fd(&vmm, &m, mfd) != 0)
			err(1, "the fake VMM's prologue");
		(void)close(mfd);
	}
	screen_end(gen, 1, bus[0]);
	screen_end(gen, 2, frm[0]);
	screen_end(gen, 3, imp[0]);
	bus_conn_init(&scr, bus[1], BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&scr) != 0)
		return (-1);
	pump();
	return (bus_conn_set_nonblock(&scr));
}

static int
link_up(uint64_t gen)
{
	return (link_open(gen, 1));
}

/* The second output is static: its destroy frees nothing. */
static void
fo2_destroy(struct wlr_output *o)
{
	(void)o;
}

static const struct wlr_output_impl fo2_impl = {
	.destroy = fo2_destroy,
	.test = fo_test,
	.commit = fo_commit,
	.get_primary_formats = fo_primary,
};

/* A second output, right of the first, on the same fake backend. */
static void
fo2_add(void)
{
	struct wlr_output_state	st;

	wlr_output_state_init(&st);
	wlr_output_state_set_enabled(&st, true);
	wlr_output_state_set_custom_mode(&st, 200, 160, 60000);
	wlr_output_init(&fo2, backend, &fo2_impl, wl_display_get_event_loop(
	    wl_dpy), &st);
	wlr_output_state_finish(&st);
	wlr_output_set_name(&fo2, "FAKE-2");
	(void)wlr_output_layout_add_auto(output_layout, &fo2);
}

/* The output's next frame, as main.c's handler takes it. */
static void
frame(void)
{
	screen_frame(&fo);
	if (screen_shows(&fo))
		screen_flip(&fo, false);
	pump();
}

static void
test_sources(int card)
{
	struct wlr_scene_rect	*r;
	struct wlr_scene_buffer	*sb, *sb2;
	struct dbuf		*db, *db2;
	struct bus_msg		 last;
	uint64_t		 t[64], seq, seq2, size;
	uint32_t		 id, id2, type;
	int			 n, nfd;
	float			 red[4] = { 1, 0, 0, 1 };

	tally_check(link_up(1) == 0,
	    "the three ends and the handshake: the link");
	r = wlr_scene_rect_create(desktop_tree, 50, 40, red);
	frame();
	n = scr_drain(t, 64, &last);
	tally_check(n == 3 && t[0] == BUS_MSG_SCREEN_OUTPUT && nmods == 2 &&
	    t[1] == BUS_MSG_SCENE_ITEMS && t[2] == BUS_MSG_SCENE &&
	    last.u.scene.items == 1 && last.u.scene.n == 0,
	    "the output's epoch first, the plane's two modifiers; then its "
	    "first SCENE, whole");
	held = scr_add(DRM_FORMAT_MOD_LINEAR, NULL);
	if (held == 0)
		printf("  SKIP: no i915 render node: frames are not drawn\n");
	if ((db = dbuf_new(64, 48)) == NULL) {
		printf("  SKIP: no /dev/udmabuf here: the source legs\n");
		wlr_scene_node_destroy(&r->node);
		return;
	}
	sb = wlr_scene_buffer_create(desktop_tree, &db->base);
	wlr_buffer_drop(&db->base);
	wlr_scene_node_set_position(&sb->node, 100, 60);
	frame();
	tally_check(scr_drain(t, 64, NULL) == 0,
	    "one SCENE in flight: the next waits for its BUF_FRAME");
	if (held == 0)
		goto out;
	settle();
	frame();
	type = imp_recv(&id, &seq, &nfd, &size);
	tally_check(type == VGF_IMPORT && id == 1 && nfd == 1 &&
	    size >= 64 * 48 * 4,
	    "a session's dma-buf: IMPORT, id 1, the buffer beside it, its "
	    "size");
	tally_check(scr_drain(t, 64, NULL) == 0,
	    "its item out until vmm-gfx holds it: nothing else changed, "
	    "no SCENE");
	imp_answer(seq, id, VGF_OK);
	n = scr_drain(t, 64, &last);
	tally_check(n == 1 && last.hdr.type == BUS_MSG_SRC_ADD &&
	    last.u.src_add.id == 1 && last.u.src_add.kind == BUS_SRC_IMPORT &&
	    last.u.src_add.width == 64 && last.u.src_add.size == size,
	    "held: SRC_ADD by id, an import, no descriptor");
	named_sb = sb;
	told_calls = 0;
	frame();
	n = scr_drain(t, 64, &last);
	tally_check(n == 2 && last.u.scene.items == 2 && last.u.scene.n == 1 &&
	    last.u.scene.damage[0].x == 100 && last.u.scene.damage[0].w == 65,
	    "then in the SCENE, its buffer's damage whole: its box and a "
	    "pixel");
	tally_check(told_calls == 1 && told_n == 1 && strcmp(told_name,
	    "work") == 0,
	    "the monitor told the session whose source the SCENE holds");
	settle();
	frame();
	tally_check(scr_drain(t, 64, NULL) == 0 && told_calls == 1,
	    "nothing changed: no SCENE, the monitor not told again");

	/*
	 * The buffer gone, then another output's first SCENE: the first
	 * output's last SCENE still held the node, which is never read
	 * again (on a Rocket Lake desktop, the end's windows destroyed, it crashed swm-wl).
	 */
	wlr_scene_node_destroy(&sb->node);
	gone_sb = sb;
	gone_calls = 0;
	fo2_add();
	screen_frame(&fo2);
	tally_check(gone_calls == 0, "another output's SCENE after a buffer is "
	    "gone: no node of the last SCENE read");
	wlr_output_destroy(&fo2);
	gone_sb = NULL;
	n = scr_drain(t, 64, NULL);
	type = imp_recv(&id2, &seq2, &nfd, NULL);
	tally_check(has(t, n, BUS_MSG_SRC_DROP) == 1 && type == VGF_DROP &&
	    id2 == 1 && nfd == 0, "a buffer gone: SRC_DROP and DROP");
	named_sb = NULL;

	frame();
	tally_check(told_calls == 2 && told_n == 0,
	    "its SCENE without it: the monitor told no session");
	settle();
	db2 = dbuf_new(32, 32);
	sb2 = wlr_scene_buffer_create(desktop_tree, &db2->base);
	wlr_buffer_drop(&db2->base);
	frame();
	type = imp_recv(&id2, &seq2, &nfd, NULL);
	wlr_scene_node_destroy(&sb2->node);
	tally_check(type == VGF_IMPORT && id2 == 2 &&
	    imp_recv(&id, &seq, &nfd, NULL) == 0,
	    "a buffer gone while its IMPORT is out: no DROP yet");
	imp_answer(seq2, id2, VGF_OK);
	type = imp_recv(&id, &seq, &nfd, NULL);
	n = scr_drain(t, 64, NULL);
	tally_check(type == VGF_DROP && id == 2 && has(t, n,
	    BUS_MSG_SRC_ADD) == 0,
	    "its DROP at the reply, and no SRC_ADD");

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
	tally_check(type == VGF_IMPORT && id2 == 3 &&
	    imp_recv(&id, &seq, &nfd, NULL) == 0 &&
	    has(t, n, BUS_MSG_SRC_ADD) == 0 && has(t, n, BUS_MSG_SCENE) == 0,
	    "a refused IMPORT: its item stays out, moved or not; asked no "
	    "more");
	wlr_scene_node_destroy(&sb2->node);
	(void)imp_recv(&id, &seq, &nfd, NULL);

	if (card) {
		struct pbuf	*pb = pbuf_new(40, 20, 0xff00ff00);
		uint32_t	*px;
		uint64_t	 pitch;

		settle();
		/* Held, as a session's window holds its own. */
		sb2 = wlr_scene_buffer_create(desktop_tree, &pb->base);
		frame();
		type = imp_recv(&id2, &seq2, &nfd, &size);
		imp_answer(seq2, id2, VGF_OK);
		n = scr_drain(t, 64, &last);
		pitch = last.u.src_add.stride[0];
		px = type == VGF_IMPORT && last.hdr.type == BUS_MSG_SRC_ADD ?
		    mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, imp_keep,
		    0) : MAP_FAILED;
		tally_check(type == VGF_IMPORT && nfd == 1 &&
		    size >= 40 * 20 * 4 &&
		    px != MAP_FAILED && pitch >= 160 && px[0] == 0xff00ff00 &&
		    px[(19 * pitch + 39 * 4) / 4] == 0xff00ff00 &&
		    last.u.src_add.format == BUS_BUF_ARGB8888,
		    "a buffer of pixels: its dumb copy, its pixels at its "
		    "pitch, imported and named");
		/*
		 * A frame drawn in the same buffer: the copy follows.  The
		 * SCENE at the IMPORT's reply first, whole.
		 */
		frame();
		settle();
		wlr_scene_node_set_position(&sb2->node, 1, 1);
		frame();
		settle();
		pb->px[0] = 0xff0000ff;
		screen_redrawn(sb2, &pb->base);
		frame();
		(void)scr_drain(t, 64, NULL);
		tally_check(px != MAP_FAILED && px[0] == 0xff0000ff,
		    "a frame in the same buffer: its dumb copy has it");
		if (px != MAP_FAILED)
			(void)munmap(px, (size_t)size);
		wlr_scene_node_destroy(&sb2->node);
		wlr_buffer_drop(&pb->base);
	}
out:
	wlr_scene_node_destroy(&r->node);
	settle();
}

static void
test_frames(void)
{
	struct wlr_scene_rect	*r;
	struct bus_msg		 m, last;
	uint64_t		 t[64], s1, s2, s3, seq, mod[8];
	uint32_t		 res, type;
	int			 n, nfd, k1 = -1, k2 = -1, buf, calls;
	float			 red[4] = { 1, 0, 0, 1 };

	if (render < 0) {
		printf("  SKIP: no i915 render node: the frame legs\n");
		return;
	}
	tally_check(link_up(2) == 0, "a new start: the link again");
	r = wlr_scene_rect_create(desktop_tree, 50, 40, red);
	frame();
	(void)scr_drain(t, 64, NULL);
	if (fo.frame_pending)
		fo_flip();
	fo_tests = fo_commits = fo_waited = 0;
	calls = offer_calls;
	tally_check(!screen_draws(), "up, no frame yet: the sessions copy "
	    "(decision 19)");

	/* The first frame: tested, committed at once, its wait signaled. */
	s1 = scr_add(DRM_FORMAT_MOD_LINEAR, &k1);
	tally_check(screen_draws() && offer_calls == calls + 1,
	    "its first BUF_ADD: it draws, the sessions told once");
	tally_check(screen_modifiers(mod, 8) == 2 && mod[0] ==
	    DRM_FORMAT_MOD_LINEAR && mod[1] == I915_FORMAT_MOD_X_TILED,
	    "the sessions' modifiers: the output's, LINEAR and X");
	scr_frame(s1);
	tally_check(fo_tests == 1 && fo_commits == 1 &&
	    buf_ino(fo_committed) == fd_ino(k1) && screen_shows(&fo),
	    "a frame, ready, committed at once, its modifier's first "
	    "commit tested");
	tally_check(fo_waited == 1, "its wait: a point of dom0's own timeline, "
	    "signaled before the commit");

	/* Shown while the flip is pending: latched, committed at the flip. */
	wlr_scene_rect_set_size(r, 60, 40);
	frame();
	(void)scr_drain(t, 64, NULL);
	s2 = scr_add(DRM_FORMAT_MOD_LINEAR, &k2);
	scr_frame(s2);
	tally_check(fo_commits == 1,
	    "a frame shown while a flip is pending waits");
	fo_flip();
	screen_flip(&fo, false);
	pump();
	tally_check(fo_commits == 2 && fo_tests == 1 &&
	    buf_ino(fo_committed) == fd_ino(k2),
	    "at the flip it is committed, the modifier not tested again");
	fo_flip();
	n = scr_drain(t, 64, &last);
	tally_check(has(t, n, BUS_MSG_BUF_RELEASE) == 1 &&
	    last.u.buf_release.serial[0] == s1,
	    "the buffer the flip left is released");

	/*
	 * The cursor moved, no new frame: the output committed with no
	 * buffer, its plane moved, the frame kept; idle, nothing at all.
	 */
	fo_bare = 0;
	screen_flip(&fo, false);
	tally_check(fo_bare == 0 && fo_commits == 2,
	    "no new frame, nothing wanted: no commit");
	wlr_output_update_needs_frame(&fo);
	screen_flip(&fo, false);
	tally_check(fo_bare == 1 && fo_commits == 2 &&
	    buf_ino(fo_committed) == fd_ino(k2) && screen_shows(&fo),
	    "the cursor moved, no new frame: a commit with no buffer, "
	    "the screen's frame kept on");
	fo_flip();	/* that commit's flip, as DRM sends one */

	/* dom0's frame up: no SCENE; down: the last frame again. */
	dom0_up = 1;
	wlr_scene_rect_set_size(r, 70, 40);
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(n == 0 && !screen_shows(&fo),
	    "dom0's frame up: no SCENE, the screen's frame not shown");
	dom0_up = 0;
	screen_flip(&fo, true);
	tally_check(fo_commits == 3 && buf_ino(fo_committed) == fd_ino(k2),
	    "dom0's frame down: the last frame committed again");
	fo_flip();
	frame();
	(void)scr_drain(t, 64, NULL);

	/* A modifier the plane refuses: a new epoch without it. */
	fo_refuse[0] = I915_FORMAT_MOD_X_TILED;
	s3 = scr_add(I915_FORMAT_MOD_X_TILED, NULL);
	scr_frame(s3);
	tally_check(fo_commits == 3 && fo_tests == 2,
	    "a modifier whose test fails: not committed");
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(has(t, n, BUS_MSG_SCREEN_OUTPUT) == 1 && nmods == 1,
	    "a new epoch, without it: LINEAR alone");

	/* A frame by resource id: EXPORTed by vmm-gfx. */
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_ADD;
	m.hdr.len = sizeof(m.u.buf_add);
	if ((buf = frame_buf(DRM_FORMAT_MOD_LINEAR, &m.u.buf_add)) < 0)
		errx(1, "a frame buffer");
	m.u.buf_add.res = 77;
	scr_send(&m, -1);
	type = vg_recv(frame_fd, &res, &seq, &nfd, NULL);
	tally_check(type == VGF_EXPORT && res == 77,
	    "a BUF_ADD by resource id: its EXPORT");
	export_answer(seq, res, buf);
	(void)close(buf);
	scr_frame(m.u.buf_add.serial);
	if (fo.frame_pending)
		fo_flip();
	screen_flip(&fo, false);
	tally_check(fo_commits == 4, "its buffer, from vmm-gfx, committed");
	fo_flip();

	/* LINEAR refused too: the screen has ended for the output. */
	fo_refuse[1] = DRM_FORMAT_MOD_LINEAR;
	wlr_scene_rect_set_size(r, 75, 40);
	frame();
	(void)scr_drain(t, 64, NULL);
	s3 = scr_add(DRM_FORMAT_MOD_LINEAR, NULL);
	scr_frame(s3);
	wlr_scene_rect_set_size(r, 80, 40);
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(!screen_shows(&fo) && has(t, n, BUS_MSG_SCENE) == 0,
	    "LINEAR refused too: the scene draws the output, no SCENE");
	tally_check(!screen_draws() && offer_calls == calls + 2,
	    "ended for the output: every session copies, told once");
	fo_refuse[0] = fo_refuse[1] = DRM_FORMAT_MOD_INVALID;
	wlr_scene_node_destroy(&r->node);
	(void)close(k1);
	(void)close(k2);
}

/* The fake output to w by h, at once. */
static void
fo_mode(int w, int h)
{
	struct wlr_output_state	st;

	wlr_output_state_init(&st);
	wlr_output_state_set_custom_mode(&st, w, h, 60000);
	if (!wlr_output_commit_state(&fo, &st))
		errx(1, "the fake output's mode");
	wlr_output_state_finish(&st);
}

/*
 * Before a modeset, dom0's frame first; an epoch of another mode
 * drops the frames of the last; its first frame within a second, or the
 * scene draws the output.
 */
static void
test_modeset(void)
{
	struct wlr_scene_rect	*r;
	struct dbuf		*db;
	struct wlr_output_state	 st;
	uint64_t		 t[64], s1;
	int			 n, i, held1, held2;
	float			 red[4] = { 1, 0, 0, 1 };

	if (render < 0 || (db = dbuf_new(200, 160)) == NULL) {
		printf("  SKIP: no i915 render node or udmabuf: the modeset "
		    "legs\n");
		return;
	}
	tally_check(link_up(6) == 0, "a new start");
	r = wlr_scene_rect_create(desktop_tree, 50, 40, red);
	frame();
	(void)scr_drain(t, 64, NULL);
	if (fo.frame_pending)
		fo_flip();
	s1 = scr_add(DRM_FORMAT_MOD_LINEAR, NULL);
	scr_frame(s1);
	fo_flip();
	tally_check(screen_shows(&fo) && screen_hold_modeset(&fo),
	    "the screen's frame on the output: a modeset is held");
	tally_check(!screen_shows(&fo), "held: the scene draws the output");
	/* The scene's frame, as main.c commits it. */
	wlr_output_state_init(&st);
	wlr_output_state_set_buffer(&st, &db->base);
	(void)wlr_output_commit_state(&fo, &st);
	wlr_output_state_finish(&st);
	screen_scene_drew(&fo);
	held1 = screen_hold_modeset(&fo);
	fo_flip();
	held2 = screen_hold_modeset(&fo);
	tally_check(held1 && !held2,
	    "dom0's frame committed: held till its flip, then the modeset");
	wlr_buffer_drop(&db->base);
	tally_check(!screen_hold_modeset(&fo),
	    "the scene's frame on the output: a modeset at once");

	/* A mode change: a new epoch, the last epoch's frames dropped. */
	fo_mode(240, 160);
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(has(t, n, BUS_MSG_SCREEN_OUTPUT) == 1 && !screen_shows(&fo),
	    "another mode: a new epoch, its last frames not shown");
	/* No frame within a second: the scene draws it, no more SCENEs. */
	for (i = 0; i < 40; i++)
		pump();
	wlr_scene_rect_set_size(r, 60, 40);
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(!screen_shows(&fo) && has(t, n, BUS_MSG_SCENE) == 0,
	    "no frame in a second of its epoch: the scene draws the output");
	fo_mode(200, 160);
	wlr_scene_node_destroy(&r->node);
}

/* A session's buffer of the output's size, i915's, in m's layout. */
static struct dbuf *
gbuf_new(uint64_t m)
{
	struct bus_buf_add	 ba;
	struct dbuf		*b;
	int			 fd;

	if ((fd = frame_buf(m, &ba)) < 0 || (b = calloc(1, sizeof(*b))) ==
	    NULL)
		return (NULL);
	b->fd = fd;
	wlr_buffer_init(&b->base, &dbuf_impl, 200, 160);
	return (b);
}

/*
 * Decision 17: a given buffer that covers the output whole, alone,
 * is committed by dom0 itself and no SCENE goes; one not given, or not
 * whole, goes in the SCENE; a modifier the plane refuses is the screen's
 * to draw from then on.
 */
static void
test_direct(void)
{
	struct wlr_scene_buffer	*sb;
	struct dbuf		*gb;
	uint64_t		 t[64], seq, s1;
	uint32_t		 id;
	int			 n, nfd, c0;

	(void)c0;
	if (render < 0 || (gb = gbuf_new(DRM_FORMAT_MOD_LINEAR)) == NULL) {
		printf("  SKIP: no i915 render node: the given buffer legs\n");
		return;
	}
	tally_check(link_up(7) == 0, "a new start");
	frame();
	(void)scr_drain(t, 64, NULL);
	held = s1 = scr_add(DRM_FORMAT_MOD_LINEAR, NULL);
	settle();
	given = &gb->base;
	sb = wlr_scene_buffer_create(desktop_tree, &gb->base);
	frame();
	if (imp_recv(&id, &seq, &nfd, NULL) == VGF_IMPORT)
		imp_answer(seq, id, VGF_OK);
	(void)scr_drain(t, 64, NULL);
	if (fo.frame_pending)
		fo_flip();
	c0 = fo_commits;
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(has(t, n, BUS_MSG_SCENE) == 0 && fo_commits == c0 + 1 &&
	    buf_ino(fo_committed) == fd_ino(gb->fd) && screen_shows(&fo),
	    "a given buffer over the output whole: committed by dom0, no "
	    "SCENE");
	fo_flip();

	/* Not whole: the screen draws it. */
	wlr_scene_node_set_position(&sb->node, 10, 0);
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(has(t, n, BUS_MSG_SCENE) == 1,
	    "moved off the output's corner: in the SCENE again");
	settle();

	/* Not given: the screen draws it. */
	wlr_scene_node_set_position(&sb->node, 0, 0);
	given = NULL;
	frame();
	n = scr_drain(t, 64, NULL);
	tally_check(has(t, n, BUS_MSG_SCENE) == 1,
	    "a buffer dom0 did not give: in the SCENE");
	settle();

	/* Its modifier refused: the screen draws it from then on. */
	given = &gb->base;
	fo_refuse[0] = DRM_FORMAT_MOD_LINEAR;
	c0 = fo_commits;
	screen_damage(sb, NULL);	/* the session drew it anew */
	frame();
	if (fo.frame_pending)
		fo_flip();
	n = scr_drain(t, 64, NULL);
	settle();
	screen_damage(sb, NULL);
	frame();
	n += scr_drain(t + n, 64 - n, NULL);
	tally_check(buf_ino(fo_committed) != fd_ino(gb->fd) &&
	    has(t, n, BUS_MSG_SCENE) >= 1,
	    "its modifier refused by the plane: in the SCENE from then on");
	fo_refuse[0] = DRM_FORMAT_MOD_INVALID;
	settle();
	given = NULL;
	wlr_scene_node_destroy(&sb->node);
	wlr_buffer_drop(&gb->base);
	(void)s1;
}

static void
test_ends(void)
{
	struct wlr_scene_buffer	*sb;
	struct dbuf		*db;
	struct bus_msg		 m;
	uint64_t		 t[64], seq, s;
	uint32_t		 id, type;
	int			 nfd, fd;
	float			 red[4] = { 1, 0, 0, 1 };

	/* No prologue from the VMM: its first message is no window. */
	tally_check(link_open(8, 0) == 0 && bus_conn_recv_nb(&scr, &m) == -1,
	    "a bus whose first message is not the VMM's window closes");

	/* A frame that fails fbuf_check: a udmabuf is not i915's. */
	tally_check(link_up(3) == 0, "a new start");
	frame();
	(void)scr_drain(t, 64, NULL);
	if ((fd = udmabuf(200 * 160 * 4)) >= 0) {
		memset(&m, 0, sizeof(m));
		m.hdr.type = BUS_MSG_BUF_ADD;
		m.hdr.len = sizeof(m.u.buf_add);
		m.u.buf_add.epoch = epoch;
		m.u.buf_add.serial = 1;
		m.u.buf_add.width = 200;
		m.u.buf_add.height = 160;
		m.u.buf_add.format = BUS_BUF_XRGB8888;
		m.u.buf_add.planes = 1;
		m.u.buf_add.stride[0] = 1024;
		scr_send(&m, fd);
		(void)close(fd);
		tally_check(bus_conn_recv_nb(&scr, &m) == -1,
		    "a frame that is not i915's closes the link");
	}

	/* A BUF_FRAME of no buffer held: dropped, the link stays. */
	tally_check(link_up(4) == 0, "a new start");
	(void)wlr_scene_rect_create(desktop_tree, 10, 10, red);
	frame();
	(void)scr_drain(t, 64, NULL);
	scr_frame(9999);
	tally_check(bus_conn_recv_nb(&scr, &m) == 1,
	    "a BUF_FRAME of no buffer held is dropped");
	/* One with no SCENE in flight: closed. */
	if ((s = scr_add(DRM_FORMAT_MOD_LINEAR, NULL)) != 0) {
		scr_frame(s);
		if (fo.frame_pending)
			fo_flip();
		scr_frame(s);
		(void)scr_drain(t, 64, NULL);
		tally_check(bus_conn_recv_nb(&scr, &m) == -1,
		    "a BUF_FRAME with no SCENE in flight closes the link");
	}

	tally_check(link_up(5) == 0, "a new start");
	if ((db = dbuf_new(16, 16)) == NULL)
		return;
	sb = wlr_scene_buffer_create(desktop_tree, &db->base);
	wlr_buffer_drop(&db->base);
	frame();
	type = imp_recv(&id, &seq, &nfd, NULL);
	tally_check(type == VGF_IMPORT && id == 1,
	    "a new start's ids start over at 1");
	imp_answer(seq + 7, id, VGF_OK);
	(void)scr_drain(t, 64, NULL);
	tally_check(bus_conn_recv_nb(&scr, &m) == -1,
	    "a reply to no IMPORT closes the link");
	wlr_scene_node_destroy(&sb->node);
}

/*
 * A window that swaps to a buffer not imported yet: the screen keeps its
 * last frame, never one without the window (a flash on a Meteor Lake laptop, each new
 * buffer's first frame), and the reply's SCENE draws it whole.
 */
static void
test_hold(void)
{
	struct wlr_scene_rect	*r;
	struct wlr_scene_buffer	*sb;
	struct dbuf		*db;
	struct bus_msg		 m, last;
	uint64_t		 t[64], seq, iseq;
	uint32_t		 id, iid, type;
	int			 i, n, nfd;
	float			 red[4] = { 1, 0, 0, 1 };

	tally_check(link_up(6) == 0, "a new start");
	r = wlr_scene_rect_create(desktop_tree, 50, 40, red);
	frame();
	(void)scr_drain(t, 64, NULL);
	if ((held = scr_add(DRM_FORMAT_MOD_LINEAR, NULL)) == 0 ||
	    (db = dbuf_new(64, 48)) == NULL) {
		printf("  SKIP: no i915 render node or udmabuf: the hold\n");
		wlr_scene_node_destroy(&r->node);
		return;
	}
	settle();
	sb = wlr_scene_buffer_create(desktop_tree, &db->base);
	wlr_buffer_drop(&db->base);
	wlr_scene_node_set_position(&sb->node, 100, 60);
	frame();
	type = imp_recv(&id, &seq, &nfd, NULL);
	imp_answer(seq, id, VGF_OK);
	(void)scr_drain(t, 64, NULL);
	frame();
	n = scr_drain(t, 64, &last);
	tally_check(type == VGF_IMPORT && has(t, n, BUS_MSG_SCENE) == 1 &&
	    last.u.scene.items == 2, "a window held: in the SCENE");
	settle();

	/* The window swaps to a new buffer, as a browser's swapchain does. */
	db = dbuf_new(64, 48);
	wlr_scene_buffer_set_buffer(sb, &db->base);
	wlr_buffer_drop(&db->base);
	frame();
	iid = 0;
	iseq = 0;
	for (i = 0; i < 8 && (type = imp_recv(&id, &seq, &nfd, NULL)) != 0;
	    i++)
		if (type == VGF_IMPORT) {
			iid = id;
			iseq = seq;
		}
	n = scr_drain(t, 64, NULL);
	tally_check(iid == 2 && has(t, n, BUS_MSG_SCENE) == 0,
	    "its new buffer's IMPORT out: no SCENE without the window");
	imp_answer(iseq, iid, VGF_OK);
	n = scr_drain(t, 64, &last);
	tally_check(has(t, n, BUS_MSG_SRC_ADD) == 1, "held: SRC_ADD");
	frame();
	n = scr_drain(t, 64, &last);
	tally_check(has(t, n, BUS_MSG_SCENE) == 1 && last.u.scene.items == 2 &&
	    last.u.scene.n == 1 && last.u.scene.damage[0].x == 100 &&
	    last.u.scene.damage[0].w == 65,
	    "then the SCENE with it, its buffer's damage whole");
	settle();

	/* Another, never answered: the screen ends, the scene draws. */
	db = dbuf_new(64, 48);
	wlr_scene_buffer_set_buffer(sb, &db->base);
	wlr_buffer_drop(&db->base);
	frame();
	for (i = 0; i < 8 && imp_recv(&id, &seq, &nfd, NULL) != 0; i++)
		;
	(void)scr_drain(t, 64, NULL);
	for (i = 0; i < 40; i++)
		pump();
	for (i = 0; i < 64 && bus_conn_recv_nb(&scr, &m) == 1; i++)
		;
	tally_check(bus_conn_recv_nb(&scr, &m) == -1,
	    "an IMPORT unanswered in a second ends the screen");
	wlr_scene_node_destroy(&sb->node);
	wlr_scene_node_destroy(&r->node);
}

int
main(int argc, char **argv)
{
	struct wlr_output_state	 st;
	struct wlr_scene	*sc;
	drmVersionPtr		 v;
	int			 card = argc > 1 && strcmp(argv[1], "-c") == 0;

	tally_unplanned();
	wlr_log_init(WLR_SILENT, NULL);
	memset(&scr, 0, sizeof(scr));
	scr.fd = -1;
	if ((wl_dpy = wl_display_create()) == NULL)
		errx(1, "no display");
	loop = wl_display_get_event_loop(wl_dpy);
	/* i915's render node: dom0's buffers for the screen's frames. */
	if ((render = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC)) >= 0) {
		v = drmGetVersion(render);
		if (v == NULL || v->name == NULL || strcmp(v->name, "i915")) {
			(void)close(render);
			render = -1;
		}
		if (v != NULL)
			drmFreeVersion(v);
	}
	kms_fd = render;
	/* The KMS device: the host's i915 card, opened only with -c. */
	if (card && ((kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC)) <
	    0 || drmIsMaster(kms_fd))) {
		printf("  SKIP: card0 not open, or this would be its master\n");
		if (kms_fd >= 0)
			(void)close(kms_fd);
		kms_fd = render;
		card = 0;
	}
	wlr_backend_init(&fake, &fake_backend_impl);
	fake.features.timeline = kms_fd >= 0;
	fake.buffer_caps = WLR_BUFFER_CAP_DMABUF;
	backend = &fake;
	wlr_drm_format_set_add(&fo_formats, DRM_FORMAT_XRGB8888,
	    DRM_FORMAT_MOD_LINEAR);
	wlr_drm_format_set_add(&fo_formats, DRM_FORMAT_XRGB8888,
	    I915_FORMAT_MOD_X_TILED);
	wlr_output_state_init(&st);
	wlr_output_state_set_enabled(&st, true);
	wlr_output_state_set_custom_mode(&st, 200, 160, 60000);
	wlr_output_init(&fo, &fake, &fo_impl, loop, &st);
	wlr_output_state_finish(&st);
	wlr_output_set_name(&fo, "FAKE-1");
	output_layout = wlr_output_layout_create(wl_dpy);
	(void)wlr_output_layout_add_auto(output_layout, &fo);
	sc = wlr_scene_create();
	desktop_tree = wlr_scene_tree_create(&sc->tree);
	test_sources(card);
	test_frames();
	test_modeset();
	test_direct();
	test_ends();
	test_hold();
	screen_close(NULL);
	return (tally_done());
}
