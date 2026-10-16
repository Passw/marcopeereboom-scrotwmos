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
 *	vgfx_fake [-c capset] [-g gfxcmd] -R fd cmd [arg ...]
 *
 * runs cmd with the VMM's end of a fresh pair on fd -- cmd is the
 * launcher of a swm-vmm given -G nctx (or venus, -c 4) -R fd -- the
 * capset queued for its setup, and serves the other end until the VMM
 * hangs up: each CTX_CREATE said on stdout as
 *
 *	VGFX CTX_CREATE ctx C capset S name N
 *
 * C the VMM's handle for the context, not the guest's id (vgpu_wire.h),
 * and at the end what it got, VGFX DONE ..., then cmd's exit status as
 * its own.
 *
 * With -g the peer is not the fake but the real vmm-gfx: gfxcmd, run by
 * sh with the other end on fd 3, which takes no descriptor either, and
 * the VMM's end closed.  Then what it says is its own, and at the end
 *
 *	VGFX GFX EXIT n
 *
 * its exit status, then cmd's as this one's own.
 */

#include "regress/vgfx_fake.h"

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
	int	off = 0;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if (setsockopt(sv[0], SOL_SOCKET, SO_PASSRIGHTS, &off,
	    sizeof(off)) != 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-1);
	}
	return (0);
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

/*
 * One message at work.  SUBMIT's pieces must come in order, each where
 * the last ended, the last at the total.  -1 when it broke the protocol,
 * 1 when an answer could not be sent: the VMM hung up.
 */
static int
serve_one(int fd, const uint8_t *buf, struct vgfx_stats *st,
    uint32_t *soff, int verbose)
{
	struct vgw_hdr		h;
	struct vgw_ctx_create	c;
	struct vgw_submit	s;
	struct vgw_fence	f;

	memcpy(&h, buf, sizeof(h));
	st->msgs++;
	switch (h.type) {
	case VGW_CTX_CREATE:
		memcpy(&c, buf, sizeof(c));
		st->ctx_create++;
		st->last_capset = c.capset;
		if (verbose) {
			printf("VGFX CTX_CREATE ctx %u capset %u name %.*s\n",
			    c.ctx, c.capset, (int)(c.nlen > VGW_NAME_MAX ?
			    VGW_NAME_MAX : c.nlen), c.name);
			(void)fflush(stdout);
		}
		return (vgfx_reply(fd, h.seq, VGPU_RESP_OK_NODATA) != 0);
	case VGW_BLOB_CREATE:
		st->blob_create++;
		return (vgfx_reply(fd, h.seq, VGPU_RESP_OK_NODATA) != 0);
	case VGW_FENCE:
		memcpy(&f, buf, sizeof(f));
		st->fence++;
		return (vgfx_signal(fd, f.ctx, f.ring, f.fence) != 0);
	case VGW_SUBMIT:
		memcpy(&s, buf, sizeof(s));
		if (s.off != *soff || s.size > s.total - s.off)
			return (-1);
		*soff = s.off + s.size == s.total ? 0 : s.off + s.size;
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
		st->res_unref++;
		return (0);
	default:
		return (-1);
	}
}

void
vgfx_serve(int fd, struct vgfx_stats *st, const int *stop, int verbose)
{
	uint8_t		buf[VGW_READ_GFX];
	uint32_t	soff = 0;
	ssize_t		n;
	int		rv = 0;

	while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE)) {
		if ((n = vgfx_recv(fd, buf, 100)) == -1)
			continue;
		if (n == 0)
			return;
		if (n < 0 ||
		    (rv = serve_one(fd, buf, st, &soff, verbose)) < 0) {
			st->bad++;
			return;
		}
		if (rv > 0)
			return;
	}
}

#ifdef VGFX_FAKE_MAIN
#define SETUP_MS	10000	/* the VMM's HELLO, at most */
#define USAGE		"usage: vgfx_fake [-c capset] [-g gfxcmd] -R fd cmd ..."
#define GFX_FD		3	/* the real vmm-gfx's -R, under -g */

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
	 * A DRM capset's head (Mesa's struct virgl_renderer_capset_drm):
	 * wire format 1, the DRM device's version 1.6.0, i915's context.
	 */
	uint32_t		cap[8] = { 1, 1, 6, 0, VGFX_DRM_CONTEXT_I915,
				    0, 0, 0 };
	pid_t			pid, gpid = -1;
	ssize_t			n;
	int			ch, sv[2], rfd = -1, ws, gws, off = 0;
	int			capset = VGPU_CAPSET_DRM;
	const char		*gfx = NULL;

	while ((ch = getopt(argc, argv, "+c:g:R:")) != -1) {
		switch (ch) {
		case 'c':
			capset = num(optarg, 1, INT_MAX);
			break;
		case 'g':
			gfx = optarg;
			break;
		case 'R':
			rfd = num(optarg, 3, INT_MAX);
			break;
		default:
			errx(2, USAGE);
		}
	}
	if (rfd < 3 || rfd == GFX_FD || optind >= argc)
		errx(2, USAGE);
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
		 * The real vmm-gfx: its end, which takes no descriptor
		 * either, on GFX_FD of a shell that runs gfxcmd.
		 */
		if (setsockopt(sv[1], SOL_SOCKET, SO_PASSRIGHTS, &off,
		    sizeof(off)) != 0)
			err(1, "SO_PASSRIGHTS");
		(void)fflush(stdout);
		if ((gpid = fork()) == -1)
			err(1, "fork");
		if (gpid == 0) {
			if (dup2(sv[1], GFX_FD) == -1 || close(rfd) != 0)
				_exit(126);
			execl("/bin/sh", "sh", "-c", gfx, (char *)NULL);
			_exit(127);
		}
	} else if (vgfx_capset(sv[1], (uint32_t)capset, 0, cap,
	    sizeof(cap)) != 0)
		err(1, "capset");
	(void)fflush(stdout);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		execvp(argv[optind], argv + optind);
		_exit(127);
	}
	(void)close(rfd);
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
		vgfx_serve(sv[1], &st, &stop, 1);
	printf("VGFX DONE msgs %llu ctx_create %llu ctx_destroy %llu "
	    "blob_create %llu submit %llu fence %llu bad %d\n",
	    (unsigned long long)st.msgs, (unsigned long long)st.ctx_create,
	    (unsigned long long)st.ctx_destroy,
	    (unsigned long long)st.blob_create, (unsigned long long)st.submit,
	    (unsigned long long)st.fence, st.bad);
	(void)fflush(stdout);
	(void)close(sv[1]);
	if (waitpid(pid, &ws, 0) != pid)
		err(1, "waitpid");
	return (WIFEXITED(ws) ? WEXITSTATUS(ws) : 128 + WTERMSIG(ws));
}
#endif
