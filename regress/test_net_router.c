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
 * on up1 -- every netns the test's own, made and wired over netlink here
 * and gone when their descriptors close; the host's is never touched.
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
 * dropped and a host past its router reached; the net VM's resolver on
 * that subnet reached through a gateway alone; out the lease's NIC alone,
 * or any device with none held; out nowhere before one; the old subnet
 * kept till the next; and a launch's ensure leaves them be.
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* setns, unshare */

#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"

#include "e2e.h"
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/udp.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_conntrack.h>

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define A4(a, b, c, d)	((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | \
			    (uint32_t)(c) << 8 | (uint32_t)(d))
#define ADDR_A		A4(100, 64, 0, 2)
#define ADDR_B		A4(100, 64, 0, 6)
#define GW_A		A4(100, 64, 0, 1)
#define GW_B		A4(100, 64, 0, 5)
#define ADDR_I		A4(203, 0, 113, 1)
#define UP0		A4(203, 0, 113, 254)
#define ADDR_J		A4(198, 51, 100, 1)
#define UP1		A4(198, 51, 100, 254)
#define RESOLVER	A4(192, 168, 0, 53)
#define BEYOND		A4(192, 0, 2, 1)	/* past the lease's router */
#define MASK30		A4(255, 255, 255, 252)
#define MASK24		A4(255, 255, 255, 0)

/* The test's own netns, where it returns, and the five it makes. */
static int	base, ns_r, ns_a, ns_b, ns_i, ns_j;

/* A new netns, reverse path off before any device: its descriptor. */
static int
ns_new(void)
{
	int	fd, ok;

	if ((fd = e2e_ns_new()) == -1)
		return (-1);
	if (e2e_ns_enter(fd) != 0) {
		(void)close(fd);
		return (-1);
	}
	ok = net_sysctl("ipv4", "conf/all/rp_filter", "0\n", 0) == 0 &&
	    net_sysctl("ipv4", "conf/default/rp_filter", "0\n", 0) == 0;
	if (e2e_ns_enter(base) != 0 || !ok) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* A VLAN device name, id on lower. */
static int
link_vlan(const char *name, const char *lower, uint16_t id)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi;
	uint32_t		idx;
	size_t			li, data;

	if ((idx = if_nametoindex(lower)) == 0)
		return (-1);
	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(&b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	nl_attr_str(&b, IFLA_IFNAME, name);
	nl_attr(&b, IFLA_LINK, &idx, sizeof(idx));
	li = nl_nest(&b, IFLA_LINKINFO);
	nl_attr_str(&b, IFLA_INFO_KIND, "vlan");
	data = nl_nest(&b, IFLA_INFO_DATA);
	nl_attr(&b, IFLA_VLAN_ID, &id, sizeof(id));
	nl_nest_end(&b, data);
	nl_nest_end(&b, li);
	nl_msg_end(&b);
	return (e2e_rtnl(&b));
}

/* A client's end, gA or gB (on its lower lX, a VLAN in "vlan"). */
static int
client(int ns, const char *dev, const char *lower, uint16_t id,
    uint32_t addr, uint32_t gw)
{
	int	rv = -1;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	if ((lower == NULL || (e2e_link_set(lower, 1) == 0 &&
	    link_vlan(dev, lower, id) == 0)) &&
	    e2e_addr_up(dev, addr, 30) == 0 && e2e_route(0, 0, gw, 1) == 0)
		rv = 0;
	(void)e2e_ns_enter(base);
	return (rv);
}

/*
 * Wire and rule one run: "tap", the ports swmt0 and swmt1; "vlan", the
 * ports tr0.2 and tr0.3 over the lowers tr0 and trb.  0, or -1.
 */
static int
wire(int vlan)
{
	const char	*pa = vlan ? "tr0.2" : "swmt0";
	const char	*pb = vlan ? "tr0.3" : "swmt1";
	char		rest[64];
	int		rv = -1;

	if ((ns_r = ns_new()) == -1 || (ns_a = ns_new()) == -1 ||
	    (ns_b = ns_new()) == -1 || (ns_i = ns_new()) == -1 ||
	    (ns_j = ns_new()) == -1 || e2e_ns_enter(ns_r) != 0)
		return (-1);
	if (vlan) {
		if (e2e_veth("tr0", NULL, "lA", ns_a) != 0 ||
		    e2e_veth("trb", NULL, "lB", ns_b) != 0 ||
		    e2e_link_set("tr0", 1) != 0 ||
		    e2e_link_set("trb", 1) != 0 ||
		    link_vlan(pa, "tr0", 2) != 0 ||
		    link_vlan(pb, "trb", 3) != 0)
			goto out;
	} else if (e2e_veth(pa, NULL, "gA", ns_a) != 0 ||
	    e2e_veth(pb, NULL, "gB", ns_b) != 0)
		goto out;
	if (e2e_veth("up0", NULL, "iI", ns_i) != 0 ||
	    e2e_veth("up1", NULL, "iJ", ns_j) != 0 ||
	    e2e_addr_up(pa, GW_A, 30) != 0 || e2e_addr_up(pb, GW_B, 30) != 0 ||
	    e2e_addr_up("up0", UP0, 24) != 0 ||
	    e2e_addr_up("up1", UP1, 24) != 0 || e2e_link_set("lo", 1) != 0 ||
	    e2e_route(RESOLVER, 0xFFFFFFFFU, ADDR_I, 1) != 0 ||
	    e2e_route(BEYOND & MASK24, MASK24, ADDR_I, 1) != 0 ||
	    net_sysctl("ipv4", "ip_forward", "1\n", 0) != 0 ||
	    net_if_sysctl("ipv4", pa, "rp_filter", "0\n", 0) != 0 ||
	    net_if_sysctl("ipv4", pb, "rp_filter", "0\n", 0) != 0)
		goto out;
	/* The rules, then what their conntrack now has: counts, timeouts. */
	(void)snprintf(rest, sizeof(rest), "%s", vlan ? "tr0." : "swmt");
	if (net_nat_ensure(rest, vlan ? "up0" : NULL) != 0 ||
	    net_nat_lease(rest, vlan ? "up0" : NULL, 0, 0, 0, 0) != 0 ||
	    net_sysctl("netfilter", "nf_conntrack_acct", "1\n", 0) != 0 ||
	    net_sysctl("netfilter", "nf_conntrack_udp_timeout", "300\n",
	    0) != 0)
		goto out;
	if (e2e_ns_enter(base) != 0 ||
	    client(ns_a, "gA", vlan ? "lA" : NULL, 2, ADDR_A, GW_A) != 0 ||
	    client(ns_b, "gB", vlan ? "lB" : NULL, 3, ADDR_B, GW_B) != 0 ||
	    e2e_ns_enter(ns_i) != 0 || e2e_addr_up("iI", ADDR_I, 24) != 0 ||
	    e2e_addr_up("lo", RESOLVER, 32) != 0 ||
	    e2e_addr_up("lo", BEYOND, 32) != 0 ||
	    e2e_ns_enter(ns_j) != 0 ||
	    e2e_addr_up("iJ", ADDR_J, 24) != 0)
		goto out;
	rv = 0;
out:
	(void)e2e_ns_enter(base);
	return (rv);
}

static void
unwire(void)
{
	(void)close(ns_r);
	(void)close(ns_a);
	(void)close(ns_b);
	(void)close(ns_i);
	(void)close(ns_j);
}

/* A UDP socket in ns bound to addr:port (host order), or -1. */
static int
udp_bound(int ns, uint32_t addr, uint16_t port)
{
	struct sockaddr_in	sin;
	int			fd = -1, one = 1;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(addr);
	sin.sin_port = htons(port);
	if ((fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) != -1 &&
	    (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one,
	    sizeof(one)) != 0 || bind(fd, (struct sockaddr *)&sin,
	    sizeof(sin)) != 0)) {
		(void)close(fd);
		fd = -1;
	}
	(void)e2e_ns_enter(base);
	return (fd);
}

/* One datagram from ns, from its own sport, to dst:dport.  0, or -1. */
static int
udp_send(int ns, uint16_t sport, uint32_t dst, uint16_t dport)
{
	struct sockaddr_in	d;
	int			fd, rv = -1;

	if ((fd = udp_bound(ns, 0, sport)) == -1)
		return (-1);
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = htonl(dst);
	d.sin_port = htons(dport);
	if (sendto(fd, "x", 1, 0, (struct sockaddr *)&d, sizeof(d)) == 1)
		rv = 0;
	(void)close(fd);
	return (rv);
}

/* Whether a datagram waits on fd within 1 s; fd closed. */
static int
got(int fd)
{
	struct pollfd	pfd;
	int		r;

	pfd.fd = fd;
	pfd.events = POLLIN;
	r = poll(&pfd, 1, 1000);
	(void)close(fd);
	return (r == 1);
}

/*
 * A datagram from ns, from sport, to dst:dport, a receiver bound to
 * raddr on that port in rns: 1 it arrived, 0 not, -1 the receiver or the
 * sender failed.
 */
static int
arrives(int ns, uint16_t sport, uint32_t dst, uint16_t dport, int rns,
    uint32_t raddr)
{
	int	fd;

	if ((fd = udp_bound(rns, raddr, dport)) == -1)
		return (-1);
	if (udp_send(ns, sport, dst, dport) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (got(fd));
}

/*
 * n datagrams from ns with the forged source src, from source ports
 * sport, sport + 1, ... to dst:dport: n flows.  0, or -1.
 */
static int
forged(int ns, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
    int n)
{
	uint8_t			pkt[sizeof(struct iphdr) +
				    sizeof(struct udphdr)];
	struct iphdr		*ip = (struct iphdr *)pkt;
	struct udphdr		*u = (struct udphdr *)(pkt + sizeof(*ip));
	struct sockaddr_in	d;
	int			fd, i, one = 1, rv = 0;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
	(void)e2e_ns_enter(base);
	if (fd == -1 || setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &one,
	    sizeof(one)) != 0) {
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	memset(pkt, 0, sizeof(pkt));
	ip->version = 4;
	ip->ihl = 5;
	ip->tot_len = htons(sizeof(pkt));
	ip->ttl = 64;
	ip->protocol = IPPROTO_UDP;
	ip->saddr = htonl(src);
	ip->daddr = htonl(dst);
	u->dest = htons(dport);
	u->len = htons(sizeof(*u));
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = ip->daddr;
	for (i = 0; i < n && rv == 0; i++) {
		u->source = htons((uint16_t)(sport + i));
		if (sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&d,
		    sizeof(d)) != (ssize_t)sizeof(pkt))
			rv = -1;
	}
	(void)close(fd);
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
	(void)e2e_ns_enter(base);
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
	int			r, rv = -1;

	if ((r = udp_bound(ns_i, ADDR_I, dport)) == -1)
		return (-1);
	pfd.fd = r;
	pfd.events = POLLIN;
	if (udp_send(ns_a, sport, ADDR_I, dport) == 0 &&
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
	(void)e2e_ns_enter(base);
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
	if (e2e_ns_enter(ns_r) != 0)
		return (-1);
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	(void)e2e_ns_enter(base);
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

	if (e2e_ns_enter(ns_r) != 0)
		return (-1);
	rv = net_nat_lease(vlan ? "tr0." : "swmt", oif, net,
	    net != 0 ? MASK24 : 0, onet, onet != 0 ? MASK24 : 0);
	(void)e2e_ns_enter(base);
	return (rv);
}

/*
 * Run vlan (its rows named with m): the lease's rules.  Its
 * on-link subnet (I's, 203.0.113.0/24) dropped and a host past its
 * router (192.0.2.1) reached; the net VM's resolver on that subnet still
 * reached through a gateway, the resolver's hole ahead of the drop; out
 * the lease's NIC alone -- J out up1 is not, with the masquerade out any
 * device (a dev run's dom0) it is; out nowhere before a lease; a new
 * subnet dropped with the old one kept; and a launch's ensure leaves it
 * all be.
 */
static void
lease_rows(int vlan)
{
	const char	*m = vlan ? "vlan" : "tap";
	const char	*ports = vlan ? "tr0." : "swmt";
	char		name[160];
	int		ok;

	ok = lease(vlan, "up0", ADDR_I & MASK24, 0) == 0;
	(void)snprintf(name, sizeof(name), "%s: the lease's own subnet is "
	    "dropped; a host past its router is reached", m);
	CHECK(ok && arrives(ns_a, 7301, ADDR_I, 4701, ns_i, ADDR_I) == 0 &&
	    arrives(ns_a, 7302, BEYOND, 4702, ns_i, BEYOND) == 1, name);
	if (vlan) {
		ok = e2e_ns_enter(ns_r) == 0 &&
		    net_nat_dns(ports, "up0", ADDR_I) == 0 &&
		    e2e_ns_enter(base) == 0;
		(void)snprintf(name, sizeof(name), "%s: a resolver on the "
		    "lease's subnet is reached through a gateway alone", m);
		CHECK(ok &&
		    arrives(ns_a, 7303, GW_A, 53, ns_i, ADDR_I) == 1 &&
		    arrives(ns_a, 7304, ADDR_I, 53, ns_i, ADDR_I) == 0, name);
		if (e2e_ns_enter(ns_r) == 0) {
			(void)net_nat_dns(ports, "up0", 0);
			(void)e2e_ns_enter(base);
		}
	}
	(void)snprintf(name, sizeof(name), "%s: out the lease's NIC alone; "
	    "with none held (a dev run), out any device", m);
	ok = arrives(ns_a, 7305, ADDR_J, 4705, ns_j, ADDR_J) == 0 &&
	    lease(vlan, NULL, 0, 0) == 0 &&
	    arrives(ns_a, 7306, ADDR_J, 4706, ns_j, ADDR_J) == 1;
	CHECK(ok, name);
	(void)snprintf(name, sizeof(name), "%s: before a lease, out nowhere",
	    m);
	CHECK(lease(vlan, "", 0, 0) == 0 &&
	    arrives(ns_a, 7307, BEYOND, 4707, ns_i, BEYOND) == 0, name);
	(void)snprintf(name, sizeof(name), "%s: a new subnet dropped, the "
	    "old one kept till the next", m);
	CHECK(lease(vlan, "up0", ADDR_J & MASK24, ADDR_I & MASK24) == 0 &&
	    arrives(ns_a, 7308, ADDR_I, 4708, ns_i, ADDR_I) == 0 &&
	    arrives(ns_a, 7309, BEYOND, 4709, ns_i, BEYOND) == 1, name);
	ok = lease(vlan, "up0", ADDR_I & MASK24, 0) == 0 &&
	    e2e_ns_enter(ns_r) == 0 &&
	    net_nat_ensure(ports, vlan ? "up0" : NULL) == 0 &&
	    e2e_ns_enter(base) == 0;
	(void)snprintf(name, sizeof(name), "%s: a launch's ensure leaves the "
	    "lease's rules be", m);
	CHECK(ok && arrives(ns_a, 7310, ADDR_I, 4710, ns_i, ADDR_I) == 0 &&
	    arrives(ns_a, 7311, BEYOND, 4711, ns_i, BEYOND) == 1, name);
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
		CHECK(0, name);
		unwire();
		return;
	}

	/* B's entry; then its exact tuple, from A and from J. */
	ok = arrives(ns_b, 7201, ADDR_I, 4501, ns_i, ADDR_I) == 1 &&
	    ct_count(ADDR_B, 7201, &p1) >= 1 && p1 >= 1 &&
	    forged(ns_a, ADDR_B, 7201, ADDR_I, 4501, 1) == 0;
	(void)usleep(200000);
	(void)snprintf(name, sizeof(name), "%s: another's .2, sent by a "
	    "client: dropped before conntrack, its entry untouched", m);
	CHECK(ok && ct_count(ADDR_B, 7201, &p2) >= 1 && p2 == p1, name);
	ok = e2e_ns_enter(ns_j) == 0 &&
	    e2e_route(ADDR_I & MASK24, MASK24, UP1, 1) == 0 &&
	    e2e_ns_enter(base) == 0 &&
	    forged(ns_j, ADDR_B, 7201, ADDR_I, 4501, 1) == 0;
	(void)usleep(200000);
	(void)snprintf(name, sizeof(name), "%s: a client's .2, sent by a "
	    "LAN host: dropped before conntrack, its entry untouched", m);
	CHECK(ok && ct_count(ADDR_B, 7201, &p3) >= 1 && p3 == p1, name);

	/*
	 * A's ICMP errors: about its own flow, forged and real; about B's --
	 * whose flow is one more B entry and one token, in a_burst's slack.
	 */
	fd = icmp_open(ns_i);
	ok = arrives(ns_a, 7212, ADDR_I, 4512, ns_i, ADDR_I) == 1 &&
	    unreach_forged(ns_a, ADDR_A, ADDR_I, ADDR_I, 4512, ADDR_A,
	    7212) == 0;
	(void)snprintf(name, sizeof(name), "%s: a client's ICMP error quoting "
	    "its own flow reaches the peer", m);
	CHECK(icmp_got(fd, 4512) == 1 && ok, name);
	fd = icmp_open(ns_i);
	ok = unreach_real(7213, 4513) == 0;
	(void)snprintf(name, sizeof(name), "%s: a client kernel's own port "
	    "unreachable reaches the peer", m);
	CHECK(icmp_got(fd, 4513) == 1 && ok, name);
	fd = icmp_open(ns_i);
	ok = arrives(ns_b, 7211, ADDR_I, 4511, ns_i, ADDR_I) == 1 &&
	    unreach_forged(ns_a, ADDR_A, ADDR_I, ADDR_I, 4511, ADDR_B,
	    7211) == 0;
	(void)snprintf(name, sizeof(name), "%s: a client's ICMP error quoting "
	    "another's flow is dropped: the peer never sees it", m);
	CHECK(icmp_got(fd, 4511) == 0 && ok, name);

	/* The rate: 1100 new flows at once. */
	ok = forged(ns_b, ADDR_B, 20000, ADDR_I, 4600, 1100) == 0;
	(void)usleep(300000);
	c = ct_count(ADDR_B, 0, NULL);
	(void)snprintf(name, sizeof(name), "%s: a client's new flows stop "
	    "at its burst, %d (%d); another's go on", m, NET_NAT_BURST, c);
	CHECK(ok && a_burst(c) &&
	    arrives(ns_a, 7202, ADDR_I, 4502, ns_i, ADDR_I) == 1, name);

	/* The cap: 20 a second for a minute. */
	for (i = 0, ok = 1; i < 60; i++) {
		if (forged(ns_b, ADDR_B, (uint16_t)(21000 + i * 20), ADDR_I,
		    4600, 20) != 0)
			ok = 0;
		(void)sleep(1);
	}
	c = b_count(NET_NAT_CAP);
	(void)snprintf(name, sizeof(name), "%s: at its cap, %d live (%d), a "
	    "client opens nothing; another does", m, NET_NAT_CAP, c);
	CHECK(ok && c == NET_NAT_CAP &&
	    arrives(ns_b, 7203, ADDR_I, 4503, ns_i, ADDR_I) == 0 &&
	    arrives(ns_a, 7204, ADDR_I, 4504, ns_i, ADDR_I) == 1, name);
	if (vlan) {
		/* DNS through a gateway goes to the resolver. */
		ok = e2e_ns_enter(ns_r) == 0 &&
		    net_nat_dns("tr0.", "up0", RESOLVER) == 0 &&
		    e2e_ns_enter(base) == 0;
		(void)snprintf(name, sizeof(name), "%s: at its cap a "
		    "client's DNS through its gateway is dropped too; "
		    "another's reaches the resolver", m);
		CHECK(ok &&
		    arrives(ns_b, 7206, GW_B, 53, ns_i, RESOLVER) == 0 &&
		    arrives(ns_a, 7207, GW_A, 53, ns_i, RESOLVER) == 1, name);
		if (e2e_ns_enter(ns_r) == 0) {
			(void)net_nat_dns("tr0.", "up0", 0);
			(void)e2e_ns_enter(base);
		}
	}

	/* The DEL, its rate's bucket full again: a whole burst. */
	(void)sleep(16);
	ok = e2e_ns_enter(ns_r) == 0 && net_nat_ct_flush(1) == 0 &&
	    e2e_ns_enter(base) == 0 &&
	    forged(ns_b, ADDR_B, 40000, ADDR_I, 4605, NET_NAT_BURST) == 0;
	(void)usleep(300000);
	c = ct_count(ADDR_B, 0, NULL);
	(void)snprintf(name, sizeof(name), "%s: after its DEL a client's "
	    "whole burst is taken (%d): no old count holds it", m, c);
	CHECK(ok && a_burst(c), name);
	lease_rows(vlan);
	unwire();
}

int
main(void)
{
	const char	*strict = getenv("FAIL_ON_SKIP");

	if (geteuid() != 0) {
		fprintf(stderr, "  skip: not root; no netns\n");
		return (strict != NULL && strcmp(strict, "1") == 0);
	}
	if ((base = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC)) == -1) {
		fprintf(stderr, "  skip: no netns of its own\n");
		return (strict != NULL && strcmp(strict, "1") == 0);
	}
	run(0);
	run(1);
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
