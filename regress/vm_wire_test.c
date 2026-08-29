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
 * vm_wire_test — the host end of the wire echo.
 *
 * Connects to a qemu virtconsole chardev socket and speaks the bus
 * through libbus verbatim: handshake, PING, expect PONG.  Exit 0 is
 * the verdict.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/socket.h>
#include <sys/un.h>

#include <err.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	struct sockaddr_un	 sun;
	struct bus_conn		 conn;
	int			 fd;

	if (argc != 2)
		errx(1, "usage: vm_wire_test <socket>");

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd == -1)
		err(1, "socket");

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlen(argv[1]) >= sizeof(sun.sun_path))
		errx(1, "socket path too long");
	strcpy(sun.sun_path, argv[1]);

	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "connect %s", argv[1]);

	bus_conn_init(&conn, fd, BUS_ROLE_COMPOSITOR);

	if (bus_conn_handshake_client(&conn) != 0)
		errx(1, "handshake failed");
	printf("WIRE HANDSHAKE-OK (peer v%u.%u)\n",
	    (unsigned)conn.peer_major, (unsigned)conn.peer_minor);

	if (bus_conn_ping(&conn) != 0)
		errx(1, "ping failed");
	printf("WIRE PONG-OK\n");

	(void)close(fd);
	return (0);
}
