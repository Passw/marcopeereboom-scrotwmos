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
 * net_world -- the router's world of the net_nat suites (net_world.h).
 */

#define _GNU_SOURCE	/* setns, unshare */

#include "lib/libsession/net_tap.h"

#include "e2e.h"
#include "net_world.h"

#include <unistd.h>

int	nw_r = -1, nw_a = -1, nw_b = -1, nw_i = -1, nw_j = -1;

/* A new netns, reverse path off before any device: its descriptor. */
static int
ns_new(void)
{
	int	fd, ok;

	if ((fd = e2e_ns_new()) == -1)
		return (-1);
	if (e2e_ns_enter(fd) != 0) {
		(void)close(fd);
		return (-1);
	}
	ok = net_sysctl("ipv4", "conf/all/rp_filter", "0\n", 0) == 0 &&
	    net_sysctl("ipv4", "conf/default/rp_filter", "0\n", 0) == 0;
	if (e2e_ns_enter(e2e_ns_base()) != 0 || !ok) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* A client's end, gA or gB (on its lower lX, a VLAN in "vlan"). */
static int
client(int ns, const char *dev, const char *lower, uint16_t id,
    uint32_t addr, uint32_t gw)
{
	int	rv = -1;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	if ((lower == NULL || (e2e_link_set(lower, 1) == 0 &&
	    e2e_vlan(dev, lower, id) == 0)) &&
	    e2e_addr_up(dev, addr, 30) == 0 && e2e_route(0, 0, gw, 1) == 0)
		rv = 0;
	(void)e2e_ns_enter(e2e_ns_base());
	return (rv);
}

int
nw_wire(int vlan)
{
	const char	*pa = vlan ? "tr0.2" : "swmt0";
	const char	*pb = vlan ? "tr0.3" : "swmt1";
	int		rv = -1;

	nw_unwire();
	if ((nw_r = ns_new()) == -1 || (nw_a = ns_new()) == -1 ||
	    (nw_b = ns_new()) == -1 || (nw_i = ns_new()) == -1 ||
	    (nw_j = ns_new()) == -1 || e2e_ns_enter(nw_r) != 0)
		return (-1);
	if (vlan) {
		if (e2e_veth("tr0", NULL, "lA", nw_a) != 0 ||
		    e2e_veth("trb", NULL, "lB", nw_b) != 0 ||
		    e2e_link_set("tr0", 1) != 0 ||
		    e2e_link_set("trb", 1) != 0 ||
		    e2e_vlan(pa, "tr0", 2) != 0 ||
		    e2e_vlan(pb, "trb", 3) != 0)
			goto out;
	} else if (e2e_veth(pa, NULL, "gA", nw_a) != 0 ||
	    e2e_veth(pb, NULL, "gB", nw_b) != 0)
		goto out;
	if (e2e_veth("up0", NULL, "iI", nw_i) != 0 ||
	    e2e_veth("up1", NULL, "iJ", nw_j) != 0 ||
	    e2e_addr_up(pa, GW_A, 30) != 0 || e2e_addr_up(pb, GW_B, 30) != 0 ||
	    e2e_addr_up("up0", UP0, 24) != 0 ||
	    e2e_addr_up("up1", UP1, 24) != 0 || e2e_link_set("lo", 1) != 0 ||
	    net_sysctl("ipv4", "ip_forward", "1\n", 0) != 0 ||
	    net_if_sysctl("ipv4", pa, "rp_filter", "0\n", 0) != 0 ||
	    net_if_sysctl("ipv4", pb, "rp_filter", "0\n", 0) != 0)
		goto out;
	if (e2e_ns_enter(e2e_ns_base()) != 0 ||
	    client(nw_a, "gA", vlan ? "lA" : NULL, 2, ADDR_A, GW_A) != 0 ||
	    client(nw_b, "gB", vlan ? "lB" : NULL, 3, ADDR_B, GW_B) != 0 ||
	    e2e_ns_enter(nw_i) != 0 || e2e_addr_up("iI", ADDR_I, 24) != 0 ||
	    e2e_ns_enter(nw_j) != 0 || e2e_addr_up("iJ", ADDR_J, 24) != 0)
		goto out;
	rv = 0;
out:
	(void)e2e_ns_enter(e2e_ns_base());
	return (rv);
}

void
nw_unwire(void)
{
	int	*ns[] = { &nw_r, &nw_a, &nw_b, &nw_i, &nw_j };
	size_t	 i;

	for (i = 0; i < sizeof(ns) / sizeof(ns[0]); i++) {
		if (*ns[i] != -1)
			(void)close(*ns[i]);
		*ns[i] = -1;
	}
}

int
nw_arrives(int ns, uint16_t sport, uint32_t dst, uint16_t dport, int rns,
    uint32_t raddr)
{
	int	fd = -1, sent = -1, r;

	if (e2e_ns_enter(rns) == 0 &&
	    (fd = e2e_udp_bound(raddr, dport)) != -1 &&
	    e2e_ns_enter(ns) == 0)
		sent = e2e_udp_send(dst, dport, sport);
	(void)e2e_ns_enter(e2e_ns_base());
	if (fd == -1 || sent != 0) {
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	r = e2e_readable(fd, 1000);
	(void)close(fd);
	return (r);
}

int
nw_forged(int ns, uint32_t src, uint16_t sport, uint32_t dst,
    uint16_t dport, int n)
{
	int	rv = -1;

	if (e2e_ns_enter(ns) == 0)
		rv = e2e_forged(src, sport, dst, dport, n);
	(void)e2e_ns_enter(e2e_ns_base());
	return (rv);
}
