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
 * test_net_nat -- the nfnetlink masquerade module.
 *
 * Installing a rule needs CAP_NET_ADMIN, so the live half runs only as
 * root, and there in a throwaway network namespace: the swm-nat table
 * lives in that netns and vanishes when the test exits, so the host is
 * never touched.  ensure() returning 0 already means the kernel
 * validated and committed the whole ruleset -- it acks a NEWRULE only
 * once the rule is in -- and a separate GETTABLE round-trip confirms the
 * table is really present.  Unprivileged, the kernel refuses the
 * transaction, and the DNS rules' bytes are read back from the batch,
 * not sent (nl_talk wrapped).  As root it also makes conntrack
 * entries of two tags' addresses and flushes one by its tag
 * (net_nat_ct_flush), and the DNS flows to vmfull0's gateway alone
 * (net_nat_ct_flush_dns); a kernel with no ctnetlink fails those rows.
 * Root or not, a child with a user namespace and a net namespace of its
 * own is refused the transaction too, on a kernel with patch 0018.
 */

#define _GNU_SOURCE	/* unshare(2), CLONE_NEWNET */

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */
#include "lib/libsession/net_ntp.h"
#include "lib/libsession/net_tap.h"
#include "tally.h"
#include "lib/libsession/session.h"	/* SESSION_REACH_* */

#include <sys/socket.h>
#include <sys/wait.h>

#include <netinet/in.h>
#include <linux/netlink.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netfilter/nf_nat.h>
#include <linux/netfilter_ipv4.h>	/* NF_IP_PRI_NAT_DST */

#include <endian.h>
#include <errno.h>
#include <grp.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* One full bridge, vmfull0's words; and byol's three (vm_brs'). */
static const struct net_nat_br	br1 = { "vmfull0", 0x0A535700U, 0xFFFFFF00U,
    0x0A535701U, NET_NAT_BR_FULL };
static const struct net_nat_br	br3[3] = {
	{ "vmfull0", 0x0A535700U, 0xFFFFFF00U, 0x0A535701U, NET_NAT_BR_FULL },
	{ "vmguest0", 0x0A535600U, 0xFFFFFF00U, 0x0A535601U,
	    NET_NAT_BR_GUEST },
	{ "vmisolated0", 0x0A535500U, 0xFFFFFF00U, 0x0A535501U,
	    NET_NAT_BR_ISOLATED }
};

/*
 * Ask the kernel whether table ip swm-nat exists: 1 present, 0 absent or
 * on any error.  A GETTABLE either returns the table (a NEWTABLE-typed
 * message) or NLMSG_ERROR ENOENT.
 */
static int
table_present(void)
{
	uint8_t		buf[1024];
	struct nlmsghdr	*nlh;
	struct nfgenmsg	*nfg;
	struct nlattr	*a;
	struct pollfd	 pfd;
	const char	*name = "swm-nat";
	size_t		 off, nlen;
	ssize_t		 n;
	int		 fd, len, found = 0;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	if (fd == -1)
		return (0);

	memset(buf, 0, sizeof(buf));
	nlh = (struct nlmsghdr *)buf;
	nlh->nlmsg_type = (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_GETTABLE;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nlh->nlmsg_seq = 1;
	off = NLMSG_HDRLEN;
	nfg = (struct nfgenmsg *)(buf + off);
	nfg->nfgen_family = NFPROTO_IPV4;
	nfg->version = NFNETLINK_V0;
	nfg->res_id = 0;
	off += NLMSG_ALIGN(sizeof(*nfg));
	a = (struct nlattr *)(buf + off);
	nlen = strlen(name) + 1;
	a->nla_type = NFTA_TABLE_NAME;
	a->nla_len = (uint16_t)(NLA_HDRLEN + nlen);
	memcpy(buf + off + NLA_HDRLEN, name, nlen);
	off += NLA_ALIGN(NLA_HDRLEN + nlen);
	nlh->nlmsg_len = (uint32_t)off;

	if (send(fd, buf, off, 0) != (ssize_t)off) {
		(void)close(fd);
		return (0);
	}
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 5000) > 0 &&
	    (n = recv(fd, buf, sizeof(buf), 0)) > 0) {
		len = (int)n;
		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, len);
		    nlh = NLMSG_NEXT(nlh, len)) {
			if (nlh->nlmsg_type ==
			    ((NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWTABLE))
				found = 1;
		}
	}
	(void)close(fd);
	return (found);
}

#define NLA_DATA(a)	((uint8_t *)(a) + NLA_HDRLEN)
#define NLA_LEN(a)	((int)(a)->nla_len - NLA_HDRLEN)

/* The attribute of type in the len bytes at p; NULL if none. */
static struct nlattr *
nla_find(uint8_t *p, int len, uint16_t type)
{
	struct nlattr	*a;

	while (len >= NLA_HDRLEN) {
		a = (struct nlattr *)p;
		if (a->nla_len < NLA_HDRLEN || a->nla_len > len)
			break;
		if ((a->nla_type & NLA_TYPE_MASK) == type)
			return (a);
		len -= NLA_ALIGN(a->nla_len);
		p += NLA_ALIGN(a->nla_len);
	}
	return (NULL);
}

/*
 * What a dump saw, rule by rule (rules counted from 1): each rule's first
 * expression and whether it loads the ct state; the masquerade's flags;
 * the name a meta OIFNAME's cmp matches in postrouting.
 */
#define SEEN_RULES	32
struct seen {
	char		first[SEEN_RULES + 1][16];
	int		ct[SEEN_RULES + 1];
	int		masq;
	uint32_t	masq_flags;
	int		oif_next;	/* the last meta loaded OIFNAME */
	int		iif_next;	/* the last meta loaded IIFNAME */
	struct seen_if {		/* a rule's interface cmp */
		char		name[16];
		int		len;
		uint32_t	op;
	}		oifm[SEEN_RULES + 1], iifm[SEEN_RULES + 1];
	struct seen_if	iiff[SEEN_RULES + 1];	/* a rule's first iif cmp */
	int		iifn[SEEN_RULES + 1];	/* its iif cmps */
	char		oif[16];
	int		l4_next;	/* the last meta loaded L4PROTO */
	int		proto[SEEN_RULES + 1];	/* its cmp's byte */
	uint32_t	imm[SEEN_RULES + 1];	/* an immediate's 4 bytes */
	uint16_t	imm2[SEEN_RULES + 1];	/* one's 2 bytes: a port */
	int		natport[SEEN_RULES + 1];	/* a nat's port reg */
	int		verdict[SEEN_RULES + 1];	/* 0: none, or NF_DROP */
	int		verdicts[SEEN_RULES + 1];	/* its verdicts */
	char		chain[SEEN_RULES + 1][16];	/* a jump's */
	int		dnat[SEEN_RULES + 1];
	int		dport[SEEN_RULES + 1];	/* the th dport compared to */
	int		dport_next;	/* the last payload loaded th dport */
	uint32_t	uid[SEEN_RULES + 1];	/* the skuid compared to */
	int		uid_next;	/* the last meta loaded SKUID */
	uint32_t	daddr[SEEN_RULES + 1];	/* ip daddr compared to, host */
	int		daddr_next;	/* the last payload loaded ip daddr */
	uint32_t	saddr[SEEN_RULES + 1];	/* ip saddr compared to, host */
	uint32_t	saddr_op[SEEN_RULES + 1];	/* its cmp's op */
	int		saddr_next;	/* the last payload loaded ip saddr */
	int		oif_len;	/* the oifname cmp's bytes */
	uint32_t	fib[SEEN_RULES + 1];	/* a fib's flags; 0: none */
	uint32_t	fib_result[SEEN_RULES + 1];
	int		dynset[SEEN_RULES + 1];	/* 1 "cap", 2 "rate" */
	uint32_t	cap_count;	/* its connlimit's count */
	uint32_t	cap_flags;
	uint64_t	rate, unit;	/* the rate's limit */
	uint32_t	burst, rate_flags, rate_type;
	uint32_t	mask[SEEN_RULES + 1];	/* a bitwise's mask, as sent */
	int		lookup[SEEN_RULES + 1];	/* 1 lan, 2 nowan, 3 peer */
	uint32_t	lookup_flags[SEEN_RULES + 1];
};

/* The big-endian u32 of attribute type in nest; 0 if none. */
static uint32_t
nla_be32(struct nlattr *nest, uint16_t type)
{
	struct nlattr	*a;
	uint32_t	 v = 0;

	if (nest != NULL && (a = nla_find(NLA_DATA(nest), NLA_LEN(nest),
	    type)) != NULL && NLA_LEN(a) == (int)sizeof(v))
		memcpy(&v, NLA_DATA(a), sizeof(v));
	return (ntohl(v));
}

/* The big-endian u64 of attribute type in nest; 0 if none. */
static uint64_t
nla_be64(struct nlattr *nest, uint16_t type)
{
	struct nlattr	*a;
	uint64_t	 v = 0;

	if (nest != NULL && (a = nla_find(NLA_DATA(nest), NLA_LEN(nest),
	    type)) != NULL && NLA_LEN(a) == (int)sizeof(v))
		memcpy(&v, NLA_DATA(a), sizeof(v));
	return (be64toh(v));
}

/* An immediate: the 4 data bytes it loads, or its verdict and chain. */
static void
see_immediate(struct seen *s, int rule, struct nlattr *data)
{
	struct nlattr	*d, *v, *c;

	if (data == NULL || (d = nla_find(NLA_DATA(data), NLA_LEN(data),
	    NFTA_IMMEDIATE_DATA)) == NULL)
		return;
	if ((v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_DATA_VALUE)) != NULL &&
	    NLA_LEN(v) == (int)sizeof(s->imm[rule]))
		memcpy(&s->imm[rule], NLA_DATA(v), sizeof(s->imm[rule]));
	if (v != NULL && NLA_LEN(v) == (int)sizeof(s->imm2[rule]))
		memcpy(&s->imm2[rule], NLA_DATA(v), sizeof(s->imm2[rule]));
	if ((v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_DATA_VERDICT)) ==
	    NULL)
		return;
	s->verdict[rule] = (int)nla_be32(v, NFTA_VERDICT_CODE);
	s->verdicts[rule]++;
	if ((c = nla_find(NLA_DATA(v), NLA_LEN(v), NFTA_VERDICT_CHAIN)) !=
	    NULL && NLA_LEN(c) < (int)sizeof(s->chain[rule]))
		memcpy(s->chain[rule], NLA_DATA(c), (size_t)NLA_LEN(c));
}

static void
see_expr(struct seen *s, int rule, int nth, const char *name,
    struct nlattr *data)
{
	struct nlattr	*d, *v;

	if (rule <= SEEN_RULES && nth == 0)
		(void)snprintf(s->first[rule], sizeof(s->first[rule]), "%s",
		    name);
	if (rule <= SEEN_RULES && strcmp(name, "ct") == 0)
		s->ct[rule] = 1;
	if (strcmp(name, "masq") == 0) {
		s->masq = 1;
		s->masq_flags = nla_be32(data, NFTA_MASQ_FLAGS);
	}
	if (rule <= SEEN_RULES && strcmp(name, "payload") == 0 &&
	    nla_be32(data, NFTA_PAYLOAD_BASE) == NFT_PAYLOAD_TRANSPORT_HEADER &&
	    nla_be32(data, NFTA_PAYLOAD_OFFSET) == 2 &&
	    nla_be32(data, NFTA_PAYLOAD_LEN) == 2) {
		s->dport_next = 1;
		return;
	}
	if (rule <= SEEN_RULES && strcmp(name, "payload") == 0 &&
	    nla_be32(data, NFTA_PAYLOAD_BASE) == NFT_PAYLOAD_NETWORK_HEADER &&
	    nla_be32(data, NFTA_PAYLOAD_OFFSET) == 16 &&
	    nla_be32(data, NFTA_PAYLOAD_LEN) == 4) {
		s->daddr_next = 1;
		return;
	}
	if (rule <= SEEN_RULES && strcmp(name, "payload") == 0 &&
	    nla_be32(data, NFTA_PAYLOAD_BASE) == NFT_PAYLOAD_NETWORK_HEADER &&
	    nla_be32(data, NFTA_PAYLOAD_OFFSET) == 12 &&
	    nla_be32(data, NFTA_PAYLOAD_LEN) == 4) {
		s->saddr_next = 1;
		return;
	}
	if (strcmp(name, "bitwise") == 0) {
		/* The mask between a load and its cmp, kept. */
		if (rule <= SEEN_RULES && data != NULL &&
		    (d = nla_find(NLA_DATA(data), NLA_LEN(data),
		    NFTA_BITWISE_MASK)) != NULL && (v = nla_find(NLA_DATA(d),
		    NLA_LEN(d), NFTA_DATA_VALUE)) != NULL && NLA_LEN(v) == 4)
			memcpy(&s->mask[rule], NLA_DATA(v), 4);
		return;
	}
	if (rule <= SEEN_RULES && strcmp(name, "lookup") == 0 &&
	    data != NULL && (v = nla_find(NLA_DATA(data), NLA_LEN(data),
	    NFTA_LOOKUP_SET)) != NULL) {
		s->lookup[rule] = strcmp((const char *)NLA_DATA(v), "lan") ==
		    0 ? 1 : strcmp((const char *)NLA_DATA(v), "nowan") == 0 ?
		    2 : strcmp((const char *)NLA_DATA(v), "peer") == 0 ? 3 : -1;
		s->lookup_flags[rule] = nla_be32(data, NFTA_LOOKUP_FLAGS);
	}
	if (rule <= SEEN_RULES && strcmp(name, "fib") == 0) {
		s->fib[rule] = nla_be32(data, NFTA_FIB_FLAGS);
		s->fib_result[rule] = nla_be32(data, NFTA_FIB_RESULT);
	}
	if (rule <= SEEN_RULES && strcmp(name, "dynset") == 0 &&
	    data != NULL && (v = nla_find(NLA_DATA(data), NLA_LEN(data),
	    NFTA_DYNSET_SET_NAME)) != NULL &&
	    strcmp((const char *)NLA_DATA(v), "cap") == 0 &&
	    nla_be32(data, NFTA_DYNSET_OP) == NFT_DYNSET_OP_ADD &&
	    (d = nla_find(NLA_DATA(data), NLA_LEN(data), NFTA_DYNSET_EXPR)) !=
	    NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_EXPR_NAME)) !=
	    NULL && strcmp((const char *)NLA_DATA(v), "connlimit") == 0) {
		s->dynset[rule] = 1;
		v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_EXPR_DATA);
		s->cap_count = nla_be32(v, NFTA_CONNLIMIT_COUNT);
		s->cap_flags = nla_be32(v, NFTA_CONNLIMIT_FLAGS);
	}
	if (rule <= SEEN_RULES && strcmp(name, "dynset") == 0 &&
	    data != NULL && (v = nla_find(NLA_DATA(data), NLA_LEN(data),
	    NFTA_DYNSET_SET_NAME)) != NULL &&
	    strcmp((const char *)NLA_DATA(v), "rate") == 0 &&
	    nla_be32(data, NFTA_DYNSET_OP) == NFT_DYNSET_OP_ADD &&
	    (d = nla_find(NLA_DATA(data), NLA_LEN(data), NFTA_DYNSET_EXPR)) !=
	    NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_EXPR_NAME)) !=
	    NULL && strcmp((const char *)NLA_DATA(v), "limit") == 0 &&
	    (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_EXPR_DATA)) != NULL) {
		s->dynset[rule] = 2;
		s->rate = nla_be64(v, NFTA_LIMIT_RATE);
		s->unit = nla_be64(v, NFTA_LIMIT_UNIT);
		s->burst = nla_be32(v, NFTA_LIMIT_BURST);
		s->rate_type = nla_be32(v, NFTA_LIMIT_TYPE);
		s->rate_flags = nla_be32(v, NFTA_LIMIT_FLAGS);
	}
	if (rule <= SEEN_RULES && strcmp(name, "cmp") == 0 && data != NULL &&
	    (d = nla_find(NLA_DATA(data), NLA_LEN(data), NFTA_CMP_DATA)) !=
	    NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_DATA_VALUE)) !=
	    NULL) {
		if (s->dport_next && NLA_LEN(v) == 2)
			s->dport[rule] = NLA_DATA(v)[0] << 8 | NLA_DATA(v)[1];
		if (s->uid_next && NLA_LEN(v) == 4)
			memcpy(&s->uid[rule], NLA_DATA(v), 4);
		if (s->daddr_next && NLA_LEN(v) == 4) {
			memcpy(&s->daddr[rule], NLA_DATA(v), 4);
			s->daddr[rule] = ntohl(s->daddr[rule]);
		}
		if (s->saddr_next && NLA_LEN(v) == 4) {
			memcpy(&s->saddr[rule], NLA_DATA(v), 4);
			s->saddr[rule] = ntohl(s->saddr[rule]);
			s->saddr_op[rule] = nla_be32(data, NFTA_CMP_OP);
		}
	}
	s->dport_next = s->uid_next = s->daddr_next = s->saddr_next = 0;
	if (rule <= SEEN_RULES && strcmp(name, "nat") == 0) {
		s->dnat[rule] = nla_be32(data, NFTA_NAT_TYPE) == NFT_NAT_DNAT;
		s->natport[rule] = nla_find(NLA_DATA(data), NLA_LEN(data),
		    NFTA_NAT_REG_PROTO_MIN) != NULL;
	}
	if (rule <= SEEN_RULES && strcmp(name, "immediate") == 0)
		see_immediate(s, rule, data);
	if (strcmp(name, "meta") == 0) {
		s->oif_next = nla_be32(data, NFTA_META_KEY) == NFT_META_OIFNAME;
		s->iif_next = nla_be32(data, NFTA_META_KEY) == NFT_META_IIFNAME;
		s->l4_next = nla_be32(data, NFTA_META_KEY) == NFT_META_L4PROTO;
		s->uid_next = nla_be32(data, NFTA_META_KEY) == NFT_META_SKUID;
		return;
	}
	if (rule <= SEEN_RULES && strcmp(name, "cmp") == 0 && s->l4_next &&
	    data != NULL && (d = nla_find(NLA_DATA(data), NLA_LEN(data),
	    NFTA_CMP_DATA)) != NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d),
	    NFTA_DATA_VALUE)) != NULL && NLA_LEN(v) == 1)
		s->proto[rule] = *NLA_DATA(v);
	s->l4_next = 0;
	if (strcmp(name, "cmp") == 0 && s->oif_next && data != NULL &&
	    (d = nla_find(NLA_DATA(data), NLA_LEN(data), NFTA_CMP_DATA)) !=
	    NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_DATA_VALUE)) !=
	    NULL && NLA_LEN(v) < (int)sizeof(s->oif)) {
		memcpy(s->oif, NLA_DATA(v), (size_t)NLA_LEN(v));
		s->oif_len = NLA_LEN(v);
	}
	if (rule <= SEEN_RULES && strcmp(name, "cmp") == 0 &&
	    (s->oif_next || s->iif_next) && data != NULL &&
	    (d = nla_find(NLA_DATA(data), NLA_LEN(data), NFTA_CMP_DATA)) !=
	    NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_DATA_VALUE)) !=
	    NULL && NLA_LEN(v) < (int)sizeof(s->oifm[rule].name)) {
		struct seen_if	*m = s->oif_next ? &s->oifm[rule] :
		    &s->iifm[rule];

		memcpy(m->name, NLA_DATA(v), (size_t)NLA_LEN(v));
		m->len = NLA_LEN(v);
		m->op = nla_be32(data, NFTA_CMP_OP);
		if (s->iif_next && s->iifn[rule]++ == 0)
			s->iiff[rule] = *m;
	}
	s->iif_next = 0;
	s->oif_next = 0;
}

/* One NEWRULE's expressions, in order, to see_expr. */
static void
see_rule(struct seen *s, int rule, struct nlmsghdr *nlh)
{
	struct nlattr	*exprs, *e, *name;
	uint8_t		*p;
	int		 len, nth = 0;

	p = (uint8_t *)NLMSG_DATA(nlh) + NLMSG_ALIGN(sizeof(struct nfgenmsg));
	len = (int)nlh->nlmsg_len - NLMSG_HDRLEN -
	    NLMSG_ALIGN(sizeof(struct nfgenmsg));
	if ((exprs = nla_find(p, len, NFTA_RULE_EXPRESSIONS)) == NULL)
		return;
	p = NLA_DATA(exprs);
	len = NLA_LEN(exprs);
	while ((e = nla_find(p, len, NFTA_LIST_ELEM)) != NULL) {
		name = nla_find(NLA_DATA(e), NLA_LEN(e), NFTA_EXPR_NAME);
		see_expr(s, rule, nth++, name != NULL ?
		    (const char *)NLA_DATA(name) : "", nla_find(NLA_DATA(e),
		    NLA_LEN(e), NFTA_EXPR_DATA));
		len -= (int)((uint8_t *)e - p) + NLA_ALIGN(e->nla_len);
		p = (uint8_t *)e + NLA_ALIGN(e->nla_len);
	}
}

/*
 * Count the rules in table ip swm-nat chain `chain` by dumping them:
 * a GETRULE dump returns one NEWRULE message per rule, then NLMSG_DONE.
 * With s, each rule is seen (see_rule).  -1 on any error.
 */
static int
rule_walk(const char *chain, struct seen *s)
{
	uint8_t		buf[8192];
	struct nlmsghdr	*nlh;
	struct nfgenmsg	*nfg;
	struct nlattr	*a;
	struct pollfd	 pfd;
	const char	*table = "swm-nat";
	size_t		 off, tlen, clen;
	ssize_t		 n;
	int		 fd, len, count = 0, done = 0;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
	if (fd == -1)
		return (-1);

	memset(buf, 0, sizeof(buf));
	nlh = (struct nlmsghdr *)buf;
	nlh->nlmsg_type = (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_GETRULE;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	nlh->nlmsg_seq = 1;
	off = NLMSG_HDRLEN;
	nfg = (struct nfgenmsg *)(buf + off);
	nfg->nfgen_family = NFPROTO_IPV4;
	nfg->version = NFNETLINK_V0;
	off += NLMSG_ALIGN(sizeof(*nfg));
	a = (struct nlattr *)(buf + off);
	tlen = strlen(table) + 1;
	a->nla_type = NFTA_RULE_TABLE;
	a->nla_len = (uint16_t)(NLA_HDRLEN + tlen);
	memcpy(buf + off + NLA_HDRLEN, table, tlen);
	off += NLA_ALIGN(NLA_HDRLEN + tlen);
	a = (struct nlattr *)(buf + off);
	clen = strlen(chain) + 1;
	a->nla_type = NFTA_RULE_CHAIN;
	a->nla_len = (uint16_t)(NLA_HDRLEN + clen);
	memcpy(buf + off + NLA_HDRLEN, chain, clen);
	off += NLA_ALIGN(NLA_HDRLEN + clen);
	nlh->nlmsg_len = (uint32_t)off;

	if (send(fd, buf, off, 0) != (ssize_t)off) {
		(void)close(fd);
		return (-1);
	}
	while (!done) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 5000) <= 0 ||
		    (n = recv(fd, buf, sizeof(buf), 0)) <= 0) {
			count = -1;
			break;
		}
		len = (int)n;
		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, len);
		    nlh = NLMSG_NEXT(nlh, len)) {
			if (nlh->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				count = -1;
				done = 1;
				break;
			}
			if (nlh->nlmsg_type ==
			    ((NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE)) {
				count++;
				if (s != NULL)
					see_rule(s, count, nlh);
			}
		}
	}
	(void)close(fd);
	return (count);
}

static int
rule_count(const char *chain)
{
	return (rule_walk(chain, NULL));
}

/* --- a batch's bytes, not sent (nl_talk wrapped) -------------------------- */

/*
 * nl_talk, wrapped (-Wl,--wrap=nl_talk): while cap.on, the batch is kept
 * and not sent, every message taken as acked -- its bytes are read back
 * with no root; else sent.
 */
int	__real_nl_talk(int, const struct nlbuf *, int);
int	__wrap_nl_talk(int, const struct nlbuf *, int);

static struct {
	int		on;
	int		want;		/* the acks asked for */
	struct nlbuf	b;
	int		batches;	/* since cleared, each kept in b */
	int		keep;		/* 0, or the one batch kept, from 1 */
	int		acked;		/* every batch's acks agreed */
	int		fin, fout;	/* the forwards' rules, every batch */
} cap;

static int	msg_str(struct nlmsghdr *, uint16_t, const char *);

/* The batch's acks asked and NEWRULEs of the forwards' chains, counted. */
static void
cap_count(const struct nlbuf *b, int want)
{
	struct nlmsghdr	*h;
	int		 len = (int)b->len, acks = 0;

	for (h = (struct nlmsghdr *)(void *)b->buf; NLMSG_OK(h, len);
	    h = NLMSG_NEXT(h, len)) {
		if (h->nlmsg_flags & NLM_F_ACK)
			acks++;
		if (h->nlmsg_type != ((NFNL_SUBSYS_NFTABLES << 8) |
		    NFT_MSG_NEWRULE))
			continue;
		cap.fin += msg_str(h, NFTA_RULE_CHAIN, "bridge-fwdin");
		cap.fout += msg_str(h, NFTA_RULE_CHAIN, "bridge-fwdout");
	}
	if (acks != want)
		cap.acked = 0;
}

/* A new count of the batches caught. */
static void
cap_clear(void)
{
	cap.batches = cap.fin = cap.fout = 0;
	cap.acked = 1;
}

/* A batch past the buffer refused, as nl_talk refuses it. */
int
__wrap_nl_talk(int fd, const struct nlbuf *b, int want)
{
	if (!cap.on)
		return (__real_nl_talk(fd, b, want));
	if (b->over) {
		errno = EMSGSIZE;
		return (-1);
	}
	cap.batches++;
	cap_count(b, want);
	if (cap.keep == 0 || cap.keep == cap.batches) {
		cap.b = *b;
		cap.want = want;
	}
	return (0);
}

/* A message's attributes: their bytes past its nfgenmsg, at *p. */
static int
msg_attrs(struct nlmsghdr *h, uint8_t **p)
{
	*p = (uint8_t *)NLMSG_DATA(h) + NLMSG_ALIGN(sizeof(struct nfgenmsg));
	return ((int)h->nlmsg_len - NLMSG_HDRLEN -
	    NLMSG_ALIGN(sizeof(struct nfgenmsg)));
}

/* A string attribute of type in the message is s. */
static int
msg_str(struct nlmsghdr *h, uint16_t type, const char *s)
{
	struct nlattr	*a;
	uint8_t		*p;
	int		 len = msg_attrs(h, &p);

	return ((a = nla_find(p, len, type)) != NULL &&
	    strncmp((const char *)NLA_DATA(a), s, (size_t)NLA_LEN(a)) == 0 &&
	    strlen(s) + 1 == (size_t)NLA_LEN(a));
}

/*
 * The batch caught: chain's rules, each seen (see_rule), counted; *acks
 * the messages that ask an ack, *others the rules of any other chain,
 * and *hook, *prio chain's NEWCHAIN's (UINT32_MAX: none).
 */
static int
cap_walk(const char *chain, struct seen *s, int *acks, int *others,
    uint32_t *hook, uint32_t *prio)
{
	struct nlmsghdr	*h;
	struct nlattr	*a;
	uint8_t		*p;
	int		 len = (int)cap.b.len, alen, n = 0;

	*acks = *others = 0;
	*hook = *prio = UINT32_MAX;
	for (h = (struct nlmsghdr *)cap.b.buf; NLMSG_OK(h, len);
	    h = NLMSG_NEXT(h, len)) {
		if (h->nlmsg_flags & NLM_F_ACK)
			(*acks)++;
		if (h->nlmsg_type == ((NFNL_SUBSYS_NFTABLES << 8) |
		    NFT_MSG_NEWRULE)) {
			if (msg_str(h, NFTA_RULE_CHAIN, chain))
				see_rule(s, ++n, h);
			else
				(*others)++;
			continue;
		}
		if (h->nlmsg_type != ((NFNL_SUBSYS_NFTABLES << 8) |
		    NFT_MSG_NEWCHAIN) || !msg_str(h, NFTA_CHAIN_NAME, chain))
			continue;
		alen = msg_attrs(h, &p);
		if ((a = nla_find(p, alen, NFTA_CHAIN_HOOK)) != NULL) {
			*hook = nla_be32(a, NFTA_HOOK_HOOKNUM);
			*prio = nla_be32(a, NFTA_HOOK_PRIORITY);
		}
	}
	return (n);
}

/*
 * One rule of the DNS DNAT's, rule n of s: from iif, its first len bytes;
 * from snet/0xFFFFFF00 when snet is not 0, else no source matched; to
 * dst, mask dmask; on 53 of proto; sent to dns, or dropped with dns 0.
 */
static int
dns_seen(const struct seen *s, int n, const char *iif, int len,
    uint32_t snet, uint32_t dst, uint32_t dmask, int proto, uint32_t dns)
{
	return (s->iifm[n].len == len && memcmp(s->iifm[n].name, iif,
	    (size_t)len) == 0 && s->iifm[n].op == NFT_CMP_EQ &&
	    s->saddr[n] == snet && (snet == 0 ||
	    s->saddr_op[n] == NFT_CMP_EQ) && s->daddr[n] == dst &&
	    s->mask[n] == htonl(dmask) && s->proto[n] == proto &&
	    s->dport[n] == 53 && (dns != 0 ? s->dnat[n] &&
	    s->imm[n] == htonl(dns) && s->verdicts[n] == 0 :
	    !s->dnat[n] && s->verdicts[n] == 1 &&
	    s->verdict[n] == NF_DROP));
}

/*
 * The DNS rules' bytes, caught, no root: vmfull0's bridge-dns, from the
 * bridge by its whole name, from the subnet, to the gateway's 53, UDP
 * then TCP, DNAT'd to the resolver -- rebuilt alone; none for no
 * resolver; net_nat_bridge's bridge-in dropping the gateway's 53 at
 * input, any source; and the session's dns rule as it was.
 */
static void
test_dns_bytes(void)
{
	struct seen	s;
	uint32_t	hook, prio, net = 0x0A535700U, gw = 0x0A535701U;
	uint32_t	r = 0xC0000235U;	/* 192.0.2.53 */
	int		acks, others, n, rc;

	cap.on = 1;
	memset(&s, 0, sizeof(s));
	rc = net_nat_bridge_dns(&br1, 1, r);
	n = cap_walk("bridge-dns", &s, &acks, &others, &hook, &prio);
	tally_check(rc == 0 && n == 2 && others == 2 && acks == cap.want &&
	    hook == NF_INET_PRE_ROUTING && prio == (uint32_t)NF_IP_PRI_NAT_DST,
	    "bytes: bridge-dns alone, at prerouting's dstnat, two rules, "
	    "bridge-dnsfwd's two, each message acked");
	tally_check(dns_seen(&s, 1, "vmfull0", sizeof("vmfull0"), net, gw,
	    0xFFFFFFFFU, IPPROTO_UDP, r) && dns_seen(&s, 2, "vmfull0",
	    sizeof("vmfull0"), net, gw, 0xFFFFFFFFU, IPPROTO_TCP, r),
	    "bytes: from vmfull0 by its whole name, from 10.83.87.0/24, to "
	    "10.83.87.1's 53, UDP then TCP, DNAT'd to the resolver");
	memset(&s, 0, sizeof(s));
	n = cap_walk("bridge-dnsfwd", &s, &acks, &others, &hook, &prio);
	tally_check(n == 2 && hook == UINT32_MAX && s.ct[1] && s.ct[2] &&
	    s.daddr[1] == r && s.daddr[2] == r &&
	    s.proto[1] == IPPROTO_UDP && s.proto[2] == IPPROTO_TCP &&
	    s.dport[1] == 53 && s.dport[2] == 53 &&
	    s.verdict[1] == NF_ACCEPT && s.verdict[2] == NF_ACCEPT,
	    "bytes: bridge-dnsfwd, no hook, accepts a flow DNAT'd to the "
	    "resolver's 53, UDP then TCP, out any device");
	memset(&s, 0, sizeof(s));
	rc = net_nat_bridge_dns(&br1, 1, 0);
	tally_check(rc == 0 && cap_walk("bridge-dns", &s, &acks, &others,
	    &hook, &prio) == 0 && others == 0 && acks == cap.want &&
	    hook == NF_INET_PRE_ROUTING,
	    "bytes: no resolver, bridge-dns and bridge-dnsfwd made and "
	    "emptied");
	memset(&s, 0, sizeof(s));
	cap_clear();
	rc = net_nat_bridge(br3, 3, r);
	tally_check(rc == 0 && cap.batches == 3 && cap.acked,
	    "bytes: the three bridges' rules, three transactions, each in "
	    "its buffer, each message acked");
	cap_clear();
	cap.keep = 3;
	rc = net_nat_bridge(&br1, 1, r);
	cap.keep = 0;
	n = cap_walk("bridge-in", &s, &acks, &others, &hook, &prio);
	tally_check(rc == 0 && n == 2 && acks == cap.want &&
	    hook == NF_INET_LOCAL_IN && prio == 0 &&
	    dns_seen(&s, 1, "vmfull0", sizeof("vmfull0"), 0, gw, 0xFFFFFFFFU,
	    IPPROTO_UDP, 0) && dns_seen(&s, 2, "vmfull0", sizeof("vmfull0"), 0,
	    gw, 0xFFFFFFFFU, IPPROTO_TCP, 0),
	    "bytes: the bridge's bridge-in, at input, drops vmfull0's UDP and "
	    "TCP to 10.83.87.1's 53, any source");
	memset(&s, 0, sizeof(s));
	tally_check(cap_walk("bridge-dns", &s, &acks, &others, &hook,
	    &prio) == 2 && dns_seen(&s, 1, "vmfull0", sizeof("vmfull0"), net,
	    gw, 0xFFFFFFFFU, IPPROTO_UDP, r) && dns_seen(&s, 2, "vmfull0",
	    sizeof("vmfull0"), net, gw, 0xFFFFFFFFU, IPPROTO_TCP, r),
	    "bytes: the bridge lays bridge-dns with its other chains");
	memset(&s, 0, sizeof(s));
	rc = net_nat_dns("tr0.", "up0", r);
	tally_check(rc == 0 && cap_walk("dns", &s, &acks, &others, &hook,
	    &prio) == 2 && acks == cap.want && dns_seen(&s, 1, "tr0.", 4, 0,
	    NET_TAP_BASE | NET_TAP_HOST, NET_TAP_BLOCK_MASK | ~NET_TAP_MASK,
	    IPPROTO_UDP, r) && dns_seen(&s, 2, "tr0.", 4, 0,
	    NET_TAP_BASE | NET_TAP_HOST, NET_TAP_BLOCK_MASK | ~NET_TAP_MASK,
	    IPPROTO_TCP, r),
	    "bytes: the session's dns as it was: from a port by its prefix, "
	    "any source, to any tag's gateway's 53, DNAT'd");
	cap.on = 0;
}

/*
 * The forwards in transactions of their own (net_nat_bridge_fwd), n of
 * them: each batch within the buffer, every message acked, every
 * forward's two DNATs laid; 8, 11 and VM_FWD_MAX's 64, past one buffer.
 */
static void
test_fwd_bytes(void)
{
	static const size_t	ns[] = { 0, 1, 8, 11, 64 };
	struct net_nat_fwd	f[64];
	size_t			i, k;
	int			rc;

	for (i = 0; i < 64; i++) {
		f[i].proto = i % 2 ? IPPROTO_UDP : IPPROTO_TCP;
		f[i].host = (uint16_t)(10000 + i);
		f[i].guest = 80;
		f[i].addr = 0x0A535702U + (uint32_t)i;
	}
	cap.on = 1;
	for (k = 0; k < sizeof(ns) / sizeof(ns[0]); k++) {
		cap_clear();
		rc = net_nat_bridge_fwd(&br1, 1, f, ns[k]);
		tally_check(rc == 0 && cap.acked && cap.fin == (int)ns[k] &&
		    cap.fout == (int)ns[k] && cap.batches == (ns[k] == 0 ? 1 :
		    (int)((ns[k] + 7) / 8)),
		    "bytes: %zu forwards, %d batch%s, each in its buffer and "
		    "acked, %d DNATs in and %d out", ns[k], cap.batches,
		    cap.batches == 1 ? "" : "es", cap.fin, cap.fout);
	}
	cap.on = 0;
}

/* --- the clients' resolver (net_nat_dns) -------------------------------- */

/*
 * dns, nat at prerouting: a DNAT a protocol, UDP then TCP, to the
 * resolver; dns-fwd: its accept a protocol, a flow DNAT'd, out up0.  A
 * change rebuilds both; 0 empties both; ensure again keeps them.
 */
static void
test_dns(void)
{
	struct seen	s;
	uint32_t	a = htonl(0xC0A80035U), b = htonl(0xAC100035U);

	tally_check(net_nat_dns("tr0.", "up0", 0xC0A80035U) == 0,
	    "dns: 192.168.0.53 committed");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("dns", &s) == 2 && s.proto[1] == 17 &&
	    s.proto[2] == 6 && s.imm[1] == a && s.imm[2] == a && s.dnat[1] &&
	    s.dnat[2] && strcmp(s.first[1], "meta") == 0 && s.dport[1] == 53 &&
	    s.dport[2] == 53, "dns: from a port, UDP and TCP to 53, DNAT'd to the "
	    "resolver");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("dns-fwd", &s) == 2 && s.ct[1] && s.ct[2] &&
	    s.proto[1] == 17 && s.proto[2] == 6 && s.verdict[1] == NF_ACCEPT &&
	    s.verdict[2] == NF_ACCEPT && strcmp(s.oif, "up0") == 0 &&
	    s.oif_len == (int)sizeof("up0") && s.dport[1] == 53 &&
	    s.dport[2] == 53,
	    "dns-fwd: a DNAT'd flow to its 53, UDP and TCP, out up0 by its "
	    "whole name: accepted");
	tally_check(net_nat_dns("tr0.", "up0", 0xC0A80035U) == 0 &&
	    rule_count("dns") == 2 && rule_count("dns-fwd") == 2,
	    "dns: the same again, still one pair each");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_dns("tr0.", "up0", 0xAC100035U) == 0 &&
	    rule_walk("dns", &s) == 2 && s.imm[1] == b && s.imm[2] == b &&
	    rule_count("dns-fwd") == 2,
	    "dns: another resolver, the pair rebuilt for it");
	tally_check(net_nat_ensure("tr0.", "up0", 0) == 0 &&
	    rule_count("dns") == 2 &&
	    rule_count("dns-fwd") == 2,
	    "dns: ensure again leaves the resolver's rules");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_dns("tr0.", NULL, 0xC0A80035U) == 0 &&
	    rule_walk("dns-fwd", &s) == 2 && s.ct[1] && s.ct[2] &&
	    s.verdict[1] == NF_ACCEPT && s.verdict[2] == NF_ACCEPT &&
	    s.oif[0] == '\0' && s.oif_len == 0 && s.dport[1] == 53 &&
	    s.dport[2] == 53,
	    "dns-fwd: no oif (byol): a DNAT'd flow to its 53 accepted out "
	    "any device, no device matched");
	tally_check(net_nat_dns("tr0.", "up0", 0) == 0 &&
	    rule_count("dns") == 0 &&
	    rule_count("dns-fwd") == 0,
	    "dns: 0 empties both, the chains kept");
}

/* --- the conntrack flush (net_nat_ct_flush) ----------------------------- */

/* A tuple nest: src and dst (network order), UDP, the two ports. */
static void
ct_tuple(struct nlbuf *b, uint16_t type, uint32_t src, uint32_t dst,
    uint16_t sport, uint16_t dport)
{
	size_t		t, ip, p;
	uint8_t		udp = IPPROTO_UDP;

	t = nl_nest(b, type);
	ip = nl_nest(b, CTA_TUPLE_IP);
	nl_attr(b, CTA_IP_V4_SRC, &src, sizeof(src));
	nl_attr(b, CTA_IP_V4_DST, &dst, sizeof(dst));
	nl_nest_end(b, ip);
	p = nl_nest(b, CTA_TUPLE_PROTO);
	nl_attr(b, CTA_PROTO_NUM, &udp, sizeof(udp));
	nl_attr(b, CTA_PROTO_SRC_PORT, &sport, sizeof(sport));
	nl_attr(b, CTA_PROTO_DST_PORT, &dport, sizeof(dport));
	nl_nest_end(b, p);
	nl_nest_end(b, t);
}

/*
 * One conntrack message about a UDP flow from src to dst (host order),
 * to port: IPCTNL_MSG_CT_NEW makes it, _GET asks for it.  0 when the
 * kernel acked it (made, or there), -1 with errno otherwise.
 */
static int
ct_msg_port(uint16_t op, uint32_t src, uint32_t dst, uint16_t port)
{
	struct nlbuf	b;
	struct nfgenmsg	nfg;
	uint32_t	s = htonl(src), d = htonl(dst), tmo = htonl(60);
	uint16_t	flags = NLM_F_REQUEST | NLM_F_ACK;
	int		fd, rv;

	memset(&b, 0, sizeof(b));
	memset(&nfg, 0, sizeof(nfg));
	nfg.nfgen_family = AF_INET;
	nfg.version = NFNETLINK_V0;
	if (op == IPCTNL_MSG_CT_NEW)
		flags |= NLM_F_CREATE | NLM_F_EXCL;
	nl_msg(&b, (NFNL_SUBSYS_CTNETLINK << 8) | op, flags, 1, &nfg,
	    sizeof(nfg));
	ct_tuple(&b, CTA_TUPLE_ORIG, s, d, htons(4000), htons(port));
	if (op == IPCTNL_MSG_CT_NEW) {
		ct_tuple(&b, CTA_TUPLE_REPLY, d, s, htons(port), htons(4000));
		nl_attr(&b, CTA_TIMEOUT, &tmo, sizeof(tmo));
	}
	nl_msg_end(&b);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1)
		return (-1);
	rv = nl_talk(fd, &b, 1);
	(void)close(fd);
	return (rv);
}

/* ct_msg_port, to port 9. */
static int
ct_msg_to(uint16_t op, uint32_t src, uint32_t dst)
{
	return (ct_msg_port(op, src, dst, 9));
}

/* ct_msg_to, to 198.51.100.1. */
static int
ct_msg(uint16_t op, uint32_t src)
{
	return (ct_msg_to(op, src, 0xc6336401));
}

/*
 * The flush by tag, on this kernel: entries from tags 2 and 3's planned
 * addresses; a flush of tag 3 takes its entry and leaves tag 2's -- so the
 * kernel filters by the source (a full flush would take both), and the
 * tag's address is its plan's.
 */
static void
test_ct_flush(void)
{
	struct net_tap	t2, t3;

	(void)net_tap_plan(2, &t2);
	(void)net_tap_plan(3, &t3);
	tally_check(ct_msg(IPCTNL_MSG_CT_NEW, t2.guest_addr) == 0 &&
	    ct_msg(IPCTNL_MSG_CT_NEW, t3.guest_addr) == 0,
	    "flush: the two entries made");
	tally_check(ct_msg(IPCTNL_MSG_CT_GET, t2.guest_addr) == 0 &&
	    ct_msg(IPCTNL_MSG_CT_GET, t3.guest_addr) == 0,
	    "flush: an entry from tag 2's address and one from tag 3's");
	tally_check(net_nat_ct_flush(3) == 0, "flush: tag 3 flushed");
	tally_check(ct_msg(IPCTNL_MSG_CT_GET, t3.guest_addr) == -1 &&
	    errno == ENOENT, "flush: tag 3's entry is gone");
	tally_check(ct_msg(IPCTNL_MSG_CT_GET, t2.guest_addr) == 0,
	    "flush: tag 2's entry is kept -- by source, not the whole table");
	tally_check(net_nat_ct_flush(0) == -1 && errno == EINVAL,
	    "flush: tag 0 is no tag");
}

/*
 * The table's size (net_nat_ct_want): the need when the kernel has less,
 * the kernel's own when it has more -- never lowered.
 */
static void
test_ct_want(void)
{
	const uint32_t	need = NET_NAT_CT_NEED(NET_SWITCH_PORTS);
	const uint32_t	dom0 = NET_NAT_CT_NEED(MONITOR_MAX_SESSIONS);

	tally_check(need == 453344 && net_nat_ct_want(0, NET_SWITCH_PORTS) ==
	    need && net_nat_ct_want(1024, NET_SWITCH_PORTS) == need,
	    "ct size: below the need (a small VM's 1024), the need: each "
	    "switch port's cap, burst and 30 s of its rate, and 1024");
	tally_check(dom0 == 451584 && net_nat_ct_want(262144,
	    MONITOR_MAX_SESSIONS) == dom0,
	    "ct size: dom0's own, for every session: 256 clients' worth");
	tally_check(net_nat_tw_want(120, 0) == 30 &&
	    net_nat_tw_want(30, 0) == 30 && net_nat_tw_want(10, 0) == 10,
	    "ct size: TIME_WAIT at most 30 s, never raised");
	tally_check(net_nat_ct_want(need, NET_SWITCH_PORTS) == need,
	    "ct size: at the need, the need");
	tally_check(net_nat_ct_want(1048576, NET_SWITCH_PORTS) == 1048576 &&
	    net_nat_ct_want(UINT32_MAX, NET_SWITCH_PORTS) == UINT32_MAX,
	    "ct size: above it, kept -- never lowered");
}

/*
 * The lease's rules (net_nat_lease) in masq and lease, which
 * net_nat_ensure made: out any device (NULL), out none (""), out one NIC
 * with its subnet dropped, the old subnet kept once, and a second
 * ensure leaves them.
 */
static void
test_lease(void)
{
	struct seen	s;

	memset(&s, 0, sizeof(s));
	tally_check(net_nat_lease(NET_TAP_PREFIX, NULL, 0, 0, 0, 0, NULL) == 0 &&
	    rule_walk("masq", &s) == 1 && s.masq &&
	    s.masq_flags == NF_NAT_RANGE_PROTO_RANDOM_FULLY &&
	    s.oif[0] == '\0' && rule_count("lease") == 0,
	    "lease: none held (byol): the masquerade out any device, "
	    "nothing in lease");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_lease(NET_TAP_PREFIX, "", 0, 0, 0, 0, NULL) == 0 &&
	    rule_count("masq") == 0 && rule_walk("lease", &s) == 1 &&
	    s.oif_len == 1 && s.verdict[1] == NF_DROP,
	    "lease: none yet (\"\"): no masquerade, a port's every packet out "
	    "dropped");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_lease(NET_TAP_PREFIX, "eth0", 0x0A090000U,
	    0xFFFFFF00U, 0, 0, NULL) == 0 && rule_walk("masq", &s) == 1 &&
	    strcmp(s.oif, "eth0") == 0 && s.oif_len == (int)sizeof("eth0"),
	    "lease: the masquerade out the lease's NIC alone");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("lease", &s) == 2 && strcmp(s.oif, "eth0") == 0 &&
	    s.daddr[2] == 0x0A090000U && s.verdict[1] == NF_DROP &&
	    s.verdict[2] == NF_DROP && s.lookup[1] == 0 &&
	    s.lookup[2] == 1 && s.lookup_flags[2] == NFT_LOOKUP_F_INV,
	    "lease: a port's packet out any other device, and to the lease's "
	    "subnet from a source not in lan, dropped");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("nowan-lease", &s) == 1 &&
	    s.daddr[1] == 0x0A090000U && s.verdict[1] == NF_ACCEPT,
	    "lease: nowan-lease accepts the lease's subnet");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_lease(NET_TAP_PREFIX, "eth0", 0xC0000200U,
	    0xFFFFFF00U, 0x0A090000U, 0xFFFFFF00U, NULL) == 0 &&
	    rule_walk("lease", &s) == 3 && s.daddr[2] == 0xC0000200U &&
	    s.daddr[3] == 0x0A090000U && rule_count("nowan-lease") == 1,
	    "lease: a new subnet dropped, and the old one till the next; "
	    "nowan-lease accepts the new alone");
	tally_check(net_nat_lease(NET_TAP_PREFIX, "eth0", 0xC0000200U,
	    0xFFFFFF00U, 0xC0000200U, 0xFFFFFF00U, NULL) == 0 &&
	    rule_count("lease") == 2 && rule_count("nowan-lease") == 1,
	    "lease: the same subnet again, dropped once, accepted once");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_ensure(NET_TAP_PREFIX, NULL, 0) == 0 &&
	    rule_walk("masq", &s) == 1 && strcmp(s.oif, "eth0") == 0 &&
	    rule_count("lease") == 2 && rule_count("nowan-lease") == 1,
	    "lease: a launch's ensure leaves masq, lease and nowan-lease as "
	    "they were");
	{
		int	f, po;

		f = rule_count("forward");
		po = rule_count("postrouting");
		struct seen	ps;
		int		k, peers = 0;

		tally_check(net_nat_ensure(NET_TAP_PREFIX, NULL, 1) == 0 &&
		    rule_count("forward") == f + 1 &&
		    rule_count("postrouting") == po + 1 &&
		    rule_count("masq") == 1,
		    "peer: byol_peers' ensure: an accept in forward and in "
		    "postrouting, masq kept");
		memset(&ps, 0, sizeof(ps));
		(void)rule_walk("postrouting", &ps);
		for (k = 1; k <= SEEN_RULES; k++)
			peers += ps.lookup[k] == 3 &&
			    ps.verdict[k] == NF_ACCEPT;
		tally_check(peers == 1,
		    "peer: its accept only of a client in the set peer, to "
		    "one in it (a disposable is in none)");
		tally_check(net_nat_ensure(NET_TAP_PREFIX, NULL, 0) == 0 &&
		    rule_count("forward") == f &&
		    rule_count("postrouting") == po,
		    "peer: off again, both accepts gone");
	}
	{
		struct net_nat_up	also = { "wifi0", 0xC6336400U,
					    0xFFFFFF00U };

		tally_check(net_nat_lease(NET_TAP_PREFIX, "eth0", 0xC0000200U,
		    0xFFFFFF00U, 0, 0, &also) == 0 &&
		    rule_count("masq") == 2 && rule_count("lease") == 3 &&
		    rule_count("nowan-lease") == 2,
		    "lease: multihome: masqueraded out both, one out-rule, "
		    "each subnet dropped and accepted");
		memset(&s, 0, sizeof(s));
		tally_check(rule_walk("nowan-lease", &s) == 2 &&
		    strcmp(s.oif, "wifi0") == 0 && s.daddr[2] == 0xC6336400U,
		    "lease: multihome: a subnet accepted out its own link alone");
	}
}

/*
 * A lease's subnets for its rules (net_nat_lease_nets), from the hook
 * both routers use: none held, the old one's zero; the same subnet
 * again; another, its mask its own.
 */
static void
test_lease_nets(void)
{
	struct net_dhcp		nd;
	struct net_dhcp_lease	l;
	uint32_t		n, m, on, om;

	memset(&nd, 0, sizeof(nd));
	memset(&l, 0, sizeof(l));
	l.addr = htonl(0x0A090032U);		/* 10.9.0.50/24 */
	l.mask = htonl(0xFFFFFF00U);
	net_nat_lease_nets(&nd, &l, &n, &m, &on, &om);
	tally_check(n == 0x0A090000U && m == 0xFFFFFF00U && on == 0 && om == 0,
	    "lease nets: none held: the new subnet, no old one");
	nd.bound = 1;
	nd.lease.addr = htonl(0x0A09004DU);	/* 10.9.0.77/24 */
	nd.lease.mask = htonl(0xFFFFFF00U);
	net_nat_lease_nets(&nd, &l, &n, &m, &on, &om);
	tally_check(n == 0x0A090000U && on == 0x0A090000U && om == 0xFFFFFF00U,
	    "lease nets: the same subnet held: old and new the same");
	nd.lease.addr = htonl(0xC0000205U);	/* 192.0.2.5/25 */
	nd.lease.mask = htonl(0xFFFFFF80U);
	net_nat_lease_nets(&nd, &l, &n, &m, &on, &om);
	tally_check(n == 0x0A090000U && m == 0xFFFFFF00U && on == 0xC0000200U &&
	    om == 0xFFFFFF80U,
	    "lease nets: another held: its own subnet and mask");
}

#define NOBODY		65534

/* What the child of test_userns says, as its exit status. */
enum userns_said {
	USERNS_REFUSED,		/* EPERM: the kernel refused it */
	USERNS_TAKEN,		/* the ruleset committed */
	USERNS_ERR,		/* another error */
	USERNS_NONE		/* no user namespace to make */
};

/*
 * A process that makes a user namespace and a net namespace of its own
 * holds CAP_NET_ADMIN over that net namespace, as any app in a session
 * can.  dom0's kernel takes nfnetlink only from the init user
 * namespace's (kernel/patches/0018), so ensure() gets EPERM.  A kernel
 * without the patch commits the ruleset, in the child's namespace,
 * which goes with it: a skip, as this kernel is not dom0's.  Root drops
 * to nobody first: an app has no capability to start from.
 */
static void
test_userns(void)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == -1) {
		tally_fail("userns: fork: %s", strerror(errno));
		return;
	}
	if (pid == 0) {
		if (geteuid() == 0 && (setgroups(0, NULL) != 0 ||
		    setresgid(NOBODY, NOBODY, NOBODY) != 0 ||
		    setresuid(NOBODY, NOBODY, NOBODY) != 0))
			_exit(USERNS_ERR);
		if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0)
			_exit(USERNS_NONE);
		if (net_nat_ensure(NET_TAP_PREFIX, NULL, 0) == 0)
			_exit(USERNS_TAKEN);
		if (errno == EPERM)
			_exit(USERNS_REFUSED);
		fprintf(stderr, "  userns: ensure: %s\n", strerror(errno));
		_exit(USERNS_ERR);
	}
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) {
		tally_fail("userns: the child did not exit");
		return;
	}
	switch (WEXITSTATUS(st)) {
	case USERNS_REFUSED:
		tally_pass("userns: CAP_NET_ADMIN of a user namespace's own "
		    "is refused nfnetlink");
		break;
	case USERNS_TAKEN:
		tally_skip_note(1, "userns: this kernel commits a user "
		    "namespace's nf_tables rules: no kernel patch 0018");
		break;
	case USERNS_NONE:
		tally_skip_note(1, "userns: unshare refused a user "
		    "namespace: nothing to ask");
		break;
	default:
		tally_fail("userns: neither refused nor committed");
		break;
	}
}

/* --- byol's NAT bridge (net_nat_bridge, swmtool vmnat) ------------------- */

/*
 * The family's swm-nat chain emptied, one batch: a DELRULE with no
 * handle.  0, or -1.
 */
static int
chain_flush(uint8_t family, const char *chain)
{
	struct nlbuf	b;
	struct nfgenmsg	nfg;
	int		fd, rv;

	memset(&b, 0, sizeof(b));
	memset(&nfg, 0, sizeof(nfg));
	nfg.version = NFNETLINK_V0;
	nfg.res_id = htons(NFNL_SUBSYS_NFTABLES);
	nl_msg(&b, NFNL_MSG_BATCH_BEGIN, NLM_F_REQUEST, 1, &nfg, sizeof(nfg));
	nl_msg_end(&b);
	nfg.nfgen_family = family;
	nfg.res_id = 0;
	nl_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELRULE,
	    NLM_F_REQUEST | NLM_F_ACK, 2, &nfg, sizeof(nfg));
	nl_attr_str(&b, NFTA_RULE_TABLE, "swm-nat");
	nl_attr_str(&b, NFTA_RULE_CHAIN, chain);
	nl_msg_end(&b);
	nfg.nfgen_family = AF_UNSPEC;
	nfg.res_id = htons(NFNL_SUBSYS_NFTABLES);
	nl_msg(&b, NFNL_MSG_BATCH_END, NLM_F_REQUEST, 3, &nfg, sizeof(nfg));
	nl_msg_end(&b);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1)
		return (-1);
	rv = nl_talk(fd, &b, 1);
	(void)close(fd);
	return (rv);
}

/*
 * The forwards: one, tcp 8080 to 10.83.87.5's 80, laid with the rest;
 * bridge-fwdin's DNAT from any device but vmfull0 and a session's port, a
 * source off the subnet (one on it from outside spoofed), bridge-fwdout's
 * for the host's own but to loopback, each to this host's own address
 * (fib daddr type local); laid counts them; net_nat_bridge_fwd alone
 * empties both.
 */
static void
test_bridge_fwd(uint32_t net, uint32_t gw, uint32_t r)
{
	struct net_nat_fwd	f = { IPPROTO_TCP, 8080, 80, 0x0A535705U };
	struct seen		s;

	tally_check(net_nat_bridge(&br1, 1, r) == 0 &&
	    net_nat_bridge_fwd(&br1, 1, &f, 1) == 0 &&
	    net_nat_bridge_laid(r, 1) == 1 &&
	    net_nat_bridge_laid(r, 0) == 0,
	    "bridge: a forward laid with the rest, laid counts it");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("bridge-fwdin", &s) == 1 && s.dnat[1] &&
	    s.natport[1] && s.imm[1] == htonl(0x0A535705U) &&
	    s.imm2[1] == htons(80) && s.dport[1] == 8080 && s.proto[1] == 6 &&
	    s.fib[1] == NFTA_FIB_F_DADDR &&
	    s.fib_result[1] == NFT_FIB_RESULT_ADDRTYPE &&
	    s.iifm[1].op == NFT_CMP_NEQ &&
	    strcmp(s.iifm[1].name, "vmfull0") == 0 && s.iifn[1] == 3 &&
	    s.iiff[1].op == NFT_CMP_NEQ && s.iiff[1].len == 4 &&
	    memcmp(s.iiff[1].name, "swmt", 4) == 0 && s.saddr[1] == net &&
	    s.saddr_op[1] == NFT_CMP_NEQ,
	    "bridge: bridge-fwdin, tcp 8080 to this host DNAT'd to "
	    "10.83.87.5:80, from any device but vmfull0 and a session's "
	    "port, from a source off the subnet");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("bridge-fwdout", &s) == 1 && s.dnat[1] &&
	    s.natport[1] && s.imm2[1] == htons(80) && s.dport[1] == 8080 &&
	    s.daddr[1] == 0x7F000000U && s.iifm[1].len == 0,
	    "bridge: bridge-fwdout, the host's own, but to 127/8");
	tally_check(net_nat_bridge_fwd(&br1, 1, NULL, 0) == 0 &&
	    rule_count("bridge-fwdin") == 0 &&
	    rule_count("bridge-fwdout") == 0 &&
	    net_nat_bridge_laid(r, 0) == 1,
	    "bridge: the forwards alone emptied: laid for none");
}

/*
 * The pins (net_nat_bridge_pin), the bridge family's table: laid, each
 * chain's rules and each set's elements counted (half of them
 * containers'); a chain emptied, or a count not the sets', not laid;
 * laid again, the other generation's sets.  200 guests, past one
 * transaction's elements, committed.  None: the rules alone.  With a
 * lan bridge, its rules in the counts.
 */
static void
test_bridge_pin(void)
{
	static struct net_nat_pin	p[200];
	size_t				i;

	for (i = 0; i < 200; i++) {
		p[i].mac[0] = 0x52;
		p[i].mac[1] = 0x54;
		p[i].mac[4] = (uint8_t)(i >> 8);
		p[i].mac[5] = (uint8_t)i;
		p[i].addr = 0x0A535702U + (uint32_t)i;
		if (i % 2)
			(void)snprintf(p[i].port, sizeof(p[i].port),
			    "swmc00%02x%02x0", p[i].mac[4], p[i].mac[5]);
	}
	tally_check(net_nat_bridge_pin(&br1, 1, NULL, "swmc", NULL, "swmq", p,
	    2) == 0 &&
	    net_nat_pin_laid(2, 1) == 1 && net_nat_pin_laid(3, 1) == 0 &&
	    net_nat_pin_laid(2, 0) == 0,
	    "pin: two guests pinned, each chain's rules and each set's "
	    "elements there; another count not laid");
	tally_check(chain_flush(NFPROTO_BRIDGE, "pin-in") == 0 &&
	    net_nat_pin_laid(2, 1) == 0,
	    "pin: pin-in emptied: not laid");
	tally_check(net_nat_bridge_pin(&br1, 1, NULL, "swmc", NULL, "swmq", p,
	    2) == 0 && net_nat_pin_laid(2, 1) == 1 &&
	    chain_flush(NFPROTO_BRIDGE, "pin-fwd") == 0 &&
	    net_nat_pin_laid(2, 1) == 0 &&
	    net_nat_bridge_pin(&br1, 1, NULL, "swmc", NULL, "swmq", p,
	    2) == 0 && chain_flush(NFPROTO_BRIDGE, "pin-out") == 0 &&
	    net_nat_pin_laid(2, 1) == 0,
	    "pin: the way out, pin-fwd or pin-out, emptied: not laid");
	tally_check(net_nat_bridge_pin(&br1, 1, NULL, "swmc", NULL, "swmq", p,
	    200) == 0 &&
	    net_nat_pin_laid(200, 100) == 1,
	    "pin: 200 guests, past one transaction's elements: laid");
	tally_check(net_nat_bridge_pin(&br1, 1, NULL, "swmc", NULL, "swmq",
	    NULL, 0) == 0 &&
	    net_nat_pin_laid(0, 0) == 1,
	    "pin: none: the rules alone, laid");
	tally_check(net_nat_bridge_pin(&br1, 1, "lan0", "swmc", "swmu",
	    "swmq", p, 2) == 0 &&
	    net_nat_pin_laid(2, 1) == 1 &&
	    chain_flush(NFPROTO_BRIDGE, "pin-ip") == 0 &&
	    net_nat_pin_laid(2, 1) == 0,
	    "pin: with lan0, its rules counted too: laid; pin-ip emptied: "
	    "not laid");
}

/*
 * bridge-fwd's rules in s (n of them): *own the bridges' guest to guest
 * accepts, rules 1 to 3; *iso vmisolated0's drops of every packet in
 * and out; *dns
 * vmguest0's jump to bridge-dnsfwd, and after it *lan its jump to
 * bridge-lan of a flow it opens (CT_UNSOLICITED) alone.
 */
static void
bridges_seen(const struct seen *s, int n, int *own, int *iso, int *dns,
    int *lan)
{
	int	i;

	*own = *iso = *dns = *lan = 0;
	for (i = 1; i <= n && i <= SEEN_RULES; i++) {
		if (i <= 3)
			*own += s->verdict[i] == NF_ACCEPT && !s->ct[i] &&
			    strcmp(s->iifm[i].name, s->oifm[i].name) == 0 &&
			    s->iifm[i].op == NFT_CMP_EQ &&
			    s->oifm[i].op == NFT_CMP_EQ;
		*iso += (strcmp(s->iifm[i].name, "vmisolated0") == 0 ||
		    strcmp(s->oifm[i].name, "vmisolated0") == 0) &&
		    s->verdict[i] == NF_DROP && !s->ct[i] && s->saddr[i] == 0;
		if (strcmp(s->iifm[i].name, "vmguest0") != 0 ||
		    s->verdict[i] != NFT_JUMP)
			continue;
		if (strcmp(s->chain[i], "bridge-dnsfwd") == 0 && !s->ct[i])
			*dns = 1;
		else if (strcmp(s->chain[i], "bridge-lan") == 0 && *dns &&
		    s->ct[i] && s->mask[i] == (NF_CT_STATE_BIT(IP_CT_NEW) |
		    NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT))
			*lan = 1;
	}
}

/* bridge-lan's drop to dnet/24 in s (n of them): 1 or 0. */
static int
lan_seen(const struct seen *s, int n, uint32_t dnet, uint32_t dmask)
{
	int	i;

	for (i = 1; i <= n && i <= SEEN_RULES; i++)
		if (s->daddr[i] == dnet && s->mask[i] == htonl(dmask) &&
		    s->verdict[i] == NF_DROP && s->iifm[i].name[0] == '\0')
			return (1);
	return (0);
}

/*
 * byol's three bridges (net_nat_bridge's br): the masquerade vmfull0's
 * and vmguest0's, none vmisolated0's; bridge-fwd each bridge's guest to
 * guest accepted first (br_netfilter's), then every bridge's drops --
 * vmguest0's jump to bridge-dnsfwd, then of a flow it opens its jump to
 * bridge-lan, vmisolated0's every packet in and out -- then a forward's
 * accept and the drop of what is no reply into vmfull0 and vmguest0,
 * none into vmisolated0; bridge-lan the LAN's ranges; bridge-dns
 * vmfull0's and vmguest0's, bridge-dnsfwd its two accepts, bridge-in's
 * 53 drop all three's.  The host's own subnets, none in this namespace
 * past lo: none more; one in 100.64.0.0/10 (a carrier's NAT) dropped
 * too; 48 laid, the room; past it, bridge-lan's every packet dropped,
 * 1, the rest laid; fewer again, as before.  A forward to vmguest0
 * laid; one into vmisolated0 refused, EINVAL.  The pins of all three
 * laid, each's pin-in rule.
 */
static void
test_bridges(void)
{
	struct net_nat_fwd	f = { IPPROTO_TCP, 8081, 80, 0x0A535605U };
	struct net_nat_fwd	g = { IPPROTO_TCP, 8082, 80, 0x0A535505U };
	struct nl_link		l;
	struct seen		s;
	uint32_t		r = 0xC0000235U;
	uint8_t			mac[6] = { 0x02, 0x00, 0xc0, 0x00, 0x02, 0x01 };
	int			i, n, own, iso, dns, lan, rq, rc;

	tally_check(net_nat_bridge(br3, 3, r) == 0 &&
	    rule_count("bridge-post") == 2 && rule_count("bridge-fwd") == 18 &&
	    rule_count("bridge-lan") == 4 && rule_count("bridge-dns") == 4 &&
	    rule_count("bridge-dnsfwd") == 2 && rule_count("bridge-in") == 6 &&
	    net_nat_bridge_laid(r, 0) == 1,
	    "bridges: two masquerades, eighteen forward rules, the LAN's four "
	    "ranges, two bridges' DNS and its accepts, three bridges' 53 "
	    "dropped: laid");
	memset(&s, 0, sizeof(s));
	n = rule_walk("bridge-fwd", &s);
	bridges_seen(&s, 14, &own, &iso, &dns, &lan);
	tally_check(n == 18 && own == 3 && iso == 2 && dns && lan &&
	    strcmp(s.iifm[8].name, "vmguest0") == 0 && s.ct[8] &&
	    s.verdict[8] == NF_DROP && s.verdict[15] == NF_ACCEPT &&
	    strcmp(s.oifm[15].name, "vmfull0") == 0 &&
	    s.verdict[17] == NF_ACCEPT &&
	    strcmp(s.oifm[17].name, "vmguest0") == 0,
	    "bridges: guest to guest accepted, vmguest0's forged quote "
	    "dropped, its DNS to bridge-dnsfwd, then its new flows to "
	    "bridge-lan, vmisolated0's in and out dropped, all before a "
	    "forward's accept");
	memset(&s, 0, sizeof(s));
	n = rule_walk("bridge-lan", &s);
	tally_check(lan_seen(&s, n, 0x0A000000U, 0xFF000000U) &&
	    lan_seen(&s, n, 0xAC100000U, 0xFFF00000U) &&
	    lan_seen(&s, n, 0xC0A80000U, 0xFFFF0000U) &&
	    lan_seen(&s, n, 0xA9FE0000U, 0xFFFF0000U),
	    "bridges: bridge-lan drops 10/8, 172.16/12, 192.168/16 and "
	    "169.254/16");
	tally_check(chain_flush(NFPROTO_IPV4, "bridge-dnsfwd") == 0 &&
	    net_nat_bridge_laid(r, 0) == 0 && net_nat_bridge(br3, 3, r) == 0 &&
	    chain_flush(NFPROTO_IPV4, "bridge-lan") == 0 &&
	    net_nat_bridge_laid(r, 0) == 0,
	    "bridges: bridge-dnsfwd emptied, bridge-lan emptied: not laid");

	/* The host on a carrier's NAT, then past bridge-lan's room. */
	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1 || nl_link_bridge(rq, "hostlan0", mac) != 0 ||
	    nl_link_get("hostlan0", 0, &l) != 0 ||
	    nl_addr_set(rq, l.index, 0x64480501U, 24) != 0) {	/* 100.72.5.1 */
		tally_check(0, "bridges: hostlan0 not made");
		if (rq != -1)
			(void)close(rq);
		return;
	}
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_bridge(br3, 3, r) == 0 &&
	    (n = rule_walk("bridge-lan", &s)) == 5 &&
	    lan_seen(&s, n, 0x64480500U, 0xFFFFFF00U),
	    "bridges: the host's 100.72.5.0/24, the CGNAT block's, a LAN: in "
	    "bridge-lan");
	for (i = 0, rc = 0; i < 47 && rc == 0; i++)	/* 198.18.<i>.1/24 */
		rc = nl_addr_set(rq, l.index, 0xC6120001U | (uint32_t)i << 8,
		    24);
	tally_check(rc == 0 && net_nat_bridge(br3, 3, r) == 0 &&
	    rule_count("bridge-lan") == 52 && net_nat_bridge_laid(r, 0) == 1,
	    "bridges: 48 host subnets, the room: bridge-lan's 52 drops laid");
	memset(&s, 0, sizeof(s));
	tally_check(nl_addr_set(rq, l.index, 0xC6123001U, 24) == 0 &&
	    net_nat_bridge(br3, 3, r) == 1 &&
	    rule_walk("bridge-lan", &s) == 1 && s.verdict[1] == NF_DROP &&
	    s.daddr[1] == 0 && rule_count("bridge-fwd") == 18 &&
	    rule_count("bridge-post") == 2 && net_nat_bridge_laid(r, 0) == 1,
	    "bridges: 49 host subnets, past the room: 1, bridge-lan drops "
	    "every new flow of vmguest0's, the rest laid");
	tally_check(nl_link_del(rq, "hostlan0") == 0 &&
	    net_nat_bridge(br3, 3, r) == 0 &&
	    rule_count("bridge-lan") == 4 && net_nat_bridge_laid(r, 0) == 1,
	    "bridges: hostlan0 gone, the subnets fewer: as before");
	(void)close(rq);

	tally_check(net_nat_bridge_fwd(br3, 3, &f, 1) == 0 &&
	    net_nat_bridge_laid(r, 1) == 1,
	    "bridges: a forward to vmguest0's guest laid");
	errno = 0;
	tally_check(net_nat_bridge_fwd(br3, 3, &g, 1) == -1 &&
	    errno == EINVAL && net_nat_bridge_laid(r, 1) == 1,
	    "bridges: a forward into vmisolated0 refused, the one before "
	    "kept");
	tally_check(net_nat_bridge_pin(br3, 3, "lan0", "swmc", "swmu", "swmq",
	    NULL, 0) == 0 && net_nat_pin_laid(0, 0) == 1,
	    "bridges: the pins of all three laid, each's pin-in rule counted");
	(void)net_nat_bridge_fwd(br3, 3, NULL, 0);
}

/*
 * bridge-post masquerades the subnet out any device but the bridge;
 * bridge-fwd drops, from the bridge, an invalid or untracked packet and
 * a source off the subnet, and into it from any other device what is no
 * reply; bridge-dns sends the gateway's 53 to the resolver, bridge-in
 * drops what is left of it.  A second call the same rules.  Laid
 * (net_nat_bridge_laid) while each chain holds its rules, bridge-dns
 * the resolver's: one chain emptied, not; another resolver's count,
 * not.
 */
static void
test_bridge(void)
{
	struct seen	s;
	uint32_t	net = 0x0A535700U, gw = 0x0A535701U, r = 0xC0000235U;
	int		i;

	for (i = 0; i < 2; i++) {
		tally_check(net_nat_bridge(&br1, 1, r) == 0,
		    "bridge: committed, call %d", i + 1);
		memset(&s, 0, sizeof(s));
		tally_check(rule_walk("bridge-post", &s) == 1 && s.masq &&
		    strcmp(s.oif, "vmfull0") == 0 &&
		    s.oif_len == (int)sizeof("vmfull0") &&
		    s.masq_flags == NF_NAT_RANGE_PROTO_RANDOM_FULLY &&
		    s.oifm[1].op == NFT_CMP_NEQ && s.saddr[1] == 0x0A535700U &&
		    s.saddr_op[1] == NFT_CMP_EQ,
		    "bridge: one masquerade, out any device but vmfull0 by its "
		    "whole name, call %d", i + 1);
		memset(&s, 0, sizeof(s));
		tally_check(rule_walk("bridge-fwd", &s) == 5 && !s.ct[1] &&
		    s.verdict[1] == NF_ACCEPT && s.iifm[1].op == NFT_CMP_EQ &&
		    s.oifm[1].op == NFT_CMP_EQ &&
		    s.iifm[1].len == (int)sizeof("vmfull0") &&
		    s.oifm[1].len == (int)sizeof("vmfull0") &&
		    strcmp(s.iifm[1].name, "vmfull0") == 0 &&
		    strcmp(s.oifm[1].name, "vmfull0") == 0,
		    "bridge: forward first accepts in and out vmfull0 itself, "
		    "guest to guest (br_netfilter's), call %d", i + 1);
		tally_check(s.ct[2] &&
		    s.mask[2] == (NF_CT_STATE_INVALID_BIT |
		    NF_CT_STATE_UNTRACKED_BIT) && s.verdict[2] == NF_DROP &&
		    !s.ct[3] && s.mask[3] == htonl(0xFFFFFF00U) &&
		    s.verdict[3] == NF_DROP && s.iifm[3].op == NFT_CMP_EQ &&
		    s.iifm[3].len == (int)sizeof("vmfull0") &&
		    strcmp(s.iifm[3].name, "vmfull0") == 0 &&
		    s.saddr[3] == 0x0A535700U && s.saddr_op[3] == NFT_CMP_NEQ &&
		    s.ct[4] && s.mask[4] == IPS_DST_NAT &&
		    s.verdict[4] == NF_ACCEPT && s.oifm[4].op == NFT_CMP_EQ &&
		    strcmp(s.oifm[4].name, "vmfull0") == 0 &&
		    s.ct[5] &&
		    s.mask[5] == (NF_CT_STATE_BIT(IP_CT_NEW) |
		    NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT) &&
		    s.verdict[5] == NF_DROP && s.iifm[2].op == NFT_CMP_EQ &&
		    s.iifm[2].len == (int)sizeof("vmfull0") &&
		    s.oifm[5].op == NFT_CMP_EQ && s.iifm[5].op == NFT_CMP_NEQ &&
		    s.oifm[5].len == (int)sizeof("vmfull0") &&
		    s.iifm[5].len == (int)sizeof("vmfull0") &&
		    strcmp(s.oifm[5].name, "vmfull0") == 0 &&
		    strcmp(s.iifm[2].name, "vmfull0") == 0 &&
		    strcmp(s.iifm[5].name, "vmfull0") == 0,
		    "bridge: forward drops invalid or untracked, a source off "
		    "the subnet, accepts a forward's DNAT, drops a flow into "
		    "vmfull0 from outside, call %d", i + 1);
	}
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("bridge-dns", &s) == 2 && s.dnat[1] && s.dnat[2] &&
	    s.imm[1] == htonl(r) && s.imm[2] == htonl(r) &&
	    rule_count("bridge-in") == 2,
	    "bridge: the kernel holds bridge-dns's two DNATs, bridge-in's two "
	    "drops");
	tally_check(net_nat_bridge_laid(r, 0) == 1 &&
	    net_nat_bridge_laid(0, 0) == 0,
	    "bridge: laid, each chain's rules, the resolver's DNATs");
	tally_check(net_nat_bridge_dns(&br1, 1, 0) == 0 &&
	    rule_count("bridge-dns") == 0 && net_nat_bridge_laid(0, 0) == 1 &&
	    rule_count("bridge-in") == 2,
	    "bridge: no resolver, bridge-dns emptied alone: laid for none");
	tally_check(chain_flush(NFPROTO_IPV4, "bridge-in") == 0 &&
	    net_nat_bridge_laid(0, 0) == 0,
	    "bridge: bridge-in emptied: not laid");
	tally_check(net_nat_bridge(&br1, 1, r) == 0 &&
	    chain_flush(NFPROTO_IPV4, "bridge-dns") == 0 &&
	    net_nat_bridge_laid(r, 0) == 0,
	    "bridge: bridge-dns emptied: not laid");
	tally_check(net_nat_bridge(&br1, 1, r) == 0 &&
	    chain_flush(NFPROTO_IPV4, "bridge-post") == 0 &&
	    net_nat_bridge_laid(r, 0) == 0,
	    "bridge: bridge-post emptied, the rest there: not laid");
	tally_check(net_nat_bridge(&br1, 1, r) == 0 &&
	    net_nat_bridge_laid(r, 0) == 1, "bridge: laid again, laid");
	if (net_ip6() == 1)
		tally_check(chain_flush(NFPROTO_IPV6, "bridge-fwd") == 0 &&
		    net_nat_bridge_laid(r, 0) == 0,
		    "bridge: the ip6 table's bridge-fwd emptied: not laid");
	test_bridge_fwd(net, gw, r);
	test_bridge_pin();
	test_bridges();
}


/*
 * The flows a source off the subnet opened into it flushed
 * (net_nat_ct_flush_in): one from 192.0.2.2 into 10.83.87.5 goes; the
 * guest's out to 192.0.2.2, the gateway's into the guest, and one off
 * the subnet both ways stay.
 */
static void
test_ct_flush_in(void)
{
	uint32_t	lan = 0xC0000202U, g = 0x0A535705U, gw = 0x0A535701U;
	uint32_t	off = 0xC6336402U;

	tally_check(ct_msg_to(IPCTNL_MSG_CT_NEW, lan, g) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_NEW, g, lan) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_NEW, gw, g) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_NEW, lan, off) == 0,
	    "flush in: four entries made");
	tally_check(net_nat_ct_flush_in(0x0A535700U, 0xFFFFFF00U) == 1,
	    "flush in: one entry deleted");
	tally_check(ct_msg_to(IPCTNL_MSG_CT_GET, lan, g) == -1 &&
	    errno == ENOENT, "flush in: the one from off the subnet in, gone");
	tally_check(ct_msg_to(IPCTNL_MSG_CT_GET, g, lan) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_GET, gw, g) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_GET, lan, off) == 0,
	    "flush in: the guest's out, the gateway's in, one off it, kept");
}

/*
 * The flows a guest bridge's guest opened to the LAN flushed
 * (net_nat_ct_flush_lan), as after a lay: vmguest0's 10.83.86.5 to
 * 192.168.7.5 goes; its to 198.51.100.7 (the internet here), to its own
 * subnet's .9, and the LAN host's into it stay.
 */
static void
test_ct_flush_lan(void)
{
	uint32_t	g = 0x0A535605U, lan = 0xC0A80705U, net = 0xC6336407U;
	uint32_t	own = 0x0A535609U;

	tally_check(ct_msg_to(IPCTNL_MSG_CT_NEW, g, lan) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_NEW, g, net) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_NEW, g, own) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_NEW, lan, g) == 0,
	    "flush lan: four entries made");
	tally_check(net_nat_ct_flush_lan(0x0A535600U, 0xFFFFFF00U) == 1 &&
	    ct_msg_to(IPCTNL_MSG_CT_GET, g, lan) == -1 && errno == ENOENT,
	    "flush lan: the guest's flow to 192.168/16, alone, gone");
	tally_check(ct_msg_to(IPCTNL_MSG_CT_GET, g, net) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_GET, g, own) == 0 &&
	    ct_msg_to(IPCTNL_MSG_CT_GET, lan, g) == 0,
	    "flush lan: to the internet, its own subnet, and the LAN's in, "
	    "kept");
}

/*
 * The DNS flows to the gateway flushed (net_nat_ct_flush_dns), as at a
 * change of resolver: the guest's to 10.83.87.1's 53 goes; its to the
 * gateway's 9, its to 192.0.2.2's 53, and the LAN host's to the
 * gateway's 53 stay.
 */
static void
test_ct_flush_dns(void)
{
	uint32_t	g = 0x0A535705U, gw = 0x0A535701U, lan = 0xC0000202U;

	tally_check(ct_msg_port(IPCTNL_MSG_CT_NEW, g, gw, 53) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_NEW, g, gw, 9) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_NEW, g, lan, 53) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_NEW, lan, gw, 53) == 0,
	    "flush dns: four entries made");
	tally_check(net_nat_ct_flush_dns(0x0A535700U, 0xFFFFFF00U, gw) == 1 &&
	    ct_msg_port(IPCTNL_MSG_CT_GET, g, gw, 53) == -1 &&
	    errno == ENOENT,
	    "flush dns: the guest's flow to the gateway's 53, alone, gone");
	tally_check(ct_msg_port(IPCTNL_MSG_CT_GET, g, gw, 9) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_GET, g, lan, 53) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_GET, lan, gw, 53) == 0,
	    "flush dns: to the gateway's 9, to another 53, the LAN's, kept");
}

/*
 * The flows a changed forward took flushed (net_nat_ct_flush_fwd), as at
 * vmnat's HUP: the LAN host's to this host's own address (loopback's,
 * up) on udp 8080 goes; its to the host's 9, and to an address not the
 * host's on 8080, stay.
 */
static void
test_ct_flush_fwd(void)
{
	struct net_nat_fwd	f = { IPPROTO_UDP, 8080, 80, 0x0A535705U };
	struct nl_link		lo;
	uint32_t		lan = 0xC0000202U, me = 0x7F000001U;
	uint32_t		off = 0xC6336402U;
	int			rq;

	/* loopback up: 127.0.0.1 the host's own, the flush's to read. */
	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) != -1) {
		if (nl_link_get("lo", 0, &lo) == 0)
			(void)nl_link_up(rq, lo.index, 1);
		(void)close(rq);
	}
	tally_check(ct_msg_port(IPCTNL_MSG_CT_NEW, lan, me, 8080) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_NEW, lan, me, 9) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_NEW, lan, off, 8080) == 0,
	    "flush fwd: three entries made");
	tally_check(net_nat_ct_flush_fwd(&f, 1) == 1 &&
	    ct_msg_port(IPCTNL_MSG_CT_GET, lan, me, 8080) == -1 &&
	    errno == ENOENT,
	    "flush fwd: the flow to the host's own 8080, alone, gone");
	tally_check(ct_msg_port(IPCTNL_MSG_CT_GET, lan, me, 9) == 0 &&
	    ct_msg_port(IPCTNL_MSG_CT_GET, lan, off, 8080) == 0 &&
	    net_nat_ct_flush_fwd(NULL, 0) == 0,
	    "flush fwd: the host's 9, another host's 8080, kept; none, none");
}

int
main(void)
{
	struct seen	 s;
	uint32_t	 srv[2] = { 0x0A09007BU, 0x09090909U };

	tally_unplanned();
	test_ct_want();
	test_lease_nets();
	test_dns_bytes();
	test_fwd_bytes();
	test_userns();
	if (geteuid() != 0) {
		tally_check(net_nat_ensure(NET_TAP_PREFIX, NULL, 0) == -1,
		    "ensure: without CAP_NET_ADMIN the kernel refuses it");
		fprintf(stderr, "  note: not root; live rule not run\n");
		goto done;
	}

	if (unshare(CLONE_NEWNET) != 0) {
		fprintf(stderr, "  note: no netns; live rule not run\n");
		goto done;
	}

	tally_check(!table_present(),
	    "ensure: the table does not exist beforehand");
	tally_check(net_nat_ensure(NET_TAP_PREFIX, NULL, 0) == 0,
	    "ensure: the ruleset is committed");
	tally_check(table_present(), "ensure: the table is present afterwards");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("postrouting", &s) == 1 && !s.masq &&
	    s.verdict[1] == NFT_JUMP && strcmp(s.chain[1], "masq") == 0 &&
	    rule_count("masq") == 0 && rule_count("lease") == 0,
	    "ensure: postrouting jumps to masq; masq and lease empty till "
	    "net_nat_lease");
	tally_check(rule_count("input") == 1,
	    "ensure: the input chain drops client -> router");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("forward", &s) == 16 && s.ct[1] && !s.ct[2] &&
	    s.mask[1] == (NF_CT_STATE_INVALID_BIT |
	    NF_CT_STATE_UNTRACKED_BIT) &&
	    strcmp(s.first[14], "payload") == 0 && s.verdict[7] == NFT_JUMP &&
	    strcmp(s.chain[7], "dns-fwd") == 0 && s.verdict[8] == NFT_JUMP &&
	    strcmp(s.chain[8], "lease") == 0,
	    "ensure: sixteen forward rules, in the order written: invalid or "
	    "untracked first; after the cap the jump to dns-fwd, uplink or "
	    "none -- dom0's lease fills it too -- then to lease");
	tally_check(s.lookup[9] == 0 && s.daddr[10] == 0x0A000000U &&
	    s.daddr[11] == 0xAC100000U && s.daddr[12] == 0xC0A80000U &&
	    s.daddr[13] == 0xA9FE0000U && s.lookup[10] == 1 &&
	    s.lookup[11] == 1 && s.lookup[12] == 1 && s.lookup[13] == 1 &&
	    s.lookup_flags[10] == NFT_LOOKUP_F_INV &&
	    s.lookup_flags[13] == NFT_LOOKUP_F_INV &&
	    s.verdict[10] == NF_DROP && s.verdict[13] == NF_DROP,
	    "ensure: client to client dropped, every source; the four LAN "
	    "ranges dropped from a source not in lan");
	tally_check(s.lookup[15] == 2 && s.lookup_flags[15] == 0 &&
	    s.verdict[15] == NFT_JUMP && strcmp(s.chain[15], "nowan") == 0,
	    "ensure: then a source in nowan jumps to nowan");
	tally_check(s.ct[16] && s.mask[16] == (NF_CT_STATE_BIT(IP_CT_NEW) |
	    NF_CT_STATE_INVALID_BIT | NF_CT_STATE_UNTRACKED_BIT) &&
	    s.verdict[16] == NF_DROP &&
	    s.oifm[16].len == (int)strlen(NET_TAP_PREFIX) &&
	    memcmp(s.oifm[16].name, NET_TAP_PREFIX, s.oifm[16].len) == 0 &&
	    s.oifm[16].op == NFT_CMP_EQ &&
	    s.iifm[16].len == (int)strlen(NET_TAP_PREFIX) &&
	    memcmp(s.iifm[16].name, NET_TAP_PREFIX, s.iifm[16].len) == 0 &&
	    s.iifm[16].op == NFT_CMP_NEQ,
	    "ensure: last, into a port from any other device, no reply "
	    "dropped: nothing outside opens a flow to a client");
	tally_check(s.ct[4] && s.mask[4] == NF_CT_STATE_BIT(IP_CT_RELATED) &&
	    s.proto[4] == IPPROTO_ICMP && s.verdict[4] == NF_DROP &&
	    !s.dynset[4],
	    "ensure: fourth, after the source drops, a related ICMP error's "
	    "drop (its quote not to its sender)");
	tally_check(s.dynset[5] == 2 && s.ct[5] && s.verdict[5] == NF_DROP &&
	    s.rate == NET_NAT_RATE && s.unit == 1 &&
	    s.burst == NET_NAT_BURST && s.rate_type == NFT_LIMIT_PKTS &&
	    s.rate_flags == NFT_LIMIT_F_INV && !s.dynset[4],
	    "ensure: the rate fifth -- after the source drops -- a new flow's "
	    "source added to rate, dropped over NET_NAT_RATE a second past a "
	    "burst of NET_NAT_BURST");
	tally_check(s.dynset[6] == 1 && s.ct[6] && s.verdict[6] == NF_DROP &&
	    s.cap_count == NET_NAT_CAP &&
	    s.cap_flags == NFT_CONNLIMIT_F_INV && !s.dynset[7],
	    "ensure: the cap sixth, a new flow's source added to cap, dropped "
	    "over NET_NAT_CAP");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("nowan", &s) == 6 && s.daddr[1] == 0x0A000000U &&
	    s.daddr[2] == 0xAC100000U && s.daddr[3] == 0xC0A80000U &&
	    s.daddr[4] == 0xA9FE0000U && s.verdict[1] == NF_ACCEPT &&
	    s.verdict[4] == NF_ACCEPT && s.verdict[5] == NFT_JUMP &&
	    strcmp(s.chain[5], "nowan-lease") == 0 &&
	    s.verdict[6] == NF_DROP && rule_count("nowan-lease") == 0,
	    "ensure: nowan accepts the four LAN ranges, then jumps to "
	    "nowan-lease, empty till net_nat_lease, and drops the rest");
	tally_check(net_nat_reach(3, SESSION_REACH_LAN, 0) == 0 &&
	    net_nat_reach(3, SESSION_REACH_FULL, 1) == 0 &&
	    net_nat_reach(3, SESSION_REACH_GUEST, 1) == 0 &&
	    net_nat_reach(3, SESSION_REACH_GUEST, 0) == 0 &&
	    net_nat_reach(3, SESSION_REACH_GUEST, 0) == 0,
	    "reach: each set, peer or not, again and again, commits (a "
	    "guest's twice: out of a set it is not in)");
	errno = 0;
	tally_check(net_nat_reach(3, SESSION_REACH_NONE, 0) == -1 &&
	    errno == EINVAL &&
	    net_nat_reach(3, SESSION_REACH_FULL + 1, 0) == -1 &&
	    net_nat_reach(NET_TAP_MAX_INDEX, SESSION_REACH_LAN, 0) == -1,
	    "reach: none, past full, an index past the plan: EINVAL");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("source", &s) == 2 &&
	    strcmp(s.first[1], "meta") == 0 &&
	    strcmp(s.first[2], "meta") == 0 && s.daddr[2] == 0 &&
	    s.fib[1] == (NFTA_FIB_F_SADDR | NFTA_FIB_F_IIF) &&
	    s.fib[2] == (NFTA_FIB_F_SADDR | NFTA_FIB_F_IIF) &&
	    s.fib_result[1] == NFT_FIB_RESULT_OIF &&
	    s.verdict[1] == NF_DROP && s.verdict[2] == NF_DROP,
	    "ensure: the source chain: from a port, then a block source from "
	    "any other device, each dropped with no route back out its device");
	tally_check(rule_count("ntp-out") <= 0,
	    "ensure: no uplink, no ntp-out rule");
	test_lease();
	tally_check(net_nat_ensure("tr0.", "up0", 0) == 0,
	    "ensure: a second call, the net VM's ports and uplink, commits");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("postrouting", &s) == 1 && !s.masq &&
	    s.verdict[1] == NFT_JUMP,
	    "ensure: with an uplink too, postrouting only jumps to masq");
	memset(&s, 0, sizeof(s));
	tally_check(rule_count("input") == 1 && rule_walk("forward",
	    &s) == 16 &&
	    s.ct[1] && s.proto[4] == IPPROTO_ICMP && s.dynset[5] == 2 &&
	    s.dynset[6] == 1 &&
	    s.verdict[7] == NFT_JUMP && strcmp(s.chain[7], "dns-fwd") == 0 &&
	    s.verdict[8] == NFT_JUMP && strcmp(s.chain[8], "lease") == 0 &&
	    strcmp(s.first[14], "payload") == 0,
	    "ensure: one input; sixteen forward: after the source drops the "
	    "quote's drop, the rate and the cap, then the jump to dns-fwd -- "
	    "DNS flows counted -- and then to lease");
	tally_check(rule_count("source") == 2,
	    "ensure: a second call rebuilds the source chain, no more");
	memset(&s, 0, sizeof(s));
	tally_check(rule_walk("ntp-out", &s) == 1 && s.uid[1] == NET_NTP_UID &&
	    s.verdict[1] == NF_DROP,
	    "ensure: ntp-out: every packet of _ntp (uid 123) dropped, "
	    "until its servers are named");
	tally_check(net_nat_ntp("up0", NULL, 0) == -1 &&
	    rule_count("ntp-out") == 1, "ntp: no servers: refused, nothing "
	    "written");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_ntp("up0", srv, 2) == 0 &&
	    rule_walk("ntp-out", &s) == 3 && s.uid[1] == NET_NTP_UID &&
	    s.uid[2] == NET_NTP_UID && s.uid[3] == NET_NTP_UID &&
	    s.daddr[1] == srv[0] && s.daddr[2] == srv[1] &&
	    s.proto[1] == 17 && s.dport[1] == 123 && s.dport[2] == 123 &&
	    s.verdict[1] == NF_ACCEPT && s.verdict[2] == NF_ACCEPT &&
	    strcmp(s.oif, "up0") == 0 && s.oif_len == (int)sizeof("up0") &&
	    s.verdict[3] == NF_DROP,
	    "ntp: _ntp's udp to each server's 123 out up0 by its whole name "
	    "accepted, the rest of _ntp dropped");
	memset(&s, 0, sizeof(s));
	tally_check(net_nat_ntp("up0", srv + 1, 1) == 0 &&
	    rule_walk("ntp-out", &s) == 2 && s.daddr[1] == srv[1],
	    "ntp: a new list rewrites the chain whole");
	test_dns();
	test_ct_flush();
	test_bridge();
	test_ct_flush_in();
	test_ct_flush_dns();
	test_ct_flush_lan();
	test_ct_flush_fwd();

done:
	return (tally_done());
}
