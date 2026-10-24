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

#include "lib/libbus/bus_conn.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>

/* Timeout for poll() when EAGAIN on a nonblocking write (ms). */
#define WRITE_POLL_TIMEOUT_MS	1000

/*
 * Read exactly len bytes.  Returns 0 on success, -1 on error/EOF.
 */
static int
readn(int fd, void *buf, size_t len)
{
	uint8_t		*p;
	size_t		 left;
	ssize_t		 n;

	p = buf;
	left = len;
	while (left > 0) {
		n = read(fd, p, left);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (n == 0)
			return (-1);	/* EOF */
		p += n;
		left -= (size_t)n;
	}
	return (0);
}

/*
 * Write exactly len bytes.  Returns 0 on success, -1 on error.
 *
 * Handles EAGAIN on nonblocking fds by polling for writability
 * with a bounded timeout.  This avoids silently dropping messages
 * when the socket buffer is momentarily full.
 */
static int
writen(const struct bus_conn *conn, const void *buf, size_t len)
{
	const uint8_t	*p;
	struct pollfd	 pfd;
	size_t		 left;
	ssize_t		 n;
	int		 fd;

	fd = conn->fd;
	p = buf;
	left = len;
	while (left > 0) {
		/*
		 * send, not write, on a socket: MSG_NOSIGNAL turns a
		 * dead peer into EPIPE instead of SIGPIPE — no caller
		 * should have to remember a process-wide disposition
		 * to survive a hangup.  A byte stream has no such
		 * flag; its owner arranges for SIGPIPE itself.
		 */
		if (conn->stream)
			n = write(fd, p, left);
		else
			n = send(fd, p, left, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				int	pret;

				pfd.fd = fd;
				pfd.events = POLLOUT;
				pret = poll(&pfd, 1, WRITE_POLL_TIMEOUT_MS);
				if (pret < 0 && errno == EINTR)
					continue;
				if (pret <= 0)
					return (-1);
				continue;
			}
			return (-1);
		}
		if (n == 0)
			return (-1);	/* no progress */
		p += n;
		left -= (size_t)n;
	}
	return (0);
}

void
bus_conn_init(struct bus_conn *conn, int fd, int role)
{
	struct stat	st;

	memset(conn, 0, sizeof(*conn));
	conn->fd = fd;
	conn->recv_fd = -1;

	/*
	 * Role must be COMPOSITOR or SESSION.  An invalid role
	 * silently disables direction enforcement — catch it now.
	 */
	if (role != BUS_ROLE_COMPOSITOR && role != BUS_ROLE_SESSION)
		abort();
	conn->role = role;

	/*
	 * A socket carries descriptors and takes MSG_NOSIGNAL; a
	 * byte stream (a guest's virtio-console port) does neither.
	 * Judged once, here: an fd that cannot be judged is treated
	 * as a socket, and fails as one the first time it is used.
	 */
	conn->stream = fstat(fd, &st) == 0 && !S_ISSOCK(st.st_mode);
}

/*
 * Send a header and its payload as one gathered write.  hdr->len names
 * the payload length; the sequence number is stamped here.  payload may
 * point anywhere (the bus_msg union or a caller-owned buffer such as a
 * keymap), so this is the one path both fixed and out-of-line payloads
 * take.  Returns 0 on success, -1 on error.
 */
static int
conn_send_gather(struct bus_conn *conn, struct bus_hdr *hdr,
    const void *payload)
{
	struct iovec	iov[2];
	ssize_t		total, n;
	int		iovcnt;

	/* Behind a queue, a direct send would pass what waits in it. */
	if (conn->out_len > conn->out_off) {
		errno = EBUSY;
		return (-1);
	}
	/* Stamp sequence number on the caller's header copy. */
	hdr->seq = conn->send_seq++;

	iov[0].iov_base = hdr;
	iov[0].iov_len = sizeof(*hdr);
	iovcnt = 1;
	total = (ssize_t)sizeof(*hdr);

	if (hdr->len > 0) {
		/* POSIX iov_base is void*, not const void*; cast is safe. */
		iov[1].iov_base = (void *)payload;
		iov[1].iov_len = (size_t)hdr->len;
		iovcnt = 2;
		total += (ssize_t)hdr->len;
	}

	/*
	 * One gathered send: it avoids the partial-header-then-fail
	 * desync that two separate writes create, and MSG_NOSIGNAL
	 * keeps a dead peer an EPIPE, never a SIGPIPE.  Fall back to
	 * writen for the remainder if needed.  A byte stream gathers
	 * with writev, which has no flag to give.
	 *
	 * Handle EAGAIN on nonblocking fds by polling for writability.
	 */
	for (;;) {
		struct msghdr	mh;

		if (conn->stream) {
			n = writev(conn->fd, iov, iovcnt);
		} else {
			memset(&mh, 0, sizeof(mh));
			mh.msg_iov = iov;
			mh.msg_iovlen = iovcnt;
			n = sendmsg(conn->fd, &mh, MSG_NOSIGNAL);
		}
		if (n >= 0)
			break;
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			struct pollfd	pfd;

			pfd.fd = conn->fd;
			pfd.events = POLLOUT;
			if (poll(&pfd, 1, WRITE_POLL_TIMEOUT_MS) <= 0)
				return (-1);
			continue;
		}
		return (-1);
	}
	if (n == total)
		return (0);

	/* Partial writev — finish with writen on the remainder. */
	{
		size_t	off;

		off = (size_t)n;

		/*
		 * The partial write may have split across the header
		 * and payload.  If the header is fully written, finish
		 * the payload.  Otherwise, finish the header first.
		 */
		if (off < sizeof(*hdr)) {
			if (writen(conn, (const uint8_t *)hdr + off,
			    sizeof(*hdr) - off) != 0)
				return (-1);
			off = sizeof(*hdr);
		}
		if (hdr->len > 0) {
			size_t	payload_off;

			payload_off = off - sizeof(*hdr);
			if (writen(conn,
			    (const uint8_t *)payload + payload_off,
			    (size_t)hdr->len - payload_off) != 0)
				return (-1);
		}
	}

	return (0);
}

int
bus_conn_send(struct bus_conn *conn, const struct bus_msg *msg)
{
	struct bus_hdr	hdr;

	/* Validate before sending — defense in depth. */
	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0)
		return (-1);

	hdr = msg->hdr;
	return (conn_send_gather(conn, &hdr, &msg->u));
}

int
bus_conn_send_keymap(struct bus_conn *conn, const char *keymap, size_t size)
{
	struct bus_keymap	km;
	struct bus_hdr		hdr;

	km.size = size;
	if (keymap == NULL || bus_msg_validate_keymap(&km) != 0)
		return (-1);

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_KEYMAP;
	hdr.len = size;
	return (conn_send_gather(conn, &hdr, keymap));
}

int
bus_conn_recv(struct bus_conn *conn, struct bus_msg *msg)
{
	memset(msg, 0, sizeof(*msg));

	if (readn(conn->fd, &msg->hdr, sizeof(msg->hdr)) != 0)
		return (-1);

	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0)
		return (-1);

	/*
	 * Read payload before any further checks.  The header is
	 * already consumed from the stream; if we reject below and
	 * return without reading, the payload bytes stay in the
	 * socket buffer and the next recv() parses them as a header
	 * — a stream desync that an attacker can exploit.
	 */
	if (msg->hdr.len > 0) {
		if (readn(conn->fd, &msg->u, (size_t)msg->hdr.len) != 0)
			return (-1);
	}

	/*
	 * Direction enforcement.  A compositor-role connection only
	 * accepts messages directed to the compositor (or bidirectional).
	 * A session-role connection only accepts messages directed to
	 * the session.  This prevents a compromised session daemon
	 * from sending SHUTDOWN, KEY, or POINTER.
	 */
	{
		int	dir;

		dir = bus_msg_direction(msg->hdr.type);
		if (conn->role == BUS_ROLE_COMPOSITOR &&
		    !(dir & BUS_DIR_TO_COMPOSITOR))
			return (-1);
		if (conn->role == BUS_ROLE_SESSION &&
		    !(dir & BUS_DIR_TO_SESSION))
			return (-1);
	}

	/*
	 * Reject HELLO/HELLO_ACK after handshake.  These are
	 * handshake-only messages; a post-handshake replay could
	 * overwrite peer version or confuse state machines.
	 */
	if (conn->handshake_done &&
	    (msg->hdr.type == BUS_MSG_HELLO ||
	     msg->hdr.type == BUS_MSG_HELLO_ACK))
		return (-1);

	/*
	 * Validate sequence number ordering.  The first recv accepts
	 * any seq (the peer starts at whatever send_seq it had after
	 * handshake).  After that, seq must increment monotonically.
	 *
	 * A separate recv_started flag prevents a peer from replaying
	 * seq=0 on every message to bypass validation.
	 */
	if (conn->recv_started && msg->hdr.seq != conn->recv_seq + 1)
		return (-1);

	conn->recv_seq = msg->hdr.seq;
	conn->recv_started = 1;
	return (0);
}

int
bus_conn_hello_send(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_HELLO;
	msg.hdr.len = sizeof(msg.u.hello);
	msg.u.hello.endian = BUS_ENDIAN_MAGIC;
	msg.u.hello.version_major = BUS_VERSION_MAJOR;
	msg.u.hello.version_minor = BUS_VERSION_MINOR;
	return (bus_conn_send(conn, &msg));
}

int
bus_conn_hello_take(struct bus_conn *conn, const struct bus_msg *msg)
{
	if (msg->hdr.type != BUS_MSG_HELLO_ACK)
		return (-1);

	/* Check endian FIRST — status field is garbage if byte-swapped. */
	if (msg->u.hello_ack.endian != BUS_ENDIAN_MAGIC)
		return (-1);

	if (msg->u.hello_ack.status != 0)
		return (-1);

	conn->peer_major = msg->u.hello_ack.version_major;
	conn->peer_minor = msg->u.hello_ack.version_minor;

	/* Major version must match. */
	if (conn->peer_major != BUS_VERSION_MAJOR)
		return (-1);

	conn->handshake_done = 1;

	return (0);
}

int
bus_conn_handshake_client(struct bus_conn *conn)
{
	struct bus_msg	msg;

	if (bus_conn_hello_send(conn) != 0 || bus_conn_recv(conn, &msg) != 0)
		return (-1);
	return (bus_conn_hello_take(conn, &msg));
}

int
bus_conn_handshake_server(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* Wait for HELLO. */
	if (bus_conn_recv(conn, &msg) != 0)
		return (-1);

	if (msg.hdr.type != BUS_MSG_HELLO)
		return (-1);

	/* Check endian. */
	if (msg.u.hello.endian != BUS_ENDIAN_MAGIC)
		return (-1);

	conn->peer_major = msg.u.hello.version_major;
	conn->peer_minor = msg.u.hello.version_minor;

	/* Major version must match. */
	if (conn->peer_major != BUS_VERSION_MAJOR)
		return (-1);

	/* Send HELLO_ACK. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_HELLO_ACK;
	msg.hdr.len = sizeof(msg.u.hello_ack);
	msg.u.hello_ack.endian = BUS_ENDIAN_MAGIC;
	msg.u.hello_ack.version_major = BUS_VERSION_MAJOR;
	msg.u.hello_ack.version_minor = BUS_VERSION_MINOR;
	msg.u.hello_ack.status = 0;

	if (bus_conn_send(conn, &msg) != 0)
		return (-1);

	conn->handshake_done = 1;

	return (0);
}

int
bus_conn_ping(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.len = 0;

	if (bus_conn_send(conn, &msg) != 0)
		return (-1);

	if (bus_conn_recv(conn, &msg) != 0)
		return (-1);

	if (msg.hdr.type != BUS_MSG_PONG)
		return (-1);

	return (0);
}

int
bus_conn_fd(const struct bus_conn *conn)
{
	return (conn->fd);
}

/*
 * One sendmsg of iov with fd beside it (SCM_RIGHTS): the bytes sent, or
 * -1.  The fd goes with the first of them, however few are sent.
 */
static ssize_t
send_rights(int sock, struct iovec *iov, int iovcnt, int fd, int flags)
{
	struct msghdr	mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	struct cmsghdr	*cp;

	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = iov;
	mh.msg_iovlen = iovcnt;

	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	cp = &cmsg_buf.align;
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &fd, sizeof(int));
	mh.msg_control = cmsg_buf.buf;
	mh.msg_controllen = CMSG_SPACE(sizeof(int));

	return (sendmsg(sock, &mh, MSG_NOSIGNAL | flags));
}

int
bus_conn_send_fd(struct bus_conn *conn, const struct bus_msg *msg, int fd)
{
	struct bus_hdr	hdr;
	struct iovec	iov[2];
	ssize_t		total, n;
	int		iovcnt;

	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0)
		return (-1);

	/* No descriptor to pass: this is a plain send. */
	if (fd < 0)
		return (bus_conn_send(conn, msg));
	if (conn->out_len > conn->out_off) {
		errno = EBUSY;
		return (-1);
	}

	/* A byte stream carries bytes; the descriptor cannot cross. */
	if (conn->stream) {
		errno = ENOTSOCK;
		return (-1);
	}

	hdr = msg->hdr;
	hdr.seq = conn->send_seq++;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iovcnt = 1;
	total = (ssize_t)sizeof(hdr);

	if (hdr.len > 0) {
		iov[1].iov_base = (void *)&msg->u;
		iov[1].iov_len = (size_t)hdr.len;
		iovcnt = 2;
		total += (ssize_t)hdr.len;
	}

	for (;;) {
		n = send_rights(conn->fd, iov, iovcnt, fd, 0);
		if (n >= 0)
			break;
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			struct pollfd	pfd;

			pfd.fd = conn->fd;
			pfd.events = POLLOUT;
			if (poll(&pfd, 1, WRITE_POLL_TIMEOUT_MS) <= 0)
				return (-1);
			continue;
		}
		return (-1);
	}
	if (n == total)
		return (0);

	/* Partial sendmsg — fd is already delivered, finish data. */
	{
		size_t	off;

		off = (size_t)n;
		if (off < sizeof(hdr)) {
			if (writen(conn, (const uint8_t *)&hdr + off,
			    sizeof(hdr) - off) != 0)
				return (-1);
			off = sizeof(hdr);
		}
		if (hdr.len > 0) {
			size_t	poff;

			poff = off - sizeof(hdr);
			if (writen(conn,
			    (const uint8_t *)&msg->u + poff,
			    (size_t)hdr.len - poff) != 0)
				return (-1);
		}
	}

	return (0);
}

/*
 * The first descriptor SCM_RIGHTS brought, or -1.  Every other one the
 * kernel installed -- a second in the same message (the buffer's
 * alignment has room for two), or what fit before a truncation -- is
 * closed here, so none leaks.
 */
static int
cmsg_take(struct msghdr *mh)
{
	struct cmsghdr	*cp;
	size_t		 i, n;
	int		 fd, keep = -1;

	for (cp = CMSG_FIRSTHDR(mh); cp != NULL; cp = CMSG_NXTHDR(mh, cp)) {
		n = cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS && cp->cmsg_len >= CMSG_LEN(0) ?
		    (cp->cmsg_len - CMSG_LEN(0)) / sizeof(int) : 0;
		for (i = 0; i < n; i++) {
			memcpy(&fd, CMSG_DATA(cp) + i * sizeof(int),
			    sizeof(fd));
			if (keep < 0)
				keep = fd;
			else
				(void)close(fd);
		}
	}
	return (keep);
}

int
bus_conn_recv_fd(struct bus_conn *conn, struct bus_msg *msg, int *fd)
{
	struct iovec	iov;
	struct msghdr	mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	ssize_t		n;

	*fd = -1;
	memset(msg, 0, sizeof(*msg));

	/*
	 * Read header via recvmsg to extract any SCM_RIGHTS fd.
	 * Limit to sizeof(bus_hdr) so we don't consume payload
	 * bytes from the next message on the stream.  A byte stream
	 * is read plainly: nothing rides beside its bytes.
	 */
	iov.iov_base = &msg->hdr;
	iov.iov_len = sizeof(msg->hdr);
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	mh.msg_control = cmsg_buf.buf;
	mh.msg_controllen = sizeof(cmsg_buf.buf);

	if (conn->stream)
		n = read(conn->fd, &msg->hdr, sizeof(msg->hdr));
	else
		n = recvmsg(conn->fd, &mh, MSG_CMSG_CLOEXEC);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return (1);
		return (-1);
	}

	/*
	 * Take the fd at once -- it must be closed on any failure -- and
	 * refuse a message whose ancillary data the kernel truncated: more
	 * came than one fd.
	 */
	if (!conn->stream) {
		*fd = cmsg_take(&mh);
		if (mh.msg_flags & MSG_CTRUNC)
			goto fail;
	}

	/* Complete partial header read. */
	{
		size_t	nread;

		nread = (size_t)n;
		if (nread < sizeof(msg->hdr)) {
			if (readn(conn->fd,
			    (uint8_t *)&msg->hdr + nread,
			    sizeof(msg->hdr) - nread) != 0)
				goto fail;
		}
	}

	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0)
		goto fail;

	/* Read payload. */
	if (msg->hdr.len > 0) {
		if (readn(conn->fd, &msg->u, (size_t)msg->hdr.len) != 0)
			goto fail;
	}

	/* Same post-read checks as bus_conn_recv. */
	{
		int	dir;

		dir = bus_msg_direction(msg->hdr.type);
		if (conn->role == BUS_ROLE_COMPOSITOR &&
		    !(dir & BUS_DIR_TO_COMPOSITOR))
			goto fail;
		if (conn->role == BUS_ROLE_SESSION &&
		    !(dir & BUS_DIR_TO_SESSION))
			goto fail;
	}

	if (conn->handshake_done &&
	    (msg->hdr.type == BUS_MSG_HELLO ||
	     msg->hdr.type == BUS_MSG_HELLO_ACK))
		goto fail;

	if (conn->recv_started && msg->hdr.seq != conn->recv_seq + 1)
		goto fail;

	conn->recv_seq = msg->hdr.seq;
	conn->recv_started = 1;
	return (0);

fail:
	if (*fd >= 0) {
		(void)close(*fd);
		*fd = -1;
	}
	return (-1);
}

int
bus_conn_set_nonblock(struct bus_conn *conn)
{
	int	flags;

	flags = fcntl(conn->fd, F_GETFL);
	if (flags < 0)
		return (-1);
	if (fcntl(conn->fd, F_SETFL, flags | O_NONBLOCK) != 0)
		return (-1);

	/* Reset recv buffer state. */
	conn->recv_off = 0;
	conn->recv_have_hdr = 0;

	return (0);
}

/*
 * Drop a pending in-band keymap.  free(NULL) is a no-op, so this is
 * safe on any message, keymap or not.
 */
static void
keymap_reset(struct bus_conn *conn)
{
	free(conn->recv_keymap);
	conn->recv_keymap = NULL;
	conn->recv_keymap_len = 0;
}

/*
 * Nonblocking receive.  Accumulates partial reads across calls.
 *
 * State machine:
 *   1. Read header bytes (sizeof(bus_hdr)).
 *   2. Once header is complete, validate it.
 *   3. Read payload bytes (hdr.len).
 *   4. Validate direction, sequence, etc.
 *   5. Return 0 with complete message.
 *
 * Returns 0 (message ready), 1 (incomplete), -1 (error).
 */
static int
recv_nb(struct bus_conn *conn, struct bus_msg *msg)
{
	struct bus_hdr	*hdr;
	uint8_t		*buf;
	size_t		 need;
	ssize_t		 n;

	/*
	 * recv_u is a union guaranteeing alignment for bus_hdr
	 * access, so this cast is safe (no strict-aliasing violation).
	 */
	buf = conn->recv_u.buf;
	hdr = (struct bus_hdr *)buf;

	/*
	 * Phase 1: accumulate header bytes.  Use recvmsg so an
	 * SCM_RIGHTS fd sent with the message (an SHM_CREATE memfd) is
	 * captured instead of being silently closed by the kernel; the
	 * fd arrives with the first byte of the message.  A byte stream
	 * is read plainly: nothing rides beside its bytes.
	 */
	if (!conn->recv_have_hdr) {
		struct msghdr	 mh;
		struct iovec	 iov;
		int		 nfd;
		union {
			struct cmsghdr	align;
			uint8_t		buf[CMSG_SPACE(sizeof(int))];
		} cmsg;

		/*
		 * A new message: an fd the caller never took from the one
		 * before is forfeit, so the fd held at its end is its own.
		 */
		if (conn->recv_off == 0 && conn->recv_fd >= 0) {
			(void)close(conn->recv_fd);
			conn->recv_fd = -1;
		}
		need = sizeof(struct bus_hdr) - conn->recv_off;
		memset(&mh, 0, sizeof(mh));
		memset(&cmsg, 0, sizeof(cmsg));
		iov.iov_base = buf + conn->recv_off;
		iov.iov_len = need;
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cmsg.buf;
		mh.msg_controllen = sizeof(cmsg.buf);

		if (conn->stream)
			n = read(conn->fd, buf + conn->recv_off, need);
		else
			n = recvmsg(conn->fd, &mh, MSG_CMSG_CLOEXEC);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return (1);
			if (errno == EINTR)
				return (1);
			return (-1);
		}
		if (n == 0)
			return (-1);	/* EOF */

		/*
		 * One pending fd at a time; a handler that never took the
		 * previous one forfeits it.  Truncated control data fails
		 * the receive, as in bus_conn_recv_fd, and the fd goes with
		 * it (bus_conn_recv_nb).
		 */
		if (!conn->stream) {
			if ((nfd = cmsg_take(&mh)) >= 0) {
				if (conn->recv_fd >= 0)
					(void)close(conn->recv_fd);
				conn->recv_fd = nfd;
			}
			if (mh.msg_flags & MSG_CTRUNC)
				return (-1);
		}

		conn->recv_off += (size_t)n;
		if (conn->recv_off < sizeof(struct bus_hdr))
			return (1);	/* still need more header bytes */

		/*
		 * Header complete — validate.  KEYMAP is the one
		 * variable-length message: its payload is the keymap
		 * text, too large for the union, so the exact-length
		 * rule does not apply and it is bounded by its own
		 * maximum and read out-of-line into a heap buffer.
		 */
		if (hdr->type == BUS_MSG_KEYMAP) {
			/*
			 * A keymap only ever travels to a session
			 * (BUS_DIR_TO_SESSION).  Refuse it on a
			 * compositor-role connection here, before the
			 * allocation, so a session peer cannot make this
			 * side churn up to BUS_KEYMAP_MAX per message it
			 * was never allowed to send.  The completion path
			 * enforces the same direction rule for every other
			 * message, but for the keymap that check would come
			 * after the buffer was already taken and read.
			 */
			if (conn->role == BUS_ROLE_COMPOSITOR) {
				conn->recv_off = 0;
				return (-1);
			}
			if (hdr->len < 1 || hdr->len > BUS_KEYMAP_MAX) {
				conn->recv_off = 0;
				return (-1);
			}
			/* A prior keymap the caller never took is forfeit. */
			free(conn->recv_keymap);
			conn->recv_keymap = malloc((size_t)hdr->len);
			if (conn->recv_keymap == NULL) {
				conn->recv_keymap_len = 0;
				conn->recv_off = 0;
				return (-1);
			}
			conn->recv_keymap_len = (size_t)hdr->len;
		} else if (bus_msg_validate(hdr, BUS_MAX_PAYLOAD) != 0) {
			conn->recv_off = 0;
			return (-1);
		}

		conn->recv_have_hdr = 1;

		/* If no payload, fall through to completion. */
		if (hdr->len == 0)
			goto complete;
	}

	/*
	 * Phase 2: accumulate payload bytes.  A keymap lands in its own
	 * heap buffer at the payload offset; every other payload lands
	 * in the union right after the header.
	 */
	{
		uint8_t	*dst;

		if (hdr->type == BUS_MSG_KEYMAP)
			dst = (uint8_t *)conn->recv_keymap +
			    (conn->recv_off - sizeof(struct bus_hdr));
		else
			dst = buf + conn->recv_off;

		need = sizeof(struct bus_hdr) + (size_t)hdr->len -
		    conn->recv_off;
		if (need > 0) {
			n = read(conn->fd, dst, need);
			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					return (1);
				if (errno == EINTR)
					return (1);
				keymap_reset(conn);
				return (-1);
			}
			if (n == 0) {
				keymap_reset(conn);
				return (-1);	/* EOF mid-payload */
			}

			conn->recv_off += (size_t)n;
			if (conn->recv_off <
			    sizeof(struct bus_hdr) + (size_t)hdr->len)
				return (1);	/* more payload bytes */
		}
	}

complete:
	/*
	 * Copy assembled message to output.  A keymap's text stays in
	 * conn->recv_keymap for the caller to take; only fixed payloads
	 * are copied into the union.
	 */
	memset(msg, 0, sizeof(*msg));
	msg->hdr = *hdr;
	if (hdr->type != BUS_MSG_KEYMAP && hdr->len > 0)
		memcpy(&msg->u, buf + sizeof(struct bus_hdr),
		    (size_t)hdr->len);

	/* Reset buffer for next message. */
	conn->recv_off = 0;
	conn->recv_have_hdr = 0;

	/*
	 * Apply the same post-read checks as bus_conn_recv():
	 * direction enforcement, HELLO replay, sequence ordering.  A
	 * keymap rejected here must not leak its heap buffer.
	 */
	{
		int	dir;

		dir = bus_msg_direction(msg->hdr.type);
		if (conn->role == BUS_ROLE_COMPOSITOR &&
		    !(dir & BUS_DIR_TO_COMPOSITOR))
			goto reject;
		if (conn->role == BUS_ROLE_SESSION &&
		    !(dir & BUS_DIR_TO_SESSION))
			goto reject;
	}

	if (conn->handshake_done &&
	    (msg->hdr.type == BUS_MSG_HELLO ||
	     msg->hdr.type == BUS_MSG_HELLO_ACK))
		goto reject;

	if (conn->recv_started && msg->hdr.seq != conn->recv_seq + 1)
		goto reject;

	/* An fd beside a message that carries none is closed, never kept. */
	if (conn->recv_fd >= 0 && !bus_msg_carries_fd(msg->hdr.type)) {
		(void)close(conn->recv_fd);
		conn->recv_fd = -1;
	}
	conn->recv_seq = msg->hdr.seq;
	conn->recv_started = 1;
	return (0);

reject:
	keymap_reset(conn);
	return (-1);
}

/*
 * A receive that failed ends the connection, and nothing it held --
 * a pending fd, a keymap -- outlives it here.
 */
int
bus_conn_recv_nb(struct bus_conn *conn, struct bus_msg *msg)
{
	int	rc;

	if ((rc = recv_nb(conn, msg)) == -1)
		bus_conn_close(conn);
	return (rc);
}

/* The first queued fd went with its message's first byte, or never will. */
static void
out_fd_sent(struct bus_conn *conn)
{
	(void)close(conn->out_fd[0]);
	conn->out_nfd--;
	memmove(conn->out_fd, conn->out_fd + 1,
	    conn->out_nfd * sizeof(conn->out_fd[0]));
	memmove(conn->out_at, conn->out_at + 1,
	    conn->out_nfd * sizeof(conn->out_at[0]));
}

void
bus_conn_close(struct bus_conn *conn)
{
	if (conn->recv_fd >= 0)
		(void)close(conn->recv_fd);
	conn->recv_fd = -1;
	while (conn->out_nfd > 0)
		out_fd_sent(conn);
	free(conn->out);
	conn->out = NULL;
	conn->out_len = conn->out_off = 0;
	keymap_reset(conn);
}

int
bus_conn_take_fd(struct bus_conn *conn)
{
	int	fd;

	fd = conn->recv_fd;
	conn->recv_fd = -1;
	return (fd);
}

char *
bus_conn_take_keymap(struct bus_conn *conn, size_t *len)
{
	char	*keymap;

	keymap = conn->recv_keymap;
	if (len != NULL)
		*len = conn->recv_keymap_len;
	conn->recv_keymap = NULL;
	conn->recv_keymap_len = 0;
	return (keymap);
}

int
bus_conn_flush(struct bus_conn *conn)
{
	struct iovec	iov;
	ssize_t		n;
	size_t		left, rights;

	while ((left = conn->out_len - conn->out_off) > 0) {
		/*
		 * A queued fd goes with the first byte of its message and
		 * no earlier one: each send stops at the next fd's message.
		 */
		rights = conn->out_nfd > 0 &&
		    conn->out_at[0] == conn->out_off ? 1 : 0;
		if (conn->out_nfd > rights)
			left = conn->out_at[rights] - conn->out_off;
		iov.iov_base = conn->out + conn->out_off;
		iov.iov_len = left;
		if (rights)
			n = send_rights(conn->fd, &iov, 1, conn->out_fd[0],
			    MSG_DONTWAIT);
		else if (conn->stream)
			n = write(conn->fd, conn->out + conn->out_off, left);
		else
			n = send(conn->fd, conn->out + conn->out_off, left,
			    MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return (1);
		if (n <= 0)
			return (-1);
		conn->out_off += (size_t)n;
		if (rights)
			out_fd_sent(conn);
	}
	conn->out_len = conn->out_off = 0;
	return (0);
}

/*
 * The descriptor a queued message takes: one where its type carries
 * one, but an import's SRC_ADD, which names its source by id alone
 * (doc/design-gfx-all-vm.md, decision 5); none elsewhere.
 */
static int
queue_fd_ok(const struct bus_msg *msg, int fd)
{
	if (msg->hdr.type == BUS_MSG_SRC_ADD &&
	    msg->u.src_add.kind == BUS_SRC_IMPORT)
		return (fd < 0);
	return (bus_msg_carries_fd(msg->hdr.type) == (fd >= 0));
}

int
bus_conn_queue(struct bus_conn *conn, const struct bus_msg *msg, int fd)
{
	struct bus_hdr	hdr;
	size_t		total, i;

	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0 ||
	    !queue_fd_ok(msg, fd) ||
	    (fd >= 0 && conn->stream) ||
	    msg->hdr.type == BUS_MSG_KEYMAP ||
	    !(fcntl(conn->fd, F_GETFL) & O_NONBLOCK))
		return (-1);
	total = sizeof(hdr) + (size_t)msg->hdr.len;
	if (conn->out == NULL &&
	    (conn->out = malloc(BUS_OUT_MAX)) == NULL)
		return (-1);
	if (conn->out_off > 0 && conn->out_len + total > BUS_OUT_MAX) {
		/* Room at the front: what was sent goes. */
		memmove(conn->out, conn->out + conn->out_off,
		    conn->out_len - conn->out_off);
		conn->out_len -= conn->out_off;
		for (i = 0; i < conn->out_nfd; i++)
			conn->out_at[i] -= conn->out_off;
		conn->out_off = 0;
	}
	if (conn->out_len + total > BUS_OUT_MAX ||
	    (fd >= 0 && conn->out_nfd == BUS_OUT_FDS)) {
		conn->out_dropped++;
		return (1);
	}
	if (fd >= 0) {
		if ((fd = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0)
			return (-1);
		conn->out_fd[conn->out_nfd] = fd;
		conn->out_at[conn->out_nfd++] = conn->out_len;
	}
	hdr = msg->hdr;
	hdr.seq = conn->send_seq++;
	memcpy(conn->out + conn->out_len, &hdr, sizeof(hdr));
	memcpy(conn->out + conn->out_len + sizeof(hdr), &msg->u,
	    (size_t)msg->hdr.len);
	conn->out_len += total;
	return (bus_conn_flush(conn) == -1 ? -1 : 0);
}

size_t
bus_conn_queued(const struct bus_conn *conn)
{
	return (conn->out_len - conn->out_off);
}
