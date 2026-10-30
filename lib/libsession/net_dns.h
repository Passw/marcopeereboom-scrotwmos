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
 * net_dns -- which resolver the switch's clients are sent to (3c,
 * doc/open-questions.html).  The net VM's PID 1 decides; net_nat_dns
 * writes the decision into the kernel.  The operator's net_dns first,
 * else the lease's first DNS server that one check accepts, else none.
 * No DNS is parsed here or anywhere in the net VM.
 */

#ifndef _NET_DNS_H_
#define _NET_DNS_H_

#include <stdint.h>

struct net_dhcp;
struct stat;
struct net_dhcp_lease;

/*
 * Whether a (host order) may be the clients' resolver: not 0/8, 127/8,
 * 224/4 and up, 169.254/16 (AWS's resolver among them: name another
 * with net_dns) or the client block; and, with a lease, not its own
 * address nor its subnet's network or broadcast address.  1 or 0.
 */
int	net_dns_ok(uint32_t a, const struct net_dhcp_lease *l);

/*
 * Whether a key the uplink's config file alone may give -- net_dns,
 * net_ntp -- was read as it must be: found is conf_early's result for
 * the key (1, 0 or -1) and st the file it read; uplink whether the
 * uplink's key was read, from upst.  0: none wanted -- absent, or no
 * uplink; -1: refused -- read twice, or from another file than the
 * uplink's; 1: its value is to be read.
 */
int	net_conf_with_uplink(int found, const struct stat *st, int uplink,
	    const struct stat *upst);

/*
 * net_dns as the config gives it, decided for the monitor: found is
 * conf_early's result for the key (1, 0 or -1), v its value and st the
 * file it read; uplink whether its router's key was read -- net_uplink,
 * or dom0_net = dhcp -- from upst.  0: none -- absent, or with no such key
 * (the caller says so); 1 with *a, host order: one address that passes
 * net_dns_ok, read from that key's own file; -1: anything else, and the
 * monitor starts no trunk and takes no lease.
 */
int	net_dns_conf(int found, const char *v, const struct stat *st,
	    int uplink, const struct stat *upst, uint32_t *a);

/*
 * The resolver wanted now: conf (net_dns, host order; 0 unset) when it
 * passes net_dns_ok against the applied lease, if any -- and 0, never the
 * lease's server, when it does not; with no conf, the applied lease's
 * first DNS server that passes, else 0.  *refused is the first address
 * refused on the way (0: none), for the log.
 */
uint32_t	net_dns_want(uint32_t conf, const struct net_dhcp *nd,
		    uint32_t *refused);

/*
 * net_dns_want's choice against the lease l (NULL: none held), for a
 * caller that holds l before it is applied -- dom0's apply.
 */
uint32_t	net_dns_pick(uint32_t conf, const struct net_dhcp_lease *l,
		    uint32_t *refused);

/*
 * Bring the resolver in force (*in_force, host order; 0 none) to want:
 * nothing when they match (0); else apply(want, arg) -- net_nat_dns, with
 * its ports and uplink in arg -- and on its success *in_force = want (1);
 * on its failure -1, *in_force as it was.
 */
int	net_dns_serve(uint32_t want, uint32_t *in_force,
	    int (*apply)(uint32_t, void *), void *arg);

#endif
