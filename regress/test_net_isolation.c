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
 * test_net_isolation -- the guest network the way it really behaves, in
 * packets, not acks.  The router netns R (net_world.c) runs the actual
 * net_nat ruleset (net_nat_ensure, net_nat_lease) with two clients, an
 * uplink and a second device; we push real traffic and prove a client
 * reaches the internet (masqueraded) but not another client, not the
 * router, not a private or link-local range, and cannot spoof its source
 * -- not even from its own /30's other addresses; that an invalid packet
 * is dropped; and that nothing goes to the client block out a device
 * that is no port; that the internet opens no flow to a client, the
 * uplink open too (the drop into a port from any other link); that no
 * IPv6 is forwarded from or to a client (the backstop).  And what a
 * client reaches (net_nat_reach): full the LAN and the internet, lan the
 * LAN alone, guest the internet alone.  And on dom0's taps, byol_peers:
 * clients reach one another by their own addresses, and apart again
 * without it.
 *
 * Then the uplink closed as a router closes it (net_nat_uplink_close):
 * the internet opens nothing into the router or through it to a client,
 * and the router's and the clients' own connections still get their
 * replies.
 *
 * Twice: as dom0 runs it, the clients on taps under "swmt", the
 * masquerade out any device; and as the net VM runs it, the clients
 * on VLAN devices under "tr0." and a client's packet out the uplink
 * alone, by name, with the clients' resolver.  In the net VM's run
 * a frame untagged on the bare "tr0" crosses the open router, and opens
 * nothing once the uplink is closed.
 *
 * Each negative row stands beside a positive one of the same path, and
 * its receiver is open before anything is sent to it; a receiver or a
 * sender that failed is a failure, never a drop.  Every netns anonymous,
 * held by its descriptor; nothing is named, nothing is spawned.
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* setns */

#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_tap.h"	/* net_sysctl */
#include "lib/libsession/session.h"	/* SESSION_REACH_* */

#include "e2e.h"
#include "net_world.h"
#include "tally.h"

#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLAN		74
#define LEG_VLAN	40		/* the vlan run's rows */

#define RESOLVER	A4(192, 168, 0, 53)
#define RESOLVER2	A4(172, 16, 0, 53)
#define FAR		A4(100, 64, 0, 100)	/* the block, out up1 */
#define BLOCK		A4(100, 64, 0, 0)
#define BLOCK_MASK	A4(255, 192, 0, 0)	/* 100.64.0.0/10 */
#define BARE_R		A4(10, 99, 0, 1)
#define BARE_A		A4(10, 99, 0, 2)
/* The internet: hosts past I and past J, never on R's own links. */
#define PEER		A4(192, 0, 2, 1)
#define PEER_J		A4(198, 18, 0, 1)
#define DG_SPORT	4444
#define DG_PORT		4445
#define V6_PORT		4446

/*
 * IPv6 (the backstop's rows), in 2001:db8::/32: A's /64 on its port, I's
 * on up0.  A routes all IPv6 via R, I routes A's /64 via R.
 */
static const uint8_t	v6_a[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0x0a,
			    [15] = 2 };
static const uint8_t	v6_ra[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0x0a,
			    [15] = 1 };
static const uint8_t	v6_i[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0x01,
			    [15] = 1 };
static const uint8_t	v6_ri[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0x01,
			    [15] = 0xfe };

/*
 * The hosts I holds, routed to it by R: one in each private and
 * link-local range (the first NLAN), and the resolvers'.
 */
static const uint32_t	held[] = {
	A4(10, 0, 0, 1), A4(172, 16, 0, 1), A4(192, 168, 0, 1),
	A4(169, 254, 0, 1), RESOLVER, RESOLVER2, PEER
};
#define NLAN		4

/* Each ICMP message's own payload, so no reply of another is read. */
static uint32_t	tok;

static void
home(void)
{
	(void)e2e_ns_enter(e2e_ns_base());
}

/*
 * Whether an echo request from ns, from src (0: the kernel's pick), to dst
 * is answered within 1 s; -1.
 */
static int
reach_from(int ns, uint32_t src, uint32_t dst)
{
	int	fd, r = -1;

	if (e2e_ns_enter(ns) != 0) {
		home();
		return (-1);
	}
	tok++;
	if ((fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC,
	    IPPROTO_ICMP)) != -1 && e2e_icmp_send(8, src, dst, tok) == 0)
		r = e2e_icmp_wait(fd, 0, dst, tok, 1000);
	if (fd != -1)
		(void)close(fd);
	home();
	return (r);
}

/* reach_from, from the kernel's pick. */
static int
reach(int ns, uint32_t dst)
{
	return (reach_from(ns, 0, dst));
}

/* An ICMP message of type from ns to PEER: 1 it arrived, 0 not, -1. */
static int
icmp_arrives(int ns, uint8_t type)
{
	int	fd = -1, sent = -1, r;

	tok++;
	if (e2e_ns_enter(nw_i) == 0 && (fd = socket(AF_INET, SOCK_RAW |
	    SOCK_CLOEXEC, IPPROTO_ICMP)) != -1 && e2e_ns_enter(ns) == 0)
		sent = e2e_icmp_send(type, 0, PEER, tok);
	home();
	if (fd == -1 || sent != 0) {
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	r = e2e_icmp_wait(fd, type, 0, tok, 1000);
	(void)close(fd);
	return (r);
}

/*
 * A datagram from ns with the source src, from sport, to dst:dport, a
 * receiver bound to raddr (0: any) on that port in rns: 1 it arrived
 * within 1 s, 0 not, -1 the receiver or the sender failed.  A fresh
 * source port a row, so no conntrack entry of another row is reused.
 */
static int
at(int ns, uint32_t src, uint32_t dst, uint16_t dport, uint16_t sport,
    int rns, uint32_t raddr)
{
	int	fd = -1, r;

	if (e2e_ns_enter(rns) == 0)
		fd = e2e_udp_bound(raddr, dport);
	home();
	if (fd == -1)
		return (-1);
	if (nw_forged(ns, src, sport, dst, dport, 1) != 0) {
		(void)close(fd);
		return (-1);
	}
	r = e2e_readable(fd, 1000);
	(void)close(fd);
	return (r);
}

/* A datagram from src to dst in rns: as at(). */
static int
dg(int ns, uint32_t src, uint32_t dst, int rns)
{
	return (at(ns, src, dst, DG_PORT, DG_SPORT, rns, 0));
}

/* A route in ns to dst/mask via gw, added or deleted: 0, or -1. */
static int
route(int ns, uint32_t dst, uint32_t mask, uint32_t gw, int add)
{
	int	rv = -1;

	if (e2e_ns_enter(ns) == 0)
		rv = e2e_route(dst, mask, gw, add);
	home();
	return (rv);
}

/*
 * The rules in R as a launch sets them, peer as byol_peers says: 0, or
 * -1.
 */
static int
ensure_peer(const char *ports, const char *oif, int peer)
{
	int	rv = -1;

	if (e2e_ns_enter(nw_r) == 0 && net_nat_ensure(ports, oif, peer) ==
	    0 &&
	    net_nat_lease(ports, oif, 0, 0, 0, 0, NULL) == 0)
		rv = 0;
	home();
	return (rv);
}

static int
ensure(const char *ports, const char *oif)
{
	return (ensure_peer(ports, oif, 0));
}

/*
 * What the client of plan index reaches (net_nat_reach), in R, a peer or
 * not: 0, or -1.
 */
static int
set_reach_peer(uint32_t index, uint32_t r, int peer)
{
	int	rv = -1;

	if (e2e_ns_enter(nw_r) == 0 && net_nat_reach(index, r, peer) == 0)
		rv = 0;
	home();
	return (rv);
}

static int
set_reach(uint32_t index, uint32_t r)
{
	return (set_reach_peer(index, r, 0));
}

/* The lease's subnet net/mask (0: none), in R: 0, or -1. */
static int
lease(const char *ports, const char *oif, uint32_t net, uint32_t mask)
{
	int	rv = -1;

	if (e2e_ns_enter(nw_r) == 0 && net_nat_lease(ports, oif, net, mask,
	    0, 0, NULL) == 0)
		rv = 0;
	home();
	return (rv);
}

/* How many of the NLAN private and link-local hosts ns reaches; -1. */
static int
lan_reached(int ns)
{
	size_t	i;
	int	n = 0, r;

	for (i = 0; i < NLAN; i++) {
		if ((r = reach(ns, held[i])) == -1)
			return (-1);
		n += r;
	}
	return (n);
}

/*
 * What a client reaches: b, the second client, full reaches each LAN range
 * and the internet while a, guest, reaches no LAN; b lan the LAN and not the
 * internet; the lease's subnet, here the internet host's /24, a guest's LAN
 * too and a lan client's; b guest again reaches no LAN -- its address out of
 * both sets.
 */
static void
reach_rows(const char *m, const char *ports, const char *oif)
{
	int	a, b, c, d;

	a = set_reach(1, SESSION_REACH_FULL);
	b = lan_reached(nw_b);
	c = reach(nw_b, PEER);
	d = lan_reached(nw_a);
	if (!tally_check(a == 0 && b == NLAN && c == 1 && d == 0 &&
	    reach(nw_a, PEER) == 1, "%s: full: a client reaches each LAN "
	    "range and the internet; a guest beside it still no LAN", m))
		tally_detail("set %d, b's LAN %d, b's internet %d, a's LAN %d",
		    a, b, c, d);
	a = set_reach(1, SESSION_REACH_LAN);
	b = lan_reached(nw_b);
	c = reach(nw_b, PEER);
	if (!tally_check(a == 0 && b == NLAN && c == 0 &&
	    reach(nw_a, PEER) == 1, "%s: lan: a client reaches each LAN "
	    "range, not the internet", m))
		tally_detail("set %d, b's LAN %d, b's internet %d", a, b, c);
	/*
	 * Out any device (dom0 not PID 1, byol): J's subnet, public, read
	 * from R's own address, is the LAN -- the lan client reaches it, the
	 * guest does not.
	 */
	if (oif == NULL)
		tally_check(reach(nw_b, ADDR_J) == 1 && reach(nw_a, ADDR_J) == 0,
		    "%s: lan: the host's own public subnet, read from its "
		    "address, reached; a guest's dropped", m);
	a = lease(ports, oif, ADDR_I & MASK24, MASK24);
	b = reach(nw_a, ADDR_I);
	c = reach(nw_b, ADDR_I);
	d = lease(ports, oif, 0, 0);
	if (!tally_check(a == 0 && b == 0 && c == 1 && d == 0,
	    "%s: the lease's subnet: a guest's LAN, dropped; a lan client's, "
	    "reached", m))
		tally_detail("lease %d, a %d, b %d, back %d", a, b, c, d);
	a = set_reach(1, SESSION_REACH_GUEST);
	b = lan_reached(nw_b);
	c = reach(nw_b, PEER);
	if (!tally_check(a == 0 && b == 0 && c == 1, "%s: guest again: no "
	    "LAN, the internet", m))
		tally_detail("set %d, b's LAN %d, b's internet %d", a, b, c);
}

/*
 * A datagram from A to B's own address, on a plain socket: 1 when B got
 * it from A's own address, unmasqueraded; 0 not, or from another; -1.
 */
static int
peer_src(void)
{
	struct sockaddr_in	sin, from;
	socklen_t		flen = sizeof(from);
	char			buf[8];
	int			rx = -1, s = -1, r = -1;

	if (e2e_ns_enter(nw_b) == 0)
		rx = e2e_udp_bound(ADDR_B, 7201);
	if (rx != -1 && e2e_ns_enter(nw_a) == 0)
		s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	home();
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(ADDR_B);
	sin.sin_port = htons(7201);
	if (rx != -1 && s != -1 && sendto(s, "p", 1, 0,
	    (struct sockaddr *)&sin, sizeof(sin)) == 1) {
		r = 0;
		if (e2e_readable(rx, 1000) && recvfrom(rx, buf, sizeof(buf), 0,
		    (struct sockaddr *)&from, &flen) == 1 &&
		    from.sin_addr.s_addr == htonl(ADDR_A))
			r = 1;
	}
	if (rx != -1)
		(void)close(rx);
	if (s != -1)
		(void)close(s);
	return (r);
}

/*
 * byol_peers (net_nat_ensure's peer), as a byol monitor runs it: a
 * client reaches another by its own address, and the other sees that
 * address; the router still out of reach; a lan client, whose nowan
 * jump comes last, a peer too; and off again, the clients apart.
 */
static void
peer_rows(const char *m, const char *ports, const char *oif)
{
	int	a, b, c;

	a = ensure_peer(ports, oif, 1) | set_reach_peer(0, SESSION_REACH_GUEST,
	    1) | set_reach_peer(1, SESSION_REACH_GUEST, 1);
	b = reach(nw_a, ADDR_B);
	c = reach(nw_b, ADDR_A);
	if (!tally_check(a == 0 && b == 1 && c == 1, "%s: peers: a client "
	    "reaches another by its own address, both ways", m))
		tally_detail("ensure %d, a to b %d, b to a %d", a, b, c);
	tally_check(peer_src() == 1,
	    "%s: peers: the other sees the client's own address", m);
	tally_check(reach(nw_a, GW_A) == 0 && reach(nw_a, GW_B) == 0,
	    "%s: peers: the router is still out of reach", m);
	a = set_reach_peer(1, SESSION_REACH_LAN, 1);
	b = reach(nw_b, ADDR_A);
	c = set_reach_peer(1, SESSION_REACH_GUEST, 1);
	tally_check(a == 0 && b == 1 && c == 0,
	    "%s: peers: a lan client reaches a peer too", m);
	a = set_reach(1, SESSION_REACH_GUEST);
	b = reach(nw_a, ADDR_B);
	c = reach(nw_b, ADDR_A);
	if (!tally_check(a == 0 && b == 0 && c == 0, "%s: peers: one no peer "
	    "(a disposable) reaches none, and none reaches it", m))
		tally_detail("set %d, a to b %d, b to a %d", a, b, c);
	(void)set_reach(0, SESSION_REACH_GUEST);
	tally_check(ensure(ports, oif) == 0 && reach(nw_a, ADDR_B) == 0,
	    "%s: peers off: a client cannot reach another again", m);
}

/* The ports' DNS to addr (0: none) out oif, in R: 0, or -1. */
static int
dns(const char *ports, const char *oif, uint32_t addr)
{
	int	rv = -1;

	if (e2e_ns_enter(nw_r) == 0)
		rv = net_nat_dns(ports, oif, addr);
	home();
	return (rv);
}

/*
 * A question from A to its gateway's 53 on a connected socket, the
 * resolver in I sending it back whence it came: 1 when the answer came
 * back from the gateway's 53 -- the one a connected socket takes -- 0
 * not, -1.
 */
static int
ask(void)
{
	struct sockaddr_in	sin, from;
	socklen_t		flen = sizeof(from);
	char			buf[64];
	ssize_t			n;
	int			rx = -1, s = -1, r = -1;

	if (e2e_ns_enter(nw_i) == 0 &&
	    (rx = e2e_udp_bound(RESOLVER, 53)) != -1 &&
	    e2e_ns_enter(nw_a) == 0)
		s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	home();
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(GW_A);
	sin.sin_port = htons(53);
	if (rx == -1 || s == -1 ||
	    connect(s, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    send(s, "q", 1, 0) != 1)
		goto out;
	r = 0;
	if (!e2e_readable(rx, 2000) || (n = recvfrom(rx, buf, sizeof(buf), 0,
	    (struct sockaddr *)&from, &flen)) <= 0)
		goto out;
	if (sendto(rx, buf, (size_t)n, 0, (struct sockaddr *)&from,
	    flen) != n) {
		r = -1;
		goto out;
	}
	if (e2e_readable(s, 2000) && recv(s, buf, sizeof(buf), 0) > 0)
		r = 1;
out:
	if (rx != -1)
		(void)close(rx);
	if (s != -1)
		(void)close(s);
	return (r);
}

/* A TCP connection from A to its gateway's 53, taken by I's resolver. */
static int
tcp(void)
{
	struct sockaddr_in	sin;
	int			l = -1, c = -1, r, made = 'E';

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(RESOLVER);
	sin.sin_port = htons(53);
	if (e2e_ns_enter(nw_i) == 0 && (l = socket(AF_INET, SOCK_STREAM |
	    SOCK_CLOEXEC, 0)) != -1 && (bind(l, (struct sockaddr *)&sin,
	    sizeof(sin)) != 0 || listen(l, 1) != 0)) {
		(void)close(l);
		l = -1;
	}
	if (l != -1 && e2e_ns_enter(nw_a) == 0)
		made = e2e_connect(GW_A, 53, 2000);
	home();
	if (l == -1)
		return (-1);
	r = made == 'C' && e2e_readable(l, 2000) &&
	    (c = accept(l, NULL, NULL)) != -1;
	if (c != -1)
		(void)close(c);
	(void)close(l);
	return (made == 'E' ? -1 : r);
}

/* An address added in ns, there already as good as added: 0, or -1. */
static int
addr(int ns, const char *dev, uint32_t a, uint8_t prefix)
{
	int	rv = -1;

	if (e2e_ns_enter(ns) == 0)
		rv = e2e_addr_add(dev, a, prefix) == 0 || errno == EEXIST ?
		    0 : -1;
	home();
	return (rv);
}

/* A route added in ns, there already as good as added: 0, or -1. */
static int
route_in(int ns, uint32_t dst, uint32_t mask, uint32_t gw)
{
	return (route(ns, dst, mask, gw, 1) == 0 || errno == EEXIST ? 0 : -1);
}

/*
 * The net VM's bare trunk device, "tr0" itself, is no port: a frame that
 * comes up it untagged, from outside the block, to the internet host,
 * which routes it back.  1 the echo came back, 0 not, -1 the wiring or
 * its undoing failed -- A's route left would carry the rows after it on
 * the bare trunk.
 */
static int
bare(void)
{
	int	r;

	if (addr(nw_r, "tr0", BARE_R, 30) != 0 ||
	    addr(nw_a, "lA", BARE_A, 30) != 0 ||
	    route_in(nw_i, BARE_R & MASK30, MASK30, UP0) != 0 ||
	    route(nw_a, ADDR_I, 0xFFFFFFFFU, BARE_R, 1) != 0)
		return (-1);
	r = reach(nw_a, ADDR_I);
	if (route(nw_a, ADDR_I, 0xFFFFFFFFU, BARE_R, 0) != 0)
		return (-1);
	return (r);
}

/*
 * IPv6 on dev in ns, its address a/64: DAD off and IPv6 cycled first, so
 * the link-local neighbour discovery speaks from is never tentative.
 */
static int
v6_dev(int ns, const char *dev, const uint8_t *a)
{
	int	rv = -1;

	if (e2e_ns_enter(ns) == 0 &&
	    net_sysctl("ipv6", "conf/all/accept_dad", "0\n", 0) == 0 &&
	    net_if_sysctl("ipv6", dev, "accept_dad", "0\n", 0) == 0 &&
	    net_if_sysctl("ipv6", dev, "disable_ipv6", "1\n", 0) == 0 &&
	    net_if_sysctl("ipv6", dev, "disable_ipv6", "0\n", 0) == 0 &&
	    e2e_addr6_add(dev, a, 64) == 0)
		rv = 0;
	home();
	return (rv);
}

/* IPv6 between A and I through R, forwarding on, no rule: 0, or -1. */
static int
wire6(int vlan)
{
	int	ok;

	if (v6_dev(nw_a, "gA", v6_a) != 0 ||
	    v6_dev(nw_r, vlan ? "tr0.2" : "swmt0", v6_ra) != 0 ||
	    v6_dev(nw_r, "up0", v6_ri) != 0 || v6_dev(nw_i, "iI", v6_i) != 0)
		return (-1);
	ok = e2e_ns_enter(nw_r) == 0 &&
	    net_sysctl("ipv6", "conf/all/forwarding", "1\n", 0) == 0 &&
	    e2e_ns_enter(nw_a) == 0 && e2e_route6(NULL, 0, v6_ra) == 0 &&
	    e2e_ns_enter(nw_i) == 0 && e2e_route6(v6_a, 64, v6_ri) == 0;
	home();
	return (ok ? 0 : -1);
}

/*
 * An IPv6 datagram from ns, from sport, to dst, a receiver bound to dst
 * in rns: 1 it arrived within 1 s, 0 not, -1 the receiver or the sender
 * failed.
 */
static int
at6(int ns, uint16_t sport, const uint8_t *dst, int rns)
{
	int	fd = -1, sent = -1, r;

	if (e2e_ns_enter(rns) == 0 &&
	    (fd = e2e_udp6_bound(dst, V6_PORT)) != -1 &&
	    e2e_ns_enter(ns) == 0)
		sent = e2e_udp6_send(dst, V6_PORT, sport);
	home();
	if (fd == -1 || sent != 0) {
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	r = e2e_readable(fd, 1000);
	(void)close(fd);
	return (r);
}

/*
 * The extras of this suite's world: I holds a host of each private and
 * link-local range, the resolvers' and PEER, the internet, each routed to
 * it by R; J holds PEER_J, routed to it by R.  I has NO route back to the
 * client block, so a client gets a reply only when its source was
 * masqueraded.  J holds an address of the block that R routes to it, as a
 * released port's would be by default.  And IPv6 between A and I
 * (wire6).
 */
static int
wire(int vlan)
{
	size_t	i;
	int	ok;

	if (nw_wire(vlan) != 0 || wire6(vlan) != 0)
		return (-1);
	for (i = 0, ok = 1; ok && i < sizeof(held) / sizeof(held[0]); i++)
		ok = addr(nw_i, "iI", held[i], 32) == 0 &&
		    route(nw_r, held[i], 0xFFFFFFFFU, ADDR_I, 1) == 0;
	if (!ok || e2e_ns_enter(nw_j) != 0 ||
	    e2e_addr_up("lo", FAR, 32) != 0 ||
	    e2e_addr_up("lo", PEER_J, 32) != 0) {
		home();
		return (-1);
	}
	home();
	return (route(nw_r, FAR, 0xFFFFFFFFU, ADDR_J, 1) != 0 ||
	    route(nw_r, PEER_J, 0xFFFFFFFFU, ADDR_J, 1) != 0 ? -1 : 0);
}

/*
 * The clients' resolver, as the net VM runs it: net_nat_dns for the
 * ports, out the uplink oif.  A client's DNS to any tag's gateway goes to
 * the resolver -- UDP and TCP, the answer from the gateway -- and nothing
 * else does: not the resolver's 53 direct, not the gateway's 54, not a
 * client's 53, not from the LAN, not out another device; a change drops
 * the old flow at once; none empties it.
 */
static void
dns_rows(const char *ports, const char *oif)
{
	int	a, b, c, ok;

	ok = dns(ports, oif, RESOLVER) == 0;
	tally_check(ok && at(nw_a, ADDR_A, GW_A, 53, 7101, nw_i,
	    RESOLVER) == 1,
	    "vlan: a client's DNS to its gateway reaches the resolver");
	tally_check(ok && ask() == 1,
	    "vlan: its answer comes back, from the gateway's 53");
	tally_check(ok && tcp() == 1,
	    "vlan: TCP to the gateway's 53 reaches the resolver");
	tally_check(ok && at(nw_a, ADDR_A, GW_B, 53, 7102, nw_i,
	    RESOLVER) == 1,
	    "vlan: another tag's gateway's 53 is the same resolver");
	tally_check(ok && at(nw_a, ADDR_A, RESOLVER, 53, 7103, nw_i,
	    RESOLVER) == 0,
	    "vlan: the resolver's 53 direct is dropped (RFC 1918)");
	tally_check(ok && at(nw_a, ADDR_A, GW_A, 54, 7104, nw_i,
	    RESOLVER) == 0,
	    "vlan: the gateway's 54 goes nowhere: 53 alone");
	tally_check(ok && at(nw_a, ADDR_A, ADDR_B, 53, 7105, nw_i,
	    RESOLVER) == 0,
	    "vlan: another client's 53 is not the resolver, and dropped");
	tally_check(ok && at(nw_a, ADDR_A, ADDR_I, 53, 7106, nw_i,
	    ADDR_I) == 1,
	    "vlan: an address outside the block ending .1: not the resolver");
	/* From the second network, routing the block via the router. */
	a = route(nw_j, BLOCK, BLOCK_MASK, UP1, 1) == 0;
	b = at(nw_j, ADDR_A, GW_A, 53, 7107, nw_i, RESOLVER) == 0;
	c = route(nw_j, BLOCK, BLOCK_MASK, UP1, 0) == 0;
	tally_check(ok && a && b && c,
	    "vlan: from the LAN, a gateway's 53 is not the resolver");
	/* A resolver out another device than the uplink: none reached. */
	tally_check(dns(ports, oif, ADDR_J) == 0 && at(nw_a, ADDR_A, GW_A,
	    53, 7108, nw_j, ADDR_J) == 0,
	    "vlan: a resolver out another device is not reached");
	/*
	 * A change: the old flow (the same source port) is dropped at once,
	 * a new one reaches the new resolver.
	 */
	a = dns(ports, oif, RESOLVER) == 0 &&
	    at(nw_a, ADDR_A, GW_A, 53, 7109, nw_i, RESOLVER) == 1;
	b = dns(ports, oif, RESOLVER2) == 0 &&
	    at(nw_a, ADDR_A, GW_A, 53, 7109, nw_i, RESOLVER) == 0;
	c = at(nw_a, ADDR_A, GW_A, 53, 7110, nw_i, RESOLVER2) == 1;
	if (!tally_check(a && b && c, "vlan: a new resolver: the old flow "
	    "dropped, the new one reached"))
		tally_detail("old %d, stale %d, new %d", a, b, c);
	tally_check(dns(ports, oif, 0) == 0 && at(nw_a, ADDR_A, GW_A, 53,
	    7111, nw_i, RESOLVER2) == 0,
	    "vlan: no resolver: a gateway's 53 goes nowhere");
}

/* One run: the tap's (dom0's) or the vlan's (the net VM's). */
static void
run(int vlan)
{
	const char	*m = vlan ? "vlan" : "tap";
	const char	*ports = vlan ? "tr0." : "swmt";
	const char	*oif = vlan ? "up0" : NULL;
	size_t		 i;
	int		 a, b, c, d, bare_open = 0, n;

	if (wire(vlan) != 0) {
		tally_fail("%s: cannot wire the netns (errno %d)", m, errno);
		n = vlan ? LEG_VLAN - 1 : PLAN - 1;
		tally_skip_note(n, "no wire to test");
		nw_unwire();
		exit(tally_done());
	}
	/*
	 * The IPv6 backstop: with no rule R forwards IPv6 both ways between
	 * a client and the internet; with the rules, neither way.
	 */
	a = at6(nw_a, 7201, v6_i, nw_i);
	b = at6(nw_i, 7202, v6_a, nw_a);
	if (!tally_check(a == 1 && b == 1, "%s: no rules: IPv6 is forwarded "
	    "from and to a client", m))
		tally_detail("out %d, in %d (1 arrived, 0 not, -1 broken)",
		    a, b);
	tally_check(ensure(ports, oif) == 0, "%s: the ruleset applies", m);
	tally_check(at6(nw_a, 7203, v6_i, nw_i) == 0,
	    "%s: a client's IPv6 is dropped, not forwarded", m);
	tally_check(at6(nw_i, 7204, v6_a, nw_a) == 0,
	    "%s: IPv6 to a client is dropped, not forwarded", m);
	tally_check(reach(nw_a, PEER) == 1,
	    "%s: a client reaches the internet, masqueraded", m);
	tally_check(reach(nw_a, ADDR_B) == 0,
	    "%s: a client cannot reach another client", m);
	tally_check(reach(nw_a, GW_A) == 0,
	    "%s: a client cannot reach the router", m);
	tally_check(dg(nw_a, ADDR_A, PEER, nw_i) == 1,
	    "%s: a client's own datagram reaches the internet", m);
	/* Outside the block, and a .2: only the block's rule drops it. */
	tally_check(dg(nw_a, A4(198, 51, 100, 2), PEER, nw_i) == 0,
	    "%s: a datagram from outside the block is dropped", m);
	tally_check(dg(nw_a, A4(100, 64, 0, 0), PEER, nw_i) == 0,
	    "%s: a datagram from the /30's .0 is dropped: .2 alone", m);
	/*
	 * An echo reply no request asked for: conntrack keeps no entry for
	 * it, so it is invalid -- and with no entry, no masquerade either.
	 */
	a = icmp_arrives(nw_a, 0);
	b = icmp_arrives(nw_a, 8);
	if (!tally_check(a == 0 && b == 1, "%s: an invalid echo reply is "
	    "dropped; a request arrives", m))
		tally_detail("reply %d, request %d (1 arrived, 0 not, -1 "
		    "broken)", a, b);
	for (i = 0, a = 1; i < NLAN; i++)
		a = a && reach(nw_r, held[i]) == 1;
	tally_check(a, "%s: the router reaches each private and link-local "
	    "range", m);
	for (i = 0, a = 1; i < NLAN; i++) {
		if ((b = reach(nw_a, held[i])) != 0) {
			a = 0;
			tally_detail("%s: %u.%u.%u.%u: %d", m, held[i] >> 24,
			    held[i] >> 16 & 255, held[i] >> 8 & 255,
			    held[i] & 255, b);
		}
	}
	tally_check(a, "%s: a client reaches no private or link-local range",
	    m);
	reach_rows(m, ports, oif);
	if (!vlan)
		peer_rows(m, ports, oif);
	/*
	 * The second device, the second network routing the block back:
	 * dom0 masquerades out any device, so a client reaches it; the net
	 * VM sends a client's packet out its uplink alone.
	 */
	a = route(nw_j, BLOCK, BLOCK_MASK, UP1, 1) == 0;
	b = reach(nw_r, ADDR_J) == 1;
	c = reach(nw_a, PEER_J);
	d = route(nw_j, BLOCK, BLOCK_MASK, UP1, 0) == 0;
	if (!vlan)
		tally_check(a && b && c == 1 && d, "%s: no uplink named: a "
		    "client reaches up1 (not done)", m);
	else
		tally_check(a && b && c == 0 && d, "%s: a client's packet "
		    "goes out the uplink alone", m);

	if (vlan)
		dns_rows(ports, oif);
	else
		tally_check(at(nw_a, ADDR_A, GW_A, 53, 7001, nw_i,
		    RESOLVER) == 0, "%s: dom0 sends no client's DNS on: its "
		    "gateway's 53 is dropped", m);

	/*
	 * The uplink closed (net_nat_uplink_close), as a router closes it
	 * before it takes an address.  The internet host routes the client
	 * block via the router, the way a LAN host could.  Open, it reaches
	 * the router -- the close's own control -- and still no client:
	 * net_nat_ensure's forward chain drops a flow into a port from any
	 * other link.
	 */
	tally_check(route(nw_i, BLOCK, BLOCK_MASK, UP0, 1) == 0 &&
	    reach(nw_i, UP0) == 1 && reach_from(nw_i, PEER, ADDR_A) == 0,
	    "%s: open uplink: the internet reaches the router, no client", m);
	/*
	 * An address of the block routed out a device that is no port: the
	 * router's own datagram reaches it, nothing is forwarded to it.
	 */
	tally_check(dg(nw_r, UP1, FAR, nw_j) == 1 &&
	    dg(nw_i, ADDR_I, FAR, nw_j) == 0,
	    "%s: nothing goes to the client block out a device no port", m);
	if (vlan) {
		bare_open = bare() == 1;
		tally_check(bare_open, "%s: open uplink: the bare trunk "
		    "crosses the router", m);
	}
	a = -1;
	if (e2e_ns_enter(nw_r) == 0)
		a = net_nat_uplink_close(ports);
	home();
	tally_check(a == 0, "%s: the uplink closes", m);
	tally_check(reach(nw_i, UP0) == 0,
	    "%s: closed uplink: the internet opens nothing to the router", m);
	tally_check(reach(nw_r, ADDR_I) == 1,
	    "%s: closed uplink: the router's own connection gets its reply",
	    m);
	tally_check(reach_from(nw_i, PEER, ADDR_A) == 0,
	    "%s: closed uplink: the internet reaches no client", m);
	tally_check(reach(nw_a, PEER) == 1,
	    "%s: closed uplink: a client still reaches the internet", m);
	/* A launch re-runs net_nat_ensure, which flushes its own chains. */
	tally_check(ensure(ports, oif) == 0 && reach(nw_i, UP0) == 0,
	    "%s: closed uplink: re-applying the rules leaves it closed", m);
	if (vlan)
		tally_check(bare_open && bare() == 0, "%s: closed uplink: the "
		    "bare trunk opens nothing", m);
	nw_unwire();
}

int
main(void)
{
	tally_plan(PLAN);
	if (geteuid() != 0)
		tally_skip("needs root for network namespaces");
	if (e2e_ns_base() == -1)
		tally_skip("no netns of its own");
	tok = (uint32_t)getpid() << 16;
	run(0);
	run(1);
	return (tally_done());
}
