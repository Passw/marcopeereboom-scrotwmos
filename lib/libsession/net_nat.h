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
 * net_nat -- NAT and isolation for the guests, written straight to the
 * kernel over nfnetlink (no nft(8) fork).  Every guest tap is a /30
 * inside the shared-address block 100.64.0.0/10 (see net_tap.h), and all
 * rules key on the ingress tap name (prefix "swmt"), not the source
 * address, so they are block-level -- one set covers every guest, none
 * per-guest -- and a guest cannot dodge them by spoofing.
 *
 * net_nat_ensure() puts, in one idempotent transaction, a dedicated ip
 * table (swm-nat) with three base chains: postrouting nat masquerades the
 * guest block; an input filter drops guest -> any host service; a forward
 * filter drops a spoofed source, guest -> guest, and guest -> any local
 * net (RFC 1918 + 169.254/16), while everything else from a tap falls
 * through and is masqueraded.  Each chain is flushed then rebuilt, so a
 * call per guest launch always leaves the same rules.  The table is our
 * own; the monitor calls this in the host network namespace while still
 * privileged, before it forks the VMM.
 *
 * Needs CAP_NET_ADMIN.
 */

#ifndef _NET_NAT_H_
#define _NET_NAT_H_

/*
 * Ensure the swm-nat table and its masquerade + isolation ruleset exist.
 * Idempotent.  0 on success, -1 on any failure (the kernel refused a
 * message, or the socket could not be spoken to).
 */
int	net_nat_ensure(void);

/*
 * Close the uplink: in the same table, two chains of their own (so
 * net_nat_ensure's flushes never touch them) drop every packet that is no
 * reply (new, invalid, untracked) -- into this host from anything but
 * loopback, and through it from anything but a guest tap.  Replies to
 * connections this host or a guest opened still pass.  The dom0 calls it
 * before it takes an address (net_dhcp).  Idempotent.  0 on success, -1
 * on failure.
 */
int	net_nat_uplink_close(void);

#endif
