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
 * net_dhcp -- the dom0's DHCPv4 client.  See net_dhcp.h for the shape:
 * the root monitor applies, an exec'd, unprivileged engine parses.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* the agent's build defines it (net VM, 3a) */
#endif

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/session_caps.h"

#include <limits.h>
#include <string.h>

#ifdef NET_DHCP_BUILT

#include "lib/libsession/net_nl.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/session_uid.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if_arp.h>
#include <net/route.h>
#include <netinet/in.h>

#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_link.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/seccomp.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * The engine's identity: one below the session floor, so it is no
 * session's uid and no user's (session_uid.h).  Nothing else runs as it.
 */
#define NET_DHCP_UID		(SESSION_UID_FLOOR - 1U)
_Static_assert(NET_DHCP_UID != NET_TRUNK_UID,
    "the DHCP engine and the trunk run as two uids");
#define NET_DHCP_GID		(SESSION_UID_FLOOR - 1U)

/* Where the exec'd engine finds its two sockets. */
#define ENGINE_FD_PKT		3
#define ENGINE_FD_MON		4

/* How the engine ends; the monitor logs it by these. */
#define ENGINE_EXIT_MONITOR	0	/* the monitor hung up */
#define ENGINE_EXIT_SETUP	2	/* bad argv, or the sandbox failed */
#define ENGINE_EXIT_NIC		3	/* its NIC is gone */
#define ENGINE_EXIT_EXEC	5	/* the exec of the engine failed */

/* The engine's CPU priority: the lowest. */
#define ENGINE_NICE		19

/* BOOTP (RFC 951) fixed fields, as offsets from the start of the message. */
#define BOOTP_OP		0
#define BOOTP_HTYPE		1
#define BOOTP_HLEN		2
#define BOOTP_XID		4
#define BOOTP_FLAGS		10
#define BOOTP_BROADCAST		0x8000	/* the reply broadcast (RFC 2131) */
#define BOOTP_CIADDR		12
#define BOOTP_YIADDR		16
#define BOOTP_CHADDR		28
#define BOOTP_SNAME		44
#define BOOTP_SNAME_LEN		64
#define BOOTP_COOKIE		236
#define BOOTP_OPTIONS		240
#define BOOTP_MIN		300	/* RFC 1542: pad a request to this */
#define BOOTREQUEST		1
#define BOOTREPLY		2

/* The options the engine sends or reads (RFC 2132). */
#define OPT_PAD			0
#define OPT_MASK		1
#define OPT_ROUTER		3
#define OPT_DNS			6
#define OPT_NTP			42
#define OPT_REQIP		50
#define OPT_LEASE		51
#define OPT_TYPE		53
#define OPT_SERVER		54
#define OPT_PARAMS		55
#define OPT_MAXSIZE		57
#define OPT_T1			58
#define OPT_T2			59
#define OPT_CLIENTID		61
#define OPT_END			255

#define IP_HDR			20
#define IP_VHL			0x45	/* version 4, a 20-byte header */
#define DHCP_TTL		64
#define IP_FRAG			0x3fff	/* MF and the fragment offset */
#define UDP_HDR			8
#define PORT_SERVER		67
#define PORT_CLIENT		68
#define CLIENTID_LEN		(1 + ETH_ALEN)	/* htype, then the MAC */

static const uint8_t	cookie[4] = { 99, 130, 83, 99 };

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = v >> 8;
	p[1] = v & 0xff;
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = (v >> 16) & 0xff;
	p[2] = (v >> 8) & 0xff;
	p[3] = v & 0xff;
}

static uint16_t
get16(const uint8_t *p)
{
	return ((uint16_t)(p[0] << 8 | p[1]));
}

static uint32_t
get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	    (uint32_t)p[2] << 8 | p[3]);
}

/* The Internet checksum of p[0..len), carried on from `sum`. */
static uint16_t
cksum(const uint8_t *p, size_t len, uint32_t sum)
{
	while (len > 1) {
		sum += get16(p);
		p += 2;
		len -= 2;
	}
	if (len == 1)
		sum += (uint32_t)p[0] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ((uint16_t)~sum);
}

/* The UDP pseudo-header sum (RFC 768): addresses in network order. */
static uint32_t
pseudo_sum(uint32_t src, uint32_t dst, uint16_t ulen)
{
	uint8_t		ph[12];
	uint32_t	sum = 0;
	int		i;

	memcpy(ph, &src, 4);
	memcpy(ph + 4, &dst, 4);
	ph[8] = 0;
	ph[9] = IPPROTO_UDP;
	put16(ph + 10, ulen);
	for (i = 0; i < 12; i += 2)
		sum += get16(ph + i);
	return (sum);
}

/* Append one option with a value of `len` bytes. */
static uint8_t *
opt_put(uint8_t *o, uint8_t code, const void *v, uint8_t len)
{
	*o++ = code;
	*o++ = len;
	memcpy(o, v, len);
	return (o + len);
}

size_t
net_dhcp_build(uint8_t *buf, size_t len, const struct net_dhcp_req *rq)
{
	static const uint8_t	params[] = { OPT_MASK, OPT_ROUTER, OPT_DNS,
				    OPT_NTP, OPT_LEASE, OPT_SERVER, OPT_T1, OPT_T2 };
	uint8_t			*ip = buf, *udp = buf + IP_HDR;
	uint8_t			*bp = udp + UDP_HDR, *o;
	uint8_t			 type, cid[CLIENTID_LEN], maxsize[2];
	uint32_t		 dst = INADDR_BROADCAST;
	uint16_t		 sum;
	size_t			 tot = IP_HDR + UDP_HDR + BOOTP_MIN;

	if (len < tot || (rq->type != NET_DHCP_DISCOVER &&
	    rq->type != NET_DHCP_REQUEST))
		return (0);
	memset(buf, 0, tot);

	bp[BOOTP_OP] = BOOTREQUEST;
	bp[BOOTP_HTYPE] = ARPHRD_ETHER;
	bp[BOOTP_HLEN] = ETH_ALEN;
	put32(bp + BOOTP_XID, rq->xid);
	/*
	 * With no address yet, the reply asked broadcast: an ipvlan (the net
	 * VM's Wi-Fi uplink) takes a frame by its address, and one unicast to
	 * an address it has not got goes to the card, not to it.
	 */
	if (rq->ciaddr == 0)
		put16(bp + BOOTP_FLAGS, BOOTP_BROADCAST);
	memcpy(bp + BOOTP_CIADDR, &rq->ciaddr, 4);
	memcpy(bp + BOOTP_CHADDR, rq->mac, ETH_ALEN);
	if (rq->sname != NULL)
		(void)strlcpy((char *)bp + BOOTP_SNAME, rq->sname,
		    BOOTP_SNAME_LEN);
	memcpy(bp + BOOTP_COOKIE, cookie, sizeof(cookie));

	/* 38 bytes at most: well inside the 60 the minimum message leaves. */
	type = (uint8_t)rq->type;
	cid[0] = ARPHRD_ETHER;
	memcpy(cid + 1, rq->mac, ETH_ALEN);
	put16(maxsize, NET_DHCP_PKT_MAX);
	o = bp + BOOTP_OPTIONS;
	o = opt_put(o, OPT_TYPE, &type, 1);
	o = opt_put(o, OPT_CLIENTID, cid, sizeof(cid));
	if (rq->reqip != 0)
		o = opt_put(o, OPT_REQIP, &rq->reqip, 4);
	if (rq->server != 0)
		o = opt_put(o, OPT_SERVER, &rq->server, 4);
	o = opt_put(o, OPT_PARAMS, params, sizeof(params));
	o = opt_put(o, OPT_MAXSIZE, maxsize, sizeof(maxsize));
	*o = OPT_END;

	put16(udp, PORT_CLIENT);
	put16(udp + 2, PORT_SERVER);
	put16(udp + 4, UDP_HDR + BOOTP_MIN);
	sum = cksum(udp, UDP_HDR + BOOTP_MIN,
	    pseudo_sum(rq->ciaddr, dst, UDP_HDR + BOOTP_MIN));
	put16(udp + 6, sum == 0 ? 0xffff : sum);

	ip[0] = IP_VHL;
	put16(ip + 2, (uint16_t)tot);
	ip[8] = DHCP_TTL;
	ip[9] = IPPROTO_UDP;
	memcpy(ip + 12, &rq->ciaddr, 4);
	memcpy(ip + 16, &dst, 4);
	put16(ip + 10, cksum(ip, IP_HDR, 0));
	return (tot);
}

/*
 * The options the reply is read for, each to one bit of `seen`: a second
 * copy of one makes the reply ambiguous, and it is refused.
 */
static int
opt_bit(uint8_t code)
{
	switch (code) {
	case OPT_TYPE:
		return (0);
	case OPT_MASK:
		return (1);
	case OPT_ROUTER:
		return (2);
	case OPT_DNS:
		return (3);
	case OPT_LEASE:
		return (4);
	case OPT_SERVER:
		return (5);
	case OPT_T1:
		return (6);
	case OPT_T2:
		return (7);
	case OPT_NTP:
		return (8);
	default:
		return (-1);
	}
}

/*
 * An option's list of addresses, olen bytes at v: the first max into a,
 * *n how many.  -1: malformed.
 */
static int
addrs_decode(const uint8_t *v, size_t olen, uint32_t *a, size_t max,
    uint32_t *n)
{
	size_t	k;

	if (olen == 0 || olen % 4 != 0)
		return (-1);
	for (k = 0; k < olen / 4 && k < max; k++)
		memcpy(&a[k], v + 4 * k, 4);
	*n = (uint32_t)k;
	return (0);
}

static int	addr_unicast(uint32_t);

/* Whether a's n addresses are unicast and the rest of its max zero. */
static int
addrs_valid(const uint32_t *a, uint32_t n, size_t max)
{
	size_t	i;

	if (n > max)
		return (0);
	for (i = 0; i < max; i++)
		if (i < n ? !addr_unicast(ntohl(a[i])) : a[i] != 0)
			return (0);
	return (1);
}

/* The unicast ones of from's n addresses into to, *nto how many. */
static void
addrs_keep(const uint32_t *from, uint32_t n, size_t max, uint32_t *to,
    uint32_t *nto)
{
	uint32_t	i;

	for (i = 0; i < n && i < max; i++)
		if (addr_unicast(ntohl(from[i])))
			to[(*nto)++] = from[i];
}

/* Decode one option the reply is read for.  -1: a malformed value. */
static int
opt_decode(uint8_t code, const uint8_t *v, size_t olen,
    struct net_dhcp_reply *rp)
{
	switch (code) {
	case OPT_TYPE:
		if (olen != 1)
			return (-1);
		rp->type = v[0];
		return (0);
	case OPT_ROUTER:
		if (olen == 0 || olen % 4 != 0)
			return (-1);
		memcpy(&rp->router, v, 4);
		return (0);
	case OPT_DNS:
		return (addrs_decode(v, olen, rp->dns, NET_DHCP_DNS_MAX,
		    &rp->ndns));
	case OPT_NTP:
		return (addrs_decode(v, olen, rp->ntp, NET_DHCP_NTP_MAX,
		    &rp->nntp));
	}
	if (olen != 4)
		return (-1);
	if (code == OPT_MASK)
		memcpy(&rp->mask, v, 4);
	else if (code == OPT_SERVER)
		memcpy(&rp->server, v, 4);
	else if (code == OPT_LEASE)
		rp->lease = get32(v);
	else if (code == OPT_T1)
		rp->t1 = get32(v);
	else
		rp->t2 = get32(v);
	return (0);
}

int
net_dhcp_parse(const uint8_t *pkt, size_t len, int csum_ready,
    uint32_t xid, const uint8_t mac[6], struct net_dhcp_reply *rp)
{
	const uint8_t	*udp, *bp;
	uint32_t	 src, dst, seen = 0;
	size_t		 ihl, tot, ulen, blen, i, olen;
	int		 bit;

	memset(rp, 0, sizeof(*rp));

	/* IPv4, no fragment, UDP, a good header checksum. */
	if (len < IP_HDR || (pkt[0] >> 4) != 4)
		return (-1);
	ihl = (size_t)(pkt[0] & 0x0f) * 4;
	tot = get16(pkt + 2);
	if (ihl < IP_HDR || tot < ihl + UDP_HDR || tot > len)
		return (-1);
	if ((get16(pkt + 6) & IP_FRAG) != 0 || pkt[9] != IPPROTO_UDP)
		return (-1);
	if (cksum(pkt, ihl, 0) != 0)
		return (-1);

	/* From the server port to ours, a length inside the datagram. */
	udp = pkt + ihl;
	ulen = get16(udp + 4);
	if (get16(udp) != PORT_SERVER || get16(udp + 2) != PORT_CLIENT ||
	    ulen < UDP_HDR || ulen > tot - ihl)
		return (-1);
	if (csum_ready && get16(udp + 6) != 0) {
		memcpy(&src, pkt + 12, 4);
		memcpy(&dst, pkt + 16, 4);
		if (cksum(udp, ulen, pseudo_sum(src, dst, (uint16_t)ulen)) != 0)
			return (-1);
	}

	/* A reply to this transaction, for this NIC. */
	bp = udp + UDP_HDR;
	blen = ulen - UDP_HDR;
	if (blen < BOOTP_OPTIONS || bp[BOOTP_OP] != BOOTREPLY ||
	    bp[BOOTP_HTYPE] != ARPHRD_ETHER || bp[BOOTP_HLEN] != ETH_ALEN ||
	    get32(bp + BOOTP_XID) != xid ||
	    memcmp(bp + BOOTP_CHADDR, mac, ETH_ALEN) != 0 ||
	    memcmp(bp + BOOTP_COOKIE, cookie, sizeof(cookie)) != 0)
		return (-1);
	memcpy(&rp->yiaddr, bp + BOOTP_YIADDR, 4);

	/*
	 * The options.  Every length is checked against the message before
	 * a byte of the value is read, and the list must close with END
	 * inside the message.  Overload (52) is not followed: sname and file
	 * are never parsed.
	 */
	for (i = BOOTP_OPTIONS; ; ) {
		if (i >= blen)
			return (-1);		/* no END */
		if (bp[i] == OPT_END)
			break;
		if (bp[i] == OPT_PAD) {
			i++;
			continue;
		}
		if (i + 1 >= blen)
			return (-1);		/* a code with no length */
		olen = bp[i + 1];
		if (olen > blen - i - 2)
			return (-1);		/* a value past the message */
		if ((bit = opt_bit(bp[i])) >= 0) {
			if (seen & (1U << bit))
				return (-1);
			seen |= 1U << bit;
			if (opt_decode(bp[i], bp + i + 2, olen, rp) != 0)
				return (-1);
		}
		i += 2 + olen;
	}

	/* RFC 2131: an OFFER and an ACK name the server and the lease. */
	switch (rp->type) {
	case NET_DHCP_OFFER:
	case NET_DHCP_ACK:
		if (rp->yiaddr == 0 || rp->server == 0 || rp->lease == 0)
			return (-1);
		return (0);
	case NET_DHCP_NAK:
		return (rp->server == 0 ? -1 : 0);
	default:
		return (-1);
	}
}

/* The shortest lease the engine keeps: shorter is renewed that often. */
#define LEASE_MIN		4

void
net_dhcp_timers(const struct net_dhcp_reply *rp, uint32_t *lease,
    uint32_t *t1, uint32_t *t2)
{
	uint32_t	l;

	l = rp->lease > INT32_MAX ? INT32_MAX : rp->lease;
	if (l < LEASE_MIN)
		l = LEASE_MIN;
	*t1 = rp->t1 > 0 && rp->t1 < l ? rp->t1 : l / 2;
	*t2 = rp->t2 > *t1 && rp->t2 < l ? rp->t2 : l / 8 * 7;
	if (*t2 <= *t1)
		*t2 = *t1 + (l - *t1) / 2;
	*lease = l;
}

/* A unicast host address: not 0/8, loopback, multicast, class E. */
static int
addr_unicast(uint32_t h)
{
	return ((h >> 24) != 0 && (h >> 24) != 127 && (h >> 28) < 14);
}

/* The prefix length of a mask already known to be contiguous. */
static int
mask_bits(uint32_t m)
{
	int	n;

	for (n = 0; m != 0; m <<= 1)
		n++;
	return (n);
}

int
net_dhcp_lease_valid(const struct net_dhcp_lease *l)
{
	uint32_t	a, m, r, inv, both;

	/* A lease has no xid: one would make each renewal look new. */
	if (l->magic != NET_DHCP_MAGIC || l->op != NET_DHCP_OP_BOUND ||
	    l->xid != 0)
		return (0);
	a = ntohl(l->addr);
	m = ntohl(l->mask);
	r = ntohl(l->router);
	inv = ~m;

	/* A contiguous mask, /8 to /30. */
	if ((inv & (inv + 1)) != 0 || m < 0xff000000U || inv < 3)
		return (0);
	/* A host in its subnet: not the network or the broadcast address. */
	if (!addr_unicast(a) || (a & inv) == 0 || (a & inv) == inv)
		return (0);
	/*
	 * No overlap with the guest block the taps are carved from: a subnet
	 * over it would take the guests' routes (net_tap.h).
	 */
	both = m & NET_TAP_BLOCK_MASK;
	if ((a & both) == (NET_TAP_BASE & both))
		return (0);
	/* The router, if any: another host on the same subnet. */
	if (r != 0 && (!addr_unicast(r) || (r & m) != (a & m) || r == a ||
	    (r & inv) == 0 || (r & inv) == inv))
		return (0);
	return (addrs_valid(l->dns, l->ndns, NET_DHCP_DNS_MAX) &&
	    addrs_valid(l->ntp, l->nntp, NET_DHCP_NTP_MAX));
}

int
net_dhcp_resolv_format(const struct net_dhcp_lease *l, char *buf,
    size_t len)
{
	char		a[INET_ADDRSTRLEN];
	size_t		off;
	uint32_t	i;
	int		r;

	r = snprintf(buf, len, "# written by the dom0 DHCP client\n");
	if (r < 0 || (size_t)r >= len)
		return (-1);
	off = (size_t)r;
	for (i = 0; l != NULL && i < l->ndns && i < NET_DHCP_DNS_MAX; i++) {
		if (inet_ntop(AF_INET, &l->dns[i], a, sizeof(a)) == NULL)
			return (-1);
		r = snprintf(buf + off, len - off, "nameserver %s\n", a);
		if (r < 0 || (size_t)r >= len - off)
			return (-1);
		off += (size_t)r;
	}
	return (0);
}

/* ------------------------------------------------------------------ */
/* The engine: exec'd, unprivileged, speaks DHCP on a packet socket    */
/* ------------------------------------------------------------------ */

/*
 * REBOOTING: the link came up again with an address held, which
 * the engine asks for again (RFC 2131 4.3.2, INIT-REBOOT).
 */
enum { S_INIT, S_SELECTING, S_REQUESTING, S_BOUND, S_RENEWING, S_REBINDING,
    S_REBOOTING };

/* A renewal's retransmit bounds, in seconds; the rest is net_dhcp.h's. */
#define ENGINE_RETRY_MIN	2
#define ENGINE_RETRY_MAX	60

/* The transaction id step: an odd constant (Knuth's), so ids cycle 2^32. */
#define XID_STEP		2654435761U

struct engine {
	int			pkt, mon, ifindex;
	uint8_t			mac[ETH_ALEN];
	uint32_t		seed, count, xid;
	uint32_t		jit;			/* engine_jitter's */
	int			state, tries, backoff;
	uint32_t		addr;
	struct net_dhcp_reply	offer;
	long long		next, t1, t2, expiry;	/* ms */
	long long		disc;			/* the last DISCOVER */
	/*
	 * The last LINK_UP read and the last reply taken, -1 before one:
	 * what a send was decided on, as a test build traces it.
	 */
	long long		link_at, rx_at;
};

/* engine.disc before the first DISCOVER: none to space the next from. */
#define DISC_NONE		LLONG_MIN

/*
 * CLOCK_BOOTTIME: it runs on through a suspend, so a lease that ran out
 * while the box slept is known to have run out.
 */
static long long
engine_now(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_BOOTTIME, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* A fresh transaction id: the start-up seed walked by an odd step. */
static void
engine_xid(struct engine *e)
{
	e->xid = e->seed + ++e->count * XID_STEP;
}

/*
 * A wait before a send, randomized by -NET_DHCP_JITTER..+NET_DHCP_JITTER ms
 * (RFC 2131 4.1), so clients a power cut started together do not ask in
 * step.  xorshift32 from a start-up seed of its own: no secret.
 */
static long long
engine_jitter(struct engine *e)
{
	uint32_t	x = e->jit;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	e->jit = x;
	return ((long long)(x % (2 * NET_DHCP_JITTER + 1)) - NET_DHCP_JITTER);
}

/* The next retransmit, secs from now, randomized (RFC 2131 4.1): each. */
static void
engine_wait(struct engine *e, long long now, int secs)
{
	e->next = now + (long long)secs * 1000 + engine_jitter(e);
}

/*
 * Broadcast one request.  The socket is SOCK_RAW and bound to the NIC,
 * so the engine writes the Ethernet header and sends with no address: the
 * kernel can send it nowhere but the bound NIC (and seccomp allows no
 * other send).  A NIC gone ends the engine.
 */
static void
engine_send(struct engine *e, long long now, int type, uint32_t ciaddr,
    uint32_t reqip, uint32_t server)
{
	struct net_dhcp_req	rq;
#ifdef NET_DHCP_TRACE
	char			trace[BOOTP_SNAME_LEN];
#endif
	uint8_t			frame[ETH_HLEN + NET_DHCP_PKT_MAX];
	size_t			n;

	memset(&rq, 0, sizeof(rq));
	rq.type = type;
	rq.xid = e->xid;
	memcpy(rq.mac, e->mac, ETH_ALEN);
	rq.ciaddr = ciaddr;
	rq.reqip = reqip;
	rq.server = server;
#ifdef NET_DHCP_TRACE
	/*
	 * The decision, on the engine's clock, in sname: now, the plan that
	 * fired (e->next, not yet moved), the LINK_UP and the reply it was
	 * made on.  A test reads it in the server's log (test_dhcp_link).
	 */
	(void)snprintf(trace, sizeof(trace), "t %lld %lld %lld %lld", now,
	    e->next, e->link_at, e->rx_at);
	rq.sname = trace;
#endif
	if ((n = net_dhcp_build(frame + ETH_HLEN, NET_DHCP_PKT_MAX, &rq)) == 0)
		_exit(ENGINE_EXIT_SETUP);
	memset(frame, 0xff, ETH_ALEN);
	memcpy(frame + ETH_ALEN, e->mac, ETH_ALEN);
	put16(frame + 2 * ETH_ALEN, ETH_P_IP);
	if (send(e->pkt, frame, ETH_HLEN + n, 0) < 0 &&
	    (errno == ENETDOWN || errno == ENXIO || errno == ENODEV))
		_exit(ENGINE_EXIT_NIC);
}

/* Tell the monitor.  A monitor gone ends the engine. */
static void
engine_tell(struct engine *e, const struct net_dhcp_lease *l)
{
	if (send(e->mon, l, sizeof(*l), 0) != (ssize_t)sizeof(*l))
		_exit(ENGINE_EXIT_MONITOR);
}

/* An exchange (REQUESTING, one xid) starts or ends: the monitor told. */
static void
engine_exchange(struct engine *e, uint32_t op)
{
	struct net_dhcp_lease	l;

	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = op;
	l.xid = e->xid;
	engine_tell(e, &l);
}

/* REQUESTING left with no lease, whatever the path: END. */
static void
engine_leave(struct engine *e)
{
	if (e->state == S_REQUESTING)
		engine_exchange(e, NET_DHCP_OP_END);
}

static void
engine_lose(struct engine *e, long long now)
{
	struct net_dhcp_lease	l;

	engine_leave(e);
	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_LOST;
	engine_tell(e, &l);
	e->addr = 0;
	e->state = S_INIT;
	e->next = now;
}

/*
 * An ACK: hand the lease over and set the renewal clocks.  A name server
 * that is no unicast host is dropped here, alone: one bad entry costs
 * that entry, not the lease.  Everything else the monitor judges.
 */
static void
engine_bind(struct engine *e, const struct net_dhcp_reply *rp, long long now)
{
	struct net_dhcp_lease	l;
	uint32_t		lease, t1, t2;

	if (rp->mask == 0)
		return;		/* no mask, no subnet: not a usable lease */
	net_dhcp_timers(rp, &lease, &t1, &t2);

	memset(&l, 0, sizeof(l));
	l.magic = NET_DHCP_MAGIC;
	l.op = NET_DHCP_OP_BOUND;
	l.addr = rp->yiaddr;
	l.mask = rp->mask;
	l.router = rp->router;
	addrs_keep(rp->dns, rp->ndns, NET_DHCP_DNS_MAX, l.dns, &l.ndns);
	addrs_keep(rp->ntp, rp->nntp, NET_DHCP_NTP_MAX, l.ntp, &l.nntp);
	engine_tell(e, &l);

	e->addr = rp->yiaddr;
	e->state = S_BOUND;
	e->t1 = now + (long long)t1 * 1000;
	e->t2 = now + (long long)t2 * 1000;
	e->expiry = now + (long long)lease * 1000;
	e->next = e->t1;
}

/* The next renewal send: half the time left, within the retry bounds. */
static long long
engine_retry(long long now, long long until)
{
	long long	half = (until - now) / 2;

	if (half < ENGINE_RETRY_MIN * 1000)
		half = ENGINE_RETRY_MIN * 1000;
	if (half > ENGINE_RETRY_MAX * 1000)
		half = ENGINE_RETRY_MAX * 1000;
	return (now + half < until ? now + half : until);
}

/*
 * A held address never outlives its lease, in any state: at expiry it is
 * lost (and engine_run waits no longer than that).  Silence to an
 * INIT-REBOOT keeps the address and looks for a server (4.4.2): a switch
 * port may forward nothing for 30 s after link up.
 */
static void
engine_timeout(struct engine *e, long long now)
{
	if (e->addr != 0 && now >= e->expiry) {
		engine_lose(e, now);
		return;
	}
	switch (e->state) {
	case S_INIT:
		engine_xid(e);
		e->backoff = NET_DHCP_BACKOFF_MIN;
		e->state = S_SELECTING;
		engine_send(e, now, NET_DHCP_DISCOVER, 0, 0, 0);
		e->disc = now;
		engine_wait(e, now, e->backoff);
		break;
	case S_SELECTING:
		/*
		 * No server: ask again, for as long as the engine runs,
		 * at most the cap apart, so one that becomes reachable (a
		 * switch port out of spanning tree, a server started late)
		 * is found within the cap.  An address held stays until a
		 * NAK, a new lease or its expiry.
		 */
		if (e->backoff < NET_DHCP_BACKOFF_MAX)
			e->backoff *= 2;
		engine_send(e, now, NET_DHCP_DISCOVER, 0, 0, 0);
		e->disc = now;
		engine_wait(e, now, e->backoff);
		break;
	case S_REQUESTING:
		if (e->tries++ >= NET_DHCP_REQUEST_TRIES) {
			engine_leave(e);
			e->state = S_INIT;
			e->next = now;
			break;
		}
		engine_send(e, now, NET_DHCP_REQUEST, 0, e->offer.yiaddr,
		    e->offer.server);
		engine_wait(e, now, NET_DHCP_BACKOFF_MIN);
		break;
	case S_REBOOTING:
		if (e->tries++ >= NET_DHCP_REBOOT_TRIES) {
			e->state = S_INIT;
			e->next = now;
			break;
		}
		engine_send(e, now, NET_DHCP_REQUEST, 0, e->addr, 0);
		engine_wait(e, now, NET_DHCP_BACKOFF_MIN);
		break;
	case S_BOUND:
		engine_xid(e);
		e->state = S_RENEWING;
		/* FALLTHROUGH */
	case S_RENEWING:
		if (now >= e->t2)
			e->state = S_REBINDING;
		/* FALLTHROUGH */
	case S_REBINDING:
		/*
		 * The engine has no address of its own to unicast from, so a
		 * renewal is broadcast with ciaddr set: the REBINDING form,
		 * which every server answers.
		 */
		engine_send(e, now, NET_DHCP_REQUEST, e->addr, 0, 0);
		e->next = engine_retry(now, e->state == S_RENEWING ? e->t2 :
		    e->expiry);
		break;
	}
}

/*
 * The link has carrier: the first time, or up again.  An address
 * held, in any state: ask for it again, INIT-REBOOT, the timers kept.
 * None: DISCOVER, from S_INIT, the backoff from its start, at once --
 * but not sooner than NET_DHCP_BACKOFF_MIN after the last, so a flap
 * cannot storm.  None sent yet: at once, whatever the clock reads (the
 * net VM's CLOCK_BOOTTIME is about 1 s at its first LINK_UP).
 */
static void
engine_link(struct engine *e, long long now)
{
	long long	soon;

	engine_leave(e);
	if (e->addr != 0) {
		engine_xid(e);
		e->state = S_REBOOTING;
		e->tries = 0;
		e->next = now;
		return;
	}
	e->state = S_INIT;
	soon = e->disc == DISC_NONE ? now :
	    e->disc + NET_DHCP_BACKOFF_MIN * 1000;
	if (soon < e->next)
		e->next = soon;
}

/*
 * The monitor's socket is readable: LINK_UP, one byte, is the one record
 * it sends.  0 taken, or nothing there yet; -1 for anything else -- EOF,
 * an empty or a longer record, another byte: the engine ends.
 */
static int
engine_monitor(struct engine *e)
{
	struct msghdr	msg;
	struct iovec	iov;
	uint8_t		b[2];
	ssize_t		n;

	memset(&msg, 0, sizeof(msg));
	iov.iov_base = b;
	iov.iov_len = sizeof(b);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if ((n = recvmsg(e->mon, &msg, MSG_DONTWAIT)) < 0)
		return (errno == EAGAIN || errno == EINTR ? 0 : -1);
	if (n != 1 || b[0] != NET_DHCP_LINK_UP ||
	    (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0)
		return (-1);
	e->link_at = engine_now();
	engine_link(e, e->link_at);
	return (0);
}

/*
 * One frame off the socket, and whether its UDP checksum is filled in:
 * under checksum offload a packet from this host, a veth or a virtio
 * peer arrives with it still to compute, and the kernel says so in the
 * PACKET_AUXDATA it attaches (a wire cannot set that).  -1: nothing to
 * parse.  The NIC gone ends the engine.
 */
static ssize_t
engine_recv(struct engine *e, uint8_t *buf, size_t len, int *csum_ready)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(struct tpacket_auxdata))];
	}			 cbuf;
	struct tpacket_auxdata	 aux;
	struct cmsghdr		*c;
	struct msghdr		 msg;
	struct iovec		 iov;
	ssize_t			 n;

	memset(&msg, 0, sizeof(msg));
	iov.iov_base = buf;
	iov.iov_len = len;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = &cbuf;
	msg.msg_controllen = sizeof(cbuf);
	if ((n = recvmsg(e->pkt, &msg, MSG_TRUNC)) < 0) {
		if (errno == EINTR || errno == EAGAIN)
			return (-1);
		_exit(ENGINE_EXIT_NIC);
	}
	if ((size_t)n > len || (msg.msg_flags & MSG_CTRUNC))
		return (-1);	/* truncated: not a reply we asked for */
	*csum_ready = 1;
	for (c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
		if (c->cmsg_level != SOL_PACKET ||
		    c->cmsg_type != PACKET_AUXDATA ||
		    c->cmsg_len < CMSG_LEN(sizeof(aux)))
			continue;
		memcpy(&aux, CMSG_DATA(c), sizeof(aux));
		if (aux.tp_status & TP_STATUS_CSUMNOTREADY)
			*csum_ready = 0;
	}
	return (n);
}

static void
engine_packet(struct engine *e, const uint8_t *frame, size_t n,
    int csum_ready, long long now)
{
	struct net_dhcp_reply	rp;

	if (n < ETH_HLEN || get16(frame + 2 * ETH_ALEN) != ETH_P_IP ||
	    net_dhcp_parse(frame + ETH_HLEN, n - ETH_HLEN, csum_ready, e->xid,
	    e->mac, &rp) != 0)
		return;
	e->rx_at = now;
	switch (e->state) {
	case S_SELECTING:
		if (rp.type != NET_DHCP_OFFER)
			return;
		e->offer = rp;
		engine_exchange(e, NET_DHCP_OP_OFFER);
		e->state = S_REQUESTING;
		e->tries = 0;
		e->next = now;
		break;
	case S_REQUESTING:
		if (rp.server != e->offer.server)
			return;
		if (rp.type == NET_DHCP_ACK)
			engine_bind(e, &rp, now);
		else if (rp.type == NET_DHCP_NAK) {
			engine_leave(e);
			e->state = S_INIT;
			engine_wait(e, now, NET_DHCP_BACKOFF_MIN);
		}
		break;
	case S_REBOOTING:
		/*
		 * Any server may answer (a new LAN's NAK, a failover
		 * partner's ACK): the xid is the match.  An ACK for another
		 * address is none that 4.3.2 allows.
		 */
		if (rp.type == NET_DHCP_ACK && rp.yiaddr == e->addr)
			engine_bind(e, &rp, now);
		else if (rp.type == NET_DHCP_NAK)
			engine_lose(e, now);
		break;
	case S_RENEWING:
	case S_REBINDING:
		if (rp.type == NET_DHCP_ACK)
			engine_bind(e, &rp, now);
		else if (rp.type == NET_DHCP_NAK)
			engine_lose(e, now);
		break;
	default:
		break;
	}
}

/*
 * The engine's whole syscall surface once it runs: receive on either
 * socket, send with no address (to the monitor, or out the bound NIC and
 * nowhere else), poll, the clock (vDSO, with a syscall fallback), and
 * exit.  No open, no socket, no exec, no signal to anyone.
 */
static const struct seccomp_rule	engine_rules[] = {
	SECCOMP_ALLOW(SYS_recvmsg),
	SECCOMP_ALLOW_ARG(SYS_sendto, 4, 0),	/* dest_addr NULL */
#ifdef SYS_poll
	SECCOMP_ALLOW(SYS_poll),
#endif
	SECCOMP_ALLOW(SYS_ppoll),
	SECCOMP_ALLOW(SYS_clock_gettime),
	SECCOMP_ALLOW(SYS_restart_syscall),
	SECCOMP_ALLOW(SYS_rt_sigreturn),
	SECCOMP_ALLOW(SYS_exit),
	SECCOMP_ALLOW(SYS_exit_group),
};

static void __attribute__((noreturn))
engine_run(const uint8_t mac[ETH_ALEN], int ifindex, pid_t parent)
{
	struct engine		e;
	struct sigaction	sa;
	struct stat		st;
	struct pollfd		pfd[2];
	/*
	 * RLIMIT_NOFILE 5: no new descriptor could be numbered past 4, and
	 * poll(2) takes at most 5; the two sockets are 3 and 4.
	 */
	struct rlimit		zero = { 0, 0 }, fds = { 5, 5 };
	uint8_t			frame[ETH_HLEN + NET_DHCP_PKT_MAX];
	long long		now, wait;
	ssize_t			n;
	int			ready;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	if (sigaction(SIGPIPE, &sa, NULL) != 0)
		_exit(ENGINE_EXIT_SETUP);
	if (fstat(ENGINE_FD_PKT, &st) != 0 || !S_ISSOCK(st.st_mode) ||
	    fstat(ENGINE_FD_MON, &st) != 0 || !S_ISSOCK(st.st_mode))
		_exit(ENGINE_EXIT_SETUP);

	memset(&e, 0, sizeof(e));
	e.pkt = ENGINE_FD_PKT;
	e.mon = ENGINE_FD_MON;
	e.ifindex = ifindex;
	memcpy(e.mac, mac, ETH_ALEN);
	if (getentropy(&e.seed, sizeof(e.seed)) != 0 ||
	    getentropy(&e.jit, sizeof(e.jit)) != 0)
		_exit(ENGINE_EXIT_SETUP);
	if (e.jit == 0)
		e.jit = 1;	/* xorshift's one fixed point */
	e.disc = DISC_NONE;
	e.link_at = e.rx_at = -1;

	/*
	 * Lowest priority: a spinning engine does not starve the desktop.
	 * An empty network namespace: nothing new reaches the host's (the
	 * packet socket stays on the NIC it was bound to).  Then the
	 * engine's own uid, no groups, no way back up.  The death signal
	 * after the identity change, which clears it.
	 */
	if (setpriority(PRIO_PROCESS, 0, ENGINE_NICE) != 0 ||
	    unshare(CLONE_NEWNET | CLONE_NEWIPC) != 0 ||
	    session_caps_setid(NET_DHCP_UID, NET_DHCP_GID) != 0 ||
	    getuid() != NET_DHCP_UID || geteuid() != NET_DHCP_UID ||
	    getgid() != NET_DHCP_GID || getegid() != NET_DHCP_GID ||
	    prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 ||
	    getppid() != parent)
		_exit(ENGINE_EXIT_SETUP);
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    setrlimit(RLIMIT_NOFILE, &fds) != 0 ||
	    setrlimit(RLIMIT_NPROC, &zero) != 0 ||
	    setrlimit(RLIMIT_FSIZE, &zero) != 0 ||
	    seccomp_install_rules(engine_rules, (int)(sizeof(engine_rules) /
	    sizeof(engine_rules[0])), SECCOMP_RET_KILL_PROCESS) != 0)
		_exit(ENGINE_EXIT_SETUP);

	/*
	 * Nothing goes out before the monitor says the link has carrier
	 * (LINK_UP, at the start or at its edge): a DISCOVER into a link
	 * still negotiating is lost, and the next waits a backoff.
	 */
	e.state = S_INIT;
	e.next = LLONG_MAX;
	for (;;) {
		now = engine_now();
		if (now >= e.next)
			engine_timeout(&e, now);
		/* A held address: no wait, from any path, past its expiry. */
		if (e.addr != 0 && e.next > e.expiry)
			e.next = e.expiry;
		wait = e.next - now;
		if (wait < 0)
			wait = 0;
		if (wait > INT_MAX)
			wait = INT_MAX;
		pfd[0].fd = e.pkt;
		pfd[0].events = POLLIN;
		pfd[1].fd = e.mon;
		pfd[1].events = POLLIN;
		if (poll(pfd, 2, (int)wait) < 0) {
			if (errno == EINTR)
				continue;
			_exit(ENGINE_EXIT_SETUP);
		}
		/* The monitor writes LINK_UP alone: anything else ends it. */
		if (pfd[1].revents != 0 && engine_monitor(&e) != 0)
			_exit(ENGINE_EXIT_MONITOR);
		if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL))
			_exit(ENGINE_EXIT_NIC);
		if (!(pfd[0].revents & POLLIN))
			continue;
		if ((n = engine_recv(&e, frame, sizeof(frame), &ready)) >= 0)
			engine_packet(&e, frame, (size_t)n, ready,
			    engine_now());
	}
}

/* Parse "aa:bb:cc:dd:ee:ff".  -1 unless exactly that. */
static int
mac_parse(const char *s, uint8_t mac[ETH_ALEN])
{
	unsigned int	b[ETH_ALEN];
	int		i, end = 0;

	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%n", &b[0], &b[1], &b[2],
	    &b[3], &b[4], &b[5], &end) != ETH_ALEN || s[end] != '\0' ||
	    strlen(s) != 3 * ETH_ALEN - 1)
		return (-1);
	for (i = 0; i < ETH_ALEN; i++)
		mac[i] = (uint8_t)b[i];
	return (0);
}

/* A decimal in [1, max].  -1 otherwise. */
static long
num_parse(const char *s, long max)
{
	char	*ep;
	long	 v;

	errno = 0;
	v = strtol(s, &ep, 10);
	if (s[0] == '\0' || *ep != '\0' || errno != 0 || v < 1 || v > max)
		return (-1);
	return (v);
}

void
net_dhcp_engine_main(int argc, char *argv[])
{
	uint8_t	mac[ETH_ALEN];
	long	ifindex, parent;

	if (argc < 2 || strcmp(argv[1], NET_DHCP_ENGINE_ARG) != 0)
		return;
	if (argc != 5 || (ifindex = num_parse(argv[2], INT_MAX)) < 0 ||
	    mac_parse(argv[3], mac) != 0 ||
	    (parent = num_parse(argv[4], INT_MAX)) < 0)
		_exit(ENGINE_EXIT_SETUP);
	engine_run(mac, (int)ifindex, (pid_t)parent);
}

/*
 * In the forked child: the packet socket on 3, the monitor's socket on 4,
 * /dev/null on 0-2, nothing else, no signal blocked -- then exec this very
 * binary as the engine.  A fresh image: nothing of the root monitor's
 * memory (its stack, its heap, what key derivation left there) comes
 * along, and the layout is randomized anew.
 */
static void __attribute__((noreturn))
engine_exec(int pkt, int mon, const uint8_t mac[ETH_ALEN], int ifindex,
    pid_t parent)
{
	char		 a_if[16], a_mac[3 * ETH_ALEN], a_pp[16];
	char		*av[6], *envp[1] = { NULL };
	sigset_t	 none;
	int		 hp, hm, nul, i;

	if ((hp = fcntl(pkt, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (hm = fcntl(mon, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (nul = open("/dev/null", O_RDWR | O_CLOEXEC)) < 0)
		_exit(ENGINE_EXIT_EXEC);
	for (i = 0; i <= 2; i++)
		if (dup2(nul, i) != i)
			_exit(ENGINE_EXIT_EXEC);
	/* dup2 clears close-on-exec on the copy: these two go across. */
	if (dup2(hp, ENGINE_FD_PKT) != ENGINE_FD_PKT ||
	    dup2(hm, ENGINE_FD_MON) != ENGINE_FD_MON)
		_exit(ENGINE_EXIT_EXEC);
	closefrom(ENGINE_FD_MON + 1);
	sigemptyset(&none);
	(void)sigprocmask(SIG_SETMASK, &none, NULL);

	(void)snprintf(a_if, sizeof(a_if), "%d", ifindex);
	(void)snprintf(a_mac, sizeof(a_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	(void)snprintf(a_pp, sizeof(a_pp), "%d", (int)parent);
	av[0] = (char *)"swm-dhcp";
	av[1] = (char *)NET_DHCP_ENGINE_ARG;
	av[2] = a_if;
	av[3] = a_mac;
	av[4] = a_pp;
	av[5] = NULL;
	/* No environment: none of PID 1's reaches a root process pre-drop. */
	execve("/proc/self/exe", av, envp);
	_exit(ENGINE_EXIT_EXEC);
}

/* ------------------------------------------------------------------ */
/* The monitor: picks the NIC, starts the engine, applies what it says */
/* ------------------------------------------------------------------ */

int
net_dhcp_carrier(const char *ifname)
{
	struct nl_link	l;

	if (nl_link_get(ifname, 0, &l) != 0 || (l.flags & IFF_UP) == 0)
		return (-1);	/* no carrier to read on a link that is down */
	return (l.carrier);
}

long
net_dhcp_ups(const char *ifname)
{
	struct nl_link	l;

	if (nl_link_get(ifname, 0, &l) != 0)
		return (-1);
	return (net_dhcp_ups_of(l.flags, l.ups));
}

/* The monitor's clock, CLOCK_MONOTONIC ms: nd's times with no lease. */
static long long
monitor_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * The engine starts to ask with no lease from now: a LINK_UP sent, a
 * lease lost.  An OFFER is not such a start: only a lease is progress.
 */
static void
quiet_from(struct net_dhcp *nd)
{
	nd->quiet_ms = monitor_ms();
	nd->said_ms = 0;
	nd->offers = 0;
	nd->hold_xid = 0;
}

/*
 * No lease for NET_DHCP_NOOFFER_SAY since the engine was last told to
 * ask (quiet_ms), with carrier now: said, then each NOOFFER_AGAIN --
 * "no offer", or "offers, no lease" when a server offered and never
 * gave one.  The carrier is read only when a line is due.
 */
static void
noffer_say(struct net_dhcp *nd, long long now)
{
	long long	d = now - nd->quiet_ms;

	if (nd->bound || nd->quiet_ms == 0)
		return;
	if (d < NET_DHCP_NOOFFER_SAY || (nd->said_ms != 0 &&
	    now - nd->said_ms < NET_DHCP_NOOFFER_AGAIN) ||
	    net_dhcp_carrier(nd->ifname) != 1)
		return;
	nd->said_ms = now;
	if (nd->offers > 0)
		warnx("%s: dhcp: %s: offers, no lease %llds (%d offers)",
		    nd->who, nd->ifname, d / 1000, nd->offers);
	else
		warnx("%s: dhcp: %s: no offer %llds", nd->who, nd->ifname,
		    d / 1000);
}

int
net_dhcp_link(struct net_dhcp *nd, long ups)
{
	uint8_t	b = NET_DHCP_LINK_UP;
	int	edge;

	edge = net_dhcp_edge(&nd->ups, ups);
	if (nd->fd == -1) {
		nd->link_owed = 0;
		return (edge);
	}
	noffer_say(nd, monitor_ms());
	if (!edge && !nd->link_owed)
		return (0);
	if (send(nd->fd, &b, sizeof(b), MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(b)) {
		nd->link_owed = 1;
		return (edge ? -1 : 0);
	}
	nd->link_owed = 0;
	quiet_from(nd);
	return (edge);
}

int
net_dhcp_ifindex_max(void)
{
	struct if_nameindex	*ifs, *p;
	unsigned int		 max = 0;

	if ((ifs = if_nameindex()) == NULL)
		return (0);
	for (p = ifs; p->if_index != 0; p++)
		if (p->if_index > max)
			max = p->if_index;
	if_freenameindex(ifs);
	return (max > INT_MAX ? 0 : (int)max);
}

/*
 * nd's slot for the NIC index; with add, a free one taken, the table
 * grown when none is (no cap: a slot per NIC met).  NULL: none, or no
 * memory to grow it, said.
 */
static struct net_dhcp_nic *
nic_slot(struct net_dhcp *nd, unsigned int index, int add)
{
	struct net_dhcp_nic	*free_slot = NULL, *t;
	size_t			 i, nn;

	for (i = 0; i < nd->nnics; i++) {
		if (nd->nics[i].index == index)
			return (&nd->nics[i]);
		if (nd->nics[i].index == 0 && free_slot == NULL)
			free_slot = &nd->nics[i];
	}
	if (!add)
		return (NULL);
	if (free_slot == NULL) {
		nn = nd->nnics == 0 ? 4 : nd->nnics * 2;
		if ((t = reallocarray(nd->nics, nn, sizeof(*t))) == NULL) {
			warn("%s: dhcp: a NIC's state", nd->who);
			return (NULL);
		}
		memset(t + nd->nnics, 0, (nn - nd->nnics) * sizeof(*t));
		free_slot = t + nd->nnics;
		nd->nics = t;
		nd->nnics = nn;
	}
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->index = index;
	return (free_slot);
}

/*
 * The one action of a pick: bring up each wired NIC of c (a read-only
 * listing) that nd->nics says may be -- never up before, or failed and
 * due again -- and note how it went.  A NIC no longer listed frees its
 * slot (a USB NIC gone; back, it has another index).  Whether any came
 * up, so the caller reads the links again.
 */
static int
nics_up(struct net_dhcp *nd, const struct net_if_cand *c, size_t n,
    long long now)
{
	struct net_dhcp_nic	*s;
	size_t			 i, j;
	int			 any = 0;

	for (j = 0; j < nd->nnics; j++) {
		for (i = 0; i < n && c[i].index != nd->nics[j].index; i++)
			continue;
		if (i == n)
			nd->nics[j].index = 0;
	}
	for (i = 0; i < n; i++) {
		if (!c[i].wired || (s = nic_slot(nd, c[i].index, 1)) == NULL ||
		    s->up || s->tries >= NET_DHCP_UP_TRIES || now < s->next_ms)
			continue;
		if (net_if_up_nov6(c[i].name) == 0) {
			s->up = any = 1;
			continue;
		}
		s->next_ms = now + ((long long)NET_DHCP_UP_RETRY_MS << s->tries);
		if (++s->tries == NET_DHCP_UP_TRIES)
			warnx("%s: dhcp: %s: not brought up; given up", nd->who,
			    c[i].name);
	}
	return (any);
}

/*
 * The links, index at most max, as a read; then those nics_up brings up.
 * A NIC that came up once and is admin down now was put down: no
 * candidate (wired 0), for a move or the start's pick, which would
 * bring it up again.
 */
static size_t
nics_read(struct net_dhcp *nd, int max, struct net_if_cand **c,
    long long now)
{
	struct net_dhcp_nic	*s;
	struct nl_link		 l;
	size_t			 i, n;

	n = net_if_cands(c, max, INT_MAX);
	if (*c != NULL && nics_up(nd, *c, n, now)) {
		free(*c);
		n = net_if_cands(c, max, INT_MAX);
	}
	for (i = 0; *c != NULL && i < n; i++)
		if ((*c)[i].wired &&
		    (s = nic_slot(nd, (*c)[i].index, 0)) != NULL && s->up &&
		    (nl_link_get((*c)[i].name, 0, &l) != 0 ||
		    (l.flags & IFF_UP) == 0))
			(*c)[i].wired = 0;
	return (n);
}

/*
 * The question (may a move happen, which NIC) reads links and changes
 * none; the one action, bringing up a NIC so its carrier can be read
 * (nics_up), is taken only once a move can happen, on the start pick's
 * candidates (wired, index at most max_ifindex).  Past ROTATE, the
 * exchange in flight holds the move, and is noted: one exchange alone.
 */
int
net_dhcp_moved(struct net_dhcp *nd, int max_ifindex, char *name,
    size_t len)
{
	struct net_if_cand	*c;
	long long		 now = monitor_ms(), quiet, exch;
	size_t			 n;
	int			 w, cur, may;

	if (nd->fd == -1 || nd->bound || max_ifindex < 0)
		return (0);
	quiet = nd->quiet_ms != 0 ? now - nd->quiet_ms : 0;
	exch = nd->exch_ms != 0 ? now - nd->exch_ms : -1;
	may = nd->hold_xid == 0 || nd->hold_xid == nd->exch_xid;
	cur = net_dhcp_carrier(nd->ifname);
	if (!net_dhcp_repick_due(cur, now - nd->started_ms, quiet, exch,
	    may)) {
		if (cur == 1 && quiet >= NET_DHCP_ROTATE && exch >= 0)
			nd->hold_xid = nd->exch_xid;	/* this one held it */
		return (0);
	}
	n = nics_read(nd, max_ifindex, &c, now);
	if (c == NULL)
		return (0);
	w = net_dhcp_repick(c, n, nd->ifname, cur);
	if (w != -1 && strlcpy(name, c[w].name, len) >= len)
		w = -1;
	free(c);
	return (w != -1);
}

/*
 * Write the resolver file in place: a session's bind holds its inode, so
 * it is never replaced, and the new text is written over the old before
 * the tail is cut, so a reader never finds it empty (for that moment a
 * reader may see the new text with the old one's tail).  Only a regular
 * file root owns with one link: never a FIFO (O_NONBLOCK), a symlink
 * (O_NOFOLLOW) or a hard link to another file.  -1 on failure.  No path
 * (the net VM, which resolves for no one yet): nothing to write.
 */
static int
resolv_write(const char *path, const struct net_dhcp_lease *l)
{
	struct stat	st;
	char		buf[256];
	size_t		len;
	int		fd, rc = -1;

	if (path == NULL)
		return (0);
	if (net_dhcp_resolv_format(l, buf, sizeof(buf)) != 0)
		return (-1);
	len = strlen(buf);
	fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC, 0644);
	if (fd < 0) {
		warn("monitor: dhcp: %s", path);
		return (-1);
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
	    st.st_nlink != 1)
		warnx("monitor: dhcp: %s is not a plain root file", path);
	else if (pwrite(fd, buf, len, 0) != (ssize_t)len ||
	    ftruncate(fd, (off_t)len) != 0)
		warn("monitor: dhcp: write %s", path);
	else
		rc = 0;
	(void)close(fd);
	return (rc);
}

/*
 * Take the address off the NIC; its routes go with it (the last IPv4
 * address gone flushes every route through the device).  Then no DNS.
 */
static void
lease_remove(struct net_dhcp *nd)
{
	struct ifreq	ifr;
	int		s;

	if (!nd->bound)
		return;
	nd->bound = 0;
	memset(&nd->lease, 0, sizeof(nd->lease));
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) >= 0) {
		net_ifr_addr(&ifr, nd->ifname, 0);
		if (ioctl(s, SIOCSIFADDR, &ifr) != 0 && errno != ENODEV)
			warn("%s: dhcp: %s: remove the address", nd->who,
			    nd->ifname);
		(void)close(s);
	}
	(void)resolv_write(nd->resolv, NULL);
}

static int
lease_apply(struct net_dhcp *nd, const struct net_dhcp_lease *l)
{
	struct ifreq		 ifr;
	struct rtentry		 rt;
	struct sockaddr_in	*sin;
	char			 dev[IFNAMSIZ], a[INET_ADDRSTRLEN];
	char			 r[INET_ADDRSTRLEN];
	int			 s, rc = -1;

	/* A new address, mask or router: start from a bare NIC. */
	if (nd->bound && (l->addr != nd->lease.addr ||
	    l->mask != nd->lease.mask || l->router != nd->lease.router))
		lease_remove(nd);

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0) {
		warn("%s: dhcp: socket", nd->who);
		return (-1);
	}
	net_ifr_addr(&ifr, nd->ifname, ntohl(l->addr));
	if (ioctl(s, SIOCSIFADDR, &ifr) != 0)
		goto out;
	nd->bound = 1;		/* an address is on: lease_remove takes it */
	net_ifr_addr(&ifr, nd->ifname, ntohl(l->mask));
	if (ioctl(s, SIOCSIFNETMASK, &ifr) != 0)
		goto out;
	if (l->router != 0) {
		memset(&rt, 0, sizeof(rt));
		sin = (struct sockaddr_in *)&rt.rt_dst;
		sin->sin_family = AF_INET;
		sin = (struct sockaddr_in *)&rt.rt_genmask;
		sin->sin_family = AF_INET;
		sin = (struct sockaddr_in *)&rt.rt_gateway;
		sin->sin_family = AF_INET;
		sin->sin_addr.s_addr = l->router;
		rt.rt_flags = RTF_UP | RTF_GATEWAY;
		/* The kernel takes 1 off: 0 is its own, as before. */
		rt.rt_metric = (short)(nd->metric + 1);
		(void)strlcpy(dev, nd->ifname, sizeof(dev));
		rt.rt_dev = dev;
		if (ioctl(s, SIOCADDRT, &rt) != 0 && errno != EEXIST)
			goto out;
	}
	nd->lease = *l;
	(void)resolv_write(nd->resolv, l);
	rc = 0;
	(void)inet_ntop(AF_INET, &l->addr, a, sizeof(a));
	if (l->router == 0)
		(void)strlcpy(r, "none", sizeof(r));
	else
		(void)inet_ntop(AF_INET, &l->router, r, sizeof(r));
	warnx("%s: dhcp: %s %s/%d, router %s, %u name server%s", nd->who,
	    nd->ifname, a, mask_bits(ntohl(l->mask)), r, (unsigned)l->ndns,
	    l->ndns == 1 ? "" : "s");
out:
	if (rc != 0)
		warn("%s: dhcp: %s: apply the lease", nd->who, nd->ifname);
	(void)close(s);
	return (rc);
}

/* Say how the engine ended. */
static void
engine_status(const struct net_dhcp *nd, int status)
{
	static const char	*why[] = {
		[ENGINE_EXIT_MONITOR] = "the monitor hung up",
		[ENGINE_EXIT_SETUP] = "its setup failed",
		[ENGINE_EXIT_NIC] = "its NIC is gone",
		[ENGINE_EXIT_EXEC] = "it could not be exec'd",
	};
	int			 c;

	if (WIFSIGNALED(status))
		warnx("%s: dhcp: %s: engine killed by signal %d", nd->who,
		    nd->ifname, WTERMSIG(status));
	else if (WIFEXITED(status)) {
		c = WEXITSTATUS(status);
		warnx("%s: dhcp: %s: engine exited %d%s%s", nd->who, nd->ifname,
		    c, c < (int)(sizeof(why) / sizeof(why[0])) &&
		    why[c] != NULL ? ": " : "",
		    c < (int)(sizeof(why) / sizeof(why[0])) &&
		    why[c] != NULL ? why[c] : "");
	}
}

int
net_dhcp_init(struct net_dhcp *nd, const char *resolv, const char *who)
{
	memset(nd, 0, sizeof(*nd));
	nd->fd = -1;
	nd->pid = -1;
	nd->ups = -1;
	nd->resolv = resolv;
	nd->who = who;
	return (resolv_write(resolv, NULL));
}

int
net_dhcp_start(struct net_dhcp *nd, const char *ifname, int max_ifindex)
{
	/*
	 * Only frames for this host (unicast to its MAC, or broadcast) that
	 * carry unfragmented UDP to the client port reach the engine: the
	 * kernel drops the rest before the parser sees a byte.  SOCK_RAW, so
	 * the data starts at the Ethernet header.  The engine checks all of
	 * it again.
	 */
	static struct sock_filter	insns[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, SKF_AD_OFF + SKF_AD_PKTTYPE),
		BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, PACKET_BROADCAST, 10, 0),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 2 * ETH_ALEN),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETH_P_IP, 0, 8),
		BPF_STMT(BPF_LD | BPF_B | BPF_ABS, ETH_HLEN + 9),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IPPROTO_UDP, 0, 6),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, ETH_HLEN + 6),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, IP_FRAG, 4, 0),
		BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, ETH_HLEN),
		BPF_STMT(BPF_LD | BPF_H | BPF_IND, ETH_HLEN + 2),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, PORT_CLIENT, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, ETH_HLEN + NET_DHCP_PKT_MAX),
		BPF_STMT(BPF_RET | BPF_K, 0),
	};
	struct sock_fprog	 prog = { sizeof(insns) / sizeof(insns[0]),
				    insns };
	struct sockaddr_ll	 sll;
	struct ifreq		 ifr;
	struct nl_link		 l;
	uint8_t			 mac[ETH_ALEN];
	pid_t			 parent, pid;
	uint8_t			 b = NET_DHCP_LINK_UP;
	int			 s = -1, pkt = -1, sv[2] = { -1, -1 }, one = 1;
	int			 carrier;
	struct net_if_cand	*c;
	struct net_dhcp_nic	*up;
	size_t			 n;
	int			 w;

	if (nd->fd != -1)
		return (-1);
	/*
	 * No name: the wired NIC with a cable in, each brought up so its
	 * carrier is read.  With no lease, net_dhcp_moved picks again: a
	 * cable moved, a NIC plugged in late, a port back after a blip.
	 */
	if (ifname != NULL) {
		if (strlcpy(nd->ifname, ifname, sizeof(nd->ifname)) >=
		    sizeof(nd->ifname))
			return (-1);
	} else {
		/* The wired NICs up as nd->nics allows, then their carrier. */
		n = nics_read(nd, max_ifindex, &c, monitor_ms());
		if (c == NULL)
			return (-2);
		if ((w = net_if_choose(c, n)) == -1 ||
		    strlcpy(nd->ifname, c[w].name, sizeof(nd->ifname)) >=
		    sizeof(nd->ifname)) {
			free(c);
			return (-2);
		}
		free(c);
	}

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
		goto fail;
	net_ifr(&ifr, nd->ifname);
	if (ioctl(s, SIOCGIFINDEX, &ifr) != 0)
		goto fail;
	nd->ifindex = ifr.ifr_ifindex;
	if (max_ifindex > 0 && nd->ifindex > max_ifindex) {
		warnx("%s: dhcp: %s: plugged in after boot", nd->who,
		    nd->ifname);
		goto out;
	}
	net_ifr(&ifr, nd->ifname);
	if (ioctl(s, SIOCGIFHWADDR, &ifr) != 0)
		goto fail;
	if (ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER) {
		warnx("%s: dhcp: %s: not Ethernet", nd->who, nd->ifname);
		goto out;
	}
	memcpy(mac, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
	if (net_if_up_nov6(nd->ifname) != 0)
		goto fail;
	/* Its own NIC up: noted, so no pick brings it up again. */
	if ((up = nic_slot(nd, (unsigned int)nd->ifindex, 1)) != NULL)
		up->up = 1;
	(void)close(s);
	s = -1;
	/*
	 * The carrier and its count now, up: the engine sends its first
	 * DISCOVER at once with carrier, else at the count's next edge
	 * (net_dhcp_link), which this reading is the baseline of.  None
	 * read, or no count to see an edge by: at once, as with carrier.
	 */
	if (nl_link_get(nd->ifname, 0, &l) != 0) {
		nd->ups = -1;
		carrier = 1;
	} else {
		nd->ups = net_dhcp_ups_of(l.flags, l.ups);
		carrier = l.carrier != 0 || nd->ups == -1;
	}

	/*
	 * Protocol 0 until the filter is on: nothing queues unfiltered.
	 * AUXDATA: each frame says whether its UDP checksum is filled in.
	 */
	if ((pkt = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0)) < 0 ||
	    setsockopt(pkt, SOL_SOCKET, SO_ATTACH_FILTER, &prog,
	    sizeof(prog)) != 0 ||
	    setsockopt(pkt, SOL_PACKET, PACKET_AUXDATA, &one,
	    sizeof(one)) != 0)
		goto fail;
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IP);
	sll.sll_ifindex = nd->ifindex;
	if (bind(pkt, (struct sockaddr *)&sll, sizeof(sll)) != 0)
		goto fail;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		goto fail;

	parent = getpid();
	if ((pid = fork()) < 0)
		goto fail;
	if (pid == 0)
		engine_exec(pkt, sv[1], mac, nd->ifindex, parent);
	(void)close(pkt);
	(void)close(sv[1]);
	nd->fd = sv[0];
	nd->pid = pid;
	nd->started_ms = monitor_ms();
	nd->quiet_ms = nd->said_ms = nd->exch_ms = 0;
	nd->exch_xid = nd->hold_xid = 0;
	nd->offers = 0;
	/*
	 * Queued before the engine reads: a new socket's room takes it.  If
	 * not, owed: net_dhcp_link sends it again.
	 */
	nd->link_owed = carrier && send(nd->fd, &b, sizeof(b),
	    MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)sizeof(b);
	if (nd->link_owed)
		warn("%s: dhcp: %s: link up not sent to the engine yet",
		    nd->who, nd->ifname);
	else if (carrier)
		quiet_from(nd);
	warnx("%s: dhcp: %s", nd->who, nd->ifname);
	return (0);
fail:
	warn("%s: dhcp: %s", nd->who, nd->ifname);
out:
	if (s >= 0)
		(void)close(s);
	if (pkt >= 0)
		(void)close(pkt);
	if (sv[0] >= 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
	return (-1);
}

int
net_dhcp_dispatch(struct net_dhcp *nd)
{
	struct net_dhcp_lease	l;
	ssize_t			n;

	n = recv(nd->fd, &l, sizeof(l), MSG_DONTWAIT | MSG_TRUNC);
	if (n < 0)
		return (errno == EAGAIN || errno == EINTR ? 0 : -1);
	if (n != (ssize_t)sizeof(l) || l.magic != NET_DHCP_MAGIC)
		return (-1);	/* EOF, or not a record: the engine is done */
	/*
	 * An exchange starts (it may hold a move; it is no progress), or ends
	 * with no lease.  An END for another xid is an old one's: nothing.
	 */
	if (l.op == NET_DHCP_OP_OFFER) {
		nd->exch_xid = l.xid;
		nd->exch_ms = monitor_ms();
		nd->offers++;
		return (0);
	}
	if (l.op == NET_DHCP_OP_END) {
		if (l.xid == nd->exch_xid)
			nd->exch_ms = 0;
		return (0);
	}
	if (l.op == NET_DHCP_OP_LOST && l.xid != 0)
		return (-1);	/* LOST carries nothing: not a record */
	if (l.op == NET_DHCP_OP_LOST) {
		quiet_from(nd);
		if (nd->bound)
			warnx("%s: dhcp: %s: the lease is gone", nd->who,
			    nd->ifname);
		nd->holds = 0;
		lease_remove(nd);
		return (0);
	}
	if (!net_dhcp_lease_valid(&l)) {
		warnx("%s: dhcp: %s: refused a lease from the engine", nd->who,
		    nd->ifname);
		return (-1);
	}
	nd->exch_ms = 0;	/* a lease ends the exchange */
	if (nd->bound && memcmp(&l, &nd->lease, sizeof(l)) == 0) {
		/* A renewal, nothing changed; after an edge, said once. */
		if (nd->holds)
			warnx("%s: dhcp: %s: the lease holds", nd->who,
			    nd->ifname);
		nd->holds = 0;
		return (0);
	}
	nd->holds = 0;
	/* The router's rules for it first: in force before its address. */
	if (nd->apply != NULL && nd->apply(nd, &l, nd->apply_arg) != 0) {
		warnx("%s: dhcp: %s: the lease's rules failed; refused",
		    nd->who, nd->ifname);
		return (-1);
	}
	if (lease_apply(nd, &l) != 0) {
		lease_remove(nd);
		return (-1);
	}
	return (0);
}

int
net_dhcp_reaped(struct net_dhcp *nd, pid_t pid, int status)
{
	if (nd->pid <= 0 || pid != nd->pid)
		return (0);
	engine_status(nd, status);
	nd->pid = -1;
	return (1);
}

void
net_dhcp_stop(struct net_dhcp *nd)
{
	pid_t	r;
	int	status;

	/*
	 * The engine is ours and unreaped, so its pid is still its own: kill
	 * it (a hostile one need not exit on the hang-up), then reap it.  The
	 * kill comes before the socket's close: closed first, an engine that
	 * saw the hang-up could exit 0 before the kill, and the stop would be
	 * logged as an end of its own.
	 */
	if (nd->pid > 0) {
		(void)kill(nd->pid, SIGKILL);
		while ((r = waitpid(nd->pid, &status, 0)) < 0 && errno == EINTR)
			;
		if (r == nd->pid) {
			if (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)
				warnx("%s: dhcp: %s: engine stopped", nd->who,
				    nd->ifname);
			else
				engine_status(nd, status);	/* it ended */
		}
		nd->pid = -1;
	}
	if (nd->fd != -1)
		(void)close(nd->fd);
	nd->fd = -1;
	lease_remove(nd);
}

#else /* !NET_DHCP_BUILT */

void
net_dhcp_engine_main(int argc, char *argv[])
{
	(void)argc;
	(void)argv;
}

int
net_dhcp_init(struct net_dhcp *nd, const char *resolv, const char *who)
{
	(void)resolv;
	nd->fd = -1;
	nd->pid = -1;
	nd->ups = -1;
	nd->who = who;
	return (-1);
}

int
net_dhcp_start(struct net_dhcp *nd, const char *ifname, int max_ifindex)
{
	(void)nd;
	(void)ifname;
	(void)max_ifindex;
	return (-1);
}

int
net_dhcp_ifindex_max(void)
{
	return (0);
}

int
net_dhcp_moved(struct net_dhcp *nd, int max_ifindex, char *name,
    size_t len)
{
	(void)nd;
	(void)max_ifindex;
	(void)name;
	(void)len;
	return (0);
}

int
net_dhcp_dispatch(struct net_dhcp *nd)
{
	(void)nd;
	return (-1);
}

int
net_dhcp_reaped(struct net_dhcp *nd, pid_t pid, int status)
{
	(void)nd;
	(void)pid;
	(void)status;
	return (0);
}

void
net_dhcp_stop(struct net_dhcp *nd)
{
	(void)nd;
}

int
net_dhcp_carrier(const char *ifname)
{
	(void)ifname;
	return (-1);
}

long
net_dhcp_ups(const char *ifname)
{
	(void)ifname;
	return (-1);
}

int
net_dhcp_link(struct net_dhcp *nd, long ups)
{
	(void)nd;
	(void)ups;
	return (0);
}

#endif /* NET_DHCP_BUILT */

long
net_dhcp_ups_of(unsigned int flags, long count)
{
	if ((flags & IFF_UP) == 0 || count < 0)
		return (-1);
	return (count);
}

int
net_dhcp_edge(long *was, long now)
{
	long	old = *was;

	if (now < 0)
		return (0);
	*was = now;
	return (old >= 0 && now != old);
}

int
net_dhcp_repick_due(int cur_carrier, long long age_ms, long long quiet_ms,
    long long exch_ms, int may_hold)
{
	if (age_ms < NET_DHCP_REPICK_MIN)
		return (0);
	if (cur_carrier != 1)
		return (1);
	if (quiet_ms < NET_DHCP_ROTATE)
		return (0);
	return (!(may_hold && exch_ms >= 0 && exch_ms < NET_DHCP_EXCHANGE_MS));
}

int
net_dhcp_repick(const struct net_if_cand *c, size_t n, const char *cur,
    int cur_carrier)
{
	size_t		i, low = n, after = n;
	unsigned int	ci = 0;

	for (i = 0; i < n; i++)
		if (strcmp(c[i].name, cur) == 0)
			ci = c[i].index;
	/*
	 * No carrier on its own: the lowest index with carrier, as the
	 * first pick.  Carrier and no lease for ROTATE: the next index with
	 * carrier after its own, around, so each port gets its turn.
	 */
	for (i = 0; i < n && i < INT_MAX; i++) {
		if (!c[i].wired || c[i].carrier != 1 ||
		    strcmp(c[i].name, cur) == 0)
			continue;
		if (low == n || c[i].index < c[low].index)
			low = i;
		if (c[i].index > ci &&
		    (after == n || c[i].index < c[after].index))
			after = i;
	}
	if (cur_carrier == 1 && after != n)
		return ((int)after);
	return (low == n ? -1 : (int)low);
}
