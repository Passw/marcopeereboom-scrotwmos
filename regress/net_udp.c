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
 * A tiny UDP tool for the dataplane test (test_net_isolation.sh), so the
 * test needs no nc/tcpdump.  Two modes:
 *
 *   net_udp recv <port>            bind and wait up to 2s for a datagram;
 *                                  exit 0 if one arrives, 1 on timeout.
 *   net_udp spoof <src> <dst> <port>  send one datagram with a forged
 *                                  IPv4 source (needs CAP_NET_RAW).
 *
 * The forged source lets the test prove the anti-spoof rule drops a
 * guest packet whose source is not its own block.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>

#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
do_recv(const char *port)
{
	struct sockaddr_in	sin;
	struct pollfd		pfd;
	char			buf[64];
	int			s;

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1)
		return (2);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = htons((uint16_t)atoi(port));
	if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0)
		return (2);
	pfd.fd = s;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 2000) <= 0)
		return (1);			/* timeout: nothing arrived */
	if (recv(s, buf, sizeof(buf), 0) < 0)
		return (1);
	return (0);				/* a datagram arrived */
}

static int
do_spoof(const char *src, const char *dst, const char *port)
{
	uint8_t			pkt[sizeof(struct iphdr) +
				    sizeof(struct udphdr)];
	struct iphdr		*ip = (struct iphdr *)pkt;
	struct udphdr		*u = (struct udphdr *)(pkt + sizeof(*ip));
	struct sockaddr_in	 d;
	int			 s, one = 1;

	s = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
	if (s == -1)
		return (2);
	if (setsockopt(s, IPPROTO_IP, IP_HDRINCL, &one, sizeof(one)) != 0)
		return (2);
	memset(pkt, 0, sizeof(pkt));
	ip->version = 4;
	ip->ihl = 5;
	ip->tot_len = htons(sizeof(pkt));
	ip->ttl = 64;
	ip->protocol = IPPROTO_UDP;
	ip->saddr = inet_addr(src);
	ip->daddr = inet_addr(dst);
	u->source = htons(4444);
	u->dest = htons((uint16_t)atoi(port));
	u->len = htons(sizeof(*u));
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = ip->daddr;
	if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&d,
	    sizeof(d)) < 0)
		return (2);
	return (0);
}

int
main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "recv") == 0)
		return (do_recv(argv[2]));
	if (argc == 5 && strcmp(argv[1], "spoof") == 0)
		return (do_spoof(argv[2], argv[3], argv[4]));
	return (2);
}
