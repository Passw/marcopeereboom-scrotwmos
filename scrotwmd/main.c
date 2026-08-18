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
 * scrotwmd — session daemon.
 *
 * Listens on a unix socket, accepts one connection, performs the
 * bus handshake, and enters a message loop.  Responds to PING
 * with PONG.  Logs all received messages to stderr.
 *
 * Usage: scrotwmd [-f fd] [-s socket_path]
 */

#define _GNU_SOURCE	/* accept4(2) */

#include "bus/bus_conn.h"
#include "bus/bus_msg.h"

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define DEFAULT_SOCK_PATH	"/tmp/scrotwmd.sock"

static volatile sig_atomic_t	quit;

static void
sighandler(int sig)
{
	(void)sig;
	quit = 1;
}

/*
 * Bind a unix listen socket.  If bind fails because the path exists,
 * probe with connect: if someone answers, they own it — die.  If
 * nobody answers (ECONNREFUSED), the socket is stale — reap and retry.
 */
static int
listen_unix(const char *path)
{
	struct sockaddr_un	sun;
	mode_t			old_umask;
	int			fd, probe;

	if (strlen(path) >= sizeof(sun.sun_path))
		errx(1, "socket path too long: %s", path);

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		err(1, "socket");

	/* Restrict socket permissions to owner only. */
	old_umask = umask(0077);
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		if (errno != EADDRINUSE)
			err(1, "bind: %s", path);

		/* something is there — probe it */
		probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (probe < 0)
			err(1, "socket");
		if (connect(probe, (struct sockaddr *)&sun,
		    sizeof(sun)) == 0) {
			close(probe);
			errx(1, "already running on %s", path);
		}
		close(probe);

		/* nobody home — reap stale socket */
		warnx("reaping stale socket %s", path);
		(void)unlink(path);

		if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
			err(1, "bind: %s", path);
	}

	(void)umask(old_umask);

	if (listen(fd, 1) != 0)
		err(1, "listen");

	return (fd);
}

static void
handle_msg(struct bus_conn *conn, struct bus_msg *msg)
{
	struct bus_msg	reply;

	fprintf(stderr, "scrotwmd: recv seq=%llu type=%s",
	    (unsigned long long)msg->hdr.seq,
	    bus_msg_type_name(msg->hdr.type));

	switch (msg->hdr.type) {
	case BUS_MSG_PING:
		fprintf(stderr, " -> PONG\n");
		memset(&reply, 0, sizeof(reply));
		reply.hdr.type = BUS_MSG_PONG;
		reply.hdr.len = 0;
		if (bus_conn_send(conn, &reply) != 0)
			err(1, "send PONG");
		break;
	case BUS_MSG_SURFACE_CREATE:
		fprintf(stderr, " surface=%llu %llux%llu fmt=%llu\n",
		    (unsigned long long)msg->u.surface_create.surface_id,
		    (unsigned long long)msg->u.surface_create.width,
		    (unsigned long long)msg->u.surface_create.height,
		    (unsigned long long)msg->u.surface_create.format);
		break;
	case BUS_MSG_SURFACE_DAMAGE:
		fprintf(stderr, " surface=%llu %llu,%llu %llux%llu"
		    " off=%llu len=%llu\n",
		    (unsigned long long)msg->u.surface_damage.surface_id,
		    (unsigned long long)msg->u.surface_damage.x,
		    (unsigned long long)msg->u.surface_damage.y,
		    (unsigned long long)msg->u.surface_damage.w,
		    (unsigned long long)msg->u.surface_damage.h,
		    (unsigned long long)msg->u.surface_damage.buf_offset,
		    (unsigned long long)msg->u.surface_damage.buf_len);
		break;
	case BUS_MSG_SURFACE_RESIZE:
		fprintf(stderr, " surface=%llu %llux%llu\n",
		    (unsigned long long)msg->u.surface_resize.surface_id,
		    (unsigned long long)msg->u.surface_resize.width,
		    (unsigned long long)msg->u.surface_resize.height);
		break;
	case BUS_MSG_SURFACE_DESTROY:
		fprintf(stderr, " surface=%llu\n",
		    (unsigned long long)msg->u.surface_destroy.surface_id);
		break;
	case BUS_MSG_SHUTDOWN:
		fprintf(stderr, " -> shutting down\n");
		quit = 1;
		break;
	default:
		fprintf(stderr, "\n");
		break;
	}
}

/*
 * Message loop on a connected fd.  Handles handshake, recv, dispatch.
 * Returns when the client disconnects or quit is signaled.
 */
static void
message_loop(int client_fd)
{
	struct bus_conn	conn;
	struct bus_msg	msg;

	bus_conn_init(&conn, client_fd, BUS_ROLE_SESSION);

	if (bus_conn_handshake_server(&conn) != 0) {
		warnx("handshake failed");
		return;
	}
	fprintf(stderr, "scrotwmd: handshake ok (peer v%llu.%llu)\n",
	    (unsigned long long)conn.peer_major,
	    (unsigned long long)conn.peer_minor);

	while (!quit) {
		if (bus_conn_recv(&conn, &msg) != 0) {
			if (quit)
				break;
			fprintf(stderr, "scrotwmd: client disconnected\n");
			break;
		}
		handle_msg(&conn, &msg);
	}
}

static void __attribute__((__noreturn__))
usage(void)
{
	fprintf(stderr, "usage: scrotwmd [-f fd | -s socket_path]\n");
	exit(1);
}

static void
setup_signals(void)
{
	struct sigaction	sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sighandler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;	/* no SA_RESTART — let accept() EINTR */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	sa.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa, NULL);
}

int
main(int argc, char *argv[])
{
	const char		*sock_path = DEFAULT_SOCK_PATH;
	char			*endptr;
	long			 lval;
	int			listen_fd, client_fd, ch;
	int			preconn_fd = -1;

	while ((ch = getopt(argc, argv, "f:s:")) != -1) {
		switch (ch) {
		case 'f':
			errno = 0;
			lval = strtol(optarg, &endptr, 10);
			if (*optarg == '\0' || *endptr != '\0')
				errx(1, "invalid fd: %s", optarg);
			if (errno == ERANGE || lval < 0 || lval > INT_MAX)
				errx(1, "fd out of range: %s", optarg);
			preconn_fd = (int)lval;
			break;
		case 's':
			sock_path = optarg;
			break;
		default:
			usage();
		}
	}

	setup_signals();

	/*
	 * Pre-connected fd mode (-f): compositor already set up
	 * a socketpair and passed one end to us.  No listen/accept.
	 */
	if (preconn_fd >= 0) {
		fprintf(stderr, "scrotwmd: using pre-connected fd %d\n",
		    preconn_fd);
		message_loop(preconn_fd);
		close(preconn_fd);
		fprintf(stderr, "scrotwmd: exiting\n");
		return (0);
	}

	/* Listen mode (-s): bind a unix socket, accept clients. */
	listen_fd = listen_unix(sock_path);
	fprintf(stderr, "scrotwmd: listening on %s\n", sock_path);

	while (!quit) {
		client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (client_fd < 0) {
			if (quit || errno == EINTR)
				continue;
			err(1, "accept");
		}
		fprintf(stderr, "scrotwmd: client connected\n");
		message_loop(client_fd);
		close(client_fd);
	}

	fprintf(stderr, "scrotwmd: exiting\n");
	close(listen_fd);
	(void)unlink(sock_path);

	return (0);
}
