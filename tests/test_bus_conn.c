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

#include "bus/bus_conn.h"
#include "bus/bus_msg.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

/*
 * Server side: handshake, then loop responding to messages.
 * Runs in the child process.
 */
static void
server_loop(int fd)
{
	struct bus_conn	conn;
	struct bus_msg	msg, reply;

	bus_conn_init(&conn, fd);

	if (bus_conn_handshake_server(&conn) != 0)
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
		case BUS_MSG_SHUTDOWN:
			close(fd);
			_exit(0);
			break;
		default:
			/* Echo type name back by doing nothing — just ack. */
			break;
		}
	}

	close(fd);
	_exit(0);
}

static void
test_handshake(struct bus_conn *conn)
{
	CHECK(conn->handshake_done == 1, "handshake_done flag set");
	CHECK(conn->peer_major == BUS_VERSION_MAJOR, "peer major version");
	CHECK(conn->peer_minor == BUS_VERSION_MINOR, "peer minor version");
}

static void
test_ping(struct bus_conn *conn)
{
	CHECK(bus_conn_ping(conn) == 0, "ping/pong round-trip");
}

static void
test_surface_lifecycle(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* CREATE */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = 42;
	msg.u.surface_create.width = 1920;
	msg.u.surface_create.height = 1080;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;
	CHECK(bus_conn_send(conn, &msg) == 0, "send SURFACE_CREATE");

	/* DAMAGE */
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
	CHECK(bus_conn_send(conn, &msg) == 0, "send SURFACE_DAMAGE");

	/* RESIZE */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_RESIZE;
	msg.hdr.len = sizeof(msg.u.surface_resize);
	msg.u.surface_resize.surface_id = 42;
	msg.u.surface_resize.width = 2560;
	msg.u.surface_resize.height = 1440;
	CHECK(bus_conn_send(conn, &msg) == 0, "send SURFACE_RESIZE");

	/* DESTROY */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DESTROY;
	msg.hdr.len = sizeof(msg.u.surface_destroy);
	msg.u.surface_destroy.surface_id = 42;
	CHECK(bus_conn_send(conn, &msg) == 0, "send SURFACE_DESTROY");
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
	CHECK(bus_conn_send(conn, &msg) == 0, "send PING for seq test");

	CHECK(conn->send_seq == before + 1, "send_seq increments");
	/* send no longer mutates caller's msg — seq is stamped on copy. */
	CHECK(msg.hdr.seq == 0, "msg.hdr.seq unchanged by send");

	/* Recv the PONG to keep the protocol in sync. */
	CHECK(bus_conn_recv(conn, &msg) == 0, "recv PONG for seq test");
}

static void
test_clipboard(struct bus_conn *conn)
{
	struct bus_msg	msg;

	/* OFFER */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CLIP_OFFER;
	msg.hdr.len = sizeof(msg.u.clip_offer);
	msg.u.clip_offer.mime_type = BUS_MIME_TEXT_UTF8;
	CHECK(bus_conn_send(conn, &msg) == 0, "send CLIP_OFFER");

	/* REQUEST */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CLIP_REQUEST;
	msg.hdr.len = sizeof(msg.u.clip_request);
	msg.u.clip_request.mime_type = BUS_MIME_TEXT_UTF8;
	CHECK(bus_conn_send(conn, &msg) == 0, "send CLIP_REQUEST");

	/* DATA */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CLIP_DATA;
	msg.hdr.len = sizeof(msg.u.clip_data);
	msg.u.clip_data.mime_type = BUS_MIME_TEXT_UTF8;
	msg.u.clip_data.buf_offset = 0x1000;
	msg.u.clip_data.buf_len = 512;
	CHECK(bus_conn_send(conn, &msg) == 0, "send CLIP_DATA");

	/* DENY */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CLIP_DENY;
	msg.hdr.len = sizeof(msg.u.clip_deny);
	msg.u.clip_deny.mime_type = BUS_MIME_IMAGE_PNG;
	CHECK(bus_conn_send(conn, &msg) == 0, "send CLIP_DENY");
}

static void
test_shutdown(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	CHECK(bus_conn_send(conn, &msg) == 0, "send SHUTDOWN");
}

int
main(void)
{
	struct bus_conn	conn;
	pid_t		pid;
	int		sv[2];
	int		status;

	fprintf(stderr, "--- test_bus_conn ---\n");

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

	bus_conn_init(&conn, sv[0]);
	if (bus_conn_handshake_client(&conn) != 0) {
		fprintf(stderr, "FAIL: handshake\n");
		kill(pid, SIGTERM);
		return (1);
	}
	CHECK(1, "handshake succeeds");

	test_handshake(&conn);
	test_ping(&conn);
	test_surface_lifecycle(&conn);
	test_sequence_numbers(&conn);
	test_clipboard(&conn);
	test_shutdown(&conn);

	close(sv[0]);
	waitpid(pid, &status, 0);

	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "server exited cleanly");

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
