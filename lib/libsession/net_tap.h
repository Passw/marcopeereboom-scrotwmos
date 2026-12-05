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
 * host kernel routes and masquerades.  This is only the device end:
 * the tap, its host address, and IP forwarding.  NAT and the
 * config/argv wiring are elsewhere.
 *
 * A byol container has no VMM to read a tap: its link is a veth pair,
 * the host end named and addressed as the tap would be, so every rule
 * keyed on the tap's name holds; its peer is moved into the container's
 * netns as eth0.  The pair is no fd's: the monitor deletes it at the
 * session's end, and the next open replaces a pair a killed monitor
 * left unmoved.
 */

#ifndef _NET_TAP_H_
#define _NET_TAP_H_

#include <net/if.h>		/* IFNAMSIZ */
#include <stdint.h>
#include <stdio.h>		/* snprintf: net_tap_vm_name */

#include "lib/libbus/bus_msg.h"	/* BUS_NET_BLOCK */

/*
 * One guest's tap.  Addresses are host byte order; the fd is the tap
 * itself, held open for the life of the guest.
 */
struct net_tap {
	int		fd;			/* the tap, -1 until opened */
	char		ifname[IFNAMSIZ];	/* NET_TAP_PREFIX "<index>" */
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

/*
 * Each index's /30: the host (the gateway) at .1, the guest at .2 -- the
 * one address a client may send from (net_nat.c).
 */
#define NET_TAP_MASK		0xFFFFFFFCU
#define NET_TAP_HOST		1U
#define NET_TAP_GUEST		2U

/*
 * The name every guest tap begins with (NET_TAP_PREFIX "<index>"): dom0's
 * NAT rules key on it (net_nat.h), not on the source address.
 */
#define NET_TAP_PREFIX		"swmt"

/* The most guests the block can address: 2^20 /30s in 100.64.0.0/10. */
#define NET_TAP_MAX_INDEX	(1U << (32 - BUS_NET_BLOCK_BITS - 2))

/*
 * Compute a guest's /30 and interface name from its index.  Pure: no
 * syscalls, fd is set to -1.  -1 when the index is out of range.  The
 * caller owns index allocation: two live guests must not share one, and
 * an index is reusable only once its guest is gone (the tap is dropped).
 * Three domains share the block, apart by construction: a switch
 * guest's index is its port's tag (BUS_NET_TAG_MIN..MAX), which the net
 * VM plans too; a nat disposable's its slot's, from NET_TAP_DISP_BASE
 * (its uid is at the top of the range, past the block); any other nat
 * guest's its session uid (SESSION_UID_FLOOR and up).
 * session_nat_index (session.c) gives a nat guest's.
 */
int	net_tap_plan(uint32_t index, struct net_tap *nt);
#define NET_TAP_DISP_BASE	(BUS_NET_TAG_MAX + 1U)

/*
 * Create the planned tap in the current network namespace and bring its
 * host end up at host_addr/30.  On success nt->fd is the open tap.  -1
 * on any failure, having created nothing that outlives the call.
 * Needs CAP_NET_ADMIN.
 */
int	net_tap_open(struct net_tap *nt);

/*
 * A tap of name made in the current network namespace, down, no
 * address, not persistent, with no owner: no fd but the one returned
 * (close-on-exec) reaches it.  flags, more IFF_* (IFF_VNET_HDR); one of
 * the name there refused (IFF_TUN_EXCL).  The fd, or -1.  Needs
 * CAP_NET_ADMIN.  net_tap_open's, and a byol VM's NIC (swmtool vm run).
 */
int	net_tap_fd(const char *name, short flags);

/*
 * A tap of name made, as root, a port of the bridge br, up, over the
 * rtnetlink socket rq: one of its name left (a tap made persistent by
 * its fd's holder) deleted first.  One not persistent is held open, a
 * running VM's (a VM's tap's name is its MAC's last three bytes: two
 * whose MACs end alike): refused, never deleted under it.  No owner,
 * not persistent: no user but the fd's holder reaches it.  Its fd, kept
 * open across exec (IFF_VNET_HDR), or -1 said.  A byol VM's NIC
 * (swmtool vm run) and ttvm's (ttd).
 */
int	net_tap_bridged(int rq, const char *name, const char *br);

/*
 * A byol VM's tap's name (swmtool vm run, ttd's ttvm): NET_VM_TAP_PREFIX,
 * the last three bytes of its NIC's MAC mac, then the NIC's number nic
 * among the VM's bridge NICs (swmq0a0b0c0), into name (len, IFNAMSIZ).
 */
#define NET_VM_TAP_PREFIX	"swmq"
static inline void
net_tap_vm_name(char *name, size_t len, const uint8_t *mac, int nic)
{
	(void)snprintf(name, len, NET_VM_TAP_PREFIX "%02x%02x%02x%d", mac[3],
	    mac[4], mac[5], nic);
}

/*
 * A port's device name, <lower>.<tag>: the kernel takes VID 0 and names
 * the device lower.tag in a fresh namespace
 * (VLAN_NAME_TYPE_RAW_PLUS_VID_NO_PAD), so the range is checked here.
 * dev.vm's, NET_TAG_UPLINK, is NET_UPLINK_DEV (net_port_up renames it).
 * 0, or -1 with errno (EINVAL, ENAMETOOLONG).
 */
int	net_port_name(char *name, size_t len, const char *lower, uint32_t tag);

/* IPv4 forwarding on (the dom0, nat) or off (the net VM).  -1 on failure. */
int	net_ip_forward(int on);

/* Close the tap, removing the interface.  Idempotent. */
void	net_tap_close(struct net_tap *nt);

/*
 * A byol container's veth: the peer's name in this netns until it is
 * moved, NET_VETH_PREFIX "<index>", never a port's prefix; the pair made
 * with the host end nt->ifname brought up as net_tap_open brings up a
 * tap's, the peer down -- a stale pair of the names, both ends here,
 * replaced; a live one, its peer in another netns, or a tap of the name
 * refused; and the pair deleted, gone already counted as done.  Each 0,
 * or -1 (net_veth_open having made nothing that outlives it).  The last
 * two need CAP_NET_ADMIN.
 */
#define NET_VETH_PREFIX		"swmv"
int	net_veth_peer(const struct net_tap *nt, char *name, size_t len);
/*
 * A veth pair host and peer, both here and down, the peer's MAC peer_mac
 * (NULL: the kernel's), over the rtnetlink socket fd: a stale pair of
 * either name, both ends here, replaced; a live one, or a link of the name
 * that is no veth, refused (EEXIST).  0, or -1.  net_veth_open's, and a
 * byol container's NICs (swmtool ct).
 */
int	net_veth_pair(int fd, const char *host, const char *peer,
	    const uint8_t *peer_mac);
int	net_veth_open(const struct net_tap *nt);
int	net_veth_close(const struct net_tap *nt);

/*
 * An ifreq for the named interface, zeroed; the second form also sets
 * an IPv4 address (host byte order) into its address field.  Shared
 * with net_dhcp, which addresses the dom0's NIC the way a tap is.
 */
struct ifreq;
void	net_ifr(struct ifreq *ifr, const char *name);
void	net_ifr_addr(struct ifreq *ifr, const char *name, uint32_t addr);

/*
 * Write val to /proc/sys/net/<dir>/<rest>; `absent_ok` tolerates a
 * missing leaf.  -1 on failure.
 */
int	net_sysctl(const char *dir, const char *rest, const char *val,
	    int absent_ok);

/*
 * Write val ("1\n") to /proc/sys/net/<dir>/conf/<ifname>/<leaf>.
 * `absent_ok` tolerates a missing leaf (a kernel without IPv6).  -1 on
 * failure.
 */
int	net_if_sysctl(const char *dir, const char *ifname, const char *leaf,
	    const char *val, int absent_ok);

/* Whether the kernel has IPv6: 1, 0 (no AF_INET6 at all), or -1. */
int	net_ip6(void);

/*
 * On the AF_INET socket s: bring name up, or down, its other flags kept;
 * or first give it addr and mask (host order), then up.  -1 with the
 * ioctl's errno.
 */
int	net_if_up(int s, const char *name);
int	net_if_down(int s, const char *name);
/*
 * A sysfs line of a link (sys_line: len bytes, no newline), or with buf
 * NULL whether the entry exists: 0, or -1.  And whether a link is a
 * wired, physical Ethernet NIC (1 or 0): the dom0 DHCP client's pick.
 */
int	net_if_attr(const char *name, const char *leaf, char *buf, size_t len);
int	net_if_wired(const char *name);
/*
 * Whether name can name a link, in sysfs or an ioctl: not empty, not a
 * dot file, no slash, under IFNAMSIZ.  1 or 0.
 */
int	net_if_name_ok(const char *name);

/*
 * A link a NIC pick weighs: its name, its index, whether it is wired
 * (net_if_wired) and its carrier (1 up, 0 down, -1 unread).
 */
struct net_if_cand {
	char		name[IFNAMSIZ];
	unsigned int	index;
	int		wired;
	int		carrier;
};

/*
 * The pick of n links: a wired one with carrier first, then the lowest
 * index.  Its slot, or -1 for none.  It reads no link.
 */
int	net_if_choose(const struct net_if_cand *c, size_t n);

/*
 * The wired NIC to take, index at most max (0: any), by net_if_choose:
 * its name into name and 0, or -1 for none.  With up, each wired NIC is
 * first brought up (net_if_up_nov6), so its carrier can be read: one it
 * cannot bring up is passed by.  Without up, no link changes, and a link
 * that is down has no carrier to read: the lowest index wins.  The dom0
 * DHCP client picks with up.
 */
int	net_if_pick(char *name, size_t len, int max, int up);

/*
 * The links net_if_pick weighs, index at most max (0: any): into *out,
 * which the caller frees, and their count.  Each wired one whose index
 * is above up_after (0..INT_MAX) is brought up first, so its carrier can
 * be read; INT_MAX changes no link, a read only.  A link past max
 * is never brought up.  *out NULL when they cannot be listed.
 */
size_t	net_if_cands(struct net_if_cand **out, int max, int up_after);

/* IPv6 off on a link, then up: an uplink, dom0's or the net VM's.  0, -1. */
int	net_if_up_nov6(const char *name);
int	net_if_addr_up(int s, const char *name, uint32_t addr, uint32_t mask);
/*
 * A default route via gw (host order), over the AF_INET socket s, out
 * dev (NULL: the kernel's pick), at metric (0: the kernel's own).  One
 * there already is no failure.  0, or -1.
 */
int	net_route_default(int s, const char *dev, uint32_t gw, int metric);

/*
 * The net VM's side of a port: net_port_policy before any port -- forwarding
 * off, strict reverse path, ARP only on the device asked, no redirects, on
 * conf/all and conf/default; then net_port_up for a tag's ADD -- the VLAN
 * device <lower>.<tag> with the tag's gateway, net_tap_plan(tag)'s host end,
 * up -- all or nothing: a port it could not finish is taken down again; and
 * net_port_down for its DEL -- the device removed, which takes its
 * address, routes and neighbours before it returns; the tag's conntrack
 * is PID 1's to flush (net_nat_ct_flush).  Each 0, or -1 with errno: EINVAL
 * a tag outside BUS_NET_TAG_MIN..MAX; ENODEV from net_port_down for a tag
 * with no device.  Need CAP_NET_ADMIN and 802.1Q.
 */
int	net_port_policy(void);
int	net_port_up(int s, const char *lower, uint32_t tag);
int	net_port_down(int s, const char *lower, uint32_t tag);

/*
 * Whether the net VM takes a NET_PORT_ADD: tag in 1..maxtag (the
 * switch's ports), not in held (a bit array of maxtag bits, bit tag - 1:
 * a port it has up), and addr (host order) the tag's plan,
 * net_tap_plan(tag)'s guest end -- the address is the monitor's plan of
 * the tag, never a choice.  Pure: 1 or 0.
 */
int	net_port_add_valid(uint64_t tag, uint64_t addr, const uint8_t *held,
	    uint64_t maxtag);

/*
 * A carrier's line: state the last reading (the net VM's
 * carrier_up_count;
 * NET_CARRIER_NONE before the first), changes the changes since.  A
 * change is said at once, then at most one line in NET_CARRIER_LINE_MS,
 * which says the state then: a flapping cable writes a line a minute,
 * not a line a flap.
 */
#define NET_CARRIER_NONE	(-2)
#define NET_CARRIER_LINE_MS	60000
struct net_carrier_line {
	int		state;
	unsigned int	changes;
	int		owed;		/* a change not said yet */
	uint64_t	quiet_ms;	/* no line before */
};

/* NONE, no change, nothing owed. */
void	net_carrier_line_init(struct net_carrier_line *c);

/* The reading r at now: 1 when a line is due, which says c's state. */
int	net_carrier_line(struct net_carrier_line *c, int r, uint64_t now);

#endif
