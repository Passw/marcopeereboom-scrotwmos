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
 * dhcp_serve -- a scripted DHCP server for test_net_dhcp.sh.  It answers
 * on one interface, from 10.9.0.1, with 10.9.0.50/24, router 10.9.0.1,
 * name servers 10.9.0.53 and 9.9.9.9, time server 10.9.0.123 (option 42,
 * 3d), and a lease of LEASE seconds.  The mode bends it:
 *
 *	ok		every DISCOVER an OFFER, every REQUEST an ACK
 *	nak		a REQUEST gets a NAK
 *	badrouter	the ACK names a router off the subnet
 *	change		the second ACK and on hand out 10.9.0.60
 *	silent2		two ACKs, then no answer at all
 *	baddns		the name servers are 127.0.0.53 and 9.9.9.9
 *	refdns		the name servers are 169.254.1.1 and 10.9.0.53
 *	ownaddr		the name servers are the lease's own address and
 *			169.254.1.1, both refused as a resolver
 *	nodns		no name servers at all
 *	badntp		the time server is 127.0.0.123, refused as a
 *			resolver is
 *
 * It prints one line per message it answers, and exits after SECONDS.
 *
 * usage: dhcp_serve IFNAME MODE LEASE SECONDS
 */

#include <sys/socket.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>

#include <err.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void
opt4(uint8_t **o, int code, const char *a)
{
	struct in_addr	in;

	if (inet_pton(AF_INET, a, &in) != 1)
		errx(2, "bad address %s", a);
	*(*o)++ = (uint8_t)code;
	*(*o)++ = 4;
	memcpy(*o, &in, 4);
	*o += 4;
}

/* The first name server of mode, the offered address yi at hand. */
static const char *
dns_first(const char *mode, const char *yi)
{
	if (strcmp(mode, "baddns") == 0)
		return ("127.0.0.53");
	if (strcmp(mode, "refdns") == 0)
		return ("169.254.1.1");
	if (strcmp(mode, "ownaddr") == 0)
		return (yi);
	return ("10.9.0.53");
}

/* The second. */
static const char *
dns_second(const char *mode)
{
	if (strcmp(mode, "refdns") == 0)
		return ("10.9.0.53");
	if (strcmp(mode, "ownaddr") == 0)
		return ("169.254.1.1");
	return ("9.9.9.9");
}

int
main(int argc, char *argv[])
{
	struct sockaddr_in	sa, to;
	struct pollfd		pfd;
	uint8_t			in[1500], out[548], *o;
	const char		*mode, *yi;
	time_t			end;
	ssize_t			n;
	uint32_t		lease;
	int			s, one = 1, type, acks = 0;

	if (argc != 5)
		errx(2, "usage: dhcp_serve IFNAME MODE LEASE SECONDS");
	mode = argv[2];
	lease = (uint32_t)strtoul(argv[3], NULL, 10);
	end = time(NULL) + atoi(argv[4]);

	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		err(1, "socket");
	if (setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) != 0 ||
	    setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, argv[1],
	    strlen(argv[1])) != 0)
		err(1, "setsockopt");
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(67);
	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0)
		err(1, "bind");
	printf("dhcp_serve: up on %s, mode %s\n", argv[1], mode);
	fflush(stdout);

	while (time(NULL) < end) {
		pfd.fd = s;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		if ((n = recv(s, in, sizeof(in), 0)) < 240 + 3 || in[0] != 1)
			continue;
		/* The message type: the engine sends option 53 first. */
		type = in[240] == 53 && in[241] == 1 ? in[242] : 0;
		if (type != 1 && type != 3)
			continue;
		if (type == 3 && strcmp(mode, "silent2") == 0 && acks >= 2) {
			printf("dhcp_serve: REQUEST, silent\n");
			fflush(stdout);
			continue;
		}

		yi = strcmp(mode, "change") == 0 && acks >= 1 ?
		    "10.9.0.60" : "10.9.0.50";
		memset(out, 0, sizeof(out));
		out[0] = 2;
		out[1] = 1;
		out[2] = 6;
		memcpy(out + 4, in + 4, 4);		/* xid */
		memcpy(out + 28, in + 28, 16);		/* chaddr */
		inet_pton(AF_INET, yi, out + 16);
		out[236] = 99; out[237] = 130; out[238] = 83; out[239] = 99;
		o = out + 240;
		*o++ = 53;
		*o++ = 1;
		if (type == 1)
			*o++ = 2;			/* OFFER */
		else if (strcmp(mode, "nak") == 0)
			*o++ = 6;			/* NAK */
		else
			*o++ = 5;			/* ACK */
		opt4(&o, 54, "10.9.0.1");
		if (out[242] != 6) {
			*o++ = 51;
			*o++ = 4;
			*o++ = lease >> 24;
			*o++ = (lease >> 16) & 0xff;
			*o++ = (lease >> 8) & 0xff;
			*o++ = lease & 0xff;
			opt4(&o, 1, "255.255.255.0");
			opt4(&o, 3, strcmp(mode, "badrouter") == 0 &&
			    type == 3 ? "10.8.0.1" : "10.9.0.1");
			if (strcmp(mode, "nodns") != 0) {
				*o++ = 6;
				*o++ = 8;
				inet_pton(AF_INET, dns_first(mode, yi), o);
				inet_pton(AF_INET, dns_second(mode), o + 4);
				o += 8;
			}
			opt4(&o, 42, strcmp(mode, "badntp") == 0 ?
			    "127.0.0.123" : "10.9.0.123");
		}
		*o++ = 255;

		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = htons(68);
		to.sin_addr.s_addr = INADDR_BROADCAST;
		if (sendto(s, out, 300, 0, (struct sockaddr *)&to,
		    sizeof(to)) < 0)
			warn("sendto");
		if (type == 3 && out[242] == 5)
			acks++;
		printf("dhcp_serve: %s -> %s %s\n", type == 1 ? "DISCOVER" :
		    "REQUEST", out[242] == 2 ? "OFFER" : out[242] == 5 ?
		    "ACK" : "NAK", yi);
		fflush(stdout);
	}
	return (0);
}
