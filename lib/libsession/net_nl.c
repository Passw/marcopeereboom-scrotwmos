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

#include "net_nl.h"

#include <sys/socket.h>

#include <netinet/in.h>			/* htonl */
#include <linux/genetlink.h>
#include <linux/if_ether.h>		/* ETH_P_ALL */
#include <linux/if_link.h>
#include <linux/neighbour.h>
#include <linux/net_namespace.h>	/* NETNSA_* */
#include <linux/netlink.h>
#include <linux/pkt_cls.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <linux/tc_act/tc_mirred.h>
#include <linux/veth.h>		/* VETH_INFO_PEER */

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NL_ACK_READS	16	/* reads past one an ack: other messages */

void *
nl_put(struct nlbuf *b, size_t n)
{
	size_t	pad = NLMSG_ALIGN(n);
	void	*p;

	if (b->over || pad < n || b->len + pad > sizeof(b->buf)) {
		b->over = 1;
		return (NULL);
	}
	p = b->buf + b->len;
	memset(p, 0, pad);
	b->len += pad;
	return (p);
}

void
nl_msg(struct nlbuf *b, uint16_t type, uint16_t flags, uint32_t seq,
    const void *hdr, size_t hlen)
{
	struct nlmsghdr	*nlh;
	void		*p;

	b->msg = b->len;
	nlh = nl_put(b, sizeof(*nlh));
	if (nlh != NULL) {
		nlh->nlmsg_type = type;
		nlh->nlmsg_flags = flags;
		nlh->nlmsg_seq = seq;
	}
	p = nl_put(b, hlen);
	if (p != NULL)
		memcpy(p, hdr, hlen);
}

void
nl_msg_end(struct nlbuf *b)
{
	struct nlmsghdr	*nlh;

	if (b->over)
		return;
	nlh = (struct nlmsghdr *)(b->buf + b->msg);
	nlh->nlmsg_len = (uint32_t)(b->len - b->msg);
}

void
nl_attr(struct nlbuf *b, uint16_t type, const void *data, uint16_t dlen)
{
	struct nlattr	*a;
	void		*p;

	a = nl_put(b, NLA_HDRLEN);
	if (a != NULL) {
		a->nla_type = type;
		a->nla_len = (uint16_t)(NLA_HDRLEN + dlen);
	}
	p = nl_put(b, dlen);
	if (p != NULL)
		memcpy(p, data, dlen);
}

void
nl_attr_str(struct nlbuf *b, uint16_t type, const char *s)
{
	nl_attr(b, type, s, (uint16_t)(strlen(s) + 1));
}

void
nl_attr_be32(struct nlbuf *b, uint16_t type, uint32_t v)
{
	uint32_t	n = htonl(v);

	nl_attr(b, type, &n, sizeof(n));
}

/* The nest flag is what the kernel's nftables parser expects. */
size_t
nl_nest(struct nlbuf *b, uint16_t type)
{
	struct nlattr	*a;
	size_t		 off = b->len;

	a = nl_put(b, NLA_HDRLEN);
	if (a != NULL)
		a->nla_type = (uint16_t)(type | NLA_F_NESTED);
	return (off);
}

void
nl_nest_end(struct nlbuf *b, size_t off)
{
	struct nlattr	*a;

	if (b->over)
		return;
	a = (struct nlattr *)(b->buf + off);
	a->nla_len = (uint16_t)(b->len - off);
}

/*
 * The per-poll timeout and the read cap both keep it from blocking or
 * spinning for ever, though the only peer is the kernel.  The kernel may
 * send each ack alone, and news (nftables' NEWGEN) beside them: the cap
 * is a read an ack and NL_ACK_READS more.
 */
int
nl_talk(int fd, const struct nlbuf *b, int want)
{
	uint8_t		rbuf[4096];
	int		acked = 0, spins;

	if (b->over) {
		errno = EMSGSIZE;
		return (-1);
	}
	if (send(fd, b->buf, b->len, 0) != (ssize_t)b->len)
		return (-1);
	for (spins = 0; spins < want + NL_ACK_READS; spins++) {
		struct nlmsghdr	*nlh;
		struct nlmsgerr	*nlerr;
		struct pollfd	 pfd;
		ssize_t		 n;
		int		 len;

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 5000) <= 0) {
			errno = ETIMEDOUT;
			return (-1);
		}
		n = recv(fd, rbuf, sizeof(rbuf), 0);
		if (n <= 0)
			return (-1);
		len = (int)n;
		for (nlh = (struct nlmsghdr *)rbuf; NLMSG_OK(nlh, len);
		    nlh = NLMSG_NEXT(nlh, len)) {
			if (nlh->nlmsg_type != NLMSG_ERROR)
				continue;
			nlerr = NLMSG_DATA(nlh);
			if (nlerr->error != 0) {
				errno = -nlerr->error;
				return (-1);	/* kernel refused a message */
			}
			if (++acked >= want)
				return (0);
		}
	}
	errno = ETIMEDOUT;
	return (-1);
}

int
nl_dump(int proto, const struct nlbuf *b,
    int (*fn)(const struct nlmsghdr *, void *), void *arg)
{
	static uint8_t	 r[32768];
	struct nlmsghdr	*h;
	struct nlmsgerr	*e;
	struct pollfd	 p;
	ssize_t		 n;
	int		 fd, len, done = 0, err = 0;

	if (b->over) {
		errno = EMSGSIZE;
		return (-1);
	}
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, proto)) == -1)
		return (-1);
	if (send(fd, b->buf, b->len, 0) != (ssize_t)b->len) {
		err = errno;
		(void)close(fd);
		errno = err;
		return (-1);
	}
	p.fd = fd;
	p.events = POLLIN;
	while (done == 0) {
		if (poll(&p, 1, 5000) != 1) {
			err = ETIMEDOUT;
			break;
		}
		if ((n = recv(fd, r, sizeof(r), MSG_TRUNC)) <= 0 ||
		    (size_t)n > sizeof(r)) {
			err = n < 0 ? errno : EMSGSIZE;
			break;
		}
		len = (int)n;
		for (h = (struct nlmsghdr *)r; done == 0 && err == 0 &&
		    NLMSG_OK(h, len); h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type == NLMSG_DONE)
				done = 1;
			else if (h->nlmsg_type == NLMSG_ERROR) {
				e = NLMSG_DATA(h);
				err = e->error != 0 ? -e->error : EPROTO;
			} else if (fn(h, arg) != 0)
				err = errno != 0 ? errno : EIO;
		}
		if (err != 0)
			break;
	}
	(void)close(fd);
	if (done == 1)
		return (0);
	errno = err;
	return (-1);
}

/*
 * IFLA_STATS64's n bytes at p into l: its bytes, packets and drops, when
 * n holds tx_dropped (a later kernel's is longer, never shorter).
 */
static void
link_stats(struct nl_link *l, const void *p, size_t n)
{
	struct rtnl_link_stats64	st;

	if (n < offsetof(struct rtnl_link_stats64, tx_dropped) +
	    sizeof(st.tx_dropped))
		return;
	memset(&st, 0, sizeof(st));
	memcpy(&st, p, n < sizeof(st) ? n : sizeof(st));
	l->counted = 1;
	l->rx_bytes = st.rx_bytes;
	l->rx_pkts = st.rx_packets;
	l->tx_bytes = st.tx_bytes;
	l->tx_pkts = st.tx_packets;
	l->drops = st.rx_dropped + st.tx_dropped;
}

/*
 * IFLA_LINKINFO's n bytes at p: its IFLA_INFO_KIND into l->kind, when it
 * is a string that fits.
 */
static void
link_kind(struct nl_link *l, const void *p, size_t n)
{
	const struct rtattr	*a;
	size_t			 k;
	int			 len = (int)n;

	for (a = p; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		k = RTA_PAYLOAD(a);
		if (a->rta_type == IFLA_INFO_KIND && k > 0 &&
		    k <= sizeof(l->kind) &&
		    ((const char *)RTA_DATA(a))[k - 1] == '\0')
			memcpy(l->kind, RTA_DATA(a), k);
	}
}

/*
 * One RTM_NEWLINK message h into l: its index, name, type, flags, master,
 * link and that link's netns id, kind, carrier, carrier_up_count,
 * counters and MACs -- a MAC only at exactly ETH_ALEN, zeros otherwise
 * (the kernel omits IFLA_PERM_ADDRESS when it has none).  0, or -1 when
 * h is no link.
 */
int
nl_link_parse(const struct nlmsghdr *h, struct nl_link *l)
{
	const struct ifinfomsg	*ifi;
	const struct rtattr	*a;
	size_t			 n;
	int			 len;

	memset(l, 0, sizeof(*l));
	l->carrier = -1;
	l->ups = -1;
	l->link_nsid = -1;
	if (h->nlmsg_type != RTM_NEWLINK ||
	    h->nlmsg_len < NLMSG_LENGTH(sizeof(*ifi)))
		return (-1);
	ifi = NLMSG_DATA(h);
	if (ifi->ifi_index <= 0)
		return (-1);
	l->index = ifi->ifi_index;
	l->type = ifi->ifi_type;
	l->flags = ifi->ifi_flags;
	len = (int)IFLA_PAYLOAD(h);
	for (a = IFLA_RTA(ifi); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		n = RTA_PAYLOAD(a);
		switch (a->rta_type) {
		case IFLA_IFNAME:
			if (n > 0 && n <= sizeof(l->name) &&
			    ((const char *)RTA_DATA(a))[n - 1] == '\0')
				memcpy(l->name, RTA_DATA(a), n);
			break;
		case IFLA_MASTER:
			if (n == sizeof(uint32_t))
				l->master = (int)*(const uint32_t *)RTA_DATA(a);
			break;
		case IFLA_LINK:
			if (n == sizeof(uint32_t))
				l->link = (int)*(const uint32_t *)RTA_DATA(a);
			break;
		case IFLA_LINK_NETNSID:
			if (n == sizeof(int32_t))
				l->link_nsid = *(const int32_t *)RTA_DATA(a);
			break;
		case IFLA_LINKINFO:
			link_kind(l, RTA_DATA(a), n);
			break;
		case IFLA_CARRIER:
			if (n == sizeof(uint8_t))
				l->carrier = *(const uint8_t *)RTA_DATA(a) != 0;
			break;
		case IFLA_CARRIER_UP_COUNT:
			if (n == sizeof(uint32_t))
				l->ups = (long)*(const uint32_t *)RTA_DATA(a);
			break;
		case IFLA_ADDRESS:
			if (n == NL_LINK_MAC)
				memcpy(l->own, RTA_DATA(a), NL_LINK_MAC);
			break;
		case IFLA_PERM_ADDRESS:
			if (n == NL_LINK_MAC)
				memcpy(l->perm, RTA_DATA(a), NL_LINK_MAC);
			break;
		case IFLA_STATS64:
			link_stats(l, RTA_DATA(a), n);
			break;
		default:
			break;
		}
	}
	return (l->name[0] == '\0' ? -1 : 0);
}

/*
 * One request's answer, the first message of it, given to parse with arg,
 * read to the answer or an error, over a socket of this netns.  The
 * kernel answers inside the send, so no read waits.  parse's 0, or -1.
 */
static int
ask(struct nlbuf *b, int (*parse)(const struct nlmsghdr *, void *),
    void *arg)
{
	static uint8_t	 r[32768];
	struct nlmsghdr	*h;
	ssize_t		 n;
	int		 fd, len, got = -1, done = 0;

	if (b->over || (fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	if (send(fd, b->buf, b->len, 0) != (ssize_t)b->len) {
		(void)close(fd);
		return (-1);
	}
	while (!done) {
		n = recv(fd, r, sizeof(r), MSG_DONTWAIT | MSG_TRUNC);
		if (n <= 0 || (size_t)n > sizeof(r)) {
			got = -1;
			break;
		}
		len = (int)n;
		for (h = (struct nlmsghdr *)r; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			if (h->nlmsg_type == NLMSG_ERROR) {
				got = -1;	/* none such, or refused */
				done = 1;
				break;
			}
			got = parse(h, arg);
			done = 1;
			break;
		}
	}
	(void)close(fd);
	return (got);
}

static int
link_one(const struct nlmsghdr *h, void *l)
{
	return (nl_link_parse(h, l));
}

int
nl_link_get(const char *name, int index, struct nl_link *l)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi;

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	nl_msg(&b, RTM_GETLINK, NLM_F_REQUEST, 1, &ifi, sizeof(ifi));
	if (index == 0)
		nl_attr_str(&b, IFLA_IFNAME, name);
	nl_msg_end(&b);
	return (ask(&b, link_one, l));
}

/* RTM_NEWNSID's NETNSA_NSID into *(int32_t *)id: 0, or -1. */
static int
nsid_one(const struct nlmsghdr *h, void *id)
{
	const struct rtattr	*a;
	int			 len;

	if (h->nlmsg_type != RTM_NEWNSID ||
	    h->nlmsg_len < NLMSG_LENGTH(sizeof(struct rtgenmsg)))
		return (-1);
	len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(struct rtgenmsg)));
	for (a = (const struct rtattr *)((const uint8_t *)NLMSG_DATA(h) +
	    NLMSG_ALIGN(sizeof(struct rtgenmsg))); RTA_OK(a, len);
	    a = RTA_NEXT(a, len))
		if (a->rta_type == NETNSA_NSID &&
		    RTA_PAYLOAD(a) == sizeof(int32_t)) {
			memcpy(id, RTA_DATA(a), sizeof(int32_t));
			return (0);
		}
	return (-1);
}

int
nl_nsid(int ns)
{
	struct nlbuf	b;
	struct rtgenmsg	g;
	uint32_t	fd = (uint32_t)ns;
	int32_t		id;

	memset(&b, 0, sizeof(b));
	memset(&g, 0, sizeof(g));
	g.rtgen_family = AF_UNSPEC;
	nl_msg(&b, RTM_GETNSID, NLM_F_REQUEST, 1, &g, sizeof(g));
	nl_attr(&b, NETNSA_FD, &fd, sizeof(fd));
	nl_msg_end(&b);
	if (ask(&b, nsid_one, &id) != 0 || id < 0)
		return (-1);
	return (id);
}

/*
 * A generic netlink family's id, asked of the controller on fd, a
 * NETLINK_GENERIC socket: the family's first answer read for
 * CTRL_ATTR_FAMILY_ID.  The id, or -1: none, or no answer.
 */
int
nl_genl_family(int fd, const char *name)
{
	static uint8_t		 r[8192];
	struct nlbuf		 b;
	struct genlmsghdr	 g;
	struct nlmsghdr		*h;
	struct nlattr		*a;
	struct pollfd		 p;
	ssize_t			 n;
	size_t			 left;
	uint16_t		 id;

	memset(&b, 0, sizeof(b));
	memset(&g, 0, sizeof(g));
	g.cmd = CTRL_CMD_GETFAMILY;
	g.version = 1;
	nl_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 1, &g, sizeof(g));
	nl_attr_str(&b, CTRL_ATTR_FAMILY_NAME, name);
	nl_msg_end(&b);
	if (b.over || send(fd, b.buf, b.len, 0) != (ssize_t)b.len)
		return (-1);
	p.fd = fd;
	p.events = POLLIN;
	if (poll(&p, 1, 5000) != 1 ||
	    (n = recv(fd, r, sizeof(r), MSG_TRUNC)) <= 0 ||
	    (size_t)n > sizeof(r))
		return (-1);
	h = (struct nlmsghdr *)r;
	if (!NLMSG_OK(h, (int)n) || h->nlmsg_type != GENL_ID_CTRL ||
	    h->nlmsg_len < NLMSG_LENGTH(GENL_HDRLEN))
		return (-1);
	left = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
	a = (struct nlattr *)((uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN);
	while (left >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN &&
	    a->nla_len <= left) {
		if (a->nla_type == CTRL_ATTR_FAMILY_ID &&
		    (size_t)a->nla_len == NLA_HDRLEN + sizeof(id)) {
			memcpy(&id, (uint8_t *)a + NLA_HDRLEN, sizeof(id));
			return (id);
		}
		if ((size_t)NLA_ALIGN(a->nla_len) >= left)
			break;
		left -= (size_t)NLA_ALIGN(a->nla_len);
		a = (struct nlattr *)((uint8_t *)a + NLA_ALIGN(a->nla_len));
	}
	return (-1);
}

int
nl_link_move(int fd, int index, int ns, const char *name)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	nl_attr(b, IFLA_NET_NS_FD, &ns, sizeof(ns));
	nl_attr_str(b, IFLA_IFNAME, name);
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

/*
 * IFLA_LINKINFO: kind "veth", its peer in VETH_INFO_PEER, an ifinfomsg
 * and the peer's own attributes (veth_newlink).  NLM_F_EXCL: a link of
 * the name already there is refused, never taken.
 */
int
nl_veth_add(int fd, const char *name, const char *peer,
    const uint8_t *peer_mac)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi, *pi;
	size_t			 info, data, p;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, name);
	info = nl_nest(b, IFLA_LINKINFO);
	nl_attr_str(b, IFLA_INFO_KIND, "veth");
	data = nl_nest(b, IFLA_INFO_DATA);
	p = nl_nest(b, VETH_INFO_PEER);
	if ((pi = nl_put(b, sizeof(*pi))) != NULL)
		pi->ifi_family = AF_UNSPEC;
	nl_attr_str(b, IFLA_IFNAME, peer);
	if (peer_mac != NULL)
		nl_attr(b, IFLA_ADDRESS, peer_mac, NL_LINK_MAC);
	nl_nest_end(b, p);
	nl_nest_end(b, data);
	nl_nest_end(b, info);
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

int
nl_link_del(int fd, const char *name)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(b, RTM_DELLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, name);
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

int
nl_link_flags(int fd, int index, unsigned int flags, unsigned int change)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	ifi.ifi_flags = flags & change;
	ifi.ifi_change = change;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

int
nl_link_up(int fd, int index, int up)
{
	return (nl_link_flags(fd, index, up ? IFF_UP : 0, IFF_UP));
}

/* A tcmsg of link index, its parent and handle: the qdisc's and filter's. */
static void
nl_tc_msg(struct nlbuf *b, uint16_t type, uint16_t flags, int index,
    uint32_t parent, uint32_t handle, uint32_t info)
{
	struct tcmsg	tcm;

	memset(&tcm, 0, sizeof(tcm));
	tcm.tcm_family = AF_UNSPEC;
	tcm.tcm_ifindex = index;
	tcm.tcm_parent = parent;
	tcm.tcm_handle = handle;
	tcm.tcm_info = info;
	nl_msg(b, type, NLM_F_REQUEST | NLM_F_ACK | flags, 1, &tcm,
	    sizeof(tcm));
}

int
nl_redirect(int fd, int from, int to)
{
	struct nlbuf		*b;
	struct tc_mirred	 m;
	uint32_t		 skip = TCA_CLS_FLAGS_SKIP_HW;
	size_t			 opt, acts, act, aopt;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	/* Its clsact, and with it every filter it had: none is no fault. */
	nl_tc_msg(b, RTM_DELQDISC, 0, from, TC_H_CLSACT,
	    TC_H_MAKE(TC_H_CLSACT, 0), 0);
	nl_attr_str(b, TCA_KIND, "clsact");
	nl_msg_end(b);
	if (nl_talk(fd, b, 1) != 0 && errno != ENOENT && errno != EINVAL) {
		free(b);
		return (-1);
	}
	memset(b, 0, sizeof(*b));
	nl_tc_msg(b, RTM_NEWQDISC, NLM_F_CREATE | NLM_F_EXCL, from,
	    TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0), 0);
	nl_attr_str(b, TCA_KIND, "clsact");
	nl_msg_end(b);
	/* Every frame in, of any protocol, out of to: stolen, so no more. */
	nl_tc_msg(b, RTM_NEWTFILTER, NLM_F_CREATE | NLM_F_EXCL, from,
	    TC_H_MAKE(TC_H_CLSACT, TC_H_MIN_INGRESS), 0,
	    TC_H_MAKE(1U << 16, htons(ETH_P_ALL)));
	nl_attr_str(b, TCA_KIND, "matchall");
	opt = nl_nest(b, TCA_OPTIONS);
	nl_attr(b, TCA_MATCHALL_FLAGS, &skip, sizeof(skip));
	acts = nl_nest(b, TCA_MATCHALL_ACT);
	act = nl_nest(b, 1);
	nl_attr_str(b, TCA_ACT_KIND, "mirred");
	aopt = nl_nest(b, TCA_ACT_OPTIONS);
	memset(&m, 0, sizeof(m));
	m.action = TC_ACT_STOLEN;
	m.eaction = TCA_EGRESS_REDIR;
	m.ifindex = (uint32_t)to;
	nl_attr(b, TCA_MIRRED_PARMS, &m, sizeof(m));
	nl_nest_end(b, aopt);
	nl_nest_end(b, act);
	nl_nest_end(b, acts);
	nl_nest_end(b, opt);
	nl_msg_end(b);
	rv = nl_talk(fd, b, 2);
	free(b);
	return (rv);
}

int
nl_link_master(int fd, int index, int master)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	uint32_t		 m = (uint32_t)master;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	nl_attr(b, IFLA_MASTER, &m, sizeof(m));
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

int
nl_link_bridge(int fd, const char *name, const uint8_t mac[NL_LINK_MAC])
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	size_t			 info;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, name);
	nl_attr(b, IFLA_ADDRESS, mac, NL_LINK_MAC);
	info = nl_nest(b, IFLA_LINKINFO);
	nl_attr_str(b, IFLA_INFO_KIND, "bridge");
	nl_nest_end(b, info);
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

int
nl_addr_set(int fd, int index, uint32_t addr, int bits)
{
	struct nlbuf		*b;
	struct ifaddrmsg	 ifa;
	uint32_t		 a = htonl(addr);
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	ifa.ifa_prefixlen = (uint8_t)bits;
	ifa.ifa_scope = RT_SCOPE_UNIVERSE;
	ifa.ifa_index = (uint32_t)index;
	nl_msg(b, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_REPLACE, 1, &ifa, sizeof(ifa));
	nl_attr(b, IFA_LOCAL, &a, sizeof(a));
	nl_attr(b, IFA_ADDRESS, &a, sizeof(a));
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

/*
 * IFLA_AF_SPEC's AF_INET, its IFLA_INET_CONF, the one setting: the kernel
 * sets it as its sysctl does (inet_set_link_af).
 */
int
nl_link_inet_conf(int fd, int index, int conf, uint32_t value)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	size_t			 spec, af, cnf;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	spec = nl_nest(b, IFLA_AF_SPEC);
	af = nl_nest(b, AF_INET);
	cnf = nl_nest(b, IFLA_INET_CONF);
	nl_attr(b, (uint16_t)conf, &value, sizeof(value));
	nl_nest_end(b, cnf);
	nl_nest_end(b, af);
	nl_nest_end(b, spec);
	nl_msg_end(b);
	rv = nl_talk(fd, b, 1);
	free(b);
	return (rv);
}

int
nl_neigh_parse(const struct nlmsghdr *h, struct nl_neigh *n)
{
	const struct ndmsg	*ndm;
	const struct rtattr	*a;
	struct nda_cacheinfo	 ci;
	int			 len, dst = 0, mac = 0;

	memset(n, 0, sizeof(*n));
	n->age = UINT32_MAX;
	if (h->nlmsg_type != RTM_NEWNEIGH ||
	    h->nlmsg_len < NLMSG_LENGTH(sizeof(*ndm)))
		return (-1);
	ndm = NLMSG_DATA(h);
	if (ndm->ndm_family != AF_INET || ndm->ndm_ifindex <= 0)
		return (-1);
	n->index = ndm->ndm_ifindex;
	len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(*ndm)));
	for (a = (const struct rtattr *)((const uint8_t *)ndm +
	    NLMSG_ALIGN(sizeof(*ndm))); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		switch (a->rta_type) {
		case NDA_DST:
			dst = RTA_PAYLOAD(a) == sizeof(n->addr);
			if (dst)
				memcpy(&n->addr, RTA_DATA(a), sizeof(n->addr));
			break;
		case NDA_LLADDR:
			mac = RTA_PAYLOAD(a) == NL_LINK_MAC;
			if (mac)
				memcpy(n->mac, RTA_DATA(a), NL_LINK_MAC);
			break;
		case NDA_CACHEINFO:
			if (RTA_PAYLOAD(a) >= sizeof(ci)) {
				memcpy(&ci, RTA_DATA(a), sizeof(ci));
				n->age = ci.ndm_updated;
			}
			break;
		default:
			break;
		}
	}
	return (dst && mac ? 0 : -1);
}

/*
 * A dump's reads: the kernel fills one at each, from its table, so a few
 * hold NL_NEIGH_MAX; the cap only keeps a dump from going on for ever.
 */
#define NL_DUMP_READS	64

int
nl_neigh_dump(int index, struct nl_neigh *v, int max)
{
	static uint8_t	 r[32768];
	struct nlbuf	 b;
	struct ndmsg	 ndm;
	struct nlmsghdr	*h;
	struct pollfd	 p;
	ssize_t		 n;
	int		 fd, len, reads, got = 0, done = 0;

	memset(&b, 0, sizeof(b));
	memset(&ndm, 0, sizeof(ndm));
	ndm.ndm_family = AF_INET;
	ndm.ndm_ifindex = index;
	nl_msg(&b, RTM_GETNEIGH, NLM_F_REQUEST | NLM_F_DUMP, 1, &ndm,
	    sizeof(ndm));
	nl_msg_end(&b);
	if (b.over || (fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	if (send(fd, b.buf, b.len, 0) != (ssize_t)b.len) {
		(void)close(fd);
		return (-1);
	}
	p.fd = fd;
	p.events = POLLIN;
	for (reads = 0; done == 0 && reads < NL_DUMP_READS; reads++) {
		if (poll(&p, 1, 1000) != 1 ||
		    (n = recv(fd, r, sizeof(r), MSG_TRUNC)) <= 0 ||
		    (size_t)n > sizeof(r))
			break;
		len = (int)n;
		for (h = (struct nlmsghdr *)r; done == 0 && NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type == NLMSG_DONE)
				done = 1;
			else if (h->nlmsg_type == NLMSG_ERROR)
				done = -1;
			else if (got < max && nl_neigh_parse(h, &v[got]) == 0 &&
			    v[got].index == index)
				got++;
		}
	}
	(void)close(fd);
	return (done == 1 ? got : -1);
}

int
nl_neigh_by_mac(const struct nl_neigh *v, int n, const uint8_t *mac)
{
	int	i, at = -1;

	for (i = 0; i < n; i++)
		if (memcmp(v[i].mac, mac, NL_LINK_MAC) == 0 &&
		    (at == -1 || v[i].age < v[at].age))
			at = i;
	return (at);
}
