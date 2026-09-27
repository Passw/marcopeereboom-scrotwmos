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
 * bulk_serve -- a host past the net VM's uplink for test_vm_switch.sh
 * on ADDR:PORT, each connection is sent BYTES bytes of 'z' and
 * closed, until SECONDS have passed.  Full-size frames, through the NAT,
 * that a client counts.  Prints one line a connection: its peer and the
 * bytes sent.
 *
 * usage: bulk_serve ADDR PORT BYTES SECONDS
 */

#include <sys/socket.h>
#include <sys/time.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <err.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int
main(int argc, char *argv[])
{
	struct sockaddr_in	sin, peer;
	socklen_t		len;
	static char		buf[65536];
	struct pollfd		pfd;
	struct timeval		to = { 10, 0 };
	long			total, sent;
	time_t			end;
	ssize_t			n;
	int			s, c, one = 1;

	if (argc != 5)
		errx(2, "usage: bulk_serve ADDR PORT BYTES SECONDS");
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)atoi(argv[2]));
	if (inet_pton(AF_INET, argv[1], &sin.sin_addr) != 1)
		errx(2, "%s: not an address", argv[1]);
	total = atol(argv[3]);
	end = time(NULL) + atoi(argv[4]);
	memset(buf, 'z', sizeof(buf));
	if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1 ||
	    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(s, 4) != 0)
		err(1, "listen");
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("bulk_serve: up on %s:%s\n", argv[1], argv[2]);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (time(NULL) < end) {
		pfd.revents = 0;
		if (poll(&pfd, 1, 1000) <= 0)
			continue;
		len = sizeof(peer);
		if ((c = accept(s, (struct sockaddr *)&peer, &len)) == -1)
			continue;
		/* A client that stalls or resets is a short count, said. */
		(void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));
		for (sent = 0; sent < total; sent += n) {
			n = total - sent < (long)sizeof(buf) ?
			    total - sent : (long)sizeof(buf);
			if ((n = send(c, buf, (size_t)n, MSG_NOSIGNAL)) <= 0)
				break;
		}
		printf("bulk_serve: %s sent %ld\n", inet_ntoa(peer.sin_addr),
		    sent);
		(void)close(c);
	}
	return (0);
}
