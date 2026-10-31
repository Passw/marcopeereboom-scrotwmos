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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* POLLRDHUP */
#endif

#include "lib/libsession/net_rec.h"

#include <sys/ioctl.h>
#include <sys/socket.h>

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

ssize_t
net_fds_send(int s, const void *buf, size_t len, const int *fds, int nfd,
    int flags)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(NET_REC_FDS * sizeof(int))];
	} cm;
	struct msghdr	msg;
	struct iovec	iov;

	if (nfd < 0 || nfd > NET_REC_FDS) {
		errno = EINVAL;
		return (-1);
	}
	iov.iov_base = (void *)(uintptr_t)buf;	/* sendmsg reads it */
	iov.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (nfd > 0) {
		memset(&cm, 0, sizeof(cm));
		cm.h.cmsg_level = SOL_SOCKET;
		cm.h.cmsg_type = SCM_RIGHTS;
		cm.h.cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
		memcpy(CMSG_DATA(&cm.h), fds, (size_t)nfd * sizeof(int));
		msg.msg_control = cm.b;
		msg.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
	}
	return (sendmsg(s, &msg, flags));
}

ssize_t
net_fds_recv(int s, void *buf, size_t len, int fds[NET_REC_FDS], int *nfd,
    int flags)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(NET_REC_FDS * sizeof(int))];
	} cm;
	struct cmsghdr		*c;
	struct msghdr		 msg;
	struct iovec		 iov;
	ssize_t			 n;
	int			 i;

	*nfd = 0;
	iov.iov_base = buf;
	iov.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	/*
	 * Room for two descriptors: a third comes as MSG_CTRUNC, and the
	 * kernel closes what did not fit.  One control message at most fits,
	 * so only the first is read: any other that comes first (a
	 * credential, a timestamp) leaves no room for a descriptor after it,
	 * and the kernel drops that one.  The leak-freedom rests on this
	 * exact size; a larger buffer would install descriptors behind a
	 * message nobody reads.  AF_UNIX sends SOL_SOCKET messages alone,
	 * and cmsg_len is the kernel's, inside this buffer, so *nfd is at
	 * most NET_REC_FDS.
	 */
	if ((n = recvmsg(s, &msg, flags)) == -1)
		return (-1);
	/* The descriptors that came, whatever else, so no path leaks one. */
	c = CMSG_FIRSTHDR(&msg);
	if (c != NULL && (c->cmsg_type == SCM_RIGHTS ||
	    c->cmsg_type == SCM_PIDFD)) {
		*nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		memcpy(fds, CMSG_DATA(c), (size_t)*nfd * sizeof(int));
	}
	if ((msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
	    (c != NULL && c->cmsg_type != SCM_RIGHTS)) {
		for (i = 0; i < *nfd; i++)
			(void)close(fds[i]);
		errno = (msg.msg_flags & MSG_CTRUNC) != 0 ? EINVAL : EPROTO;
		*nfd = 0;
		return (-1);
	}
	return (n);
}

int
net_peer_gone(int fd)
{
	struct pollfd	q;
	int		inq = 0;

	q.fd = fd;
	q.events = POLLRDHUP;
	q.revents = 0;
	(void)poll(&q, 1, 0);
	(void)ioctl(fd, FIONREAD, &inq);
	return ((q.revents & (POLLHUP | POLLRDHUP)) != 0 && inq == 0);
}

int
net_rec_send_fds(int s, const void *rec, size_t len, const int *fds, int nfd)
{
	return (net_fds_send(s, rec, len, fds, nfd,
	    MSG_DONTWAIT | MSG_NOSIGNAL) == -1 ? -1 : 0);
}

int
net_rec_send(int s, const void *rec, size_t len, int fd)
{
	return (net_rec_send_fds(s, rec, len, &fd, fd != -1));
}

int
net_rec_recv_fds(int s, void *rec, size_t len, int fds[2], int *nfd)
{
	ssize_t	n;
	int	i;

	memset(rec, 0, len);
	if ((n = net_fds_recv(s, rec, len, fds, nfd,
	    MSG_DONTWAIT | MSG_CMSG_CLOEXEC)) == -1)
		return (-1);	/* EAGAIN: none waiting; else recvmsg's */
	/* An empty record reads as EOF does; the socket tells them apart. */
	if (n == 0 && *nfd == 0 && net_peer_gone(s)) {
		errno = ENOTCONN;	/* the peer closed its end */
		return (-1);
	}
	if (n != (ssize_t)len) {
		for (i = 0; i < *nfd; i++)
			(void)close(fds[i]);
		errno = EPROTO;
		*nfd = 0;
		return (-1);
	}
	return (0);
}

int
net_rec_recv(int s, void *rec, size_t len, int *fd)
{
	int	fds[2], nfd, i;

	*fd = -1;
	if (net_rec_recv_fds(s, rec, len, fds, &nfd) != 0) {
		if (errno == EINVAL)
			errno = EPROTO;
		return (-1);
	}
	if (nfd > 1) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		errno = EPROTO;
		return (-1);
	}
	if (nfd == 1)
		*fd = fds[0];
	return (0);
}
