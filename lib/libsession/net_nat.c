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
#include "net_ntp.h"		/* NET_NTP_UID */
#include "net_dhcp.h"		/* a lease, for its rules */
#include "session.h"		/* SESSION_REACH_* */

#include <sys/socket.h>
#include <net/if.h>			/* IFF_LOOPBACK */

#include <netinet/in.h>			/* htonl, htons */
#include <linux/netlink.h>
#include <linux/rtnetlink.h>		/* RTA_OK: an attribute walk */
#include <linux/netfilter.h>		/* NF_INET_POST_ROUTING, NFPROTO_IPV4 */
#include <linux/netfilter_ipv4.h>	/* NF_IP_PRI_NAT_DST */
#include <linux/netfilter_bridge.h>	/* NF_BR_PRE_ROUTING */
#include <linux/if_ether.h>		/* ETH_P_IP, ETH_P_ARP */
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netfilter/nf_conntrack_common.h>	/* NF_CT_STATE_BIT */
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netfilter/nf_nat.h>	/* NF_NAT_RANGE_PROTO_RANDOM_FULLY */

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NAT_TABLE	"swm-nat"
#define NAT_CHAIN_POST	"postrouting"
#define NAT_CHAIN_FWD	"forward"
#define NAT_CHAIN_IN	"input"
#define NAT_CHAIN_UPIN	"uplink-in"	/* net_nat_uplink_close */
#define NAT_CHAIN_UPFWD	"uplink-fwd"
#define NAT_CHAIN_DNS	"dns"		/* net_nat_dns */
#define NAT_CHAIN_DNSFWD "dns-fwd"
#define NAT_CHAIN_NTPOUT "ntp-out"	/* net_nat_ensure, an uplink's */
#define NAT_CHAIN_MASQ	"masq"		/* net_nat_lease */
#define NAT_CHAIN_LEASE	"lease"
#define NAT_CHAIN_SRC	"source"	/* prerouting, before defrag */
#define NAT_CHAIN_BRPOST "bridge-post"	/* net_nat_bridge */
#define NAT_CHAIN_BRFWD	"bridge-fwd"
#define NAT_CHAIN_BRDNS	"bridge-dns"	/* net_nat_bridge_dns */
#define NAT_CHAIN_BRIN	"bridge-in"
#define NAT_CHAIN_BRDNSFWD "bridge-dnsfwd" /* bridge-dns's flows, forwarded */
#define NAT_CHAIN_BRLAN	"bridge-lan"	/* a guest bridge's LAN */
#define NAT_CHAIN_BRFIN	"bridge-fwdin"	/* net_nat_bridge_fwd: prerouting */
#define NAT_CHAIN_BRFOUT "bridge-fwdout" /* output: the host's own */
#define NAT_CHAIN_PIN	"pin"		/* net_nat_bridge_pin, bridge family */
#define NAT_CHAIN_PINIP	"pin-ip"
#define NAT_CHAIN_PINARP "pin-arp"
#define NAT_CHAIN_PININ	"pin-in"	/* the bridge's input: link-local */
#define NAT_CHAIN_PINFWD "pin-fwd"	/* a port's way out, forwarded */
#define NAT_CHAIN_PINOUT "pin-out"	/* the host's own */
#define NAT_PIN_RULES	7		/* other bridges', three port, ip, arp, drop */
#define NAT_PINIP_RULES	2		/* its guest's accept, drop */
#define NAT_PINARP_RULES 4		/* not Ethernet IPv4, own, probe, drop */
#define NAT_PININ_RULES	1		/* a bridge's link-local drop */
/* With a lan bridge (net_nat_bridge_pin's lan): each chain's more. */
#define NAT_PIN_LAN	10		/* others', a user port's, IPv6's 4, a VM's 4 */
#define NAT_PINOUT_RULES 2		/* a VM's port's, a guest MAC's; each chain */
#define NAT_PINIP_LAN	2		/* a DHCP server's drop, a client's */
#define NAT_PININ_LAN	2		/* its user and VM ports' link-local drop */
#define NAT_FWD_CHUNK	8		/* forwards per transaction */
#define NAT_SET_PGUEST	"pin-guest"	/* a guest's MAC . its address */
#define NAT_SET_PCTMAC	"pin-ctmac"	/* a container's MAC, its port's alone */
#define NAT_SET_PPORT	"pin-port"	/* a container's port . its MAC */
#define NAT_SET_PMAC	"pin-mac"	/* every guest's MAC: a probe's */
#define NAT_SET_PIID	"pin-iid"	/* a MAC . its EUI-64: its IPv6 */
#define NAT_PIN_SETS	5
#define PIN_IID_LEN	(PIN_MAC_REG + 8)
#define NAT_SET_PIN_ID	16		/* + 2 * set + generation, in a batch */
#define PIN_MAC_REG	8		/* a MAC, padded in a register: 6 to 8 */
#define PIN_GUEST_LEN	(PIN_MAC_REG + 4)
#define PIN_PORT_LEN	(IFNAMSIZ + PIN_MAC_REG)
#define PIN_ELEMS	64		/* a set's elements per transaction */
#define PIN_NAME_MAX	16
#define NAT_LOOP_NET	0x7F000000U	/* 127.0.0.0/8, host order */
#define NAT_LOOP_MASK	0xFF000000U
#define NAT_SET_CAP	"cap"		/* a client source's flows */
#define NAT_SET_CAP_ID	1		/* its id in a batch */
#define NAT_SET_RATE	"rate"		/* a client source's new flows */
#define NAT_SET_RATE_ID	2
#define NAT_SET_LAN	"lan"		/* a source that reaches the LAN */
#define NAT_SET_LAN_ID	3
#define NAT_SET_NOWAN	"nowan"		/* one that reaches nothing else */
#define NAT_SET_NOWAN_ID 4
#define NAT_SET_PEER	"peer"		/* one a peer reaches (byol_peers) */
#define NAT_SET_PEER_ID	5
#define NAT_CHAIN_NOWAN	"nowan"		/* net_nat_ensure: a nowan source */
#define NAT_CHAIN_NOWANL "nowan-lease"	/* net_nat_lease: its lease's subnet */
#define NAT_TYPE_NAT	"nat"
#define NAT_TYPE_FILTER	"filter"

/* The host's subnets a batch holds beside a lease's rules (net_nat_lease). */
#define NAT_HOST_LANS	16
/* A host's subnet wider than this is no LAN a nowan source reaches. */
#define LAN_WIDEST	0xFF000000U

#define SRCNAT_PRIO	100		/* NF_IP_PRI_NAT_SRC */
#define DSTNAT_PRIO	((uint32_t)NF_IP_PRI_NAT_DST)	/* an s32, as sent */
#define DNS_PORT	53
#define NTP_PORT	123
#define FILTER_PRIO	0		/* NF_IP_PRI_FILTER */
#define SOURCE_PRIO	((uint32_t)NF_IP_PRI_RAW_BEFORE_DEFRAG)	/* -450 */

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

/*
 * One expression's nest, attribute type: its name, then (the caller's)
 * its data nest.  A rule's expressions are NFTA_LIST_ELEMs; a dynset's
 * own is the bare NFTA_DYNSET_EXPR.
 */
static size_t
expr_nest(struct nlbuf *b, uint16_t type, const char *name)
{
	size_t	elem = nl_nest(b, type);

	nl_attr_str(b, NFTA_EXPR_NAME, name);
	return (elem);
}

/* One expression of a rule. */
static size_t
expr_begin(struct nlbuf *b, const char *name)
{
	return (expr_nest(b, NFTA_LIST_ELEM, name));
}

/*
 * payload: load the len bytes at `offset` of the header base (network or
 * transport) into register dreg.
 */
static void
expr_payload(struct nlbuf *b, uint32_t dreg, uint32_t base, uint32_t offset,
    uint32_t len)
{
	size_t	e = expr_begin(b, "payload");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_PAYLOAD_DREG, dreg);
	nl_attr_be32(b, NFTA_PAYLOAD_BASE, base);
	nl_attr_be32(b, NFTA_PAYLOAD_OFFSET, offset);
	nl_attr_be32(b, NFTA_PAYLOAD_LEN, len);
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

/*
 * bitwise: reg1 ^= reg2, four bytes -- a cmp cannot compare two
 * registers.  The two-register ops (NFTA_BITWISE_SREG2) are a 6.x
 * kernel's; dom0's 7.x and the guest's 7.2.2 have them, and a kernel
 * without them refuses the whole batch.
 */
static void
expr_xor2(struct nlbuf *b)
{
	size_t	e = expr_begin(b, "bitwise");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_BITWISE_SREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_BITWISE_SREG2, NFT_REG_2);
	nl_attr_be32(b, NFTA_BITWISE_DREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_BITWISE_LEN, 4);
	nl_attr_be32(b, NFTA_BITWISE_OP, NFT_BITWISE_XOR);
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

	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, offset, 4);
	expr_bitwise(b, htonl(mask));
	expr_cmp(b, op, &net_be, sizeof(net_be));
}

/* meta: load a meta key -- an interface's name, the L4 protocol -- into reg1. */
static void
expr_meta(struct nlbuf *b, uint32_t key)
{
	size_t	e = expr_begin(b, "meta");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_META_KEY, key);
	nl_attr_be32(b, NFTA_META_DREG, NFT_REG_1);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/*
 * Match an interface by name, key IIFNAME (in) or OIFNAME (out): meta
 * loads the full name (NUL-padded) into reg1, and a cmp of only the first
 * `len` bytes compares only those.  So `len` = strlen matches a prefix,
 * and strlen + 1 (the NUL too) matches the whole name.  `op` is EQ or
 * NEQ.
 */
static void
match_if(struct nlbuf *b, uint32_t key, const char *name, uint16_t len,
    uint32_t op)
{
	expr_meta(b, key);
	expr_cmp(b, op, name, len);
}

/*
 * Match a packet whose conntrack state is any of bits: ct loads the state
 * bits into reg1 (host byte order, as the kernel keeps them).
 * CT_UNSOLICITED is a packet that is no reply -- NEW, INVALID or
 * UNTRACKED; what passes it is ESTABLISHED or RELATED: replies, and the
 * ICMP errors about a known flow (an ICMP redirect about an unknown one
 * is INVALID).
 */
#define CT_UNSOLICITED	(NF_CT_STATE_BIT(IP_CT_NEW) | \
			    NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT)

/*
 * The private and link-local ranges, net and mask, host order: with each
 * subnet the host is on (host_lans), the LAN a guest must not reach.
 */
static const uint32_t	lan_ranges[][2] = {
	{ 0x0A000000U, 0xFF000000U },	/* 10.0.0.0/8 */
	{ 0xAC100000U, 0xFFF00000U },	/* 172.16.0.0/12 */
	{ 0xC0A80000U, 0xFFFF0000U },	/* 192.168.0.0/16 */
	{ 0xA9FE0000U, 0xFFFF0000U }	/* 169.254.0.0/16, link-local */
};
#define LAN_RANGES	(sizeof(lan_ranges) / sizeof(lan_ranges[0]))

/*
 * Match a packet whose conntrack key (NFT_CT_STATE, or NFT_CT_STATUS: its
 * status bits, as IPS_DST_NAT, host order too) has any of bits.
 */
static void
match_ct(struct nlbuf *b, uint32_t key, uint32_t bits)
{
	uint32_t	zero = 0;
	size_t		e = expr_begin(b, "ct");
	size_t		data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_CT_KEY, key);
	nl_attr_be32(b, NFTA_CT_DREG, NFT_REG_1);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
	expr_bitwise(b, bits);
	expr_cmp(b, NFT_CMP_NEQ, &zero, sizeof(zero));
}

/*
 * masq: source NAT to the outgoing interface's address, each flow's port
 * drawn at random -- never kept, so no client learns another's live
 * ports by a collision, and no host off the path predicts them.
 */
static void
expr_masq(struct nlbuf *b)
{
	size_t	e = expr_begin(b, "masq");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_MASQ_FLAGS, NF_NAT_RANGE_PROTO_RANDOM_FULLY);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/*
 * immediate: the verdict code (NF_DROP, NF_ACCEPT, or NFT_JUMP to chain;
 * chain NULL otherwise).
 */
static void
expr_verdict(struct nlbuf *b, int code, const char *chain)
{
	size_t	e = expr_begin(b, "immediate");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);
	size_t	v, vd;

	nl_attr_be32(b, NFTA_IMMEDIATE_DREG, NFT_REG_VERDICT);
	v = nl_nest(b, NFTA_IMMEDIATE_DATA);
	vd = nl_nest(b, NFTA_DATA_VERDICT);
	nl_attr_be32(b, NFTA_VERDICT_CODE, (uint32_t)code);
	if (chain != NULL)
		nl_attr_str(b, NFTA_VERDICT_CHAIN, chain);
	nl_nest_end(b, vd);
	nl_nest_end(b, v);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

static void
expr_drop(struct nlbuf *b)
{
	expr_verdict(b, NF_DROP, NULL);
}

/* immediate: reg = len bytes of data, as the packet holds them. */
static void
expr_imm(struct nlbuf *b, uint32_t reg, const void *data, uint16_t len)
{
	size_t	e = expr_begin(b, "immediate");
	size_t	d = nl_nest(b, NFTA_EXPR_DATA);
	size_t	v;

	nl_attr_be32(b, NFTA_IMMEDIATE_DREG, reg);
	v = nl_nest(b, NFTA_IMMEDIATE_DATA);
	nl_attr(b, NFTA_DATA_VALUE, data, len);
	nl_nest_end(b, v);
	nl_nest_end(b, d);
	nl_nest_end(b, e);
}

/* immediate: reg1 = the address a (host order), as the packet holds it. */
static void
expr_addr(struct nlbuf *b, uint32_t a)
{
	uint32_t	a_be = htonl(a);

	expr_imm(b, NFT_REG_1, &a_be, sizeof(a_be));
}

/* immediate: reg2 = the port p (host order), as the packet holds it. */
static void
expr_port(struct nlbuf *b, uint16_t p)
{
	uint16_t	p_be = htons(p);

	expr_imm(b, NFT_REG_2, &p_be, sizeof(p_be));
}

/*
 * nat: destination NAT to the address in reg1; with port, to the port in
 * reg2 (expr_port), else the port kept.
 */
static void
expr_dnat(struct nlbuf *b, int port)
{
	size_t	e = expr_begin(b, "nat");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_NAT_TYPE, NFT_NAT_DNAT);
	nl_attr_be32(b, NFTA_NAT_FAMILY, NFPROTO_IPV4);
	nl_attr_be32(b, NFTA_NAT_REG_ADDR_MIN, NFT_REG_1);
	if (port)
		nl_attr_be32(b, NFTA_NAT_REG_PROTO_MIN, NFT_REG_2);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/*
 * Match layer 4 protocol proto (IPPROTO_UDP or _TCP) and its destination
 * port: the protocol first, as th dport alone would read an ICMP
 * header's bytes.
 */
static void
match_dport(struct nlbuf *b, uint8_t proto, uint16_t port)
{
	uint16_t	port_be = htons(port);

	expr_meta(b, NFT_META_L4PROTO);
	expr_cmp(b, NFT_CMP_EQ, &proto, sizeof(proto));
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_TRANSPORT_HEADER, 2,
	    sizeof(port_be));
	expr_cmp(b, NFT_CMP_EQ, &port_be, sizeof(port_be));
}

/*
 * A table message of family (NFPROTO_IPV4, or NFPROTO_IPV6: the
 * backstop's) with just the table name.
 */
static void
nat_table_af(struct nlbuf *b, uint16_t req, uint32_t seq, uint8_t family)
{
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWTABLE,
	    req | NLM_F_CREATE, seq, family, 0);
	nl_attr_str(b, NFTA_TABLE_NAME, NAT_TABLE);
	nl_msg_end(b);
}

/* The ip table. */
static void
nat_table(struct nlbuf *b, uint16_t req, uint32_t seq)
{
	nat_table_af(b, req, seq, NFPROTO_IPV4);
}

/* A base chain of family, of the given type at the given hook and priority. */
static void
nat_chain_af(struct nlbuf *b, uint16_t req, uint32_t seq, uint8_t family,
    const char *name, const char *type, uint32_t hook, uint32_t prio)
{
	size_t	h;

	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWCHAIN,
	    req | NLM_F_CREATE, seq, family, 0);
	nl_attr_str(b, NFTA_CHAIN_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_CHAIN_NAME, name);
	h = nl_nest(b, NFTA_CHAIN_HOOK);
	nl_attr_be32(b, NFTA_HOOK_HOOKNUM, hook);
	nl_attr_be32(b, NFTA_HOOK_PRIORITY, prio);
	nl_nest_end(b, h);
	nl_attr_str(b, NFTA_CHAIN_TYPE, type);
	nl_msg_end(b);
}

/* A base chain of the ip table. */
static void
nat_chain(struct nlbuf *b, uint16_t req, uint32_t seq, const char *name,
    const char *type, uint32_t hook, uint32_t prio)
{
	nat_chain_af(b, req, seq, NFPROTO_IPV4, name, type, hook, prio);
}

/* A regular chain: no hook, reached only by a jump. */
static void
nat_chain_jump_af(struct nlbuf *b, uint16_t req, uint32_t seq,
    uint8_t family, const char *name)
{
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWCHAIN,
	    req | NLM_F_CREATE, seq, family, 0);
	nl_attr_str(b, NFTA_CHAIN_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_CHAIN_NAME, name);
	nl_msg_end(b);
}

/* A regular chain of the ip table. */
static void
nat_chain_jump(struct nlbuf *b, uint16_t req, uint32_t seq, const char *name)
{
	nat_chain_jump_af(b, req, seq, NFPROTO_IPV4, name);
}

/* Flush a chain of family: a handle-less DELRULE removes all its rules. */
static void
nat_flush_af(struct nlbuf *b, uint16_t req, uint32_t seq, uint8_t family,
    const char *chain)
{
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELRULE, req, seq,
	    family, 0);
	nl_attr_str(b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_RULE_CHAIN, chain);
	nl_msg_end(b);
}

/* Flush a chain of the ip table. */
static void
nat_flush(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain)
{
	nat_flush_af(b, req, seq, NFPROTO_IPV4, chain);
}

/*
 * A rule of chain of family, appended -- the kernel's order is the order
 * written -- up to its expressions, whose nest is returned for rule_end.
 */
static size_t
rule_begin_af(struct nlbuf *b, uint16_t req, uint32_t seq, uint8_t family,
    const char *chain)
{
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE,
	    req | NLM_F_CREATE | NLM_F_APPEND, seq, family, 0);
	nl_attr_str(b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_RULE_CHAIN, chain);
	return (nl_nest(b, NFTA_RULE_EXPRESSIONS));
}

/* A rule of chain of the ip table. */
static size_t
rule_begin(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain)
{
	return (rule_begin_af(b, req, seq, NFPROTO_IPV4, chain));
}

static void
rule_end(struct nlbuf *b, size_t exprs)
{
	nl_nest_end(b, exprs);
	nl_msg_end(b);
}

/*
 * A rule: the ingress interface matches the prefix iif; when smask is
 * non-zero, ip saddr snet/smask with sop (EQ or NEQ); when dmask is
 * non-zero, ip daddr dnet/dmask (EQ).  Then drop.  Nets/masks are host
 * order.
 */
static void
nat_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint32_t snet, uint32_t smask, uint32_t sop,
    uint32_t dnet, uint32_t dmask)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_if(b, NFT_META_IIFNAME, iif, (uint16_t)strlen(iif), NFT_CMP_EQ);
	if (smask != 0)
		match_addr(b, 12, snet, smask, sop);	/* ip saddr */
	if (dmask != 0)
		match_addr(b, 16, dnet, dmask, NFT_CMP_EQ);	/* ip daddr */
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * A rule of chain of family: the first len bytes of the interface of key
 * (NFT_META_IIFNAME or NFT_META_OIFNAME) are name -- strlen, a prefix
 * (ports); strlen + 1, the whole name -- drop it.  No address matched,
 * so one rule serves any family.
 */
static void
port_rule(struct nlbuf *b, uint16_t req, uint32_t seq, uint8_t family,
    const char *chain, uint32_t key, const char *name, uint16_t len)
{
	size_t	exprs = rule_begin_af(b, req, seq, family, chain);

	match_if(b, key, name, len, NFT_CMP_EQ);
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * The masquerade, of chain: a source in net/mask (host order), out oif
 * (its whole name; op EQ), or out any device but oif (op NEQ), or out
 * any device (oif NULL).
 */
static void
nat_masq(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    uint32_t net, uint32_t mask, const char *oif, uint32_t op)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_addr(b, 12, net, mask, NFT_CMP_EQ);
	if (oif != NULL)
		match_if(b, NFT_META_OIFNAME, oif, (uint16_t)(strlen(oif) + 1),
		    op);
	expr_masq(b);
	rule_end(b, exprs);
}

/*
 * A rule of conntrack state: the ingress interface's first len bytes are
 * (op EQ) or are not (op NEQ) iif, and the packet's state is any of bits
 * -- drop it.
 */
static void
ct_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint16_t len, uint32_t op, uint32_t bits)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_if(b, NFT_META_IIFNAME, iif, len, op);
	match_ct(b, NFT_CT_STATE, bits);
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * A rule of chain, into a link from any other: the egress interface's
 * first len bytes are name and the ingress's are not -- strlen, a prefix
 * (ports); strlen + 1, the whole name (a bridge) -- and the packet is no
 * reply: drop it.  Nothing outside opens a flow into a client.
 */
static void
in_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *name, uint16_t len)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_if(b, NFT_META_OIFNAME, name, len, NFT_CMP_EQ);
	match_if(b, NFT_META_IIFNAME, name, len, NFT_CMP_NEQ);
	match_ct(b, NFT_CT_STATE, CT_UNSOLICITED);
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * The quote's drop, into chain: from iif (its first len bytes: strlen,
 * a prefix, a session's ports; strlen + 1, a bridge's whole name), an
 * ICMP error conntrack
 * took as RELATED -- its quote matched a known flow -- whose quote's ip
 * daddr is not its own ip saddr.  A client's real error quotes a packet
 * it got, so the quote's destination is the client.  Its 8-byte ICMP
 * header first: the quote's daddr is th + 24, whatever its ihl.  A load
 * past a packet's end breaks the rule and passes it, but none can be
 * RELATED: conntrack reads the quote's whole IP header first, and defrag
 * has run before forward.  At forward the quote's daddr is not yet
 * translated (the masquerade's inner rewrite is postrouting's).
 */
static void
quote_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint16_t len)
{
	uint32_t	zero = 0;
	uint8_t		icmp = IPPROTO_ICMP;
	size_t		exprs = rule_begin(b, req, seq, chain);

	match_if(b, NFT_META_IIFNAME, iif, len, NFT_CMP_EQ);
	match_ct(b, NFT_CT_STATE, NF_CT_STATE_BIT(IP_CT_RELATED));
	expr_meta(b, NFT_META_L4PROTO);
	expr_cmp(b, NFT_CMP_EQ, &icmp, sizeof(icmp));
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, 12,
	    4);						/* ip saddr */
	expr_payload(b, NFT_REG_2, NFT_PAYLOAD_TRANSPORT_HEADER, 8 + 16,
	    4);						/* the quote's daddr */
	expr_xor2(b);
	expr_cmp(b, NFT_CMP_NEQ, &zero, sizeof(zero));
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * A rule of chain (forward, or lease) on the way out: when iif is not
 * NULL, the ingress interface's name begins with iif; ip daddr
 * dnet/dmask when dmask is not zero; and the egress interface's first
 * len bytes are not oif, nor, when oif2 is not NULL, its whole name oif2
 * -- drop it.
 */
static void
out_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint32_t dnet, uint32_t dmask, const char *oif,
    uint16_t len, const char *oif2)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	if (iif != NULL)
		match_if(b, NFT_META_IIFNAME, iif, (uint16_t)strlen(iif),
		    NFT_CMP_EQ);
	if (dmask != 0)
		match_addr(b, 16, dnet, dmask, NFT_CMP_EQ);	/* ip daddr */
	match_if(b, NFT_META_OIFNAME, oif, len, NFT_CMP_NEQ);
	if (oif2 != NULL)
		match_if(b, NFT_META_OIFNAME, oif2, (uint16_t)(strlen(oif2) + 1),
		    NFT_CMP_NEQ);
	expr_drop(b);
	rule_end(b, exprs);
}

/* A rule of from: from a port (the prefix iif; NULL, any), jump to. */
static void
jump_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *from,
    const char *iif, const char *to)
{
	size_t	exprs = rule_begin(b, req, seq, from);

	if (iif != NULL)
		match_if(b, NFT_META_IIFNAME, iif, (uint16_t)strlen(iif),
		    NFT_CMP_EQ);
	expr_verdict(b, NFT_JUMP, to);
	rule_end(b, exprs);
}

/*
 * What a DNS rule takes: from iif -- its first len bytes: strlen, a
 * prefix (ports); strlen + 1, the whole name (a bridge) -- and from
 * snet/smask when smask is not 0, to dst/dmask on 53.  Host order.
 */
struct dns_from {
	const char	*iif;
	uint16_t	 len;
	uint32_t	 snet;
	uint32_t	 smask;
	uint32_t	 dst;
	uint32_t	 dmask;
};

/*
 * A DNS rule of chain, for protocol proto: what f takes, sent to dns
 * (host order), the port kept; with dns 0, dropped.
 */
static void
dns_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const struct dns_from *f, uint8_t proto, uint32_t dns)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_if(b, NFT_META_IIFNAME, f->iif, f->len, NFT_CMP_EQ);
	if (f->smask != 0)
		match_addr(b, 12, f->snet, f->smask, NFT_CMP_EQ); /* ip saddr */
	match_addr(b, 16, f->dst, f->dmask, NFT_CMP_EQ);	/* ip daddr */
	match_dport(b, proto, DNS_PORT);
	if (dns != 0) {
		expr_addr(b, dns);
		expr_dnat(b, 0);
	} else
		expr_drop(b);
	rule_end(b, exprs);
}

/*
 * A DNS rule's accept into chain (dns-fwd, bridge-dnsfwd), for protocol
 * proto: a flow DNAT'd, to dns (host order) on 53, out the uplink oif
 * (its whole name), or out any device (NULL: a byol monitor's, whose
 * host picks the route; the bridges').  A flow DNAT'd to another
 * address -- an older resolver -- is not it.
 */
static void
dns_fwd_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *oif, uint8_t proto, uint32_t dns)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_ct(b, NFT_CT_STATUS, IPS_DST_NAT);
	match_addr(b, 16, dns, 0xFFFFFFFFU, NFT_CMP_EQ);	/* ip daddr */
	match_dport(b, proto, DNS_PORT);
	if (oif != NULL)
		match_if(b, NFT_META_OIFNAME, oif,
		    (uint16_t)(strlen(oif) + 1), NFT_CMP_EQ);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/* Match the socket of uid NET_NTP_UID, the net VM's ntpd. */
static void
match_ntp_uid(struct nlbuf *b)
{
	uint32_t	uid = NET_NTP_UID;

	expr_meta(b, NFT_META_SKUID);
	expr_cmp(b, NFT_CMP_EQ, &uid, sizeof(uid));
}

/* ntp-out's accept: that uid's udp to srv (host order) on 123, out oif. */
static void
ntp_out_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *oif,
    uint32_t srv)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_NTPOUT);

	match_ntp_uid(b);
	match_if(b, NFT_META_OIFNAME, oif, (uint16_t)(strlen(oif) + 1),
	    NFT_CMP_EQ);
	match_addr(b, 16, srv, 0xFFFFFFFFU, NFT_CMP_EQ);	/* ip daddr */
	match_dport(b, IPPROTO_UDP, NTP_PORT);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/* ntp-out's last: the rest of that uid dropped. */
static void
ntp_drop_rule(struct nlbuf *b, uint16_t req, uint32_t seq)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_NTPOUT);

	match_ntp_uid(b);
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * fib: the routing table's result for the packet (NFT_FIB_RESULT_*), as
 * flags (NFTA_FIB_F_*) look it up, into reg1.  NFT_FIB_RESULT_OIF with
 * SADDR and IIF: the device a route back to the packet's source leaves
 * by, looked up as if from the device it came in on -- 0 when none does,
 * as for a source not on the device it came in on.  _ADDRTYPE with
 * DADDR: the destination's kind, RTN_LOCAL for this host's own.
 */
static void
expr_fib(struct nlbuf *b, uint32_t result, uint32_t flags)
{
	size_t	e = expr_begin(b, "fib");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_FIB_DREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_FIB_RESULT, result);
	nl_attr_be32(b, NFTA_FIB_FLAGS, flags);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/*
 * A rule of the source chain: from a port (the prefix ports, op EQ) or,
 * op NEQ, a source in the client block from any other device -- a source
 * that does not route back out the device it came in on is dropped.
 */
static void
source_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *ports,
    uint32_t op)
{
	uint32_t	none = 0;
	size_t		exprs = rule_begin(b, req, seq, NAT_CHAIN_SRC);

	match_if(b, NFT_META_IIFNAME, ports, (uint16_t)strlen(ports), op);
	if (op == NFT_CMP_NEQ)
		match_addr(b, 12, NET_TAP_BASE, NET_TAP_BLOCK_MASK,
		    NFT_CMP_EQ);				/* ip saddr */
	expr_fib(b, NFT_FIB_RESULT_OIF, NFTA_FIB_F_SADDR | NFTA_FIB_F_IIF);
	expr_cmp(b, NFT_CMP_EQ, &none, sizeof(none));
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * A per-source set, name, id in a batch: an IPv4 source a key.  flags
 * NFT_SET_EVAL: each element's expression its count or its rate,
 * evaluated from a rule; no timeout, which a connlimit's own collection
 * forbids, and no size given -- the kernel's 65535, far past one source
 * a port: a full set would let its rule pass.  flags 0: a reach's
 * (net_nat_reach), a source looked up.  Created if absent.
 */
static void
nat_set_af(struct nlbuf *b, uint16_t req, uint32_t seq, uint8_t family,
    const char *name, uint32_t id, uint32_t flags, uint32_t klen)
{
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWSET,
	    req | NLM_F_CREATE, seq, family, 0);
	nl_attr_str(b, NFTA_SET_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_SET_NAME, name);
	nl_attr_be32(b, NFTA_SET_FLAGS, flags);
	nl_attr_be32(b, NFTA_SET_KEY_LEN, klen);
	nl_attr_be32(b, NFTA_SET_ID, id);
	nl_msg_end(b);
}

/* A set of the ip table, an address its key. */
static void
nat_set(struct nlbuf *b, uint16_t req, uint32_t seq, const char *name,
    uint32_t id, uint32_t flags)
{
	nat_set_af(b, req, seq, NFPROTO_IPV4, name, id, flags, 4);
}

/*
 * lookup: whether reg1 (an address, loaded) is in the set name (id), or
 * with NFT_LOOKUP_F_INV in flags is not; the rule breaks when it does
 * not hold.
 */
static void
expr_lookup(struct nlbuf *b, const char *name, uint32_t id, uint32_t flags)
{
	size_t	e = expr_begin(b, "lookup");
	size_t	data = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_str(b, NFTA_LOOKUP_SET, name);
	nl_attr_be32(b, NFTA_LOOKUP_SET_ID, id);
	nl_attr_be32(b, NFTA_LOOKUP_SREG, NFT_REG_1);
	nl_attr_be32(b, NFTA_LOOKUP_FLAGS, flags);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
}

/*
 * A LAN drop of chain (forward, or lease): from a port (the prefix iif),
 * a source not in lan -- a guest's -- to dnet/dmask (host order).  Its
 * source is the port's own: the source chain and the forward chain
 * dropped any other first.
 */
static void
lan_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *iif, uint32_t dnet, uint32_t dmask)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_if(b, NFT_META_IIFNAME, iif, (uint16_t)strlen(iif), NFT_CMP_EQ);
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, 12,
	    4);						/* ip saddr */
	expr_lookup(b, NAT_SET_LAN, NAT_SET_LAN_ID, NFT_LOOKUP_F_INV);
	match_addr(b, 16, dnet, dmask, NFT_CMP_EQ);	/* ip daddr */
	expr_drop(b);
	rule_end(b, exprs);
}

/* forward's last: from a port (the prefix iif), a nowan source to nowan. */
static void
nowan_jump_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *iif)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_FWD);

	match_if(b, NFT_META_IIFNAME, iif, (uint16_t)strlen(iif), NFT_CMP_EQ);
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, 12,
	    4);						/* ip saddr */
	expr_lookup(b, NAT_SET_NOWAN, NAT_SET_NOWAN_ID, 0);
	expr_verdict(b, NFT_JUMP, NAT_CHAIN_NOWAN);
	rule_end(b, exprs);
}

/*
 * A peer's accept (byol_peers: byol's clients reach one another): of
 * chain, out a port (the prefix ports), a source and a destination both
 * in the set peer (net_nat_reach), and in forward from a port too.  In
 * postrouting it keeps the masquerade off a peer's flow, so a client
 * sees its peer's own address.
 */
static void
peer_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const char *ports)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	if (strcmp(chain, NAT_CHAIN_FWD) == 0)
		match_if(b, NFT_META_IIFNAME, ports, (uint16_t)strlen(ports),
		    NFT_CMP_EQ);
	match_if(b, NFT_META_OIFNAME, ports, (uint16_t)strlen(ports),
	    NFT_CMP_EQ);
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, 12,
	    4);						/* ip saddr */
	expr_lookup(b, NAT_SET_PEER, NAT_SET_PEER_ID, 0);
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, 16,
	    4);						/* ip daddr */
	expr_lookup(b, NAT_SET_PEER, NAT_SET_PEER_ID, 0);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/*
 * An accept of chain (nowan, nowan-lease): to dnet/dmask (host order),
 * and out oif, its whole name, when oif is not NULL: a lease's subnet is
 * the LAN out its own link alone, never the internet out another.
 */
static void
accept_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    uint32_t dnet, uint32_t dmask, const char *oif)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	match_addr(b, 16, dnet, dmask, NFT_CMP_EQ);	/* ip daddr */
	if (oif != NULL)
		match_if(b, NFT_META_OIFNAME, oif, (uint16_t)(strlen(oif) + 1),
		    NFT_CMP_EQ);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/* A rule of chain with no match: its verdict code, to (a jump's) or NULL. */
static void
verdict_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    int code, const char *to)
{
	size_t	exprs = rule_begin(b, req, seq, chain);

	expr_verdict(b, code, to);
	rule_end(b, exprs);
}

/*
 * One element of the set name: the address a (host order), added
 * (NFT_MSG_NEWSETELEM, kept if there) or destroyed
 * (NFT_MSG_DESTROYSETELEM, nothing if not there).
 */
static void
nat_elem(struct nlbuf *b, uint16_t req, uint32_t seq, uint16_t type,
    const char *name, uint32_t a)
{
	uint32_t	a_be = htonl(a);
	size_t		l, e, k;

	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | type, req |
	    (type == NFT_MSG_NEWSETELEM ? NLM_F_CREATE : 0), seq,
	    NFPROTO_IPV4, 0);
	nl_attr_str(b, NFTA_SET_ELEM_LIST_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_SET_ELEM_LIST_SET, name);
	l = nl_nest(b, NFTA_SET_ELEM_LIST_ELEMENTS);
	e = nl_nest(b, NFTA_LIST_ELEM);
	k = nl_nest(b, NFTA_SET_ELEM_KEY);
	nl_attr(b, NFTA_DATA_VALUE, &a_be, sizeof(a_be));
	nl_nest_end(b, k);
	nl_nest_end(b, e);
	nl_nest_end(b, l);
	nl_msg_end(b);
}

/* The cap's element: over NET_NAT_CAP flows (connlimit, inverted). */
static void
elem_connlimit(struct nlbuf *b)
{
	size_t	x = expr_nest(b, NFTA_DYNSET_EXPR, "connlimit");
	size_t	xd = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr_be32(b, NFTA_CONNLIMIT_COUNT, NET_NAT_CAP);
	nl_attr_be32(b, NFTA_CONNLIMIT_FLAGS, NFT_CONNLIMIT_F_INV);
	nl_nest_end(b, xd);
	nl_nest_end(b, x);
}

/*
 * The rate's element: over NET_NAT_RATE new flows a second, past a burst
 * of NET_NAT_BURST (limit, inverted).
 */
static void
elem_limit(struct nlbuf *b)
{
	uint64_t	rate = htobe64(NET_NAT_RATE), unit = htobe64(1);
	size_t		x = expr_nest(b, NFTA_DYNSET_EXPR, "limit");
	size_t		xd = nl_nest(b, NFTA_EXPR_DATA);

	nl_attr(b, NFTA_LIMIT_RATE, &rate, sizeof(rate));
	nl_attr(b, NFTA_LIMIT_UNIT, &unit, sizeof(unit));
	nl_attr_be32(b, NFTA_LIMIT_BURST, NET_NAT_BURST);
	nl_attr_be32(b, NFTA_LIMIT_TYPE, NFT_LIMIT_PKTS);
	nl_attr_be32(b, NFTA_LIMIT_FLAGS, NFT_LIMIT_F_INV);
	nl_nest_end(b, xd);
	nl_nest_end(b, x);
}

/*
 * A per-source drop: from a port (the prefix iif), a new flow's source
 * added to the set name (id), whose element expression (elem) decides:
 * dropped when it holds.  The rate (elem_limit), then the cap
 * (elem_connlimit): what the cap does not count -- a flow closed, in
 * TIME_WAIT -- the rate bounds.
 */
static void
source_limit_rule(struct nlbuf *b, uint16_t req, uint32_t seq,
    const char *iif, const char *name, uint32_t id,
    void (*elem)(struct nlbuf *))
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_FWD);
	size_t	e, data;

	match_if(b, NFT_META_IIFNAME, iif, (uint16_t)strlen(iif), NFT_CMP_EQ);
	match_ct(b, NFT_CT_STATE, NF_CT_STATE_BIT(IP_CT_NEW));
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_NETWORK_HEADER, 12,
	    4);						/* ip saddr */
	e = expr_begin(b, "dynset");
	data = nl_nest(b, NFTA_EXPR_DATA);
	nl_attr_str(b, NFTA_DYNSET_SET_NAME, name);
	nl_attr_be32(b, NFTA_DYNSET_SET_ID, id);
	nl_attr_be32(b, NFTA_DYNSET_OP, NFT_DYNSET_OP_ADD);
	nl_attr_be32(b, NFTA_DYNSET_SREG_KEY, NFT_REG_1);
	elem(b);
	nl_nest_end(b, data);
	nl_nest_end(b, e);
	expr_drop(b);
	rule_end(b, exprs);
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
net_nat_ensure(const char *ports, const char *oif, int peer)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	size_t		i;
	int		ip6;

	if ((ip6 = net_ip6()) == -1)
		return (-1);
	nat_begin(&b, seq++);

	/* The table, created if absent. */
	nat_table(&b, req, seq++);

	/*
	 * The source, before conntrack and before defrag: from a port, a
	 * source that does not route back out that port -- another tag's
	 * .2, anything but the client's own /30 -- is dropped before it can
	 * touch another client's entries or reassembly; and from any device,
	 * a source in the client block that does not -- a LAN host sending
	 * as a client.  Strict reverse path on the port is a second wall.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_SRC, NAT_TYPE_FILTER,
	    NF_INET_PRE_ROUTING, SOURCE_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_SRC);
	source_rule(&b, req, seq++, ports, NFT_CMP_EQ);
	source_rule(&b, req, seq++, ports, NFT_CMP_NEQ);
	nat_set(&b, req, seq++, NAT_SET_RATE, NAT_SET_RATE_ID, NFT_SET_EVAL);
	nat_set(&b, req, seq++, NAT_SET_CAP, NAT_SET_CAP_ID, NFT_SET_EVAL);
	nat_set(&b, req, seq++, NAT_SET_LAN, NAT_SET_LAN_ID, 0);
	nat_set(&b, req, seq++, NAT_SET_NOWAN, NAT_SET_NOWAN_ID, 0);
	nat_set(&b, req, seq++, NAT_SET_PEER, NAT_SET_PEER_ID, 0);

	/*
	 * The lease's chains, made here and never flushed here, so a launch
	 * keeps what net_nat_lease last put there: masq, which postrouting
	 * jumps to -- the masquerade, out the lease's NIC -- and lease,
	 * which forward does, and nowan-lease, which nowan does.
	 * Postrouting is flushed first, so its one jump is idempotent across
	 * launches.
	 */
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_MASQ);
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_LEASE);
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_NOWANL);
	nat_chain(&b, req, seq++, NAT_CHAIN_POST, NAT_TYPE_NAT,
	    NF_INET_POST_ROUTING, SRCNAT_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_POST);
	if (peer)
		peer_rule(&b, req, seq++, NAT_CHAIN_POST, ports);
	jump_rule(&b, req, seq++, NAT_CHAIN_POST, NULL, NAT_CHAIN_MASQ);

	/*
	 * Input filter: a client reaches no address of the router at all.
	 * Anything arriving on a port and destined to a local address takes
	 * the input hook, which the forward chain never sees, so it is
	 * dropped here.  Keyed on the port, so a spoofed source cannot dodge
	 * it.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_IN, NAT_TYPE_FILTER,
	    NF_INET_LOCAL_IN, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_IN);
	port_rule(&b, req, seq++, NFPROTO_IPV4, NAT_CHAIN_IN, NFT_META_IIFNAME,
	    ports, (uint16_t)strlen(ports));

	/*
	 * Forward filter: a client reaches the internet and nothing else it
	 * may not.  All rules key on the port.  In order: an invalid or
	 * untracked packet, which NAT would pass on unmasqueraded, dropped; a
	 * source that is not the client block (spoofed), and one that is not
	 * the /30's .2 -- the one address net_tap_plan gives a client, which
	 * a DEL's flush is by -- dropped; an ICMP error whose quote is not
	 * to its sender -- one client's quoting another's flow, which conntrack
	 * calls RELATED and the masquerade sends on as the router -- dropped;
	 * a new flow past its source's rate or cap dropped; with peer, a
	 * client to a client out a port accepted; the jump to
	 * dns-fwd, which net_nat_dns fills, the net VM's and dom0's alike:
	 * the one path to the LAN a client has, its resolver's 53; the
	 * jump to lease, which
	 * net_nat_lease fills: a client's packet out any device but the
	 * lease's -- a route the agent's ioctls could make
	 * (an address on a port) leads nowhere -- and to the lease's own
	 * subnet, a LAN outside the ranges next, dropped but from a source
	 * in lan; client to client, every source; client to 10/8, 172.16/12,
	 * 192.168/16 and 169.254/16, dropped but from a source in lan; from
	 * anywhere, to the client block out anything but a port: a reply
	 * de-NATed after its port went, before its flush, is not routed out
	 * by default; a source in nowan, the jump to nowan: to the LAN ranges
	 * accepted, then to nowan-lease, which net_nat_lease fills -- to its
	 * subnet accepted -- and the rest dropped; and last, into a port from
	 * any other device, a packet that is no reply dropped: nothing
	 * outside opens a flow to a client -- a LAN host routing the block
	 * via this host, a byol VM masqueraded out a port as its gateway
	 * (net_nat_bridge).  Everything else from a port falls through and
	 * is masqueraded.  The chain policy
	 * stays accept, so what does not come from a port is the uplink
	 * chains' to judge.  dns-fwd is made here, never flushed here, so a
	 * second call keeps it.
	 */
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_DNSFWD);
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_NOWAN);
	nat_flush(&b, req, seq++, NAT_CHAIN_NOWAN);
	for (i = 0; i < LAN_RANGES; i++)
		accept_rule(&b, req, seq++, NAT_CHAIN_NOWAN, lan_ranges[i][0],
		    lan_ranges[i][1], NULL);
	verdict_rule(&b, req, seq++, NAT_CHAIN_NOWAN, NFT_JUMP,
	    NAT_CHAIN_NOWANL);
	verdict_rule(&b, req, seq++, NAT_CHAIN_NOWAN, NF_DROP, NULL);
	nat_chain(&b, req, seq++, NAT_CHAIN_FWD, NAT_TYPE_FILTER,
	    NF_INET_FORWARD, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_FWD);
	ct_rule(&b, req, seq++, NAT_CHAIN_FWD, ports, (uint16_t)strlen(ports),
	    NFT_CMP_EQ, NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT);
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, ports,
	    NET_TAP_BASE, NET_TAP_BLOCK_MASK, NFT_CMP_NEQ, 0, 0);
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, ports, NET_TAP_GUEST,
	    ~NET_TAP_MASK, NFT_CMP_NEQ, 0, 0);
	quote_rule(&b, req, seq++, NAT_CHAIN_FWD, ports,
	    (uint16_t)strlen(ports));
	source_limit_rule(&b, req, seq++, ports, NAT_SET_RATE, NAT_SET_RATE_ID,
	    elem_limit);
	source_limit_rule(&b, req, seq++, ports, NAT_SET_CAP, NAT_SET_CAP_ID,
	    elem_connlimit);
	if (peer)
		peer_rule(&b, req, seq++, NAT_CHAIN_FWD, ports);
	jump_rule(&b, req, seq++, NAT_CHAIN_FWD, ports, NAT_CHAIN_DNSFWD);
	jump_rule(&b, req, seq++, NAT_CHAIN_FWD, ports, NAT_CHAIN_LEASE);
	nat_rule(&b, req, seq++, NAT_CHAIN_FWD, ports,
	    0, 0, 0, NET_TAP_BASE, NET_TAP_BLOCK_MASK);
	for (i = 0; i < LAN_RANGES; i++)
		lan_rule(&b, req, seq++, NAT_CHAIN_FWD, ports,
		    lan_ranges[i][0], lan_ranges[i][1]);
	out_rule(&b, req, seq++, NAT_CHAIN_FWD, NULL, NET_TAP_BASE,
	    NET_TAP_BLOCK_MASK, ports, (uint16_t)strlen(ports), NULL);
	nowan_jump_rule(&b, req, seq++, ports);
	in_rule(&b, req, seq++, NAT_CHAIN_FWD, ports, (uint16_t)strlen(ports));

	/*
	 * The IPv6 backstop, an ip6 table of the same name: IPv6 is turned
	 * off on each port (net_tap.c), but a port where it is on, or comes
	 * back, forwards nothing.  Its forward chain drops every IPv6 packet
	 * in from a port and every one out to a port, keyed on the port as
	 * the ip table's are.  A kernel with no IPv6 forwards none: no table.
	 */
	if (ip6) {
		nat_table_af(&b, req, seq++, NFPROTO_IPV6);
		nat_chain_af(&b, req, seq++, NFPROTO_IPV6, NAT_CHAIN_FWD,
		    NAT_TYPE_FILTER, NF_INET_FORWARD, FILTER_PRIO);
		nat_flush_af(&b, req, seq++, NFPROTO_IPV6, NAT_CHAIN_FWD);
		port_rule(&b, req, seq++, NFPROTO_IPV6, NAT_CHAIN_FWD,
		    NFT_META_IIFNAME, ports, (uint16_t)strlen(ports));
		port_rule(&b, req, seq++, NFPROTO_IPV6, NAT_CHAIN_FWD,
		    NFT_META_OIFNAME, ports, (uint16_t)strlen(ports));
	}

	/*
	 * With an uplink, the net VM's own output: its ntpd's is dropped
	 * until net_nat_ntp names its servers.
	 */
	if (oif != NULL) {
		nat_chain(&b, req, seq++, NAT_CHAIN_NTPOUT, NAT_TYPE_FILTER,
		    NF_INET_LOCAL_OUT, FILTER_PRIO);
		nat_flush(&b, req, seq++, NAT_CHAIN_NTPOUT);
		ntp_drop_rule(&b, req, seq++);
	}

	/*
	 * The acked messages: the table, nine chains, five flushes, five
	 * sets, eighteen rules and two each range of lan_ranges; with IPv6,
	 * the ip6 table, its forward chain, its flush and its two drops;
	 * with an uplink, ntp-out, its flush and its drop; with peer, its
	 * two accepts -- an NLMSG_ERROR each to collect.
	 */
	return (nat_commit(&b, seq, 38 + 2 * (int)LAN_RANGES + (ip6 ? 5 : 0) +
	    (oif != NULL ? 3 : 0) + (peer ? 2 : 0)));
}

/* True when net/mask (host order) lies in one of lan_ranges. */
static int
lan_range(uint32_t net, uint32_t mask)
{
	size_t	i;

	for (i = 0; i < LAN_RANGES; i++)
		if (mask >= lan_ranges[i][1] &&
		    (net & lan_ranges[i][1]) == lan_ranges[i][0])
			return (1);
	return (0);
}

/*
 * The subnet of a's address in net and mask (host order), and true, when it
 * is a LAN the ranges do not already hold: an IPv4 address with a mask,
 * on neither loopback nor a port (an interface beginning with ports).
 */
static int
host_lan(const struct ifaddrs *a, const char *ports, uint32_t *net,
    uint32_t *mask)
{
	const struct sockaddr_in	*sa, *sm;

	if (a->ifa_addr == NULL || a->ifa_netmask == NULL ||
	    a->ifa_addr->sa_family != AF_INET ||
	    (a->ifa_flags & IFF_LOOPBACK) != 0 ||
	    strncmp(a->ifa_name, ports, strlen(ports)) == 0)
		return (0);
	sa = (const struct sockaddr_in *)(const void *)a->ifa_addr;
	sm = (const struct sockaddr_in *)(const void *)a->ifa_netmask;
	*mask = ntohl(sm->sin_addr.s_addr);
	*net = ntohl(sa->sin_addr.s_addr) & *mask;
	return (*mask != 0 && !lan_range(*net, *mask));
}

/*
 * The subnets the host is on, each a LAN past lan_ranges (host_lan's:
 * a port's, ports the prefix, left out), each once, and not snet/smask
 * (smask 0: none left out), into hl (max of them), net and mask, host
 * order.  Read at each call.  On-link subnets alone: one the host
 * reaches through a router, a VPN's, is the internet to these rules.
 * How many; -1 not read, or (E2BIG) more than max: the room of the
 * caller's batch.
 */
static int
host_lans(const char *ports, uint32_t snet, uint32_t smask,
    uint32_t hl[][2], int max)
{
	struct ifaddrs	*ifa0, *a;
	uint32_t	 net, mask;
	int		 i, n = 0;

	if (getifaddrs(&ifa0) != 0)
		return (-1);
	for (a = ifa0; a != NULL; a = a->ifa_next) {
		if (!host_lan(a, ports, &net, &mask) || (smask != 0 &&
		    net == snet && mask == smask))
			continue;
		for (i = 0; i < n && (hl[i][0] != net || hl[i][1] != mask); i++)
			continue;
		if (i < n)
			continue;
		if (n == max) {
			freeifaddrs(ifa0);
			errno = E2BIG;
			return (-1);
		}
		hl[n][0] = net;
		hl[n++][1] = mask;
	}
	freeifaddrs(ifa0);
	return (n);
}

int
net_nat_lease(const char *ports, const char *oif, uint32_t net,
    uint32_t mask, uint32_t onet, uint32_t omask,
    const struct net_nat_up *also)
{
	struct nlbuf	b;
	uint32_t	seq = 1, hl[NAT_HOST_LANS][2];
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	int		want = 3;	/* the three flushes */
	int		i, n;

	/* A second uplink beside a lease's alone. */
	if (also != NULL && (oif == NULL || oif[0] == '\0' ||
	    also->oif == NULL || also->oif[0] == '\0')) {
		errno = EINVAL;
		return (-1);
	}
	nat_begin(&b, seq++);
	nat_flush(&b, req, seq++, NAT_CHAIN_MASQ);
	nat_flush(&b, req, seq++, NAT_CHAIN_LEASE);
	nat_flush(&b, req, seq++, NAT_CHAIN_NOWANL);
	/* The masquerade: out oif, any device (NULL), or none (""). */
	if (oif == NULL || oif[0] != '\0') {
		nat_masq(&b, req, seq++, NAT_CHAIN_MASQ, NET_TAP_BASE,
		    NET_TAP_BLOCK_MASK, oif, NFT_CMP_EQ);
		want++;
	}
	if (also != NULL) {
		nat_masq(&b, req, seq++, NAT_CHAIN_MASQ, NET_TAP_BASE,
		    NET_TAP_BLOCK_MASK, also->oif, NFT_CMP_EQ);
		want++;
	}
	/* A port's packet out any other device -- all of them for "". */
	if (oif != NULL) {
		out_rule(&b, req, seq++, NAT_CHAIN_LEASE, ports, 0, 0, oif,
		    (uint16_t)(strlen(oif) + 1), also != NULL ? also->oif :
		    NULL);
		want++;
	}
	/*
	 * To the lease's own subnet, and to the one in force till now: a
	 * guest's dropped.  A nowan source's accepted to the lease's alone:
	 * the old one's route may already be gone, and an accept there would
	 * go out the default route, the internet.  The second uplink's subnet
	 * is a lease's as well.
	 */
	if (mask != 0) {
		lan_rule(&b, req, seq++, NAT_CHAIN_LEASE, ports, net & mask,
		    mask);
		accept_rule(&b, req, seq++, NAT_CHAIN_NOWANL, net & mask,
		    mask, oif);
		want += 2;
	}
	if (also != NULL && also->mask != 0) {
		lan_rule(&b, req, seq++, NAT_CHAIN_LEASE, ports,
		    also->net & also->mask, also->mask);
		accept_rule(&b, req, seq++, NAT_CHAIN_NOWANL,
		    also->net & also->mask, also->mask, also->oif);
		want += 2;
	}
	if (omask != 0 && ((onet & omask) != (net & mask) || omask != mask)) {
		lan_rule(&b, req, seq++, NAT_CHAIN_LEASE, ports, onet & omask,
		    omask);
		want++;
	}
	/*
	 * Out any device (a monitor that is not PID 1, byol's: the host's
	 * DHCP, no lease of its own): each subnet the host is on is a LAN
	 * (host_lans, the lease's own left out), whatever its range -- a
	 * guest's dropped, a nowan source's accepted, as a lease's.  Read at
	 * each call, so at each launch.  One wider than /8 is dropped, never
	 * accepted: a lan client does not get half the internet by a host's
	 * wrong mask.  Not read, or more than NAT_HOST_LANS of them: -1, the
	 * rules in force kept, and the launch stops, or a guest would reach
	 * that LAN.
	 */
	if (oif == NULL) {
		if ((n = host_lans(ports, net & mask, mask, hl,
		    NAT_HOST_LANS)) < 0)
			return (-1);
		for (i = 0; i < n; i++) {
			lan_rule(&b, req, seq++, NAT_CHAIN_LEASE, ports,
			    hl[i][0], hl[i][1]);
			want++;
			if (hl[i][1] >= LAN_WIDEST) {
				accept_rule(&b, req, seq++, NAT_CHAIN_NOWANL,
				    hl[i][0], hl[i][1], NULL);
				want++;
			}
		}
	}
	return (nat_commit(&b, seq, want));
}

int
net_nat_reach(uint32_t index, uint32_t reach, int peer)
{
	struct net_tap	nt;
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	int		want = 3;	/* the three destroys */

	if (net_tap_plan(index, &nt) != 0 || reach < SESSION_REACH_GUEST ||
	    reach > SESSION_REACH_FULL) {
		errno = EINVAL;
		return (-1);
	}
	nat_begin(&b, seq++);
	nat_elem(&b, req, seq++, NFT_MSG_DESTROYSETELEM, NAT_SET_LAN,
	    nt.guest_addr);
	nat_elem(&b, req, seq++, NFT_MSG_DESTROYSETELEM, NAT_SET_NOWAN,
	    nt.guest_addr);
	nat_elem(&b, req, seq++, NFT_MSG_DESTROYSETELEM, NAT_SET_PEER,
	    nt.guest_addr);
	if (peer) {
		nat_elem(&b, req, seq++, NFT_MSG_NEWSETELEM, NAT_SET_PEER,
		    nt.guest_addr);
		want++;
	}
	if (reach != SESSION_REACH_GUEST) {
		nat_elem(&b, req, seq++, NFT_MSG_NEWSETELEM, NAT_SET_LAN,
		    nt.guest_addr);
		want++;
	}
	if (reach == SESSION_REACH_LAN) {
		nat_elem(&b, req, seq++, NFT_MSG_NEWSETELEM, NAT_SET_NOWAN,
		    nt.guest_addr);
		want++;
	}
	return (nat_commit(&b, seq, want));
}

int
net_nat_uplink_close(const char *ports)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);

	/*
	 * Input: nothing but loopback opens a connection to this host.  A
	 * reply to one the host opened is not new and comes in.  DHCP rides
	 * a packet socket, ahead of this hook.  (A port is dropped whole by
	 * the input chain of net_nat_ensure.)  "lo" with its NUL: the name,
	 * not a prefix.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_UPIN, NAT_TYPE_FILTER,
	    NF_INET_LOCAL_IN, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_UPIN);
	ct_rule(&b, req, seq++, NAT_CHAIN_UPIN, "lo", sizeof("lo"),
	    NFT_CMP_NEQ, CT_UNSOLICITED);

	/*
	 * Forward: nothing but a port opens a connection through this host.
	 * A LAN host routing the client block via the router reaches no
	 * client; replies to what the clients opened are not new.
	 */
	nat_chain(&b, req, seq++, NAT_CHAIN_UPFWD, NAT_TYPE_FILTER,
	    NF_INET_FORWARD, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_UPFWD);
	ct_rule(&b, req, seq++, NAT_CHAIN_UPFWD, ports,
	    (uint16_t)strlen(ports), NFT_CMP_NEQ, CT_UNSOLICITED);

	/* The table, two chains, two flushes, two rules: seven acks. */
	return (nat_commit(&b, seq, 7));
}

/*
 * The bridges' rules as the last net_nat_bridge laid them, each chain's
 * count (net_nat_bridge_laid's); br_had.laid 0, none laid by this process.
 */
static struct {
	int	laid, post, fwd, in, dns, dnsfwd, lan, fwd6;
} br_had;

/* The length match_if takes for br's whole name. */
static uint16_t
br_len(const struct net_nat_br *br)
{
	return ((uint16_t)(strlen(br->name) + 1));
}

/* bridge-fwd's drop, from the bridge br, of a source not of its subnet. */
static void
bridge_spoof_rule(struct nlbuf *b, uint16_t req, uint32_t seq,
    const struct net_nat_br *br)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_BRFWD);

	match_if(b, NFT_META_IIFNAME, br->name, br_len(br), NFT_CMP_EQ);
	match_addr(b, 12, br->net, br->mask, NFT_CMP_NEQ);	/* ip saddr */
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * bridge-lan's drop of a packet to dnet/dmask, host order: the LAN a
 * guest bridge's guests open no flow to.
 */
static void
bridge_lan_rule(struct nlbuf *b, uint16_t req, uint32_t seq, uint32_t dnet,
    uint32_t dmask)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_BRLAN);

	match_addr(b, 16, dnet, dmask, NFT_CMP_EQ);		/* ip daddr */
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * bridge-fwd's first, for br: in and out the bridge itself accepted, a
 * guest's packet to another guest of it.  Only with br_netfilter does
 * forward see one (in and out its bridge): without, the bridge sends it
 * on and only the pins judge it, so with it as well.
 */
static void
bridge_own_rule(struct nlbuf *b, uint16_t req, uint32_t seq,
    const struct net_nat_br *br)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_BRFWD);

	match_if(b, NFT_META_IIFNAME, br->name, br_len(br), NFT_CMP_EQ);
	match_if(b, NFT_META_OIFNAME, br->name, br_len(br), NFT_CMP_EQ);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/*
 * bridge-fwd's jump to the chain to from br (its whole name); with bits
 * not 0, of a packet whose conntrack state is one of them.
 */
static void
bridge_jump_rule(struct nlbuf *b, uint16_t req, uint32_t seq,
    const struct net_nat_br *br, uint32_t bits, const char *to)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_BRFWD);

	match_if(b, NFT_META_IIFNAME, br->name, br_len(br), NFT_CMP_EQ);
	if (bits != 0)
		match_ct(b, NFT_CT_STATE, bits);
	expr_verdict(b, NFT_JUMP, to);
	rule_end(b, exprs);
}

/*
 * The bridges' DNS rules into b, bridge-dns and bridge-dnsfwd made and
 * flushed: from a full or guest bridge of br's n, a source of its
 * subnet, to its gateway on 53 -- UDP and TCP -- sent to dns; and such a
 * flow, DNAT'd to dns on 53, accepted at forward (dns_fwd_rule, as the
 * session chain's dns-fwd): a guest bridge's jumps there before its LAN
 * drops, so a resolver on the LAN is reached.  None with dns 0.  Host
 * order.  Their acks; the rules' count into *rules, bridge-dnsfwd's
 * into *fwdr.
 */
static int
bridge_dns(struct nlbuf *b, uint16_t req, uint32_t *seq,
    const struct net_nat_br *br, size_t n, uint32_t dns, int *rules,
    int *fwdr)
{
	struct dns_from	f;
	size_t		i;

	nat_chain(b, req, (*seq)++, NAT_CHAIN_BRDNS, NAT_TYPE_NAT,
	    NF_INET_PRE_ROUTING, DSTNAT_PRIO);
	nat_flush(b, req, (*seq)++, NAT_CHAIN_BRDNS);
	nat_chain_jump(b, req, (*seq)++, NAT_CHAIN_BRDNSFWD);
	nat_flush(b, req, (*seq)++, NAT_CHAIN_BRDNSFWD);
	*rules = *fwdr = 0;
	for (i = 0; dns != 0 && i < n; i++) {
		if (!NET_NAT_BR_OUT(&br[i]))
			continue;
		f = (struct dns_from){ br[i].name, br_len(&br[i]), br[i].net,
		    br[i].mask, br[i].gw, 0xFFFFFFFFU };
		dns_rule(b, req, (*seq)++, NAT_CHAIN_BRDNS, &f, IPPROTO_UDP,
		    dns);
		dns_rule(b, req, (*seq)++, NAT_CHAIN_BRDNS, &f, IPPROTO_TCP,
		    dns);
		*rules += 2;
	}
	if (dns != 0) {
		dns_fwd_rule(b, req, (*seq)++, NAT_CHAIN_BRDNSFWD, NULL,
		    IPPROTO_UDP, dns);
		dns_fwd_rule(b, req, (*seq)++, NAT_CHAIN_BRDNSFWD, NULL,
		    IPPROTO_TCP, dns);
		*fwdr = 2;
	}
	return (4 + *rules + *fwdr);
}

/*
 * A forward's DNAT, into chain: a packet to this host's own address
 * (fib daddr type local) on f's protocol and host port, to f's guest
 * address and port.  At prerouting, from any device but br (the guest's
 * bridge) -- a guest reaches the guest itself -- and but a session's
 * port (NET_TAP_PREFIX, NET_VETH_PREFIX): a session reaches none of the
 * host's own, and a forward is one; and from a source off br's subnet:
 * one of it from outside is spoofed, and the guest's reply would go to
 * the guest it names.  br NULL, at output: the host's own connection,
 * but to a loopback address, which a DNAT out of the box would not
 * route back.
 */
static void
fwd_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain,
    const struct net_nat_br *br, const struct net_nat_fwd *f)
{
	uint32_t	local = RTN_LOCAL;
	size_t		exprs = rule_begin(b, req, seq, chain);

	if (br != NULL) {
		match_if(b, NFT_META_IIFNAME, NET_TAP_PREFIX,
		    (uint16_t)strlen(NET_TAP_PREFIX), NFT_CMP_NEQ);
		match_if(b, NFT_META_IIFNAME, NET_VETH_PREFIX,
		    (uint16_t)strlen(NET_VETH_PREFIX), NFT_CMP_NEQ);
		match_if(b, NFT_META_IIFNAME, br->name, br_len(br),
		    NFT_CMP_NEQ);
		match_addr(b, 12, br->net, br->mask, NFT_CMP_NEQ); /* saddr */
	} else
		match_addr(b, 16, NAT_LOOP_NET, NAT_LOOP_MASK,
		    NFT_CMP_NEQ);				/* ip daddr */
	expr_fib(b, NFT_FIB_RESULT_ADDRTYPE, NFTA_FIB_F_DADDR);
	expr_cmp(b, NFT_CMP_EQ, &local, sizeof(local));
	match_dport(b, f->proto, f->host);
	expr_addr(b, f->addr);
	expr_port(b, f->guest);
	expr_dnat(b, 1);
	rule_end(b, exprs);
}

/* The full or guest bridge of br's n whose subnet holds a; NULL, none. */
static const struct net_nat_br *
bridge_of(const struct net_nat_br *br, size_t n, uint32_t a)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if ((a & br[i].mask) == br[i].net)
			return (NET_NAT_BR_OUT(&br[i]) ? &br[i] : NULL);
	return (NULL);
}

/*
 * The forwards' rules into b, their two chains made and flushed first
 * with made: bridge-fwdin (nat at prerouting) and bridge-fwdout (nat at
 * output), one DNAT each per forward of f (nf of them), each its
 * guest's bridge's (bridge_of; every one has one).  Their acks.
 */
static int
bridge_fwds(struct nlbuf *b, uint16_t req, uint32_t *seq,
    const struct net_nat_br *br, size_t n, const struct net_nat_fwd *f,
    size_t nf, int made)
{
	size_t	i;

	if (made) {
		nat_chain(b, req, (*seq)++, NAT_CHAIN_BRFIN, NAT_TYPE_NAT,
		    NF_INET_PRE_ROUTING, DSTNAT_PRIO);
		nat_flush(b, req, (*seq)++, NAT_CHAIN_BRFIN);
		nat_chain(b, req, (*seq)++, NAT_CHAIN_BRFOUT, NAT_TYPE_NAT,
		    NF_INET_LOCAL_OUT, DSTNAT_PRIO);
		nat_flush(b, req, (*seq)++, NAT_CHAIN_BRFOUT);
	}
	for (i = 0; i < nf; i++) {
		fwd_rule(b, req, (*seq)++, NAT_CHAIN_BRFIN,
		    bridge_of(br, n, f[i].addr), &f[i]);
		fwd_rule(b, req, (*seq)++, NAT_CHAIN_BRFOUT, NULL, &f[i]);
	}
	return ((made ? 4 : 0) + 2 * (int)nf);
}

/*
 * bridge-fwd's accept, before its drop of what is no reply into br: a
 * flow a DNAT sent there -- a forward's (bridge-fwdin).
 */
static void
bridge_dnat_rule(struct nlbuf *b, uint16_t req, uint32_t seq,
    const struct net_nat_br *br)
{
	size_t	exprs = rule_begin(b, req, seq, NAT_CHAIN_BRFWD);

	match_if(b, NFT_META_OIFNAME, br->name, br_len(br), NFT_CMP_EQ);
	match_ct(b, NFT_CT_STATUS, IPS_DST_NAT);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/*
 * bridge-fwd's drops of br into b, as net_nat_bridge says: a guest
 * bridge's ICMP error quoting a flow not its guest's dropped
 * (quote_rule: a RELATED one passes bridge-lan), its DNS sent on to
 * bridge-dnsfwd's accepts, then a flow it opens to bridge-lan's drops.
 * Their count.
 */
static int
bridge_fwd_drops(struct nlbuf *b, uint16_t req, uint32_t *seq,
    const struct net_nat_br *br)
{
	ct_rule(b, req, (*seq)++, NAT_CHAIN_BRFWD, br->name, br_len(br),
	    NFT_CMP_EQ, NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT);
	bridge_spoof_rule(b, req, (*seq)++, br);
	if (!NET_NAT_BR_OUT(br)) {
		port_rule(b, req, (*seq)++, NFPROTO_IPV4, NAT_CHAIN_BRFWD,
		    NFT_META_IIFNAME, br->name, br_len(br));
		port_rule(b, req, (*seq)++, NFPROTO_IPV4, NAT_CHAIN_BRFWD,
		    NFT_META_OIFNAME, br->name, br_len(br));
		return (4);
	}
	if (br->reach != NET_NAT_BR_GUEST)
		return (2);
	quote_rule(b, req, (*seq)++, NAT_CHAIN_BRFWD, br->name, br_len(br));
	bridge_jump_rule(b, req, (*seq)++, br, 0, NAT_CHAIN_BRDNSFWD);
	bridge_jump_rule(b, req, (*seq)++, br, CT_UNSOLICITED,
	    NAT_CHAIN_BRLAN);
	return (5);
}

/*
 * bridge-lan, a chain of its own in a transaction of its own, made and
 * rebuilt: lan_ranges' and the host's subnets' drops (hl, nhl of them);
 * nhl -1, past NET_NAT_BR_LANS, one drop of every packet.  bridge-dnsfwd
 * made too, not emptied (bridge_dns fills it): both there before
 * bridge-fwd jumps to them.  0, or -1.
 */
static int
bridge_lan_lay(uint32_t hl[][2], int nhl)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	size_t		i;
	int		lan = 0;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_BRDNSFWD);
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_BRLAN);
	nat_flush(&b, req, seq++, NAT_CHAIN_BRLAN);
	if (nhl < 0) {
		verdict_rule(&b, req, seq++, NAT_CHAIN_BRLAN, NF_DROP, NULL);
		lan = 1;
	} else {
		for (i = 0; i < LAN_RANGES; i++, lan++)
			bridge_lan_rule(&b, req, seq++, lan_ranges[i][0],
			    lan_ranges[i][1]);
		for (i = 0; i < (size_t)nhl; i++, lan++)
			bridge_lan_rule(&b, req, seq++, hl[i][0], hl[i][1]);
	}
	/* The table, two chains, a flush, the rules. */
	if (nat_commit(&b, seq, 4 + lan) != 0)
		return (-1);
	br_had.lan = lan;
	return (0);
}

/*
 * bridge-post, bridge-dns, bridge-dnsfwd and bridge-in of br's n, a
 * transaction of their own (net_nat_bridge says them).  0, or -1.
 */
static int
bridge_in_lay(const struct net_nat_br *br, size_t n, uint32_t dns)
{
	struct nlbuf	b;
	struct dns_from	gwf;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	size_t		i;
	int		want, post = 0, in = 0, bdns, bfwd;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);
	nat_chain(&b, req, seq++, NAT_CHAIN_BRPOST, NAT_TYPE_NAT,
	    NF_INET_POST_ROUTING, SRCNAT_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_BRPOST);
	for (i = 0; i < n; i++)
		if (NET_NAT_BR_OUT(&br[i])) {
			nat_masq(&b, req, seq++, NAT_CHAIN_BRPOST, br[i].net,
			    br[i].mask, br[i].name, NFT_CMP_NEQ);
			post++;
		}
	want = bridge_dns(&b, req, &seq, br, n, dns, &bdns, &bfwd);
	nat_chain(&b, req, seq++, NAT_CHAIN_BRIN, NAT_TYPE_FILTER,
	    NF_INET_LOCAL_IN, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_BRIN);
	for (i = 0; i < n; i++) {
		gwf = (struct dns_from){ br[i].name, br_len(&br[i]), 0, 0,
		    br[i].gw, 0xFFFFFFFFU };
		dns_rule(&b, req, seq++, NAT_CHAIN_BRIN, &gwf, IPPROTO_UDP, 0);
		dns_rule(&b, req, seq++, NAT_CHAIN_BRIN, &gwf, IPPROTO_TCP, 0);
		in += 2;
	}
	/* The table, two chains, two flushes, their rules; bridge-dns's. */
	if (nat_commit(&b, seq, 5 + post + in + want) != 0)
		return (-1);
	br_had.post = post;
	br_had.in = in;
	br_had.dns = bdns;
	br_had.dnsfwd = bfwd;
	return (0);
}

/*
 * bridge-fwd of br's n, and with ip6 the ip6 table's, a transaction of
 * their own (net_nat_bridge says them); bridge-dnsfwd and bridge-lan,
 * which it jumps to, there before.  0, or -1.
 */
static int
bridge_fwd_lay(const struct net_nat_br *br, size_t n, int ip6)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	size_t		i;
	int		fwd = 0, fwd6 = 0;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);
	nat_chain(&b, req, seq++, NAT_CHAIN_BRFWD, NAT_TYPE_FILTER,
	    NF_INET_FORWARD, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_BRFWD);
	for (i = 0; i < n; i++, fwd++)
		bridge_own_rule(&b, req, seq++, &br[i]);
	for (i = 0; i < n; i++)
		fwd += bridge_fwd_drops(&b, req, &seq, &br[i]);
	for (i = 0; i < n; i++)
		if (NET_NAT_BR_OUT(&br[i])) {
			bridge_dnat_rule(&b, req, seq++, &br[i]);
			in_rule(&b, req, seq++, NAT_CHAIN_BRFWD, br[i].name,
			    br_len(&br[i]));
			fwd += 2;
		}
	if (ip6) {
		nat_table_af(&b, req, seq++, NFPROTO_IPV6);
		nat_chain_af(&b, req, seq++, NFPROTO_IPV6, NAT_CHAIN_BRFWD,
		    NAT_TYPE_FILTER, NF_INET_FORWARD, FILTER_PRIO);
		nat_flush_af(&b, req, seq++, NFPROTO_IPV6, NAT_CHAIN_BRFWD);
		for (i = 0; i < n; i++) {
			port_rule(&b, req, seq++, NFPROTO_IPV6,
			    NAT_CHAIN_BRFWD, NFT_META_IIFNAME, br[i].name,
			    br_len(&br[i]));
			port_rule(&b, req, seq++, NFPROTO_IPV6,
			    NAT_CHAIN_BRFWD, NFT_META_OIFNAME, br[i].name,
			    br_len(&br[i]));
			fwd6 += 2;
		}
	}
	/* The table, the chain, its flush, its rules; IPv6's the same. */
	if (nat_commit(&b, seq, 3 + fwd + (ip6 ? 3 + fwd6 : 0)) != 0)
		return (-1);
	br_had.fwd = fwd;
	br_had.fwd6 = fwd6;
	return (0);
}

int
net_nat_bridge(const struct net_nat_br *br, size_t n, uint32_t dns)
{
	uint32_t	hl[NET_NAT_BR_LANS][2];
	int		ip6, nhl;

	br_had.laid = 0;
	if ((ip6 = net_ip6()) == -1)
		return (-1);
	/* A session's ports (NET_TAP_PREFIX) are their own chains'. */
	if ((nhl = host_lans(NET_TAP_PREFIX, 0, 0, hl, NET_NAT_BR_LANS)) ==
	    -1 && errno != E2BIG)
		return (-1);
	/*
	 * Each chain replaced whole in its transaction, a buffer holding no
	 * more: the ones bridge-fwd jumps to, then bridge-fwd, then the
	 * masquerade and the DNS DNAT, so after a flush no packet is
	 * masqueraded or sent on before bridge-fwd's drops are there.
	 */
	if (bridge_lan_lay(hl, nhl) != 0 || bridge_fwd_lay(br, n, ip6) != 0 ||
	    bridge_in_lay(br, n, dns) != 0)
		return (-1);
	br_had.laid = 1;
	return (nhl < 0);
}

int
net_nat_bridge_dns(const struct net_nat_br *br, size_t n, uint32_t dns)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	int		want, rules, fwdr;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);
	want = bridge_dns(&b, req, &seq, br, n, dns, &rules, &fwdr);
	if (nat_commit(&b, seq, 1 + want) != 0)
		return (-1);
	br_had.dns = rules;
	br_had.dnsfwd = fwdr;
	return (0);
}

int
net_nat_bridge_fwd(const struct net_nat_br *br, size_t n,
    const struct net_nat_fwd *f, size_t nf)
{
	struct nlbuf	b;
	uint32_t	seq;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	size_t		at = 0, k;
	int		want;

	for (k = 0; k < nf; k++)
		if (bridge_of(br, n, f[k].addr) == NULL) {
			errno = EINVAL;
			return (-1);
		}
	/* NAT_FWD_CHUNK a transaction: VM_FWD_MAX's are past one buffer. */
	do {
		k = nf - at < NAT_FWD_CHUNK ? nf - at : NAT_FWD_CHUNK;
		seq = 1;
		nat_begin(&b, seq++);
		nat_table(&b, req, seq++);
		want = bridge_fwds(&b, req, &seq, br, n, f + at, k, at == 0);
		if (nat_commit(&b, seq, 1 + want) != 0)
			return (-1);
		at += k;
	} while (at < nf);
	return (0);
}

/* nl_dump's fn for nat_rules: a rule, counted at arg. */
static int
rule_count1(const struct nlmsghdr *h, void *arg)
{
	if (h->nlmsg_type == ((NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE))
		(*(int *)arg)++;
	return (0);
}

/*
 * How many rules chain of the family's table holds, one GETRULE dump:
 * the count, 0 when the table or chain is gone, or -1.
 */
static int
nat_rules(uint8_t family, const char *chain)
{
	struct nlbuf	b;
	int		got = 0;

	memset(&b, 0, sizeof(b));
	nat_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_GETRULE,
	    NLM_F_REQUEST | NLM_F_DUMP, 1, family, 0);
	nl_attr_str(&b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(&b, NFTA_RULE_CHAIN, chain);
	nl_msg_end(&b);
	if (nl_dump(NETLINK_NETFILTER, &b, rule_count1, &got) != 0)
		return (errno == ENOENT ? 0 : -1);
	return (got);
}

int
net_nat_bridge_laid(uint32_t dns, size_t nf)
{
	int	ip6, post, fwd, in, bdns, bfwd, lan, fin, fout, fwd6 = 0;

	if (!br_had.laid)
		return (0);
	if ((ip6 = net_ip6()) == -1 ||
	    (bfwd = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRDNSFWD)) == -1 ||
	    (lan = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRLAN)) == -1 ||
	    (fin = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRFIN)) == -1 ||
	    (fout = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRFOUT)) == -1 ||
	    (post = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRPOST)) == -1 ||
	    (fwd = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRFWD)) == -1 ||
	    (in = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRIN)) == -1 ||
	    (bdns = nat_rules(NFPROTO_IPV4, NAT_CHAIN_BRDNS)) == -1 ||
	    (ip6 && (fwd6 = nat_rules(NFPROTO_IPV6, NAT_CHAIN_BRFWD)) == -1))
		return (-1);
	return (post == br_had.post && fwd == br_had.fwd && in == br_had.in &&
	    lan == br_had.lan &&
	    bdns == (dns != 0 ? br_had.dns : 0) &&
	    bfwd == (dns != 0 ? br_had.dnsfwd : 0) && (size_t)fin == nf &&
	    (size_t)fout == nf && (!ip6 || fwd6 == br_had.fwd6));
}

/*
 * The pins' sets come in two generations, 0 and 1: a lay fills the one
 * the rules do not name, then lays the rules naming it in one
 * transaction, so the switch from the old pins to the new is atomic and
 * no frame meets sets half filled.  pin_gen, the generation the rules
 * name now; -1 none laid by this process (its first lay fills 0).
 */
static int	pin_gen = -1;
static int	pin_lan;	/* the last lay's: a lan bridge, 1 or 0 */
static size_t	pin_nbr;	/* the last lay's bridges */
static size_t	pin_noaddr;	/* the last lay's pins with no address */

/* A pin set's name of generation g into b. */
static const char *
pin_set(char b[PIN_NAME_MAX], const char *set, int g)
{
	(void)snprintf(b, PIN_NAME_MAX, "%s%d", set, g);
	return (b);
}

/* A pin set's id of generation g in a batch (set: 0 guest, 1 ... 4). */
static uint32_t
pin_id(int set, int g)
{
	return (NAT_SET_PIN_ID + 2 * (uint32_t)set + (uint32_t)g);
}

/*
 * A rule of a pin chain (bridge family), up to its expressions, whose
 * nest is returned for rule_end.
 */
static size_t
pin_rule(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain)
{
	return (rule_begin_af(b, req, seq, NFPROTO_BRIDGE, chain));
}

/* payload of the link layer (an Ethernet header) into reg. */
static void
pin_ll(struct nlbuf *b, uint32_t reg, uint32_t offset, uint32_t len)
{
	expr_payload(b, reg, NFT_PAYLOAD_LL_HEADER, offset, len);
}

/* payload of the network header (IPv4's, or ARP's) into reg. */
static void
pin_nh(struct nlbuf *b, uint32_t reg, uint32_t offset, uint32_t len)
{
	expr_payload(b, reg, NFT_PAYLOAD_NETWORK_HEADER, offset, len);
}

/*
 * A port and a MAC, into the registers a pin-port lookup reads: the
 * name's 16 bytes, then the MAC.  The way in, iifname . ether saddr
 * (key IIFNAME, off 6); the way out, oifname . ether daddr (OIFNAME, 0).
 */
static void
pin_port_key(struct nlbuf *b, uint32_t key, uint32_t off)
{
	expr_meta(b, key);
	pin_ll(b, NFT_REG32_04, off, ETH_ALEN);
}

/*
 * The frame's type as its Ethernet header has it (ether type): with a
 * VLAN tag the kernel took off into the skb, the payload still reads
 * 0x8100 there (nft_payload_copy_vlan), where meta protocol would read
 * the inner type -- a tagged frame is none of ours.
 */
static void
pin_type(struct nlbuf *b, uint16_t type)
{
	uint16_t	t = htons(type);

	pin_ll(b, NFT_REG_1, 12, 2);
	expr_cmp(b, NFT_CMP_EQ, &t, sizeof(t));
}

/* A rule of chain with no match: drop. */
static void
pin_drop(struct nlbuf *b, uint16_t req, uint32_t seq, const char *chain)
{
	size_t	exprs = pin_rule(b, req, seq, chain);

	expr_drop(b);
	rule_end(b, exprs);
}

/* The frame's l4 protocol proto, its transport header's 2 bytes at off v. */
static void
pin_l4(struct nlbuf *b, uint8_t proto, uint32_t off, uint32_t len,
    const void *v)
{
	expr_meta(b, NFT_META_L4PROTO);
	expr_cmp(b, NFT_CMP_EQ, &proto, sizeof(proto));
	expr_payload(b, NFT_REG_1, NFT_PAYLOAD_TRANSPORT_HEADER, off, len);
	expr_cmp(b, NFT_CMP_EQ, v, len);
}

static void	pin_ip6_rules(struct nlbuf *, uint16_t, uint32_t *,
		    const char *, int);

/*
 * lan's VM taps (the prefix vtp), their MAC their own (pin_own): no DHCP
 * server's (UDP from 67), router's advertisement (ICMPv6 134) or DHCPv6
 * server's (UDP from 547) -- the host's dhcpcd on lan would take it --
 * the rest passed: their addresses are the LAN's to give.  By the
 * protocol the kernel parsed, a VLAN's tag or none.
 */
static size_t
pin_vtp(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *lan,
    const char *vtp)
{
	size_t	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);

	match_if(b, NFT_META_BRI_IIFNAME, lan, (uint16_t)(strlen(lan) + 1),
	    NFT_CMP_EQ);
	match_if(b, NFT_META_IIFNAME, vtp, (uint16_t)strlen(vtp), NFT_CMP_EQ);
	return (exprs);
}

static void
pin_vtp_rules(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *lan,
    const char *vtp)
{
	static const uint8_t	ra = 134;
	uint16_t		srv4 = htons(67), srv6 = htons(547);
	size_t			exprs;

	exprs = pin_vtp(b, req, seq, lan, vtp);
	pin_l4(b, IPPROTO_UDP, 0, 2, &srv4);
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_vtp(b, req, seq, lan, vtp);
	pin_l4(b, IPPROTO_ICMPV6, 0, 1, &ra);
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_vtp(b, req, seq, lan, vtp);
	pin_l4(b, IPPROTO_UDP, 0, 2, &srv6);
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_vtp(b, req, seq, lan, vtp);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/* From a port of prefix pfx, a source MAC not that port's own: dropped. */
static void
pin_own(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *pfx,
    int g)
{
	char	port[PIN_NAME_MAX];
	size_t	exprs;

	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);
	match_if(b, NFT_META_IIFNAME, pfx, (uint16_t)strlen(pfx),
	    NFT_CMP_EQ);
	pin_port_key(b, NFT_META_IIFNAME, 6);
	expr_lookup(b, pin_set(port, NAT_SET_PPORT, g), pin_id(2, g),
	    NFT_LOOKUP_F_INV);
	expr_drop(b);
	rule_end(b, exprs);
}

/*
 * pin's rules, the sets of generation g: a frame of a bridge none of
 * br's nbr is not pin's.  From a port of prefix ctp (a
 * container's) or vtp (a VM's tap), a source MAC not that port's own,
 * and from any port a guest's MAC but from its own port, dropped.  IPv4
 * to pin-ip, ARP to pin-arp, by the Ethernet header's type; anything
 * else (IPv6, a VLAN's tag, another type) dropped.  With lan, a second
 * bridge: its ports of prefix utp (a user's containers') pinned the
 * same, their IPv6 passed; on either bridge a utp or vtp port's MAC its
 * own; lan's vtp ports no DHCP or IPv6 router's (pin_vtp_rules); lan's
 * other ports' frames not pin's.  Their count of acks.
 */
static int
pin_rules(struct nlbuf *b, uint16_t req, uint32_t *seq,
    const struct net_nat_br *br, size_t nbr, const char *lan,
    const char *ctp, const char *utp, const char *vtp, int g)
{
	char	port[PIN_NAME_MAX], ctmac[PIN_NAME_MAX];
	size_t	exprs, i;

	(void)pin_set(port, NAT_SET_PPORT, g);
	(void)pin_set(ctmac, NAT_SET_PCTMAC, g);
	/* lan's: a port of utp's or vtp's pin's, any other's not. */
	if (lan != NULL) {
		exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);
		match_if(b, NFT_META_BRI_IIFNAME, lan,
		    (uint16_t)(strlen(lan) + 1), NFT_CMP_EQ);
		match_if(b, NFT_META_IIFNAME, utp, (uint16_t)strlen(utp),
		    NFT_CMP_NEQ);
		match_if(b, NFT_META_IIFNAME, vtp, (uint16_t)strlen(vtp),
		    NFT_CMP_NEQ);
		expr_verdict(b, NF_ACCEPT, NULL);
		rule_end(b, exprs);
	}
	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);
	for (i = 0; i < nbr; i++)
		match_if(b, NFT_META_BRI_IIFNAME, br[i].name,
		    br_len(&br[i]), NFT_CMP_NEQ);
	if (lan != NULL)
		match_if(b, NFT_META_BRI_IIFNAME, lan,
		    (uint16_t)(strlen(lan) + 1), NFT_CMP_NEQ);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);

	pin_own(b, req, seq, ctp, g);
	pin_own(b, req, seq, vtp, g);
	if (lan != NULL)
		pin_own(b, req, seq, utp, g);

	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);
	pin_ll(b, NFT_REG_1, 6, ETH_ALEN);		/* ether saddr */
	expr_lookup(b, ctmac, pin_id(1, g), 0);
	pin_port_key(b, NFT_META_IIFNAME, 6);
	expr_lookup(b, port, pin_id(2, g), NFT_LOOKUP_F_INV);
	expr_drop(b);
	rule_end(b, exprs);

	if (lan != NULL)
		pin_vtp_rules(b, req, seq, lan, vtp);

	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);
	pin_type(b, ETH_P_IP);
	expr_verdict(b, NFT_GOTO, NAT_CHAIN_PINIP);
	rule_end(b, exprs);

	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);
	pin_type(b, ETH_P_ARP);
	expr_verdict(b, NFT_GOTO, NAT_CHAIN_PINARP);
	rule_end(b, exprs);

	/*
	 * lan's IPv6, its MAC its port's own (above): no router's
	 * advertisement (ICMPv6 134) or DHCPv6 server's (UDP from 547); its
	 * source its MAC's EUI-64 (its link-local, SLAAC's from it), or ::
	 * (DAD's); the rest dropped.
	 */
	if (lan != NULL)
		pin_ip6_rules(b, req, seq, lan, g);
	pin_drop(b, req, (*seq)++, NAT_CHAIN_PIN);
	return (NAT_PIN_RULES + (lan != NULL ? NAT_PIN_LAN : 0));
}

/* A rule of pin's for lan's IPv6, up to its own match. */
static size_t
pin_ip6(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *lan)
{
	size_t	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PIN);

	match_if(b, NFT_META_BRI_IIFNAME, lan, (uint16_t)(strlen(lan) + 1),
	    NFT_CMP_EQ);
	pin_type(b, ETH_P_IPV6);
	return (exprs);
}

static void
pin_ip6_rules(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *lan,
    int g)
{
	static const uint8_t	ra = 134, any[16];
	uint16_t		srv = htons(547);
	char			iid[PIN_NAME_MAX];
	size_t			exprs;

	exprs = pin_ip6(b, req, seq, lan);
	pin_l4(b, IPPROTO_ICMPV6, 0, 1, &ra);
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_ip6(b, req, seq, lan);
	pin_l4(b, IPPROTO_UDP, 0, 2, &srv);
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_ip6(b, req, seq, lan);
	pin_ll(b, NFT_REG32_00, 6, ETH_ALEN);		/* ether saddr */
	pin_nh(b, NFT_REG32_02, 16, 8);			/* saddr's IID */
	expr_lookup(b, pin_set(iid, NAT_SET_PIID, g), pin_id(4, g), 0);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);

	exprs = pin_ip6(b, req, seq, lan);
	pin_nh(b, NFT_REG_1, 8, sizeof(any));		/* ip6 saddr */
	expr_cmp(b, NFT_CMP_EQ, any, sizeof(any));
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
}

/* pin-ip's: its source MAC . its source address a guest's, or dropped. */
static int
pin_ip_rules(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *lan,
    const char *utp, int g)
{
	char		guest[PIN_NAME_MAX];
	uint32_t	zero = 0;
	uint16_t	srv = htons(67), cli = htons(68);
	size_t		exprs;

	/* A user's port is no DHCP server's: UDP from 67 dropped. */
	if (lan != NULL) {
		exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PINIP);
		match_if(b, NFT_META_IIFNAME, utp, (uint16_t)strlen(utp),
		    NFT_CMP_EQ);
		pin_l4(b, IPPROTO_UDP, 0, 2, &srv);
		expr_drop(b);
		rule_end(b, exprs);
	}
	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PINIP);
	pin_ll(b, NFT_REG32_00, 6, ETH_ALEN);		/* ether saddr */
	pin_nh(b, NFT_REG32_02, 12, 4);			/* ip saddr */
	expr_lookup(b, pin_set(guest, NAT_SET_PGUEST, g), pin_id(0, g), 0);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);
	/*
	 * lan's DHCP: a lease asked from 0.0.0.0, UDP 68 to 67 alone, its
	 * MAC its port's own (pin's): no address of its own yet, or one
	 * lost.
	 */
	if (lan != NULL) {
		exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PINIP);
		match_if(b, NFT_META_BRI_IIFNAME, lan,
		    (uint16_t)(strlen(lan) + 1), NFT_CMP_EQ);
		pin_nh(b, NFT_REG_1, 12, 4);		/* ip saddr */
		expr_cmp(b, NFT_CMP_EQ, &zero, sizeof(zero));
		pin_l4(b, IPPROTO_UDP, 0, 2, &cli);
		expr_payload(b, NFT_REG_1, NFT_PAYLOAD_TRANSPORT_HEADER, 2, 2);
		expr_cmp(b, NFT_CMP_EQ, &srv, sizeof(srv));
		expr_verdict(b, NF_ACCEPT, NULL);
		rule_end(b, exprs);
	}
	pin_drop(b, req, (*seq)++, NAT_CHAIN_PINIP);
	return (NAT_PINIP_RULES + (lan != NULL ? NAT_PINIP_LAN : 0));
}

/*
 * Match the len bytes at the link layer's lo and the network header's
 * no the same: each into a register of its own, one xor'd with the
 * other, none set.  len at most 4.
 */
static void
pin_same(struct nlbuf *b, uint32_t lo, uint32_t no, uint32_t len)
{
	uint32_t	zero = 0;

	pin_ll(b, NFT_REG_1, lo, len);
	pin_nh(b, NFT_REG_2, no, len);
	expr_xor2(b);
	expr_cmp(b, NFT_CMP_EQ, &zero, sizeof(zero));
}

/*
 * pin-arp's: an ARP not Ethernet's for IPv4 (htype 1, ptype IPv4, hlen
 * 6, plen 4: the offsets below are its) dropped; its source MAC . its
 * sender address, and its sender MAC . its sender address, a guest's,
 * accepted; a probe's (sender address 0.0.0.0) from a guest's MAC with
 * its sender MAC its source MAC accepted -- a MAC no guest has learned
 * by none; the rest dropped.
 */
static int
pin_arp_rules(struct nlbuf *b, uint16_t req, uint32_t *seq, int g)
{
	static const uint8_t	eth4[6] = { 0x00, 0x01, 0x08, 0x00, ETH_ALEN,
	    4 };
	uint32_t		zero = 0;
	char			guest[PIN_NAME_MAX], mac[PIN_NAME_MAX];
	size_t			exprs;

	(void)pin_set(guest, NAT_SET_PGUEST, g);
	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PINARP);
	pin_nh(b, NFT_REG_1, 0, sizeof(eth4));
	expr_cmp(b, NFT_CMP_NEQ, eth4, sizeof(eth4));
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PINARP);
	pin_ll(b, NFT_REG32_00, 6, ETH_ALEN);		/* ether saddr */
	pin_nh(b, NFT_REG32_02, 14, 4);			/* arp spa */
	expr_lookup(b, guest, pin_id(0, g), 0);
	pin_nh(b, NFT_REG32_00, 8, ETH_ALEN);		/* arp sha */
	pin_nh(b, NFT_REG32_02, 14, 4);
	expr_lookup(b, guest, pin_id(0, g), 0);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);

	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PINARP);
	pin_nh(b, NFT_REG_1, 14, 4);			/* arp spa */
	expr_cmp(b, NFT_CMP_EQ, &zero, sizeof(zero));
	pin_ll(b, NFT_REG_1, 6, ETH_ALEN);		/* ether saddr */
	expr_lookup(b, pin_set(mac, NAT_SET_PMAC, g), pin_id(3, g), 0);
	pin_same(b, 6, 8, 4);				/* saddr, sha */
	pin_same(b, 10, 12, 2);
	expr_verdict(b, NF_ACCEPT, NULL);
	rule_end(b, exprs);

	pin_drop(b, req, (*seq)++, NAT_CHAIN_PINARP);
	return (NAT_PINARP_RULES);
}

/*
 * pin-in's, the bridge's input: a frame from a port of br to a
 * link-local destination (01:80:c2:00:00:0x, STP's, LLDP's) goes to the
 * host's stack as from the port, not the bridge, past every rule of
 * br's own and pin's prerouting -- dropped, and so not learned either.
 */
static void
pin_in_rule(struct nlbuf *b, uint16_t req, uint32_t *seq, const char *br,
    const char *pfx)
{
	static const uint8_t	ll[4] = { 0x01, 0x80, 0xc2, 0x00 };
	uint32_t		mask, zero = 0;
	uint8_t			m[4] = { 0xff, 0xf0, 0x00, 0x00 };
	size_t			exprs;

	memcpy(&mask, m, sizeof(mask));
	exprs = pin_rule(b, req, (*seq)++, NAT_CHAIN_PININ);
	match_if(b, NFT_META_BRI_IIFNAME, br, (uint16_t)(strlen(br) + 1),
	    NFT_CMP_EQ);
	if (pfx != NULL)
		match_if(b, NFT_META_IIFNAME, pfx, (uint16_t)strlen(pfx),
		    NFT_CMP_EQ);
	pin_ll(b, NFT_REG_1, 0, sizeof(ll));		/* ether daddr */
	expr_cmp(b, NFT_CMP_EQ, ll, sizeof(ll));
	pin_ll(b, NFT_REG_1, 4, 2);
	expr_bitwise(b, mask);
	expr_cmp(b, NFT_CMP_EQ, &zero, sizeof(zero));
	expr_drop(b);
	rule_end(b, exprs);
}

/* pin-in's: each of br's nbr every port's; lan's, its utp and vtp ports'. */
static int
pin_in_rules(struct nlbuf *b, uint16_t req, uint32_t *seq,
    const struct net_nat_br *br, size_t nbr, const char *lan,
    const char *utp, const char *vtp)
{
	size_t	i;

	for (i = 0; i < nbr; i++)
		pin_in_rule(b, req, seq, br[i].name, NULL);
	if (lan != NULL) {
		pin_in_rule(b, req, seq, lan, utp);
		pin_in_rule(b, req, seq, lan, vtp);
	}
	return ((int)nbr * NAT_PININ_RULES + (lan != NULL ? NAT_PININ_LAN :
	    0));
}

/*
 * A pin-fwd's or pin-out's rules, the bridge's way out a port (chain),
 * the sets of generation g: out a port of vtp (a VM's tap, whose MAC
 * the fd's holder may set, so the bridge's table names it for another's)
 * a unicast destination not its guest's own, and out any port a guest's
 * MAC but its own port, dropped.  Their count of acks.
 */
static int
pin_out_rules(struct nlbuf *b, uint16_t req, uint32_t *seq,
    const char *chain, const char *vtp, int g)
{
	static const uint8_t	group[4] = { 0x01, 0x00, 0x00, 0x00 };
	uint32_t		mask, zero = 0;
	char			port[PIN_NAME_MAX], ctmac[PIN_NAME_MAX];
	size_t			exprs;

	memcpy(&mask, group, sizeof(mask));
	(void)pin_set(port, NAT_SET_PPORT, g);
	exprs = pin_rule(b, req, (*seq)++, chain);
	match_if(b, NFT_META_OIFNAME, vtp, (uint16_t)strlen(vtp), NFT_CMP_EQ);
	pin_ll(b, NFT_REG_1, 0, 1);			/* ether daddr's I/G */
	expr_bitwise(b, mask);
	expr_cmp(b, NFT_CMP_EQ, &zero, sizeof(zero));
	pin_port_key(b, NFT_META_OIFNAME, 0);
	expr_lookup(b, port, pin_id(2, g), NFT_LOOKUP_F_INV);
	expr_drop(b);
	rule_end(b, exprs);

	exprs = pin_rule(b, req, (*seq)++, chain);
	pin_ll(b, NFT_REG_1, 0, ETH_ALEN);		/* ether daddr */
	expr_lookup(b, pin_set(ctmac, NAT_SET_PCTMAC, g), pin_id(1, g), 0);
	pin_port_key(b, NFT_META_OIFNAME, 0);
	expr_lookup(b, port, pin_id(2, g), NFT_LOOKUP_F_INV);
	expr_drop(b);
	rule_end(b, exprs);
	return (NAT_PINOUT_RULES);
}

/* One set's elements, from (key len klen each), n of them, one message. */
static void
pin_elems(struct nlbuf *b, uint16_t req, uint32_t seq, const char *name,
    const uint8_t *keys, size_t klen, size_t n)
{
	size_t	i, l, e, k;

	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWSETELEM,
	    req | NLM_F_CREATE, seq, NFPROTO_BRIDGE, 0);
	nl_attr_str(b, NFTA_SET_ELEM_LIST_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_SET_ELEM_LIST_SET, name);
	l = nl_nest(b, NFTA_SET_ELEM_LIST_ELEMENTS);
	for (i = 0; i < n; i++) {
		e = nl_nest(b, NFTA_LIST_ELEM);
		k = nl_nest(b, NFTA_SET_ELEM_KEY);
		nl_attr(b, NFTA_DATA_VALUE, keys + i * klen, (uint16_t)klen);
		nl_nest_end(b, k);
		nl_nest_end(b, e);
	}
	nl_nest_end(b, l);
	nl_msg_end(b);
}

/* A set's elements flushed: a DELSETELEM with none named. */
static void
pin_flush(struct nlbuf *b, uint16_t req, uint32_t seq, const char *name)
{
	nat_msg(b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELSETELEM, req, seq,
	    NFPROTO_BRIDGE, 0);
	nl_attr_str(b, NFTA_SET_ELEM_LIST_TABLE, NAT_TABLE);
	nl_attr_str(b, NFTA_SET_ELEM_LIST_SET, name);
	nl_msg_end(b);
}

/*
 * A set's keys, n of them (klen each), added in transactions of
 * PIN_ELEMS: the sets past one buffer's room.  No rule names the set
 * yet.  0, or -1.
 */
static int
pin_add(const char *name, const uint8_t *keys, size_t klen, size_t n)
{
	struct nlbuf	b;
	uint32_t	seq;
	size_t		at, k;

	for (at = 0; at < n; at += k) {
		k = n - at < PIN_ELEMS ? n - at : PIN_ELEMS;
		seq = 1;
		nat_begin(&b, seq++);
		pin_elems(&b, NLM_F_REQUEST | NLM_F_ACK, seq++, name,
		    keys + at * klen, klen, k);
		if (nat_commit(&b, seq, 1) != 0)
			return (-1);
	}
	return (0);
}

/* The pins' three sets' keys of p (n), nct of them a container's. */
struct pin_keys {
	uint8_t	*guest, *ctmac, *port, *mac, *iid;
	size_t	 n, ng, nct;		/* ng: the guests with an address */
};

static void
pin_keys_free(struct pin_keys *k)
{
	free(k->guest);
	free(k->ctmac);
	free(k->port);
	free(k->mac);
	free(k->iid);
}

static int
pin_keys(struct pin_keys *k, const struct net_nat_pin *p, size_t n)
{
	uint8_t		*e;
	uint32_t	 a;
	size_t		 i, l;

	memset(k, 0, sizeof(*k));
	k->n = n;
	if (n == 0)
		return (0);
	if ((k->guest = calloc(n, PIN_GUEST_LEN)) == NULL ||
	    (k->ctmac = calloc(n, ETH_ALEN)) == NULL ||
	    (k->port = calloc(n, PIN_PORT_LEN)) == NULL ||
	    (k->mac = calloc(n, ETH_ALEN)) == NULL ||
	    (k->iid = calloc(n, PIN_IID_LEN)) == NULL) {
		pin_keys_free(k);
		return (-1);
	}
	for (i = 0; i < n; i++) {
		/* No address (a lease not held): no IPv4 of its own passes. */
		if (p[i].addr != 0) {
			a = htonl(p[i].addr);
			memcpy(k->guest + k->ng * PIN_GUEST_LEN, p[i].mac,
			    ETH_ALEN);
			memcpy(k->guest + k->ng * PIN_GUEST_LEN + PIN_MAC_REG,
			    &a, sizeof(a));
			k->ng++;
		}
		memcpy(k->mac + i * ETH_ALEN, p[i].mac, ETH_ALEN);
		/* Its EUI-64: the MAC, its U/L bit flipped, ff:fe between. */
		e = k->iid + i * PIN_IID_LEN;
		memcpy(e, p[i].mac, ETH_ALEN);
		e += PIN_MAC_REG;
		e[0] = p[i].mac[0] ^ 0x02;
		e[1] = p[i].mac[1];
		e[2] = p[i].mac[2];
		e[3] = 0xff;
		e[4] = 0xfe;
		memcpy(e + 5, p[i].mac + 3, 3);
		if (p[i].port[0] == '\0')
			continue;
		l = strnlen(p[i].port, sizeof(p[i].port));
		memcpy(k->ctmac + k->nct * ETH_ALEN, p[i].mac, ETH_ALEN);
		memcpy(k->port + k->nct * PIN_PORT_LEN, p[i].port,
		    l < IFNAMSIZ ? l : IFNAMSIZ - 1);
		memcpy(k->port + k->nct * PIN_PORT_LEN + IFNAMSIZ, p[i].mac,
		    ETH_ALEN);
		k->nct++;
	}
	return (0);
}

/* nl_dump's fn for net_nat_pin_live: a pin-ip rule's set's generation. */
static int
live1(const struct nlmsghdr *h, void *arg)
{
	char	name[PIN_NAME_MAX];
	int	g;

	if (h->nlmsg_type != ((NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE))
		return (0);
	for (g = 0; g < 2; g++)
		if (memmem(h, h->nlmsg_len, pin_set(name, NAT_SET_PGUEST, g),
		    strlen(name) + 1) != NULL)
			*(int *)arg = g;
	return (0);
}

int
net_nat_pin_live(void)
{
	struct nlbuf	b;
	int		g = -1;

	memset(&b, 0, sizeof(b));
	nat_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_GETRULE,
	    NLM_F_REQUEST | NLM_F_DUMP, 1, NFPROTO_BRIDGE, 0);
	nl_attr_str(&b, NFTA_RULE_TABLE, NAT_TABLE);
	nl_attr_str(&b, NFTA_RULE_CHAIN, NAT_CHAIN_PINIP);
	nl_msg_end(&b);
	if (nl_dump(NETLINK_NETFILTER, &b, live1, &g) != 0)
		return (errno == ENOENT ? -1 : -2);
	return (g);
}

int
net_nat_bridge_pin(const struct net_nat_br *br, size_t nbr, const char *lan,
    const char *ctp, const char *utp, const char *vtp,
    const struct net_nat_pin *p, size_t n)
{
	static const char *const	sets[NAT_PIN_SETS] = { NAT_SET_PGUEST,
	    NAT_SET_PCTMAC, NAT_SET_PPORT, NAT_SET_PMAC, NAT_SET_PIID };
	static const uint32_t		klen[NAT_PIN_SETS] = { PIN_GUEST_LEN,
	    ETH_ALEN, PIN_PORT_LEN, ETH_ALEN, PIN_IID_LEN };
	static const int		fill[NAT_PIN_SETS] = { 1, 2, 3, 4, 0 };
	struct pin_keys	 k;
	struct nlbuf	 b;
	const uint8_t	*keys[NAT_PIN_SETS];
	size_t		 kn[NAT_PIN_SETS];
	char		 name[PIN_NAME_MAX];
	uint32_t	 seq = 1;
	uint16_t	 req = NLM_F_REQUEST | NLM_F_ACK;
	int		 g, want = 1, i, rc = -1;

	/* The generation no rule names: a run's first lay asks the kernel. */
	if (pin_gen == -1 && (pin_gen = net_nat_pin_live()) == -2)
		return (-1);
	g = pin_gen == 0 ? 1 : 0;
	if (pin_keys(&k, p, n) != 0)
		return (-1);
	keys[0] = k.guest, keys[1] = k.ctmac, keys[2] = k.port;
	keys[3] = k.mac, keys[4] = k.iid;
	kn[0] = k.ng, kn[1] = k.nct, kn[2] = k.nct, kn[3] = k.n, kn[4] = k.n;

	/*
	 * Generation g's sets made, emptied, filled: no rule names them.
	 * The containers' first and the guests' last all the same: a rule
	 * somehow naming g passes a guest only once every container's port
	 * and MAC is in.
	 */
	nat_begin(&b, seq++);
	nat_table_af(&b, req, seq++, NFPROTO_BRIDGE);
	for (i = 0; i < NAT_PIN_SETS; i++) {
		nat_set_af(&b, req, seq++, NFPROTO_BRIDGE,
		    pin_set(name, sets[i], g), pin_id(i, g), 0, klen[i]);
		pin_flush(&b, req, seq++, name);
		want += 2;
	}
	if (nat_commit(&b, seq, want) != 0)
		goto out;
	for (i = 0; i < NAT_PIN_SETS; i++)
		if (pin_add(pin_set(name, sets[fill[i]], g), keys[fill[i]],
		    klen[fill[i]], kn[fill[i]]) != 0)
			goto out;

	/* The chains' rules naming them, in one transaction: the switch. */
	seq = 1;
	want = 0;
	nat_begin(&b, seq++);
	nat_chain_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PIN,
	    NAT_TYPE_FILTER, NF_BR_PRE_ROUTING,
	    (uint32_t)NF_BR_PRI_FILTER_BRIDGED);
	nat_chain_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PININ,
	    NAT_TYPE_FILTER, NF_BR_LOCAL_IN,
	    (uint32_t)NF_BR_PRI_FILTER_BRIDGED);
	nat_chain_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINFWD,
	    NAT_TYPE_FILTER, NF_BR_FORWARD,
	    (uint32_t)NF_BR_PRI_FILTER_BRIDGED);
	nat_chain_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINOUT,
	    NAT_TYPE_FILTER, NF_BR_LOCAL_OUT,
	    (uint32_t)NF_BR_PRI_FILTER_BRIDGED);
	nat_chain_jump_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINIP);
	nat_chain_jump_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINARP);
	nat_flush_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PIN);
	nat_flush_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PININ);
	nat_flush_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINFWD);
	nat_flush_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINOUT);
	nat_flush_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINIP);
	nat_flush_af(&b, req, seq++, NFPROTO_BRIDGE, NAT_CHAIN_PINARP);
	want += 12;
	if (lan == NULL || utp == NULL)
		lan = utp = NULL;
	want += pin_rules(&b, req, &seq, br, nbr, lan, ctp, utp, vtp, g);
	want += pin_ip_rules(&b, req, &seq, lan, utp, g);
	want += pin_arp_rules(&b, req, &seq, g);
	want += pin_in_rules(&b, req, &seq, br, nbr, lan, utp, vtp);
	want += pin_out_rules(&b, req, &seq, NAT_CHAIN_PINFWD, vtp, g);
	want += pin_out_rules(&b, req, &seq, NAT_CHAIN_PINOUT, vtp, g);
	if (nat_commit(&b, seq, want) != 0)
		goto out;
	pin_gen = g;
	pin_lan = lan != NULL;
	pin_nbr = nbr;
	pin_noaddr = k.n - k.ng;
	rc = 0;
out:
	pin_keys_free(&k);
	return (rc);
}

/* nl_dump's fn for pin_count: a set's elements in a message, counted. */
static int
elem_count1(const struct nlmsghdr *h, void *arg)
{
	const struct nlattr	*a, *e;
	size_t			 off, left, eoff;

	if (h->nlmsg_type != ((NFNL_SUBSYS_NFTABLES << 8) |
	    NFT_MSG_NEWSETELEM))
		return (0);
	off = NLMSG_LENGTH(sizeof(struct nfgenmsg));
	while (off + NLA_HDRLEN <= h->nlmsg_len) {
		a = (const struct nlattr *)((const uint8_t *)h + off);
		if (a->nla_len < NLA_HDRLEN || off + a->nla_len > h->nlmsg_len)
			break;
		if ((a->nla_type & NLA_TYPE_MASK) ==
		    NFTA_SET_ELEM_LIST_ELEMENTS) {
			left = a->nla_len - NLA_HDRLEN;
			for (eoff = 0; eoff + NLA_HDRLEN <= left;) {
				e = (const struct nlattr *)((const uint8_t *)a +
				    NLA_HDRLEN + eoff);
				if (e->nla_len < NLA_HDRLEN)
					break;
				(*(size_t *)arg)++;
				eoff += NLA_ALIGN(e->nla_len);
			}
		}
		off += NLA_ALIGN(a->nla_len);
	}
	return (0);
}

/* How many elements set (bridge family) holds: the count, or -1. */
static ssize_t
pin_count(const char *set)
{
	struct nlbuf	b;
	size_t		got = 0;

	memset(&b, 0, sizeof(b));
	nat_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_GETSETELEM,
	    NLM_F_REQUEST | NLM_F_DUMP, 1, NFPROTO_BRIDGE, 0);
	nl_attr_str(&b, NFTA_SET_ELEM_LIST_TABLE, NAT_TABLE);
	nl_attr_str(&b, NFTA_SET_ELEM_LIST_SET, set);
	nl_msg_end(&b);
	if (nl_dump(NETLINK_NETFILTER, &b, elem_count1, &got) != 0)
		return (errno == ENOENT ? 0 : -1);
	return ((ssize_t)got);
}

int
net_nat_pin_laid(size_t n, size_t nct)
{
	char	name[PIN_NAME_MAX];
	ssize_t	guest, ctmac, port, mac, iid;
	int	pin, ip, arp, in, fwd, out;

	if (pin_gen == -1)
		return (0);
	if ((pin = nat_rules(NFPROTO_BRIDGE, NAT_CHAIN_PIN)) == -1 ||
	    (fwd = nat_rules(NFPROTO_BRIDGE, NAT_CHAIN_PINFWD)) == -1 ||
	    (out = nat_rules(NFPROTO_BRIDGE, NAT_CHAIN_PINOUT)) == -1 ||
	    (ip = nat_rules(NFPROTO_BRIDGE, NAT_CHAIN_PINIP)) == -1 ||
	    (arp = nat_rules(NFPROTO_BRIDGE, NAT_CHAIN_PINARP)) == -1 ||
	    (in = nat_rules(NFPROTO_BRIDGE, NAT_CHAIN_PININ)) == -1 ||
	    (guest = pin_count(pin_set(name, NAT_SET_PGUEST, pin_gen))) == -1 ||
	    (ctmac = pin_count(pin_set(name, NAT_SET_PCTMAC, pin_gen))) == -1 ||
	    (port = pin_count(pin_set(name, NAT_SET_PPORT, pin_gen))) == -1 ||
	    (mac = pin_count(pin_set(name, NAT_SET_PMAC, pin_gen))) == -1 ||
	    (iid = pin_count(pin_set(name, NAT_SET_PIID, pin_gen))) == -1)
		return (-1);
	return (pin == NAT_PIN_RULES + (pin_lan ? NAT_PIN_LAN : 0) &&
	    ip == NAT_PINIP_RULES + (pin_lan ? NAT_PINIP_LAN : 0) &&
	    arp == NAT_PINARP_RULES &&
	    in == (int)pin_nbr * NAT_PININ_RULES + (pin_lan ? NAT_PININ_LAN :
	    0) &&
	    fwd == NAT_PINOUT_RULES && out == NAT_PINOUT_RULES &&
	    (size_t)guest + pin_noaddr == n && (size_t)ctmac == nct &&
	    (size_t)port == nct && (size_t)mac == n && (size_t)iid == n);
}

int
net_nat_dns(const char *ports, const char *oif, uint32_t dns)
{
	struct nlbuf	b;
	struct dns_from	f = { ports, (uint16_t)strlen(ports), 0, 0,
	    NET_TAP_BASE | NET_TAP_HOST, NET_TAP_BLOCK_MASK | ~NET_TAP_MASK };
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	int		want;

	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);
	nat_chain(&b, req, seq++, NAT_CHAIN_DNS, NAT_TYPE_NAT,
	    NF_INET_PRE_ROUTING, DSTNAT_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_DNS);
	nat_chain_jump(&b, req, seq++, NAT_CHAIN_DNSFWD);
	nat_flush(&b, req, seq++, NAT_CHAIN_DNSFWD);
	/* The table, two chains, two flushes: five acks; four rules more. */
	want = 5;
	if (dns != 0) {
		/* To any tag's gateway: each the net VM's, one resolver. */
		dns_rule(&b, req, seq++, NAT_CHAIN_DNS, &f, IPPROTO_UDP, dns);
		dns_rule(&b, req, seq++, NAT_CHAIN_DNS, &f, IPPROTO_TCP, dns);
		dns_fwd_rule(&b, req, seq++, NAT_CHAIN_DNSFWD, oif,
		    IPPROTO_UDP, dns);
		dns_fwd_rule(&b, req, seq++, NAT_CHAIN_DNSFWD, oif,
		    IPPROTO_TCP, dns);
		want += 4;
	}
	return (nat_commit(&b, seq, want));
}

int
net_nat_ntp(const char *oif, const uint32_t *srv, int n)
{
	struct nlbuf	b;
	uint32_t	seq = 1;
	uint16_t	req = NLM_F_REQUEST | NLM_F_ACK;
	int		i;

	if (n < 1 || n > NET_DHCP_NTP_MAX) {
		errno = EINVAL;
		return (-1);
	}
	nat_begin(&b, seq++);
	nat_table(&b, req, seq++);
	nat_chain(&b, req, seq++, NAT_CHAIN_NTPOUT, NAT_TYPE_FILTER,
	    NF_INET_LOCAL_OUT, FILTER_PRIO);
	nat_flush(&b, req, seq++, NAT_CHAIN_NTPOUT);
	for (i = 0; i < n; i++)
		ntp_out_rule(&b, req, seq++, oif, srv[i]);
	ntp_drop_rule(&b, req, seq++);
	/* The table, the chain, its flush, n accepts and the drop. */
	return (nat_commit(&b, seq, 4 + n));
}

/*
 * The filter's bits, "match the source" and "match the destination" of
 * the tuple it names: the kernel's CTA_FILTER_F_CTA_IP_SRC and _DST
 * (net/netfilter/nf_internals.h), values of the netlink ABI that no uapi
 * header carries.
 */
#define CT_FILTER_IP_SRC	(1U << 0)
#define CT_FILTER_IP_DST	(1U << 1)

/*
 * One CT_DELETE filtered by an address (network order) of a tuple:
 * tuple CTA_TUPLE_ORIG or _REPLY, attr CTA_IP_V4_SRC or _DST, bit its
 * filter's; the kernel's ctnetlink flushes every entry it matches.  0, or
 * -1 with errno.
 */
static int
ct_flush(uint16_t tuple, uint16_t attr, uint32_t addr, uint32_t bit)
{
	struct nlbuf	b;
	struct nfgenmsg	nfg;
	size_t		t, ip, filter;
	int		fd, rv;

	memset(&b, 0, sizeof(b));
	memset(&nfg, 0, sizeof(nfg));
	nfg.nfgen_family = AF_INET;
	nfg.version = NFNETLINK_V0;
	nl_msg(&b, (NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_DELETE,
	    NLM_F_REQUEST | NLM_F_ACK, 1, &nfg, sizeof(nfg));
	t = nl_nest(&b, tuple);
	ip = nl_nest(&b, CTA_TUPLE_IP);
	nl_attr(&b, attr, &addr, sizeof(addr));
	nl_nest_end(&b, ip);
	nl_nest_end(&b, t);
	filter = nl_nest(&b, CTA_FILTER);
	nl_attr(&b, tuple == CTA_TUPLE_ORIG ? CTA_FILTER_ORIG_FLAGS :
	    CTA_FILTER_REPLY_FLAGS, &bit, sizeof(bit));
	nl_nest_end(&b, filter);
	nl_msg_end(&b);
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	if (fd == -1)
		return (-1);
	rv = nl_talk(fd, &b, 1);
	(void)close(fd);
	return (rv);
}

int
net_nat_ct_flush(uint32_t tag)
{
	struct net_tap	nt;

	if (tag < 1 || net_tap_plan(tag, &nt) != 0) {
		errno = EINVAL;
		return (-1);
	}
	return (ct_flush(CTA_TUPLE_ORIG, CTA_IP_V4_SRC, htonl(nt.guest_addr),
	    CT_FILTER_IP_SRC));
}

int
net_nat_ct_flush_masq(uint32_t addr)
{
	if (addr == 0) {
		errno = EINVAL;
		return (-1);
	}
	return (ct_flush(CTA_TUPLE_REPLY, CTA_IP_V4_DST, htonl(addr),
	    CT_FILTER_IP_DST));
}

/*
 * The attribute of type t in the n bytes of attributes at p: its payload
 * and, at *len, its length; NULL when absent.
 */
static const uint8_t *
ct_attr(const void *p, size_t n, uint16_t t, size_t *len)
{
	const struct rtattr	*a = p;
	int			 left = (int)n;

	for (; RTA_OK(a, left); a = RTA_NEXT(a, left))
		if ((a->rta_type & NLA_TYPE_MASK) == t) {
			*len = RTA_PAYLOAD(a);
			return (RTA_DATA(a));
		}
	return (NULL);
}

/*
 * Which entries a flush deletes, the delete socket, the count: with f,
 * those to one of this host's own addresses (local, nlocal of them) on
 * one of f's host ports, nf of them (net_nat_ct_flush_fwd); else, with
 * gw 0, those a source off net/mask opened into it (net_nat_ct_flush_in);
 * else those from net/mask to gw's 53 (net_nat_ct_flush_dns).  Host
 * order.
 */
#define CT_LOCAL_MAX	64		/* the host's own addresses read */
struct ct_in {
	uint32_t			 net, mask, gw;
	int				 lan, nhl;	/* to the LAN */
	uint32_t			 hl[NET_NAT_BR_LANS][2];
	const struct net_nat_fwd	*f;
	size_t				 nf;
	uint32_t			 local[CT_LOCAL_MAX];
	size_t				 nlocal;
	int				 fd, gone;
};

/* Whether the entry of original tuple orig (on bytes), src to dst, is c's. */
static int
ct_in_match(const struct ct_in *c, const uint8_t *orig, size_t on,
    uint32_t src, uint32_t dst)
{
	const uint8_t	*pr, *p, *pn8;
	size_t		 pn, n, i;
	uint16_t	 port;

	if (c->f != NULL) {
		for (i = 0; i < c->nlocal && c->local[i] != dst; i++)
			;
		if (i == c->nlocal ||
		    (pr = ct_attr(orig, on, CTA_TUPLE_PROTO, &pn)) == NULL ||
		    (pn8 = ct_attr(pr, pn, CTA_PROTO_NUM, &n)) == NULL ||
		    n != 1 ||
		    (p = ct_attr(pr, pn, CTA_PROTO_DST_PORT, &n)) == NULL ||
		    n != 2)
			return (0);
		memcpy(&port, p, sizeof(port));
		for (i = 0; i < c->nf; i++)
			if (c->f[i].proto == *pn8 &&
			    c->f[i].host == ntohs(port))
				return (1);
		return (0);
	}
	if (c->lan) {
		if ((src & c->mask) != c->net || (dst & c->mask) == c->net)
			return (0);
		if (c->nhl < 0 || lan_range(dst, 0xFFFFFFFFU))
			return (1);
		for (i = 0; i < (size_t)c->nhl; i++)
			if ((dst & c->hl[i][1]) == c->hl[i][0])
				return (1);
		return (0);
	}
	if (c->gw == 0)
		return ((dst & c->mask) == c->net && (src & c->mask) != c->net);
	if ((src & c->mask) != c->net || dst != c->gw ||
	    (pr = ct_attr(orig, on, CTA_TUPLE_PROTO, &pn)) == NULL ||
	    (p = ct_attr(pr, pn, CTA_PROTO_DST_PORT, &n)) == NULL || n != 2)
		return (0);
	memcpy(&port, p, sizeof(port));
	return (ntohs(port) == DNS_PORT);
}

/*
 * nl_dump's fn: a dumped entry h, when c's (ct_in_match), deleted by its
 * own tuple, zone and id, on the delete socket.  0, or -1 when that send
 * fails.
 */
static int
ct_in_del(const struct nlmsghdr *h, void *arg)
{
	struct ct_in		*c = arg;
	struct nlbuf		 b;
	struct nfgenmsg		 nfg;
	const uint8_t		*at, *orig, *ip, *s, *d, *z, *id;
	size_t			 n, on, in, sn, dn, zn, idn;
	uint32_t		 src, dst;

	if (h->nlmsg_len < NLMSG_SPACE(sizeof(nfg)))
		return (0);
	at = (const uint8_t *)NLMSG_DATA(h) + NLMSG_ALIGN(sizeof(nfg));
	n = h->nlmsg_len - NLMSG_SPACE(sizeof(nfg));
	if ((orig = ct_attr(at, n, CTA_TUPLE_ORIG, &on)) == NULL ||
	    (ip = ct_attr(orig, on, CTA_TUPLE_IP, &in)) == NULL ||
	    (s = ct_attr(ip, in, CTA_IP_V4_SRC, &sn)) == NULL || sn != 4 ||
	    (d = ct_attr(ip, in, CTA_IP_V4_DST, &dn)) == NULL || dn != 4)
		return (0);
	memcpy(&src, s, 4);
	memcpy(&dst, d, 4);
	if (!ct_in_match(c, orig, on, ntohl(src), ntohl(dst)))
		return (0);
	memset(&b, 0, sizeof(b));
	memset(&nfg, 0, sizeof(nfg));
	nfg.nfgen_family = AF_INET;
	nfg.version = NFNETLINK_V0;
	nl_msg(&b, (NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_DELETE,
	    NLM_F_REQUEST, 1, &nfg, sizeof(nfg));
	nl_attr(&b, CTA_TUPLE_ORIG | NLA_F_NESTED, orig, (uint16_t)on);
	if ((z = ct_attr(at, n, CTA_ZONE, &zn)) != NULL)
		nl_attr(&b, CTA_ZONE, z, (uint16_t)zn);
	if ((id = ct_attr(at, n, CTA_ID, &idn)) != NULL)
		nl_attr(&b, CTA_ID, id, (uint16_t)idn);
	nl_msg_end(&b);
	if (b.over) {
		errno = EMSGSIZE;
		return (-1);
	}
	if (send(c->fd, b.buf, b.len, 0) != (ssize_t)b.len)
		return (-1);
	c->gone++;
	return (0);
}

/* The entries struct ct_in c selects (its net, mask, gw, f), deleted. */
static int
ct_flush_sel(struct ct_in *sel)
{
	static uint8_t		 r[4096];
	struct ct_in		 c;
	struct nlbuf		 b;
	struct nfgenmsg		 nfg;
	struct nlmsghdr		*h;
	struct nlmsgerr		*e;
	ssize_t			 n;
	int			 len, rv;

	c = *sel;
	c.net &= c.mask;
	c.gone = 0;
	if ((c.fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1)
		return (-1);
	memset(&b, 0, sizeof(b));
	memset(&nfg, 0, sizeof(nfg));
	nfg.nfgen_family = AF_INET;
	nfg.version = NFNETLINK_V0;
	nl_msg(&b, (NFNL_SUBSYS_CTNETLINK << 8) | IPCTNL_MSG_CT_GET,
	    NLM_F_REQUEST | NLM_F_DUMP, 1, &nfg, sizeof(nfg));
	nl_msg_end(&b);
	rv = nl_dump(NETLINK_NETFILTER, &b, ct_in_del, &c);
	/*
	 * ctnetlink runs a delete in its send: each refusal is queued by
	 * now.  One whose entry ended on its own since the dump (ENOENT)
	 * is gone as asked.
	 */
	while (rv == 0 && (n = recv(c.fd, r, sizeof(r), MSG_DONTWAIT)) > 0) {
		len = (int)n;
		for (h = (struct nlmsghdr *)r; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len)) {
			e = NLMSG_DATA(h);
			if (h->nlmsg_type == NLMSG_ERROR && e->error != 0 &&
			    e->error != -ENOENT) {
				errno = -e->error;
				rv = -1;
			}
		}
	}
	(void)close(c.fd);
	return (rv == 0 ? c.gone : -1);
}

int
net_nat_ct_flush_in(uint32_t net, uint32_t mask)
{
	struct ct_in	c;

	memset(&c, 0, sizeof(c));
	c.net = net;
	c.mask = mask;
	return (ct_flush_sel(&c));
}

int
net_nat_ct_flush_lan(uint32_t net, uint32_t mask)
{
	struct ct_in	*c;
	int		 n = -1;

	if ((c = calloc(1, sizeof(*c))) == NULL)
		return (-1);
	c->net = net;
	c->mask = mask;
	c->lan = 1;
	if ((c->nhl = host_lans(NET_TAP_PREFIX, 0, 0, c->hl,
	    NET_NAT_BR_LANS)) >= 0 || errno == E2BIG)
		n = ct_flush_sel(c);
	free(c);
	return (n);
}

int
net_nat_ct_flush_dns(uint32_t net, uint32_t mask, uint32_t gw)
{
	struct ct_in	c;

	memset(&c, 0, sizeof(c));
	c.net = net;
	c.mask = mask;
	c.gw = gw;
	return (ct_flush_sel(&c));
}

int
net_nat_ct_flush_fwd(const struct net_nat_fwd *f, size_t n)
{
	struct ifaddrs	*ifa, *i;
	struct ct_in	 c;

	if (n == 0)
		return (0);
	memset(&c, 0, sizeof(c));
	c.f = f;
	c.nf = n;
	if (getifaddrs(&ifa) != 0)
		return (-1);
	for (i = ifa; i != NULL && c.nlocal < CT_LOCAL_MAX; i = i->ifa_next)
		if (i->ifa_addr != NULL && i->ifa_addr->sa_family == AF_INET)
			c.local[c.nlocal++] = ntohl(((const struct
			    sockaddr_in *)(const void *)i->ifa_addr)->
			    sin_addr.s_addr);
	freeifaddrs(ifa);
	return (ct_flush_sel(&c));
}

uint32_t
net_nat_ct_want(uint32_t cur, uint32_t clients)
{
	uint64_t	need = NET_NAT_CT_NEED((uint64_t)clients);

	if (need > UINT32_MAX)
		need = UINT32_MAX;
	return (cur > need ? cur : (uint32_t)need);
}

uint32_t
net_nat_tw_want(uint32_t cur, uint32_t clients)
{
	(void)clients;
	return (cur < NET_NAT_TIME_WAIT ? cur : NET_NAT_TIME_WAIT);
}

/*
 * /proc/sys/net/netfilter/<leaf>, a number, brought to want of what it
 * is: written only when that differs.  0, or -1.
 */
static int
ct_bring(const char *leaf, uint32_t (*want)(uint32_t, uint32_t),
    uint32_t arg)
{
	char		buf[80];
	ssize_t		n;
	unsigned long	cur;
	char		*end;
	int		fd, r;

	r = snprintf(buf, sizeof(buf), "/proc/sys/net/netfilter/%s", leaf);
	if (r < 0 || (size_t)r >= sizeof(buf) ||
	    (fd = open(buf, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (-1);
	buf[n] = '\0';
	errno = 0;
	cur = strtoul(buf, &end, 10);
	if (errno != 0 || end == buf || (*end != '\n' && *end != '\0') ||
	    cur > UINT32_MAX)
		return (-1);
	if (want((uint32_t)cur, arg) == cur)
		return (0);
	r = snprintf(buf, sizeof(buf), "%u\n", want((uint32_t)cur, arg));
	if (r < 0 || (size_t)r >= sizeof(buf))
		return (-1);
	return (net_sysctl("netfilter", leaf, buf, 0));
}

int
net_nat_ct_size(unsigned int buckets, uint32_t clients)
{
	char	buf[24];
	int	r;

	if (ct_bring("nf_conntrack_max", net_nat_ct_want, clients) != 0 ||
	    ct_bring("nf_conntrack_tcp_timeout_time_wait",
	    net_nat_tw_want, 0) != 0)
		return (-1);
	if (buckets == 0)
		return (0);
	r = snprintf(buf, sizeof(buf), "%u\n", buckets);
	if (r < 0 || (size_t)r >= sizeof(buf))
		return (-1);
	return (net_sysctl("netfilter", "nf_conntrack_buckets", buf, 0));
}

void
net_nat_lease_nets(const struct net_dhcp *nd, const struct net_dhcp_lease *l,
    uint32_t *net, uint32_t *mask, uint32_t *onet, uint32_t *omask)
{
	*mask = ntohl(l->mask);
	*net = ntohl(l->addr) & *mask;
	*omask = nd->bound ? ntohl(nd->lease.mask) : 0;
	*onet = nd->bound ? ntohl(nd->lease.addr) & *omask : 0;
}

int
net_nat_lease_hook(const struct net_dhcp *nd, const struct net_dhcp_lease *l,
    const void *ports)
{
	uint32_t	net, mask, onet, omask;

	net_nat_lease_nets(nd, l, &net, &mask, &onet, &omask);
	return (net_nat_lease(ports, nd->ifname, net, mask, onet, omask, NULL));
}
