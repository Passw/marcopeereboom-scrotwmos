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
 * /dev/vport0p0 when a virtio serial port exists — HELLO/HELLO_ACK,
 * PING/PONG, and SHUTDOWN, the same bus_msg wire the compositor
 * speaks, framed by hand because bus_conn's receive path wants a
 * socket.  The open(2) itself tells the host we are listening; no
 * tty, so no raw-mode dance.  SHUTDOWN, or the host hanging up, ends
 * the wire and the guest powers off.  No port (a boot smoke test):
 * power off after hello.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VPORT_TRIES	50	/* x 100ms */

static void
say(const char *s)
{
	(void)write(STDOUT_FILENO, s, strlen(s));
}

/*
 * The wire port: the first vport the guest has.  Its name encodes the
 * virtio device index and the port number, and both vary by machine —
 * 0p0 under swm-vmm, 1p1 under qemu-aarch64's virt, port 0 being
 * reserved for consoles there — so scan, never guess.
 */
static int
open_wire(void)
{
	char		 path[280];
	DIR		*d;
	struct dirent	*e;
	int		 fd, n;

	fd = -1;
	d = opendir("/dev");
	if (d == NULL)
		return (-1);
	while (fd < 0 && (e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, "vport", 5) != 0)
			continue;
		n = snprintf(path, sizeof(path), "/dev/%s", e->d_name);
		if (n < 0 || n >= (int)sizeof(path))
			continue;
		fd = open(path, O_RDWR);
	}
	(void)closedir(d);
	return (fd);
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
 * Serve the wire until SHUTDOWN or the host hangs up.  Framing only;
 * message structs and validation come from libbus so the protocol
 * cannot fork between host and guest.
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
		case BUS_MSG_SHUTDOWN:
			say("guest-std shutdown\n");
			return;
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
	for (i = 0; i < VPORT_TRIES; i++) {
		fd = open_wire();
		if (fd >= 0)
			break;
		(void)poll(NULL, 0, 100);
	}
	if (fd < 0) {
		/* Say what the guest actually has; grep-able evidence. */
		DIR		*d;
		struct dirent	*e;

		say("guest-std no wire port; /dev has:");
		d = opendir("/dev");
		if (d != NULL) {
			while ((e = readdir(d)) != NULL) {
				if (strncmp(e->d_name, "vport", 5) == 0 ||
				    strncmp(e->d_name, "hvc", 3) == 0 ||
				    strncmp(e->d_name, "virtio", 6) == 0) {
					say(" ");
					say(e->d_name);
				}
			}
			(void)closedir(d);
		}
		say("\n");
	}
	if (fd >= 0) {
		struct pollfd	pfd;

		/*
		 * Our open(2) told the host we are listening; wait for
		 * its side of the handshake — the port reads EOF until
		 * the host says it is connected.  Bounded: serve() then
		 * copes either way.
		 */
		for (i = 0; i < VPORT_TRIES; i++) {
			pfd.fd = fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			if (poll(&pfd, 1, 100) >= 0 &&
			    (pfd.revents & POLLHUP) == 0)
				break;
		}
		say("guest-std wire ready\n");
		serve(fd);
	}

	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}
