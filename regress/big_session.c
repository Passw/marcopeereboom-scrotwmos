/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
 * big_session -- a session that sends a window's buffer larger than
 * the window dom0 gives it (test_bus_crop.sh): one surface of BIG_W by
 * BIG_H, all magenta, one SURFACE_DAMAGE of all of it.  dom0 must show
 * none of it past the window's box.  It then waits for the bus to end.
 */

#define _GNU_SOURCE	/* memfd_create */

#include "lib/libbus/bus_conn.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define BIG_W		2000
#define BIG_H		1500
#define MAGENTA		0x00ff00ffU	/* XRGB8888 */

/* The handshake's server half. */
static int
hello(struct bus_conn *c)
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
	msg.u.hello_ack.version_minor = BUS_VERSION_MINOR;
	if (bus_conn_send(c, &msg) != 0)
		return (-1);
	c->handshake_done = 1;
	return (0);
}

int
main(int argc, char **argv)
{
	struct bus_conn	 conn;
	struct bus_msg	 msg;
	const size_t	 size = (size_t)BIG_W * BIG_H * 4;
	uint32_t	*px;
	size_t		 i;
	int		 fd = -1, shm, rfd;

	(void)signal(SIGPIPE, SIG_IGN);
	for (i = 1; i + 1 < (size_t)argc; i++)
		if (strcmp(argv[i], "-f") == 0) {
			fd = atoi(argv[i + 1]);
			break;
		}
	if (fd < 0)
		return (1);
	if ((shm = memfd_create("big_session", MFD_CLOEXEC |
	    MFD_ALLOW_SEALING)) < 0 ||
	    ftruncate(shm, (off_t)size) != 0 ||
	    (px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm,
	    0)) == MAP_FAILED)
		return (1);
	for (i = 0; i < size / 4; i++)
		px[i] = MAGENTA;

	bus_conn_init(&conn, fd, BUS_ROLE_SESSION);
	if (hello(&conn) != 0)
		return (1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = size;
	if (bus_conn_send_fd(&conn, &msg, shm) != 0)
		return (1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = 1;
	msg.u.surface_create.width = BIG_W;
	msg.u.surface_create.height = BIG_H;
	msg.u.surface_create.format = BUS_FMT_XRGB8888;
	msg.u.surface_create.flags =
	    BUS_CREATE_KBD_SET(BUS_CREATE_KBD_EXCLUSIVE);
	if (bus_conn_send(&conn, &msg) != 0)
		return (1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DAMAGE;
	msg.hdr.len = sizeof(msg.u.surface_damage);
	msg.u.surface_damage.surface_id = 1;
	msg.u.surface_damage.w = BIG_W;
	msg.u.surface_damage.h = BIG_H;
	msg.u.surface_damage.buf_len = size;
	if (bus_conn_send(&conn, &msg) != 0)
		return (1);
	fprintf(stderr, "big_session: %dx%d sent\n", BIG_W, BIG_H);
	/* The window's configures and the rest, read till the bus ends. */
	for (;;) {
		if (bus_conn_recv_fd(&conn, &msg, &rfd) != 0)
			return (0);
		if (rfd >= 0)
			close(rfd);
	}
}
