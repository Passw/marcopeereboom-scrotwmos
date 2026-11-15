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
 * vgfx_fake -- the fake vmm-gfx; see vgfx_fake.h.  Built with
 * VGFX_FAKE_MAIN it is check-vm's host process (test_vm_gpu.sh):
 *
 *	vgfx_fake [-x n] [-c capset] [-g gfxcmd] -R fd cmd [arg ...]
 *	vgfx_fake -G path -R fd -n name
 *
 * runs cmd with the VMM's end of a fresh pair on fd -- cmd is the
 * launcher of a swm-vmm given -G nctx (or venus, -c 4) -R fd -- the
 * capset queued for its setup, and serves the other end until the VMM
 * hangs up, or with -x until the guest's nth SUBMIT: then the fake
 * hangs up itself, as a vmm-gfx that dies while the guest waits on it.
 * The capset is one a guest's Mesa takes: native context's names an
 * Intel Rocket Lake GT1 (a Rocket Lake desktop's, 8086:4c8b), so iris takes the device
 * and asks the host; Venus's is one of virglrenderer's shape, so the
 * Venus driver makes its ring.  The fake answers neither: it never
 * writes the shared page's sequence number nor the ring's head or its
 * alive bit.  Each CTX_CREATE said on stdout as
 *
 *	VGFX CTX_CREATE ctx C capset S name N
 *
 * C the VMM's handle for the context, not the guest's id (vgpu_wire.h),
 * each blob it mapped, at its unref, with the last word of its memfd,
 *
 *	VGFX BLOB R last 0xWWWWWWWW
 *
 * a context's first blob, at its unref or the end, with what the host
 * alone writes there (fake_first_say), a shared page's sequence number
 * or a ring's head and status,
 *
 *	VGFX SHMEM R seqno 0xWWWWWWWW
 *	VGFX RING R head 0xWWWWWWWW status 0xWWWWWWWW
 *
 * and at the end what it got, VGFX DONE ..., then cmd's exit status as
 * its own.
 *
 * With -g the peer is not the fake but the real vmm-gfx: gfxcmd, run by
 * sh with the other end on fd 3, which takes no descriptor, as
 * vmm-gfx's end must not, and the VMM's end closed.  Then what it says
 * is its own, and at the end
 *
 *	VGFX GFX EXIT n
 *
 * its exit status, then cmd's as this one's own.  With -s as well it is
 * the screen's: a frame channel and an import channel, each a pair of
 * the kind the monitor makes (mon_gfx.c), vmm-gfx's ends on fds 4 and 5
 * of gfxcmd (its -F and -I), dom0's on fds SCREEN_D0_FRAME and
 * SCREEN_D0_IMPORT of cmd (vm_wire_test -S).
 *
 * With -G and no cmd it is shaped as vmm-gfx is run, and serves the VMM
 * on fd itself (as_vmm_gfx): the gfx VM's test /vmm-gfx.
 */

#define _GNU_SOURCE	/* memfd_create(2), F_ADD_SEALS */

#include "regress/vgfx_fake.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


int
vgfx_pair(int sv[2])
{
	return (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));
}

static int
send_all(int fd, const void *buf, size_t len)
{
	ssize_t	n;

	do {
		n = write(fd, buf, len);
	} while (n == -1 && errno == EINTR);
	return (n == (ssize_t)len ? 0 : -1);
}

int
vgfx_capset(int fd, uint32_t id, uint32_t version, const void *data,
    uint32_t size)
{
	struct vgw_capset	c;
	uint8_t			buf[sizeof(c) + VGW_CAPSET_MAX];

	if (size > VGW_CAPSET_MAX)
		return (-1);
	memset(&c, 0, sizeof(c));
	c.hdr.type = VGW_CAPSET;
	c.hdr.len = sizeof(c) + size;
	c.id = id;
	c.version = version;
	c.size = size;
	memcpy(buf, &c, sizeof(c));
	memcpy(buf + sizeof(c), data, size);
	return (send_all(fd, buf, sizeof(c) + size));
}

ssize_t
vgfx_recv(int fd, uint8_t *buf, int ms)
{
	struct pollfd	 pfd;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	ssize_t		 n;
	int		 fds[4];
	size_t		 i;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, ms) <= 0)
		return (-1);
	iov.iov_base = buf;
	iov.iov_len = VGW_READ_GFX;
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	do {
		n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	} while (n == -1 && errno == EINTR);
	if (n == -1)
		return (errno == EAGAIN ? -1 : 0);
	/* A descriptor, or anything else beside the bytes: never. */
	if (mh.msg_controllen != 0 || (mh.msg_flags & (MSG_CTRUNC |
	    MSG_TRUNC))) {
		for (cp = CMSG_FIRSTHDR(&mh); cp != NULL;
		    cp = CMSG_NXTHDR(&mh, cp))
			if (cp->cmsg_level == SOL_SOCKET &&
			    cp->cmsg_type == SCM_RIGHTS) {
				memcpy(fds, CMSG_DATA(cp), cp->cmsg_len -
				    CMSG_LEN(0));
				for (i = 0; i < (cp->cmsg_len - CMSG_LEN(0)) /
				    sizeof(int); i++)
					(void)close(fds[i]);
			}
		return (-2);
	}
	if (n == 0)
		return (0);
	if (vgw_check(buf, (size_t)n) == 0)
		return (-2);
	return (n);
}

int
vgfx_reply(int fd, uint64_t seq, uint32_t code)
{
	struct vgw_reply	r;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	return (send_all(fd, &r, sizeof(r)));
}

int
vgfx_signal(int fd, uint32_t ctx, uint32_t ring, uint64_t fence)
{
	struct vgw_fence	f;

	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE_SIGNALED;
	f.hdr.len = sizeof(f);
	f.ctx = ctx;
	f.ring = ring;
	f.fence = fence;
	return (send_all(fd, &f, sizeof(f)));
}

int	vgfx_gem;

int
vgfx_map_gem(int fd, uint64_t seq, uint32_t res, uint64_t size)
{
	struct vgw_map_gem	g;

	memset(&g, 0, sizeof(g));
	g.hdr.type = VGW_MAP_GEM;
	g.hdr.len = sizeof(g);
	g.hdr.seq = seq;
	g.res = res;
	g.size = size;
	return (send_all(fd, &g, sizeof(g)));
}

int
vgfx_map_reply(int fd, uint64_t seq, uint32_t code, uint32_t cache,
    uint64_t size, int mfd)
{
	struct vgw_map_reply	 r;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	ssize_t			 n;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.cache = cache;
	r.size = size;
	if (mfd == -1)
		return (send_all(fd, &r, sizeof(r)));
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &mfd, sizeof(int));
	do {
		n = sendmsg(fd, &mh, 0);
	} while (n == -1 && errno == EINTR);
	return (n == (ssize_t)sizeof(r) ? 0 : -1);
}

int
vgfx_memfd(uint64_t size, int sealed)
{
	int	fd;

	if ((fd = memfd_create("vgfx_fake", MFD_CLOEXEC | MFD_ALLOW_SEALING)) ==
	    -1)
		return (-1);
	if (ftruncate(fd, (off_t)size) != 0 || (sealed &&
	    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0)) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * What vgfx_serve keeps: where the SUBMIT being put together is, and the
 * blobs made, each with the memfd its MAP got, and which is a context's
 * first: a DRM context's shared page, or a Venus context's ring (Mesa's
 * vn_ring_get_layout: the head at 0, the tail and the status each a
 * cache line on).
 */
#define FAKE_BLOBS	64
#define FAKE_RSP_OFF	64	/* a DRM shared page's header */
#define FAKE_RING_STATUS 128	/* a Venus ring's status */

struct fake {
	uint32_t	soff;
	uint64_t	submits;	/* whole, their last piece in */
	uint32_t	first;		/* the capset of a first blob to come */
	struct {
		uint32_t	res;
		uint64_t	size;
		int		mfd;
		uint32_t	first;	/* a context's first: its capset */
	} blob[FAKE_BLOBS];
};

/*
 * A context's first blob, as it goes, said: what the host alone writes
 * there, which the fake never does.  A shared page's sequence number,
 *
 *	VGFX SHMEM R seqno 0xWWWWWWWW
 *
 * and a ring's head and status, whose alive bit the guest only clears,
 *
 *	VGFX RING R head 0xWWWWWWWW status 0xWWWWWWWW
 */
static void
fake_first_say(const struct fake *fk, int i)
{
	uint32_t	w = 0, s = 0;

	if (fk->blob[i].mfd == -1 ||
	    pread(fk->blob[i].mfd, &w, sizeof(w), 0) != (ssize_t)sizeof(w))
		return;
	if (fk->blob[i].first == VGPU_CAPSET_DRM)
		printf("VGFX SHMEM %u seqno 0x%08x\n", fk->blob[i].res, w);
	else if (fk->blob[i].first == VGPU_CAPSET_VENUS &&
	    fk->blob[i].size >= FAKE_RING_STATUS + sizeof(s) &&
	    pread(fk->blob[i].mfd, &s, sizeof(s), FAKE_RING_STATUS) ==
	    (ssize_t)sizeof(s))
		printf("VGFX RING %u head 0x%08x status 0x%08x\n",
		    fk->blob[i].res, w, s);
	(void)fflush(stdout);
}

static int
fake_blob(struct fake *f, uint32_t res)
{
	int	i;

	for (i = 0; i < FAKE_BLOBS; i++)
		if (f->blob[i].res == res)
			return (i);
	return (-1);
}

/*
 * One message at work.  SUBMIT's pieces must come in order, each where
 * the last ended, the last at the total.  A blob made is kept, and a MAP
 * of it answered with a memfd of its size, made at the first MAP and kept
 * until its RES_UNREF, which says its last word; a MAP again, after the
 * guest unmapped it, gets the same memfd, as vmm-gfx maps a blob again;
 * a MAP of one not kept is ERR_UNSPEC.  -1 when it broke the protocol, 1
 * when an answer could not be sent: the VMM hung up.
 */
static int
serve_one(int fd, const uint8_t *buf, struct vgfx_stats *st,
    struct fake *fk, int verbose)
{
	struct vgw_hdr		h;
	struct vgw_ctx_create	c;
	struct vgw_blob_create	b;
	struct vgw_res_unref	u;
	struct vgw_submit	s;
	struct vgw_fence	f;
	struct vgw_map		m;
	uint32_t		w = 0;
	int			i, rv;

	memcpy(&h, buf, sizeof(h));
	st->msgs++;
	switch (h.type) {
	case VGW_CTX_CREATE:
		memcpy(&c, buf, sizeof(c));
		st->ctx_create++;
		st->last_capset = c.capset;
		fk->first = c.capset == VGPU_CAPSET_DRM ||
		    c.capset == VGPU_CAPSET_VENUS ? c.capset : 0;
		if (verbose) {
			printf("VGFX CTX_CREATE ctx %u capset %u name %.*s\n",
			    c.ctx, c.capset, (int)(c.nlen > VGW_NAME_MAX ?
			    VGW_NAME_MAX : c.nlen), c.name);
			(void)fflush(stdout);
		}
		return (vgfx_reply(fd, h.seq, VGPU_RESP_OK_NODATA) != 0);
	case VGW_BLOB_CREATE:
		memcpy(&b, buf, sizeof(b));
		st->blob_create++;
		if ((i = fake_blob(fk, 0)) != -1) {
			fk->blob[i].res = b.res;
			fk->blob[i].size = b.size;
			fk->blob[i].mfd = -1;
			fk->blob[i].first = 0;
		}
		return (vgfx_reply(fd, h.seq, VGPU_RESP_OK_NODATA) != 0);
	case VGW_MAP:
		memcpy(&m, buf, sizeof(m));
		if ((i = fake_blob(fk, m.res)) == -1 || m.res == 0)
			return (vgfx_map_reply(fd, h.seq, VGPU_RESP_ERR_UNSPEC,
			    0, 0, -1) != 0);
		/* The gfx VM's vmm-gfx: G, the blob's own id, no descriptor. */
		if (vgfx_gem) {
			st->map++;
			return (vgfx_map_gem(fd, h.seq, m.res, m.size) != 0);
		}
		if (fk->blob[i].mfd == -1) {
			if ((fk->blob[i].mfd = vgfx_memfd(m.size, 1)) == -1)
				return (vgfx_map_reply(fd, h.seq,
				    VGPU_RESP_ERR_UNSPEC, 0, 0, -1) != 0);
			/*
			 * A DRM context's shared page, its first blob, says
			 * where its responses start, past its header, as
			 * vkr's drm_context.c writes it when it makes the
			 * page; the sequence number before it stays 0, as no
			 * request is ever taken.
			 */
			if (fk->first == VGPU_CAPSET_DRM &&
			    m.size >= 2 * sizeof(w)) {
				w = FAKE_RSP_OFF;
				(void)pwrite(fk->blob[i].mfd, &w, sizeof(w),
				    sizeof(w));
			}
			fk->blob[i].first = fk->first;
			fk->first = 0;
		}
		st->map++;
		return (vgfx_map_reply(fd, h.seq, VGPU_RESP_OK_NODATA,
		    VGW_CACHE_CACHED, m.size, fk->blob[i].mfd) != 0);
	case VGW_FENCE:
		memcpy(&f, buf, sizeof(f));
		st->fence++;
		return (vgfx_signal(fd, f.ctx, f.ring, f.fence) != 0);
	case VGW_SUBMIT:
		memcpy(&s, buf, sizeof(s));
		if (s.off != fk->soff || s.size > s.total - s.off)
			return (-1);
		fk->soff = s.off + s.size == s.total ? 0 : s.off + s.size;
		if (fk->soff == 0)
			fk->submits++;
		st->submit++;
		st->submit_bytes += s.size;
		return (0);
	case VGW_CTX_DESTROY:
		st->ctx_destroy++;
		return (0);
	case VGW_CTX_RES:
		st->ctx_res++;
		return (0);
	case VGW_RES_UNREF:
		memcpy(&u, buf, sizeof(u));
		st->res_unref++;
		if (u.res == 0 || (i = fake_blob(fk, u.res)) == -1)
			return (0);
		if (fk->blob[i].mfd != -1) {
			rv = pread(fk->blob[i].mfd, &w, sizeof(w),
			    (off_t)fk->blob[i].size - (off_t)sizeof(w));
			if (verbose) {
				printf("VGFX BLOB %u last 0x%08x%s\n", u.res,
				    w, rv == (int)sizeof(w) ? "" :
				    " (not read)");
				(void)fflush(stdout);
				fake_first_say(fk, i);
			}
			(void)close(fk->blob[i].mfd);
		}
		memset(&fk->blob[i], 0, sizeof(fk->blob[i]));
		return (0);
	default:
		return (-1);
	}
}

void
vgfx_serve(int fd, struct vgfx_stats *st, const int *stop, int verbose,
    int end_submit)
{
	struct fake		fk;
	uint8_t			buf[VGW_READ_GFX];
	ssize_t			n;
	int			i, rv = 0;

	memset(&fk, 0, sizeof(fk));
	while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE)) {
		if ((n = vgfx_recv(fd, buf, 100)) == -1)
			continue;
		if (n == 0)
			break;
		if (n < 0 ||
		    (rv = serve_one(fd, buf, st, &fk, verbose)) < 0) {
			st->bad++;
			break;
		}
		if (rv > 0 || (end_submit != 0 &&
		    fk.submits >= (uint64_t)end_submit))
			break;
	}
	for (i = 0; i < FAKE_BLOBS; i++)
		if (fk.blob[i].res != 0 && fk.blob[i].mfd != -1) {
			if (verbose)
				fake_first_say(&fk, i);
			(void)close(fk.blob[i].mfd);
		}
}

#ifdef VGFX_FAKE_MAIN
#define SETUP_MS	10000	/* the VMM's HELLO, at most */
#define USAGE		"usage: vgfx_fake [-x n] [-c capset] [-g gfxcmd [-s]] " \
			    "-R fd cmd ... | -G path -R fd [-S] -n name"
#define GFX_FD		3	/* the real vmm-gfx's -R, under -g */
#define GFX_FRAME_FD	4	/* its -F, under -g -s */
#define GFX_IMPORT_FD	5	/* its -I, under -g -s */
#define D0_FRAME_FD	10	/* screen_d0.h SCREEN_D0_FRAME */
#define D0_IMPORT_FD	11	/* screen_d0.h SCREEN_D0_IMPORT */

/*
 * A pair of the monitor's kind (net_rights_pair): SOCK_SEQPACKET, end
 * no_rights refusing descriptors; each end above every fd the children
 * are given, so no dup2 onto one of those lands on another end.  0, or
 * -1.
 */
static int
rights_pair(int no_rights, int sv[2])
{
	int	off = 0, i, t;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	for (i = 0; i < 2; i++) {
		if ((t = fcntl(sv[i], F_DUPFD_CLOEXEC, D0_IMPORT_FD + 1)) < 0)
			return (-1);
		(void)close(sv[i]);
		sv[i] = t;
	}
	return (setsockopt(sv[no_rights], SOL_SOCKET, SO_PASSRIGHTS, &off,
	    sizeof(off)));
}

/* fd onto want for an exec, its close-on-exec off: 0, or -1. */
static int
fd_onto(int fd, int want)
{
	if (fd == want)
		return (fcntl(fd, F_SETFD, 0));
	return (dup2(fd, want) == want ? 0 : -1);
}

/*
 * Shaped as vmm-gfx is run (doc/design-gfx-vm.md, decision 29): -G
 * path -R fd -n name, the VMM's end on fd, no command.  The gfx VM's
 * test initramfs holds it as /vmm-gfx: its jail gives it its socket as
 * 3 and nothing else.  It takes the VMM's HELLO of the path's capset,
 * answers the capset, and serves as the fake does until its peer hangs
 * up; a HELLO of another capset, or none, is its exit, 1.  As the gfx
 * VM's vmm-gfx it answers a MAP with MAP_GEM, G the blob's own id, and
 * no descriptor (doc/design-gfx-vm.md, decision 39); with -S, as a gfx
 * VM slot's vmm-gfx in dom0, with a memfd as ever.
 */
static int
as_vmm_gfx(const char *path, int fd, const char *name, int extra,
    int slot, const uint32_t *vcap, size_t vlen, const uint32_t *cap,
    size_t clen)
{
	struct vgfx_stats	st;
	struct vgw_hello	hello;
	static uint8_t		buf[VGW_READ_GFX];
	static int		stop;
	uint32_t		capset;
	ssize_t			n;

	if (fd < 0 || name == NULL || extra != 0)
		errx(2, USAGE);
	if (strcmp(path, "venus") == 0)
		capset = VGPU_CAPSET_VENUS;
	else if (strcmp(path, "nctx") == 0)
		capset = VGPU_CAPSET_DRM;
	else
		errx(2, "-G %s: not venus or nctx", path);
	if ((n = vgfx_recv(fd, buf, SETUP_MS)) != sizeof(hello))
		return (1);
	memcpy(&hello, buf, sizeof(hello));
	if (hello.hdr.type != VGW_HELLO || hello.version != VGW_VERSION ||
	    hello.capset != capset)
		return (1);
	vgfx_gem = !slot;
	if (vgfx_capset(fd, capset, 0, capset == VGPU_CAPSET_VENUS ?
	    (const void *)vcap : (const void *)cap, (uint32_t)(capset ==
	    VGPU_CAPSET_VENUS ? vlen : clen)) != 0)
		return (1);
	memset(&st, 0, sizeof(st));
	vgfx_serve(fd, &st, &stop, 0, 0);
	return (st.bad ? 1 : 0);
}

/* A decimal option's value in [min, max], or the usage. */
static int
num(const char *s, long min, long max)
{
	char	*end;
	long	 v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < min || v > max)
		errx(2, "bad number '%s'; %s", s, USAGE);
	return ((int)v);
}

int
main(int argc, char **argv)
{
	struct vgfx_stats	st;
	struct vgw_hello	hello;
	static uint8_t		buf[VGW_READ_GFX];
	static int		stop;
	/*
	 * A DRM capset (Mesa's struct virgl_renderer_capset_drm): wire
	 * format 1, the DRM device's version 1.6.0, i915's context, and
	 * its intel part: bus, device, function, revision, domain, PCI id.
	 */
	uint32_t		cap[12] = { 1, 1, 6, 0, VGFX_DRM_CONTEXT_I915,
				    0, 0, 2, 0, 4, 0, 0x4c8b };
	/*
	 * A Venus capset (Mesa's struct virgl_renderer_capset_venus, 160
	 * bytes): wire format 1, Vulkan 1.4's XML, its two extensions'
	 * spec version 1, blob id 0 taken; no extension mask (all of them),
	 * waits allowed, timelines, no guest VRAM.
	 */
	uint32_t		vcap[40] = { 1, (1 << 22) | (4 << 12), 1, 1,
				    1, [37] = 1, [38] = 1 };
	pid_t			pid, gpid = -1;
	ssize_t			n;
	int			ch, sv[2], rfd = -1, ws, gws, off = 0;
	int			capset = VGPU_CAPSET_DRM, end_submit = 0;
	int			slot = 0, screen = 0;
	int			fp[2] = { -1, -1 }, ip[2] = { -1, -1 };
	const char		*gfx = NULL, *path = NULL, *name = NULL;

	while ((ch = getopt(argc, argv, "+c:G:g:n:R:Ssx:")) != -1) {
		switch (ch) {
		case 'G':
			path = optarg;
			break;
		case 'n':
			name = optarg;
			break;
		case 'c':
			capset = num(optarg, 1, INT_MAX);
			break;
		case 'g':
			gfx = optarg;
			break;
		case 'R':
			rfd = num(optarg, 3, INT_MAX);
			break;
		case 'S':
			slot = 1;
			break;
		case 's':
			screen = 1;
			break;
		case 'x':
			end_submit = num(optarg, 1, INT_MAX);
			break;
		default:
			errx(2, USAGE);
		}
	}
	if (path != NULL)
		return (as_vmm_gfx(path, rfd, name, argc - optind, slot, vcap,
		    sizeof(vcap), cap, sizeof(cap)));
	if (rfd < 3 || rfd == GFX_FD || optind >= argc ||
	    (screen && (gfx == NULL || rfd == GFX_FRAME_FD ||
	    rfd == GFX_IMPORT_FD || rfd == D0_FRAME_FD ||
	    rfd == D0_IMPORT_FD)))
		errx(2, USAGE);
	/* The screen's channels: frame, dom0's end 0 takes descriptors;
	 * import, vmm-gfx's end 1 alone does (mon_gfx.c). */
	if (screen && (rights_pair(1, fp) != 0 || rights_pair(0, ip) != 0))
		err(1, "the screen's channels");
	if (vgfx_pair(sv) != 0)
		err(1, "socketpair");
	if (sv[1] == rfd) {
		if ((sv[1] = fcntl(rfd, F_DUPFD_CLOEXEC, 3)) == -1)
			err(1, "dup");
		(void)close(rfd);
	}
	if (sv[0] != rfd) {
		if (dup2(sv[0], rfd) == -1)
			err(1, "dup2");
		(void)close(sv[0]);
	} else if (fcntl(rfd, F_SETFD, 0) != 0)
		err(1, "fcntl");
	if (gfx != NULL) {
		/*
		 * The real vmm-gfx: its end, which takes no descriptor,
		 * on GFX_FD of a shell that runs gfxcmd.
		 */
		if (setsockopt(sv[1], SOL_SOCKET, SO_PASSRIGHTS, &off,
		    sizeof(off)) != 0)
			err(1, "SO_PASSRIGHTS");
		(void)fflush(stdout);
		if ((gpid = fork()) == -1)
			err(1, "fork");
		if (gpid == 0) {
			if (dup2(sv[1], GFX_FD) == -1 || close(rfd) != 0 ||
			    (screen && (fd_onto(fp[1], GFX_FRAME_FD) != 0 ||
			    fd_onto(ip[1], GFX_IMPORT_FD) != 0)))
				_exit(126);
			execl("/bin/sh", "sh", "-c", gfx, (char *)NULL);
			_exit(127);
		}
	} else if (vgfx_capset(sv[1], (uint32_t)capset, 0,
	    capset == VGPU_CAPSET_VENUS ? vcap : cap,
	    capset == VGPU_CAPSET_VENUS ? sizeof(vcap) : sizeof(cap)) != 0)
		err(1, "capset");
	(void)fflush(stdout);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		if (screen && (fd_onto(fp[0], D0_FRAME_FD) != 0 ||
		    fd_onto(ip[0], D0_IMPORT_FD) != 0))
			_exit(126);
		execvp(argv[optind], argv + optind);
		_exit(127);
	}
	(void)close(rfd);
	if (screen) {
		(void)close(fp[0]);
		(void)close(fp[1]);
		(void)close(ip[0]);
		(void)close(ip[1]);
	}
	if (gfx != NULL) {
		(void)close(sv[1]);
		if (waitpid(pid, &ws, 0) != pid ||
		    waitpid(gpid, &gws, 0) != gpid)
			err(1, "waitpid");
		printf("VGFX GFX EXIT %d\n", WIFEXITED(gws) ?
		    WEXITSTATUS(gws) : 128 + WTERMSIG(gws));
		(void)fflush(stdout);
		return (WIFEXITED(ws) ? WEXITSTATUS(ws) : 128 + WTERMSIG(ws));
	}
	memset(&st, 0, sizeof(st));
	/* The setup: the VMM's HELLO, naming the capset queued for it. */
	if ((n = vgfx_recv(sv[1], buf, SETUP_MS)) == sizeof(hello))
		memcpy(&hello, buf, sizeof(hello));
	if (n != sizeof(hello) || hello.hdr.type != VGW_HELLO ||
	    hello.version != VGW_VERSION || hello.capset != (uint32_t)capset) {
		printf("VGFX HELLO missing or wrong\n");
		st.bad = 1;
	} else
		vgfx_serve(sv[1], &st, &stop, 1, end_submit);
	printf("VGFX DONE msgs %llu ctx_create %llu ctx_destroy %llu "
	    "blob_create %llu map %llu submit %llu fence %llu bad %d\n",
	    (unsigned long long)st.msgs, (unsigned long long)st.ctx_create,
	    (unsigned long long)st.ctx_destroy,
	    (unsigned long long)st.blob_create, (unsigned long long)st.map,
	    (unsigned long long)st.submit,
	    (unsigned long long)st.fence, st.bad);
	(void)fflush(stdout);
	(void)close(sv[1]);
	if (waitpid(pid, &ws, 0) != pid)
		err(1, "waitpid");
	return (WIFEXITED(ws) ? WEXITSTATUS(ws) : 128 + WTERMSIG(ws));
}
#endif
