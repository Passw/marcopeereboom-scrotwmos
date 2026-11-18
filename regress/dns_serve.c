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
 * dns_serve -- the LAN's resolver for test_vm_switch and
 * test_byol_vmnat: on ADDR:53 (or PORT), UDP and TCP (a 2-byte length before each
 * message, one query a connection), every A query is answered with
 * ANSWER, any other type with no record, until SECONDS have passed.  A
 * test fixture, not a resolver: it reads the question's name only to
 * find where it ends.  Prints one line a query: its peer and its type,
 * and " tcp" for one over TCP.
 *
 * usage: dns_serve ADDR ANSWER SECONDS [PORT]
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
#include <unistd.h>

#define TCP_WAIT_MS	2000	/* a connection's query, this long at most */

/*
 * The answer to the query of n bytes in buf (512 bytes), made in place:
 * its length, its type at *qtype; 0 when it is no query.
 */
static size_t
answer(uint8_t *buf, size_t n, const struct in_addr *ans, int *qtype)
{
	size_t	q;

	if (n < 12)
		return (0);
	/* The question's name: labels to a zero byte, then type, class. */
	for (q = 12; q < n && buf[q] != 0; q += buf[q] + 1)
		if (buf[q] & 0xC0)
			break;
	if (q >= n || buf[q] != 0 || q + 5 > n)
		return (0);
	q++;
	*qtype = buf[q] << 8 | buf[q + 1];
	q += 4;				/* type, class */
	buf[2] = 0x81;			/* QR, RD */
	buf[3] = 0x80;			/* RA, no error */
	buf[6] = 0;
	buf[7] = *qtype == 1 ? 1 : 0;	/* ANCOUNT */
	buf[8] = buf[9] = buf[10] = buf[11] = 0;
	if (*qtype == 1 && q + 16 <= 512) {
		static const uint8_t	rr[] = { 0xC0, 0x0C, 0, 1, 0, 1,
		    0, 0, 0, 60, 0, 4 };

		memcpy(buf + q, rr, sizeof(rr));
		memcpy(buf + q + sizeof(rr), ans, 4);
		q += sizeof(rr) + 4;
	}
	return (q);
}

/* n bytes from fd, TCP_WAIT_MS at most.  0, or -1. */
static int
tcp_read(int fd, uint8_t *b, size_t n)
{
	struct pollfd	pfd = { fd, POLLIN, 0 };
	ssize_t		r;

	while (n > 0) {
		if (poll(&pfd, 1, TCP_WAIT_MS) != 1 ||
		    (r = read(fd, b, n)) <= 0)
			return (-1);
		b += r;
		n -= (size_t)r;
	}
	return (0);
}

/* One connection's query answered; said. */
static void
tcp_one(int s, const struct in_addr *ans)
{
	struct sockaddr_in	peer;
	socklen_t		len = sizeof(peer);
	uint8_t			buf[2 + 512];
	size_t			n, q;
	int			c, qtype;

	if ((c = accept(s, (struct sockaddr *)&peer, &len)) == -1)
		return;
	if (tcp_read(c, buf, 2) == 0 && (n = (size_t)(buf[0] << 8 | buf[1])) <=
	    512 && tcp_read(c, buf + 2, n) == 0 &&
	    (q = answer(buf + 2, n, ans, &qtype)) != 0) {
		buf[0] = q >> 8;
		buf[1] = q & 0xff;
		(void)write(c, buf, q + 2);
		printf("dns_serve: %s type %d tcp\n", inet_ntoa(peer.sin_addr),
		    qtype);
	}
	(void)close(c);
}

int
main(int argc, char *argv[])
{
	struct sockaddr_in	sin, peer;
	struct in_addr		ans;
	struct pollfd		pfd[2];
	socklen_t		len;
	uint8_t			buf[512];
	size_t			q;
	ssize_t			n;
	time_t			end;
	int			s, t, qtype, on = 1;

	if (argc != 4 && argc != 5)
		errx(2, "usage: dns_serve ADDR ANSWER SECONDS [PORT]");
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(argc == 5 ? atoi(argv[4]) : 53);
	if (inet_pton(AF_INET, argv[1], &sin.sin_addr) != 1 ||
	    inet_pton(AF_INET, argv[2], &ans) != 1)
		errx(2, "not an address");
	end = time(NULL) + atoi(argv[3]);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0)
		err(1, "bind");
	if ((t = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1 ||
	    setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0 ||
	    bind(t, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(t, 4) != 0)
		err(1, "bind tcp");
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("dns_serve: up on %s\n", argv[1]);
	pfd[0].fd = s;
	pfd[0].events = POLLIN;
	pfd[1].fd = t;
	pfd[1].events = POLLIN;
	while (time(NULL) < end) {
		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, 2, 1000) <= 0)
			continue;
		if (pfd[1].revents & POLLIN)
			tcp_one(t, &ans);
		if (!(pfd[0].revents & POLLIN))
			continue;
		len = sizeof(peer);
		if ((n = recvfrom(s, buf, sizeof(buf), 0,
		    (struct sockaddr *)&peer, &len)) <= 0 ||
		    (q = answer(buf, (size_t)n, &ans, &qtype)) == 0)
			continue;
		(void)sendto(s, buf, q, 0, (struct sockaddr *)&peer, len);
		printf("dns_serve: %s type %d\n", inet_ntoa(peer.sin_addr),
		    qtype);
	}
	return (0);
}
