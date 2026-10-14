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
 * buf_session -- a session that says a bus minor of its own and sends
 * frame buffers dom0 must refuse (doc/design-containers-gpu.md, dom0's
 * checks).  Its minor is the last character of its name: run as buf5 it
 * is minor 5, as buf6 minor 6 (BUS_MINOR_GPU_FRAME).  It says each
 * BUF_FORMATS on stderr, which is dom0's log, as
 * "buf_session: minor M: BUF_FORMATS epoch E n N WxH".  At minor 6,
 * after the first, it sends BUF_ADD with a memfd, which is no dma-buf,
 * four times: dom0 refuses three and stops counting.
 */

#define _GNU_SOURCE	/* memfd_create */

#include "lib/libbus/bus_conn.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

static void
add_memfd(struct bus_conn *c, const struct bus_buf_formats *bf,
    uint64_t serial)
{
	struct bus_msg	msg;
	int		fd;

	if ((fd = memfd_create("buf_session", MFD_CLOEXEC)) < 0 ||
	    ftruncate(fd, (off_t)(bf->width * bf->height * 4)) != 0)
		return;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_ADD;
	msg.hdr.len = sizeof(msg.u.buf_add);
	msg.u.buf_add.epoch = bf->epoch;
	msg.u.buf_add.serial = serial;
	msg.u.buf_add.width = bf->width;
	msg.u.buf_add.height = bf->height;
	msg.u.buf_add.format = BUS_BUF_XRGB8888;
	msg.u.buf_add.modifier = 0;
	msg.u.buf_add.planes = 1;
	msg.u.buf_add.stride[0] = bf->width * 4;
	(void)bus_conn_send_fd(c, &msg, fd);
	close(fd);
}

int
main(int argc, char **argv)
{
	struct bus_conn		 conn;
	struct bus_msg		 msg;
	const char		*name = argv[0];
	uint64_t		 minor, i;
	int			 fd = -1, rfd, sent = 0;

	(void)signal(SIGPIPE, SIG_IGN);
	for (i = 1; i + 1 < (uint64_t)argc; i++)
		if (strcmp(argv[i], "-f") == 0) {
			fd = atoi(argv[i + 1]);
			break;
		}
	if (fd < 0 || name == NULL || *name == '\0')
		return (1);
	minor = name[strlen(name) - 1] == '6' ? BUS_MINOR_GPU_FRAME :
	    BUS_MINOR_GPU_BUF;

	bus_conn_init(&conn, fd, BUS_ROLE_SESSION);
	if (hello(&conn, minor) != 0)
		return (1);
	for (;;) {
		if (bus_conn_recv_fd(&conn, &msg, &rfd) != 0)
			return (0);
		if (rfd >= 0)
			close(rfd);
		if (msg.hdr.type != BUS_MSG_BUF_FORMATS)
			continue;
		fprintf(stderr, "buf_session: minor %llu: BUF_FORMATS epoch "
		    "%llu n %llu %llux%llu\n", (unsigned long long)minor,
		    (unsigned long long)msg.u.buf_formats.epoch,
		    (unsigned long long)msg.u.buf_formats.n,
		    (unsigned long long)msg.u.buf_formats.width,
		    (unsigned long long)msg.u.buf_formats.height);
		if (minor < BUS_MINOR_GPU_FRAME || sent)
			continue;
		sent = 1;
		for (i = 1; i <= 4; i++)
			add_memfd(&conn, &msg.u.buf_formats, i);
	}
}
