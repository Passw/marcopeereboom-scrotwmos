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
 * guest-std init: the smoke userland.
 *
 * Says hello on the serial console, then serves the bus wire on
 * /dev/hvc0 when a virtio console port exists — HELLO/HELLO_ACK and
 * PING/PONG, the same bus_msg wire the compositor speaks, framed by
 * hand because hvc0 is a tty and bus_conn's receive path wants a
 * socket.  No port: power off after hello.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define HVC_PATH	"/dev/hvc0"
#define HVC_TRIES	20	/* x 100ms */

static void
say(const char *s)
{
	(void)write(STDOUT_FILENO, s, strlen(s));
}

static int
readn(int fd, void *buf, size_t n)
{
	uint8_t		*p = buf;
	ssize_t		 nr;

	while (n > 0) {
		nr = read(fd, p, n);
		if (nr < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (nr == 0)
			return (-1);
		p += nr;
		n -= (size_t)nr;
	}
	return (0);
}

static int
writen(int fd, const void *buf, size_t n)
{
	const uint8_t	*p = buf;
	ssize_t		 nw;

	while (n > 0) {
		nw = write(fd, p, n);
		if (nw < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		p += nw;
		n -= (size_t)nw;
	}
	return (0);
}

static int
send_msg(int fd, struct bus_msg *msg, uint64_t *seq)
{
	msg->hdr.seq = (*seq)++;
	if (writen(fd, &msg->hdr, sizeof(msg->hdr)) != 0)
		return (-1);
	if (msg->hdr.len > 0 &&
	    writen(fd, &msg->u, (size_t)msg->hdr.len) != 0)
		return (-1);
	return (0);
}

/*
 * Serve the wire until the host hangs up.  Framing only; message
 * structs and validation come from libbus so the protocol cannot
 * fork between host and guest.
 */
static void
serve(int fd)
{
	struct bus_msg	msg;
	uint64_t	seq = 0;
	int		hs = 0;

	for (;;) {
		memset(&msg, 0, sizeof(msg));
		if (readn(fd, &msg.hdr, sizeof(msg.hdr)) != 0)
			return;
		if (bus_msg_validate(&msg.hdr, BUS_MAX_PAYLOAD) != 0)
			return;
		if (msg.hdr.len > 0 &&
		    readn(fd, &msg.u, (size_t)msg.hdr.len) != 0)
			return;

		switch (msg.hdr.type) {
		case BUS_MSG_HELLO:
			if (msg.u.hello.endian != BUS_ENDIAN_MAGIC ||
			    msg.u.hello.version_major != BUS_VERSION_MAJOR)
				return;
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_HELLO_ACK;
			msg.hdr.len = sizeof(msg.u.hello_ack);
			msg.u.hello_ack.endian = BUS_ENDIAN_MAGIC;
			msg.u.hello_ack.version_major = BUS_VERSION_MAJOR;
			msg.u.hello_ack.version_minor = BUS_VERSION_MINOR;
			msg.u.hello_ack.status = 0;
			if (send_msg(fd, &msg, &seq) != 0)
				return;
			if (!hs) {
				hs = 1;
				say("guest-std wire ok\n");
			}
			break;
		case BUS_MSG_PING:
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_PONG;
			msg.hdr.len = 0;
			if (send_msg(fd, &msg, &seq) != 0)
				return;
			break;
		default:
			break;
		}
	}
}

int
main(void)
{
	int	fd, i;

	say("guest-std hello\n");

	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	fd = -1;
	for (i = 0; i < HVC_TRIES; i++) {
		fd = open(HVC_PATH, O_RDWR);
		if (fd >= 0)
			break;
		(void)poll(NULL, 0, 100);
	}
	if (fd >= 0) {
		struct termios	tio;

		/*
		 * hvc0 comes up as a cooked tty: the line discipline
		 * echoes the peer's bytes back and translates CR/LF —
		 * fatal for a binary wire.  Raw, no echo.
		 */
		if (tcgetattr(fd, &tio) == 0) {
			cfmakeraw(&tio);
			(void)tcsetattr(fd, TCSANOW, &tio);
		}
		say("guest-std wire ready\n");
		serve(fd);
	}

	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}
