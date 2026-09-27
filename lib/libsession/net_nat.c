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
#include "net_nl.h"
#include "net_tap.h"

#include <sys/socket.h>

#include <netinet/in.h>			/* htonl, htons */
#include <linux/netlink.h>
#include <linux/netfilter.h>		/* NF_INET_POST_ROUTING, NFPROTO_IPV4 */
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netfilter/nf_conntrack_common.h>	/* NF_CT_STATE_BIT */

#include <errno.h>
#include <string.h>
#include <unistd.h>

#define NAT_TABLE	"swm-nat"
#define NAT_CHAIN_POST	"postrouting"
#define NAT_CHAIN_FWD	"forward"
#define NAT_CHAIN_IN	"input"
#define NAT_CHAIN_UPIN	"uplink-in"	/* net_nat_uplink_close */
#define NAT_CHAIN_UPFWD	"uplink-fwd"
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

#define SRCNAT_PRIO	100		/* NF_IP_PRI_NAT_SRC */
#define FILTER_PRIO	0		/* NF_IP_PRI_FILTER */

/*
 * Start an nftables message: its nlmsghdr and nfgenmsg (net_nl.h builds
 * the rest).
 */
static void
nat_msg(struct nlbuf *b, uint16_t type, uint16_t flags, uint32_t seq,
    uint8_t family, uint16_t res_id)
{
	struct nfgenmsg	nfg;

	memset(&nfg, 0, sizeof(nfg));
	nfg.nfgen_family = family;
	nfg.version = NFNETLINK_V0;
	nfg.res_id = htons(res_id);
	nl_msg(b, type, flags, seq, &nfg, sizeof(nfg));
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

/*
 * bitwise: reg1 &= mask.  The mask is laid out as the register holds the
 * value: packet byte order for a payload load, host order for ct state.
 */
static void
expr_bitwise(struct nlbuf *b, uint32_t mask)
{
	uint32_t	zero = 0;
	size_t		e = expr_begin(b, "bitwise");
	size_t		data = nl_nest(b, NFTA_EXPR_DATA);
	size_t		m, x;

	nl_attr_be32(b, NFTA_BITWISE_SREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_BITWISE_DREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_BITWISE_LEN, 4);
	m = nl_nest(b, NFTA_BITWISE_MASK);
	nl_attr(b, NFTA_DATA_VALUE, &mask, sizeof(mask));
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
 * Match the input interface by name: meta loads the full name (NUL-
 * padded) into reg1, and a cmp of only the first `len` bytes compares only
 * those.  So `len` = strlen matches a prefix, and strlen + 1 (the NUL too)
 * matches the whole name.  `op` is EQ or NEQ.
 */
static void
match_iif(struct nlbuf *b, const char *name, uint16_t len, uint32_t op)
{
	expr_meta_iif(b);
	expr_cmp(b, op, name, len);
}

/*
 * Match a packet that is no reply: ct loads the conntrack state bits into
 * reg1 (host byte order, as the kernel keeps them), and any of NEW,
 * INVALID or UNTRACKED set is a match.  What passes is ESTABLISHED or
 * RELATED: replies, and the ICMP errors about a known flow (an ICMP
 * redirect about an unknown one is INVALID, and dropped).
 */
static void
match_ct_unsolicited(struct nlbuf *b)
{
	uint32_t	bits = NF_CT_STATE_BIT(IP_CT_NEW) |
			    NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT;
	uint32_t	zero = 0;
	size_t		e = expr_begin(b, "ct");
	size_t		data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_CT_KEY, NFT_CT_STATE);
	nl_attr_be32(b, NFTA_CT_DREG, NFT_REG_1);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
	expr_bitwise(b, bits);
	expr_cmp(b, NFT_CMP_NEQ, &zero, sizeof(zero));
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
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWTABLE,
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

	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWCHAIN,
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
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELRULE, req, seq,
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

	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE,
	    req | NLM_F_CREATE, seq, NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_RULE_CHAIN, chain);
	exprs = nl_nest(b, NFTA_RULE_EXPRESSIONS);
	if (iif != NULL)
		match_iif(b, iif, (uint16_t)strlen(iif), NFT_CMP_EQ);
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

/*
 * Close the batch, send it, and collect the `want` acks (nl_talk): a
 * failure of any message fails the whole transaction.  0 when every
 * message was acked.
 */
static int
nat_commit(struct nlbuf *b, uint32_t seq, int want)
{
	int	fd, rv;

	/* Batch end: commit the transaction. */
	nat_msg(b, NFNL_MSG_BATCH_END, NLM_F_REQUEST, seq, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(b);
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	if (fd == -1)
		return (-1);
	rv = nl_talk(fd, b, want);
	(void)close(fd);
	return (rv);
}

/* Batch begin: the transaction frame for the nftables subsystem. */
static void
nat_begin(struct nlbuf *b, uint32_t seq)
{
	memset(b, 0, sizeof(*b));
	nat_msg(b, NFNL_MSG_BATCH_BEGIN, NLM_F_REQUEST, seq, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(b);
}

int
net_nat_ensure(void)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;

	nat_begin(&b, seq++);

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
	    NET_TAP_BASE, NET_TAP_BLOCK_MASK, NFT_CMP_EQ, 0, 0, 0);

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
	    NET_TAP_BASE, NET_TAP_BLOCK_MASK, NFT_CMP_NEQ, 0, 0, 1);
	/* guest -> guest */
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, TAP_PREFIX,
	    0, 0, 0, NET_TAP_BASE, NET_TAP_BLOCK_MASK, 1);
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
	return (nat_commit(&b, seq, 15));
}

/*
 * A rule of the uplink chains: the ingress interface is NOT `iif` (its
 * first `len` bytes), and the packet is no reply (it opens a connection,
 * or conntrack cannot place it) -- drop it.
 */
static void
uplink_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint16_t len)
{
	size_t	exprs;

	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE,
	    req | NLM_F_CREATE, seq, NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_RULE_CHAIN, chain);
	exprs = nl_nest(b, NFTA_RULE_EXPRESSIONS);
	match_iif(b, iif, len, NFT_CMP_NEQ);
	match_ct_unsolicited(b);
	expr_drop(b);
	nl_nest_end(b, exprs);
	nl_msg_end(b);
}

int
net_nat_uplink_close(void)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);

	/*
	 * Input: nothing but loopback opens a connection to this host.  A
	 * reply to one the host opened is not new and comes in.  DHCP rides
	 * a packet socket, ahead of this hook.  (A tap is dropped whole by
	 * the input chain of net_nat_ensure.)  "lo" with its NUL: the name,
	 * not a prefix.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_UPIN, NAT_TYPE_FILTER,
	    NF_INET_LOCAL_IN, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_UPIN);
	uplink_rule(&b, req, seq++, NAT_CHAIN_UPIN, "lo", sizeof("lo"));

	/*
	 * Forward: nothing but a guest tap opens a connection through this
	 * host.  A LAN host routing the guest block via the dom0 reaches no
	 * guest; replies to what the guests opened are not new.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_UPFWD, NAT_TYPE_FILTER,
	    NF_INET_FORWARD, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_UPFWD);
	uplink_rule(&b, req, seq++, NAT_CHAIN_UPFWD, TAP_PREFIX,
	    (uint16_t)strlen(TAP_PREFIX));

	/* The table, two chains, two flushes, two rules: seven acks. */
	return (nat_commit(&b, seq, 7));
}
