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
 * test_bus_conn — integration tests for bus_conn over socketpair.
 *
 * Forks a child to act as scrotwmd, parent acts as scrotwmctl.
 * No unix socket path needed — uses socketpair(2).
 */

#define _GNU_SOURCE	/* F_SETPIPE_SZ */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_ctl.h"
#include "lib/libbus/bus_msg.h"
#include "tally.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>
#include <poll.h>
#include <pty.h>
#include <termios.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>


/*
 * Server side (session role): handshake, send surface lifecycle
 * messages, then loop responding to messages.
 * Runs in the child process.
 */
static void
server_loop(int fd)
{
	struct bus_conn	conn;
	struct bus_msg	msg, reply;

	bus_conn_init(&conn, fd, BUS_ROLE_SESSION);

	if (bus_conn_handshake_server(&conn) != 0)
		_exit(1);

	/*
	 * Send surface lifecycle messages.  Surface messages are
	 * session → compositor, so the session side sends them.
	 */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = 42;
	msg.u.surface_create.width = 1920;
	msg.u.surface_create.height = 1080;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;
	if (bus_conn_send(&conn, &msg) != 0)
		_exit(1);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DAMAGE;
	msg.hdr.len = sizeof(msg.u.surface_damage);
	msg.u.surface_damage.surface_id = 42;
	msg.u.surface_damage.x = 10;
	msg.u.surface_damage.y = 20;
	msg.u.surface_damage.w = 100;
	msg.u.surface_damage.h = 50;
	msg.u.surface_damage.buf_offset = 0;
	msg.u.surface_damage.buf_len = 20000;
	if (bus_conn_send(&conn, &msg) != 0)
		_exit(1);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_RESIZE;
	msg.hdr.len = sizeof(msg.u.surface_resize);
	msg.u.surface_resize.surface_id = 42;
	msg.u.surface_resize.width = 2560;
	msg.u.surface_resize.height = 1440;
	if (bus_conn_send(&conn, &msg) != 0)
		_exit(1);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DESTROY;
	msg.hdr.len = sizeof(msg.u.surface_destroy);
	msg.u.surface_destroy.surface_id = 42;
	if (bus_conn_send(&conn, &msg) != 0)
		_exit(1);

	for (;;) {
		if (bus_conn_recv(&conn, &msg) != 0)
			break;

		switch (msg.hdr.type) {
		case BUS_MSG_PING:
			memset(&reply, 0, sizeof(reply));
			reply.hdr.type = BUS_MSG_PONG;
			reply.hdr.len = 0;
			if (bus_conn_send(&conn, &reply) != 0)
				_exit(1);
			break;
		case BUS_MSG_SURFACE_CLOSE:
			/*
			 * Simulate session daemon: on close request,
			 * respond with SURFACE_DESTROY (client closed).
			 */
			memset(&reply, 0, sizeof(reply));
			reply.hdr.type = BUS_MSG_SURFACE_DESTROY;
			reply.hdr.len = sizeof(reply.u.surface_destroy);
			reply.u.surface_destroy.surface_id =
			    msg.u.surface_close.surface_id;
			if (bus_conn_send(&conn, &reply) != 0)
				_exit(1);
			break;
		case BUS_MSG_SPAWN:
			/*
			 * Simulate session daemon: ack spawn with PONG.
			 */
			memset(&reply, 0, sizeof(reply));
			reply.hdr.type = BUS_MSG_PONG;
			reply.hdr.len = 0;
			if (bus_conn_send(&conn, &reply) != 0)
				_exit(1);
			break;
		case BUS_MSG_SURFACE_CONFIGURE:
			/*
			 * Simulate session daemon: ack configure with PONG.
			 */
			memset(&reply, 0, sizeof(reply));
			reply.hdr.type = BUS_MSG_PONG;
			reply.hdr.len = 0;
			if (bus_conn_send(&conn, &reply) != 0)
				_exit(1);
			break;
		case BUS_MSG_SHUTDOWN:
			close(fd);
			_exit(0);
			break;
		default:
			break;
		}
	}

	close(fd);
	_exit(0);
}

static void
test_handshake(struct bus_conn *conn)
{
	tally_check(conn->handshake_done == 1, "handshake_done flag set");
	tally_check(conn->peer_major == BUS_VERSION_MAJOR,
	    "peer major version");
	tally_check(conn->peer_minor == BUS_VERSION_MINOR,
	    "peer minor version");
}

static void
test_ping(struct bus_conn *conn)
{
	tally_check(bus_conn_ping(conn) == 0, "ping/pong round-trip");
}

static void
test_surface_lifecycle(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/*
	 * Surface messages are session → compositor.  The server
	 * (session) sends them; we (compositor) receive them.
	 */
	tally_check(bus_conn_recv(conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_CREATE,
	    "recv SURFACE_CREATE");
	tally_check(msg.u.surface_create.surface_id == 42,
	    "SURFACE_CREATE surface_id");

	tally_check(bus_conn_recv(conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_DAMAGE,
	    "recv SURFACE_DAMAGE");

	tally_check(bus_conn_recv(conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_RESIZE,
	    "recv SURFACE_RESIZE");

	tally_check(bus_conn_recv(conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_DESTROY,
	    "recv SURFACE_DESTROY");
}

static void
test_sequence_numbers(struct bus_conn *conn)
{
	struct bus_msg	msg;
	uint64_t	before;

	before = conn->send_seq;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.len = 0;
	tally_check(bus_conn_send(conn, &msg) == 0, "send PING for seq test");

	tally_check(conn->send_seq == before + 1, "send_seq increments");
	/* send no longer mutates caller's msg — seq is stamped on copy. */
	tally_check(msg.hdr.seq == 0, "msg.hdr.seq unchanged by send");

	/* Recv the PONG to keep the protocol in sync. */
	tally_check(bus_conn_recv(conn, &msg) == 0, "recv PONG for seq test");
}

/*
 * E2E: compositor sends SURFACE_CLOSE to session, session acks
 * with SURFACE_DESTROY.  This exercises the full close lifecycle
 * over the wire — the path that was crashing when the compositor
 * called wlr_xdg_toplevel_send_close(NULL) on bus windows.
 */
static void
test_e2e_close_lifecycle(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* Send SURFACE_CLOSE (compositor → session). */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CLOSE;
	msg.hdr.len = sizeof(msg.u.surface_close);
	msg.u.surface_close.surface_id = 99;
	tally_check(bus_conn_send(conn, &msg) == 0,
	    "e2e close: send SURFACE_CLOSE");

	/* Session responds with SURFACE_DESTROY (session → compositor). */
	tally_check(bus_conn_recv(conn, &msg) == 0,
	    "e2e close: recv response");
	tally_check(msg.hdr.type == BUS_MSG_SURFACE_DESTROY,
	    "e2e close: response is SURFACE_DESTROY");
	tally_check(msg.u.surface_destroy.surface_id == 99,
	    "e2e close: surface_id matches");
}

/*
 * E2E: compositor sends SPAWN, session acks with a simple status.
 * Tests the message round-trip over the wire.
 */
static void
test_e2e_spawn(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* Send SPAWN (compositor → session). */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, "echo hello",
	    sizeof(msg.u.spawn.cmd));
	tally_check(bus_conn_send(conn, &msg) == 0,
	    "e2e spawn: send SPAWN");

	/* Session acks with PONG (simple ack signal). */
	tally_check(bus_conn_recv(conn, &msg) == 0,
	    "e2e spawn: recv ack");
	tally_check(msg.hdr.type == BUS_MSG_PONG,
	    "e2e spawn: ack is PONG");
}

/*
 * E2E: compositor sends SURFACE_CONFIGURE, session receives it.
 * Tests the geometry update path over the wire.
 */
static void
test_e2e_configure(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = 42;
	msg.u.surface_configure.width = 1920;
	msg.u.surface_configure.height = 1080;
	tally_check(bus_conn_send(conn, &msg) == 0,
	    "e2e configure: send SURFACE_CONFIGURE");

	/* Session acks with PONG. */
	tally_check(bus_conn_recv(conn, &msg) == 0,
	    "e2e configure: recv ack");
	tally_check(msg.hdr.type == BUS_MSG_PONG,
	    "e2e configure: ack is PONG");
}

static void
test_clipboard(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* The one clipboard message: PRIMARY and CLIPBOARD one. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CLIP_SYNC;
	msg.hdr.len = sizeof(msg.u.clip_sync);
	msg.u.clip_sync.on = 1;
	tally_check(bus_conn_send(conn, &msg) == 0, "send CLIP_SYNC");
}

static void
test_shutdown(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	tally_check(bus_conn_send(conn, &msg) == 0, "send SHUTDOWN");
}

/*
 * Raw-send a message to a fd, bypassing bus_conn_send (which
 * would stamp a sequence number).  For direction violation tests.
 */
static int
raw_send_msg(int fd, uint64_t type, uint64_t seq)
{
	struct bus_msg	msg;
	int		valid;
	uint64_t	plen;
	size_t		total;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = type;
	msg.hdr.seq = seq;
	plen = bus_msg_payload_len(type, &valid);
	msg.hdr.len = valid ? plen : 0;
	total = sizeof(msg.hdr) + (size_t)msg.hdr.len;

	return (write(fd, &msg, total) == (ssize_t)total ? 0 : -1);
}

/*
 * Helper: open a socketpair, init conn with role, set handshake_done,
 * raw-send a message, check recv result.  Closes both fds.
 */
static void
check_direction(int role, uint64_t type, int expect, const char *name)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2], rv;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], role);
	conn.handshake_done = 1;
	raw_send_msg(sv[1], type, 0);
	rv = bus_conn_recv(&conn, &msg);
	tally_check(rv == expect, "%s", name);
	close(sv[0]);
	close(sv[1]);
}

/*
 * Direction enforcement tests on fresh socketpairs.
 *
 * Every TO_SESSION type must be: compositor rejects, session accepts.
 * Every TO_COMPOSITOR type must be: session rejects, compositor accepts.
 * BIDIR types must be accepted by both.
 */
static void
test_direction_violations(void)
{
	/* --- TO_SESSION: compositor rejects, session accepts --- */

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_CLIP_SYNC, -1,
	    "direction: compositor rejects CLIP_SYNC");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_CLIP_SYNC, 0,
	    "direction: session accepts CLIP_SYNC");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SHUTDOWN, -1,
	    "direction: compositor rejects SHUTDOWN");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SHUTDOWN, 0,
	    "direction: session accepts SHUTDOWN");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_KEY, -1,
	    "direction: compositor rejects KEY");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_KEY, 0,
	    "direction: session accepts KEY");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_POINTER, -1,
	    "direction: compositor rejects POINTER");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_POINTER, 0,
	    "direction: session accepts POINTER");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_ENTER, -1,
	    "direction: compositor rejects ENTER");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_ENTER, 0,
	    "direction: session accepts ENTER");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_LEAVE, -1,
	    "direction: compositor rejects LEAVE");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_LEAVE, 0,
	    "direction: session accepts LEAVE");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SCROLL, -1,
	    "direction: compositor rejects SCROLL");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SCROLL, 0,
	    "direction: session accepts SCROLL");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SURFACE_CLOSE, -1,
	    "direction: compositor rejects SURFACE_CLOSE");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SURFACE_CLOSE, 0,
	    "direction: session accepts SURFACE_CLOSE");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SURFACE_CONFIGURE, -1,
	    "direction: compositor rejects SURFACE_CONFIGURE");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SURFACE_CONFIGURE, 0,
	    "direction: session accepts SURFACE_CONFIGURE");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SPAWN, -1,
	    "direction: compositor rejects SPAWN");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SPAWN, 0,
	    "direction: session accepts SPAWN");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_NET_PORT_ADD, -1,
	    "direction: compositor rejects NET_PORT_ADD");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_NET_PORT_ADD, 0,
	    "direction: session accepts NET_PORT_ADD");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_NET_PORT_DEL, -1,
	    "direction: compositor rejects NET_PORT_DEL");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_NET_PORT_DEL, 0,
	    "direction: session accepts NET_PORT_DEL");

	/* --- TO_COMPOSITOR: session rejects, compositor accepts --- */

	check_direction(BUS_ROLE_SESSION, BUS_MSG_SURFACE_CREATE, -1,
	    "direction: session rejects SURFACE_CREATE");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SURFACE_CREATE, 0,
	    "direction: compositor accepts SURFACE_CREATE");

	check_direction(BUS_ROLE_SESSION, BUS_MSG_SURFACE_DAMAGE, -1,
	    "direction: session rejects SURFACE_DAMAGE");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SURFACE_DAMAGE, 0,
	    "direction: compositor accepts SURFACE_DAMAGE");

	check_direction(BUS_ROLE_SESSION, BUS_MSG_SURFACE_RESIZE, -1,
	    "direction: session rejects SURFACE_RESIZE");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SURFACE_RESIZE, 0,
	    "direction: compositor accepts SURFACE_RESIZE");

	check_direction(BUS_ROLE_SESSION, BUS_MSG_SURFACE_DESTROY, -1,
	    "direction: session rejects SURFACE_DESTROY");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SURFACE_DESTROY, 0,
	    "direction: compositor accepts SURFACE_DESTROY");

	/* --- BIDIR: both accept --- */

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_PING, 0,
	    "direction: compositor accepts PING");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_PING, 0,
	    "direction: session accepts PING");

	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_PONG, 0,
	    "direction: compositor accepts PONG");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_PONG, 0,
	    "direction: session accepts PONG");

}

/*
 * Verify the stream stays coherent after a direction rejection.
 * A rejected message's payload must be consumed; the next recv
 * must succeed on a valid follow-up message.
 */
static void
test_direction_recovery(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	/*
	 * Send KEY (TO_SESSION, has 32-byte payload) — compositor
	 * must reject it but drain the payload from the stream.
	 */
	raw_send_msg(sv[1], BUS_MSG_KEY, 0);
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "recovery: compositor rejects KEY");

	/*
	 * Send SURFACE_CREATE (TO_COMPOSITOR) as a valid follow-up.
	 * If the stream desynced, these bytes would be misaligned
	 * and recv would fail.
	 */
	raw_send_msg(sv[1], BUS_MSG_SURFACE_CREATE, 1);
	tally_check(bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_CREATE,
	    "recovery: next recv succeeds after rejection");

	close(sv[0]);
	close(sv[1]);
}

/*
 * Verify HELLO/HELLO_ACK are rejected after handshake.
 */
static void
test_hello_replay(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	raw_send_msg(sv[1], BUS_MSG_HELLO, 0);
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "hello replay: compositor rejects post-handshake HELLO");
	close(sv[0]);
	close(sv[1]);

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_SESSION);
	conn.handshake_done = 1;
	raw_send_msg(sv[1], BUS_MSG_HELLO_ACK, 0);
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "hello replay: session rejects post-handshake HELLO_ACK");
	close(sv[0]);
	close(sv[1]);
}

/* --- nonblocking recv tests ------------------------------------------------ */

static void
test_nb_set_nonblock(void)
{
	struct bus_conn	conn;
	int		sv[2], flags;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);

	tally_check(bus_conn_set_nonblock(&conn) == 0,
	    "nb: set_nonblock succeeds");

	flags = fcntl(sv[0], F_GETFL);
	tally_check((flags & O_NONBLOCK) != 0, "nb: fd has O_NONBLOCK");

	close(sv[0]);
	close(sv[1]);
}

static void
test_nb_eagain_on_empty(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	tally_check(bus_conn_recv_nb(&conn, &msg) == 1,
	    "nb: empty fd returns 1 (EAGAIN)");

	close(sv[0]);
	close(sv[1]);
}

/*
 * Write a complete message, verify recv_nb returns it in one call.
 */
static void
test_nb_complete_message(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	raw_send_msg(sv[1], BUS_MSG_SURFACE_CREATE, 0);

	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: complete msg returns 0");
	tally_check(out.hdr.type == BUS_MSG_SURFACE_CREATE,
	    "nb: complete msg correct type");

	close(sv[0]);
	close(sv[1]);
}

/*
 * Write a PING in two halves, verify the state machine accumulates
 * partial header bytes across calls.
 */
static void
test_nb_partial_header(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg, out;
	size_t		total, half;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	/* PING: header only, no payload. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.len = 0;
	msg.hdr.seq = 0;
	total = sizeof(struct bus_hdr);
	half = total / 2;

	tally_check((ssize_t)half == write(sv[1], &msg, half),
	    "nb: wrote partial header");
	tally_check(bus_conn_recv_nb(&conn, &out) == 1,
	    "nb: partial header returns 1");

	tally_check((ssize_t)(total - half) ==
	    write(sv[1], (uint8_t *)&msg + half, total - half),
	    "nb: wrote rest of header");
	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: completed header returns 0");
	tally_check(out.hdr.type == BUS_MSG_PING,
	    "nb: partial-hdr correct type");

	close(sv[0]);
	close(sv[1]);
}

/*
 * Write a SURFACE_CREATE with the payload split across two writes.
 * First write: full header + half the payload.  Second: the rest.
 */
static void
test_nb_partial_payload(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg, out;
	int		valid;
	uint64_t	plen;
	size_t		total, split;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	plen = bus_msg_payload_len(BUS_MSG_SURFACE_CREATE, &valid);
	msg.hdr.len = plen;
	msg.hdr.seq = 0;
	total = sizeof(struct bus_hdr) + (size_t)plen;

	/* Header + first half of payload. */
	split = sizeof(struct bus_hdr) + (size_t)plen / 2;
	tally_check((ssize_t)split == write(sv[1], &msg, split),
	    "nb: wrote header + half payload");
	tally_check(bus_conn_recv_nb(&conn, &out) == 1,
	    "nb: partial payload returns 1");

	/* Remaining payload bytes. */
	tally_check((ssize_t)(total - split) ==
	    write(sv[1], (uint8_t *)&msg + split, total - split),
	    "nb: wrote rest of payload");
	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: completed payload returns 0");
	tally_check(out.hdr.type == BUS_MSG_SURFACE_CREATE,
	    "nb: partial-payload correct type");

	close(sv[0]);
	close(sv[1]);
}

static void
test_nb_eof(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	close(sv[1]);

	tally_check(bus_conn_recv_nb(&conn, &msg) == -1,
	    "nb: EOF returns -1");

	close(sv[0]);
}

/*
 * The keymap travels in-band: the compositor sends the text with
 * bus_conn_send_keymap(), and the session reads it out of the KEYMAP
 * message with bus_conn_take_keymap() — no descriptor crosses.  The
 * bytes must arrive intact and be handed over exactly once.
 */
static void
test_nb_keymap_inband(void)
{
	struct bus_conn	sender, receiver;
	struct bus_msg	out;
	char		*got;
	size_t		 got_len;
	static const char km[] =
	    "xkb_keymap { the whole map rides in the payload };";
	int		 sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&sender, sv[0], BUS_ROLE_COMPOSITOR);
	bus_conn_init(&receiver, sv[1], BUS_ROLE_SESSION);
	sender.handshake_done = 1;
	receiver.handshake_done = 1;
	bus_conn_set_nonblock(&receiver);

	tally_check(bus_conn_send_keymap(&sender, km, sizeof(km)) == 0,
	    "keymap: send in-band");
	tally_check(bus_conn_recv_nb(&receiver, &out) == 0,
	    "keymap: recv_nb returns the message");
	tally_check(out.hdr.type == BUS_MSG_KEYMAP,
	    "keymap: type is KEYMAP");

	got = bus_conn_take_keymap(&receiver, &got_len);
	tally_check(got != NULL && got_len == sizeof(km) &&
	    memcmp(got, km, sizeof(km)) == 0,
	    "keymap: bytes round-trip intact");
	free(got);

	/* Handed over exactly once. */
	got = bus_conn_take_keymap(&receiver, &got_len);
	tally_check(got == NULL && got_len == 0,
	    "keymap: nothing left to take");

	close(sv[0]);
	close(sv[1]);
}

/*
 * A keymap split across two writes must reassemble in the heap buffer:
 * the payload does not ride in the union, so its accumulation is its
 * own path.
 */
static void
test_nb_keymap_partial(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	struct bus_hdr	hdr;
	char		*got;
	size_t		 got_len, total, split;
	static const char km[] = "xkb_keymap { split across two writes };";
	int		 sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_SESSION);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_KEYMAP;
	hdr.len = sizeof(km);
	hdr.seq = 0;

	/* Header + half the keymap, then recv_nb must want more. */
	split = (size_t)hdr.len / 2;
	tally_check(write(sv[1], &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr) &&
	    write(sv[1], km, split) == (ssize_t)split,
	    "keymap: wrote header + half the text");
	tally_check(bus_conn_recv_nb(&conn, &out) == 1,
	    "keymap: partial text returns 1");

	total = sizeof(km);
	tally_check(write(sv[1], km + split, total - split) ==
	    (ssize_t)(total - split),
	    "keymap: wrote the rest of the text");
	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "keymap: completed text returns 0");

	got = bus_conn_take_keymap(&conn, &got_len);
	tally_check(got != NULL && got_len == sizeof(km) &&
	    memcmp(got, km, sizeof(km)) == 0,
	    "keymap: split text reassembles intact");
	free(got);

	close(sv[0]);
	close(sv[1]);
}

/*
 * A keymap only ever travels to a session.  A compositor-role
 * connection rejects an inbound KEYMAP at the header, before it
 * allocates for the payload, so a session peer cannot make it churn up
 * to BUS_KEYMAP_MAX on a message it was never allowed to send.
 */
static void
test_nb_keymap_rejected_at_compositor(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	struct bus_hdr	hdr;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_KEYMAP;
	hdr.len = BUS_KEYMAP_MAX;	/* a large would-be allocation */
	hdr.seq = 0;

	tally_check(write(sv[1], &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr),
	    "keymap: wrote a KEYMAP header at a compositor conn");
	tally_check(bus_conn_recv_nb(&conn, &out) == -1,
	    "keymap: compositor conn rejects an inbound keymap");
	tally_check(conn.recv_keymap == NULL,
	    "keymap: rejected keymap allocated no buffer");

	close(sv[0]);
	close(sv[1]);
}

/*
 * The sender refuses a keymap outside 1..BUS_KEYMAP_MAX, and the
 * receiver rejects an over-limit KEYMAP header before it allocates.
 */
static void
test_nb_keymap_limits(void)
{
	struct bus_conn	conn, sender;
	struct bus_msg	out;
	struct bus_hdr	hdr;
	char		one = 'x';
	int		sv[2], p[2];

	/* Sender bounds: NULL text, zero size, over the maximum. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0)
		return;
	bus_conn_init(&sender, p[0], BUS_ROLE_COMPOSITOR);
	sender.handshake_done = 1;
	tally_check(bus_conn_send_keymap(&sender, NULL, 1) == -1,
	    "keymap: send rejects NULL text");
	tally_check(bus_conn_send_keymap(&sender, &one, 0) == -1,
	    "keymap: send rejects zero size");
	tally_check(bus_conn_send_keymap(&sender, &one,
	    (size_t)BUS_KEYMAP_MAX + 1) == -1,
	    "keymap: send rejects over-limit size");
	close(p[0]);
	close(p[1]);

	/* Receiver bounds: an over-limit KEYMAP header is rejected. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_SESSION);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_KEYMAP;
	hdr.len = (uint64_t)BUS_KEYMAP_MAX + 1;
	hdr.seq = 0;
	tally_check(write(sv[1], &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr),
	    "keymap: wrote over-limit header");
	tally_check(bus_conn_recv_nb(&conn, &out) == -1,
	    "keymap: recv_nb rejects over-limit header");

	close(sv[0]);
	close(sv[1]);
}

/*
 * Write two messages back-to-back.  recv_nb returns each one, then
 * returns 1 when drained.
 */
/*
 * Send into a closed peer.  MSG_NOSIGNAL on every send path is what
 * makes this -1/EPIPE instead of death by SIGPIPE — the disposition
 * here stays at default ON PURPOSE, so removing MSG_NOSIGNAL kills
 * this whole test process, loudly.
 */
static void
test_send_dead_peer(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	close(sv[1]);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.len = 0;
	tally_check(bus_conn_send(&conn, &msg) == -1,
	    "dead peer: send returns -1, never SIGPIPE");
	close(sv[0]);
}

/* The SCM_RIGHTS path has its own sendmsg — same contract. */
static void
test_send_fd_dead_peer(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2], pv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	if (pipe(pv) != 0) {
		close(sv[0]);
		close(sv[1]);
		return;
	}
	bus_conn_init(&conn, sv[0], BUS_ROLE_SESSION);
	conn.handshake_done = 1;
	close(sv[1]);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = 4096;
	tally_check(bus_conn_send_fd(&conn, &msg, pv[0]) == -1,
	    "dead peer: send_fd returns -1, never SIGPIPE");
	close(pv[0]);
	close(pv[1]);
	close(sv[0]);
}

static void
test_nb_multiple_messages(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	raw_send_msg(sv[1], BUS_MSG_SURFACE_CREATE, 0);
	raw_send_msg(sv[1], BUS_MSG_SURFACE_DESTROY, 1);

	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: first of two returns 0");
	tally_check(out.hdr.type == BUS_MSG_SURFACE_CREATE,
	    "nb: first msg is SURFACE_CREATE");

	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: second of two returns 0");
	tally_check(out.hdr.type == BUS_MSG_SURFACE_DESTROY,
	    "nb: second msg is SURFACE_DESTROY");

	tally_check(bus_conn_recv_nb(&conn, &out) == 1,
	    "nb: drained, returns 1");

	close(sv[0]);
	close(sv[1]);
}

/*
 * Direction enforcement in nonblocking mode — KEY is TO_SESSION,
 * so compositor role must reject it.
 */
static void
test_nb_direction_enforcement(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	raw_send_msg(sv[1], BUS_MSG_KEY, 0);

	tally_check(bus_conn_recv_nb(&conn, &out) == -1,
	    "nb: direction violation returns -1");

	close(sv[0]);
	close(sv[1]);
}

/* --- fd passing tests ------------------------------------------------------ */

/*
 * Send SHM_CREATE with a pipe fd via SCM_RIGHTS, verify the received
 * fd is usable — write on the original pipe, read from the passed fd.
 */
static void
test_send_recv_fd(void)
{
	struct bus_conn	sender, receiver;
	struct bus_msg	msg, out;
	int		sv[2], pv[2], recv_fd;
	char		buf[4];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	if (pipe(pv) != 0) {
		close(sv[0]);
		close(sv[1]);
		return;
	}

	bus_conn_init(&sender, sv[0], BUS_ROLE_SESSION);
	bus_conn_init(&receiver, sv[1], BUS_ROLE_COMPOSITOR);
	sender.handshake_done = 1;
	receiver.handshake_done = 1;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = 4096;

	tally_check(bus_conn_send_fd(&sender, &msg, pv[0]) == 0,
	    "fd: send_fd succeeds");
	(void)close(pv[0]);	/* close our copy of the read end */

	tally_check(bus_conn_recv_fd(&receiver, &out, &recv_fd) == 0,
	    "fd: recv_fd succeeds");
	tally_check(recv_fd >= 0, "fd: received fd is valid");
	tally_check(out.hdr.type == BUS_MSG_SHM_CREATE, "fd: correct type");
	tally_check(out.u.shm_create.shm_id == 1, "fd: correct shm_id");
	tally_check(out.u.shm_create.size == 4096, "fd: correct size");

	/* Verify the fd works. */
	tally_check(write(pv[1], "shm!", 4) == 4, "fd: wrote to pipe");
	tally_check(read(recv_fd, buf, 4) == 4 &&
	    memcmp(buf, "shm!", 4) == 0,
	    "fd: read from received fd matches");

	(void)close(pv[1]);
	(void)close(recv_fd);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * Send a message via send_fd with fd=-1 (no ancillary data).
 * recv_fd should return *fd = -1.
 */
static void
test_recv_fd_no_fd(void)
{
	struct bus_conn	sender, receiver;
	struct bus_msg	msg, out;
	int		sv[2], recv_fd;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;

	bus_conn_init(&sender, sv[0], BUS_ROLE_SESSION);
	bus_conn_init(&receiver, sv[1], BUS_ROLE_COMPOSITOR);
	sender.handshake_done = 1;
	receiver.handshake_done = 1;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_DESTROY;
	msg.hdr.len = sizeof(msg.u.shm_destroy);
	msg.u.shm_destroy.shm_id = 1;

	tally_check(bus_conn_send_fd(&sender, &msg, -1) == 0,
	    "fd: send_fd without fd succeeds");

	tally_check(bus_conn_recv_fd(&receiver, &out, &recv_fd) == 0,
	    "fd: recv_fd without fd succeeds");
	tally_check(recv_fd == -1, "fd: no fd received when none sent");
	tally_check(out.hdr.type == BUS_MSG_SHM_DESTROY, "fd: correct type");
	tally_check(out.u.shm_destroy.shm_id == 1, "fd: correct shm_id");

	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* --- every descriptor accounted for ------------------------------------ */

/*
 * Whether no copy of pipe p's write end is left open anywhere but in
 * nothing: a read on its read end (non-blocking) sees EOF.  A leaked
 * copy shows as EAGAIN instead.  Proven this way, not by fcntl on a
 * number the kernel may have handed out again.
 */
static int
pipe_eof(int rd)
{
	char	c;

	return (read(rd, &c, 1) == 0);
}

/* A pipe whose read end does not block, so a leak reads as EAGAIN. */
static int
nb_pipe(int pv[2])
{
	return (pipe(pv) != 0 || fcntl(pv[0], F_SETFL, O_NONBLOCK) != 0 ?
	    -1 : 0);
}

/*
 * One SHM_CREATE (seq 0) with n descriptors in one SCM_RIGHTS, sent
 * raw: each is the write end of pipe i, whose read end stays in rd[i];
 * our copies of the write ends are closed once sent.
 */
static int
send_fds(int s, int n, int *rd)
{
	struct bus_msg	 msg;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	int		 pv[2], wr[4], i, rc;

	for (i = 0; i < n; i++) {
		if (nb_pipe(pv) != 0)
			return (-1);
		rd[i] = pv[0];
		wr[i] = pv[1];
	}
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = 4096;
	iov.iov_base = &msg;
	iov.iov_len = sizeof(msg.hdr) + (size_t)msg.hdr.len;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.buf;
	mh.msg_controllen = CMSG_SPACE((size_t)n * sizeof(int));
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
	memcpy(CMSG_DATA(cp), wr, (size_t)n * sizeof(int));
	rc = sendmsg(s, &mh, 0) == (ssize_t)iov.iov_len ? 0 : -1;
	for (i = 0; i < n; i++)
		(void)close(wr[i]);
	return (rc);
}

/*
 * bus_conn_recv_fd with two descriptors in one message keeps the first
 * and closes the second (the buffer's alignment has room for both, so
 * no truncation says so); with three the kernel truncates, and the
 * receive fails with all it installed closed.  Then the same through
 * bus_conn_recv_nb and bus_conn_take_fd.
 */
static void
test_fd_extra(void)
{
	struct bus_conn	c;
	struct bus_msg	out;
	int		sv[2], rd[3], fd, i, n;

	for (n = 2; n <= 3; n++) {
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
		    sv) != 0 || send_fds(sv[1], n, rd) != 0) {
			tally_check(0, "fd extra: setup");
			return;
		}
		bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
		c.handshake_done = 1;
		if (n == 2) {
			tally_check(bus_conn_recv_fd(&c, &out, &fd) == 0 &&
			    fd >= 0 && pipe_eof(rd[1]) && !pipe_eof(rd[0]),
			    "fd extra: two fds, blocking: the first kept, the "
			    "second closed");
			if (fd >= 0)
				(void)close(fd);
			tally_check(pipe_eof(rd[0]),
			    "fd extra: the kept one is "
			    "the caller's to close");
		} else {
			tally_check(bus_conn_recv_fd(&c, &out, &fd) == -1 &&
			    fd == -1 && pipe_eof(rd[0]) && pipe_eof(rd[1]) &&
			    pipe_eof(rd[2]), "fd extra: three fds, blocking: "
			    "truncated, refused, none leaked");
		}
		for (i = 0; i < n; i++)
			(void)close(rd[i]);
		(void)close(sv[0]);
		(void)close(sv[1]);
	}

	for (n = 2; n <= 3; n++) {
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
		    sv) != 0 || send_fds(sv[1], n, rd) != 0) {
			tally_check(0, "fd extra nb: setup");
			return;
		}
		bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
		c.handshake_done = 1;
		(void)bus_conn_set_nonblock(&c);
		if (n == 2) {
			tally_check(bus_conn_recv_nb(&c, &out) == 0 &&
			    pipe_eof(rd[1]) && !pipe_eof(rd[0]),
			    "fd extra: two fds, nb: the first pending, the "
			    "second closed");
			fd = bus_conn_take_fd(&c);
			tally_check(fd >= 0 && !pipe_eof(rd[0]),
			    "fd extra: nb: the first taken");
			if (fd >= 0)
				(void)close(fd);
		} else {
			tally_check(bus_conn_recv_nb(&c, &out) == -1 &&
			    c.recv_fd == -1 && pipe_eof(rd[0]) &&
			    pipe_eof(rd[1]) && pipe_eof(rd[2]),
			    "fd extra: three fds, nb: truncated, refused, "
			    "none leaked");
		}
		for (i = 0; i < n; i++)
			(void)close(rd[i]);
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
}

/*
 * A pending fd no handler took goes with a receive that fails: an
 * SHM_CREATE with its fd, not taken, then a message the compositor
 * may not receive.
 */
static void
test_fd_pending_on_error(void)
{
	struct bus_conn	c;
	struct bus_msg	out;
	int		sv[2], rd[1];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    send_fds(sv[1], 1, rd) != 0) {
		tally_check(0, "fd pending: setup");
		return;
	}
	bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
	c.handshake_done = 1;
	(void)bus_conn_set_nonblock(&c);
	tally_check(bus_conn_recv_nb(&c, &out) == 0 && c.recv_fd >= 0 &&
	    !pipe_eof(rd[0]), "fd pending: an SHM_CREATE, its fd pending");
	(void)raw_send_msg(sv[1], BUS_MSG_KEY, 1);
	tally_check(bus_conn_recv_nb(&c, &out) == -1 && c.recv_fd == -1 &&
	    pipe_eof(rd[0]), "fd pending: a failed receive closes it");
	(void)close(rd[0]);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * bus_conn_recv_fd's failures close the fd that came: one with a header
 * of no known type, one whose payload stops short (the peer gone).
 */
static void
test_recv_fd_fail_closes(void)
{
	struct bus_conn	c;
	struct bus_msg	out;
	struct msghdr	mh;
	struct iovec	iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct bus_hdr	hdr;
	int		sv[2], pv[2], fd, i;

	for (i = 0; i < 2; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
		    nb_pipe(pv) != 0) {
			tally_check(0, "recv_fd fail: setup");
			return;
		}
		memset(&hdr, 0, sizeof(hdr));
		hdr.type = i == 0 ? 0x7777 : BUS_MSG_SHM_CREATE;
		hdr.len = i == 0 ? 0 : sizeof(out.u.shm_create);
		iov.iov_base = &hdr;
		iov.iov_len = sizeof(hdr);
		memset(&mh, 0, sizeof(mh));
		memset(&cm, 0, sizeof(cm));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.buf;
		mh.msg_controllen = sizeof(cm.buf);
		cp = CMSG_FIRSTHDR(&mh);
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cp), &pv[1], sizeof(int));
		if (sendmsg(sv[1], &mh, 0) != (ssize_t)sizeof(hdr)) {
			tally_check(0, "recv_fd fail: send");
			return;
		}
		(void)close(pv[1]);
		(void)close(sv[1]);	/* the payload never comes */
		bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
		c.handshake_done = 1;
		tally_check(bus_conn_recv_fd(&c, &out, &fd) == -1 && fd == -1 &&
		    pipe_eof(pv[0]), "%s", i == 0 ?
		    "recv_fd fail: an unknown type, its fd closed" :
		    "recv_fd fail: a payload cut short, its fd closed");
		(void)close(pv[0]);
		(void)close(sv[0]);
	}
}

/*
 * bus_conn_close: the pending fd and the keymap go, conn->fd stays, and
 * a second call does nothing.
 */
static void
test_conn_close(void)
{
	struct bus_conn	c;
	int		pv[2], sv[2];

	if (nb_pipe(pv) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "close: setup");
		return;
	}
	bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
	c.recv_fd = pv[1];
	c.recv_keymap = malloc(16);
	c.recv_keymap_len = 16;
	bus_conn_close(&c);
	tally_check(c.recv_fd == -1 && c.recv_keymap == NULL &&
	    c.recv_keymap_len == 0 && pipe_eof(pv[0]),
	    "close: the pending fd closed, the keymap freed");
	bus_conn_close(&c);
	tally_check(c.recv_fd == -1 && fcntl(sv[0], F_GETFD) != -1,
	    "close: twice is safe, and conn->fd is the caller's");
	(void)close(pv[0]);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* A HELLO_ACK of minor, endian, status and major, sent by the server. */
static void
send_ack(struct bus_conn *srv, uint64_t endian, uint64_t status,
    uint64_t major, uint64_t minor)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_HELLO_ACK;
	msg.hdr.len = sizeof(msg.u.hello_ack);
	msg.u.hello_ack.endian = endian;
	msg.u.hello_ack.status = status;
	msg.u.hello_ack.version_major = major;
	msg.u.hello_ack.version_minor = minor;
	(void)bus_conn_send(srv, &msg);
}

/*
 * The handshake in halves: HELLO sent, the ACK taken from
 * bus_conn_recv_nb later, the peer's minor recorded -- a minor 1 peer
 * shows as one, for the caller to refuse.  hello_take refuses anything
 * but a well-formed ACK of our major.
 */
static void
test_hello_split(void)
{
	static const struct {
		uint64_t	endian, status, major;
		const char	*what;
	} bad[] = {
		{ 0x0807060504030201ULL, 0, BUS_VERSION_MAJOR, "endian" },
		{ BUS_ENDIAN_MAGIC, 1, BUS_VERSION_MAJOR, "status" },
		{ BUS_ENDIAN_MAGIC, 0, BUS_VERSION_MAJOR + 1, "major" },
	};
	struct bus_conn	cli, srv;
	struct bus_msg	msg;
	int		sv[2], rc;
	size_t		i;
	char		what[64];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "hello split: socketpair");
		return;
	}
	bus_conn_init(&cli, sv[0], BUS_ROLE_COMPOSITOR);
	bus_conn_init(&srv, sv[1], BUS_ROLE_SESSION);
	(void)bus_conn_set_nonblock(&cli);
	tally_check(bus_conn_hello_send(&cli) == 0 && bus_conn_recv(&srv,
	    &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_HELLO &&
	    msg.u.hello.version_minor == BUS_VERSION_MINOR,
	    "hello split: HELLO sent, our minor in it");
	tally_check(bus_conn_recv_nb(&cli, &msg) == 1 && !cli.handshake_done,
	    "hello split: no ACK yet: the client does not wait");
	send_ack(&srv, BUS_ENDIAN_MAGIC, 0, BUS_VERSION_MAJOR, 1);
	while ((rc = bus_conn_recv_nb(&cli, &msg)) == 1)
		continue;
	tally_check(rc == 0 && bus_conn_hello_take(&cli, &msg) == 0 &&
	    cli.handshake_done && cli.peer_minor == 1 &&
	    cli.peer_major == BUS_VERSION_MAJOR,
	    "hello split: the ACK taken from recv_nb, a minor 1 peer seen");
	tally_check(bus_conn_hello_take(&cli, &msg) == 0,
	    "hello split: take is a check, not a receive");
	(void)close(sv[0]);
	(void)close(sv[1]);

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_HELLO_ACK;
		msg.u.hello_ack.endian = bad[i].endian;
		msg.u.hello_ack.status = bad[i].status;
		msg.u.hello_ack.version_major = bad[i].major;
		bus_conn_init(&cli, -1, BUS_ROLE_COMPOSITOR);
		(void)snprintf(what, sizeof(what), "hello split: a bad %s "
		    "refused", bad[i].what);
		tally_check(bus_conn_hello_take(&cli, &msg) == -1 &&
		    !cli.handshake_done, "%s", what);
	}
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PONG;
	bus_conn_init(&cli, -1, BUS_ROLE_COMPOSITOR);
	tally_check(bus_conn_hello_take(&cli, &msg) == -1 &&
	    !cli.handshake_done,
	    "hello split: another type is no ACK");
}

/*
 * Verify SHM_CREATE direction: session → compositor.
 * Compositor cannot send it; session cannot receive it.
 */
static void
test_shm_direction(void)
{
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SHM_CREATE, -1,
	    "direction: session rejects SHM_CREATE");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SHM_CREATE, 0,
	    "direction: compositor accepts SHM_CREATE");

	check_direction(BUS_ROLE_SESSION, BUS_MSG_SHM_DESTROY, -1,
	    "direction: session rejects SHM_DESTROY");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SHM_DESTROY, 0,
	    "direction: compositor accepts SHM_DESTROY");
}

/*
 * scrotwmd sends SHM_CREATE, its memfd beside it, before it reads
 * anything; a ping sent then gets its PONG after that message.
 */
static void
test_ping_after_unasked(void)
{
	struct bus_conn	cli, srv;
	struct bus_msg	msg;
	int		sv[2], pfd[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	if (pipe(pfd) != 0) {
		close(sv[0]);
		close(sv[1]);
		return;
	}
	bus_conn_init(&cli, sv[0], BUS_ROLE_COMPOSITOR);
	bus_conn_init(&srv, sv[1], BUS_ROLE_SESSION);
	cli.handshake_done = srv.handshake_done = 1;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = 4096;
	tally_check(bus_conn_send_fd(&srv, &msg, pfd[0]) == 0,
	    "ping: SHM_CREATE sent first");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PONG;
	tally_check(bus_conn_send(&srv, &msg) == 0, "ping: PONG queued");

	tally_check(bus_conn_ping(&cli) == 0,
	    "ping: PONG found past SHM_CREATE");
	tally_check(bus_conn_recv(&srv, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_PING, "ping: peer got the PING");

	close(pfd[0]);
	close(pfd[1]);
	close(sv[0]);
	close(sv[1]);
}

/*
 * recv_nb must recover after rejecting an invalid message.
 * Write garbage type, verify -1, then write valid PING, verify 0.
 */
static void
test_nb_recovery_after_error(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	/* Send message with unknown type — header validation fails. */
	{
		struct bus_hdr	bad;

		memset(&bad, 0, sizeof(bad));
		bad.type = 0xDEAD;
		bad.len = 0;
		bad.seq = 0;
		(void)write(sv[1], &bad, sizeof(bad));
	}

	tally_check(bus_conn_recv_nb(&conn, &out) == -1,
	    "nb: invalid type returns -1");

	/* Now send valid PING — state machine must be clean. */
	raw_send_msg(sv[1], BUS_MSG_PING, 0);

	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: recovery after error succeeds");
	tally_check(out.hdr.type == BUS_MSG_PING,
	    "nb: recovered msg is PING");

	close(sv[0]);
	close(sv[1]);
}

/*
 * recv_nb must reject post-handshake HELLO replay.
 */
static void
test_nb_hello_replay(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	raw_send_msg(sv[1], BUS_MSG_HELLO, 0);

	tally_check(bus_conn_recv_nb(&conn, &out) == -1,
	    "nb: post-handshake HELLO rejected");

	close(sv[0]);
	close(sv[1]);
}

/*
 * recv_nb must reject out-of-order sequence numbers.
 */
static void
test_nb_sequence_violation(void)
{
	struct bus_conn	conn;
	struct bus_msg	out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;
	bus_conn_set_nonblock(&conn);

	/* First message seq=0 accepted. */
	raw_send_msg(sv[1], BUS_MSG_SURFACE_CREATE, 0);
	tally_check(bus_conn_recv_nb(&conn, &out) == 0,
	    "nb: seq 0 accepted");

	/* Skip seq=1, send seq=5 — must reject. */
	raw_send_msg(sv[1], BUS_MSG_SURFACE_DESTROY, 5);
	tally_check(bus_conn_recv_nb(&conn, &out) == -1,
	    "nb: seq skip rejected");

	close(sv[0]);
	close(sv[1]);
}

/*
 * recv_fd must close the received fd on direction violation.
 * Send SHM_CREATE (TO_COMPOSITOR) to a SESSION-role conn with a pipe fd.
 * recv_fd must return -1 AND close the fd (so *fd == -1).
 */
static void
test_recv_fd_direction_closes_fd(void)
{
	struct bus_conn	sender, receiver;
	struct bus_msg	msg, out;
	int		sv[2], pv[2], recv_fd;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	if (pipe(pv) != 0) {
		close(sv[0]);
		close(sv[1]);
		return;
	}

	bus_conn_init(&sender, sv[0], BUS_ROLE_SESSION);
	/* Receiver is SESSION role — SHM_CREATE (TO_COMPOSITOR) is wrong. */
	bus_conn_init(&receiver, sv[1], BUS_ROLE_SESSION);
	sender.handshake_done = 1;
	receiver.handshake_done = 1;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = 4096;

	tally_check(bus_conn_send_fd(&sender, &msg, pv[0]) == 0,
	    "fd: sent SHM_CREATE with fd to wrong role");
	(void)close(pv[0]);

	tally_check(bus_conn_recv_fd(&receiver, &out, &recv_fd) == -1,
	    "fd: direction violation returns -1");
	tally_check(recv_fd == -1,
	    "fd: direction violation closed received fd");

	(void)close(pv[1]);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * set_nonblock on an invalid fd must return -1.
 */
static void
test_nb_set_nonblock_bad_fd(void)
{
	struct bus_conn	conn;

	bus_conn_init(&conn, -1, BUS_ROLE_COMPOSITOR);
	tally_check(bus_conn_set_nonblock(&conn) == -1,
	    "nb: set_nonblock on fd -1 returns -1");
}

/* --- the bus over a byte stream ------------------------------------------ */

/* The case a blocking call is inside, for the alarm to name. */
static const char	*running = "(before the first case)";

/*
 * Name the case and give it its own deadline.  A case that finishes
 * leaves the deadline armed for the next one, which re-arms it.
 */
static void
begin_case(const char *what)
{
	running = what;
	alarm(20);
}

static void
on_alarm(int sig)
{
	(void)sig;
	(void)write(STDERR_FILENO, "  FAIL: hung in: ", 17);
	(void)write(STDERR_FILENO, running, strlen(running));
	(void)write(STDERR_FILENO, "\n", 1);
	_exit(1);
}

/*
 * A pty pair in raw mode is the nearest thing a host has to a guest's
 * virtio-console port: a character device, no ancillary data, no
 * MSG_NOSIGNAL.  The session role serves on the slave in a child, the
 * compositor role drives the master, and every path the guest's
 * compositor will use — the blocking handshake, send, recv, ping —
 * must work byte for byte as it does on a socket.
 */
static int
pty_raw_pair(int *mfd, int *sfd)
{
	struct termios	tio;

	if (openpty(mfd, sfd, NULL, NULL, NULL) != 0)
		return (-1);
	/* Raw: the line discipline must not touch a single byte. */
	if (tcgetattr(*sfd, &tio) != 0) {
		close(*mfd);
		close(*sfd);
		return (-1);
	}
	cfmakeraw(&tio);
	if (tcsetattr(*sfd, TCSANOW, &tio) != 0) {
		close(*mfd);
		close(*sfd);
		return (-1);
	}
	return (0);
}

/*
 * A pty is asynchronous: bytes written to one end reach the other
 * when the line discipline's work runs.  Wait for them, bounded, as
 * the compositor's event loop would.
 */
static int
pty_readable(int fd)
{
	struct pollfd	pfd;

	pfd.fd = fd;
	pfd.events = POLLIN;
	return (poll(&pfd, 1, 2000) == 1);
}

static void
test_stream_pty(void)
{
	begin_case("stream over a pty");
	struct bus_conn	conn;
	struct bus_msg	msg;
	pid_t		pid;
	int		mfd, sfd, sv[2], pv[2], status;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "stream: socketpair");
		return;
	}
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	tally_check(conn.stream == 0, "stream: a socket is not a stream");
	close(sv[0]);
	close(sv[1]);

	if (pty_raw_pair(&mfd, &sfd) != 0) {
		tally_check(0, "stream: openpty");
		return;
	}
	pid = fork();
	if (pid < 0) {
		tally_check(0, "stream: fork");
		close(mfd);
		close(sfd);
		return;
	}
	if (pid == 0) {
		close(mfd);
		server_loop(sfd);
		/* NOTREACHED */
	}
	close(sfd);

	bus_conn_init(&conn, mfd, BUS_ROLE_COMPOSITOR);
	tally_check(conn.stream == 1, "stream: a pty is judged a stream");
	if (bus_conn_handshake_client(&conn) != 0) {
		/*
		 * Nothing below can be waited for: the server never saw
		 * a HELLO and would hold every read forever.  The cases
		 * it would have run are failures, not silence.
		 */
		tally_check(0, "stream: handshake over a byte stream");
		tally_check(0, "stream: SURFACE_CREATE arrives intact");
		tally_check(0, "stream: the lifecycle arrives in order");
		tally_check(0, "stream: ping/pong");
		tally_check(0,
		    "stream: SURFACE_CLOSE answered by SURFACE_DESTROY");
		tally_check(0, "stream: send_fd is refused with ENOTSOCK");
		tally_check(0,
		    "stream: send_fd without a descriptor is a send");
		tally_check(0, "stream: server exited cleanly");
		kill(pid, SIGKILL);
		close(mfd);
		waitpid(pid, &status, 0);
		return;
	}
	tally_check(1, "stream: handshake over a byte stream");
	tally_check(bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_CREATE &&
	    msg.u.surface_create.surface_id == 42,
	    "stream: SURFACE_CREATE arrives intact");
	tally_check(bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_DAMAGE &&
	    bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_RESIZE &&
	    bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_DESTROY,
	    "stream: the lifecycle arrives in order");
	tally_check(bus_conn_ping(&conn) == 0, "stream: ping/pong");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CLOSE;
	msg.hdr.len = sizeof(msg.u.surface_close);
	msg.u.surface_close.surface_id = 7;
	tally_check(bus_conn_send(&conn, &msg) == 0 &&
	    bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_SURFACE_DESTROY &&
	    msg.u.surface_destroy.surface_id == 7,
	    "stream: SURFACE_CLOSE answered by SURFACE_DESTROY");

	/* A descriptor cannot cross a byte stream, and is refused. */
	if (pipe(pv) == 0) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SHM_CREATE;
		msg.hdr.len = sizeof(msg.u.shm_create);
		msg.u.shm_create.shm_id = 1;
		msg.u.shm_create.size = 4096;
		errno = 0;
		tally_check(bus_conn_send_fd(&conn, &msg, pv[0]) == -1 &&
		    errno == ENOTSOCK,
		    "stream: send_fd is refused with ENOTSOCK");
		close(pv[0]);
		close(pv[1]);
	} else
		tally_check(0, "stream: pipe");

	/* Without a descriptor, send_fd is a plain send. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = 7;
	tally_check(bus_conn_send_fd(&conn, &msg, -1) == 0 &&
	    bus_conn_recv(&conn, &msg) == 0 &&
	    msg.hdr.type == BUS_MSG_PONG,
	    "stream: send_fd without a descriptor is a send");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	if (bus_conn_send(&conn, &msg) != 0)
		kill(pid, SIGKILL);	/* a server never told never leaves */
	close(mfd);
	waitpid(pid, &status, 0);
	tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "stream: server exited cleanly");
}

/*
 * The nonblocking receive over a byte stream: the fd-capturing header
 * phase reads plainly, a split message reassembles, a closed slave is
 * an end of stream, and recv_fd delivers no descriptor.
 */
static void
test_stream_nb(void)
{
	begin_case("nonblocking stream over a pty");
	struct bus_conn	conn;
	struct bus_msg	msg, out;
	int		mfd, sfd, fd;
	size_t		half;

	if (pty_raw_pair(&mfd, &sfd) != 0) {
		tally_check(0, "stream nb: openpty");
		return;
	}
	bus_conn_init(&conn, mfd, BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	raw_send_msg(sfd, BUS_MSG_SHM_DESTROY, 0);
	fd = 12345;
	tally_check(bus_conn_recv_fd(&conn, &out, &fd) == 0 &&
	    out.hdr.type == BUS_MSG_SHM_DESTROY && fd == -1,
	    "stream nb: recv_fd delivers the message and no descriptor");

	bus_conn_set_nonblock(&conn);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.seq = 1;
	msg.hdr.len = 0;
	half = sizeof(msg.hdr) / 2;
	tally_check(write(sfd, &msg, half) == (ssize_t)half &&
	    pty_readable(mfd) &&
	    bus_conn_recv_nb(&conn, &out) == 1,
	    "stream nb: half a header is incomplete");
	tally_check(write(sfd, (const uint8_t *)&msg + half,
	    sizeof(msg.hdr) - half) == (ssize_t)(sizeof(msg.hdr) - half) &&
	    pty_readable(mfd) &&
	    bus_conn_recv_nb(&conn, &out) == 0 &&
	    out.hdr.type == BUS_MSG_PING,
	    "stream nb: the rest completes the PING");

	close(sfd);
	tally_check(pty_readable(mfd) && bus_conn_recv_nb(&conn, &out) == -1,
	    "stream nb: a closed stream returns -1");
	close(mfd);
}

/*
 * The GPU buffer messages' descriptors: BUF_ADD's is the receiver's to
 * take; one beside a BUF_FRAME, which carries none, is closed as the
 * message completes; one never taken is closed when the next message
 * starts.
 */
static void
test_buf_fds(void)
{
	struct bus_conn	c, s;
	struct bus_msg	m, out;
	int		sv[2], pv[2], fd = -1;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    nb_pipe(pv) != 0) {
		tally_check(0, "buf fds: setup");
		return;
	}
	bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
	bus_conn_init(&s, sv[1], BUS_ROLE_SESSION);
	c.handshake_done = s.handshake_done = 1;
	(void)bus_conn_set_nonblock(&c);

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_ADD;
	m.hdr.len = sizeof(m.u.buf_add);
	tally_check(bus_conn_send_fd(&s, &m, pv[1]) == 0 &&
	    bus_conn_recv_nb(&c, &out) == 0 &&
	    out.hdr.type == BUS_MSG_BUF_ADD &&
	    (fd = bus_conn_take_fd(&c)) >= 0, "buf fds: BUF_ADD's fd taken");
	if (fd >= 0)
		(void)close(fd);

	m.hdr.type = BUS_MSG_BUF_FRAME;
	m.hdr.len = sizeof(m.u.buf_frame);
	tally_check(bus_conn_send_fd(&s, &m, pv[1]) == 0 &&
	    bus_conn_recv_nb(&c, &out) == 0 &&
	    out.hdr.type == BUS_MSG_BUF_FRAME &&
	    bus_conn_take_fd(&c) == -1, "buf fds: an fd beside BUF_FRAME "
	    "closed, none to take");

	m.hdr.type = BUS_MSG_BUF_ADD;
	m.hdr.len = sizeof(m.u.buf_add);
	tally_check(bus_conn_send_fd(&s, &m, pv[1]) == 0 &&
	    bus_conn_recv_nb(&c, &out) == 0, "buf fds: a BUF_ADD, its fd "
	    "not taken");
	m.hdr.type = BUS_MSG_BUF_REMOVE;
	m.hdr.len = sizeof(m.u.buf_remove);
	tally_check(bus_conn_send(&s, &m) == 0 && bus_conn_recv_nb(&c,
	    &out) == 0 &&
	    bus_conn_take_fd(&c) == -1, "buf fds: the next message closed it");
	(void)close(pv[1]);
	tally_check(pipe_eof(pv[0]),
	    "buf fds: no copy of the write end is left");
	(void)close(pv[0]);
	bus_conn_close(&c);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * The outbound queue from wfd to rfd, which never reads until the end:
 * a configure, a BUF_FORMATS and 1000 releases, more until one does not
 * fit; dom0 never waits, drops whole what does not fit in BUS_OUT_MAX,
 * and refuses a direct send while bytes wait.  When the peer drains, the
 * stream parses whole, every message received in order.
 */
static void
buf_queue_run(int wfd, int rfd, const char *what)
{
	struct bus_conn	c, s;
	struct bus_msg	m, out;
	char		name[128];
	int		i, rc, got, queued, dropped, pv[2];

	bus_conn_init(&c, wfd, BUS_ROLE_COMPOSITOR);
	bus_conn_init(&s, rfd, BUS_ROLE_SESSION);
	c.handshake_done = s.handshake_done = 1;
	(void)bus_conn_set_nonblock(&s);
	got = queued = dropped = 0;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_PING;
	(void)snprintf(name, sizeof(name), "buf queue, %s: a blocking fd "
	    "never queues", what);
	tally_check(bus_conn_queue(&c, &m, -1) == -1, "%s", name);
	(void)bus_conn_set_nonblock(&c);

	m.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	m.hdr.len = sizeof(m.u.surface_configure);
	m.u.surface_configure.surface_id = 1;
	if (bus_conn_queue(&c, &m, -1) == 0)
		queued++;
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_FORMATS;
	m.hdr.len = sizeof(m.u.buf_formats);
	if (bus_conn_queue(&c, &m, -1) == 0)
		queued++;
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_RELEASE;
	m.hdr.len = sizeof(m.u.buf_release);
	for (i = 0; i < 1000 || (dropped == 0 && i < 10000); i++) {
		m.u.buf_release.n = 1;
		m.u.buf_release.serial[0] = (uint64_t)i + 1;
		if ((rc = bus_conn_queue(&c, &m, -1)) == 0)
			queued++;
		else if (rc == 1)
			dropped++;
		else
			break;
	}
	(void)snprintf(name, sizeof(name), "buf queue, %s: never waits; what "
	    "does not fit dropped whole", what);
	tally_check(queued >= 2 && i >= 1000 && i < 10000 && dropped > 0 &&
	    c.out_dropped == (uint64_t)dropped && bus_conn_queued(&c) > 0 &&
	    bus_conn_queued(&c) <= BUS_OUT_MAX, "%s", name);
	(void)snprintf(name, sizeof(name), "buf queue, %s: a direct send "
	    "refused while bytes wait", what);
	tally_check(bus_conn_send(&c, &m) == -1 && errno == EBUSY, "%s", name);
	if (!c.stream && pipe(pv) == 0) {
		tally_check(bus_conn_send_fd(&c, &m, pv[1]) == -1 &&
		    errno == EBUSY,
		    "buf queue: a send with an fd refused while bytes wait");
		(void)close(pv[0]);
		(void)close(pv[1]);
	}
	m.hdr.type = BUS_MSG_SHM_CREATE;
	m.hdr.len = sizeof(m.u.shm_create);
	(void)snprintf(name, sizeof(name), "buf queue, %s: an fd's message "
	    "without its fd refused", what);
	tally_check(bus_conn_queue(&c, &m, -1) == -1, "%s", name);

	/* The peer drains; dom0 flushes as it can. */
	for (i = 0; i < 100000 && got < queued; i++) {
		(void)bus_conn_flush(&c);
		while ((rc = bus_conn_recv_nb(&s, &out)) == 0)
			got++;
		if (rc == -1)
			break;
	}
	(void)snprintf(name, sizeof(name), "buf queue, %s: drained, the "
	    "stream parses whole, in order", what);
	tally_check(got == queued && bus_conn_flush(&c) == 0 &&
	    bus_conn_queued(&c) == 0, "%s", name);
	bus_conn_close(&c);
	bus_conn_close(&s);
}

/* The queue over a socket, and over a pipe: a byte stream, as a VM's. */
static void
test_buf_queue(void)
{
	int	sv[2], pv[2], small;

	small = 4096;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small,
	    sizeof(small)) != 0 || setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF,
	    &small, sizeof(small)) != 0) {
		tally_check(0, "buf queue: setup");
		return;
	}
	buf_queue_run(sv[0], sv[1], "socket");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if (pipe(pv) != 0 || fcntl(pv[1], F_SETPIPE_SZ, small) < 0) {
		tally_check(0, "buf queue: pipe setup");
		return;
	}
	buf_queue_run(pv[1], pv[0], "byte stream");
	(void)close(pv[0]);
	(void)close(pv[1]);
}

/*
 * SRC_ADD through the queue, dom0 to the screen: an import's names
 * its source by id and queues with no descriptor, and refuses one; a
 * dma-buf's still needs its own.
 */
static void
test_src_add_queue(void)
{
	struct bus_conn	c;
	struct bus_msg	m;
	int		sv[2], pv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    pipe(pv) != 0) {
		tally_check(0, "src_add queue: setup");
		return;
	}
	bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
	if (bus_conn_set_nonblock(&c) != 0) {
		tally_check(0, "src_add queue: nonblock");
		return;
	}
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SRC_ADD;
	m.hdr.len = sizeof(m.u.src_add);
	m.u.src_add.id = 1;
	m.u.src_add.kind = BUS_SRC_IMPORT;
	m.u.src_add.width = 64;
	m.u.src_add.height = 64;
	m.u.src_add.format = BUS_BUF_XRGB8888;
	m.u.src_add.planes = 1;
	m.u.src_add.stride[0] = 256;
	m.u.src_add.size = 16384;
	tally_check(bus_conn_queue(&c, &m, -1) == 0,
	    "src_add queue: an import's queues with no descriptor");
	tally_check(bus_conn_queue(&c, &m, pv[0]) == -1,
	    "src_add queue: an import's with a descriptor refused");
	m.u.src_add.kind = BUS_SRC_DMABUF;
	m.u.src_add.size = 0;
	tally_check(bus_conn_queue(&c, &m, -1) == -1,
	    "src_add queue: a dma-buf's without its descriptor refused");
	bus_conn_close(&c);
	(void)close(sv[1]);
	(void)close(pv[0]);
	(void)close(pv[1]);
}

/* The pipe an fd is an end of, by its inode; 0 if none. */
static ino_t
pipe_ino(int fd)
{
	struct stat	st;

	return (fstat(fd, &st) == 0 ? st.st_ino : 0);
}

/* Queue n releases, serials 1 to n: the count queued. */
static int
queue_releases(struct bus_conn *c, int n)
{
	struct bus_msg	m;
	int		i, q = 0;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_RELEASE;
	m.hdr.len = sizeof(m.u.buf_release);
	m.u.buf_release.n = 1;
	for (i = 0; i < n; i++) {
		m.u.buf_release.serial[0] = (uint64_t)i + 1;
		if (bus_conn_queue(c, &m, -1) == 0)
			q++;
	}
	return (q);
}

/*
 * BUF_GIVE through the queue (dom0 to a session, never waiting): each
 * fd goes with its own message, in order, behind a peer that does not
 * read; past BUS_OUT_FDS waiting, one is dropped whole; the queue's
 * dups outlive the caller's fds and go at bus_conn_close; an fd where
 * none goes, none where one does, and an fd on a byte stream refused.
 */
static void
test_buf_give_queue(void)
{
	struct bus_conn	c, s;
	struct bus_msg	m, out;
	ino_t		ino[BUS_OUT_FDS];
	int		sv[2], pv[BUS_OUT_FDS][2], xv[2], small = 4096;
	int		i, k, rc, fd, queued, got, gives, inorder, strays;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small,
	    sizeof(small)) != 0 || setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF,
	    &small, sizeof(small)) != 0 || nb_pipe(xv) != 0) {
		tally_check(0, "give queue: setup");
		return;
	}
	bus_conn_init(&c, sv[0], BUS_ROLE_COMPOSITOR);
	bus_conn_init(&s, sv[1], BUS_ROLE_SESSION);
	c.handshake_done = s.handshake_done = 1;
	(void)bus_conn_set_nonblock(&c);
	(void)bus_conn_set_nonblock(&s);

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_GIVE;
	m.hdr.len = sizeof(m.u.buf_give);
	tally_check(bus_conn_queue(&c, &m, -1) == -1, "give queue: BUF_GIVE "
	    "without its fd refused");
	m.hdr.type = BUS_MSG_PING;
	m.hdr.len = 0;
	tally_check(bus_conn_queue(&c, &m, xv[1]) == -1, "give queue: an fd "
	    "beside PING refused");

	/* The socket full, then eight gives, releases between them. */
	queued = queue_releases(&c, 400);
	tally_check(bus_conn_queued(&c) > 0,
	    "give queue: the peer's socket full");
	m.hdr.type = BUS_MSG_BUF_GIVE;
	m.hdr.len = sizeof(m.u.buf_give);
	for (k = 0; k < BUS_OUT_FDS; k++) {
		if (nb_pipe(pv[k]) != 0) {
			tally_check(0, "give queue: pipes");
			return;
		}
		ino[k] = pipe_ino(pv[k][0]);
		m.u.buf_give.serial = (uint64_t)k + 1;
		if (bus_conn_queue(&c, &m, pv[k][1]) == 0)
			queued++;
		(void)close(pv[k][1]);
		queued += queue_releases(&c, 50);
	}
	tally_check(queued == 400 + BUS_OUT_FDS * 51 &&
	    c.out_nfd == BUS_OUT_FDS,
	    "give queue: eight gives wait, each fd the queue's own");
	tally_check(bus_conn_queue(&c, &m, xv[1]) == 1 && c.out_dropped == 1 &&
	    c.out_nfd == BUS_OUT_FDS, "give queue: a ninth dropped whole");

	/* The peer drains: each give with its own fd, nothing else one. */
	got = gives = strays = 0;
	inorder = 1;
	for (i = 0; i < 100000 && got < queued; i++) {
		(void)bus_conn_flush(&c);
		while ((rc = bus_conn_recv_nb(&s, &out)) == 0) {
			got++;
			fd = bus_conn_take_fd(&s);
			if (out.hdr.type != BUS_MSG_BUF_GIVE) {
				strays += fd >= 0;
			} else if (fd < 0 || gives >= BUS_OUT_FDS ||
			    out.u.buf_give.serial != (uint64_t)gives + 1 ||
			    pipe_ino(fd) != ino[gives])
				inorder = 0;
			else
				gives++;
			if (fd >= 0)
				(void)close(fd);
		}
		if (rc == -1)
			break;
	}
	tally_check(got == queued && gives == BUS_OUT_FDS && inorder &&
	    strays == 0 && c.out_nfd == 0 && bus_conn_queued(&c) == 0,
	    "give queue: drained, each give with its fd, in order");
	for (k = 0; k < BUS_OUT_FDS; k++) {
		tally_check(pipe_eof(pv[k][0]),
		    "give queue: no copy of a given "
		    "fd left");
		(void)close(pv[k][0]);
	}

	/* A give still queued at close: its dup goes with the queue. */
	(void)queue_releases(&c, 400);
	tally_check(bus_conn_queue(&c, &m, xv[1]) == 0 && c.out_nfd == 1,
	    "give queue: one waits at close");
	(void)close(xv[1]);
	bus_conn_close(&c);
	tally_check(c.out_nfd == 0 && pipe_eof(xv[0]), "give queue: its dup "
	    "closed at bus_conn_close");
	(void)close(xv[0]);
	bus_conn_close(&s);
	(void)close(sv[0]);
	(void)close(sv[1]);

	/* A byte stream carries no fd. */
	if (pipe(sv) != 0 || nb_pipe(xv) != 0) {
		tally_check(0, "give queue: stream setup");
		return;
	}
	bus_conn_init(&c, sv[1], BUS_ROLE_COMPOSITOR);
	c.handshake_done = 1;
	(void)bus_conn_set_nonblock(&c);
	tally_check(c.stream && bus_conn_queue(&c, &m, xv[1]) == -1 &&
	    c.out_nfd == 0, "give queue: no fd on a byte stream");
	bus_conn_close(&c);
	(void)close(xv[0]);
	(void)close(xv[1]);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * The control socket's roles: each end takes what goes its way and the
 * handshake, no bus message; and the bus's roles take no control message.
 */
static void
test_ctl_roles(void)
{
	check_direction(BUS_ROLE_CTL_SERVER, BUS_MSG_CTL_SPAWN, 0,
	    "ctl roles: the compositor's end takes CTL_SPAWN");
	check_direction(BUS_ROLE_CTL_CLIENT, BUS_MSG_CTL_SPAWN, -1,
	    "ctl roles: the client's end refuses CTL_SPAWN");
	check_direction(BUS_ROLE_CTL_CLIENT, BUS_MSG_CTL_EXIT, 0,
	    "ctl roles: the client's end takes CTL_EXIT");
	check_direction(BUS_ROLE_CTL_SERVER, BUS_MSG_CTL_EXIT, -1,
	    "ctl roles: the compositor's end refuses CTL_EXIT");
	check_direction(BUS_ROLE_CTL_SERVER, BUS_MSG_SPAWN, -1,
	    "ctl roles: the compositor's end refuses a bus SPAWN");
	check_direction(BUS_ROLE_CTL_SERVER, BUS_MSG_SURFACE_CREATE, -1,
	    "ctl roles: the compositor's end refuses SURFACE_CREATE");
	check_direction(BUS_ROLE_CTL_CLIENT, BUS_MSG_SPAWN_OUT, -1,
	    "ctl roles: the client's end refuses a bus SPAWN_OUT");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_CTL_SPAWN, -1,
	    "ctl roles: a session refuses CTL_SPAWN");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_CTL_SESSIONS, -1,
	    "ctl roles: the compositor's bus refuses CTL_SESSIONS");
	check_direction(BUS_ROLE_CTL_SERVER, BUS_MSG_PING, 0,
	    "ctl roles: PING on the control socket");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SPAWN_STOP, 0,
	    "ctl roles: a session takes SPAWN_STOP");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SPAWN_STOP, -1,
	    "ctl roles: the compositor refuses SPAWN_STOP");
	check_direction(BUS_ROLE_COMPOSITOR, BUS_MSG_SPAWN_EXIT, 0,
	    "ctl roles: the compositor takes SPAWN_EXIT");
	check_direction(BUS_ROLE_SESSION, BUS_MSG_SPAWN_EXIT, -1,
	    "ctl roles: a session refuses SPAWN_EXIT");
}

/*
 * The keyboard's SPAWN reaches a session at its one length; a job's
 * SPAWN_JOB carries its id; and a SPAWN_OUT cut short ends the receive,
 * as any short message.
 */
static void
test_spawn_lengths(void)
{
	struct bus_conn	a, b;
	struct bus_msg	msg, out;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&a, sv[0], BUS_ROLE_COMPOSITOR);
	bus_conn_init(&b, sv[1], BUS_ROLE_SESSION);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, "foot", BUS_SPAWN_CMD_MAX);
	tally_check(bus_conn_send(&a, &msg) == 0 &&
	    bus_conn_recv(&b, &out) == 0 &&
	    out.hdr.len == sizeof(out.u.spawn) &&
	    strcmp((char *)out.u.spawn.cmd, "foot") == 0,
	    "spawn lengths: the keyboard's SPAWN arrives");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_JOB;
	msg.hdr.len = sizeof(msg.u.spawn_job);
	msg.u.spawn_job.id = 77;
	msg.u.spawn_job.argc = 1;
	msg.u.spawn_job.len = 5;
	tally_check(bus_conn_send(&a, &msg) == 0 &&
	    bus_conn_recv(&b, &out) == 0 && out.u.spawn_job.id == 77 &&
	    out.u.spawn_job.len == 5,
	    "spawn lengths: a SPAWN_JOB carries its id");

	/* A session's SPAWN_OUT whose header says less than it is. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_OUT;
	msg.hdr.len = sizeof(msg.u.spawn_out) - 8;
	msg.hdr.seq = 2;
	tally_check(write(sv[1], &msg, sizeof(msg.hdr) + msg.hdr.len) ==
	    (ssize_t)(sizeof(msg.hdr) + msg.hdr.len) &&
	    bus_conn_recv(&a, &out) == -1,
	    "spawn lengths: a SPAWN_OUT of a bad length ends the receive");
	close(sv[0]);
	close(sv[1]);
}

/*
 * The nonblocking server's handshake (bus_conn_hello_answer), as the
 * compositor's control socket does it: the HELLO through recv_nb, the
 * ACK queued; the client's blocking handshake takes it.  A HELLO of
 * another major is refused.
 */
static void
test_hello_answer(void)
{
	struct bus_conn	srv, cli;
	struct bus_msg	msg, ack;
	int		sv[2], rv;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return;
	bus_conn_init(&srv, sv[0], BUS_ROLE_CTL_SERVER);
	bus_conn_init(&cli, sv[1], BUS_ROLE_CTL_CLIENT);
	bus_conn_set_nonblock(&srv);
	tally_check(bus_conn_hello_send(&cli) == 0, "hello answer: sent");
	while ((rv = bus_conn_recv_nb(&srv, &msg)) == 1)
		;
	tally_check(rv == 0 && bus_conn_hello_answer(&srv, &msg, &ack) == 0 &&
	    srv.handshake_done && srv.peer_minor == BUS_VERSION_MINOR &&
	    bus_conn_queue(&srv, &ack, -1) == 0,
	    "hello answer: the HELLO taken, the ACK queued");
	tally_check(bus_conn_recv(&cli, &msg) == 0 &&
	    bus_conn_hello_take(&cli, &msg) == 0,
	    "hello answer: the client takes the ACK");
	msg.hdr.type = BUS_MSG_HELLO;
	msg.u.hello.endian = BUS_ENDIAN_MAGIC;
	msg.u.hello.version_major = BUS_VERSION_MAJOR + 1;
	tally_check(bus_conn_hello_answer(&srv, &msg, &ack) == -1,
	    "hello answer: another major refused");
	msg.hdr.type = BUS_MSG_PING;
	tally_check(bus_conn_hello_answer(&srv, &msg, &ack) == -1,
	    "hello answer: a PING is no HELLO");
	bus_conn_close(&srv);
	close(sv[0]);
	close(sv[1]);
}

/*
 * The control socket's door: a path made absolute only, mode 0600, one
 * left by a compositor gone taken over, one that answers not; and each
 * peer by its uid (SO_PEERCRED).  A peer of another uid takes root to
 * make, so the check is fed a uid that is not ours instead.
 */
static void
test_ctl_socket(void)
{
	struct stat	 st;
	const char	*tmp = getenv("TMPDIR");
	char		 dir[128], path[160], got[160];
	int		 l, c, a, l2, sv[2];
	pid_t		 pid = 0;

	(void)snprintf(dir, sizeof(dir), "%s/ctl-XXXXXX",
	    tmp != NULL && tmp[0] == '/' ? tmp : "/var/tmp");
	if (mkdtemp(dir) == NULL) {
		tally_fail("ctl socket: mkdtemp %s: %s", dir,
		    strerror(errno));
		return;
	}
	(void)snprintf(path, sizeof(path), "%s/ctl", dir);

	tally_check(bus_ctl_listen("ctl") == -1 && errno == EINVAL,
	    "ctl socket: a relative path refused");
	tally_check(bus_ctl_listen("") == -1 && errno == EINVAL,
	    "ctl socket: an abstract name refused");
	(void)setenv("XDG_RUNTIME_DIR", dir, 1);
	tally_check(bus_ctl_path(got, sizeof(got)) == 0 &&
	    strcmp(got, path) == 0, "ctl socket: $XDG_RUNTIME_DIR/ctl");
	(void)setenv("XDG_RUNTIME_DIR", "run", 1);
	tally_check(bus_ctl_path(got, sizeof(got)) == -1,
	    "ctl socket: a relative XDG_RUNTIME_DIR refused");
	(void)unsetenv("XDG_RUNTIME_DIR");
	tally_check(bus_ctl_path(got, sizeof(got)) == -1,
	    "ctl socket: no XDG_RUNTIME_DIR, no path");

	l = bus_ctl_listen(path);
	tally_check(l >= 0 && stat(path, &st) == 0 && S_ISSOCK(st.st_mode) &&
	    (st.st_mode & 07777) == 0600, "ctl socket: listening, mode 0600");
	tally_check(l >= 0 && (fcntl(l, F_GETFL) & O_NONBLOCK),
	    "ctl socket: nonblocking");
	l2 = bus_ctl_listen(path);
	tally_check(l2 == -1 && errno == EADDRINUSE,
	    "ctl socket: one that answers is not taken over");
	c = bus_ctl_connect(path);
	a = l >= 0 ? accept4(l, NULL, NULL, SOCK_CLOEXEC) : -1;
	tally_check(c >= 0 && a >= 0 && bus_ctl_peer(a, getuid(), &pid) == 0 &&
	    pid == getpid(), "ctl socket: a peer of our uid let in, its pid "
	    "said");
	tally_check(a >= 0 && bus_ctl_peer(a, getuid() + 1, NULL) == -1,
	    "ctl socket: a peer of another uid refused");
	if (c >= 0)
		close(c);
	if (a >= 0)
		close(a);
	if (l >= 0)
		close(l);
	/* Closed, its path stays: a compositor gone. */
	l = bus_ctl_listen(path);
	tally_check(l >= 0, "ctl socket: one left by a compositor gone "
	    "taken over");
	if (l >= 0)
		close(l);
	tally_check(bus_ctl_peer(-1, getuid(), NULL) == -1,
	    "ctl socket: no fd, no peer");
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
		tally_check(bus_ctl_peer(sv[0], getuid(), NULL) == 0,
		    "ctl socket: a socketpair's peer is ours");
		close(sv[0]);
		close(sv[1]);
	} else
		tally_fail("ctl socket: socketpair");
	(void)unlink(path);
	(void)rmdir(dir);
}

int
main(void)
{
	struct bus_conn	conn;
	pid_t		pid;
	int		sv[2];
	int		status;

	tally_plan(245);
	fprintf(stderr, "--- test_bus_conn ---\n");
	/*
	 * A peer that answers nothing must fail the run, not hang it —
	 * and must say which case it hung in, or the failure is a bare
	 * signal death that names nothing.
	 */
	if (signal(SIGALRM, on_alarm) == SIG_ERR) {
		perror("signal");
		return (1);
	}
	/*
	 * Per case, not one budget for the binary.  A single alarm has
	 * to be sized for the whole run on the slowest box it will
	 * ever meet, and anything less means the cases at the end are
	 * charged for the time the ones before them took: under load
	 * the last case reports a hang it did not have.  Each case
	 * re-arms and names itself.
	 */
	begin_case("the socketpair cases");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		perror("socketpair");
		return (1);
	}

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return (1);
	}

	if (pid == 0) {
		/* Child: server. */
		close(sv[0]);
		server_loop(sv[1]);
		/* NOTREACHED */
	}

	/* Parent: client. */
	close(sv[1]);

	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	if (bus_conn_handshake_client(&conn) != 0) {
		fprintf(stderr, "FAIL: handshake\n");
		kill(pid, SIGTERM);
		return (1);
	}
	tally_check(1, "handshake succeeds");

	test_handshake(&conn);
	test_surface_lifecycle(&conn);
	test_ping(&conn);
	test_sequence_numbers(&conn);
	test_clipboard(&conn);
	test_e2e_close_lifecycle(&conn);
	test_e2e_spawn(&conn);
	test_e2e_configure(&conn);
	test_shutdown(&conn);

	close(sv[0]);
	waitpid(pid, &status, 0);

	tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "server exited cleanly");

	/*
	 * Direction violation tests.  Use fresh socketpairs so
	 * sequence numbers and state don't interfere.
	 */
	test_direction_violations();
	test_direction_recovery();
	test_hello_replay();
	test_ctl_roles();
	test_spawn_lengths();
	test_hello_answer();
	test_ctl_socket();

	/*
	 * Nonblocking recv tests.  Fresh socketpairs, no fork needed.
	 */
	test_nb_set_nonblock();
	test_nb_eagain_on_empty();
	test_nb_complete_message();
	test_nb_partial_header();
	test_nb_partial_payload();
	test_nb_keymap_inband();
	test_nb_keymap_partial();
	test_nb_keymap_rejected_at_compositor();
	test_nb_keymap_limits();
	test_nb_eof();
	test_nb_multiple_messages();
	test_nb_direction_enforcement();
	test_nb_recovery_after_error();
	test_nb_hello_replay();
	test_nb_sequence_violation();
	test_nb_set_nonblock_bad_fd();
	test_send_dead_peer();
	test_send_fd_dead_peer();

	/*
	 * SCM_RIGHTS fd passing and SHM message tests.
	 */
	test_send_recv_fd();
	test_recv_fd_no_fd();
	test_recv_fd_direction_closes_fd();
	test_shm_direction();
	test_ping_after_unasked();
	test_fd_extra();
	test_buf_fds();
	test_buf_queue();
	test_src_add_queue();
	test_buf_give_queue();
	test_fd_pending_on_error();
	test_conn_close();
	test_recv_fd_fail_closes();
	test_hello_split();

	/*
	 * The bus over a byte stream: a pty, the host's nearest thing
	 * to a guest's virtio-console port.
	 */
	test_stream_pty();
	test_stream_nb();

	return (tally_done());
}
