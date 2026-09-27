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
 * (net_nat_ct_flush); no ctnetlink is a skip, which FAIL_ON_SKIP=1 makes
 * the failure.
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
#include <sys/utsname.h>

#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures;
static int	tests;
static int	skips;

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

/*
 * Count the rules in table ip swm-nat chain `chain` by dumping them:
 * a GETRULE dump returns one NEWRULE message per rule, then NLMSG_DONE.
 * -1 on any error.
 */
static int
rule_count(const char *chain)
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
			    ((NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWRULE))
				count++;
		}
	}
	(void)close(fd);
	return (count);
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
 * tag's address is its plan's.  No ctnetlink here: a skip, which
 * FAIL_ON_SKIP=1 makes the failure.
 */
static void
test_ct_flush(void)
{
	struct net_tap	t2, t3;
	struct utsname	u;

	(void)net_tap_plan(2, &t2);
	(void)net_tap_plan(3, &t3);
	if (uname(&u) == 0)
		fprintf(stderr, "  note: the kernel is %s\n", u.release);
	if (ct_msg(IPCTNL_MSG_CT_NEW, t2.guest_addr) != 0 ||
	    ct_msg(IPCTNL_MSG_CT_NEW, t3.guest_addr) != 0) {
		fprintf(stderr, "  skip: no ctnetlink here (%s); the flush "
		    "not run\n", strerror(errno));
		skips++;
		return;
	}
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
	const char	*strict = getenv("FAIL_ON_SKIP");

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
	CHECK(rule_count("postrouting") == 1,
	    "ensure: one masquerade rule in postrouting");
	CHECK(rule_count("input") == 1,
	    "ensure: the input chain drops client -> router");
	CHECK(rule_count("forward") == 8,
	    "ensure: eight isolation drops in the forward chain");
	CHECK(net_nat_ensure("tr0.", "up0") == 0,
	    "ensure: a second call, the net VM's ports and uplink, commits");
	CHECK(rule_count("postrouting") == 1 && rule_count("input") == 1 &&
	    rule_count("forward") == 8,
	    "ensure: idempotent -- still one masq, one input, eight forward");
	test_ct_flush();

done:
	fprintf(stderr, "--- %d/%d passed, %d skipped ---\n",
	    tests - failures, tests, skips);
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (failures != 0);
}
