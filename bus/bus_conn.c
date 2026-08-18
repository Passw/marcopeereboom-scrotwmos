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

#include "bus/bus_conn.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/uio.h>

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
 */
static int
writen(int fd, const void *buf, size_t len)
{
	const uint8_t	*p;
	size_t		 left;
	ssize_t		 n;

	p = buf;
	left = len;
	while (left > 0) {
		n = write(fd, p, left);
		if (n < 0) {
			if (errno == EINTR)
				continue;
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
	memset(conn, 0, sizeof(*conn));
	conn->fd = fd;

	/*
	 * Role must be COMPOSITOR or SESSION.  An invalid role
	 * silently disables direction enforcement — catch it now.
	 */
	if (role != BUS_ROLE_COMPOSITOR && role != BUS_ROLE_SESSION)
		abort();
	conn->role = role;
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
		iov[1].iov_base = (void *)&msg->u;
		iov[1].iov_len = (size_t)hdr.len;
		iovcnt = 2;
		total += (ssize_t)hdr.len;
	}

	/*
	 * writev is not guaranteed to write everything in one call.
	 * But it avoids the partial-header-then-fail desync that two
	 * separate write calls create.  Fall back to writen for the
	 * remainder if needed.
	 */
	n = writev(conn->fd, iov, iovcnt);
	if (n < 0)
		return (-1);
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
			if (writen(conn->fd, (const uint8_t *)&hdr + off,
			    sizeof(hdr) - off) != 0)
				return (-1);
			off = sizeof(hdr);
		}
		if (hdr.len > 0) {
			size_t	payload_off;

			payload_off = off - sizeof(hdr);
			if (writen(conn->fd,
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
