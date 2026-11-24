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
 * dhcp_serve -- a scripted DHCP server for test_net_dhcp_wire.c.  It answers
 * on one interface, from 10.9.0.1, with 10.9.0.50/24, router 10.9.0.1,
 * name servers 10.9.0.53 and 9.9.9.9, time server 10.9.0.123 (option 42,
 * 3d), and a lease of LEASE seconds.  The mode bends it:
 *
 *	ok		every DISCOVER an OFFER, every REQUEST an ACK
 *	nak		a REQUEST gets a NAK
 *	badrouter	the ACK names a router off the subnet
 *	natnet		the address 10.83.87.50/24, router 10.83.87.1:
 *			byol's vmfull0 subnet, refused by a container's
 *			keeper (test_ct_boot)
 *	change		the second ACK and on hand out 10.9.0.60
 *	silent2		two ACKs, then no answer at all
 *	baddns		the name servers are 127.0.0.53 and 9.9.9.9
 *	refdns		the name servers are 169.254.1.1 and 10.9.0.53
 *	ownaddr		the name servers are the lease's own address and
 *			169.254.1.1, both refused as a resolver
 *	nodns		no name servers at all
 *	badntp		the time server is 127.0.0.123, refused as a
 *			resolver is
 *	nontp		no time server: a test whose clock is its own
 *			(test_travel's nfs leg) has no NTP step it
 *
 * Each "seen" line ends with " trace t AT PLAN LINK RX" when the request
 * carries one in its sname: a test build's engine says there what it
 * decided the send on (net_dhcp.c engine_send; test_dhcp_link.c).
 *
 * The INIT-REBOOT modes (4c-2, test_dhcp_link.c) tell a reboot REQUEST
 * -- ciaddr 0, option 50, no option 54 -- from a select one (option 54)
 * and a renewal (ciaddr set), and answer the reboot one from 10.9.0.2:
 *
 *	reboot		ACK it, the first name server 10.9.0.54 (the lease
 *			changes, so the client's bind is seen)
 *	rebootnak	NAK it; after that the address is 10.9.0.60
 *	rebootsilent	no answer to it; the ACK after one names 10.9.0.54
 *	rebootforeign	ACK it with 10.9.0.70, not the address asked for
 *	expiry		after the first ACK, no answer to anything
 *	renew		T1 1 s, T2 30 s; no answer to a renewal
 *	rebind		T1 1 s, T2 2 s; no answer to a renewal
 *	silentdisc	no answer to a DISCOVER
 *	silentreq	no answer to a select REQUEST
 *
 * It prints one line per message it answers; and before it, one per
 * DISCOVER or REQUEST it reads: "seen MS DISCOVER xid X", or "seen MS
 * REQUEST CLASS xid X ciaddr A req A sid A" (none for an absent option),
 * MS its CLOCK_MONOTONIC in ms.  It exits after SECONDS.  QUIET, when
 * given, is the seconds from its start that it answers nothing, as a
 * switch port that forwards nothing until spanning tree lets it
 * (test_dhcp_link.c): "quiet until MS" first; "seen" is said, then
 * "quiet".
 *
 * usage: dhcp_serve IFNAME MODE LEASE SECONDS [QUIET]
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

/*
 * The options of a request at o, len bytes: the type (53), the address
 * asked for (50) and the server named (54); 0 for one absent.
 */
static void
opts(const uint8_t *o, size_t len, int *type, uint32_t *req, uint32_t *sid)
{
	size_t	i = 0;

	*type = 0;
	*req = *sid = 0;
	while (i < len && o[i] != 255) {
		if (o[i] == 0) {
			i++;
			continue;
		}
		if (i + 2 > len || i + 2 + o[i + 1] > len)
			break;
		if (o[i] == 53 && o[i + 1] == 1)
			*type = o[i + 2];
		else if (o[i] == 50 && o[i + 1] == 4)
			memcpy(req, o + i + 2, 4);
		else if (o[i] == 54 && o[i + 1] == 4)
			memcpy(sid, o + i + 2, 4);
		i += 2 + (size_t)o[i + 1];
	}
}

/* An address as text, "none" for 0. */
static const char *
a4(uint32_t a, char *buf)
{
	if (a == 0)
		return ("none");
	return (inet_ntop(AF_INET, &a, buf, INET_ADDRSTRLEN));
}

static long long
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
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
	const char		*mode, *yi, *cls;
	char			b1[INET_ADDRSTRLEN], b2[INET_ADDRSTRLEN];
	char			b3[INET_ADDRSTRLEN];
	char			sname[64];
	time_t			end;
	long long		quiet = 0;
	ssize_t			n;
	uint32_t		lease, ciaddr, req, sid, xid;
	int			s, one = 1, type, acks = 0, naks = 0, reboot;
	int			reboots = 0;

	if (argc != 5 && argc != 6)
		errx(2, "usage: dhcp_serve IFNAME MODE LEASE SECONDS [QUIET]");
	mode = argv[2];
	lease = (uint32_t)strtoul(argv[3], NULL, 10);
	end = time(NULL) + atoi(argv[4]);
	if (argc == 6)
		quiet = mono_ms() + atoi(argv[5]) * 1000LL;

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
	if (quiet != 0)
		printf("dhcp_serve: quiet until %lld\n", quiet);
	printf("dhcp_serve: up on %s, mode %s\n", argv[1], mode);
	fflush(stdout);

	while (time(NULL) < end) {
		pfd.fd = s;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		if ((n = recv(s, in, sizeof(in), 0)) < 240 + 3 || in[0] != 1)
			continue;
		opts(in + 240, (size_t)n - 240, &type, &req, &sid);
		if (type != 1 && type != 3)
			continue;
		memcpy(&ciaddr, in + 12, 4);
		memcpy(&xid, in + 4, 4);
		cls = sid != 0 ? "select" : ciaddr != 0 ? "renew" : "reboot";
		reboot = type == 3 && sid == 0 && ciaddr == 0 && req != 0;
		reboots += reboot;
		/*
		 * A test build's engine says, in sname, what it decided the
		 * send on (net_dhcp.c engine_send): "t AT PLAN LINK RX".
		 */
		memcpy(sname, in + 44, 63);
		sname[63] = '\0';
		if (strncmp(sname, "t ", 2) != 0 ||
		    strspn(sname, "t -0123456789") != strlen(sname))
			sname[0] = '\0';
		if (type == 1)
			printf("dhcp_serve: seen %lld DISCOVER xid %08x%s%s\n",
			    mono_ms(), ntohl(xid), sname[0] ? " trace " : "",
			    sname);
		else
			printf("dhcp_serve: seen %lld REQUEST %s xid %08x "
			    "ciaddr %s req %s sid %s%s%s\n", mono_ms(), cls,
			    ntohl(xid), a4(ciaddr, b1), a4(req, b2),
			    a4(sid, b3), sname[0] ? " trace " : "", sname);
		fflush(stdout);
		if (mono_ms() < quiet) {
			printf("dhcp_serve: quiet\n");
			fflush(stdout);
			continue;
		}
		if (type == 3 && strcmp(mode, "silent2") == 0 && acks >= 2) {
			printf("dhcp_serve: REQUEST, silent\n");
			fflush(stdout);
			continue;
		}
		if ((reboot && strcmp(mode, "rebootsilent") == 0) ||
		    (strcmp(mode, "expiry") == 0 && acks >= 1) ||
		    (type == 3 && !reboot && ciaddr != 0 &&
		    (strcmp(mode, "renew") == 0 ||
		    strcmp(mode, "rebind") == 0)) ||
		    (type == 1 && strcmp(mode, "silentdisc") == 0) ||
		    (type == 3 && sid != 0 && strcmp(mode, "silentreq") == 0)) {
			printf("dhcp_serve: %s, silent\n", type == 1 ?
			    "DISCOVER" : "REQUEST");
			fflush(stdout);
			continue;
		}

		yi = (strcmp(mode, "change") == 0 && acks >= 1) ||
		    (strcmp(mode, "rebootnak") == 0 && naks >= 1) ?
		    "10.9.0.60" : "10.9.0.50";
		if (reboot && strcmp(mode, "rebootforeign") == 0)
			yi = "10.9.0.70";
		if (strcmp(mode, "natnet") == 0)
			yi = "10.83.87.50";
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
		else if (strcmp(mode, "nak") == 0 ||
		    (reboot && strcmp(mode, "rebootnak") == 0))
			*o++ = 6;			/* NAK */
		else
			*o++ = 5;			/* ACK */
		opt4(&o, 54, reboot ? "10.9.0.2" : "10.9.0.1");
		if (out[242] == 6)
			naks++;
		if (out[242] != 6 && (strcmp(mode, "renew") == 0 ||
		    strcmp(mode, "rebind") == 0)) {
			*o++ = 58;
			*o++ = 4;
			*o++ = 0; *o++ = 0; *o++ = 0; *o++ = 1;
			*o++ = 59;
			*o++ = 4;
			*o++ = 0; *o++ = 0; *o++ = 0;
			*o++ = strcmp(mode, "renew") == 0 ? 30 : 2;
		}
		if (out[242] != 6) {
			*o++ = 51;
			*o++ = 4;
			*o++ = lease >> 24;
			*o++ = (lease >> 16) & 0xff;
			*o++ = (lease >> 8) & 0xff;
			*o++ = lease & 0xff;
			opt4(&o, 1, "255.255.255.0");
			opt4(&o, 3, strcmp(mode, "natnet") == 0 ?
			    "10.83.87.1" : strcmp(mode, "badrouter") == 0 &&
			    type == 3 ? "10.8.0.1" : "10.9.0.1");
			if (strcmp(mode, "nodns") != 0) {
				*o++ = 6;
				*o++ = 8;
				inet_pton(AF_INET, (reboot &&
				    strcmp(mode, "reboot") == 0) ||
				    (!reboot && reboots > 0 &&
				    strcmp(mode, "rebootsilent") == 0) ?
				    "10.9.0.54" : dns_first(mode, yi), o);
				inet_pton(AF_INET, dns_second(mode), o + 4);
				o += 8;
			}
			if (strcmp(mode, "nontp") != 0)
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
