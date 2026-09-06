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

int
bus_conn_send(struct bus_conn *conn, const struct bus_msg *msg)
{
	struct bus_hdr	hdr;
	struct iovec	iov[2];
	ssize_t		total, n;
	int		iovcnt;

	/* Validate before sending — defense in depth. */
	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0)
		return (-1);

	/* Copy header and stamp sequence number on the copy. */
	hdr = msg->hdr;
	hdr.seq = conn->send_seq++;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iovcnt = 1;
	total = (ssize_t)sizeof(hdr);

	if (hdr.len > 0) {
		/* POSIX iov_base is void*, not const void*; cast is safe. */
		iov[1].iov_base = (void *)&msg->u;
		iov[1].iov_len = (size_t)hdr.len;
		iovcnt = 2;
		total += (ssize_t)hdr.len;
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
		if (off < sizeof(hdr)) {
			if (writen(conn, (const uint8_t *)&hdr + off,
			    sizeof(hdr) - off) != 0)
				return (-1);
			off = sizeof(hdr);
		}
		if (hdr.len > 0) {
			size_t	payload_off;

			payload_off = off - sizeof(hdr);
			if (writen(conn,
			    (const uint8_t *)&msg->u + payload_off,
			    (size_t)hdr.len - payload_off) != 0)
				return (-1);
		}
	}

	return (0);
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
bus_conn_handshake_client(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* Send HELLO. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_HELLO;
	msg.hdr.len = sizeof(msg.u.hello);
	msg.u.hello.endian = BUS_ENDIAN_MAGIC;
	msg.u.hello.version_major = BUS_VERSION_MAJOR;
	msg.u.hello.version_minor = BUS_VERSION_MINOR;

	if (bus_conn_send(conn, &msg) != 0)
		return (-1);

	/* Wait for HELLO_ACK. */
	if (bus_conn_recv(conn, &msg) != 0)
		return (-1);

	if (msg.hdr.type != BUS_MSG_HELLO_ACK)
		return (-1);

	/* Check endian FIRST — status field is garbage if byte-swapped. */
	if (msg.u.hello_ack.endian != BUS_ENDIAN_MAGIC)
		return (-1);

	if (msg.u.hello_ack.status != 0)
		return (-1);

	conn->peer_major = msg.u.hello_ack.version_major;
	conn->peer_minor = msg.u.hello_ack.version_minor;

	/* Major version must match. */
	if (conn->peer_major != BUS_VERSION_MAJOR)
		return (-1);

	conn->handshake_done = 1;

	return (0);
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

int
bus_conn_send_fd(struct bus_conn *conn, const struct bus_msg *msg, int fd)
{
	struct bus_hdr	hdr;
	struct iovec	iov[2];
	struct msghdr	mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	struct cmsghdr	*cp;
	ssize_t		total, n;
	int		iovcnt;

	if (bus_msg_validate(&msg->hdr, BUS_MAX_PAYLOAD) != 0)
		return (-1);

	/* No descriptor to pass: this is a plain send. */
	if (fd < 0)
		return (bus_conn_send(conn, msg));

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

	for (;;) {
		n = sendmsg(conn->fd, &mh, MSG_NOSIGNAL);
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

int
bus_conn_recv_fd(struct bus_conn *conn, struct bus_msg *msg, int *fd)
{
	struct iovec	iov;
	struct msghdr	mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	struct cmsghdr	*cp;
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
	 * If the kernel truncated ancillary data, extra fds were
	 * received but not delivered to us — they leak.  Reject.
	 */
	if (!conn->stream && (mh.msg_flags & MSG_CTRUNC))
		return (-1);

	/* Extract fd immediately — must close on any failure. */
	for (cp = conn->stream ? NULL : CMSG_FIRSTHDR(&mh); cp != NULL;
	    cp = CMSG_NXTHDR(&mh, cp)) {
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS) {
			memcpy(fd, CMSG_DATA(cp), sizeof(int));
			break;
		}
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
int
bus_conn_recv_nb(struct bus_conn *conn, struct bus_msg *msg)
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
	 * SCM_RIGHTS fd sent with the message (keymap fd) is captured
	 * instead of being silently closed by the kernel; the fd
	 * arrives with the first byte of the message.  A byte stream
	 * is read plainly: nothing rides beside its bytes.
	 */
	if (!conn->recv_have_hdr) {
		struct msghdr	 mh;
		struct iovec	 iov;
		struct cmsghdr	*cp;
		union {
			struct cmsghdr	align;
			uint8_t		buf[CMSG_SPACE(sizeof(int))];
		} cmsg;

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

		/* Truncated control data — matches bus_conn_recv_fd. */
		if (!conn->stream && (mh.msg_flags & MSG_CTRUNC))
			return (-1);

		for (cp = conn->stream ? NULL : CMSG_FIRSTHDR(&mh);
		    cp != NULL; cp = CMSG_NXTHDR(&mh, cp)) {
			if (cp->cmsg_level == SOL_SOCKET &&
			    cp->cmsg_type == SCM_RIGHTS) {
				int	nfd;

				memcpy(&nfd, CMSG_DATA(cp), sizeof(nfd));
				/* One pending fd at a time; a handler
				 * that never took the previous one
				 * forfeits it. */
				if (conn->recv_fd >= 0)
					close(conn->recv_fd);
				conn->recv_fd = nfd;
			}
		}

		conn->recv_off += (size_t)n;
		if (conn->recv_off < sizeof(struct bus_hdr))
			return (1);	/* still need more header bytes */

		/* Header complete — validate. */
		if (bus_msg_validate(hdr, BUS_MAX_PAYLOAD) != 0) {
			conn->recv_off = 0;
			return (-1);
		}

		conn->recv_have_hdr = 1;

		/* If no payload, fall through to completion. */
		if (hdr->len == 0)
			goto complete;
	}

	/*
	 * Phase 2: accumulate payload bytes.
	 */
	need = sizeof(struct bus_hdr) + (size_t)hdr->len - conn->recv_off;
	if (need > 0) {
		n = read(conn->fd, buf + conn->recv_off, need);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return (1);
			if (errno == EINTR)
				return (1);
			return (-1);
		}
		if (n == 0)
			return (-1);	/* EOF mid-payload */

		conn->recv_off += (size_t)n;
		if (conn->recv_off < sizeof(struct bus_hdr) + (size_t)hdr->len)
			return (1);	/* still need more payload bytes */
	}

complete:
	/* Copy assembled message to output. */
	memset(msg, 0, sizeof(*msg));
	msg->hdr = *hdr;
	if (hdr->len > 0)
		memcpy(&msg->u, buf + sizeof(struct bus_hdr),
		    (size_t)hdr->len);

	/* Reset buffer for next message. */
	conn->recv_off = 0;
	conn->recv_have_hdr = 0;

	/*
	 * Apply the same post-read checks as bus_conn_recv():
	 * direction enforcement, HELLO replay, sequence ordering.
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

	if (conn->handshake_done &&
	    (msg->hdr.type == BUS_MSG_HELLO ||
	     msg->hdr.type == BUS_MSG_HELLO_ACK))
		return (-1);

	if (conn->recv_started && msg->hdr.seq != conn->recv_seq + 1)
		return (-1);

	conn->recv_seq = msg->hdr.seq;
	conn->recv_started = 1;
	return (0);
}

int
bus_conn_take_fd(struct bus_conn *conn)
{
	int	fd;

	fd = conn->recv_fd;
	conn->recv_fd = -1;
	return (fd);
}
