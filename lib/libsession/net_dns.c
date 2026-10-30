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

#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_tap.h"

#include <sys/stat.h>

#include <arpa/inet.h>

#include <stddef.h>

int
net_dns_ok(uint32_t a, const struct net_dhcp_lease *l)
{
	uint32_t	addr, mask;

	if ((a >> 24) == 0 || (a >> 24) == 127 || a >= 0xE0000000U ||
	    (a & 0xFFFF0000U) == 0xA9FE0000U ||
	    (a & NET_TAP_BLOCK_MASK) == NET_TAP_BASE)
		return (0);
	if (l == NULL)
		return (1);
	addr = ntohl(l->addr);
	mask = ntohl(l->mask);
	if (a == addr || a == (addr & mask) || a == (addr | ~mask))
		return (0);
	return (1);
}

int
net_dns_conf(int found, const char *v, const struct stat *st, int uplink,
    const struct stat *upst, uint32_t *a)
{
	struct in_addr	in;
	int		rc;

	if ((rc = net_conf_with_uplink(found, st, uplink, upst)) != 1)
		return (rc);
	if (inet_pton(AF_INET, v, &in) != 1 ||
	    !net_dns_ok(ntohl(in.s_addr), NULL))
		return (-1);
	*a = ntohl(in.s_addr);
	return (1);
}

int
net_conf_with_uplink(int found, const struct stat *st, int uplink,
    const struct stat *upst)
{
	if (found == 0 || !uplink)
		return (0);
	if (found != 1 || st->st_dev != upst->st_dev ||
	    st->st_ino != upst->st_ino)
		return (-1);
	return (1);
}

uint32_t
net_dns_want(uint32_t conf, const struct net_dhcp *nd, uint32_t *refused)
{
	return (net_dns_pick(conf, nd->bound ? &nd->lease : NULL, refused));
}

uint32_t
net_dns_pick(uint32_t conf, const struct net_dhcp_lease *l,
    uint32_t *refused)
{
	uint32_t	i, a;

	*refused = 0;
	if (conf != 0) {
		if (net_dns_ok(conf, l))
			return (conf);
		*refused = conf;
		return (0);
	}
	for (i = 0; l != NULL && i < l->ndns && i < NET_DHCP_DNS_MAX; i++) {
		a = ntohl(l->dns[i]);
		if (net_dns_ok(a, l))
			return (a);
		if (*refused == 0)
			*refused = a;
	}
	return (0);
}

int
net_dns_serve(uint32_t want, uint32_t *in_force,
    int (*apply)(uint32_t, void *), void *arg)
{
	if (want == *in_force)
		return (0);
	if (apply(want, arg) != 0)
		return (-1);
	*in_force = want;
	return (1);
}
