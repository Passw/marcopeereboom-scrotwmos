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
 * test_net_router -- in packets (net_nat.c): a client's source
 * checked before conntrack, and a rate and a cap a source.  A router
 * netns runs net_nat_ensure for two clients, A (100.64.0.2) and B
 * (100.64.0.6), an internet I on its uplink up0 and a second network J
 * on up1 -- every netns the test's own, made and wired over netlink
 * (net_world.c) and gone when their descriptors close; the host's is
 * never touched.
 * Twice: as dom0 runs it (taps under "swmt", no uplink named) and as the
 * net VM does (VLAN ports under "tr0.", out up0 alone).
 *
 * B's entry counted (nf_conntrack_acct, on before it is made): B's exact
 * tuple sent by A, or by a LAN host on J, is dropped before conntrack --
 * B's packet count does not move.  Reverse path is off in every netns,
 * so the source chain alone is proven.  A's ICMP error about its own
 * flow, forged and its kernel's own, reaches I; the same forged error
 * quoting B's flow, which conntrack calls RELATED, does not -- read by a
 * raw ICMP socket in I.  Then B's new flows at once: its
 * burst taken and the rest dropped, A's taken; then 20 a second for a
 * minute, 16 a second taken, until B holds NET_NAT_CAP live and no more
 * -- its next dropped with a token in hand, A's taken, and, the net
 * VM's, B's DNS through its gateway capped too; after B's DEL (tag 1),
 * its rate's bucket full again, a whole burst taken.  Entries are read
 * over ctnetlink, never by a receiver's count.  UDP's timeout is 300 s in
 * the router, so B's flows outlive the minute.
 *
 * Then the lease's rules (net_nat_lease): its on-link subnet
 * dropped and a host past its router reached; the resolver on that
 * subnet, the net VM's and dom0's, reached through a gateway alone; out
 * the lease's NIC alone, or any device with none held; out nowhere before
 * one; the old subnet kept till the next; and a launch's ensure leaves
 * them be.
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* setns, unshare */

#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"

#include "e2e.h"
#include "net_world.h"
#include "tally.h"

#include <sys/socket.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/udp.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_conntrack.h>

#include <endian.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define RESOLVER	A4(192, 168, 0, 53)
#define BEYOND		A4(192, 0, 2, 1)	/* past the lease's router */
#define BEYOND_J	A4(198, 18, 0, 1)	/* past J, up1's router */
/* The internet a client reaches: a host past I, never on R's own links. */
#define PEER		BEYOND

/*
 * Wire and rule one run (nw_wire): R's routes to the resolver and past
 * the lease's router, both held by I, and past J's, held by J; the rules,
 * and what their conntrack now has -- counts, timeouts.  0, or -1.
 */
static int
wire(int vlan)
{
	const char	*ports = vlan ? "tr0." : "swmt";
	int		 rv = -1;

	if (nw_wire(vlan) != 0 || e2e_ns_enter(nw_r) != 0)
		return (-1);
	if (e2e_route(RESOLVER, 0xFFFFFFFFU, ADDR_I, 1) != 0 ||
	    e2e_route(BEYOND & MASK24, MASK24, ADDR_I, 1) != 0 ||
	    e2e_route(BEYOND_J, 0xFFFFFFFFU, ADDR_J, 1) != 0 ||
	    net_nat_ensure(ports, vlan ? "up0" : NULL) != 0 ||
	    net_nat_lease(ports, vlan ? "up0" : NULL, 0, 0, 0, 0, NULL) != 0 ||
	    net_sysctl("netfilter", "nf_conntrack_acct", "1\n", 0) != 0 ||
	    net_sysctl("netfilter", "nf_conntrack_udp_timeout", "300\n",
	    0) != 0 || e2e_ns_enter(nw_i) != 0 ||
	    e2e_addr_up("lo", RESOLVER, 32) != 0 ||
	    e2e_addr_up("lo", BEYOND, 32) != 0 ||
	    e2e_ns_enter(nw_j) != 0 || e2e_addr_up("lo", BEYOND_J, 32) != 0)
		goto out;
	rv = 0;
out:
	(void)e2e_ns_enter(e2e_ns_base());
	return (rv);
}


/* The Internet checksum of len bytes (RFC 1071), as the packet holds it. */
static uint16_t
cksum(const void *p, size_t len)
{
	const uint8_t	*c = p;
	uint32_t	 sum = 0;

	for (; len > 1; len -= 2, c += 2)
		sum += (uint32_t)(c[0] << 8 | c[1]);
	if (len == 1)
		sum += (uint32_t)(c[0] << 8);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (htons((uint16_t)~sum));
}

/*
 * From ns, as src, a port unreachable to dst that quotes the UDP datagram
 * qsrc:qsport -> qdst:qdport (host order; one byte, its headers alone
 * quoted, as RFC 792's 8 bytes allow) -- what a client's kernel sends
 * about one it got with no socket for it.  0, or -1.
 */
static int
unreach_forged(int ns, uint32_t src, uint32_t dst, uint32_t qsrc,
    uint16_t qsport, uint32_t qdst, uint16_t qdport)
{
	uint8_t			pkt[2 * sizeof(struct iphdr) +
				    sizeof(struct icmphdr) +
				    sizeof(struct udphdr)];
	struct iphdr		*ip = (struct iphdr *)pkt;
	struct icmphdr		*ic = (struct icmphdr *)(ip + 1);
	struct iphdr		*q = (struct iphdr *)(ic + 1);
	struct udphdr		*u = (struct udphdr *)(q + 1);
	struct sockaddr_in	d;
	int			fd, one = 1, rv = -1;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
	(void)e2e_ns_enter(e2e_ns_base());
	if (fd == -1)
		return (-1);
	memset(pkt, 0, sizeof(pkt));
	ip->version = q->version = 4;
	ip->ihl = q->ihl = 5;
	ip->tot_len = htons(sizeof(pkt));
	ip->ttl = q->ttl = 64;
	ip->protocol = IPPROTO_ICMP;
	ip->saddr = htonl(src);
	ip->daddr = htonl(dst);
	ic->type = ICMP_DEST_UNREACH;
	ic->code = ICMP_PORT_UNREACH;
	q->tot_len = htons(sizeof(*q) + sizeof(*u) + 1);
	q->protocol = IPPROTO_UDP;
	q->saddr = htonl(qsrc);
	q->daddr = htonl(qdst);
	q->check = cksum(q, sizeof(*q));
	u->source = htons(qsport);
	u->dest = htons(qdport);
	u->len = htons(sizeof(*u) + 1);
	ic->checksum = cksum(ic, sizeof(pkt) - sizeof(*ip));
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = ip->daddr;
	if (setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &one, sizeof(one)) == 0 &&
	    sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&d,
	    sizeof(d)) == (ssize_t)sizeof(pkt))
		rv = 0;
	(void)close(fd);
	return (rv);
}

/*
 * A's own port unreachable: from A's sport to I's dport, then I's answer
 * after A's socket is gone -- de-NATed to A, which has no socket for it.
 * 0 once I has answered, or -1.
 */
static int
unreach_real(uint16_t sport, uint16_t dport)
{
	struct sockaddr_in	from;
	socklen_t		flen = sizeof(from);
	struct pollfd		pfd;
	char			c;
	int			r, sent = -1, rv = -1;

	if (e2e_ns_enter(nw_i) != 0)
		return (-1);
	r = e2e_udp_bound(PEER, dport);
	(void)e2e_ns_enter(e2e_ns_base());
	if (r == -1)
		return (-1);
	pfd.fd = r;
	pfd.events = POLLIN;
	if (e2e_ns_enter(nw_a) == 0) {
		sent = e2e_udp_send(PEER, dport, sport);
		(void)e2e_ns_enter(e2e_ns_base());
	}
	if (sent == 0 &&
	    poll(&pfd, 1, 1000) == 1 && recvfrom(r, &c, 1, 0,
	    (struct sockaddr *)&from, &flen) == 1 &&
	    sendto(r, "y", 1, 0, (struct sockaddr *)&from, flen) == 1)
		rv = 0;
	(void)close(r);
	return (rv);
}

/* A raw ICMP socket in ns: a copy of each ICMP packet that comes in. */
static int
icmp_open(int ns)
{
	int	fd;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP);
	(void)e2e_ns_enter(e2e_ns_base());
	return (fd);
}

/*
 * Whether, within 1 s, fd gets a destination unreachable that quotes UDP
 * from qsport; fd closed.  -1 if fd is not open.
 */
static int
icmp_got(int fd, uint16_t qsport)
{
	uint8_t		buf[256];
	struct pollfd	pfd;
	struct iphdr	*ip = (struct iphdr *)buf, *q;
	struct icmphdr	*ic;
	struct udphdr	*u;
	long long	end;
	ssize_t		n;
	int		hit = 0;

	if (fd == -1)
		return (-1);
	pfd.fd = fd;
	pfd.events = POLLIN;
	end = e2e_ms() + 1000;
	while (!hit && e2e_ms() < end &&
	    poll(&pfd, 1, (int)(end - e2e_ms())) == 1) {
		if ((n = recv(fd, buf, sizeof(buf), 0)) < (ssize_t)sizeof(*ip) ||
		    n < (ssize_t)(ip->ihl * 4U + sizeof(*ic) + sizeof(*q)))
			continue;
		ic = (struct icmphdr *)(buf + ip->ihl * 4U);
		q = (struct iphdr *)(ic + 1);
		u = (struct udphdr *)((uint8_t *)q + q->ihl * 4U);
		if (ic->type == ICMP_DEST_UNREACH &&
		    q->protocol == IPPROTO_UDP &&
		    (uint8_t *)(u + 1) <= buf + n && ntohs(u->source) == qsport)
			hit = 1;
	}
	(void)close(fd);
	return (hit);
}

/* The attribute type in the n bytes at p, or NULL. */
static struct nlattr *
attr(void *p, int n, uint16_t type)
{
	struct nlattr	*a = p;

	while (n >= (int)sizeof(*a) && a->nla_len >= sizeof(*a) &&
	    a->nla_len <= n) {
		if ((a->nla_type & NLA_TYPE_MASK) == type)
			return (a);
		n -= NLA_ALIGN(a->nla_len);
		a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len));
	}
	return (NULL);
}

#define ADATA(a)	((void *)((char *)(a) + NLA_HDRLEN))
#define ALEN(a)		((int)(a)->nla_len - NLA_HDRLEN)

/* The attribute at a path of nested types under p, n; NULL if none. */
static struct nlattr *
path(void *p, int n, const uint16_t *types, int depth)
{
	struct nlattr	*a = NULL;
	int		 i;

	for (i = 0; i < depth; i++) {
		if ((a = attr(p, n, types[i])) == NULL)
			return (NULL);
		p = ADATA(a);
		n = ALEN(a);
	}
	return (a);
}

/*
 * The router's entries whose original source is src (host order), by a
 * ctnetlink dump; with pkts, the original packets of the one from sport.
 * -1 on a failure.
 */
static int
ct_count(uint32_t src, uint16_t sport, uint64_t *pkts)
{
	static const uint16_t	ipsrc[] = { CTA_TUPLE_ORIG, CTA_TUPLE_IP,
				    CTA_IP_V4_SRC };
	static const uint16_t	psrc[] = { CTA_TUPLE_ORIG, CTA_TUPLE_PROTO,
				    CTA_PROTO_SRC_PORT };
	static const uint16_t	cpkts[] = { CTA_COUNTERS_ORIG,
				    CTA_COUNTERS_PACKETS };
	struct {
		struct nlmsghdr	h;
		struct nfgenmsg	g;
	}		req;
	static char	buf[65536];
	struct nlmsghdr	*h;
	struct nlattr	*a;
	uint64_t	v;
	uint32_t	s, want = htonl(src);
	uint16_t	sp, wsp = htons(sport);
	ssize_t		n;
	char		*body;
	int		fd, count = 0, done = 0, bad = 0, len;

	if (pkts != NULL)
		*pkts = 0;
	if (e2e_ns_enter(nw_r) != 0)
		return (-1);
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	(void)e2e_ns_enter(e2e_ns_base());
	if (fd == -1)
		return (-1);
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = (NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_GET;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.g.nfgen_family = AF_INET;
	req.g.version = NFNETLINK_V0;
	if (send(fd, &req, sizeof(req), 0) != (ssize_t)sizeof(req))
		bad = 1;
	while (!bad && !done && (n = recv(fd, buf, sizeof(buf), 0)) > 0) {
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n);
		    h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			/* An error, or a dump the table changed under. */
			if (h->nlmsg_type == NLMSG_ERROR ||
			    (h->nlmsg_flags & NLM_F_DUMP_INTR) != 0) {
				bad = 1;
				break;
			}
			body = (char *)NLMSG_DATA(h) +
			    NLMSG_ALIGN(sizeof(struct nfgenmsg));
			len = (int)h->nlmsg_len - NLMSG_HDRLEN -
			    NLMSG_ALIGN(sizeof(struct nfgenmsg));
			if ((a = path(body, len, ipsrc, 3)) == NULL ||
			    ALEN(a) != 4)
				continue;
			memcpy(&s, ADATA(a), 4);
			if (s != want)
				continue;
			count++;
			if (pkts == NULL || (a = path(body, len, psrc, 3)) ==
			    NULL || ALEN(a) != 2)
				continue;
			memcpy(&sp, ADATA(a), 2);
			if (sp == wsp && (a = path(body, len, cpkts, 2)) !=
			    NULL && ALEN(a) == 8) {
				memcpy(&v, ADATA(a), 8);
				*pkts = be64toh(v);
			}
		}
	}
	(void)close(fd);
	return (bad || !done ? -1 : count);
}

/* B's entries, read until there are want or three seconds pass. */
static int
b_count(int want)
{
	int	i, c = -1;

	for (i = 0; i <= 30; i++) {
		if ((c = ct_count(ADDR_B, 0, NULL)) == want)
			break;
		(void)usleep(100000);
	}
	return (c);
}

/* A burst's worth: NET_NAT_BURST, give or take the tokens refilled. */
static int
a_burst(int c)
{
	return (c >= NET_NAT_BURST - 6 && c <= NET_NAT_BURST + 6);
}

/* The lease's rules in R (net_nat_lease): 0, or -1. */
static int
lease(int vlan, const char *oif, uint32_t net, uint32_t onet)
{
	int	rv;

	if (e2e_ns_enter(nw_r) != 0)
		return (-1);
	rv = net_nat_lease(vlan ? "tr0." : "swmt", oif, net,
	    net != 0 ? MASK24 : 0, onet, onet != 0 ? MASK24 : 0, NULL);
	(void)e2e_ns_enter(e2e_ns_base());
	return (rv);
}

/* Multihome's rules in R: up0's lease, net, and up1 beside it, jnet. */
static int
lease_also(int vlan, uint32_t net, uint32_t jnet)
{
	struct net_nat_up	also = { "up1", jnet, jnet != 0 ? MASK24 : 0 };
	int			rv;

	if (e2e_ns_enter(nw_r) != 0)
		return (-1);
	rv = net_nat_lease(vlan ? "tr0." : "swmt", "up0", net, MASK24, 0, 0,
	    &also);
	(void)e2e_ns_enter(e2e_ns_base());
	return (rv);
}

/*
 * Run vlan (its rows named with m): the lease's rules.  Its
 * on-link subnet (I's, 203.0.113.0/24) dropped and a host past its
 * router (192.0.2.1) reached; the resolver on that subnet still reached
 * through a gateway, the net VM's and dom0's alike (monitor_lease_apply),
 * the resolver's hole ahead of the drop; out
 * the lease's NIC alone -- a host past J, out up1, is not; with the
 * masquerade out any device (byol's, a dev run's) it is, and each subnet
 * R has an address on is dropped as a lease's, I's and J's, public both;
 * out nowhere before a lease; a new subnet dropped with the old one kept;
 * and a launch's ensure leaves it all be.
 */
static void
lease_rows(int vlan)
{
	const char	*m = vlan ? "vlan" : "tap";
	const char	*ports = vlan ? "tr0." : "swmt";
	char		name[160];
	uint64_t	p1, p2;
	int		i, ok;

	ok = lease(vlan, "up0", ADDR_I & MASK24, 0) == 0;
	(void)snprintf(name, sizeof(name), "%s: the lease's own subnet is "
	    "dropped; a host past its router is reached", m);
	tally_check(ok && nw_arrives(nw_a, 7301, ADDR_I, 4701, nw_i,
	    ADDR_I) == 0 &&
	    nw_arrives(nw_a, 7302, BEYOND, 4702, nw_i, BEYOND) == 1, "%s", name);
	ok = e2e_ns_enter(nw_r) == 0 &&
	    net_nat_dns(ports, "up0", ADDR_I) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0;
	(void)snprintf(name, sizeof(name), "%s: a resolver on the lease's "
	    "subnet is reached through a gateway alone", m);
	tally_check(ok && nw_arrives(nw_a, 7303, GW_A, 53, nw_i, ADDR_I) == 1 &&
	    nw_arrives(nw_a, 7304, ADDR_I, 53, nw_i, ADDR_I) == 0, "%s", name);
	if (e2e_ns_enter(nw_r) == 0) {
		(void)net_nat_dns(ports, "up0", 0);
		(void)e2e_ns_enter(e2e_ns_base());
	}
	(void)snprintf(name, sizeof(name), "%s: out the lease's NIC alone; "
	    "with none held (byol, a dev run), out any device, each subnet "
	    "R is on dropped, public too", m);
	ok = nw_arrives(nw_a, 7305, BEYOND_J, 4705, nw_j, BEYOND_J) == 0 &&
	    lease(vlan, NULL, 0, 0) == 0 &&
	    nw_arrives(nw_a, 7306, BEYOND_J, 4706, nw_j, BEYOND_J) == 1 &&
	    nw_arrives(nw_a, 7319, PEER, 4719, nw_i, PEER) == 1 &&
	    nw_arrives(nw_a, 7320, ADDR_J, 4720, nw_j, ADDR_J) == 0 &&
	    nw_arrives(nw_a, 7321, ADDR_I, 4721, nw_i, ADDR_I) == 0;
	tally_check(ok, "%s", name);
	/*
	 * The host on a new network (byol's address watch calls the rules
	 * again): its subnet, BEYOND_J's now, reached till then, dropped
	 * after.  Then thirteen more: sixteen subnets fit one batch; with a
	 * seventeenth the rules are refused, E2BIG, and those in force kept.
	 */
	(void)snprintf(name, sizeof(name), "%s: a new address on R: its "
	    "subnet reached till the rules are read again, then dropped", m);
	ok = e2e_ns_enter(nw_r) == 0 &&
	    e2e_addr_add("up1", (BEYOND_J & MASK24) | 254, 24) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0 &&
	    nw_arrives(nw_a, 7322, BEYOND_J, 4722, nw_j, BEYOND_J) == 1 &&
	    lease(vlan, NULL, 0, 0) == 0 &&
	    nw_arrives(nw_a, 7323, BEYOND_J, 4723, nw_j, BEYOND_J) == 0;
	tally_check(ok, "%s", name);
	(void)snprintf(name, sizeof(name), "%s: sixteen of R's subnets in "
	    "one batch; a seventeenth refused (E2BIG), the rules kept", m);
	ok = e2e_ns_enter(nw_r) == 0;
	for (i = 1; ok && i <= 13; i++)
		ok = e2e_addr_add("up1", A4(198, 19, i, 254), 24) == 0;
	(void)e2e_ns_enter(e2e_ns_base());
	ok = ok && lease(vlan, NULL, 0, 0) == 0 && e2e_ns_enter(nw_r) == 0 &&
	    e2e_addr_add("up1", A4(198, 19, 14, 254), 24) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0 &&
	    lease(vlan, NULL, 0, 0) == -1 && errno == E2BIG &&
	    nw_arrives(nw_a, 7324, BEYOND_J, 4724, nw_j, BEYOND_J) == 0 &&
	    nw_arrives(nw_a, 7325, PEER, 4725, nw_i, PEER) == 1;
	(void)e2e_ns_enter(e2e_ns_base());
	tally_check(ok, "%s", name);
	(void)snprintf(name, sizeof(name), "%s: multihome: out either "
	    "uplink, each lease's subnet dropped", m);
	tally_check(lease_also(vlan, ADDR_I & MASK24, 0) == 0 &&
	    nw_arrives(nw_a, 7312, ADDR_J, 4712, nw_j, ADDR_J) == 1 &&
	    nw_arrives(nw_a, 7313, BEYOND, 4713, nw_i, BEYOND) == 1 &&
	    nw_arrives(nw_a, 7314, ADDR_I, 4714, nw_i, ADDR_I) == 0 &&
	    lease_also(vlan, ADDR_I & MASK24, ADDR_J & MASK24) == 0 &&
	    nw_arrives(nw_a, 7315, ADDR_J, 4715, nw_j, ADDR_J) == 0 &&
	    nw_arrives(nw_a, 7316, BEYOND, 4716, nw_i, BEYOND) == 1, "%s",
	    name);
	(void)snprintf(name, sizeof(name), "%s: multihome's switch: the "
	    "flows masqueraded to the old link flushed, the other's kept", m);
	ok = lease_also(vlan, ADDR_I & MASK24, 0) == 0 &&
	    nw_arrives(nw_a, 7317, BEYOND, 4717, nw_i, BEYOND) == 1 &&
	    nw_arrives(nw_a, 7318, ADDR_J, 4718, nw_j, ADDR_J) == 1 &&
	    ct_count(ADDR_A, 7317, &p1) >= 1 && p1 >= 1 &&
	    ct_count(ADDR_A, 7318, &p2) >= 1 && p2 >= 1 &&
	    e2e_ns_enter(nw_r) == 0 && net_nat_ct_flush_masq(UP0) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0;
	tally_check(ok && ct_count(ADDR_A, 7317, &p1) >= 0 && p1 == 0 &&
	    ct_count(ADDR_A, 7318, &p2) >= 1 && p2 >= 1, "%s", name);
	(void)snprintf(name, sizeof(name), "%s: multihome refused beside no "
	    "lease's NIC", m);
	{
		struct net_nat_up	also = { "up1", 0, 0 };

		tally_check(net_nat_lease(ports, "", 0, 0, 0, 0, &also) ==
		    -1 && errno == EINVAL && net_nat_lease(ports, NULL, 0, 0,
		    0, 0, &also) == -1, "%s", name);
	}
	(void)snprintf(name, sizeof(name), "%s: before a lease, out nowhere",
	    m);
	tally_check(lease(vlan, "", 0, 0) == 0 &&
	    nw_arrives(nw_a, 7307, BEYOND, 4707, nw_i, BEYOND) == 0, "%s", name);
	(void)snprintf(name, sizeof(name), "%s: a new subnet dropped, the "
	    "old one kept till the next", m);
	tally_check(lease(vlan, "up0", ADDR_J & MASK24, ADDR_I & MASK24) == 0 &&
	    nw_arrives(nw_a, 7308, ADDR_I, 4708, nw_i, ADDR_I) == 0 &&
	    nw_arrives(nw_a, 7309, BEYOND, 4709, nw_i, BEYOND) == 1, "%s", name);
	ok = lease(vlan, "up0", ADDR_I & MASK24, 0) == 0 &&
	    e2e_ns_enter(nw_r) == 0 &&
	    net_nat_ensure(ports, vlan ? "up0" : NULL) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0;
	(void)snprintf(name, sizeof(name), "%s: a launch's ensure leaves the "
	    "lease's rules be", m);
	tally_check(ok && nw_arrives(nw_a, 7310, ADDR_I, 4710, nw_i,
	    ADDR_I) == 0 &&
	    nw_arrives(nw_a, 7311, BEYOND, 4711, nw_i, BEYOND) == 1, "%s", name);
}

/* One run, its rows named with m. */
static void
run(int vlan)
{
	const char	*m = vlan ? "vlan" : "tap";
	char		name[160];
	uint64_t	p1, p2, p3;
	int		c, fd, i, ok;

	if (wire(vlan) != 0) {
		(void)snprintf(name, sizeof(name), "%s: wired and ruled "
		    "(errno %d)", m, errno);
		tally_check(0, "%s", name);
		nw_unwire();
		return;
	}

	/* B's entry; then its exact tuple, from A and from J. */
	ok = nw_arrives(nw_b, 7201, PEER, 4501, nw_i, PEER) == 1 &&
	    ct_count(ADDR_B, 7201, &p1) >= 1 && p1 >= 1 &&
	    nw_forged(nw_a, ADDR_B, 7201, PEER, 4501, 1) == 0;
	(void)usleep(200000);
	(void)snprintf(name, sizeof(name), "%s: another's .2, sent by a "
	    "client: dropped before conntrack, its entry untouched", m);
	tally_check(ok && ct_count(ADDR_B, 7201, &p2) >= 1 && p2 == p1,
	    "%s", name);
	ok = e2e_ns_enter(nw_j) == 0 &&
	    e2e_route(PEER & MASK24, MASK24, UP1, 1) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0 &&
	    nw_forged(nw_j, ADDR_B, 7201, PEER, 4501, 1) == 0;
	(void)usleep(200000);
	(void)snprintf(name, sizeof(name), "%s: a client's .2, sent by a "
	    "LAN host: dropped before conntrack, its entry untouched", m);
	tally_check(ok && ct_count(ADDR_B, 7201, &p3) >= 1 && p3 == p1,
	    "%s", name);

	/*
	 * A's ICMP errors: about its own flow, forged and real; about B's --
	 * whose flow is one more B entry and one token, in a_burst's slack.
	 */
	fd = icmp_open(nw_i);
	ok = nw_arrives(nw_a, 7212, PEER, 4512, nw_i, PEER) == 1 &&
	    unreach_forged(nw_a, ADDR_A, PEER, PEER, 4512, ADDR_A,
	    7212) == 0;
	(void)snprintf(name, sizeof(name), "%s: a client's ICMP error quoting "
	    "its own flow reaches the peer", m);
	tally_check(icmp_got(fd, 4512) == 1 && ok, "%s", name);
	fd = icmp_open(nw_i);
	ok = unreach_real(7213, 4513) == 0;
	(void)snprintf(name, sizeof(name), "%s: a client kernel's own port "
	    "unreachable reaches the peer", m);
	tally_check(icmp_got(fd, 4513) == 1 && ok, "%s", name);
	fd = icmp_open(nw_i);
	ok = nw_arrives(nw_b, 7211, PEER, 4511, nw_i, PEER) == 1 &&
	    unreach_forged(nw_a, ADDR_A, PEER, PEER, 4511, ADDR_B,
	    7211) == 0;
	(void)snprintf(name, sizeof(name), "%s: a client's ICMP error quoting "
	    "another's flow is dropped: the peer never sees it", m);
	tally_check(icmp_got(fd, 4511) == 0 && ok, "%s", name);

	/* The rate: 1100 new flows at once. */
	ok = nw_forged(nw_b, ADDR_B, 20000, PEER, 4600, 1100) == 0;
	(void)usleep(300000);
	c = ct_count(ADDR_B, 0, NULL);
	(void)snprintf(name, sizeof(name), "%s: a client's new flows stop "
	    "at its burst, %d (%d); another's go on", m, NET_NAT_BURST, c);
	tally_check(ok && a_burst(c) &&
	    nw_arrives(nw_a, 7202, PEER, 4502, nw_i, PEER) == 1, "%s", name);

	/* The cap: 20 a second for a minute. */
	for (i = 0, ok = 1; i < 60; i++) {
		if (nw_forged(nw_b, ADDR_B, (uint16_t)(21000 + i * 20), PEER,
		    4600, 20) != 0)
			ok = 0;
		(void)sleep(1);
	}
	c = b_count(NET_NAT_CAP);
	(void)snprintf(name, sizeof(name), "%s: at its cap, %d live (%d), a "
	    "client opens nothing; another does", m, NET_NAT_CAP, c);
	tally_check(ok && c == NET_NAT_CAP &&
	    nw_arrives(nw_b, 7203, PEER, 4503, nw_i, PEER) == 0 &&
	    nw_arrives(nw_a, 7204, PEER, 4504, nw_i, PEER) == 1, "%s", name);
	if (vlan) {
		/* DNS through a gateway goes to the resolver. */
		ok = e2e_ns_enter(nw_r) == 0 &&
		    net_nat_dns("tr0.", "up0", RESOLVER) == 0 &&
		    e2e_ns_enter(e2e_ns_base()) == 0;
		(void)snprintf(name, sizeof(name), "%s: at its cap a "
		    "client's DNS through its gateway is dropped too; "
		    "another's reaches the resolver", m);
		tally_check(ok &&
		    nw_arrives(nw_b, 7206, GW_B, 53, nw_i, RESOLVER) == 0 &&
		    nw_arrives(nw_a, 7207, GW_A, 53, nw_i, RESOLVER) == 1, "%s", name);
		if (e2e_ns_enter(nw_r) == 0) {
			(void)net_nat_dns("tr0.", "up0", 0);
			(void)e2e_ns_enter(e2e_ns_base());
		}
	}

	/* The DEL, its rate's bucket full again: a whole burst. */
	(void)sleep(16);
	ok = e2e_ns_enter(nw_r) == 0 && net_nat_ct_flush(1) == 0 &&
	    e2e_ns_enter(e2e_ns_base()) == 0 &&
	    nw_forged(nw_b, ADDR_B, 40000, PEER, 4605, NET_NAT_BURST) == 0;
	(void)usleep(300000);
	c = ct_count(ADDR_B, 0, NULL);
	(void)snprintf(name, sizeof(name), "%s: after its DEL a client's "
	    "whole burst is taken (%d): no old count holds it", m, c);
	tally_check(ok && a_burst(c), "%s", name);
	lease_rows(vlan);
	nw_unwire();
}

int
main(void)
{
	const char	*strict = getenv("FAIL_ON_SKIP");

	tally_unplanned();
	if (geteuid() != 0) {
		fprintf(stderr, "  skip: not root; no netns\n");
		return (strict != NULL && strcmp(strict, "1") == 0);
	}
	if (e2e_ns_base() == -1) {
		fprintf(stderr, "  skip: no netns of its own\n");
		return (strict != NULL && strcmp(strict, "1") == 0);
	}
	run(0);
	run(1);
	return (tally_done());
}
