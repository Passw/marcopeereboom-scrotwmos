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
 * net_nat -- source NAT for the guests, written straight to the kernel
 * over nfnetlink (no nft(8) fork).  Every guest tap is a /30 inside the
 * shared-address block 100.64.0.0/10 (see net_tap.h), so one masquerade
 * rule for that whole block covers every guest at once: there is no
 * per-guest rule to add or reap.
 *
 * net_nat_ensure() puts, in one transaction, a dedicated ip table
 * (swm-nat) with a postrouting nat chain and exactly that one rule --
 * source 100.64.0.0/10, masquerade.  It flushes the chain first, so it
 * is idempotent: a second call, or one per guest launch, always leaves
 * the same single rule.  The table is our own, separate from anything
 * the host runs, and the monitor calls this in the host network
 * namespace while still privileged, before it forks the VMM.
 *
 * Needs CAP_NET_ADMIN.
 */

#ifndef _NET_NAT_H_
#define _NET_NAT_H_

/*
 * Ensure the swm-nat table, its postrouting chain, and the masquerade
 * rule for 100.64.0.0/10 all exist.  Idempotent.  0 on success, -1 on
 * any failure (the kernel refused a message, or the socket could not be
 * spoken to).
 */
int	net_nat_ensure(void);

#endif
