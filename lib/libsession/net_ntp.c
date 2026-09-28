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

#include "lib/libsession/net_ntp.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"

#include <arpa/inet.h>

#include <stdio.h>

int
net_ntp_want(const struct net_dhcp *nd, uint32_t *want, uint32_t *refused)
{
	const struct net_dhcp_lease	*l = nd->bound ? &nd->lease : NULL;
	uint32_t			 i, a;
	int				 n = 0;

	*refused = 0;
	if (l == NULL)
		return (0);
	for (i = 0; i < l->nntp && i < NET_DHCP_NTP_MAX; i++) {
		a = ntohl(l->ntp[i]);
		if (net_dns_ok(a, l))
			want[n++] = a;
		else if (*refused == 0)
			*refused = a;
	}
	return (n);
}

int
net_ntp_list(const uint32_t *a, int n, char *buf, size_t len)
{
	struct in_addr	in;
	char		s[INET_ADDRSTRLEN];
	size_t		off = 0;
	int		i, r;

	if (n < 1 || n > NET_DHCP_NTP_MAX)
		return (-1);
	for (i = 0; i < n; i++) {
		in.s_addr = htonl(a[i]);
		(void)inet_ntop(AF_INET, &in, s, sizeof(s));	/* it fits */
		r = snprintf(buf + off, len - off, "%s%s", i > 0 ? "," : "",
		    s);
		if ((size_t)r >= len - off)	/* a negative r too */
			return (-1);
		off += (size_t)r;
	}
	return (0);
}
