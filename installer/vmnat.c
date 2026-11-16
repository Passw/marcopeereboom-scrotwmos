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
 * swmtool vmnat -- byol's NAT bridge for its headless VMs, VMNAT_BR
 * (vm.h), the runit service of its own (byol_vmnat, fill.c): the bridge
 * made when missing, its MAC 02:00 and the gateway's address; IPv6 off
 * on it; VMNAT_GW/VMNAT_BITS its address; up; IPv4 forwarding on; then
 * the rules, net_nat_bridge's: the subnet masqueraded out any other
 * device, nothing from outside opening a flow in, no IPv6 through it.
 * Every step sets what it sets whatever was there, so a run again is a
 * no-op.  A failure is said, and the run ends VMNAT_RETRY_S on: runit
 * runs it again.
 *
 * Then it watches, no timer: nftables' change group, joined before the
 * first lay, wakes it on each deletion -- nft flush ruleset, Void's
 * nftables service's finish at each stop and restart, a lost event
 * (ENOBUFS) as one.  It counts its rules, each chain's, once; not all
 * there, they are laid again, the flows opened in from outside meanwhile
 * flushed, and said (vmnat_heal).  Its own lay's flushes wake it too and
 * find the rules there.  A heal that fails ends the run as a lay's does,
 * VMNAT_RETRY_S on.  No DHCP: swmtool vm create picks each
 * guest's address and seeds it.  qemu-bridge-helper puts a VM's tap in
 * it (/etc/qemu/bridge.conf allows it, swmtool fill byol-vmnat).
 */

#include <sys/socket.h>
#include <sys/stat.h>

#include <linux/netlink.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "vm.h"

#define VMNAT_SYS	"/sys/class/net/" VMNAT_BR "/bridge"
#define VMNAT_RETRY_S	60	/* a failed lay, the run ended this late */

/* The bridge, its address, forwarding and the rules (above).  0, -1 said. */
static int
vmnat_lay(void)
{
	struct nl_link	l;
	struct stat	sb;
	uint8_t		mac[NL_LINK_MAC] = { 0x02, 0x00,
	    (VMNAT_GW >> 24) & 0xff, (VMNAT_GW >> 16) & 0xff,
	    (VMNAT_GW >> 8) & 0xff, VMNAT_GW & 0xff };
	int		rq, rc = -1;

	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		return (-1);
	}
	if (nl_link_get(VMNAT_BR, 0, &l) != 0 &&
	    (nl_link_bridge(rq, VMNAT_BR, mac) != 0 ||
	    nl_link_get(VMNAT_BR, 0, &l) != 0))
		warn("%s: not made", VMNAT_BR);
	else if (stat(VMNAT_SYS, &sb) != 0)
		warnx("%s: not a bridge", VMNAT_BR);
	else if (net_if_sysctl("ipv6", VMNAT_BR, "disable_ipv6", "1\n",
	    1) != 0)
		warn("%s: IPv6 not off", VMNAT_BR);
	else if (nl_addr_set(rq, l.index, VMNAT_GW, VMNAT_BITS) != 0)
		warn("%s: no address", VMNAT_BR);
	else if (nl_link_up(rq, l.index, 1) != 0)
		warn("%s: not up", VMNAT_BR);
	else if (net_ip_forward(1) != 0)
		warn("IPv4 forwarding not on");
	else if (net_nat_bridge(VMNAT_BR, VMNAT_NET, VMNAT_MASK) != 0)
		warn("%s: NAT rules not laid", VMNAT_BR);
	else
		rc = 0;
	(void)close(rq);
	return (rc);
}

/* A message of nftables' group a deletion: a table, chain or rule gone. */
static int
nft_del(const struct nlmsghdr *h)
{
	int	t;

	if ((h->nlmsg_type >> 8) != NFNL_SUBSYS_NFTABLES)
		return (0);
	t = h->nlmsg_type & 0xff;
	return (t == NFT_MSG_DELTABLE || t == NFT_MSG_DELCHAIN ||
	    t == NFT_MSG_DELRULE || t == NFT_MSG_DESTROYTABLE ||
	    t == NFT_MSG_DESTROYCHAIN || t == NFT_MSG_DESTROYRULE);
}

/*
 * nftables' change group, joined: its fd, or -1 said.  Joined before the
 * first lay, so no flush after it goes unheard.
 */
static int
nft_watch(void)
{
	struct sockaddr_nl	sa;
	int			fd, g = NFNLGRP_NFTABLES;

	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1 ||
	    bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &g,
	    sizeof(g)) != 0) {
		warn("nftables' events");
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The conntrack entries opened from outside into the subnet while the
 * rules were gone, flushed: the drop holds a new flow only.  0, -1 said.
 */
static int
vmnat_ct(void)
{
	if (net_nat_ct_flush_in(VMNAT_NET, VMNAT_MASK) >= 0)
		return (0);
	warn("%s: flows in not flushed", VMNAT_BR);
	return (-1);
}

/*
 * After a deletion heard, or events lost: the rules looked for once, and
 * laid again when not all there.  Our own lay's flushes are events too,
 * and find the rules there.  Said the first time, then at the 2nd, 4th,
 * 8th ... time with the count: Void's nftables on with no conf flushes
 * the ruleset each second, and the log is not to fill.  0; -1 said when
 * the rules are not read or not laid, or the flows in not flushed.
 */
static int
vmnat_heal(void)
{
	static unsigned long	laid;
	int			r;

	if ((r = net_nat_bridge_laid()) < 0) {
		warn("%s: rules not read", VMNAT_BR);
		return (-1);
	}
	if (r == 1)
		return (0);
	if (net_nat_bridge(VMNAT_BR, VMNAT_NET, VMNAT_MASK) != 0) {
		warn("%s: NAT rules not laid again", VMNAT_BR);
		return (-1);
	}
	if (vmnat_ct() != 0)
		return (-1);
	if (++laid == 1)
		printf("%s: rules flushed, laid again\n", VMNAT_BR);
	else if ((laid & (laid - 1)) == 0)
		printf("%s: rules flushed, laid again: %lu times\n",
		    VMNAT_BR, laid);
	(void)fflush(stdout);
	return (0);
}

int
cmd_vmnat(int argc, char **argv)
{
	static uint8_t		 buf[65536];
	struct pollfd		 pfd;
	struct nlmsghdr		*h;
	ssize_t			 n;
	int			 fd, len, del;

	(void)argv;
	if (argc != 1) {
		fprintf(stderr, "usage: swmtool vmnat\n");
		return (2);
	}
	if ((fd = nft_watch()) < 0 || vmnat_lay() != 0 || vmnat_ct() != 0) {
		(void)sleep(VMNAT_RETRY_S);
		return (1);
	}
	printf("%s: %u.%u.%u.%u/%d, NAT\n", VMNAT_BR, VMNAT_GW >> 24,
	    (VMNAT_GW >> 16) & 0xff, (VMNAT_GW >> 8) & 0xff, VMNAT_GW & 0xff,
	    VMNAT_BITS);
	(void)fflush(stdout);
	pfd.fd = fd;
	pfd.events = POLLIN;
	for (;;) {
		pfd.revents = 0;
		if (poll(&pfd, 1, -1) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		del = 0;
		while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
			len = (int)n;
			for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
			    h = NLMSG_NEXT(h, len))
				del |= nft_del(h);
		}
		if (n == -1 && errno == ENOBUFS)
			del = 1;	/* overran: what changed is lost */
		else if (n == 0)
			errx(1, "nftables' events: closed");
		else if (errno != EAGAIN && errno != EINTR)
			err(1, "nftables' events");
		/* Not healed: the run ends VMNAT_RETRY_S on, runit's again. */
		if (del && vmnat_heal() != 0) {
			(void)sleep(VMNAT_RETRY_S);
			return (1);
		}
	}
}
