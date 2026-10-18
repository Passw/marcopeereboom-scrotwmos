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

#include "bin/swm-wl/wl_fchan.h"
#include "vmm/vgpu_frame.h"

#include <sys/socket.h>

#include <errno.h>
#include <string.h>
#include <unistd.h>

/*
 * A reply's control room: CMSG_SPACE rounds one int up to the cmsghdr's
 * alignment, so it holds two descriptors on a 64-bit box.  Each one past
 * the first is counted and closed; past what fits, the kernel drops them
 * and says MSG_CTRUNC.
 */
#define FCHAN_CMSG	CMSG_SPACE(sizeof(int))

void
fchan_init(struct fchan *fc, int fd)
{
	memset(fc, 0, sizeof(*fc));
	fc->fd = fd;
}

int
fchan_export(struct fchan *fc, const struct bus_buf_add *ba)
{
	struct vgf_export	ex;

	if (fc->fd < 0 || fc->out)
		return (-1);
	memset(&ex, 0, sizeof(ex));
	ex.hdr.type = VGF_EXPORT;
	ex.hdr.len = sizeof(ex);
	ex.hdr.seq = ++fc->seq;
	ex.res = (uint32_t)ba->res;
	/* A seqpacket send is whole or not at all; vmm-gfx reads one. */
	if (send(fc->fd, &ex, sizeof(ex), MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(ex))
		return (-1);
	fc->ba = *ba;
	fc->out = 1;
	return (0);
}

/* A timed-out EXPORT's number and res: forgotten, 1; else 0. */
static int
fchan_late(struct fchan *fc, uint64_t seq, uint32_t res)
{
	size_t	i;

	for (i = 0; i < FCHAN_LATE; i++)
		if (fc->late[i] != 0 && fc->late[i] == seq &&
		    fc->late_res[i] == res) {
			fc->late[i] = 0;
			return (1);
		}
	return (0);
}

static void
close_fds(const int *fds, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		(void)close(fds[i]);
}

/* A reply that breaks the protocol: what came closed, nothing out. */
static int
fchan_broke(struct fchan *fc, const int *fds, size_t n, const char *what,
    const char **why)
{
	close_fds(fds, n);
	fc->out = 0;
	*why = what;
	return (FCHAN_BROKE);
}

int
fchan_reply(struct fchan *fc, uint64_t epoch, int *fdp,
    struct bus_buf_add *ba, const char **why)
{
	struct vgf_export_reply	 rp;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*c;
	uint8_t			 buf[VGF_READ];
	union {
		struct cmsghdr	 h;
		char		 b[FCHAN_CMSG];
	}			 cm;
	int			 fds[FCHAN_CMSG / sizeof(int)];
	size_t			 nfd = 0, i, k;
	ssize_t			 n;

	*fdp = -1;
	*why = NULL;
	if (fc->fd < 0)
		return (FCHAN_NONE);
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	n = recvmsg(fc->fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
	    errno == EINTR))
		return (FCHAN_NONE);
	/* An empty message can carry descriptors too: taken first. */
	for (c = n < 0 ? NULL : CMSG_FIRSTHDR(&mh); c != NULL;
	    c = CMSG_NXTHDR(&mh, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
			continue;
		k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (i = 0; i < k && nfd < sizeof(fds) / sizeof(fds[0]); i++)
			memcpy(&fds[nfd++], CMSG_DATA(c) + i * sizeof(int),
			    sizeof(int));
	}
	if (n <= 0) {
		/* An end, or an empty message, which reads as one. */
		close_fds(fds, nfd);
		fc->out = 0;
		return (FCHAN_ENDED);
	}
	if (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC))
		return (fchan_broke(fc, fds, nfd, "a reply cut short", why));
	if (nfd > 1)
		return (fchan_broke(fc, fds, nfd, "a reply with more than one "
		    "descriptor", why));
	if (vgf_check(buf, (size_t)n) != VGF_EXPORT_REPLY)
		return (fchan_broke(fc, fds, nfd, "a reply not an EXPORT_REPLY "
		    "of its length", why));
	memcpy(&rp, buf, sizeof(rp));
	if ((rp.code == VGF_OK) != (nfd == 1) || rp.code < VGF_OK ||
	    rp.code > VGF_FAILED)
		return (fchan_broke(fc, fds, nfd, "a reply whose descriptor is "
		    "not its code's", why));
	/* vmm-gfx answers in order: a late reply comes before the next. */
	if (fchan_late(fc, rp.hdr.seq, rp.res)) {
		close_fds(fds, nfd);
		return (FCHAN_NONE);
	}
	if (!fc->out || rp.hdr.seq != fc->seq ||
	    rp.res != (uint32_t)fc->ba.res)
		return (fchan_broke(fc, fds, nfd, "a reply to no EXPORT", why));
	*ba = fc->ba;
	fc->out = 0;
	memset(&fc->ba, 0, sizeof(fc->ba));
	/* Its BUF_ADD was of an epoch dom0 has left: no buffer, no blame. */
	if (ba->epoch != epoch) {
		close_fds(fds, nfd);
		return (FCHAN_NONE);
	}
	switch (rp.code) {
	case VGF_OK:
		*fdp = fds[0];
		return (FCHAN_BUF);
	case VGF_UNKNOWN:
		*why = "a resource the VM does not have";
		return (FCHAN_REFUSED);
	case VGF_KIND:
		*why = "a resource not made to share";
		return (FCHAN_REFUSED);
	default:
		return (FCHAN_FAILED);
	}
}

void
fchan_timeout(struct fchan *fc)
{
	if (!fc->out)
		return;
	fc->out = 0;
	/* The oldest goes: a third timeout is a third refusal anyway. */
	fc->late[1] = fc->late[0];
	fc->late_res[1] = fc->late_res[0];
	fc->late[0] = fc->seq;
	fc->late_res[0] = (uint32_t)fc->ba.res;
	memset(&fc->ba, 0, sizeof(fc->ba));
}

void
fchan_close(struct fchan *fc)
{
	if (fc->fd >= 0)
		(void)close(fc->fd);
	fchan_init(fc, -1);
}
