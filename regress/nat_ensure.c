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
 * nat_ensure <ports> -- the session NAT's ruleset (net_nat_ensure) for
 * the clients whose links begin with ports, no uplink, as a byol
 * monitor lays it: test_byol_vmnat's client beside vmnat0.
 *
 * nat_ensure -d -- the table swm-nat gone, ip and ip6, with every chain
 * of it: a flush as nft's or Void's nftables service's finish would make
 * it, on a box with no nft.  A family with no such table is skipped.
 *
 * nat_ensure -b <chain> -- the ip table swm-nat with chain a filter
 * chain at output: a chain of vmnat's (bridge-in, input's) taken by
 * another hook, so vmnat's lay of it fails, as a host's own ruleset in
 * its way would make it.
 *
 * nat_ensure -t add|del nfs|smb <IP> -- a place's address in (or out of)
 * ttvm's set of its kind, as ttd puts its place there for a job
 * (net_nat_tt_place).
 *
 * Root, in the test's own net namespace.
 */

#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"

#include <sys/socket.h>

#include <arpa/inet.h>			/* inet_pton */
#include <netinet/in.h>			/* htons */
#include <linux/netfilter.h>		/* NFPROTO_IPV4, _IPV6 */
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netlink.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* One nfnetlink header into b: type, flags, family, res_id. */
static void
nf_msg(struct nlbuf *b, uint16_t type, uint16_t flags, uint8_t family,
    uint16_t res_id)
{
	struct nfgenmsg	nfg;

	memset(&nfg, 0, sizeof(nfg));
	nfg.nfgen_family = family;
	nfg.version = NFNETLINK_V0;
	nfg.res_id = htons(res_id);
	nl_msg(b, type, flags, 1, &nfg, sizeof(nfg));
}

/*
 * The ip table swm-nat and chain in it, a filter chain at output, one
 * batch.  0, or -1.
 */
static int
chain_block(const char *chain)
{
	struct nlbuf	b;
	size_t		hook;
	int		fd, rv;

	memset(&b, 0, sizeof(b));
	nf_msg(&b, NFNL_MSG_BATCH_BEGIN, NLM_F_REQUEST, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);
	nf_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWTABLE,
	    NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK, NFPROTO_IPV4, 0);
	nl_attr_str(&b, NFTA_TABLE_NAME, "swm-nat");
	nl_msg_end(&b);
	nf_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_NEWCHAIN,
	    NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK, NFPROTO_IPV4, 0);
	nl_attr_str(&b, NFTA_CHAIN_TABLE, "swm-nat");
	nl_attr_str(&b, NFTA_CHAIN_NAME, chain);
	hook = nl_nest(&b, NFTA_CHAIN_HOOK);
	nl_attr_be32(&b, NFTA_HOOK_HOOKNUM, NF_INET_LOCAL_OUT);
	nl_attr_be32(&b, NFTA_HOOK_PRIORITY, 0);
	nl_nest_end(&b, hook);
	nl_attr_str(&b, NFTA_CHAIN_TYPE, "filter");
	nl_msg_end(&b);
	nf_msg(&b, NFNL_MSG_BATCH_END, NLM_F_REQUEST, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1)
		return (-1);
	rv = nl_talk(fd, &b, 2);
	(void)close(fd);
	return (rv);
}

/* family's swm-nat table deleted, in a batch of its own.  0, or -1. */
static int
table_del(uint8_t family)
{
	struct nlbuf	b;
	int		fd, rv;

	memset(&b, 0, sizeof(b));
	nf_msg(&b, NFNL_MSG_BATCH_BEGIN, NLM_F_REQUEST, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);
	nf_msg(&b, (NFNL_SUBSYS_NFTABLES << 8) | NFT_MSG_DELTABLE,
	    NLM_F_REQUEST | NLM_F_ACK, family, 0);
	nl_attr_str(&b, NFTA_TABLE_NAME, "swm-nat");
	nl_msg_end(&b);
	nf_msg(&b, NFNL_MSG_BATCH_END, NLM_F_REQUEST, AF_UNSPEC,
	    NFNL_SUBSYS_NFTABLES);
	nl_msg_end(&b);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1)
		return (-1);
	rv = nl_talk(fd, &b, 1);
	(void)close(fd);
	return (rv == 0 || errno == ENOENT ? 0 : -1);
}

int
main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "-d") == 0) {
		if (table_del(NFPROTO_IPV4) != 0 ||
		    table_del(NFPROTO_IPV6) != 0 ||
		    table_del(NFPROTO_BRIDGE) != 0) {
			perror("swm-nat");
			return (1);
		}
		return (0);
	}
	if (argc == 3 && strcmp(argv[1], "-b") == 0) {
		if (chain_block(argv[2]) != 0) {
			perror(argv[2]);
			return (1);
		}
		return (0);
	}
	if (argc == 5 && strcmp(argv[1], "-t") == 0) {
		struct in_addr	a;

		if ((strcmp(argv[2], "add") != 0 &&
		    strcmp(argv[2], "del") != 0) ||
		    (strcmp(argv[3], "nfs") != 0 &&
		    strcmp(argv[3], "smb") != 0) ||
		    inet_pton(AF_INET, argv[4], &a) != 1) {
			fprintf(stderr, "nat_ensure -t add|del nfs|smb <IP>\n");
			return (2);
		}
		if (net_nat_tt_place(ntohl(a.s_addr),
		    strcmp(argv[3], "smb") == 0,
		    strcmp(argv[2], "add") == 0) != 0) {
			perror("ttvm's set");
			return (1);
		}
		return (0);
	}
	if (argc == 2 && strcmp(argv[1], "-l") == 0) {
		printf("%d\n", net_nat_pin_live());
		return (0);
	}
	if (argc != 2) {
		fprintf(stderr, "usage: nat_ensure <ports> | -d | -l | "
		    "-b <chain> | -t add|del nfs|smb <IP>\n");
		return (2);
	}
	if (net_nat_ensure(argv[1], NULL) != 0) {
		perror("net_nat_ensure");
		return (1);
	}
	return (0);
}
