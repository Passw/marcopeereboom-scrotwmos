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

#ifndef REGRESS_NET_WORLD_H
#define REGRESS_NET_WORLD_H

/*
 * The router's world the net_nat suites (test_net_router,
 * test_net_isolation) run their packets in: a router netns R with two
 * clients, A (100.64.0.2) and B (100.64.0.6), an internet I on its
 * uplink up0 and a second network J on up1.  Every netns anonymous, held
 * by its descriptor, made and wired over netlink, and gone when the
 * descriptors close; the host's is never touched.  Reverse path is off
 * in every netns and on each port, so the ruleset alone is proven.
 * Linux only; root.
 */

#include <stdint.h>

#define A4(a, b, c, d)	((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | \
			    (uint32_t)(c) << 8 | (uint32_t)(d))
#define ADDR_A		A4(100, 64, 0, 2)
#define ADDR_B		A4(100, 64, 0, 6)
#define GW_A		A4(100, 64, 0, 1)
#define GW_B		A4(100, 64, 0, 5)
#define ADDR_I		A4(203, 0, 113, 1)
#define UP0		A4(203, 0, 113, 254)
#define ADDR_J		A4(198, 51, 100, 1)
#define UP1		A4(198, 51, 100, 254)
#define MASK30		A4(255, 255, 255, 252)
#define MASK24		A4(255, 255, 255, 0)

/* The five netns of a run; -1 when none. */
extern int	nw_r, nw_a, nw_b, nw_i, nw_j;

/*
 * Wire one run, no rules: "tap" (vlan 0), the ports swmt0 and swmt1;
 * "vlan", the ports tr0.2 and tr0.3 over the lowers tr0 and trb, the
 * clients' gA and gB VLANs 2 and 3 over lA and lB.  Back in the netns
 * the suite started in (e2e_ns_base): 0, or -1.  nw_unwire closes what
 * a run, whole or not, made.
 */
int	nw_wire(int);
void	nw_unwire(void);

/*
 * A datagram from ns, from sport, to dst:dport, a receiver bound to
 * raddr on that port in rns: 1 it arrived within 1 s, 0 not, -1 the
 * receiver or the sender failed.
 */
int	nw_arrives(int, uint16_t, uint32_t, uint16_t, int, uint32_t);
/* e2e_forged from ns: 0, or -1. */
int	nw_forged(int, uint32_t, uint16_t, uint32_t, uint16_t, int);

#endif /* REGRESS_NET_WORLD_H */
