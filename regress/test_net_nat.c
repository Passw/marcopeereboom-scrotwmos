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
 * the kernel refuses the transaction.
 */

#define _GNU_SOURCE	/* unshare(2), CLONE_NEWNET */

#include "lib/libsession/net_nat.h"

#include <sys/socket.h>

#include <netinet/in.h>
#include <linux/netlink.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>

#include <poll.h>
#include <sched.h>
#include <stdio.h>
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

int
main(void)
{
	if (geteuid() != 0) {
		CHECK(net_nat_ensure() == -1,
		    "ensure: without CAP_NET_ADMIN the kernel refuses it");
		fprintf(stderr, "  note: not root; live rule not run\n");
		goto done;
	}

	if (unshare(CLONE_NEWNET) != 0) {
		fprintf(stderr, "  note: no netns; live rule not run\n");
		goto done;
	}

	CHECK(!table_present(), "ensure: the table does not exist beforehand");
	CHECK(net_nat_ensure() == 0, "ensure: the ruleset is committed");
	CHECK(table_present(), "ensure: the table is present afterwards");
	CHECK(rule_count("postrouting") == 1,
	    "ensure: one masquerade rule in postrouting");
	CHECK(rule_count("input") == 1,
	    "ensure: the input chain drops guest -> host");
	CHECK(rule_count("forward") == 6,
	    "ensure: six isolation drops in the forward chain");
	CHECK(net_nat_ensure() == 0, "ensure: a second call is idempotent");
	CHECK(rule_count("postrouting") == 1 && rule_count("input") == 1 &&
	    rule_count("forward") == 6,
	    "ensure: idempotent -- still one masq, one input, six forward");

done:
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
