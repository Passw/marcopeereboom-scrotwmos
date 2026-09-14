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
#define NAT_CHAIN_POST	"postrouting"
#define NAT_CHAIN_FWD	"forward"
#define NAT_CHAIN_IN	"input"
#define NAT_TYPE_NAT	"nat"
#define NAT_TYPE_FILTER	"filter"

/*
 * The tap-name prefix net_tap gives every guest tap ("swmt%u").  Rules
 * key on the ingress interface, not the source address, so a guest
 * cannot dodge them by spoofing its source.
 */
#define TAP_PREFIX	"swmt"

/* Local ranges a nat guest must not be able to reach. */
#define LAN10_NET	0x0A000000U	/* 10.0.0.0/8 */
#define LAN10_MASK	0xFF000000U
#define LAN172_NET	0xAC100000U	/* 172.16.0.0/12 */
#define LAN172_MASK	0xFFF00000U
#define LAN192_NET	0xC0A80000U	/* 192.168.0.0/16 */
#define LAN192_MASK	0xFFFF0000U
#define LAN169_NET	0xA9FE0000U	/* 169.254.0.0/16 link-local/metadata */
#define LAN169_MASK	0xFFFF0000U

/*
 * 100.64.0.0/10 as host-order integers; htonl() lays them out in packet
 * order at use.  RFC 6598 shared space, chosen so a guest subnet does
 * not clash with a host RFC 1918 LAN -- a host that is itself behind
 * carrier-grade NAT could already route 100.64/10, the one place this
 * choice is not free.
 */
#define GUEST_NET	0x64400000U	/* 100.64.0.0 */
#define GUEST_MASK	0xFFC00000U	/* /10 */

#define NLBUF_MAX	8192		/* the whole batch is well under this */
#define SRCNAT_PRIO	100		/* NF_IP_PRI_NAT_SRC */
#define FILTER_PRIO	0		/* NF_IP_PRI_FILTER */
#define NAT_ACK_READS	16		/* far more reads than the acks need */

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

/* payload: load the 4-byte field at `offset` of the network header. */
static void
expr_payload(struct nlbuf *b, uint32_t offset)
{
	size_t	e = expr_begin(b, "payload");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_PAYLOAD_DREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_PAYLOAD_BASE, NFT_PAYLOAD_NETWORK_HEADER);
	nl_attr_be32(b, NFTA_PAYLOAD_OFFSET, offset);
	nl_attr_be32(b, NFTA_PAYLOAD_LEN, 4);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/* bitwise: reg1 &= mask (mask already in packet byte order). */
static void
expr_bitwise(struct nlbuf *b, uint32_t mask_be)
{
	uint32_t	zero = 0;
	size_t		e = expr_begin(b, "bitwise");
	size_t		data = nl_nest(b, NFTA_EXPR_DATA);
	size_t		m, x;

	nl_attr_be32(b, NFTA_BITWISE_SREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_BITWISE_DREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_BITWISE_LEN, 4);
	m = nl_nest(b, NFTA_BITWISE_MASK);
	nl_attr(b, NFTA_DATA_VALUE, &mask_be, sizeof(mask_be));
	nl_nest_end(b, m);
	x = nl_nest(b, NFTA_BITWISE_XOR);
	nl_attr(b, NFTA_DATA_VALUE, &zero, sizeof(zero));
	nl_nest_end(b, x);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/* cmp: reg1 `op` the `len` bytes of `data` (data in packet byte order). */
static void
expr_cmp(struct nlbuf *b, uint32_t op, const void *data, uint16_t len)
{
	size_t	e = expr_begin(b, "cmp");
	size_t	ed = nl_nest(b, NFTA_EXPR_DATA);
	size_t	d;

	nl_attr_be32(b, NFTA_CMP_SREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_CMP_OP, op);
	d = nl_nest(b, NFTA_CMP_DATA);
	nl_attr(b, NFTA_DATA_VALUE, data, len);
	nl_nest_end(b, d);
	nl_nest_end(b, ed);
	nl_nest_end(b, e);
}

/* Match the address field at `offset` against net/mask (op EQ or NEQ). */
static void
match_addr(struct nlbuf *b, uint32_t offset, uint32_t net, uint32_t mask,
    uint32_t op)
{
	uint32_t	net_be = htonl(net);

	expr_payload(b, offset);
	expr_bitwise(b, htonl(mask));
	expr_cmp(b, op, &net_be, sizeof(net_be));
}

/* meta: load the input interface name into reg1. */
static void
expr_meta_iif(struct nlbuf *b)
{
	size_t	e = expr_begin(b, "meta");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_META_KEY, NFT_META_IIFNAME);
	nl_attr_be32(b, NFTA_META_DREG, NFT_REG_1);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/*
 * Match the input interface by name prefix: meta loads the full name
 * (NUL-padded) into reg1, and a cmp of only the prefix bytes compares
 * only those, so any interface whose name starts with `prefix` matches.
 */
static void
match_iif(struct nlbuf *b, const char *prefix)
{
	expr_meta_iif(b);
	expr_cmp(b, NFT_CMP_EQ, prefix, (uint16_t)strlen(prefix));
}

/* masq: source NAT to the outgoing interface's address. */
static void
expr_masq(struct nlbuf *b)
{
	size_t	e = expr_begin(b, "masq");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_nest_end(b, data);		/* plain masquerade: no attributes */
	nl_nest_end(b, e);
}

/* immediate: the terminal verdict drop. */
static void
expr_drop(struct nlbuf *b)
{
	size_t	e = expr_begin(b, "immediate");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);
	size_t	v, vd;

	nl_attr_be32(b, NFTA_IMMEDIATE_DREG, NFT_REG_VERDICT);
	v = nl_nest(b, NFTA_IMMEDIATE_DATA);
	vd = nl_nest(b, NFTA_DATA_VERDICT);
	nl_attr_be32(b, NFTA_VERDICT_CODE, (uint32_t)NF_DROP);
	nl_nest_end(b, vd);
	nl_nest_end(b, v);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/* IP-family table message with just the table name. */
static void
nat_table(struct nlbuf *b, uint16_t req, uint32_t seq)
{
	nl_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWTABLE,
	    req | NLM_F_CREATE, seq, NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_TABLE_NAME, NAT_TABLE);
	nl_msg_end(b);
}

/* A base chain of the given type at the given hook and priority. */
static void
nat_chain(struct nlbuf *b, uint16_t req, uint32_t seq, const char *name,
    const char *type, uint32_t hook, uint32_t prio)
{
	size_t	h;

	nl_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWCHAIN,
	    req | NLM_F_CREATE, seq, NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_CHAIN_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_CHAIN_NAME, name);
	h = nl_nest(b, NFTA_CHAIN_HOOK);
	nl_attr_be32(b, NFTA_HOOK_HOOKNUM, hook);
	nl_attr_be32(b, NFTA_HOOK_PRIORITY, prio);
	nl_nest_end(b, h);
	nl_attr_str(b, NFTA_CHAIN_TYPE, type);
	nl_msg_end(b);
}

/* Flush a chain: a handle-less DELRULE removes all its rules. */
static void
nat_flush(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain)
{
	nl_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELRULE, req, seq,
	    NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_RULE_CHAIN, chain);
	nl_msg_end(b);
}

/*
 * A rule.  When iif is set, match the ingress interface by that prefix;
 * when smask is non-zero, match ip saddr snet/smask with sop (EQ or
 * NEQ); when dmask is non-zero, match ip daddr dnet/dmask (EQ).  Then
 * masquerade, or drop.  Nets/masks are host order.
 */
static void
nat_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint32_t snet, uint32_t smask, uint32_t sop,
    uint32_t dnet, uint32_t dmask, int drop)
{
	size_t	exprs;

	nl_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE,
	    req | NLM_F_CREATE, seq, NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_RULE_CHAIN, chain);
	exprs = nl_nest(b, NFTA_RULE_EXPRESSIONS);
	if (iif != NULL)
		match_iif(b, iif);
	if (smask != 0)
		match_addr(b, 12, snet, smask, sop);	/* ip saddr */
	if (dmask != 0)
		match_addr(b, 16, dnet, dmask, NFT_CMP_EQ);	/* ip daddr */
	if (drop)
		expr_drop(b);
	else
		expr_masq(b);
	nl_nest_end(b, exprs);
	nl_msg_end(b);
}

int
net_nat_ensure(void)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	int		fd, acked = 0, want, rv = -1, spins;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	uint8_t		rbuf[4096];

	memset(&b, 0, sizeof(b));

	/* Batch begin: the transaction frame for the nftables subsystem. */
	nl_msg(&b, NFNL_MSG_BATCH_BEGIN, NLM_F_REQUEST, seq++, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);

	/* The table, created if absent. */
	nat_table(&b, req, seq++);

	/*
	 * Postrouting nat: masquerade the guest block out the uplink.  Flush
	 * first so the single rule is idempotent across launches.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_POST, NAT_TYPE_NAT,
	    NF_INET_POST_ROUTING, SRCNAT_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_POST);
	nat_rule(&b, req, seq++, NAT_CHAIN_POST, NULL,
	    GUEST_NET, GUEST_MASK, NFT_CMP_EQ, 0, 0, 0);

	/*
	 * Input filter: a nat guest reaches no host service at all.  Anything
	 * arriving on a guest tap and destined to a host-local address takes
	 * the input hook, which the forward chain never sees, so it is dropped
	 * here.  Keyed on the ingress tap, so a spoofed source cannot dodge it.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_IN, NAT_TYPE_FILTER,
	    NF_INET_LOCAL_IN, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_IN);
	nat_rule(&b, req, seq++, NAT_CHAIN_IN, TAP_PREFIX, 0, 0, 0, 0, 0, 1);

	/*
	 * Forward filter: a nat guest reaches the internet but nothing local.
	 * All rules key on the ingress tap.  Drop a spoofed source (not the
	 * guest block), guest -> guest, and guest -> any local net; everything
	 * else from a tap falls through and is masqueraded.  The chain policy
	 * stays accept, so non-guest forwarding is untouched.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_FWD, NAT_TYPE_FILTER,
	    NF_INET_FORWARD, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_FWD);
	/* a source that is not the guest block: spoofed */
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    GUEST_NET, GUEST_MASK, NFT_CMP_NEQ, 0, 0, 1);
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    0, 0, 0, GUEST_NET, GUEST_MASK, 1);		/* guest -> guest */
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    0, 0, 0, LAN10_NET, LAN10_MASK, 1);		/* -> 10.0.0.0/8 */
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    0, 0, 0, LAN172_NET, LAN172_MASK, 1);	/* -> 172.16.0.0/12 */
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    0, 0, 0, LAN192_NET, LAN192_MASK, 1);	/* -> 192.168.0.0/16 */
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    0, 0, 0, LAN169_NET, LAN169_MASK, 1);	/* -> 169.254.0.0/16 */

	/*
	 * The acked messages: the table, three chains, three flushes, and
	 * eight rules -- fifteen NLMSG_ERROR replies to collect.
	 */
	want = 15;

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
	 * Each acked message answers with an NLMSG_ERROR: zero is an ack,
	 * negative is a failure the whole ensure fails on.  Read until all
	 * `want` ack or one fails; the per-poll timeout and the read cap both
	 * keep it from blocking or spinning for ever, though the only peer is
	 * the kernel.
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
			if (++acked >= want) {
				rv = 0;
				goto out;
			}
		}
	}
out:
	(void)close(fd);
	return (rv);
}
