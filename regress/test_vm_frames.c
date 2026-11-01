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
 * test_vm_frames -- dom0's end of a VM's frame channel (wl_fchan.c,
 * doc/design-vm-frames.md) on a fake channel: a SOCK_SEQPACKET pair whose
 * other end plays vmm-gfx, honest, late, silent, broken and taken over.
 * Each EXPORT as sent; each reply as dom0 takes it, refuses it, or calls
 * the channel broken, with every descriptor that came closed (dom0's
 * descriptor count back to its start); a vmm-gfx that hands over a
 * memfd, a render node file, a socket end, a pipe end or a sync file in
 * an OK reply meets check 1 (fbuf_check: not a dma-buf); and the shown
 * buffer kept when vmm-gfx ends (wl_fbuf.c), cut by swm_frame_clip.
 */

#include "bin/swm-wl/wl_fbuf.h"
#include "bin/swm-wl/wl_fchan.h"
#include "vmm/vgpu_frame.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>

#include <dirent.h>
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int	swm_frame_clip(int *, int *, int *, int *, int, int);


#define PAGE	4096
#define W	64
#define H	32
#define EPOCH	3

/* The descriptors this process holds. */
static int
nfds(void)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	if ((d = opendir("/proc/self/fd")) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	(void)closedir(d);
	return (n - 1);		/* the directory's own */
}

static uint64_t
now_us(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

/* A dma-buf of pages pages from /dev/udmabuf, or -1. */
static int
udmabuf(size_t pages)
{
	struct udmabuf_create	c;
	int			dev, mfd, fd;

	if ((dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	mfd = memfd_create("test_vm_frames", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, (off_t)(pages * PAGE)) != 0 ||
	    fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
		(void)close(dev);
		if (mfd >= 0)
			(void)close(mfd);
		return (-1);
	}
	memset(&c, 0, sizeof(c));
	c.memfd = (uint32_t)mfd;
	c.flags = UDMABUF_FLAGS_CLOEXEC;
	c.size = pages * PAGE;
	fd = ioctl(dev, UDMABUF_CREATE, &c);
	(void)close(mfd);
	(void)close(dev);
	return (fd);
}

static int
memfd(void)
{
	int	fd;

	if ((fd = memfd_create("not-a-dma-buf", MFD_CLOEXEC)) >= 0)
		(void)ftruncate(fd, 2 * PAGE);
	return (fd);
}

/* A channel: sv[0] dom0's, as fc; sv[1] the fake vmm-gfx's. */
static int
chan(struct fchan *fc, int *peer)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	fchan_init(fc, sv[0]);
	*peer = sv[1];
	return (0);
}

static void
add_new(struct bus_buf_add *ba, uint64_t serial, uint32_t res)
{
	memset(ba, 0, sizeof(*ba));
	ba->epoch = EPOCH;
	ba->serial = serial;
	ba->width = W;
	ba->height = H;
	ba->format = BUS_BUF_XRGB8888;
	ba->planes = 1;
	ba->stride[0] = W * 4;
	ba->res = res;
}

static void
epoch_new(struct fbuf_epoch *ep)
{
	memset(ep, 0, sizeof(*ep));
	ep->epoch = EPOCH;
	ep->width = W;
	ep->height = H;
	ep->n = 1;
	ep->l[0].planes = 1;
	ep->l[0].stride[0] = W * 4;
	ep->l[0].size = 2 * PAGE;
}

/* The fake vmm-gfx reads one EXPORT: its length, else -1. */
static ssize_t
take_export(int peer, struct vgf_export *ex)
{
	uint8_t	buf[VGF_READ];
	ssize_t	n;

	memset(ex, 0, sizeof(*ex));
	if ((n = recv(peer, buf, sizeof(buf), MSG_DONTWAIT)) < 0)
		return (-1);
	if ((size_t)n >= sizeof(*ex))
		memcpy(ex, buf, sizeof(*ex));
	return (n);
}

/* n bytes of buf, with nfd descriptors beside them. */
static int
raw(int peer, const void *buf, size_t n, const int *fds, int nfd)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*c;
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(4 * sizeof(int))];
	}		 cm;

	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	iov.iov_base = (void *)(uintptr_t)buf;
	iov.iov_len = n;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (nfd > 0) {
		mh.msg_control = cm.b;
		mh.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
		c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
		memcpy(CMSG_DATA(c), fds, (size_t)nfd * sizeof(int));
	}
	return (sendmsg(peer, &mh, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1);
}

static int
reply(int peer, uint64_t seq, uint32_t code, uint32_t res, const int *fds,
    int nfd)
{
	struct vgf_export_reply	rp;

	memset(&rp, 0, sizeof(rp));
	rp.hdr.type = VGF_EXPORT_REPLY;
	rp.hdr.len = sizeof(rp);
	rp.hdr.seq = seq;
	rp.code = code;
	rp.res = res;
	return (raw(peer, &rp, sizeof(rp), fds, nfd));
}

/* One EXPORT of res out and taken by the fake: its number, else 0. */
static uint64_t
export(struct fchan *fc, int peer, uint64_t serial, uint32_t res)
{
	struct bus_buf_add	ba;
	struct vgf_export	ex;

	add_new(&ba, serial, res);
	if (fchan_export(fc, &ba) != 0 || take_export(peer, &ex) !=
	    (ssize_t)sizeof(ex) || ex.hdr.type != VGF_EXPORT ||
	    ex.res != res || ex.pad != 0)
		return (0);
	return (ex.hdr.seq);
}

static int
got(struct fchan *fc, int *fd, struct bus_buf_add *ba, const char **why)
{
	return (fchan_reply(fc, EPOCH, fd, ba, why));
}

/* --- the EXPORT and the honest replies -------------------------------- */

static void
honest(void)
{
	struct fchan		 fc;
	struct bus_buf_add	 ba;
	struct vgf_export	 ex;
	const char		*why;
	uint64_t		 seq;
	int			 peer, fd, buf, start;

	start = nfds();
	if (chan(&fc, &peer) != 0) {
		tally_check(0, "a channel");
		return;
	}
	add_new(&ba, 1, 7);
	tally_check(fchan_export(&fc, &ba) == 0 && fc.out &&
	    take_export(peer, &ex) == (ssize_t)sizeof(ex) &&
	    ex.hdr.type == VGF_EXPORT && ex.hdr.len == sizeof(ex) &&
	    ex.hdr.seq == 1 && ex.res == 7 && ex.pad == 0,
	    "BUF_ADD with res 7: one EXPORT of 24 bytes, number 1, res 7, "
	    "pad 0; the export out");
	tally_check(fchan_export(&fc, &ba) == -1 && take_export(peer,
	    &ex) == -1,
	    "a second EXPORT while one is out: not sent");
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_NONE && fc.out,
	    "no reply yet: nothing, the export still out");

	buf = memfd();
	(void)reply(peer, 1, VGF_OK, 7, &buf, 1);
	(void)close(buf);
	memset(&ba, 0, sizeof(ba));
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_BUF && fd >= 0 &&
	    !fc.out && ba.serial == 1 && ba.res == 7 && ba.epoch == EPOCH,
	    "OK with one descriptor: the buffer, for the BUF_ADD kept; no "
	    "export out");
	tally_check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC),
	    "the descriptor taken close-on-exec");
	if (fd >= 0)
		(void)close(fd);

	seq = export(&fc, peer, 2, 8);
	(void)reply(peer, seq, VGF_UNKNOWN, 8, NULL, 0);
	tally_check(seq == 2 && got(&fc, &fd, &ba, &why) == FCHAN_REFUSED &&
	    fd == -1 && why != NULL && !fc.out,
	    "UNKNOWN: one refusal, no descriptor");
	seq = export(&fc, peer, 3, 9);
	(void)reply(peer, seq, VGF_KIND, 9, NULL, 0);
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_REFUSED && fd == -1,
	    "KIND: one refusal, no descriptor");
	seq = export(&fc, peer, 4, 10);
	(void)reply(peer, seq, VGF_FAILED, 10, NULL, 0);
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_FAILED && fd == -1 &&
	    !fc.out, "FAILED: no refusal, no descriptor");

	/* A new epoch while an export is out. */
	seq = export(&fc, peer, 5, 11);
	buf = memfd();
	(void)reply(peer, seq, VGF_OK, 11, &buf, 1);
	(void)close(buf);
	tally_check(fchan_reply(&fc, EPOCH + 1, &fd, &ba, &why) == FCHAN_NONE &&
	    fd == -1 && why == NULL && !fc.out,
	    "a new epoch with an export out: the reply's descriptor closed, "
	    "nothing refused, the export done");
	seq = export(&fc, peer, 6, 12);
	(void)reply(peer, seq, VGF_UNKNOWN, 12, NULL, 0);
	tally_check(fchan_reply(&fc, EPOCH + 1, &fd, &ba, &why) == FCHAN_NONE &&
	    why == NULL, "UNKNOWN of an old epoch's BUF_ADD: no refusal");

	/* vmm-gfx's end. */
	(void)close(peer);
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_ENDED && fd == -1,
	    "the channel's hang-up: vmm-gfx's end");
	add_new(&ba, 7, 1);
	tally_check(fchan_export(&fc, &ba) == -1 && !fc.out,
	    "an EXPORT after vmm-gfx's end: not sent, nothing out");
	fchan_close(&fc);
	tally_check(fc.fd == -1 && nfds() == start,
	    "the channel closed: dom0's descriptor count back to its start");
}

/* An empty message with a descriptor: vmm-gfx's end, the descriptor shut. */
static void
empty(void)
{
	struct fchan		 fc;
	struct bus_buf_add	 ba;
	const char		*why;
	int			 peer, fd, buf, start;

	start = nfds();
	if (chan(&fc, &peer) != 0) {
		tally_check(0, "a channel");
		return;
	}
	(void)export(&fc, peer, 1, 7);
	buf = memfd();
	tally_check(raw(peer, "", 0, &buf, 1) == 0, "an empty message, one "
	    "descriptor, sent");
	(void)close(buf);
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_ENDED && fd == -1 &&
	    !fc.out,
	    "an empty message: vmm-gfx's end, nothing out");
	fchan_close(&fc);
	(void)close(peer);
	tally_check(nfds() == start, "the empty message's descriptor closed: "
	    "dom0's descriptor count back to its start");
}

/* --- replies that break the protocol -------------------------------- */

/* One reply's bytes, with fds, after one EXPORT out: BROKE, all closed. */
static int
broken(const void *buf, size_t n, int nfd, int none_out, uint64_t *seqp)
{
	struct fchan		 fc;
	struct bus_buf_add	 ba;
	struct vgf_export_reply	 rp;
	const char		*why = NULL;
	uint8_t			 b[4096];
	int			 peer, fds[4], i, fd, rv, start;

	start = nfds();
	if (chan(&fc, &peer) != 0)
		return (0);
	if (!none_out && (*seqp = export(&fc, peer, 1, 7)) == 0) {
		fchan_close(&fc);
		(void)close(peer);
		return (0);
	}
	memset(b, 0, sizeof(b));
	memcpy(b, buf, n < sizeof(rp) ? n : sizeof(rp));
	for (i = 0; i < nfd; i++)
		fds[i] = memfd();
	(void)raw(peer, b, n, fds, nfd);
	for (i = 0; i < nfd; i++)
		(void)close(fds[i]);
	rv = got(&fc, &fd, &ba, &why);
	fchan_close(&fc);
	(void)close(peer);
	return (rv == FCHAN_BROKE && fd == -1 && why != NULL &&
	    nfds() == start);
}

static void
breaks(void)
{
	struct vgf_export_reply	rp;
	uint64_t		seq = 1;

	memset(&rp, 0, sizeof(rp));
	rp.hdr.type = VGF_EXPORT_REPLY;
	rp.hdr.len = sizeof(rp);
	rp.hdr.seq = 1;
	rp.code = VGF_OK;
	rp.res = 7;

	rp.hdr.seq = 2;
	tally_check(broken(&rp, sizeof(rp), 1, 0, &seq),
	    "a wrong sequence number: broken, its descriptor closed");
	rp.hdr.seq = 1;
	rp.res = 8;
	tally_check(broken(&rp, sizeof(rp), 1, 0, &seq),
	    "a wrong res: broken, its descriptor closed");
	rp.res = 7;
	tally_check(broken(&rp, sizeof(rp), 2, 0, &seq),
	    "two descriptors: broken, both closed");
	tally_check(broken(&rp, sizeof(rp), 3, 0, &seq),
	    "three descriptors, past the room (MSG_CTRUNC): broken, what came "
	    "closed");
	tally_check(broken(&rp, sizeof(rp), 0, 0, &seq),
	    "OK with no descriptor: broken");
	rp.code = VGF_UNKNOWN;
	tally_check(broken(&rp, sizeof(rp), 1, 0, &seq),
	    "a descriptor on UNKNOWN: broken, closed");
	rp.code = 9;
	tally_check(broken(&rp, sizeof(rp), 0, 0, &seq),
	    "a code of no meaning: broken");
	rp.code = VGF_OK;
	tally_check(broken(&rp, 4096, 1, 0, &seq),
	    "4096 bytes (MSG_TRUNC past 64): broken");
	rp.hdr.len = 23;
	tally_check(broken(&rp, 23, 1, 0, &seq), "23 bytes: broken");
	rp.hdr.len = 25;
	tally_check(broken(&rp, 25, 1, 0, &seq), "25 bytes: broken");
	rp.hdr.len = 33;
	tally_check(broken(&rp, 33, 1, 0, &seq), "33 bytes: broken");
	rp.hdr.len = 24;
	tally_check(broken(&rp, 25, 1, 0, &seq),
	    "25 bytes saying 24: broken, the count exact");
	rp.hdr.type = VGF_EXPORT;
	tally_check(broken(&rp, sizeof(rp), 1, 0, &seq),
	    "an EXPORT from vmm-gfx: broken");
	rp.hdr.type = VGF_EXPORT_REPLY;
	tally_check(broken(&rp, sizeof(rp), 1, 1, &seq),
	    "a reply with none out: broken, closed");
}

/* --- late, silent, and two VMs ---------------------------------------- */

static void
late(void)
{
	struct fchan		 a, b;
	struct bus_buf_add	 ba;
	const char		*why;
	uint64_t		 s1, s2, s3, t0, t1;
	int			 pa, pb, fd, bfd, buf, start, i;

	start = nfds();
	if (chan(&a, &pa) != 0 || chan(&b, &pb) != 0) {
		tally_check(0, "two channels");
		return;
	}
	/* A never answers; B answers. */
	s1 = export(&a, pa, 1, 7);
	(void)export(&b, pb, 1, 7);
	buf = memfd();
	(void)reply(pb, 1, VGF_OK, 7, &buf, 1);
	(void)close(buf);
	tally_check(got(&b, &bfd, &ba, &why) == FCHAN_BUF && bfd >= 0 &&
	    got(&a, &fd, &ba, &why) == FCHAN_NONE && a.out,
	    "two VMs, one never answering: the other's export answered, "
	    "the first still out");
	if (bfd >= 0)
		(void)close(bfd);

	/* dom0 never waits on a channel that never answers. */
	t0 = now_us();
	for (i = 0; i < 1000; i++)
		(void)got(&a, &fd, &ba, &why);
	t1 = now_us();
	tally_check(t1 - t0 < 200000,
	    "1000 reads of a silent channel: none waits "
	    "(under 200 ms in all)");

	fchan_timeout(&a);
	tally_check(!a.out && a.late[0] == s1,
	    "the timeout: the export dropped, its number kept");
	s2 = export(&a, pa, 2, 8);
	tally_check(s2 == s1 + 1 && a.out, "after it, a new EXPORT goes out");
	/* The late reply first, as vmm-gfx answers in order, then s2's. */
	buf = memfd();
	(void)reply(pa, s1, VGF_OK, 7, &buf, 1);
	(void)close(buf);
	tally_check(got(&a, &fd, &ba, &why) == FCHAN_NONE && fd == -1 &&
	    why == NULL && a.out,
	    "the late reply: its descriptor closed, nothing counted, the new "
	    "export still out");
	(void)reply(pa, s2, VGF_UNKNOWN, 8, NULL, 0);
	tally_check(got(&a, &fd, &ba, &why) == FCHAN_REFUSED && ba.serial == 2,
	    "then the new export's reply, its own");
	buf = memfd();
	(void)reply(pa, s1, VGF_OK, 7, &buf, 1);
	(void)close(buf);
	tally_check(got(&a, &fd, &ba, &why) == FCHAN_BROKE,
	    "a late reply twice: broken (its number forgotten)");

	/* Two timeouts kept; a third pushes the oldest out. */
	fchan_close(&a);
	(void)close(pa);
	(void)chan(&a, &pa);
	s1 = export(&a, pa, 1, 1);
	fchan_timeout(&a);
	s2 = export(&a, pa, 2, 2);
	fchan_timeout(&a);
	s3 = export(&a, pa, 3, 3);
	fchan_timeout(&a);
	(void)reply(pa, s1, VGF_UNKNOWN, 1, NULL, 0);
	tally_check(got(&a, &fd, &ba, &why) == FCHAN_BROKE,
	    "three timeouts: the first's number gone (the third refusal "
	    "closes the channel first)");
	fchan_close(&a);
	(void)close(pa);
	(void)chan(&a, &pa);
	s1 = export(&a, pa, 1, 1);
	fchan_timeout(&a);
	s2 = export(&a, pa, 2, 2);
	fchan_timeout(&a);
	(void)reply(pa, s1, VGF_UNKNOWN, 1, NULL, 0);
	(void)reply(pa, s2, VGF_UNKNOWN, 2, NULL, 0);
	tally_check(got(&a, &fd, &ba, &why) == FCHAN_NONE &&
	    got(&a, &fd, &ba, &why) == FCHAN_NONE,
	    "two timeouts: both late replies known, nothing counted");
	(void)s3;

	/* The session gone with an export out: the reply after, unread. */
	(void)export(&a, pa, 3, 3);
	fchan_close(&a);
	tally_check(reply(pa, 3, VGF_OK, 3, NULL, 0) == -1 &&
	    got(&a, &fd, &ba, &why) == FCHAN_NONE && !a.out,
	    "closed with an export out: nothing out, no read, the reply has "
	    "no reader");
	(void)close(pa);
	fchan_close(&b);
	(void)close(pb);
	tally_check(nfds() == start,
	    "dom0's descriptor count back to its start");
}

/* --- a vmm-gfx taken over: what its jail holds, in OK replies ---------- */

/* A sync file of an already signaled syncobj on node, or -1. */
static int
sync_file(int node)
{
	struct drm_syncobj_create	cr;
	struct drm_syncobj_handle	h;
	struct drm_syncobj_destroy	d;

	memset(&cr, 0, sizeof(cr));
	cr.flags = DRM_SYNCOBJ_CREATE_SIGNALED;
	if (ioctl(node, DRM_IOCTL_SYNCOBJ_CREATE, &cr) != 0)
		return (-1);
	memset(&h, 0, sizeof(h));
	h.handle = cr.handle;
	h.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
	h.fd = -1;
	if (ioctl(node, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h) != 0)
		h.fd = -1;
	memset(&d, 0, sizeof(d));
	d.handle = cr.handle;
	(void)ioctl(node, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
	return (h.fd);
}

static void
kinds(void)
{
	struct fchan		 fc;
	struct fbuf_epoch	 ep;
	struct bus_buf_add	 ba;
	const char		*why, *fwhy, *name[5];
	char			 what[160];
	uint64_t		 seq;
	int			 peer, fd, start, kind[5], sv[2], pp[2];
	int			 node = -1, i, n = 0, refused = 0;

	start = nfds();
	epoch_new(&ep);
	(void)chan(&fc, &peer);
	kind[n] = memfd();
	name[n++] = "a memfd";
	for (i = 128; i < 192 && node < 0; i++) {
		(void)snprintf(what, sizeof(what), "/dev/dri/renderD%d", i);
		node = open(what, O_RDWR | O_CLOEXEC);
	}
	if (node >= 0) {
		kind[n] = dup(node);
		name[n++] = "a render node file";
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
		kind[n] = sv[0];
		name[n++] = "a socket end";
		(void)close(sv[1]);
	}
	if (pipe2(pp, O_CLOEXEC) == 0) {
		kind[n] = pp[0];
		name[n++] = "a pipe end";
		(void)close(pp[1]);
	}
	if (node >= 0 && (kind[n] = sync_file(node)) >= 0)
		name[n++] = "a sync file";
	if (node < 0) {
		tally_skip_note(2, "no render node opens: a render node file "
		    "and a sync file");
	} else if (n < 5) {
		tally_skip_note(1, "no sync file from the render node's "
		    "syncobj");
	}
	if (node >= 0)
		(void)close(node);
	for (i = 0; i < n; i++) {
		seq = export(&fc, peer, (uint64_t)i + 1, (uint32_t)i + 1);
		(void)reply(peer, seq, VGF_OK, (uint32_t)i + 1, &kind[i], 1);
		(void)close(kind[i]);
		fwhy = NULL;
		if (got(&fc, &fd, &ba, &why) == FCHAN_BUF &&
		    fbuf_check(fd, &ba, &ep, "i915", "/proc/self/fdinfo",
		    &fwhy) == -1 && fwhy != NULL &&
		    strcmp(fwhy, "not a dma-buf") == 0)
			refused++;
		else
			refused = -100;
		if (fd >= 0)
			(void)close(fd);
		(void)snprintf(what, sizeof(what), "%s in an OK reply: "
		    "refused, not a dma-buf, then closed", name[i]);
		tally_check(refused == i + 1, "%s", what);
	}
	fchan_close(&fc);
	(void)close(peer);
	tally_check(nfds() == start,
	    "dom0's descriptor count back to its start");
}

/* --- a dma-buf through the channel, and check 5's upper bound --------- */

static void
dmabufs(void)
{
	struct fchan		 fc;
	struct fbuf_epoch	 ep;
	struct bus_buf_add	 ba;
	const char		*why, *fwhy;
	uint64_t		 seq;
	int			 peer, fd, buf, start;

	if ((buf = udmabuf(2)) < 0) {
		tally_skip_note(2, "/dev/udmabuf does not open (%s): a dma-buf "
		    "through the channel", strerror(errno));
		return;
	}
	start = nfds() - 1;
	epoch_new(&ep);
	(void)chan(&fc, &peer);
	seq = export(&fc, peer, 1, 5);
	(void)reply(peer, seq, VGF_OK, 5, &buf, 1);
	(void)close(buf);
	fwhy = NULL;
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_BUF &&
	    fbuf_check(fd, &ba, &ep, "udmabuf", "/proc/self/fdinfo",
	    &fwhy) == 0, "a dma-buf of the layout through the channel: "
	    "checks 1 to 5 pass on it, the same code as a container's");
	if (fd >= 0)
		(void)close(fd);
	buf = udmabuf(513);	/* 2 MiB and a page, for a layout of 8 KiB */
	seq = export(&fc, peer, 2, 6);
	(void)reply(peer, seq, VGF_OK, 6, &buf, 1);
	if (buf >= 0)
		(void)close(buf);
	fwhy = NULL;
	tally_check(got(&fc, &fd, &ba, &why) == FCHAN_BUF &&
	    fbuf_check(fd, &ba, &ep, "udmabuf", "/proc/self/fdinfo",
	    &fwhy) == -1 && fwhy != NULL &&
	    strcmp(fwhy, "larger than its layout") == 0,
	    "a VM's dma-buf past its bound: larger than its layout");
	if (fd >= 0)
		(void)close(fd);
	fchan_close(&fc);
	(void)close(peer);
	tally_check(nfds() == start,
	    "dom0's descriptor count back to its start");
}

/* --- the shown buffer kept when vmm-gfx ends ---------------------------- */

struct buf {
	int	locks, freed, shown;
};

static void
f_lock(void *h)
{
	((struct buf *)h)->locks++;
}

static void
f_unlock(void *h)
{
	((struct buf *)h)->locks--;
}

static void
f_watch(void *h)
{
	(void)h;
}

static void
f_show(void *h, const struct bus_buf_rect *r, size_t n)
{
	(void)r;
	(void)n;
	((struct buf *)h)->shown++;
}

static void
f_freed(void *h)
{
	((struct buf *)h)->freed++;
}

static const struct fbuf_ops	ops = {
	.lock = f_lock,
	.unlock = f_unlock,
	.watch = f_watch,
	.unwatch = f_watch,
	.show = f_show,
	.freed = f_freed,
};

static void
kept(void)
{
	struct fbuf_sess	fs;
	struct buf		b[3];
	int			x, y, w, h, i;

	memset(b, 0, sizeof(b));
	fbuf_init(&fs, &ops, EPOCH);
	for (i = 0; i < 3; i++)
		if (fbuf_admit(&fs, (uint64_t)i + 1) != 0 ||
		    fbuf_add(&fs, (uint64_t)i + 1, W, H, &b[i]) != 0)
			tally_check(0, "three buffers held");
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	(void)fbuf_frame(&fs, 2, NULL, 0, 0);
	/* vmm-gfx's end: n 0 to the VM, the state of an epoch with buffers. */
	fbuf_epoch(&fs, EPOCH + 1, 1);
	tally_check(b[0].locks == 1 && !b[0].freed && b[1].freed &&
	    b[2].freed &&
	    b[1].locks == 0,
	    "vmm-gfx's end: every buffer freed but the shown, which stays "
	    "locked");
	tally_check(fbuf_frame(&fs, 1, NULL, 0, 1) == -1 && fbuf_get(&fs,
	    1) == NULL,
	    "the kept buffer takes no frame: its serial is of the old epoch");
	/* A window resized past the kept frame, and one mapped outside it. */
	x = 10, y = 4, w = 200, h = 100;
	tally_check(swm_frame_clip(&x, &y, &w, &h, W, H) == 1 && x == 10 &&
	    y == 4 && x + w == W && y + h == H,
	    "a window resized past the kept frame: cut to it, never outside");
	x = W + 1, y = 0, w = 20, h = 20;
	tally_check(swm_frame_clip(&x, &y, &w, &h, W, H) == 0,
	    "a window mapped outside the kept frame: nothing of it shown");
	fbuf_copied(&fs);
	tally_check(b[0].locks == 0 && b[0].freed == 1,
	    "a FRAME_DAMAGE then: the kept buffer replaced, unlocked, freed");
	fbuf_gone(&fs);
	tally_check(b[0].freed == 1, "the VM's end: freed once");
}

int
main(void)
{
	tally_unplanned();
	printf("=== test_vm_frames ===\n");
	honest();
	empty();
	breaks();
	late();
	kinds();
	dmabufs();
	kept();
	return (tally_done());
}
