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
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include <errno.h>
#include <poll.h>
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

/*
 * One RTM_NEWLINK message h into l: its index, name, type, flags, master,
 * carrier, carrier_up_count and MACs -- a MAC only at exactly ETH_ALEN,
 * zeros otherwise (the kernel omits IFLA_PERM_ADDRESS when it has none).
 * 0, or -1 when h is no link.
 */
static int
link_parse(const struct nlmsghdr *h, struct nl_link *l)
{
	const struct ifinfomsg	*ifi;
	const struct rtattr	*a;
	size_t			 n;
	int			 len;

	memset(l, 0, sizeof(*l));
	l->carrier = -1;
	l->ups = -1;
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
		default:
			break;
		}
	}
	return (l->name[0] == '\0' ? -1 : 0);
}

/*
 * A request's replies into l[0..max): one RTM_GETLINK (a dump when dump),
 * read to NLMSG_DONE or the one answer.  The kernel answers inside the
 * send, so no read waits.  The count, or -1.
 */
static int
link_ask(struct nlbuf *b, int dump, struct nl_link *l, int max,
    int (*keep)(const struct nl_link *, void *), void *arg)
{
	static uint8_t	 r[32768];
	struct nl_link	 one;
	struct nlmsghdr	*h;
	ssize_t		 n;
	int		 fd, len, got = 0, done = 0, over = 0;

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
				got = -1;	/* no such link, or refused */
				done = 1;
				break;
			}
			if (got < 0 || link_parse(h, &one) != 0 ||
			    (keep != NULL && !keep(&one, arg)))
				continue;
			if (got >= max)
				over = 1;	/* never dropped unsaid */
			else
				l[got++] = one;
			if (!dump)
				done = 1;
		}
	}
	(void)close(fd);
	return (over ? -1 : got);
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
	return (link_ask(&b, 0, l, 1, NULL, NULL) == 1 ? 0 : -1);
}

int
nl_link_all(struct nl_link *l, int max,
    int (*keep)(const struct nl_link *, void *), void *arg)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi;

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(&b, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 1, &ifi,
	    sizeof(ifi));
	nl_msg_end(&b);
	return (link_ask(&b, 1, l, max, keep, arg));
}

int
nl_route_parse(const struct nlmsghdr *h, struct nl_route *r)
{
	const struct rtmsg	*rtm;
	const struct rtattr	*a;
	int			 len;

	memset(r, 0, sizeof(*r));
	if (h->nlmsg_type != RTM_NEWROUTE ||
	    h->nlmsg_len < NLMSG_LENGTH(sizeof(*rtm)))
		return (-1);
	rtm = NLMSG_DATA(h);
	if (rtm->rtm_family != AF_INET)
		return (-1);
	r->type = rtm->rtm_type;
	len = (int)RTM_PAYLOAD(h);
	for (a = RTM_RTA(rtm); RTA_OK(a, len); a = RTA_NEXT(a, len))
		if (a->rta_type == RTA_OIF &&
		    RTA_PAYLOAD(a) == sizeof(uint32_t))
			r->oif = (int)*(const uint32_t *)RTA_DATA(a);
	return (0);
}

int
nl_route_get(uint32_t dst, struct nl_route *r)
{
	static uint8_t		 buf[4096];
	struct nlbuf		 b;
	struct rtmsg		 rtm;
	struct nlmsghdr		*h;
	ssize_t			 n = 0;
	int			 fd, len, rv = -1, e = EPROTO;

	memset(&b, 0, sizeof(b));
	memset(&rtm, 0, sizeof(rtm));
	rtm.rtm_family = AF_INET;
	rtm.rtm_dst_len = 32;
	nl_msg(&b, RTM_GETROUTE, NLM_F_REQUEST, 1, &rtm, sizeof(rtm));
	nl_attr_be32(&b, RTA_DST, dst);
	nl_msg_end(&b);
	if (b.over || (fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	/* The kernel answers inside the send, as link_ask's does. */
	if (send(fd, b.buf, b.len, 0) != (ssize_t)b.len ||
	    (n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC)) <= 0 ||
	    (size_t)n > sizeof(buf)) {
		e = n > 0 ? EMSGSIZE : errno;
		(void)close(fd);
		errno = e;
		return (-1);
	}
	(void)close(fd);
	len = (int)n;
	for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
	    h = NLMSG_NEXT(h, len)) {
		if (h->nlmsg_type == NLMSG_ERROR &&
		    h->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
			e = -((const struct nlmsgerr *)NLMSG_DATA(h))->error;
			break;
		}
		if (nl_route_parse(h, r) == 0) {
			rv = 0;
			break;
		}
	}
	if (rv != 0)
		errno = e != 0 ? e : EPROTO;
	return (rv);
}
