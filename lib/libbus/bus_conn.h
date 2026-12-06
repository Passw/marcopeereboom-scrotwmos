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
 * manage sockets — it operates on whatever fd you give it.  It may
 * be a socket, or a byte stream such as a VM guest's virtio-console
 * port; the two differ only in what can ride beside the bytes (see
 * the stream flag below).
 */

#include "lib/libbus/bus_msg.h"

#include <stddef.h>
#include <sys/types.h>	/* ssize_t */

/* scrotwmd's socket, where scrotwmctl finds it unless told. */
#define BUS_SOCK_PATH	"/tmp/scrotwmd.sock"

/* Maximum payload accepted on recv. */
#define BUS_MAX_PAYLOAD		(64 * 1024)
/* The most bytes a connection's outbound queue holds (bus_conn_queue). */
#define BUS_OUT_MAX		(64 * 1024)
/* The most fds it holds: two epochs' BUF_GIVEs. */
#define BUS_OUT_FDS		8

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
/*
 * The control socket's two ends (bus_ctl.h): the compositor's, which
 * takes the requests, and its client's, scrotwmctl's, the answers.
 */
#define BUS_ROLE_CTL_SERVER	3
#define BUS_ROLE_CTL_CLIENT	4

/*
 * How long a compositor waits for a session's HELLO_ACK after its launch:
 * a guest kernel's boot, and before it the hold for its home's point
 * (libtt, TT_GATE_MS).
 */
#define BUS_HANDSHAKE_TIMEOUT_S	30

struct bus_conn {
	int		fd;
	uint64_t	send_seq;	/* next sequence number to send */
	uint64_t	recv_seq;	/* last sequence number received */
	uint64_t	peer_major;	/* peer's protocol version */
	uint64_t	peer_minor;
	int		handshake_done;
	int		recv_started;	/* set after first recv */
	int		role;		/* BUS_ROLE_* */

	/*
	 * The fd is not a socket (judged once, at init, by fstat).  No
	 * ancillary data travels on such a stream: sends use write(2)
	 * and writev(2), so a dead peer is the caller's SIGPIPE to
	 * arrange for; receives use read(2) and capture no descriptor;
	 * bus_conn_send_fd fails with ENOTSOCK.
	 */
	int		stream;

	/*
	 * Nonblocking recv state.  Used only by bus_conn_recv_nb().
	 * The blocking bus_conn_recv() ignores these fields.
	 *
	 * recv_buf accumulates partial reads.  recv_off tracks how
	 * many bytes have been read so far.  recv_have_hdr is set
	 * once the header is complete and validated — payload length
	 * is then derived from the header's len field.
	 */
	/*
	 * Union guarantees alignment for struct bus_hdr access
	 * without strict-aliasing violations.
	 */
	union {
		struct bus_msg	_align;
		uint8_t		buf[sizeof(struct bus_msg)];
	}		recv_u;
	size_t		recv_off;	/* bytes read so far */
	int		recv_have_hdr;	/* header complete? */
	int		recv_fd;	/* SCM_RIGHTS fd from the current
					 * message, -1 if none; taken via
					 * bus_conn_take_fd() */

	/*
	 * A KEYMAP payload is variable-length and too large for the
	 * bus_msg union, so bus_conn_recv_nb() accumulates it here
	 * instead.  NULL when none is pending; taken and freed by the
	 * caller via bus_conn_take_keymap().
	 */
	char		*recv_keymap;
	size_t		 recv_keymap_len;

	/*
	 * The outbound queue (bus_conn_queue): bytes not yet sent, out_off
	 * of them sent, at most BUS_OUT_MAX; NULL until the first queued
	 * message.  out_dropped counts the messages dropped whole.
	 */
	uint8_t		*out;
	size_t		 out_len, out_off;
	uint64_t	 out_dropped;

	/*
	 * The fds queued with it: out_fd[i] goes with the first byte of
	 * the message at out_at[i] (an offset into out), each the queue's
	 * own dup, closed once sent or at bus_conn_close.
	 */
	int		 out_fd[BUS_OUT_FDS];
	size_t		 out_at[BUS_OUT_FDS];
	size_t		 out_nfd;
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
 * Returns 0 on success, -1 on error or version mismatch.  Its two
 * halves, for a client that cannot wait: bus_conn_hello_send sends the
 * HELLO; bus_conn_hello_take checks a message received later (by
 * bus_conn_recv_nb, say) as the HELLO_ACK -- the type, the endian, the
 * status, the major -- records the peer's version and marks the
 * handshake done.  Each 0 or -1.
 */
int		bus_conn_handshake_client(struct bus_conn *conn);
int		bus_conn_hello_send(struct bus_conn *conn);
int		bus_conn_hello_take(struct bus_conn *conn,
		    const struct bus_msg *msg);

/*
 * Server-side handshake: wait for HELLO, send HELLO_ACK.
 * Returns 0 on success, -1 on error or version mismatch.  Its half for
 * a server that cannot wait: bus_conn_hello_answer checks a message
 * received (by bus_conn_recv_nb, say) as the HELLO -- the type, the
 * endian, the major -- records the peer's version, marks the handshake
 * done and fills ack with the HELLO_ACK to send (bus_conn_queue).  0 or
 * -1.
 */
int		bus_conn_handshake_server(struct bus_conn *conn);
int		bus_conn_hello_answer(struct bus_conn *conn,
		    const struct bus_msg *msg, struct bus_msg *ack);

/*
 * Send a PING and wait for PONG; what the peer sends before it is
 * read and dropped.  Returns 0 on success, -1 on error.
 */
int		bus_conn_ping(struct bus_conn *conn);

/*
 * Return the fd for use with poll/epoll.
 */
int		bus_conn_fd(const struct bus_conn *conn);

/*
 * Set the fd to nonblocking mode.  Call once after init, before
 * using bus_conn_recv_nb().  Returns 0 on success, -1 on error.
 *
 * The blocking receives (bus_conn_recv, bus_conn_recv_fd) and the
 * blocking handshakes must NOT be used after this: complete them before.
 * The split handshake is the exception -- bus_conn_hello_send, then the
 * ACK through bus_conn_recv_nb and bus_conn_hello_take -- as is a send
 * whose message fits the socket's buffer: bus_conn_send waits up to 1 s
 * for room (WRITE_POLL_TIMEOUT_MS, bus_conn.c) and fails past it.
 */
int		bus_conn_set_nonblock(struct bus_conn *conn);

/*
 * Send a message with an ancillary file descriptor (SCM_RIGHTS).
 * Used for SHM_CREATE to pass memfd.  If fd < 0, behaves like
 * bus_conn_send (no ancillary data).
 * Returns 0 on success, -1 on error.
 */
int		bus_conn_send_fd(struct bus_conn *conn,
		    const struct bus_msg *msg, int fd);

/*
 * Receive a message, extracting any ancillary file descriptor.
 * On success, *fd is the received fd (>= 0) or -1 if none was
 * attached.  The received fd has FD_CLOEXEC set.  Every fd past the
 * first is closed, and a message whose ancillary data was truncated
 * fails.  On error, *fd is -1 and any received fd is closed.
 *
 * Uses readn() internally for partial header/payload reads, so this
 * function is for BLOCKING fds only.  The EAGAIN return (1) applies
 * only to the initial recvmsg; once any bytes arrive, the remainder
 * blocks.  For nonblocking fds, use bus_conn_recv_nb() instead.
 *
 * Returns:
 *   0   — complete message in *msg
 *   1   — would block (EAGAIN on initial recvmsg only)
 *  -1   — error (EOF, protocol violation, direction mismatch)
 */
int		bus_conn_recv_fd(struct bus_conn *conn,
		    struct bus_msg *msg, int *fd);

/*
 * Take ownership of the SCM_RIGHTS fd captured with the message just
 * returned by bus_conn_recv_nb().  Returns the fd (caller closes) or
 * -1 if the message carried none.  Here an fd beside a message that
 * carries none (bus_msg_carries_fd) is closed as it completes (the
 * blocking bus_conn_recv_fd hands it to its caller); an untaken fd is
 * closed when the next message starts, when a receive fails, or by
 * bus_conn_close.  A message with more than one fd keeps the first and
 * closes the rest; one whose ancillary data was truncated fails.
 */
int		bus_conn_take_fd(struct bus_conn *conn);

/*
 * Close what the connection holds that its caller did not take -- the
 * pending fd, the keymap.  Not conn->fd, which is the caller's.  Safe to
 * call again.
 */
void		bus_conn_close(struct bus_conn *conn);

/*
 * Send a KEYMAP message carrying the keymap text in-band.  size is the
 * byte count (include the terminating NUL, wayland-style) and must be
 * 1..BUS_KEYMAP_MAX.  Works on a socket and on a byte stream alike:
 * nothing rides beside the bytes.  Returns 0 on success, -1 on error.
 */
int		bus_conn_send_keymap(struct bus_conn *conn,
		    const char *keymap, size_t size);

/*
 * Take ownership of the in-band keymap text captured with the KEYMAP
 * message just returned by bus_conn_recv_nb().  Returns the buffer
 * (caller free()s) and stores its length in *len, or NULL (and *len 0)
 * if the message carried none.  An untaken keymap is freed when the
 * next keymap arrives.
 */
char		*bus_conn_take_keymap(struct bus_conn *conn, size_t *len);

/*
 * The outbound queue, for a sender that must never wait on its peer
 * (dom0 to a session): bus_conn_queue stamps msg and appends it whole,
 * then sends what it can without waiting; a message that does not fit
 * in BUS_OUT_MAX is dropped whole and counted (out_dropped), its
 * sequence number never used, so the stream stays whole.  The fd must
 * be nonblocking (bus_conn_set_nonblock).  fd is the descriptor a
 * message that carries one (bus_msg_carries_fd) sends beside it, -1 for
 * any other and for an import's SRC_ADD; the queue keeps a dup of it, so the caller's stays its
 * own, and sends it with the message's first byte.  Past BUS_OUT_FDS
 * waiting, a message with an fd is dropped whole as above.  No KEYMAP
 * queues (its text is out of line), nor an fd on a byte stream.  0
 * queued, 1 dropped, -1 error (a validate failure, an fd where none
 * goes or none where one does, a blocking fd, or the peer gone).
 * bus_conn_flush sends more when the fd is
 * writable: 0 all sent, 1 bytes remain (poll for POLLOUT), -1 error.
 * bus_conn_queued is the bytes waiting.  While any wait, bus_conn_send
 * fails with EBUSY: it would pass them.
 */
int		bus_conn_queue(struct bus_conn *conn,
		    const struct bus_msg *msg, int fd);
int		bus_conn_flush(struct bus_conn *conn);
size_t		bus_conn_queued(const struct bus_conn *conn);
/* Whether the queue takes one more message of len bytes of payload. */
int		bus_conn_room(const struct bus_conn *conn, size_t len);

/*
 * Nonblocking receive.  Call when poll/epoll says the fd is readable.
 *
 * Returns:
 *   0   — complete message in *msg, ready to process
 *   1   — incomplete, call again when fd is readable
 *  -1   — error (EOF, protocol violation, direction mismatch)
 *
 * On return 0, the internal buffer is reset for the next message.
 * On return 1, partial state is preserved across calls.
 * On return -1, the connection should be closed; what it held is
 * already closed (bus_conn_close).
 */
int		bus_conn_recv_nb(struct bus_conn *conn, struct bus_msg *msg);

/*
 * One sendmsg of iov with fd beside it (SCM_RIGHTS): the bytes sent, or
 * -1.  The first descriptor a received message's SCM_RIGHTS brought, or
 * -1; every other one it brought is closed.  The bus's own, and a local
 * socket's that passes a file (scrotwmd -o).
 */
struct iovec;
struct msghdr;
ssize_t	bus_send_rights(int sock, struct iovec *iov, int iovcnt, int fd,
	    int flags);
int	bus_cmsg_take(struct msghdr *mh);

#endif /* _BUS_CONN_H_ */
