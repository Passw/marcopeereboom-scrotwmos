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

#ifndef _BUS_CONN_H_
#define _BUS_CONN_H_

/*
 * bus_conn — connection management for the bus protocol.
 *
 * Provides send/recv over a stream fd, sequence numbering,
 * and the HELLO/HELLO_ACK handshake.  This is the library that
 * scrotwm (PID 1), scrotwmd, and scrotwmctl all link.
 *
 * The fd is caller-owned.  bus_conn does not open, close, or
 * manage sockets — it operates on whatever fd you give it.
 */

#include "bus/bus_msg.h"

/* Maximum payload accepted on recv. */
#define BUS_MAX_PAYLOAD		(64 * 1024)

/*
 * Connection role — set at init, immutable.  Determines which
 * message types are accepted on recv (direction enforcement).
 *
 * Rate limiting belongs in the compositor's event loop, not here.
 * Recommended policy: token bucket per connection, 1000 msg/s
 * sustained, burst 100.  On violation: disconnect and log.
 */
#define BUS_ROLE_COMPOSITOR	1
#define BUS_ROLE_SESSION	2

struct bus_conn {
	int		fd;
	uint64_t	send_seq;	/* next sequence number to send */
	uint64_t	recv_seq;	/* last sequence number received */
	uint64_t	peer_major;	/* peer's protocol version */
	uint64_t	peer_minor;
	int		handshake_done;
	int		recv_started;	/* set after first recv */
	int		role;		/* BUS_ROLE_* */
};

/*
 * Initialize a bus_conn on an existing fd with a role.
 * Role determines direction enforcement on recv.
 * Does not perform the handshake — call bus_conn_handshake_* after.
 */
void		bus_conn_init(struct bus_conn *conn, int fd, int role);

/*
 * Send a message.  Fills in hdr.seq automatically.
 * Returns 0 on success, -1 on error (errno set).
 */
int		bus_conn_send(struct bus_conn *conn, const struct bus_msg *msg);

/*
 * Receive a message.  Blocks until a full message arrives.
 * Validates the header.  Returns 0 on success, -1 on error.
 */
int		bus_conn_recv(struct bus_conn *conn, struct bus_msg *msg);

/*
 * Client-side handshake: send HELLO, wait for HELLO_ACK.
 * Returns 0 on success, -1 on error or version mismatch.
 */
int		bus_conn_handshake_client(struct bus_conn *conn);

/*
 * Server-side handshake: wait for HELLO, send HELLO_ACK.
 * Returns 0 on success, -1 on error or version mismatch.
 */
int		bus_conn_handshake_server(struct bus_conn *conn);

/*
 * Send a PING and wait for PONG.  Returns 0 on success,
 * -1 on error or unexpected response.
 */
int		bus_conn_ping(struct bus_conn *conn);

/*
 * Return the fd for use with poll/epoll.
 */
int		bus_conn_fd(const struct bus_conn *conn);

#endif /* _BUS_CONN_H_ */
