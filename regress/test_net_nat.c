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
 * table is really present.  Unprivileged, the one thing proven is that
 * the kernel refuses the transaction.  As root it also makes conntrack
 * entries of two tags' addresses and flushes one by its tag
 * (net_nat_ct_flush); a kernel with no ctnetlink fails those rows.
 */

#define _GNU_SOURCE	/* unshare(2), CLONE_NEWNET */

#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"

#include <sys/socket.h>

#include <netinet/in.h>
#include <linux/netlink.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <linux/netfilter/nf_nat.h>

#include <errno.h>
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
#define SEEN_RULES	16
struct seen {
	char		first[SEEN_RULES + 1][16];
	int		ct[SEEN_RULES + 1];
	int		masq;
	uint32_t	masq_flags;
	int		oif_next;	/* the last meta loaded OIFNAME */
	char		oif[16];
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
	if (strcmp(name, "meta") == 0) {
		s->oif_next = nla_be32(data, NFTA_META_KEY) == NFT_META_OIFNAME;
		return;
	}
	if (strcmp(name, "cmp") == 0 && s->oif_next && data != NULL &&
	    (d = nla_find(NLA_DATA(data), NLA_LEN(data), NFTA_CMP_DATA)) !=
	    NULL && (v = nla_find(NLA_DATA(d), NLA_LEN(d), NFTA_DATA_VALUE)) !=
	    NULL && NLA_LEN(v) < (int)sizeof(s->oif))
		memcpy(s->oif, NLA_DATA(v), (size_t)NLA_LEN(v));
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

/* --- the conntrack flush (net_nat_ct_flush, 3b) ------------------------- */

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
 * One conntrack message about a UDP flow from src (host order) to
 * 198.51.100.1:9: IPCTNL_MSG_CT_NEW makes it, _GET asks for it.  0 when
 * the kernel acked it (made, or there), -1 with errno otherwise.
 */
static int
ct_msg(uint16_t op, uint32_t src)
{
	struct nlbuf	b;
	struct nfgenmsg	nfg;
	uint32_t	s = htonl(src), d = htonl(0xc6336401), tmo = htonl(60);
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
	ct_tuple(&b, CTA_TUPLE_ORIG, s, d, htons(4000), htons(9));
	if (op == IPCTNL_MSG_CT_NEW) {
		ct_tuple(&b, CTA_TUPLE_REPLY, d, s, htons(9), htons(4000));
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
	CHECK(ct_msg(IPCTNL_MSG_CT_NEW, t2.guest_addr) == 0 &&
	    ct_msg(IPCTNL_MSG_CT_NEW, t3.guest_addr) == 0,
	    "flush: the two entries made");
	CHECK(ct_msg(IPCTNL_MSG_CT_GET, t2.guest_addr) == 0 &&
	    ct_msg(IPCTNL_MSG_CT_GET, t3.guest_addr) == 0,
	    "flush: an entry from tag 2's address and one from tag 3's");
	CHECK(net_nat_ct_flush(3) == 0, "flush: tag 3 flushed");
	CHECK(ct_msg(IPCTNL_MSG_CT_GET, t3.guest_addr) == -1 &&
	    errno == ENOENT, "flush: tag 3's entry is gone");
	CHECK(ct_msg(IPCTNL_MSG_CT_GET, t2.guest_addr) == 0,
	    "flush: tag 2's entry is kept -- by source, not the whole table");
	CHECK(net_nat_ct_flush(0) == -1 && errno == EINVAL,
	    "flush: tag 0 is no tag");
}

int
main(void)
{
	struct seen	 s;

	if (geteuid() != 0) {
		CHECK(net_nat_ensure(NET_TAP_PREFIX, NULL) == -1,
		    "ensure: without CAP_NET_ADMIN the kernel refuses it");
		fprintf(stderr, "  note: not root; live rule not run\n");
		goto done;
	}

	if (unshare(CLONE_NEWNET) != 0) {
		fprintf(stderr, "  note: no netns; live rule not run\n");
		goto done;
	}

	CHECK(!table_present(), "ensure: the table does not exist beforehand");
	CHECK(net_nat_ensure(NET_TAP_PREFIX, NULL) == 0,
	    "ensure: the ruleset is committed");
	CHECK(table_present(), "ensure: the table is present afterwards");
	memset(&s, 0, sizeof(s));
	CHECK(rule_walk("postrouting", &s) == 1 && s.masq &&
	    s.masq_flags == NF_NAT_RANGE_PROTO_RANDOM_FULLY && s.oif[0] == '\0',
	    "ensure: one masquerade, its ports at random, out any device");
	CHECK(rule_count("input") == 1,
	    "ensure: the input chain drops client -> router");
	memset(&s, 0, sizeof(s));
	CHECK(rule_walk("forward", &s) == 9 && s.ct[1] && !s.ct[2] &&
	    strcmp(s.first[9], "payload") == 0,
	    "ensure: nine forward drops, in the order written: invalid first");
	CHECK(net_nat_ensure("tr0.", "up0") == 0,
	    "ensure: a second call, the net VM's ports and uplink, commits");
	memset(&s, 0, sizeof(s));
	CHECK(rule_walk("postrouting", &s) == 1 && s.masq &&
	    s.masq_flags == NF_NAT_RANGE_PROTO_RANDOM_FULLY &&
	    strcmp(s.oif, "up0") == 0,
	    "ensure: with an uplink, the masquerade goes out it alone");
	memset(&s, 0, sizeof(s));
	CHECK(rule_count("input") == 1 && rule_walk("forward", &s) == 10 &&
	    s.ct[1] && strcmp(s.first[9], "meta") == 0 &&
	    strcmp(s.first[10], "payload") == 0,
	    "ensure: idempotent -- one input; ten forward, the uplink pin");
	test_ct_flush();

done:
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
