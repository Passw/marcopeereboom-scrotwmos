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

#include "net_nat.h"

#include <sys/socket.h>

#include <netinet/in.h>			/* htonl, htons */
#include <linux/netlink.h>
#include <linux/netfilter.h>		/* NF_INET_POST_ROUTING, NFPROTO_IPV4 */
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#define NAT_TABLE	"swm-nat"
#define NAT_CHAIN	"postrouting"
#define NAT_TYPE	"nat"
#define NAT_MASQ	"masq"

/*
 * 100.64.0.0/10 as host-order integers; htonl() lays them out in packet
 * order at use.  RFC 6598 shared space, chosen so a guest subnet does
 * not clash with a host RFC 1918 LAN -- a host that is itself behind
 * carrier-grade NAT could already route 100.64/10, the one place this
 * choice is not free.
 */
#define GUEST_NET	0x64400000U	/* 100.64.0.0 */
#define GUEST_MASK	0xFFC00000U	/* /10 */

#define NLBUF_MAX	2048		/* the whole batch is well under this */
#define SRCNAT_PRIO	100		/* NF_IP_PRI_NAT_SRC */
#define NAT_ACK_READS	16		/* far more reads than four acks need */

/*
 * A message under construction: a byte buffer, the running length, and
 * the offset of the nlmsghdr being built so its length can be patched
 * when the message is finished.  "over" latches once anything would not
 * fit, so a builder never writes past the buffer and the overflow is
 * caught once at the end rather than checked at every append.
 */
struct nlbuf {
	uint8_t		buf[NLBUF_MAX];
	size_t		len;
	size_t		msg;		/* current nlmsghdr offset */
	int		over;
};

/* Reserve n aligned bytes; NULL if they will not fit. */
static void *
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

/* Start a netlink message; its length is patched by nl_msg_end(). */
static void
nl_msg(struct nlbuf *b, uint16_t type, uint16_t flags, uint32_t seq,
    uint8_t family, uint16_t res_id)
{
	struct nlmsghdr	*nlh;
	struct nfgenmsg	*nfg;

	b->msg = b->len;
	nlh = nl_put(b, sizeof(*nlh));
	if (nlh != NULL) {
		nlh->nlmsg_type = type;
		nlh->nlmsg_flags = flags;
		nlh->nlmsg_seq = seq;
	}
	nfg = nl_put(b, sizeof(*nfg));
	if (nfg != NULL) {
		nfg->nfgen_family = family;
		nfg->version = NFNETLINK_V0;
		nfg->res_id = htons(res_id);
	}
}

static void
nl_msg_end(struct nlbuf *b)
{
	struct nlmsghdr	*nlh;

	if (b->over)
		return;
	nlh = (struct nlmsghdr *)(b->buf + b->msg);
	nlh->nlmsg_len = (uint32_t)(b->len - b->msg);
}

/* Append one attribute with a raw payload. */
static void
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

static void
nl_attr_str(struct nlbuf *b, uint16_t type, const char *s)
{
	nl_attr(b, type, s, (uint16_t)(strlen(s) + 1));
}

static void
nl_attr_be32(struct nlbuf *b, uint16_t type, uint32_t v)
{
	uint32_t	n = htonl(v);

	nl_attr(b, type, &n, sizeof(n));
}

/*
 * Open a nested attribute; returns its header offset for nl_nest_end().
 * The nest flag is what the kernel's nftables parser expects.
 */
static size_t
nl_nest(struct nlbuf *b, uint16_t type)
{
	struct nlattr	*a;
	size_t		 off = b->len;

	a = nl_put(b, NLA_HDRLEN);
	if (a != NULL)
		a->nla_type = (uint16_t)(type | NLA_F_NESTED);
	return (off);
}

static void
nl_nest_end(struct nlbuf *b, size_t off)
{
	struct nlattr	*a;

	if (b->over)
		return;
	a = (struct nlattr *)(b->buf + off);
	a->nla_len = (uint16_t)(b->len - off);
}

/* One expression: a NFTA_LIST_ELEM wrapping its name and its data nest. */
static size_t
expr_begin(struct nlbuf *b, const char *name)
{
	size_t	elem = nl_nest(b, NFTA_LIST_ELEM);

	nl_attr_str(b, NFTA_EXPR_NAME, name);
	return (elem);
}

int
net_nat_ensure(void)
{
	struct nlbuf	b;
	size_t		exprs, e, data;
	uint32_t	seq = 1;
	uint32_t	mask, net, zero = 0;
	int		fd, acked = 0, rv = -1, spins;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	uint8_t		rbuf[4096];

	memset(&b, 0, sizeof(b));
	mask = htonl(GUEST_MASK);
	net = htonl(GUEST_NET);

	/* Batch begin: the transaction frame for the nftables subsystem. */
	nl_msg(&b, NFNL_MSG_BATCH_BEGIN, NLM_F_REQUEST, seq++, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);

	/* The table: ip family, created if absent. */
	nl_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWTABLE,
	    req | NLM_F_CREATE, seq++, NFPROTO_IPV4, 0);
	nl_attr_str(&b, NFTA_TABLE_NAME, NAT_TABLE);
	nl_msg_end(&b);

	/* The postrouting nat chain, created if absent. */
	nl_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWCHAIN,
	    req | NLM_F_CREATE, seq++, NFPROTO_IPV4, 0);
	nl_attr_str(&b, NFTA_CHAIN_TABLE, NAT_TABLE);
	nl_attr_str(&b, NFTA_CHAIN_NAME, NAT_CHAIN);
	e = nl_nest(&b, NFTA_CHAIN_HOOK);
	nl_attr_be32(&b, NFTA_HOOK_HOOKNUM, NF_INET_POST_ROUTING);
	nl_attr_be32(&b, NFTA_HOOK_PRIORITY, SRCNAT_PRIO);
	nl_nest_end(&b, e);
	nl_attr_str(&b, NFTA_CHAIN_TYPE, NAT_TYPE);
	nl_msg_end(&b);

	/* Flush the chain: idempotence, so exactly one rule remains. */
	nl_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELRULE, req, seq++,
	    NFPROTO_IPV4, 0);
	nl_attr_str(&b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(&b, NFTA_RULE_CHAIN, NAT_CHAIN);
	nl_msg_end(&b);

	/* The rule: ip saddr 100.64.0.0/10 masquerade. */
	nl_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE,
	    req | NLM_F_CREATE, seq++, NFPROTO_IPV4, 0);
	nl_attr_str(&b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(&b, NFTA_RULE_CHAIN, NAT_CHAIN);
	exprs = nl_nest(&b, NFTA_RULE_EXPRESSIONS);

	/* payload: load IPv4 saddr (offset 12, len 4) into reg 1. */
	e = expr_begin(&b, "payload");
	data = nl_nest(&b, NFTA_EXPR_DATA);
	nl_attr_be32(&b, NFTA_PAYLOAD_DREG, NFT_REG_1);
	nl_attr_be32(&b, NFTA_PAYLOAD_BASE, NFT_PAYLOAD_NETWORK_HEADER);
	nl_attr_be32(&b, NFTA_PAYLOAD_OFFSET, 12);
	nl_attr_be32(&b, NFTA_PAYLOAD_LEN, 4);
	nl_nest_end(&b, data);
	nl_nest_end(&b, e);

	/* bitwise: reg1 &= /10 mask. */
	e = expr_begin(&b, "bitwise");
	data = nl_nest(&b, NFTA_EXPR_DATA);
	nl_attr_be32(&b, NFTA_BITWISE_SREG, NFT_REG_1);
	nl_attr_be32(&b, NFTA_BITWISE_DREG, NFT_REG_1);
	nl_attr_be32(&b, NFTA_BITWISE_LEN, 4);
	{
		size_t	m = nl_nest(&b, NFTA_BITWISE_MASK);

		nl_attr(&b, NFTA_DATA_VALUE, &mask, sizeof(mask));
		nl_nest_end(&b, m);
	}
	{
		size_t	x = nl_nest(&b, NFTA_BITWISE_XOR);

		nl_attr(&b, NFTA_DATA_VALUE, &zero, sizeof(zero));
		nl_nest_end(&b, x);
	}
	nl_nest_end(&b, data);
	nl_nest_end(&b, e);

	/* cmp: reg1 == 100.64.0.0. */
	e = expr_begin(&b, "cmp");
	data = nl_nest(&b, NFTA_EXPR_DATA);
	nl_attr_be32(&b, NFTA_CMP_SREG, NFT_REG_1);
	nl_attr_be32(&b, NFTA_CMP_OP, NFT_CMP_EQ);
	{
		size_t	d = nl_nest(&b, NFTA_CMP_DATA);

		nl_attr(&b, NFTA_DATA_VALUE, &net, sizeof(net));
		nl_nest_end(&b, d);
	}
	nl_nest_end(&b, data);
	nl_nest_end(&b, e);

	/* masq: source NAT to the outgoing interface's address. */
	e = expr_begin(&b, NAT_MASQ);
	data = nl_nest(&b, NFTA_EXPR_DATA);
	nl_nest_end(&b, data);		/* plain masquerade: no attributes */
	nl_nest_end(&b, e);

	nl_nest_end(&b, exprs);
	nl_msg_end(&b);

	/* Batch end: commit the transaction. */
	nl_msg(&b, NFNL_MSG_BATCH_END, NLM_F_REQUEST, seq++, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);

	if (b.over)
		return (-1);

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	if (fd == -1)
		return (-1);
	if (send(fd, b.buf, b.len, 0) != (ssize_t)b.len)
		goto out;

	/*
	 * The four acked messages (table, chain, flush, rule) each answer
	 * with an NLMSG_ERROR: zero is an ack, negative is a failure the
	 * whole ensure fails on.  Read until all four ack or one fails; the
	 * per-poll timeout and the read cap both keep it from blocking or
	 * spinning for ever, even though the only peer is the kernel.
	 */
	for (spins = 0; spins < NAT_ACK_READS; spins++) {
		struct nlmsghdr	*nlh;
		struct nlmsgerr	*nlerr;
		struct pollfd	 pfd;
		ssize_t		 n;
		int		 len;

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 5000) <= 0)
			goto out;
		n = recv(fd, rbuf, sizeof(rbuf), 0);
		if (n <= 0)
			goto out;
		len = (int)n;
		for (nlh = (struct nlmsghdr *)rbuf; NLMSG_OK(nlh, len);
		    nlh = NLMSG_NEXT(nlh, len)) {
			if (nlh->nlmsg_type != NLMSG_ERROR)
				continue;
			nlerr = NLMSG_DATA(nlh);
			if (nlerr->error != 0)
				goto out;	/* kernel refused a message */
			if (++acked >= 4) {
				rv = 0;
				goto out;
			}
		}
	}
out:
	(void)close(fd);
	return (rv);
}
