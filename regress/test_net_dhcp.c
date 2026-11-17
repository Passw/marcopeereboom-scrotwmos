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
 * test_net_dhcp -- the dom0 DHCP client's pure pieces: the request the
 * engine builds, the parser that reads hostile replies, the lease clocks,
 * the monitor's check of an engine record and its dispatch of one (over a
 * socketpair, the refusals, which touch no NIC), and the resolver file.
 * No root.  The live exchange is test_net_dhcp_wire.c (root, network
 * namespaces); the link's up edge on a wire, test_dhcp_link.c.
 * And the up edge's pieces: the edge, the IFF_UP gate, net_dhcp_link.
 * The dom0's pick again (net_dhcp_moved) with the links, the engine's
 * own link and the monitor's clock wrapped (--wrap=net_if_cands,
 * nl_link_get, clock_gettime): which links it reads, which it brings up.
 * Built with SWM_DOM0_DHCP from net_dhcp.c directly.
 *
 * Every parse reads a copy of the packet that ends flush against a page
 * with no access: a read one byte past the length it was given faults,
 * and the test dies instead of passing.
 */

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libcompat/strl.h"
#include "tally.h"

#include <sys/mman.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <err.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


static const uint8_t	mac[6] = { 0x02, 0x00, 0x5e, 0x10, 0x20, 0x30 };
#define XID		0x1badcafeU

static uint8_t		*guard;		/* a page, then a page with no access */
static size_t		 pagesz;

static void
guard_init(void)
{
	pagesz = (size_t)sysconf(_SC_PAGESIZE);
	guard = mmap(NULL, 2 * pagesz, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (guard == MAP_FAILED || mprotect(guard + pagesz, pagesz,
	    PROT_NONE) != 0)
		err(1, "guard page");
}

/* net_dhcp_parse of a copy of pkt[0..len) that ends at the guard page. */
static int
P(const uint8_t *pkt, size_t len, int ready, uint32_t xid,
    const uint8_t *m, struct net_dhcp_reply *rp)
{
	uint8_t	*p = guard + pagesz - len;

	memcpy(p, pkt, len);
	return (net_dhcp_parse(p, len, ready, xid, m, rp));
}

static uint32_t
ip4(const char *s)
{
	struct in_addr	a;

	if (inet_pton(AF_INET, s, &a) != 1)
		abort();
	return (a.s_addr);
}

static uint16_t
g16(const uint8_t *p)
{
	return ((uint16_t)(p[0] << 8 | p[1]));
}

static void
p16(uint8_t *p, uint16_t v)
{
	p[0] = v >> 8;
	p[1] = v & 0xff;
}

/* The test's own Internet checksum, independent of net_dhcp.c's. */
static uint16_t
sum16(const uint8_t *p, size_t len, uint32_t sum)
{
	size_t	i;

	for (i = 0; i + 1 < len; i += 2)
		sum += (uint32_t)(p[i] << 8 | p[i + 1]);
	if (len & 1)
		sum += (uint32_t)p[len - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ((uint16_t)~sum);
}

static uint16_t
udp_sum(const uint8_t *ip, const uint8_t *udp, size_t ulen)
{
	uint32_t	sum = 0;
	int		i;

	for (i = 12; i < 20; i += 2)
		sum += g16(ip + i);
	sum += 17 + (uint32_t)ulen;
	return (sum16(udp, ulen, sum));
}

/*
 * Fix the IP and UDP checksums of a packet the test built or bent.  A bent
 * header length or UDP length that points past the buffer is left as is.
 */
static void
reseal(uint8_t *pkt)
{
	size_t	ihl = (size_t)(pkt[0] & 0x0f) * 4;
	uint8_t	*udp = pkt + ihl;
	size_t	ulen = g16(udp + 4);
	uint16_t s;

	if (ihl < 20 || ihl + ulen > NET_DHCP_PKT_MAX)
		return;
	p16(pkt + 10, 0);
	p16(pkt + 10, sum16(pkt, ihl, 0));
	p16(udp + 6, 0);
	s = udp_sum(pkt, udp, ulen);
	p16(udp + 6, s == 0 ? 0xffff : s);
}

/* Set the IP and UDP lengths for a BOOTP message of `blen` bytes, reseal. */
static size_t
relen(uint8_t *pkt, size_t blen)
{
	p16(pkt + 2, (uint16_t)(28 + blen));
	p16(pkt + 24, (uint16_t)(8 + blen));
	reseal(pkt);
	return (28 + blen);
}

/*
 * A server reply: IP + UDP + BOOTP, the given option bytes after the
 * cookie (the caller ends them with 255 or not), checksums sealed.
 * Returns the packet length.
 */
static size_t
reply(uint8_t *pkt, uint32_t xid, const char *yiaddr, const uint8_t *opt,
    size_t optlen)
{
	uint8_t		*udp = pkt + 20, *bp = pkt + 28;
	size_t		 blen = 240 + optlen, tot = 28 + blen;
	uint32_t	 src = ip4("10.9.0.1"), dst = 0xffffffffU, y;

	memset(pkt, 0, tot);
	pkt[0] = 0x45;
	p16(pkt + 2, (uint16_t)tot);
	pkt[8] = 64;
	pkt[9] = 17;
	memcpy(pkt + 12, &src, 4);
	memcpy(pkt + 16, &dst, 4);
	p16(udp, 67);
	p16(udp + 2, 68);
	p16(udp + 4, (uint16_t)(8 + blen));
	bp[0] = 2;
	bp[1] = 1;
	bp[2] = 6;
	bp[4] = xid >> 24;
	bp[5] = (xid >> 16) & 0xff;
	bp[6] = (xid >> 8) & 0xff;
	bp[7] = xid & 0xff;
	y = ip4(yiaddr);
	memcpy(bp + 16, &y, 4);
	memcpy(bp + 28, mac, 6);
	bp[236] = 99;
	bp[237] = 130;
	bp[238] = 83;
	bp[239] = 99;
	memcpy(bp + 240, opt, optlen);
	reseal(pkt);
	return (tot);
}

/* A full ACK: mask /24, router .1, two name servers, a lease, server id. */
static const uint8_t	ack_opts[] = {
	53, 1, 5,
	54, 4, 10, 9, 0, 1,
	51, 4, 0, 0, 0x0e, 0x10,		/* 3600 s */
	1, 4, 255, 255, 255, 0,
	3, 4, 10, 9, 0, 1,
	6, 8, 10, 9, 0, 53, 9, 9, 9, 9,
	58, 4, 0, 0, 0x07, 0x08,		/* 1800 s */
	59, 4, 0, 0, 0x0b, 0xb8,		/* 3000 s */
	255,
};

static void
test_build(void)
{
	struct net_dhcp_req	rq;
	uint8_t			buf[NET_DHCP_PKT_MAX], small[100], *bp, *o;
	size_t			n;
	int			has50 = 0, has54 = 0, type = 0, end = 0;

	memset(&rq, 0, sizeof(rq));
	rq.type = NET_DHCP_DISCOVER;
	rq.xid = XID;
	memcpy(rq.mac, mac, 6);
	n = net_dhcp_build(buf, sizeof(buf), &rq);
	tally_check(n == 28 + 300,
	    "build: a DISCOVER is IP + UDP + a 300-byte BOOTP");
	tally_check(sum16(buf, 20, 0) == 0,
	    "build: the IP header checksum holds");
	tally_check(udp_sum(buf, buf + 20, g16(buf + 24)) == 0,
	    "build: the UDP checksum holds");
	tally_check(buf[9] == 17 && g16(buf + 20) == 68 && g16(buf + 22) == 67,
	    "build: UDP from port 68 to port 67");
	tally_check(memcmp(buf + 16, "\xff\xff\xff\xff", 4) == 0 &&
	    memcmp(buf + 12, "\0\0\0\0", 4) == 0,
	    "build: from 0.0.0.0 to the broadcast address");
	bp = buf + 28;
	tally_check(bp[0] == 1 && bp[1] == 1 && bp[2] == 6 &&
	    g16(bp + 4) == (XID >> 16) && g16(bp + 6) == (XID & 0xffff) &&
	    memcmp(bp + 28, mac, 6) == 0 &&
	    memcmp(bp + 236, "\x63\x82\x53\x63", 4) == 0,
	    "build: BOOTREQUEST, the xid, the MAC and the cookie");
	for (o = bp + 240; o < bp + 300 && *o != 255; o += 2 + o[1]) {
		if (*o == 53)
			type = o[2];
		has50 |= *o == 50;
		has54 |= *o == 54;
	}
	end = o < bp + 300 && *o == 255;
	tally_check(type == NET_DHCP_DISCOVER && !has50 && !has54 && end,
	    "build: a DISCOVER names no address and no server, and ends");
	for (o = bp + 240; o < bp + 300 && *o != 255 && *o != 55;
	    o += 2 + o[1])
		;
	tally_check(o < bp + 300 && *o == 55 && memchr(o + 2, 42,
	    o[1]) != NULL &&
	    memchr(o + 2, 6, o[1]) != NULL,
	    "build: the parameters asked name the time servers (42), as the "
	    "name servers");

	rq.type = NET_DHCP_REQUEST;
	rq.reqip = ip4("10.9.0.50");
	rq.server = ip4("10.9.0.1");
	n = net_dhcp_build(buf, sizeof(buf), &rq);
	type = has50 = has54 = 0;
	for (o = bp + 240; o < bp + 300 && *o != 255; o += 2 + o[1]) {
		if (*o == 53)
			type = o[2];
		if (*o == 50)
			has50 = memcmp(o + 2, &rq.reqip, 4) == 0;
		if (*o == 54)
			has54 = memcmp(o + 2, &rq.server, 4) == 0;
	}
	tally_check(n != 0 && type == NET_DHCP_REQUEST && has50 && has54,
	    "build: a REQUEST names the offered address and the server");

	rq.reqip = rq.server = 0;
	rq.ciaddr = ip4("10.9.0.50");
	n = net_dhcp_build(buf, sizeof(buf), &rq);
	tally_check(n != 0 && memcmp(buf + 12, &rq.ciaddr, 4) == 0 &&
	    memcmp(bp + 12, &rq.ciaddr, 4) == 0 &&
	    udp_sum(buf, buf + 20, g16(buf + 24)) == 0,
	    "build: a renewal carries ciaddr, as IP source too");

	tally_check(net_dhcp_build(small, sizeof(small), &rq) == 0,
	    "build: a buffer too small is refused");
	rq.type = NET_DHCP_ACK;
	tally_check(net_dhcp_build(buf, sizeof(buf), &rq) == 0,
	    "build: only DISCOVER and REQUEST are built");
}

static void
test_parse(void)
{
	struct net_dhcp_reply	rp;
	uint8_t			pkt[NET_DHCP_PKT_MAX], opt[64];
	uint8_t			othermac[6] = { 2, 0, 0, 0, 0, 1 };
	size_t			n;

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0 &&
	    rp.type == NET_DHCP_ACK && rp.yiaddr == ip4("10.9.0.50") &&
	    rp.server == ip4("10.9.0.1") && rp.mask == ip4("255.255.255.0") &&
	    rp.router == ip4("10.9.0.1") && rp.ndns == 2 &&
	    rp.dns[0] == ip4("10.9.0.53") && rp.dns[1] == ip4("9.9.9.9") &&
	    rp.lease == 3600 && rp.t1 == 1800 && rp.t2 == 3000,
	    "parse: an ACK yields every field it carries, T1 and T2 too");

	tally_check(P(pkt, n, 1, XID + 1, mac, &rp) != 0,
	    "parse: another transaction's reply is refused");
	tally_check(P(pkt, n, 1, XID, othermac, &rp) != 0,
	    "parse: a reply to another MAC is refused");
	tally_check(P(pkt, n - 1, 1, XID, mac, &rp) != 0,
	    "parse: a datagram shorter than its IP length is refused");

	/* Ethernet may pad past the IP length: that is fine. */
	memset(pkt + n, 0, 20);
	tally_check(P(pkt, n + 20, 1, XID, mac, &rp) == 0,
	    "parse: link padding past the IP length is ignored");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[10] ^= 1;
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a bad IP header checksum is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[26] ^= 1;
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a bad UDP checksum is refused");
	tally_check(P(pkt, n, 0, XID, mac, &rp) == 0,
	    "parse: a UDP checksum the kernel has not filled in goes "
	    "unchecked");
	pkt[10] ^= 1;
	tally_check(P(pkt, n, 0, XID, mac, &rp) != 0,
	    "parse: the IP header checksum is checked all the same");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	p16(pkt + 26, 0);
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0,
	    "parse: a UDP checksum of zero (none) is taken");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[6] |= 0x20;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a first fragment (MF) is refused");
	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[7] = 1;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a later fragment is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[9] = 6;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0, "parse: TCP is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	p16(pkt + 20, 53);
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a reply not from port 67 is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	p16(pkt + 24, (uint16_t)(g16(pkt + 24) + 1));
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a UDP length past the IP datagram is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	p16(pkt + 24, 4);
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a UDP length shorter than its header is refused");

	/*
	 * A 16-byte IP header, its checksum sealed, the UDP right behind it:
	 * only the header-length check stands in the way.
	 */
	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	memmove(pkt + 16, pkt + 20, n - 20);
	n -= 4;
	pkt[0] = 0x44;
	p16(pkt + 2, (uint16_t)n);
	p16(pkt + 10, 0);
	p16(pkt + 10, sum16(pkt, 16, 0));
	tally_check(P(pkt, n, 0, XID, mac, &rp) != 0,
	    "parse: an IP header length of 16 is refused");

	/* A BOOTP message short of its fixed fields, ending at the guard. */
	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	n = relen(pkt, 200);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a BOOTP message short of its 240 fixed bytes is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[28] = 1;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a BOOTREQUEST is not a reply");
	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[29] = 6;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a hardware type other than Ethernet is refused");
	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[30] = 16;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a hardware address length other than 6 is refused");

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	pkt[28 + 236] = 0;
	reseal(pkt);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: no magic cookie is refused");

	/* IP options (IHL 6): a longer header is legal and is skipped. */
	{
		uint8_t	big[NET_DHCP_PKT_MAX];

		n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
		memcpy(big, pkt, 20);
		memset(big + 20, 1, 4);		/* four NOP options */
		memcpy(big + 24, pkt + 20, n - 20);
		big[0] = 0x46;
		p16(big + 2, (uint16_t)(n + 4));
		reseal(big);
		tally_check(P(big, n + 4, 1, XID, mac, &rp) == 0 &&
		    rp.yiaddr == ip4("10.9.0.50"),
		    "parse: an IP header with options is read past");
	}

	/*
	 * The options, one bent at a time.  Each packet ends where its
	 * options end, at the guard page: a length check that is missing
	 * reads the page and kills the test.
	 */
#define OPTS(...) do {							\
	static const uint8_t o_[] = { __VA_ARGS__ };			\
	memcpy(opt, o_, sizeof(o_));					\
	n = reply(pkt, XID, "10.9.0.50", opt, sizeof(o_));		\
} while (0)
#define HEAD	53, 1, 5, 54, 4, 10, 9, 0, 1, 51, 4, 0, 0, 1, 0
	OPTS(HEAD);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: options with no END are refused");
	OPTS(HEAD, 6, 8, 1, 1, 1, 1);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a value longer than the message is refused, not read");
	OPTS(HEAD, 6);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a code with no length byte is refused, not read");
	OPTS(HEAD, 6, 4, 1, 1, 1, 1);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a value to the last byte, then no END, is refused");
	OPTS(HEAD, 6, 4, 1, 1, 1, 1, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0 && rp.ndns == 1,
	    "parse: a value then END as the last byte is taken");
	OPTS(53, 1, 5, 53, 1, 2, 54, 4, 10, 9, 0, 1, 51, 4, 0, 0, 1, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a second message type is refused");
	OPTS(HEAD, 3, 4, 10, 9, 0, 1, 3, 4, 6, 6, 6, 6, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a second router option is refused");
	OPTS(HEAD, 1, 3, 255, 255, 255, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a 3-byte mask is refused");
	OPTS(HEAD, 6, 5, 1, 1, 1, 1, 1, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a name server list not in 4s is refused");
	OPTS(HEAD, 42, 4, 10, 9, 0, 123, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0 && rp.nntp == 1 &&
	    rp.ntp[0] == ip4("10.9.0.123"),
	    "parse: one time server (option 42, 3d) is read");
	OPTS(HEAD, 42, 20, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4,
	    5, 5, 5, 5, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0 &&
	    rp.nntp == NET_DHCP_NTP_MAX && rp.ntp[3] == ip4("4.4.4.4"),
	    "parse: five time servers keep four");
	OPTS(HEAD, 42, 6, 1, 1, 1, 1, 1, 1, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a time server list not in 4s is refused");
	OPTS(HEAD, 42, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: an empty time server option is refused");
	OPTS(HEAD, 42, 4, 1, 1, 1, 1, 42, 4, 2, 2, 2, 2, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a second time server option is refused");
	OPTS(HEAD, 3, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: an empty router option is refused");
	OPTS(53, 2, 5, 5, 54, 4, 10, 9, 0, 1, 51, 4, 0, 0, 1, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a 2-byte message type is refused");
	OPTS(54, 4, 10, 9, 0, 1, 51, 4, 0, 0, 1, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a reply with no message type is refused");
	OPTS(53, 1, 3, 54, 4, 10, 9, 0, 1, 51, 4, 0, 0, 1, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a REQUEST from a server is refused");
	OPTS(53, 1, 2, 51, 4, 0, 0, 1, 0, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: an OFFER with no server id is refused");
	OPTS(53, 1, 5, 54, 4, 10, 9, 0, 1, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: an ACK with no lease time is refused");
	OPTS(53, 1, 6, 54, 4, 10, 9, 0, 1, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0 && rp.type == NET_DHCP_NAK,
	    "parse: a NAK needs only the server id");
	OPTS(53, 1, 6, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: a NAK with no server id is refused");
	OPTS(53, 1, 2, 0, 0, 54, 4, 10, 9, 0, 1, 0, 51, 4, 0, 0, 1, 0,
	    6, 20, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5,
	    200, 3, 9, 9, 9, 255);
	tally_check(P(pkt, n, 1, XID, mac, &rp) == 0 &&
	    rp.type == NET_DHCP_OFFER && rp.ndns == NET_DHCP_DNS_MAX &&
	    rp.dns[2] == ip4("3.3.3.3") && rp.mask == 0,
	    "parse: pads and unknown options are stepped over, and five "
	    "name servers keep three");
	n = reply(pkt, XID, "0.0.0.0", ack_opts, sizeof(ack_opts));
	tally_check(P(pkt, n, 1, XID, mac, &rp) != 0,
	    "parse: an ACK of address 0.0.0.0 is refused");
#undef HEAD
#undef OPTS
}

/*
 * Hostile bytes.  Every cut of a reply, resealed so it reaches the option
 * walker, and 200000 bent replies at their exact length, most resealed
 * past the checksums: each parse reads at the guard page, so an overread
 * kills the test; and a parse that says yes never holds more name servers
 * than it has room for.
 */
static void
test_fuzz(void)
{
	struct net_dhcp_reply	rp;
	uint8_t			pkt[NET_DHCP_PKT_MAX], bent[NET_DHCP_PKT_MAX];
	uint32_t		s = 0x2545f491U;
	size_t			n, blen, keep, i, k, walked = 0;
	int			sane = 1, took = 0;

	n = reply(pkt, XID, "10.9.0.50", ack_opts, sizeof(ack_opts));
	blen = n - 28;
	for (keep = 240; keep <= blen; keep++) {
		memcpy(bent, pkt, n);
		if (P(bent, relen(bent, keep), 1, XID, mac, &rp) == 0)
			took++;
	}
	tally_check(took == 1,
	    "fuzz: of every cut through the options, only the "
	    "whole reply parses");

	for (i = 0; i < 200000; i++) {
		memcpy(bent, pkt, n);
		for (k = 0; k < 1 + (i % 4); k++) {
			s ^= s << 13;
			s ^= s >> 17;
			s ^= s << 5;
			/* Most flips land in the options, for the walker. */
			bent[i % 5 == 0 ? s % n : 28 + 240 + s % (n - 268)] ^=
			    (uint8_t)(1U << ((s >> 8) & 7));
		}
		if (i % 8 != 0) {
			reseal(bent);
			walked++;
		}
		if (P(bent, n, 1, XID, mac, &rp) == 0 &&
		    rp.ndns > NET_DHCP_DNS_MAX)
			sane = 0;
	}
	tally_check(sane && walked > 150000, "fuzz: 200000 bent replies, most "
	    "past the checksums, no overread, never more name servers "
	    "than held");
}

static void
test_timers(void)
{
	struct net_dhcp_reply	rp;
	uint32_t		l, t1, t2;

#define T(lease_, t1_, t2_, el, e1, e2, name) do {			\
	memset(&rp, 0, sizeof(rp));					\
	rp.lease = (lease_);						\
	rp.t1 = (t1_);							\
	rp.t2 = (t2_);							\
	net_dhcp_timers(&rp, &l, &t1, &t2);				\
	tally_check(l == (el) && t1 == (e1) && t2 == (e2), "%s", name);		\
} while (0)
	T(3600, 0, 0, 3600, 1800, 3150,
	    "timers: no T1/T2: half and seven eighths");
	T(3600, 1000, 2000, 3600, 1000, 2000,
	    "timers: T1 and T2 inside the lease are used");
	T(3600, 4000, 0, 3600, 1800, 3150,
	    "timers: a T1 past the lease is ignored");
	T(3600, 1800, 1000, 3600, 1800, 3150,
	    "timers: a T2 before T1 is ignored");
	T(3600, 0, 3600, 3600, 1800, 3150,
	    "timers: a T2 at the lease's end is ignored");
	T(1, 0, 0, 4, 2, 3, "timers: a lease under 4 s is 4 s");
	T(0xffffffffU, 0, 0, 0x7fffffffU, 0x3fffffffU, 0x6ffffff9U,
	    "timers: an infinite lease is clamped to 2^31 - 1 s");
	T(100, 99, 0, 100, 99, 99,
	    "timers: a T1 just short of the lease leaves T2 at T1");
#undef T
}

static struct net_dhcp_lease
good(void)
{
	struct net_dhcp_lease	l;

	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_BOUND;
	l.addr = ip4("10.9.0.50");
	l.mask = ip4("255.255.255.0");
	l.router = ip4("10.9.0.1");
	l.ndns = 1;
	l.dns[0] = ip4("10.9.0.53");
	return (l);
}

static void
test_valid(void)
{
	struct net_dhcp_lease	l;

#define BENT(what, name) do {						\
	l = good();							\
	what;								\
	tally_check(!net_dhcp_lease_valid(&l), "%s", name);				\
} while (0)
	l = good();
	tally_check(net_dhcp_lease_valid(&l),
	    "valid: a plain /24 lease is applied");
	l.router = 0;
	l.ndns = 0;
	l.dns[0] = 0;
	tally_check(net_dhcp_lease_valid(&l),
	    "valid: no router and no name server is still a lease");
	l = good();
	l.mask = ip4("255.0.0.0");
	l.router = ip4("10.200.0.1");
	tally_check(net_dhcp_lease_valid(&l), "valid: a /8 is applied");
	l = good();
	l.mask = ip4("255.255.255.252");
	l.addr = ip4("10.9.0.1");
	l.router = ip4("10.9.0.2");
	tally_check(net_dhcp_lease_valid(&l), "valid: a /30 is applied");
	l = good();
	l.addr = ip4("100.128.0.5");
	l.mask = ip4("255.255.0.0");
	l.router = ip4("100.128.0.1");
	tally_check(net_dhcp_lease_valid(&l),
	    "valid: 100.128/16, next to the guest block, is applied");

	BENT(l.magic = 0, "valid: a bad magic is refused");
	BENT(l.op = NET_DHCP_OP_LOST, "valid: a LOST record is no lease");
	BENT(l.xid = 7, "valid: a lease with an xid is refused (each renewal "
	    "would look new)");
	BENT(l.mask = ip4("255.0.255.0"), "valid: a split mask is refused");
	BENT(l.mask = ip4("255.255.255.254"), "valid: a /31 is refused");
	BENT(l.mask = ip4("255.255.255.255"), "valid: a /32 is refused");
	BENT(l.mask = ip4("254.0.0.0"), "valid: a /7 is refused");
	BENT(l.mask = 0, "valid: no mask is refused");
	BENT(l.addr = ip4("10.9.0.0"), "valid: the network address is refused");
	BENT(l.addr = ip4("10.9.0.255"),
	    "valid: the broadcast address is refused");
	BENT((l.addr = ip4("127.0.0.5"), l.mask = ip4("255.0.0.0"),
	    l.router = 0), "valid: a loopback address is refused");
	BENT((l.addr = ip4("224.0.0.5"), l.router = 0),
	    "valid: a multicast address is refused");
	BENT((l.addr = ip4("240.0.0.5"), l.router = 0),
	    "valid: a class E address is refused");
	BENT((l.addr = ip4("0.9.0.50"), l.router = 0),
	    "valid: an address in 0/8 is refused");
	BENT((l.addr = ip4("100.64.0.9"), l.router = ip4("100.64.0.10")),
	    "valid: an address in the guest block is refused");
	BENT((l.addr = ip4("100.70.0.9"), l.mask = ip4("255.0.0.0"),
	    l.router = ip4("100.70.0.1")),
	    "valid: a subnet over the guest block is refused");
	BENT(l.router = ip4("10.9.1.1"),
	    "valid: a router off the subnet is refused");
	BENT(l.router = l.addr, "valid: the address as router is refused");
	BENT(l.router = ip4("10.9.0.0"),
	    "valid: the network address as router is refused");
	BENT(l.router = ip4("10.9.0.255"),
	    "valid: the broadcast address as router is refused");
	BENT(l.ndns = 4, "valid: four name servers is refused");
	BENT(l.dns[0] = ip4("224.0.0.251"),
	    "valid: a multicast name server is refused");
	BENT(l.dns[0] = ip4("127.0.0.53"),
	    "valid: a loopback name server is refused");
	BENT(l.dns[1] = ip4("1.1.1.1"),
	    "valid: a name server past the count is refused");
	BENT((l.nntp = NET_DHCP_NTP_MAX + 1, l.ntp[0] = ip4("1.1.1.1"),
	    l.ntp[1] = ip4("2.2.2.2"), l.ntp[2] = ip4("3.3.3.3"),
	    l.ntp[3] = ip4("4.4.4.4")),
	    "valid: five time servers is refused, four good ones held");
	BENT((l.nntp = 1, l.ntp[0] = ip4("127.0.0.123")),
	    "valid: a loopback time server is refused");
	BENT(l.ntp[0] = ip4("10.9.0.123"),
	    "valid: a time server past the count is refused");
#undef BENT
}

/* The apply hook's calls: how many, the lease it saw, what it returns. */
static int			applied;
static int			apply_rv;
static struct net_dhcp_lease	apply_saw;
static int			apply_bound;

static int
stub_apply(const struct net_dhcp *nd, const struct net_dhcp_lease *l,
    const void *arg)
{
	(void)arg;
	applied++;
	apply_saw = *l;
	apply_bound = nd->bound;
	return (apply_rv);
}

/*
 * The router's rules before a lease's address (apply): a
 * refusal refuses the lease, nothing applied; taken, the address is
 * tried after it -- on a NIC that does not exist that fails, which it
 * could not do first; a renewal and a LOST call no rules.
 */
static void
test_dispatch_apply(void)
{
	struct net_dhcp		nd;
	struct net_dhcp_lease	l, old;
	int			sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		err(1, "socketpair");
	memset(&nd, 0, sizeof(nd));
	nd.fd = sv[0];
	nd.pid = -1;
	(void)strlcpy(nd.ifname, "swmnone0", sizeof(nd.ifname));
	nd.resolv = "/nonexistent/resolv.conf";
	nd.who = "monitor";
	nd.apply = stub_apply;

	/*
	 * An old lease held: a refusal keeps it whole -- the new one's
	 * address never tried, which would fail here and remove the old.
	 */
	applied = 0;
	apply_rv = -1;
	nd.bound = 1;
	nd.lease = good();
	nd.lease.addr = ip4("10.9.0.77");
	old = nd.lease;
	l = good();
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -2 && applied == 1 && nd.bound &&
	    memcmp(&nd.lease, &old, sizeof(old)) == 0 &&
	    memcmp(&apply_saw, &l, sizeof(l)) == 0 && apply_bound == 1,
	    "dispatch: the rules refused: the lease refused, the old one "
	    "kept whole");
	nd.bound = 0;
	applied = 0;
	apply_rv = 0;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -2 && applied == 1 && !nd.bound,
	    "dispatch: the rules first, then the address (which fails here)");
	applied = 0;
	nd.bound = 1;
	nd.lease = good();
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == 0 && applied == 0,
	    "dispatch: a renewal that changes nothing calls no rules");
	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_LOST;
	nd.bound = 0;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == 0 && applied == 0,
	    "dispatch: a LOST calls no rules: the old ones only block too "
	    "much");
	(void)close(sv[1]);
	(void)close(sv[0]);
}

/*
 * The monitor's dispatch of engine records, over a socketpair, on a NIC
 * that does not exist: every refusal returns before any ioctl, and so
 * does a renewal that changes nothing (an apply would fail on the NIC).
 */
static void
test_dispatch(void)
{
	struct net_dhcp		nd;
	struct net_dhcp_lease	l;
	uint8_t			big[sizeof(l) + 4];
	int			sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		err(1, "socketpair");
	memset(&nd, 0, sizeof(nd));
	nd.fd = sv[0];
	nd.pid = -1;
	(void)strlcpy(nd.ifname, "swmnone0", sizeof(nd.ifname));
	nd.resolv = "/nonexistent/resolv.conf";
	nd.who = "monitor";

	(void)send(sv[1], "DHCP", 4, 0);
	tally_check(net_dhcp_dispatch(&nd) == -1,
	    "dispatch: a short record ends it");
	memset(big, 0, sizeof(big));
	l = good();
	memcpy(big, &l, sizeof(l));
	(void)send(sv[1], big, sizeof(big), 0);
	tally_check(net_dhcp_dispatch(&nd) == -1,
	    "dispatch: an oversized record ends it");
	l.magic = 0;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -1,
	    "dispatch: a record with a bad magic ends it");
	l = good();
	l.router = ip4("10.9.1.1");
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -2 && !nd.bound,
	    "dispatch: a lease the check refuses is refused (-2), nothing "
	    "applied");
	l = good();
	l.op = 9;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -1,
	    "dispatch: an unknown op ends it");
	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_LOST;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == 0 && !nd.bound,
	    "dispatch: LOST with no lease is nothing to do");
	nd.bound = 1;
	nd.lease = good();
	l = good();
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == 0 && nd.bound,
	    "dispatch: a renewal that changes nothing applies nothing");
	l = good();
	l.xid = 7;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -1 && nd.bound &&
	    memcmp(&nd.lease, &l, sizeof(l)) != 0,
	    "dispatch: a renewal with an xid ends it, nothing applied");
	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_LOST;
	l.xid = 7;
	(void)send(sv[1], &l, sizeof(l), 0);
	tally_check(net_dhcp_dispatch(&nd) == -1 && nd.bound,
	    "dispatch: LOST with an xid ends it, the lease not dropped");
	nd.bound = 0;
	tally_check(net_dhcp_dispatch(&nd) == 0,
	    "dispatch: no record waiting is not an end");
	(void)close(sv[1]);
	tally_check(net_dhcp_dispatch(&nd) == -1,
	    "dispatch: the hang-up ends it");
	(void)close(sv[0]);

	test_dispatch_apply();

	nd.pid = 4242;
	tally_check(net_dhcp_reaped(&nd, 4243, 0) == 0 && nd.pid == 4242,
	    "reaped: another pid is not the engine");
	tally_check(net_dhcp_reaped(&nd, 4242, 0) == 1 && nd.pid == -1,
	    "reaped: the engine's pid is claimed and forgotten");
}

static void
test_resolv(void)
{
	struct net_dhcp_lease	l = good();
	char			buf[256], tiny[40];

	tally_check(net_dhcp_resolv_format(NULL, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "# written by the scrotwmos DHCP client\n") == 0,
	    "resolv: no lease is a file with no name server");
	l.ndns = 2;
	l.dns[1] = ip4("9.9.9.9");
	tally_check(net_dhcp_resolv_format(&l, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "# written by the scrotwmos DHCP client\n"
	    "nameserver 10.9.0.53\nnameserver 9.9.9.9\n") == 0,
	    "resolv: one nameserver line per server, in order");
	tally_check(net_dhcp_resolv_format(&l, tiny, sizeof(tiny)) != 0,
	    "resolv: a file that does not fit is refused, not cut");
}

/*
 * nd's dispatch of the record l sent on peer, and what it said on
 * stderr, into out.
 */
static int
dispatch_said(struct net_dhcp *nd, int peer, const struct net_dhcp_lease *l,
    char *out, size_t len)
{
	ssize_t	n;
	int	p[2], saved, rv;

	(void)fflush(stderr);
	if (pipe(p) != 0 || (saved = dup(STDERR_FILENO)) == -1 ||
	    dup2(p[1], STDERR_FILENO) == -1)
		err(1, "dispatch_said");
	(void)close(p[1]);
	(void)send(peer, l, sizeof(*l), 0);
	rv = net_dhcp_dispatch(nd);
	(void)fflush(stderr);
	(void)dup2(saved, STDERR_FILENO);
	(void)close(saved);
	n = read(p[0], out, len - 1);
	out[n > 0 ? n : 0] = '\0';
	(void)close(p[0]);
	return (rv);
}

/*
 * "The lease holds": said once by the renewal that changes nothing
 * after an edge's line (holds), then not again; a LOST clears it.
 */
static void
test_holds(void)
{
	struct net_dhcp		nd;
	struct net_dhcp_lease	l;
	char			said[512];
	int			sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		err(1, "socketpair");
	memset(&nd, 0, sizeof(nd));
	nd.fd = sv[0];
	nd.pid = -1;
	(void)strlcpy(nd.ifname, "swmnone0", sizeof(nd.ifname));
	nd.who = "monitor";
	nd.bound = 1;
	nd.lease = good();
	l = good();
	nd.holds = 1;
	tally_check(dispatch_said(&nd, sv[1], &l, said, sizeof(said)) == 0 &&
	    strstr(said, "the lease holds") != NULL && nd.holds == 0,
	    "holds: after an edge, the same lease: said once");
	tally_check(dispatch_said(&nd, sv[1], &l, said, sizeof(said)) == 0 &&
	    strstr(said, "the lease holds") == NULL,
	    "holds: the next renewal: not said again");
	nd.holds = 1;
	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_LOST;
	tally_check(dispatch_said(&nd, sv[1], &l, said, sizeof(said)) == 0 &&
	    nd.holds == 0 && strstr(said, "the lease is gone") != NULL,
	    "holds: a LOST clears it");
	(void)close(sv[1]);
	(void)close(sv[0]);
}

/*
 * The up edge: net_dhcp_edge's table; the IFF_UP gate on a
 * reading; and net_dhcp_link against a socketpair end as the engine --
 * one LINK_UP an edge, the state kept with no engine, a full socket and a
 * gone engine each -1 at once, no SIGPIPE.
 */
static void
test_link(void)
{
	struct net_dhcp	nd;
	sigset_t	sp;
	long		was = -1;
	uint8_t		b[4], fill[1] = { 0 };
	int		sv[2], n, ok;

	tally_check(net_dhcp_edge(&was, -1) == 0 && was == -1,
	    "edge: no reading: none, the state kept");
	tally_check(net_dhcp_edge(&was, 5) == 0 && was == 5,
	    "edge: the first reading: the baseline, none");
	tally_check(net_dhcp_edge(&was, 5) == 0, "edge: the same count: none");
	tally_check(net_dhcp_edge(&was, -1) == 0 && was == 5,
	    "edge: no reading between: the state kept");
	tally_check(net_dhcp_edge(&was, 6) == 1 && was == 6,
	    "edge: a count that grew: one edge");
	tally_check(net_dhcp_edge(&was, 1) == 1 && was == 1,
	    "edge: a count made again (a new link): one edge");

	tally_check(net_dhcp_ups_of(0x1003, 7) == 7,
	    "ups: a link up: its count");
	tally_check(net_dhcp_ups_of(0x1002, 7) == -1,
	    "ups: a link not up: no reading");
	tally_check(net_dhcp_ups_of(0x1003, -1) == -1,
	    "ups: no count in the kernel's answer: no reading");

	if (net_dhcp_init(&nd, NULL, "test") != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "link: setup");
	tally_check(nd.ups == -1, "link: init: no reading yet");
	nd.fd = sv[0];
	ok = net_dhcp_link(&nd, 5) == 0 && net_dhcp_link(&nd, 5) == 0 &&
	    net_dhcp_link(&nd, 6) == 1 && net_dhcp_link(&nd, 6) == 0 &&
	    net_dhcp_link(&nd, 7) == 1;
	for (n = 0; recv(sv[1], b, sizeof(b), MSG_DONTWAIT) == 1 &&
	    b[0] == NET_DHCP_LINK_UP; n++)
		continue;
	tally_check(ok && n == 2,
	    "link: counts 5,5,6,6,7: two LINK_UP records, "
	    "one byte each");
	nd.fd = -1;
	tally_check(net_dhcp_link(&nd, 8) == 1 && nd.ups == 8,
	    "link: an edge with no engine: 1, the state kept");
	nd.fd = sv[0];
	tally_check(net_dhcp_link(&nd, 8) == 0 && net_dhcp_link(&nd, 9) == 1 &&
	    recv(sv[1], b, sizeof(b), MSG_DONTWAIT) == 1,
	    "link: then an engine: the next change sends");

	(void)alarm(5);
	while (send(sv[0], fill, sizeof(fill), MSG_DONTWAIT) == 1)
		continue;
	tally_check(net_dhcp_link(&nd, 10) == -1,
	    "link: a full socket: -1 at once, never a wait");
	while (recv(sv[1], b, sizeof(b), MSG_DONTWAIT) > 0)
		continue;
	tally_check(nd.link_owed == 1 && net_dhcp_link(&nd, 10) == 0 &&
	    nd.link_owed == 0 && recv(sv[1], b, sizeof(b), MSG_DONTWAIT) == 1 &&
	    b[0] == NET_DHCP_LINK_UP,
	    "link: a LINK_UP not sent: owed, sent at the next call, no edge");
	/* SIGPIPE at its default and not blocked, as a monitor has it. */
	(void)signal(SIGPIPE, SIG_DFL);
	sigemptyset(&sp);
	sigaddset(&sp, SIGPIPE);
	(void)sigprocmask(SIG_UNBLOCK, &sp, NULL);
	(void)close(sv[1]);
	tally_check(net_dhcp_link(&nd, 11) == -1,
	    "link: the engine gone: -1, no SIGPIPE");
	(void)alarm(0);
	(void)close(sv[0]);
}

/*
 * The NIC pick (net_if_choose), the dom0 DHCP client's and net_uplink =
 * auto's: a wired NIC with carrier first, then the lowest index; a link
 * that is not wired (wireless, a veth, a dummy) never; none, -1.
 */
static void
test_pick(void)
{
	struct net_if_cand	c[4];

	memset(c, 0, sizeof(c));
	tally_check(net_if_choose(c, 0) == -1, "pick: no links: none");
	c[0] = (struct net_if_cand){ "wlan0", 2, 0, 1 };
	c[1] = (struct net_if_cand){ "veth0", 3, 0, 1 };
	tally_check(net_if_choose(c, 2) == -1,
	    "pick: wireless and virtual only: none");
	c[2] = (struct net_if_cand){ "eth1", 5, 1, -1 };
	c[3] = (struct net_if_cand){ "eth0", 4, 1, -1 };
	tally_check(net_if_choose(c, 4) == 3,
	    "pick: no carrier read: the lowest index wired NIC");
	c[2].carrier = 1;
	c[3].carrier = 0;
	tally_check(net_if_choose(c, 4) == 2,
	    "pick: carrier wins over a lower index");
	c[3].carrier = 1;
	tally_check(net_if_choose(c, 4) == 3,
	    "pick: carrier on both: the lowest index");
	c[0].index = 1;
	tally_check(net_if_choose(c, 4) == 3,
	    "pick: wireless with carrier at a lower index: never");
}

/*
 * The dom0's pick again: when (net_dhcp_repick_due) -- none sooner than
 * REPICK_MIN after a start, at once with no carrier, after ROTATE with
 * carrier and no lease, not while an OFFER's exchange can still end in
 * one -- and which (net_dhcp_repick), each NIC's carrier as
 * net_if_cands read it: a NIC plugged in late with carrier taken when
 * the engine's own has none; with carrier, the next by index, around
 * (a port back from a blip after the move to one with no server); a NIC
 * that is not wired, or has no carrier, never.  net_dhcp_moved: an engine with a
 * lease (an address held) never moves, and no link is read.
 */
static void
test_repick(void)
{
	struct net_if_cand	c[4];
	struct net_dhcp		nd;
	char			name[IFNAMSIZ];
	const long long		M = NET_DHCP_REPICK_MIN, R = NET_DHCP_ROTATE,
				X = NET_DHCP_EXCHANGE_MS;

	tally_check(!net_dhcp_repick_due(0, M - 1, 0, -1, 1) &&
	    net_dhcp_repick_due(0, M, 0, -1, 1),
	    "due: not sooner than REPICK_MIN after the start; no carrier: at "
	    "once");
	tally_check(!net_dhcp_repick_due(1, R, R - 1, -1, 1) &&
	    net_dhcp_repick_due(1, R, R, -1, 1),
	    "due: carrier and no lease: after ROTATE quiet");
	tally_check(!net_dhcp_repick_due(1, R, R, X - 1, 1) &&
	    net_dhcp_repick_due(1, R, R, X, 1) &&
	    net_dhcp_repick_due(1, R, R, 0, 0) &&
	    net_dhcp_repick_due(0, M, 0, 0, 1),
	    "due: an exchange in flight holds a rotate EXCHANGE_MS at most, "
	    "and only the one allowed to");

	memset(c, 0, sizeof(c));
	c[0] = (struct net_if_cand){ "eth0", 4, 1, 0 };
	tally_check(net_dhcp_repick(c, 1, "eth0", 0) == -1,
	    "repick: no carrier anywhere: stay");
	c[1] = (struct net_if_cand){ "eth1", 9, 1, 1 };
	tally_check(net_dhcp_repick(c, 2, "eth0", 0) == 1,
	    "repick: no carrier here, a late NIC with it: that one");
	c[0].carrier = 1;
	tally_check(net_dhcp_repick(c, 2, "eth1", 1) == 0,
	    "repick: blip: back to eth0, around");
	c[2] = (struct net_if_cand){ "eth2", 6, 1, 0 };
	c[3] = (struct net_if_cand){ "wlan0", 5, 0, 1 };
	tally_check(net_dhcp_repick(c, 4, "eth0", 1) == 1,
	    "repick: the next index with carrier, never wireless or none");
	c[1].carrier = 0;
	tally_check(net_dhcp_repick(c, 4, "eth0", 1) == -1,
	    "repick: no other NIC with carrier: stay");

	if (net_dhcp_init(&nd, NULL, "test") != 0)
		err(1, "repick: init");
	nd.fd = 0;
	nd.bound = 1;
	tally_check(net_dhcp_moved(&nd, 0, name, sizeof(name)) == 0,
	    "moved: a lease held: never");
}

/*
 * The links net_dhcp_moved sees, through the wraps.  F: the box's
 * links.  net_if_cands lists them (index at most max), each call counted,
 * and one that would bring a link up (up_after not INT_MAX) counted
 * apart: net_dhcp_moved never asks it to.  net_if_up_nov6 brings one up:
 * its tries counted, its first fail ones failing, then up, its carrier
 * carrier_up; down, admin down as nl_link_get reads it.  own: the
 * engine's link's carrier as nl_link_get reads it.  now:
 * CLOCK_MONOTONIC's ms.  Off: all real.
 */
static struct {
	int		 on;
	struct {
		struct net_if_cand c;
		int		 up, carrier_up;
		int		 fail;	/* bring-ups that fail first */
		int		 tries;	/* bring-ups asked */
		int		 down;	/* admin down: put down */
	}		 f[24];
	size_t		 nf;
	int		 calls, ups_asked, last_max;
	int		 own_carrier;
	long long	 now;
} W;

size_t	__real_net_if_cands(struct net_if_cand **, int, int);
size_t	__wrap_net_if_cands(struct net_if_cand **, int, int);
int	__real_net_if_up_nov6(const char *);
int	__wrap_net_if_up_nov6(const char *);
int	__real_nl_link_get(const char *, int, struct nl_link *);
int	__wrap_nl_link_get(const char *, int, struct nl_link *);
int	__real_clock_gettime(clockid_t, struct timespec *);
int	__wrap_clock_gettime(clockid_t, struct timespec *);

size_t
__wrap_net_if_cands(struct net_if_cand **out, int max, int up_after)
{
	struct net_if_cand	*c;
	size_t			 i, n = 0;

	if (!W.on)
		return (__real_net_if_cands(out, max, up_after));
	W.calls++;
	W.ups_asked += up_after != INT_MAX;
	W.last_max = max;
	if ((c = calloc(W.nf + 1, sizeof(*c))) == NULL)
		err(1, "calloc");
	for (i = 0; i < W.nf; i++)
		if (max <= 0 || W.f[i].c.index <= (unsigned int)max)
			c[n++] = W.f[i].c;
	*out = c;
	return (n);
}

int
__wrap_net_if_up_nov6(const char *name)
{
	size_t	i;

	if (!W.on)
		return (__real_net_if_up_nov6(name));
	for (i = 0; i < W.nf && strcmp(W.f[i].c.name, name) != 0; i++)
		continue;
	if (i == W.nf)
		return (-1);
	W.f[i].tries++;
	if (W.f[i].fail > 0) {
		W.f[i].fail--;
		return (-1);
	}
	W.f[i].up = 1;
	W.f[i].c.carrier = W.f[i].carrier_up;
	return (0);
}

int
__wrap_nl_link_get(const char *name, int index, struct nl_link *l)
{
	size_t	i;

	if (!W.on)
		return (__real_nl_link_get(name, index, l));
	memset(l, 0, sizeof(*l));
	l->flags = IFF_UP;
	for (i = 0; i < W.nf; i++)
		if (strcmp(W.f[i].c.name, name) == 0 && W.f[i].down)
			l->flags = 0;
	l->carrier = W.own_carrier;
	l->ups = -1;
	return (0);
}

int
__wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
	if (!W.on || id != CLOCK_MONOTONIC)
		return (__real_clock_gettime(id, ts));
	ts->tv_sec = (time_t)(W.now / 1000);
	ts->tv_nsec = (long)(W.now % 1000) * 1000000L;
	return (0);
}

/* stderr into a pipe for one call's lines: whether they hold text. */
static int	said_fd[2], said_err = -1;

static void
said_begin(void)
{
	(void)fflush(stderr);
	if (pipe(said_fd) != 0 || (said_err = dup(STDERR_FILENO)) == -1 ||
	    dup2(said_fd[1], STDERR_FILENO) == -1)
		err(1, "said: pipe");
}

static int
said_end(const char *text)
{
	char	b[1024];
	ssize_t	n;

	(void)fflush(stderr);
	(void)dup2(said_err, STDERR_FILENO);
	(void)close(said_err);
	(void)close(said_fd[1]);
	n = read(said_fd[0], b, sizeof(b) - 1);
	(void)close(said_fd[0]);
	b[n > 0 ? n : 0] = '\0';
	return (strstr(b, text) != NULL);
}

/* One engine record of op for xid, through the socket, dispatched. */
static int
record(struct net_dhcp *nd, int sv1, uint32_t op, uint32_t xid)
{
	struct net_dhcp_lease	l;

	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = op;
	l.xid = xid;
	return (send(sv1, &l, sizeof(l), 0) == (ssize_t)sizeof(l) &&
	    net_dhcp_dispatch(nd) == 0);
}

/*
 * A server on the engine's port that offers and never gives a lease,
 * from q (quiet_ms) on: an exchange each period ms, xid a new one each,
 * ended len ms after its OFFER (0: a NAK at once; 20 s: no ACK, its
 * tries spent).  The monitor's tick each 1 s.  When net_dhcp_moved
 * moves, ms after q; -1: never within limit.
 */
static long long
offers_no_lease(struct net_dhcp *nd, int sv1, long long q, long long period,
    long long len, long long limit)
{
	char		name[IFNAMSIZ];
	long long	t, next_offer = 0, end_at = -1;
	uint32_t	xid = 0x1000, open = 0;

	nd->quiet_ms = nd->started_ms = q;
	nd->exch_ms = 0;
	nd->exch_xid = nd->hold_xid = 0;
	for (t = 0; t <= limit; t += 1000) {
		W.now = q + t;
		if (open != 0 && t >= end_at) {
			if (!record(nd, sv1, NET_DHCP_OP_END, open))
				return (-2);
			open = 0;
		}
		if (t >= next_offer) {
			open = ++xid;
			if (!record(nd, sv1, NET_DHCP_OP_OFFER, open))
				return (-2);
			end_at = t + len;
			next_offer = t + period;
			if (len == 0) {
				if (!record(nd, sv1, NET_DHCP_OP_END, open))
					return (-2);
				open = 0;
			}
		}
		if (net_dhcp_moved(nd, 0, name, sizeof(name)))
			return (t);
	}
	return (-1);
}

/*
 * net_dhcp_moved, the question apart from the action: between moves it
 * reads the engine's own link and no other, and brings none up; when a
 * move can happen it lists the links as a read (never a bring-up in the
 * listing), then brings up, by each NIC's slot in nd->nics, only one
 * never up before -- one that came up and was put down stays down -- or
 * one whose bring-up failed and is due again (5 s, doubled, 5 tries,
 * then never), and never one past max_ifindex (a NIC after the
 * cold-plug window), nor any while the window is open (-1).  An exchange
 * (OFFER to END) holds a move past ROTATE while in flight, one exchange
 * alone: a server that NAKs each time, or never ACKs, keeps the NIC
 * ROTATE and one exchange at most.  A LINK_UP sent starts "no offer"'s
 * clock, so time without carrier is never counted.
 */
static void
test_moved(void)
{
	struct net_dhcp		nd;
	char			name[IFNAMSIZ];
	const long long		T0 = 1000000, R = NET_DHCP_ROTATE,
				X = NET_DHCP_EXCHANGE_MS;
	long long		t, tries_at[NET_DHCP_UP_TRIES + 1];
	int			sv[2], r, k;

	if (net_dhcp_init(&nd, NULL, "test") != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		err(1, "moved: setup");
	memset(&W, 0, sizeof(W));
	W.f[0].c = (struct net_if_cand){ "eth0", 2, 1, 0 };
	W.f[1].c = (struct net_if_cand){ "eth1", 3, 1, -1 };	/* put down */
	W.f[1].carrier_up = 1;
	W.f[2].c = (struct net_if_cand){ "usb0", 7, 1, -1 };	/* new */
	W.f[2].carrier_up = 1;
	W.nf = 3;
	W.on = 1;
	(void)strlcpy(nd.ifname, "eth0", sizeof(nd.ifname));
	nd.fd = sv[0];
	nd.started_ms = nd.quiet_ms = T0;
	/* eth0 and eth1 came up at the start's pick. */
	if ((nd.nics = calloc(2, sizeof(*nd.nics))) == NULL)
		err(1, "moved: calloc");
	nd.nnics = 2;
	nd.nics[0] = (struct net_dhcp_nic){ 2, 1, 0, 0 };
	nd.nics[1] = (struct net_dhcp_nic){ 3, 1, 0, 0 };
	W.f[1].down = 1;

	W.own_carrier = 1;
	W.now = T0 + NET_DHCP_REPICK_MIN;
	tally_check(net_dhcp_moved(&nd, 0, name, sizeof(name)) == 0 &&
	    W.calls == 0,
	    "moved: carrier, quiet under ROTATE: its own link read, no other");
	W.own_carrier = 0;
	W.now = T0 + NET_DHCP_REPICK_MIN - 1;
	tally_check(net_dhcp_moved(&nd, 0, name, sizeof(name)) == 0 &&
	    W.calls == 0,
	    "moved: no carrier, under REPICK_MIN: no other link read");
	W.now = T0 + NET_DHCP_REPICK_MIN;
	tally_check(net_dhcp_moved(&nd, -1, name, sizeof(name)) == 0 &&
	    W.calls == 0,
	    "moved: the cold-plug window open: no link read, none up");
	r = net_dhcp_moved(&nd, 5, name, sizeof(name));
	tally_check(r == 0 && W.calls == 1 && W.last_max == 5 &&
	    W.f[1].tries == 0 && W.f[2].tries == 0,
	    "moved: one put down, one past the window: a read, neither up");
	r = net_dhcp_moved(&nd, 0, name, sizeof(name));
	tally_check(r == 1 && strcmp(name, "usb0") == 0 && W.f[2].tries == 1 &&
	    W.f[1].tries == 0 && W.ups_asked == 0,
	    "moved: a NIC plugged in since: brought up, taken; one put down "
	    "stays down");
	W.f[2].up = 0;		/* put down after: never up again */
	W.f[2].c.carrier = -1;
	W.now += 3600000;
	r = net_dhcp_moved(&nd, 0, name, sizeof(name));
	tally_check(r == 0 && W.f[2].tries == 1,
	    "moved: a NIC that came up once is not brought up again");

	/* usb1 never comes up (its firmware never loads). */
	W.f[3].c = (struct net_if_cand){ "usb1", 9, 1, -1 };
	W.f[3].carrier_up = 1;
	W.f[3].fail = 1000;
	W.nf = 4;
	t = W.now;
	for (k = 0; k <= NET_DHCP_UP_TRIES; k++)
		tries_at[k] = -1;
	while (W.now <= t + 3600000) {
		(void)net_dhcp_moved(&nd, 0, name, sizeof(name));
		if (W.f[3].tries <= NET_DHCP_UP_TRIES &&
		    tries_at[W.f[3].tries] == -1)
			tries_at[W.f[3].tries] = W.now - t;
		W.now += 1000;
	}
	tally_check(W.f[3].tries == NET_DHCP_UP_TRIES && tries_at[1] == 0 &&
	    tries_at[2] == NET_DHCP_UP_RETRY_MS &&
	    tries_at[3] == 3 * NET_DHCP_UP_RETRY_MS &&
	    tries_at[4] == 7 * NET_DHCP_UP_RETRY_MS &&
	    tries_at[5] == 15 * NET_DHCP_UP_RETRY_MS,
	    "moved: a bring-up that fails: tried again 5 s later, doubled, "
	    "UP_TRIES in all, then never");
	tally_check(W.f[1].tries == 0 && W.f[2].tries == 1 && W.f[0].tries == 0,
	    "moved: meanwhile no NIC that came up once brought up again");
	W.nf = 3;

	/* A server that offers and never gives a lease: carrier, usb0 too. */
	W.own_carrier = 1;
	W.f[2].c.carrier = 1;
	t = offers_no_lease(&nd, sv[1], W.now, 4000, 0, 2 * R);
	tally_check(t >= R && t <= R + X,
	    "moved: a NAK each time: the NIC kept ROTATE and one exchange at "
	    "most");
	t = offers_no_lease(&nd, sv[1], W.now + 1000, 30000, X, 2 * R);
	tally_check(t >= R && t <= R + X,
	    "moved: never an ACK (each exchange its tries spent): kept ROTATE "
	    "and one exchange at most");

	/* An exchange in flight at ROTATE holds the move till it ends. */
	nd.quiet_ms = nd.started_ms = W.now + 1000;
	nd.exch_ms = 0;
	nd.hold_xid = 0;
	W.now = nd.quiet_ms + R - 1000;
	r = record(&nd, sv[1], NET_DHCP_OP_OFFER, 0x77);
	W.now += 11000;
	r = r && net_dhcp_moved(&nd, 0, name, sizeof(name)) == 0 &&
	    nd.quiet_ms + R < W.now && nd.offers >= 1;
	r = r && record(&nd, sv[1], NET_DHCP_OP_END, 0x77);
	tally_check(r && net_dhcp_moved(&nd, 0, name, sizeof(name)) == 1,
	    "moved: an exchange in flight at ROTATE holds the move till its "
	    "END, then it goes");
	r = record(&nd, sv[1], NET_DHCP_OP_OFFER, 0x78);
	tally_check(r && net_dhcp_moved(&nd, 0, name, sizeof(name)) == 1,
	    "moved: a second exchange past ROTATE holds nothing");
	tally_check(net_dhcp_repick_due(1, R, R, -1, 1) && R > 60000 &&
	    R >= NET_DHCP_STP_MS + 2 * (NET_DHCP_BACKOFF_MAX * 1000 +
	    NET_DHCP_JITTER),
	    "moved: ROTATE past a port's 50 s and two DISCOVER waits");

	/* "no offer": from the LINK_UP sent, carrier now. */
	nd.quiet_ms = 0;
	nd.ups = 5;
	W.now += 600000;
	said_begin();
	r = net_dhcp_link(&nd, 5);
	tally_check(!said_end("no offer") && r == 0 && nd.quiet_ms == 0,
	    "no offer: no LINK_UP sent yet: no clock, not said");
	r = net_dhcp_link(&nd, 6);
	tally_check(r == 1 && nd.quiet_ms == W.now && nd.offers == 0,
	    "no offer: the clock from the LINK_UP sent at the up edge");
	W.now += NET_DHCP_NOOFFER_SAY - 1;
	said_begin();
	(void)net_dhcp_link(&nd, 6);
	tally_check(!said_end("no offer"),
	    "no offer: not before NOOFFER_SAY since the edge");
	W.now += 1;
	said_begin();
	(void)net_dhcp_link(&nd, 6);
	tally_check(said_end("no offer 60s"),
	    "no offer: said at NOOFFER_SAY since the edge, its time from it");
	W.now += NET_DHCP_NOOFFER_AGAIN;
	said_begin();
	r = record(&nd, sv[1], NET_DHCP_OP_OFFER, 0x99);
	(void)net_dhcp_link(&nd, 6);
	tally_check(r && said_end("offers, no lease 660s"),
	    "no offer: offers and no lease: said so, at the same times");
	W.on = 0;
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * The per-NIC slots: no cap -- twenty wired NICs met at once each get a
 * slot and are brought up once -- and the start's pick goes through
 * them: a NIC that came up once and is admin down now (put down) is
 * neither chosen nor brought up again; up, it is the pick it was.
 */
static void
test_nics(void)
{
	struct net_dhcp		nd;
	char			name[IFNAMSIZ];
	size_t			i;
	int			all = 1;

	if (net_dhcp_init(&nd, NULL, "test") != 0)
		err(1, "nics: init");
	memset(&W, 0, sizeof(W));
	for (i = 0; i < 20; i++) {
		(void)snprintf(W.f[i].c.name, sizeof(W.f[i].c.name), "n%02zu",
		    i);
		W.f[i].c.index = 10 + (unsigned int)i;
		W.f[i].c.wired = 1;
		W.f[i].c.carrier = -1;
	}
	W.nf = 20;
	W.on = 1;
	W.now = 1000000;
	(void)strlcpy(nd.ifname, "n00", sizeof(nd.ifname));
	nd.fd = 0;
	nd.started_ms = nd.quiet_ms = W.now - NET_DHCP_REPICK_MIN;
	W.own_carrier = 0;
	(void)net_dhcp_moved(&nd, 0, name, sizeof(name));
	for (i = 0; i < 20; i++)
		all &= W.f[i].tries == 1;
	tally_check(all && nd.nnics >= 20,
	    "nics: twenty NICs met: a slot each, each brought up once, no cap");
	free(nd.nics);

	if (net_dhcp_init(&nd, NULL, "test") != 0 ||
	    (nd.nics = calloc(2, sizeof(*nd.nics))) == NULL)
		err(1, "nics: init");
	nd.nnics = 2;
	nd.nics[0] = (struct net_dhcp_nic){ 2, 1, 0, 0 };
	nd.nics[1] = (struct net_dhcp_nic){ 3, 1, 0, 0 };
	memset(&W, 0, sizeof(W));
	W.f[0].c = (struct net_if_cand){ "zzt0", 2, 1, -1 };
	W.f[0].down = 1;
	W.f[1].c = (struct net_if_cand){ "zzt1", 3, 1, 0 };
	W.nf = 2;
	W.on = 1;
	W.now = 1000000;
	/* The names are no link here: the start stops at their index. */
	(void)net_dhcp_start(&nd, NULL, 0);
	tally_check(strcmp(nd.ifname, "zzt1") == 0 && W.f[0].tries == 0,
	    "nics: the start's pick: a NIC put down after it came up is "
	    "neither chosen nor brought up");
	W.f[0].down = 0;
	(void)net_dhcp_start(&nd, NULL, 0);
	tally_check(strcmp(nd.ifname, "zzt0") == 0,
	    "nics: the start's pick: up again, the lowest index is chosen");
	W.on = 0;
	free(nd.nics);
}

int
main(void)
{
	tally_plan(176);
	guard_init();
	test_build();
	test_parse();
	test_fuzz();
	test_timers();
	test_valid();
	test_dispatch();
	test_resolv();
	test_link();
	test_holds();
	test_pick();
	test_repick();
	test_moved();
	test_nics();
	return (tally_done());
}
