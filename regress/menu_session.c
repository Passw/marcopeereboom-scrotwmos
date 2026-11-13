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
 * menu_session -- a session that says a bus minor of its own and a menu
 * open (BUS_MSG_MENU), and says on stderr, dom0's log, each POINTER it
 * gets: "menu_session: minor M: POINTER surface S button B press".  Run
 * as a name ending in 13 it is minor 13, below BUS_MINOR_MENU, which
 * dom0 must tell no press outside; as any other, BUS_MINOR_MENU.
 */

#include "lib/libbus/bus_conn.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The handshake's server half, with this session's own minor. */
static int
hello(struct bus_conn *c, uint64_t minor)
{
	struct bus_msg	msg;

	if (bus_conn_recv(c, &msg) != 0 || msg.hdr.type != BUS_MSG_HELLO)
		return (-1);
	c->peer_major = msg.u.hello.version_major;
	c->peer_minor = msg.u.hello.version_minor;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_HELLO_ACK;
	msg.hdr.len = sizeof(msg.u.hello_ack);
	msg.u.hello_ack.endian = BUS_ENDIAN_MAGIC;
	msg.u.hello_ack.version_major = BUS_VERSION_MAJOR;
	msg.u.hello_ack.version_minor = minor;
	if (bus_conn_send(c, &msg) != 0)
		return (-1);
	c->handshake_done = 1;
	return (0);
}

int
main(int argc, char **argv)
{
	struct bus_conn		 conn;
	struct bus_msg		 msg;
	const char		*name = argv[0];
	size_t			 len;
	uint64_t		 minor;
	int			 i, fd = -1, rfd;

	(void)signal(SIGPIPE, SIG_IGN);
	for (i = 1; i + 1 < argc; i++)
		if (strcmp(argv[i], "-f") == 0) {
			fd = atoi(argv[i + 1]);
			break;
		}
	if (fd < 0 || name == NULL || (len = strlen(name)) < 2)
		return (1);
	minor = strcmp(name + len - 2, "13") == 0 ? 13 : BUS_MINOR_MENU;

	bus_conn_init(&conn, fd, BUS_ROLE_SESSION);
	if (hello(&conn, minor) != 0)
		return (1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_MENU;
	msg.hdr.len = sizeof(msg.u.menu);
	msg.u.menu.open = 1;
	if (bus_conn_send(&conn, &msg) != 0)
		return (1);
	fprintf(stderr, "menu_session: minor %llu: MENU open\n",
	    (unsigned long long)minor);
	for (;;) {
		if (bus_conn_recv_fd(&conn, &msg, &rfd) != 0)
			return (0);
		if (rfd >= 0)
			close(rfd);
		if (msg.hdr.type != BUS_MSG_POINTER)
			continue;
		fprintf(stderr, "menu_session: minor %llu: POINTER surface "
		    "%llu button %llu %s\n", (unsigned long long)minor,
		    (unsigned long long)msg.u.pointer.surface_id,
		    (unsigned long long)msg.u.pointer.button,
		    msg.u.pointer.state == BUS_BTN_PRESSED ? "press" :
		    "release");
	}
}
