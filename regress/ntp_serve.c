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
 * ntp_serve -- a scripted NTP server for the net VM's tests.  On
 * ADDR, port 123, it answers each client query (mode 3) as a stratum 2
 * server whose clock is this host's plus OFFSET seconds (a decimal, any
 * sign): the query's transmit time echoed as the origin, the receive
 * and transmit times its own.  LEAP, when given, is the leap indicator
 * it says (3: its clock is not synchronized).  One line per answer; it
 * exits after SECONDS.
 *
 * usage: ntp_serve ADDR OFFSET SECONDS [LEAP]
 */

#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <err.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NTP_LEN		48
#define NTP_EPOCH	2208988800ULL	/* 1900 to 1970, in seconds */

/* This host's clock plus off seconds, as an NTP timestamp into p. */
static void
stamp(uint8_t *p, double off)
{
	struct timespec	ts;
	double		t;
	uint64_t	sec;
	uint32_t	frac;

	(void)clock_gettime(CLOCK_REALTIME, &ts);
	t = (double)ts.tv_sec + ts.tv_nsec / 1e9 + off;
	sec = (uint64_t)t;
	frac = (uint32_t)((t - (double)sec) * 4294967296.0);
	sec += NTP_EPOCH;
	p[0] = (uint8_t)(sec >> 24);
	p[1] = (uint8_t)(sec >> 16);
	p[2] = (uint8_t)(sec >> 8);
	p[3] = (uint8_t)sec;
	p[4] = (uint8_t)(frac >> 24);
	p[5] = (uint8_t)(frac >> 16);
	p[6] = (uint8_t)(frac >> 8);
	p[7] = (uint8_t)frac;
}

int
main(int argc, char *argv[])
{
	struct sockaddr_in	sin, from;
	struct pollfd		pfd;
	socklen_t		flen;
	uint8_t			in[NTP_LEN * 2], out[NTP_LEN];
	double			off;
	time_t			end;
	ssize_t			n;
	int			s, leap = 0;

	if (argc != 4 && argc != 5)
		errx(2, "usage: ntp_serve ADDR OFFSET SECONDS [LEAP]");
	off = strtod(argv[2], NULL);
	end = time(NULL) + atoi(argv[3]);
	if (argc == 5)
		leap = atoi(argv[4]) & 3;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(123);
	if (inet_pton(AF_INET, argv[1], &sin.sin_addr) != 1)
		errx(2, "bad address %s", argv[1]);
	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) == -1)
		err(1, "socket");
	if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) == -1)
		err(1, "bind %s:123", argv[1]);
	printf("ntp_serve: on %s:123, offset %+.3f s\n", argv[1], off);
	fflush(stdout);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (time(NULL) < end) {
		if (poll(&pfd, 1, 500) <= 0)
			continue;
		flen = sizeof(from);
		n = recvfrom(s, in, sizeof(in), 0, (struct sockaddr *)&from,
		    &flen);
		if (n != NTP_LEN || (in[0] & 7) != 3)
			continue;
		memset(out, 0, sizeof(out));
		stamp(out + 32, off);			/* receive */
		out[0] = (uint8_t)(leap << 6 | 4 << 3 | 4);
		out[1] = 2;				/* stratum */
		out[2] = in[2];				/* poll */
		out[3] = (uint8_t)-20;			/* precision */
		out[11] = 16;				/* dispersion */
		memcpy(out + 12, "SWMT", 4);		/* reference id */
		memcpy(out + 16, out + 32, 8);		/* reference */
		memcpy(out + 24, in + 40, 8);		/* origin */
		stamp(out + 40, off);			/* transmit */
		if (sendto(s, out, sizeof(out), 0, (struct sockaddr *)&from,
		    flen) != (ssize_t)sizeof(out))
			warn("sendto");
		printf("ntp_serve: %s answered\n", inet_ntoa(from.sin_addr));
		fflush(stdout);
	}
	return (0);
}
