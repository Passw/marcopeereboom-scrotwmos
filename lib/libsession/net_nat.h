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
 * taps, the net VM's for its ports (the trunk's VLAN devices,
 * 3b).  Every client is a /30 inside the shared-address block
 * 100.64.0.0/10 (net_tap.h), the /30's .2 its one address, and all rules
 * key on the ingress interface's name prefix, ports -- dom0's taps
 * NET_TAP_PREFIX, the net VM's "<trunk>." -- not the source address, so
 * they are block-level: one set covers every client, none per client,
 * and a client cannot dodge them by spoofing.
 *
 * net_nat_ensure() puts, in one idempotent transaction, a dedicated ip
 * table (swm-nat) with three base chains: postrouting masquerades the
 * client block (out the uplink, oif, when named), each flow's port at
 * random; an input filter drops a client to any address of the router;
 * a forward filter drops, in this order, from a port: an invalid packet,
 * a source outside the block, a source that is not the /30's .2, client
 * to client, and client to 10/8, 172.16/12, 192.168/16 and 169.254/16;
 * with oif, out any other device; and from anywhere, to the block out
 * anything but a port.  Everything else from a port falls through and is
 * masqueraded.  A LAN outside those ranges is reachable (XXX), and
 * with no oif (dom0, whose uplink is whichever NIC holds the lease) the
 * masquerade goes out any device.  Each chain is flushed then rebuilt,
 * so a call per launch always leaves the same rules.  The table is our
 * own.
 *
 * Needs CAP_NET_ADMIN.
 */

#ifndef _NET_NAT_H_
#define _NET_NAT_H_

#include <stdint.h>

/*
 * Ensure the swm-nat table and its masquerade + isolation ruleset exist,
 * for the clients whose interfaces begin with ports; oif the uplink's
 * whole name, or NULL for a masquerade out any device.  Idempotent.  0 on
 * success, -1 on any failure (the kernel refused a message, or the socket
 * could not be spoken to).
 */
int	net_nat_ensure(const char *ports, const char *oif);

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
 * The clients' resolver: in the same table, two chains of their own,
 * rebuilt in one transaction.  dns, nat at prerouting: from a port (the
 * prefix ports), UDP and TCP to any gateway's 53 go to dns (host order),
 * the port kept.  dns-fwd, which net_nat_ensure jumps to from a port when
 * it names an uplink: a flow DNAT'd to dns's 53, out oif, is accepted --
 * the one hole in the LAN drops, and a flow DNAT'd to an older LAN
 * resolver falls through to them.  dns 0 empties both: no resolver; any
 * other needs oif.  The net VM's PID 1, at each change of resolver.  0
 * on success, -1 on failure.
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
 * (CTA_FILTER), which the kernel's ctnetlink flushes by.  The net VM's
 * PID 1 on a port's DEL, before its DROPPED.  Needs NF_CT_NETLINK.  0, or
 * -1 with errno.
 */
int	net_nat_ct_flush(uint32_t tag);

#endif
