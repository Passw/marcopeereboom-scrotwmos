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

#ifndef _NET_UPLINK_H_
#define _NET_UPLINK_H_

/*
 * net_uplink -- the net VM's uplink (doc/open-questions.html #open-netvm,
 * -L): a link of the host, taken from dom0's netns into one of its own,
 * and a raw packet socket on it, which the trunk's VMM serves as the net
 * VM's second device (swm-vmm -L).
 *
 * The move is the boundary.  A packet socket sends to whatever link an
 * address names in its netns, and seccomp cannot read sendmsg's address,
 * so in dom0's netns a net VM that escaped its VMM could write frames
 * onto every tap and lo; and dom0's stack, weak host and forwarding for
 * the nat guests, would answer the LAN for their gateways.  In a netns
 * of its own, with lo down, the socket reaches the link alone and dom0's
 * stack never sees an uplink frame.  The netns lives as long as a socket
 * in it: the monitor's copy.  When the last goes, a NIC returns to the
 * host's netns and a veth is destroyed.
 */

#include <sys/types.h>

#include <linux/if_ether.h>		/* ETH_FRAME_LEN, ETH_DATA_LEN */
#include <stddef.h>

/*
 * The most a frame the socket passes may be: an untagged frame at MTU
 * 1500.  The link is set to MTU 1500; the socket's filter drops a longer
 * frame, should its MTU be raised.
 */
#define NET_UPLINK_FRAME_MAX	ETH_FRAME_LEN
#define NET_UPLINK_MTU		ETH_DATA_LEN

/* How long the monitor waits for the child that makes the socket. */
#define NET_UPLINK_WAIT_MS	10000

/*
 * Whether ifname, in the caller's netns, may be the uplink: a name; a
 * link; no bridge or bond port (a master); not a tun or tap; a wired NIC
 * (net_if_wired: Ethernet, a device behind it, not wireless) or a veth;
 * down -- a link in use is up; and no address, IPv4 or IPv6.  A veth's
 * peer stays where it was: where the peer is and who holds it are the
 * operator's to set up.  0, or -1 with why (a phrase) in why[len].
 */
int	net_uplink_check(const char *ifname, char *why, size_t len);

/*
 * Whether the monitor may take the uplink its config names: never beside
 * dom0's own DHCP, which would split one link; never without a trunk to
 * serve it; as PID 1 from the endorsed config; off PID 1 only from a
 * config file the operator's tree may be trusted with
 * (session_tree_file_ok), and the very file that was read -- its device
 * and inode then, stat'ed after the check -- since root takes the link it
 * names off the host.  0, or -1 with why.
 */
struct net_uplink_from {
	const char	*conf;		/* the config it was read from */
	dev_t		 dev;		/* that file, as it was read */
	ino_t		 ino;
	uid_t		 operator;	/* the tree's owner */
	int		 pid1;		/* the appliance */
	int		 dhcp;		/* dom0's own DHCP is on */
	int		 trunk;		/* there is a trunk to serve it */
};
int	net_uplink_allowed(const struct net_uplink_from *f, char *why,
	    size_t len);

/*
 * Whether the uplink's socket is still bound to its link: a link that
 * went away (a NIC unplugged, a veth deleted) unbinds it for good, and a
 * link that comes back does so in dom0's netns.  1 or 0.
 */
int	net_uplink_bound(int fd);

/*
 * The carrier of the link the uplink's socket is bound to: its
 * IFF_RUNNING, asked through the socket itself, so in the uplink's netns
 * (SIOCGIFNAME for its index, then SIOCGIFFLAGS).  1 or 0; -1 when the
 * socket is bound to no link, or the link is gone.
 */
int	net_uplink_running(int fd);

/*
 * Check ifname (net_uplink_check), then make the uplink, in a child of
 * the caller, which must be root in dom0's netns: the child opens a
 * netlink socket, closes every other descriptor but its answer's, enters
 * a netns of its own and moves the link into it (RTM_NEWLINK,
 * IFLA_NET_NS_FD); there, with lo left down, it turns IPv6 off on the
 * link, turns GRO and LRO off and reads them back, sets MTU 1500, brings
 * it up, and opens socket(AF_PACKET, SOCK_RAW, 0): a filter, locked, that
 * passes only frames to this host, broadcast or multicast, untagged, and
 * no longer than NET_UPLINK_FRAME_MAX; PACKET_IGNORE_OUTGOING, so a frame
 * it sends is not copied back to it; then the bind to the link, every
 * protocol.  The socket comes back by SCM_RIGHTS,
 * close-on-exec.  The child is reaped within NET_UPLINK_WAIT_MS, or
 * killed and reaped.  The socket, or -1 with why.
 */
int	net_uplink_open(const char *ifname, char *why, size_t len);

#endif
