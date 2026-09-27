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
 * dns_serve -- the LAN's resolver for test_vm_switch.sh: on ADDR:53
 * (UDP), every A query is answered with ANSWER, any other type with no
 * record, until SECONDS have passed.  A test fixture, not a resolver: it
 * reads the question's name only to find where it ends.  Prints one line
 * a query: its peer and its type.
 *
 * usage: dns_serve ADDR ANSWER SECONDS
 */

#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <err.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int
main(int argc, char *argv[])
{
	struct sockaddr_in	sin, peer;
	struct in_addr		ans;
	struct pollfd		pfd;
	socklen_t		len;
	uint8_t			buf[512];
	size_t			q;
	ssize_t			n;
	time_t			end;
	int			s, qtype;

	if (argc != 4)
		errx(2, "usage: dns_serve ADDR ANSWER SECONDS");
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(53);
	if (inet_pton(AF_INET, argv[1], &sin.sin_addr) != 1 ||
	    inet_pton(AF_INET, argv[2], &ans) != 1)
		errx(2, "not an address");
	end = time(NULL) + atoi(argv[3]);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0)
		err(1, "bind");
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("dns_serve: up on %s\n", argv[1]);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (time(NULL) < end) {
		pfd.revents = 0;
		if (poll(&pfd, 1, 1000) <= 0)
			continue;
		len = sizeof(peer);
		if ((n = recvfrom(s, buf, sizeof(buf), 0,
		    (struct sockaddr *)&peer, &len)) < 12)
			continue;
		/* The question's name: labels to a zero byte, then type, class. */
		for (q = 12; q < (size_t)n && buf[q] != 0; q += buf[q] + 1)
			if (buf[q] & 0xC0)
				break;
		if (q >= (size_t)n || buf[q] != 0 || q + 5 > (size_t)n)
			continue;
		q++;
		qtype = buf[q] << 8 | buf[q + 1];
		q += 4;				/* type, class */
		buf[2] = 0x81;			/* QR, RD */
		buf[3] = 0x80;			/* RA, no error */
		buf[6] = 0;
		buf[7] = qtype == 1 ? 1 : 0;	/* ANCOUNT */
		buf[8] = buf[9] = buf[10] = buf[11] = 0;
		if (qtype == 1 && q + 16 <= sizeof(buf)) {
			static const uint8_t	rr[] = { 0xC0, 0x0C, 0, 1, 0, 1,
			    0, 0, 0, 60, 0, 4 };

			memcpy(buf + q, rr, sizeof(rr));
			memcpy(buf + q + sizeof(rr), &ans, 4);
			q += sizeof(rr) + 4;
		}
		(void)sendto(s, buf, q, 0, (struct sockaddr *)&peer, len);
		printf("dns_serve: %s type %d\n", inet_ntoa(peer.sin_addr),
		    qtype);
	}
	return (0);
}
