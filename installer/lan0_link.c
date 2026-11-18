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
 * swmtool lan0-link -- byol's bridge lan0 follows its NIC's carrier, a
 * runit service of its own (byol_lan0_link, fill.c).  A bridge has
 * carrier while any port has: a VM's open tap keeps lan0's carrier with
 * the cable out, so dhcpcd keeps lan0's lease and its default route,
 * which beats Wi-Fi's, and the box loses its network.  lan0 goes down
 * when its NIC loses carrier and up when the NIC has it again: dhcpcd
 * drops lan0's lease and route, and Wi-Fi's wins.
 *
 * The NIC is lan0's port with lan0's MAC: dhcpcd's conf makes lan0 with
 * the NIC's.  Woken by rtnetlink's link group alone, no timer: synced at
 * the start, and again on each message of lan0, of its NIC, of a port of
 * lan0, on any link gone, or when the socket overran.  No lan0, or no
 * NIC in it: nothing.  No link but lan0 is ever set.  Dead, runit starts
 * it again, and its start syncs.
 *
 * A VM's address, for swmtool vm list, is its MAC's in lan0's neighbour
 * table, which holds a host only once the box has talked to it.  Each
 * lan0 the sync finds (a new one, a new index) gets arp_accept 2: a
 * guest's gratuitous ARP of an address of lan0's subnet -- dhcpcd's
 * announce of its lease, NetworkManager's announce, OpenBSD's kernel's
 * as dhcpleased adds the address -- is then an entry, its MAC and
 * address; one of an address off the subnet is not.  The box sends
 * nothing.  The guest says the address: list's ip is its word, never a
 * thing to trust.  Set once a lan0: the change is lan0's news again.
 */

#include <sys/socket.h>

#include <linux/ip.h>			/* IPV4_DEVCONF_ARP_ACCEPT */
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/net_nl.h"
#include "vm.h"

#ifndef IFF_LOWER_UP
#define IFF_LOWER_UP	0x10000		/* linux/if.h: carrier */
#endif

#define LAN0		"lan0"
#define LAN0_BRIF	"/sys/class/net/" LAN0 "/brif"

static int	lan0_index;		/* lan0 at the last sync; 0: none */
static int	nic_index;		/* its NIC then; 0: none */
static int	conf_index;		/* the lan0 given arp_accept; 0: none */

/* lan0's port with lan0's MAC into nic: 0, or -1 (none). */
static int
lan0_nic(const struct nl_link *br, struct nl_link *nic)
{
	struct dirent	*e;
	DIR		*d;
	int		 rc = -1;

	if ((d = opendir(LAN0_BRIF)) == NULL)
		return (-1);
	while (rc != 0 && (e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		if (nl_link_get(e->d_name, 0, nic) == 0 &&
		    nic->master == br->index &&
		    memcmp(nic->own, br->own, NL_LINK_MAC) == 0)
			rc = 0;
	}
	(void)closedir(d);
	return (rc);
}

/* lan0 up when its NIC has carrier, down when not; rq sets it. */
static void
lan0_sync(int rq)
{
	struct nl_link	br, nic;
	int		up;

	lan0_index = nic_index = 0;
	if (nl_link_get(LAN0, 0, &br) != 0)
		return;
	lan0_index = br.index;
	if (br.index != conf_index) {
		conf_index = br.index;
		if (nl_link_inet_conf(rq, br.index, IPV4_DEVCONF_ARP_ACCEPT,
		    2) != 0)
			warn(LAN0 " arp_accept");
	}
	if (lan0_nic(&br, &nic) != 0)
		return;
	nic_index = nic.index;
	up = (nic.flags & IFF_LOWER_UP) != 0;
	if (up == ((br.flags & IFF_UP) != 0))
		return;
	if (nl_link_up(rq, br.index, up) != 0)
		warn(LAN0 " %s", up ? "up" : "down");
	else
		printf(LAN0 ": %s, %s %s\n", up ? "up" : "down", nic.name,
		    up ? "carrier" : "no carrier");
	(void)fflush(stdout);
}

/* A link message h: one of lan0's, its NIC's or a port's?  1, or 0. */
static int
lan0_news(const struct nlmsghdr *h)
{
	struct nl_link	l;

	if (h->nlmsg_type == RTM_DELLINK)
		return (1);
	if (nl_link_parse(h, &l) != 0)
		return (0);
	return (strcmp(l.name, LAN0) == 0 || l.index == lan0_index ||
	    l.index == nic_index || (lan0_index != 0 &&
	    l.master == lan0_index));
}

int
cmd_lan0_link(int argc, char **argv)
{
	static uint8_t		 buf[32768];
	struct sockaddr_nl	 sa;
	struct pollfd		 pfd;
	struct nlmsghdr		*h;
	ssize_t			 n;
	int			 ev, rq, len, again;

	(void)argv;
	if (argc != 1) {
		fprintf(stderr, "usage: swmtool lan0-link\n");
		return (2);
	}
	if ((ev = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1 || (rq = socket(AF_NETLINK, SOCK_RAW |
	    SOCK_CLOEXEC, NETLINK_ROUTE)) == -1)
		err(1, "rtnetlink");
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_LINK;
	if (bind(ev, (struct sockaddr *)&sa, sizeof(sa)) != 0)
		err(1, "rtnetlink link group");
	/* Joined first: no change between the sync and the first read. */
	lan0_sync(rq);
	pfd.fd = ev;
	pfd.events = POLLIN;
	for (;;) {
		pfd.revents = 0;
		if (poll(&pfd, 1, -1) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		again = 0;
		while ((n = recv(ev, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
			len = (int)n;
			for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
			    h = NLMSG_NEXT(h, len))
				if (lan0_news(h))
					again = 1;
		}
		if (n == -1 && errno == ENOBUFS)
			again = 1;	/* overran: what changed is lost */
		else if (n == 0 || (errno != EAGAIN && errno != EINTR))
			err(1, "rtnetlink recv");
		if (again)
			lan0_sync(rq);
	}
}
