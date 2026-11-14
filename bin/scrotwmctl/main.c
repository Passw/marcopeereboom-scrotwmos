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
 * scrotwmctl — test client for the bus protocol.
 *
 * Connects to scrotwmd, performs the handshake, and sends commands.
 *
 * Usage:
 *   scrotwmctl [-s socket_path] <command>
 *
 * Commands:
 *   ping                          send PING, wait for PONG
 *   shutdown                      tell daemon to exit
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>


static int
connect_unix(const char *path)
{
	struct sockaddr_un	sun;
	int			fd;

	if (strlen(path) >= sizeof(sun.sun_path))
		errx(1, "socket path too long: %s", path);

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		err(1, "socket");

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "connect: %s", path);

	return (fd);
}

static int
cmd_ping(struct bus_conn *conn)
{
	if (bus_conn_ping(conn) != 0)
		errx(1, "ping failed");
	printf("PONG\n");
	return (0);
}

static int
cmd_shutdown(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;

	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SHUTDOWN failed");
	printf("SHUTDOWN sent\n");
	return (0);
}

static void __attribute__((__noreturn__))
usage(void)
{
	fprintf(stderr,
	    "usage: scrotwmctl [-s socket] command\n"
	    "\n"
	    "commands:\n"
	    "  ping\n"
	    "  shutdown\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct bus_conn		conn;
	const char		*sock_path = BUS_SOCK_PATH;
	const char		*cmd;
	int			fd, ch, rv;

	while ((ch = getopt(argc, argv, "s:")) != -1) {
		switch (ch) {
		case 's':
			sock_path = optarg;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (argc != 1)
		usage();
	cmd = argv[0];

	fd = connect_unix(sock_path);
	bus_conn_init(&conn, fd, BUS_ROLE_COMPOSITOR);

	if (bus_conn_handshake_client(&conn) != 0)
		errx(1, "handshake failed");

	rv = 1;
	if (strcmp(cmd, "ping") == 0)
		rv = cmd_ping(&conn);
	else if (strcmp(cmd, "shutdown") == 0)
		rv = cmd_shutdown(&conn);
	else
		errx(1, "unknown command: %s", cmd);

	close(fd);
	return (rv);
}
