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
 * net_tap -- a routed tap for a VM guest, built by the monitor in the
 * host network namespace before it forks the VMM.  Each guest gets its
 * own /30 out of the shared-address (CGNAT) block 100.64.0.0/10: the
 * host end is address 1, the guest end address 2, and the connected
 * route the address install creates is all the host needs to reach the
 * guest.  The tap is not persistent -- closing the fd removes the
 * interface -- so the only teardown is the close.
 *
 * The VMM never enters this namespace: it is handed the tap fd, which
 * works across the netns boundary, and shuttles frames on it while the
 * host kernel routes and (a later unit) masquerades.  This is only the
 * device end: the tap, its host address, and IP forwarding.  NAT and
 * the config/argv wiring are separate units.
 */

#ifndef _NET_TAP_H_
#define _NET_TAP_H_

#include <net/if.h>		/* IFNAMSIZ */
#include <stdint.h>

#include "lib/libbus/bus_msg.h"	/* BUS_NET_BLOCK */

/*
 * One guest's tap.  Addresses are host byte order; the fd is the tap
 * itself, held open for the life of the guest.
 */
struct net_tap {
	int		fd;			/* the tap, -1 until opened */
	char		ifname[IFNAMSIZ];	/* "swmt<index>" */
	uint32_t	host_addr;		/* host end, /30 addr 1 */
	uint32_t	guest_addr;		/* guest end, /30 addr 2 */
	uint32_t	netmask;		/* 255.255.255.252 */
};

/*
 * The shared-address block the guests carve /30s from: 100.64.0.0/10
 * (RFC 6598), chosen so a guest subnet never collides with the host's
 * own RFC 1918 LAN; a host that is itself behind carrier-grade NAT can
 * already route it, the one place this choice is not free.  Host byte
 * order; htonl() lays it out in packet order at use.  The bus names it,
 * since a port record carries an address from it (bus_msg.h).
 */
#define NET_TAP_BASE		BUS_NET_BLOCK
#define NET_TAP_BLOCK_MASK	(~0U << (32 - BUS_NET_BLOCK_BITS))

/* The most guests the block can address: 2^20 /30s in 100.64.0.0/10. */
#define NET_TAP_MAX_INDEX	(1U << (32 - BUS_NET_BLOCK_BITS - 2))

/*
 * Compute a guest's /30 and interface name from its index.  Pure: no
 * syscalls, fd is set to -1.  -1 when the index is out of range.  The
 * caller owns index allocation: two live guests must not share one, and
 * an index is reusable only once its guest is gone (the tap is dropped).
 * Two domains share the block, apart by construction: a nat guest's
 * index is its session uid (SESSION_UID_FLOOR and up), a switch guest's
 * its port's tag (BUS_NET_TAG_MIN..MAX, below the floor), which the net
 * VM plans too.
 */
int	net_tap_plan(uint32_t index, struct net_tap *nt);

/*
 * Create the planned tap in the current network namespace and bring its
 * host end up at host_addr/30.  On success nt->fd is the open tap.  -1
 * on any failure, having created nothing that outlives the call.
 * Needs CAP_NET_ADMIN.
 */
int	net_tap_open(struct net_tap *nt);

/* Enable IPv4 forwarding on the host.  -1 on failure.  Needs root. */
int	net_tap_forward_on(void);

/* Close the tap, removing the interface.  Idempotent. */
void	net_tap_close(struct net_tap *nt);

/*
 * An ifreq for the named interface, zeroed; the second form also sets
 * an IPv4 address (host byte order) into its address field.  Shared
 * with net_dhcp, which addresses the dom0's NIC the way a tap is.
 */
struct ifreq;
void	net_ifr(struct ifreq *ifr, const char *name);
void	net_ifr_addr(struct ifreq *ifr, const char *name, uint32_t addr);

/*
 * Write "1" to /proc/sys/net/<dir>/conf/<ifname>/<leaf>.  `absent_ok`
 * tolerates a missing leaf (a kernel without IPv6).  -1 on failure.
 */
int	net_if_sysctl1(const char *dir, const char *ifname, const char *leaf,
	    int absent_ok);

#endif
