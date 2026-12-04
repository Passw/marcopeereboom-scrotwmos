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

#ifndef _NET_AGENT_H_
#define _NET_AGENT_H_

/*
 * net_agent -- the net VM's agent, one bus message at a time
 * (bus_msg.h's receiver rules).  The compositor relays the monitor's port
 * plan; the agent asks PID 1 to bring a port up on its ADD and down on its
 * DEL, and answers every DEL with a DROPPED once nothing keyed on the tag
 * remains.  It keeps no other state: a fresh net VM holds nothing, and the
 * plan is replayed to it.  It touches no device: PID 1 does the port's
 * ioctls.
 */

#include <sys/types.h>

#include <net/if.h>			/* IFNAMSIZ */
#include <stdint.h>

#include "lib/libbus/bus_msg.h"
#include "lib/libsession/vfio_place.h"	/* VFIO_FN_MAX */

struct net_agent {
	const char	*lower;		/* the trunk's device, "eth0": its log */
	uint8_t		 held[BUS_NET_STATS_HELD];	/* bit tag - 1: a port
							 * it has up */
	uint64_t	 peer_minor;	/* the compositor's bus minor */
	void		(*say)(const char *line);	/* the log */
	int		 pid1;		/* PID 1's end for a port's ADD and DEL */
	int		 uplink;	/* PID 1's uplink end */
	int		 card;		/* a Wi-Fi card: a JOIN and a mode go */
};

/*
 * A record between PID 1 and the agent, on their uplink socket: up, the
 * supplicant's SCAN and LINK, the uplink's UPLINK and the counters'
 * STATS, to be sent on the
 * bus; down, a JOIN, an UPLINK_MODE and dev.vm's NET_DEVVM_LINK as the
 * compositor sent them.
 * type the bus's BUS_MSG_NET_*, the payload its own.
 */
struct net_agent_rec {
	uint64_t	type;
	union {
		struct bus_net_wifi_scan	scan;
		struct bus_net_wifi_link	link;
		struct bus_net_wifi_join	join;
		struct bus_net_uplink		uplink;
		struct bus_net_uplink_mode	mode;
		struct bus_net_stats		stats;
		struct bus_dev_link		devvm;
	} u;
};

/*
 * A record of n bytes from PID 1 on the uplink socket: a SCAN or a LINK
 * the bus takes, for a compositor at BUS_MINOR_NET_WIFI or more, an
 * UPLINK, at BUS_MINOR_NET_UPLINK or more, or a STATS, at
 * BUS_MINOR_NET_STATS or more, into *out.  Anything else is said and
 * dropped; a STATS to an older compositor is dropped unsaid.  1 when
 * *out is to be sent, 0 when nothing is, -1 when the socket failed.
 */
int	net_agent_rec(struct net_agent *a, const void *buf, ssize_t n,
	    struct bus_msg *out);

/*
 * A port asked of PID 1 on the agent's socket: a record of three
 * uint32_t, { op, tag, reach }, then one byte back, 0 when it is done.
 * No op is 0.  reach is an ADD's BUS_NET_REACH_*, a DEL's 0.
 */
#define NET_AGENT_ADD	1
#define NET_AGENT_DEL	2

/*
 * One message from the compositor.  NET_PORT_ADD: refused and said --
 * a tag past the switch's ports, held, or an address not the tag's
 * plan (net_port_add_valid) -- or the port asked up of PID 1.
 * NET_PORT_DEL: the port asked down of PID 1, held or not -- its device
 * and its conntrack gone -- and a NET_PORT_DROPPED put in *reply for a
 * peer at minor 2 or more.  NET_WIFI_JOIN: one the bus takes, to PID 1's
 * Wi-Fi socket; with no card, said and dropped.  Any other type: said
 * and dropped.
 * Returns 1 when *reply is to be sent, 0 when nothing is, and -1 when
 * PID 1 did not say a port up or down -- a write or read that fails or
 * comes up short, EOF, or a byte not 0: the net VM stops, as a port half
 * made or half gone is not served on, and no DROPPED goes out.
 */
int	net_agent_msg(struct net_agent *a, const struct bus_msg *in,
	    struct bus_msg *reply);

/*
 * PID 1's side of a port: one record from the agent's socket on fd,
 * taken without a wait -- a record of another length, an op not ADD or
 * DEL, a tag past the switch's ports, or a reach not the op's is the
 * agent's failure.  ADD: the tag's reach set by reach (net_nat_reach;
 * NULL with no router, no uplink: it reaches nothing past its gateway),
 * then net_port_up on lower, the trunk PID 1 found, with the tag's plan.
 * DEL: net_port_down, ENODEV too -- a tag never up has no device --
 * then the tag flushed by flush (net_nat_ct_flush) all the same.  The
 * device, the address and the conntrack are PID 1's, never the agent's
 * word.  Then one byte, 0, sent without a wait: an agent that reads no
 * answer cannot hold PID 1.  1 with *op and *tag when it did one; 0 when
 * there was nothing to read, or EOF (the agent's reap says that); -1
 * with errno for a bad record, a port not up or down, a failed flush or
 * an answer not sent, and no answer goes.
 */
int	net_agent_port_serve(int fd, int s, const char *lower,
	    int (*flush)(uint32_t), int (*reach)(uint32_t, uint32_t),
	    uint32_t *op, uint32_t *tag);

/*
 * A record from the time socket (swm-ntp's, n bytes of buf as read):
 * a struct bus_net_time that bus_msg_validate_net_time takes, put in
 * *out as the NET_TIME to send, for a compositor at minor 3 or more.  1
 * when *out is to be sent; 0 when nothing is -- a record of another
 * length or op -- n 0 among them, a record of no bytes -- or a
 * compositor before minor 3, said; -1 on a failed read (n < 0 but
 * EINTR), and the net VM stops.  PID 1 holds the other end for the net
 * VM's life: the socket gone is the caller's POLLHUP, never an n.
 */
int	net_agent_time(struct net_agent *a, const void *buf, ssize_t n,
	    struct bus_msg *out);

/*
 * A NIC the net VM was given (net_agent_nics): the device its counters
 * are read from, "" none, and its PCI function, on bus 0: slot << 3 |
 * function (vfio_place.h's VFIO_PLACE_AT).
 */
struct net_nic {
	char		name[IFNAMSIZ];
	uint64_t	at;
};
/*
 * Each network device under sys (class/net) whose device is a PCI
 * function at a place the VMM gives -A's functions (VFIO_PLACE_OK), by
 * its place, into nic: at most max, the lowest.  The trunk's virtio
 * device, on a slot of its own or no PCI function, and a VLAN are none.
 * Read while the net VM has sysfs (net_sys).  How many.
 */
int	net_agent_nics(const char *sys, struct net_nic *nic, int max);

/*
 * The net VM's links, on the socket s (SIOCGIFHWADDR): the trunk's
 * device, known by its MAC, NET_TRUNK_MAC, not by the name the kernel
 * gave in probe order; then every NIC passed in whole, by its name, in
 * ifindex order: a radio is the kernel's "wlan", a wired one any other
 * Ethernet device.  NET_AGENT_LINKS of each at most: the VMM takes no
 * more functions (VFIO_FN_MAX), each NIC one at least.  0 with the
 * trunk named, or -1: no trunk.
 */
#define NET_AGENT_LINKS	VFIO_FN_MAX
struct net_links {
	char	trunk[IFNAMSIZ];
	char	wired[NET_AGENT_LINKS][IFNAMSIZ];
	int	nwired;
	char	radio[NET_AGENT_LINKS][IFNAMSIZ];
	int	nradio;
};
int	net_agent_links(int s, struct net_links *l);

/*
 * The wired NIC of l to carry, read once a tick, cur the one that does
 * now ("" none): cur while its cable has carrier, or its carrier cannot
 * be read (net_dhcp_carrier); else the first of l's wired NICs that has
 * carrier, once cur has had none for NET_AGENT_HOLD ticks in a row
 * (*out, the caller's, 0 at the start): a cable that blips, or a NIC
 * still negotiating, keeps its lease.  With none, cur.  dev.vm's link
 * (NET_UPLINK_DEV), the last of l's, gives way at once to a NIC that
 * has carrier; with devvm_first (F5's), a NIC gives way to it.
 */
#define NET_AGENT_HOLD	5
const char	*net_agent_wired(const struct net_links *l, const char *cur,
		    int *out, int devvm_first);

/*
 * PID 1's counters for F5's network top (BUS_MSG_NET_STATS), asked of
 * rtnetlink (nl_link_get): the net VM keeps no sysfs (net_sys), and a
 * netns's devices are its own.  uplink's own, when it is named and has a
 * device, each port's VLAN on lower that has one (net_port_name),
 * swapped to the session's rx and tx, and each of the nnic NICs in nic,
 * by its name ("": not read here, zeros); ms as given.  A device not
 * there is not held.
 */
void	net_agent_stats(const char *lower, const char *uplink,
	    const struct net_nic *nic, int nnic, uint64_t ms,
	    struct bus_net_stats *s);
/*
 * One link's counters l into *c, rx and tx swapped when swap: 0, or -1
 * when l has no index or no IFLA_STATS64.
 */
struct nl_link;
int	net_agent_count(const struct nl_link *l, int swap,
	    struct bus_net_count *c);

/*
 * The agent's cage, entered once its wire is open and its connection
 * set up: no capability -- none permitted, effective, bounding,
 * inheritable or ambient; no_new_privs -- then a filter that lets through
 * read, write, writev, ppoll (the bus, the time socket and PID 1's
 * socket) and exit, and kills the process on anything else.  What that
 * holds: no ioctl, so no device -- no address, flag or VLAN on the
 * uplink, eth0 or a port; no open, so no sysctl; no socket, so no
 * netlink; no fork, no exec.  A compromised agent still asks PID 1 for
 * any tag's ADD or DEL, each at its plan, and says any DROPPED,
 * NET_TIME, Wi-Fi record or NET_UPLINK the compositor takes: an UPLINK
 * that lies holds a network place's copy back, or starts one that finds
 * no place.  The caller closes what it holds but
 * these first: the cage lets no close through.  0, or -1 with errno and
 * the process as it was or half-caged: the caller exits.
 */
int	net_agent_cage(void);

#endif
