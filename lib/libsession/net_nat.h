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
 * net_nat -- NAT and isolation for a router's clients, written straight to
 * the kernel over nfnetlink (no nft(8) fork): dom0's for its nat guests'
 * taps, the net VM's for its ports.  Every client is a /30 inside the
 * shared-address block 100.64.0.0/10 (net_tap.h), the /30's .2 its one
 * address, and all rules key on the ingress interface's name prefix, ports --
 * dom0's taps NET_TAP_PREFIX, the net VM's "<trunk>." -- not the source
 * address, so they are block-level: one set covers every client, none per
 * client, and a client cannot dodge them by spoofing.
 *
 * net_nat_ensure() puts, in one idempotent transaction, a dedicated ip
 * table (swm-nat) with four base chains: source, at prerouting before
 * defrag and conntrack, drops from a port a source that does not route
 * back out that port, and from any device a source in the block that
 * does not (fib saddr . iif oif), so a spoofed packet touches no other
 * client's entries; postrouting jumps to masq, where net_nat_lease puts
 * the masquerade, each flow's port at random; an input filter
 * drops a client to any address of the router; a forward filter drops,
 * in this order, from a port: an invalid or untracked packet, a source
 * outside the block, a source that is not the /30's .2, a new flow past
 * its source's rate (NET_NAT_RATE a second past a burst of
 * NET_NAT_BURST, limit in the set rate) or past NET_NAT_CAP of its
 * source's (connlimit in the set cap), what the lease chain drops (out
 * any device but the lease's, to its subnet), client to client, and
 * client to 10/8, 172.16/12, 192.168/16 and 169.254/16; and from
 * anywhere, to the block out anything but a port; and, into a port from
 * any other device, a packet that is no reply.  What a client
 * reaches is its source's (net_nat_reach): one in the set lan skips the LAN
 * drops, the lease's subnet's among them, and one in the set nowan jumps last
 * to the chain nowan, which accepts the LAN and drops the rest.  Everything
 * else from a port falls through and is masqueraded.  Each base chain, and
 * nowan, is flushed then rebuilt, so a call per launch always leaves the same
 * rules; masq, lease, nowan-lease, dns-fwd and the sets are made, never
 * flushed, so what net_nat_lease, net_nat_dns and net_nat_reach put there and
 * the counts are kept.  The table is our own.
 * With IPv6 in the kernel, the same transaction puts an ip6 table of the
 * same name, the IPv6 backstop: its forward chain drops every IPv6 packet
 * in from a port and every one out to a port.
 *
 * Needs CAP_NET_ADMIN.
 */

#ifndef _NET_NAT_H_
#define _NET_NAT_H_

#include <stddef.h>
#include <stdint.h>

/*
 * byol's NAT bridge for headless VMs (doc/design-byol-vms.md, "Network";
 * swmtool vmnat lays it at each boot): the host VMNAT_GW on the subnet
 * VMNAT_NET/VMNAT_BITS, the subnet masqueraded out any other device.  No
 * DHCP: create picks each VM's address, VMNAT_FIRST to VMNAT_LAST
 * (vm_nat_pick), and seeds it; .192 to .254 are left to podman's
 * containers (--ip-range 10.83.87.192/26).  The bridge's MAC is 02:00
 * and the gateway's address, a local one no NIC has.  10.83.87.0/24 is
 * none of the session NAT's 100.64.0.0/10 (net_tap.h), podman's
 * 10.88.0.0/16 and 10.89.0.0/16, Docker's 172.17.0.0/16 to
 * 172.31.0.0/16, or a home router's 192.168.x.0/24 and 10.0.x.0/24.
 */
#define VMNAT_BR	"vmnat0"
#define VMNAT_NET	0x0A535700U		/* 10.83.87.0, host order */
#define VMNAT_BITS	24
#define VMNAT_MASK	(~0U << (32 - VMNAT_BITS))
#define VMNAT_GW	(VMNAT_NET | 1)
#define VMNAT_FIRST	(VMNAT_NET | 2)
#define VMNAT_LAST	(VMNAT_NET | 190)
/*
 * ttvm's, byol's time travel VM (doc/design-byol-timetravel.md, "The
 * tools"): one address of its own, out of create's pool, its MAC the one
 * swm-vmm makes from it (VMNAT_TTVM_MAC: 02:00 and the address,
 * vnet_mac_plan), its tap that MAC's name (net_tap_vm_name, NIC 0).  vmnat
 * pins it always and lets its tap
 * reach only a place in its set (net_nat_bridge's tt), on NFS's or
 * SMB's port.
 */
#define VMNAT_TTVM	(VMNAT_NET | 191)
#define VMNAT_TTVM_MAC	{ 0x02, 0x00, VMNAT_TTVM >> 24 & 0xff, \
	    VMNAT_TTVM >> 16 & 0xff, VMNAT_TTVM >> 8 & 0xff, VMNAT_TTVM & 0xff }

/*
 * One conntrack table for every client, and a cap and a rate a source:
 * a client's new flows past NET_NAT_CAP live
 * ones are dropped (Firefox opens up to 900 connections, Chrome 256),
 * and past NET_NAT_RATE a second after a burst of NET_NAT_BURST -- the
 * cap counts no flow in TIME_WAIT or CLOSE, and the rate bounds those:
 * with TIME_WAIT at NET_NAT_TIME_WAIT seconds, a source holds at most
 * NET_NAT_BURST + NET_NAT_RATE * NET_NAT_TIME_WAIT of them.  The table
 * holds both for each of NET_NAT_CLIENTS (MONITOR_MAX_SESSIONS) and
 * NET_NAT_RESERVE of the router's own; the net VM's hash has
 * NET_NAT_BUCKETS buckets.
 */
#define NET_NAT_CAP		1024
#define NET_NAT_RATE		16
#define NET_NAT_BURST		256
#define NET_NAT_TIME_WAIT	30
#define NET_NAT_CLIENTS		32
#define NET_NAT_RESERVE		1024
#define NET_NAT_BUCKETS		16384
#define NET_NAT_CT_NEED		(NET_NAT_CLIENTS * (NET_NAT_CAP + \
				    NET_NAT_BURST + NET_NAT_RATE * \
				    NET_NAT_TIME_WAIT) + NET_NAT_RESERVE)

/*
 * Ensure the swm-nat table and its isolation ruleset exist, for the
 * clients whose interfaces begin with ports; oif the net VM's uplink's
 * whole name, which makes its ntp-out, or NULL (dom0).
 * Idempotent.  0 on success, -1 on any failure (the kernel refused a
 * message, or the socket could not be spoken to).
 */
int	net_nat_ensure(const char *ports, const char *oif);

/*
 * The lease's rules, masq and lease rebuilt in one
 * transaction, net_nat_ensure having made them: the masquerade out oif
 * (its whole name), or out any device (NULL: a monitor not PID 1, byol's,
 * which holds no lease; each subnet the host has an
 * address on, outside the ranges, then dropped and accepted as a
 * lease's, read at the call), or out none (""); a port's packet out any
 * device but oif dropped (all of them for ""); and with mask, a port's
 * packet to net/mask, the lease's on-link subnet, dropped from a source
 * not in lan, and accepted in nowan-lease -- and to onet/omask dropped
 * the same, never accepted, the one in force till now, whose route lives
 * until the new address replaces it (it only blocks too much, and goes at
 * the next change).
 * Host order.  Before each lease is applied (net_dhcp's apply); ""
 * before the first.  0, or -1.
 */
/*
 * Multihome's second uplink (also, NULL none), beside a lease out oif:
 * the masquerade out it too, a port's packet out it not dropped, and its
 * lease's subnet net/mask (0: none) dropped and accepted as the first's;
 * EINVAL with oif NULL or "".
 */
struct net_nat_up {
	const char	*oif;	/* its whole name */
	uint32_t	 net;
	uint32_t	 mask;
};
int	net_nat_lease(const char *ports, const char *oif, uint32_t net,
	    uint32_t mask, uint32_t onet, uint32_t omask,
	    const struct net_nat_up *also);

/*
 * What the client of index's plan (net_tap_plan: a port's tag, a dom0
 * tap's uid) reaches, in one transaction: its address taken out of both sets,
 * then put in lan for SESSION_REACH_LAN or _FULL, and in nowan for _LAN;
 * _GUEST in neither.  Before the port or the tap carries a packet: the net
 * VM's PID 1 at a port's ADD, dom0 at a nat VM's launch.  An address left in
 * a set by a client gone carries nothing -- the source chain drops a source
 * with no route back out its port -- and the next client of that index sets
 * it anew.  Needs net_nat_ensure first, and a kernel of 6.3 or later
 * (DESTROYSETELEM).  0, or -1 (errno EINVAL for an index or a reach out of
 * range).
 */
int	net_nat_reach(uint32_t index, uint32_t reach);

struct net_dhcp;
struct net_dhcp_lease;

/*
 * A lease's subnets for net_nat_lease, host order: net/mask the new
 * lease l's, onet/omask the one nd holds (0 when it holds none).  l is
 * one net_dhcp_lease_valid took: /8 to /30, its router on it -- a mask
 * of 0 here would read as no subnet.
 */
void	net_nat_lease_nets(const struct net_dhcp *nd,
	    const struct net_dhcp_lease *l, uint32_t *net, uint32_t *mask,
	    uint32_t *onet, uint32_t *omask);

/*
 * net_dhcp's apply for a router, dom0's and the net VM's alike: the
 * lease's rules (net_nat_lease) for the clients whose interfaces begin
 * with ports (a string), out nd's NIC -- the one the lease is on -- with
 * net_nat_lease_nets' subnets.  0, or -1.
 */
int	net_nat_lease_hook(const struct net_dhcp *nd,
	    const struct net_dhcp_lease *l, const void *ports);

/*
 * Close the uplink: in the same table, two chains of their own (so
 * net_nat_ensure's flushes never touch them) drop every packet that is no
 * reply (new, invalid, untracked) -- into this host from anything but
 * loopback, and through it from anything but a port.  Replies to
 * connections this host or a client opened still pass.  dom0 calls it
 * before it takes an address (net_dhcp), the net VM before its uplink
 * comes up.  Idempotent.  0 on success, -1 on failure.
 */
int	net_nat_uplink_close(const char *ports);

/*
 * byol's NAT bridge for its VMs (swmtool vmnat): in the same table,
 * chains of their own (so no other call's flush touches them), rebuilt
 * in one transaction.  bridge-post, nat at postrouting: a source in
 * net/mask (host order) out any device but the bridge br (its whole
 * name) masqueraded, each flow's port at random.  bridge-fwd, filter at
 * forward: from br, an invalid or untracked packet and a source outside
 * net/mask dropped; into br from any other device, a packet that is no
 * reply dropped -- nothing outside opens a flow to a guest.  The guests'
 * resolver, their gateway gw: bridge-dns, nat at prerouting, sends UDP
 * and TCP from br, from a source in net/mask, to gw's 53 on to dns, the
 * port kept (net_nat_bridge_dns; dns 0: none); bridge-in, filter at
 * input, drops what is left of it, UDP and TCP from br to gw's 53, so
 * with no resolver none reaches the host's own.  The forwards are
 * net_nat_bridge_fwd's, transactions of their own.  With IPv6 in the
 * kernel, the ip6 table's bridge-fwd drops every IPv6 packet in from br
 * and out to br.  Idempotent.  0, or -1.
 */
int	net_nat_bridge(const char *br, uint32_t net, uint32_t mask,
	    uint32_t gw, uint32_t dns);

/*
 * A port forward to a guest on the bridge: a packet to one of this
 * host's own addresses on proto (IPPROTO_TCP or _UDP) and port host
 * DNAT'd to addr (host order) and port guest.
 */
struct net_nat_fwd {
	uint8_t		proto;
	uint16_t	host;
	uint16_t	guest;
	uint32_t	addr;
};

/*
 * The forwards alone rebuilt, as net_nat_bridge lays them, in one
 * transaction: bridge-fwdin, nat at prerouting, from any device but br
 * (its whole name) and a session's port, from a source off br's subnet
 * net/mask (host order; one of it from outside is spoofed), a packet to
 * this host's own address (fib daddr type local) on a forward's
 * protocol and port DNAT'd to its guest's address and port;
 * bridge-fwdout, nat at output, the same for the host's own
 * connections, but to a loopback address.  bridge-fwd accepts a flow so
 * DNAT'd into br ahead of its drop of what is no reply.  f, n of them;
 * none empties both chains.  The chains made and emptied with the first
 * of them, then the rest in transactions of their own, a few forwards
 * each: a buffer holds no more.  0, or -1 (the forwards laid before
 * still in force).
 */
struct net_nat_fwd;
int	net_nat_bridge_fwd(const char *br, uint32_t net, uint32_t mask,
	    const struct net_nat_fwd *f, size_t n);

/*
 * bridge-dns alone rebuilt, as net_nat_bridge lays it, for a resolver
 * dns (host order; 0: none) in place of the one there.  0, or -1.
 */
int	net_nat_bridge_dns(const char *br, uint32_t net, uint32_t mask,
	    uint32_t gw, uint32_t dns);

/*
 * A guest of the bridge, pinned (net_nat_bridge_pin): its MAC, its
 * address on the bridge (host order; 0: none, no IPv4 of its own passes
 * but a lan's lease asking), and its port's name (a container's veth's
 * host end, a VM's tap; "" none: its MAC from any port).
 */
struct net_nat_pin {
	uint8_t		mac[6];
	uint32_t	addr;
	char		port[16];
};

/*
 * The bridge's guests pinned, in the bridge family's table: a frame in
 * from a port of br (its whole name) passes only as its guest's own.
 * IPv4 from a guest's MAC and that guest's address; ARP Ethernet's for
 * IPv4, its source MAC and sender MAC a guest's with that guest's
 * address, or a probe's (sender 0.0.0.0) from a guest's MAC whose
 * sender MAC is its source MAC; nothing else (IPv6, a VLAN's tag,
 * another type).  A container's port (the prefix ctp) and a VM's tap
 * (vtp) send their own MAC alone, and a guest's MAC with a port comes
 * from its port alone.  Out a port, the bridge's forward and the host's
 * own (pin-fwd, pin-out): a guest's MAC goes out its own port alone, and
 * a vtp port takes no unicast frame but its guest's -- the tap's fd's
 * holder may set its MAC to another's, and the bridge then sends it
 * that one's frames.  A frame from a port
 * to a link-local destination, which the host would take as from the
 * port, dropped at the bridge's input.  lan and utp (NULL: none): a
 * second bridge (lan0) and the prefix of a user's containers' ports, on
 * either bridge: such a port's frames pass only as its pin's, as a
 * container's of ctp's do, and no DHCP server's (UDP from 67); on lan
 * also a lease's asking (UDP 68 to 67 from 0.0.0.0) and IPv6 from its
 * own MAC whose source is that MAC's EUI-64 (its link-local, SLAAC's
 * from it) or :: (DAD's), no router's advertisement or DHCPv6 server's
 * among it; a utp port with no pin sends nothing.  lan's vtp ports
 * (VMs') send their own MAC alone, no DHCP server's (UDP from 67),
 * router's advertisement or DHCPv6 server's, the rest passed.  lan's
 * other ports (a root container's, the LAN's NIC) are not touched.  Frames
 * of other bridges are not touched.  p, n of them; none: no guest's
 * frame passes.  The sets of the generation the rules do not name
 * filled, then the rules naming them laid in one transaction: the old
 * pins hold till the new are whole; a run's first lay asks the kernel
 * which the rules name (net_nat_pin_live).  The containers' sets are
 * filled before the guests'.  0, or -1 (the old pins still in force).
 */
int	net_nat_bridge_pin(const char *br, const char *lan, const char *ctp,
	    const char *utp, const char *vtp, const struct net_nat_pin *p,
	    size_t n);

/*
 * byol's ttvm on the bridge br (doc/design-byol-timetravel.md, "The
 * tools"), its address tt (host order) and its tap's name ttp, in
 * chains of their own that only drop, beside net_nat_bridge's, which
 * pass a guest out to anywhere: bridge-tt (filter at forward) drops from
 * br and tt what is not TCP to an NFS place of the set tt-nfs on 2049
 * or an SMB place of tt-smb on 445; bridge-ttin (filter at input) drops all of it to
 * the host, its resolver too; pin-tt (the bridge family's forward) drops
 * every frame from ttp to another port.  The pins (net_nat_bridge_pin)
 * keep tt to ttp's frames alone.  The sets are made when not there and
 * kept: a lay keeps the places a job added, and a ruleset's flush leaves
 * the next lay empty ones.  Idempotent.  0, or -1.
 */
int	net_nat_bridge_tt(const char *br, uint32_t tt, const char *ttp);
/* net_nat_bridge_tt's rules there, each of them: 1, 0, or -1. */
int	net_nat_bridge_tt_laid(void);
/*
 * A place's address addr (host order) put in ttvm's set for its kind
 * (smb 1: tt-smb, on 445; 0: tt-nfs, on 2049), add 1, or taken out of
 * it (0; nothing when not there): ttvm reaches it, on that port alone,
 * while a job runs.  0, or -1.
 */
int	net_nat_tt_place(uint32_t addr, int smb, int add);
/* Both sets emptied (ttd's start: an earlier ttd's places out).  0, -1. */
int	net_nat_tt_flush(void);
/*
 * ttvm's NIC for a network place, place (host order; smb its kind):
 * its tap on VMNAT_BR (its own address's, VMNAT_TTVM), the place put in
 * its kind's set (net_nat_tt_place), so vmnat's chains let ttvm reach
 * it on that kind's port alone; the kernel's ip= into ip.  The tap's
 * fd, or -1 said (no VMNAT_BR: no network copy).  The caller takes the
 * place out (net_nat_tt_place).
 */
int	net_nat_tt_nic(uint32_t place, int smb, char *ip, size_t len);

/*
 * The generation of sets the pins' rules name now, 0 or 1; -1 when none
 * is laid; -2 not read.
 */
int	net_nat_pin_live(void);

/*
 * net_nat_bridge_pin's chains, each with all its rules, and the sets
 * they name with n guests' (those with no address none of pin-guest's)
 * and nct containers' elements: 1, 0 (none
 * laid by this process, a flush, a chain, rule or element gone, or
 * added), or -1.
 */
int	net_nat_pin_laid(size_t n, size_t nct);

/*
 * net_nat_bridge's rules there, each of them, for the resolver dns in
 * force (0: none) and nf forwards: a GETRULE dump a chain counts
 * bridge-post's, bridge-fwd's, bridge-dns's, bridge-in's, the forwards'
 * two chains' and, with IPv6, the ip6 table's bridge-fwd's.  A ruleset
 * flushed since (nft flush ruleset, nftables' finish), a table, chain or
 * rule gone, or a rule added: not laid.  1, 0 (not laid), or -1.
 */
int	net_nat_bridge_laid(uint32_t dns, size_t nf);

/*
 * The clients' resolver: in the same table, two chains of their own,
 * rebuilt in one transaction.  dns, nat at prerouting: from a port (the
 * prefix ports), UDP and TCP to any gateway's 53 go to dns (host order),
 * the port kept.  dns-fwd, which net_nat_ensure jumps to from a port: a
 * flow DNAT'd to dns's 53, out oif (its whole name; NULL: any device),
 * is accepted -- the one hole in the LAN drops, and a flow DNAT'd to an
 * older LAN resolver falls through to them.  dns 0 empties both: no
 * resolver.  The net VM's PID 1, at each change of resolver, and dom0's,
 * at each lease, with the uplink's oif; a byol monitor, whose host
 * routes the resolver as it will, with NULL (privsep.c).  0 on success,
 * -1 on failure.
 */
int	net_nat_dns(const char *ports, const char *oif, uint32_t dns);

/*
 * The net VM's ntpd's way out: ntp-out, filter at output, which
 * net_nat_ensure makes with an uplink and leaves dropping every packet
 * of uid NET_NTP_UID -- rebuilt in one transaction to let that uid send
 * udp to 123 on each of the n servers in srv (host order, 1 to
 * NET_DHCP_NTP_MAX), out oif (its whole name), and drop the rest of it:
 * no 53, no client, no other host or device.  The net VM's PID 1,
 * before it starts swm-ntp on them.  0 on success, -1 on failure.
 */
int	net_nat_ntp(const char *oif, const uint32_t *srv, int n);

/*
 * Flush the conntrack entries whose original source is the planned
 * address of tag (net_tap_plan): one CT_DELETE filtered by that source
 * (CTA_FILTER), which the kernel's ctnetlink flushes by.  The cap's count
 * for it needs nothing: a new flow's add evicts up to 65 tuples whose
 * entry is gone, and the set's collection, each second, the rest -- a
 * source flushed is never held past its cap.  The net VM's PID 1 on a
 * port's DEL, before its DROPPED; dom0 at a nat session's end.  Needs
 * NF_CT_NETLINK.  0, or -1 with errno.
 */
int	net_nat_ct_flush(uint32_t tag);

/*
 * Flush the conntrack entries masqueraded to addr (host order), a link's
 * lease's address: their reply's destination.  Multihome's switch of the
 * carrying link, so a flow that kept the old link's source starts again
 * out the new one.  Needs NF_CT_NETLINK.  0, or -1 with errno (EINVAL
 * for 0).
 */
int	net_nat_ct_flush_masq(uint32_t addr);

/*
 * Flush the conntrack entries a source outside net/mask (host order)
 * opened into it: one CT_GET dump, and each such entry's CT_DELETE by
 * its own original tuple, zone and id.  net_nat_bridge's drop of a flow
 * into the bridge holds a new flow only: one opened while the rules were
 * gone goes on until this.  The vmnat service after each lay.  Needs
 * NF_CT_NETLINK.  The count deleted, or -1.
 */
int	net_nat_ct_flush_in(uint32_t net, uint32_t mask);

/*
 * Flush the conntrack entries to one of this host's own IPv4 addresses
 * (getifaddrs) on the protocol and host port of one of f (n of them):
 * the flows a forward added or removed took, DNAT'd to its guest or
 * not.  swmtool vmnat at each change of the forwards.  The count
 * deleted, or -1.
 */
int	net_nat_ct_flush_fwd(const struct net_nat_fwd *f, size_t n);

/*
 * Flush the conntrack entries from net/mask to gw's 53 (host order), UDP
 * and TCP, each DNAT'd to a resolver or not: swmtool vmnat at a change of
 * resolver, so a guest's next query, from a port it used before, goes to
 * the new one and not on an old entry.  Needs NF_CT_NETLINK.  The count
 * deleted, or -1.
 */
int	net_nat_ct_flush_dns(uint32_t net, uint32_t mask, uint32_t gw);

/*
 * The table's size for a current nf_conntrack_max of cur:
 * NET_NAT_CT_NEED, or cur when that is more -- never lowered.  And
 * TIME_WAIT's for a current cur seconds: NET_NAT_TIME_WAIT, or cur when
 * that is less -- never raised.
 */
uint32_t	net_nat_ct_want(uint32_t cur);
uint32_t	net_nat_tw_want(uint32_t cur);

/*
 * nf_conntrack_max brought to net_nat_ct_want of what it is,
 * nf_conntrack_tcp_timeout_time_wait to net_nat_tw_want of its, and with
 * buckets non-zero, nf_conntrack_buckets to that.  PID 1 alone, in the
 * first network namespace: byol leaves its host's table alone.  0,
 * or -1.
 */
int	net_nat_ct_size(unsigned int buckets);

#endif
