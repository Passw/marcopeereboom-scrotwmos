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

#include <sys/stat.h>

#include <arpa/inet.h>

#include <stdio.h>
#include <string.h>

int
net_ntp_conf(int found, const char *v, const struct stat *st, int uplink,
    const struct stat *upst, uint32_t *a, int *n)
{
	struct in_addr	in;
	char		item[INET_ADDRSTRLEN];
	const char	*p, *e;
	size_t		len;
	int		i, k = 0;

	if (found == 0 || !uplink)
		return (0);
	if (found != 1 || st->st_dev != upst->st_dev ||
	    st->st_ino != upst->st_ino)
		return (-1);
	for (p = v;; p = e + 1) {
		if ((e = strchr(p, ',')) == NULL)
			e = p + strlen(p);
		len = (size_t)(e - p);
		if (len == 0 || len >= sizeof(item) || k == NET_DHCP_NTP_MAX)
			return (-1);
		memcpy(item, p, len);
		item[len] = '\0';
		if (inet_pton(AF_INET, item, &in) != 1 ||
		    !net_dns_ok(ntohl(in.s_addr), NULL))
			return (-1);
		for (i = 0; i < k; i++)
			if (a[i] == ntohl(in.s_addr))
				return (-1);
		a[k++] = ntohl(in.s_addr);
		if (*e == '\0')
			break;
	}
	*n = k;
	return (1);
}

int
net_ntp_want(const uint32_t *conf, int nconf, const struct net_dhcp *nd,
    uint32_t *want, uint32_t *refused)
{
	const struct net_dhcp_lease	*l = nd->bound ? &nd->lease : NULL;
	uint32_t			 i, a, from;
	int				 n = 0;

	*refused = 0;
	if (l == NULL)
		return (0);
	from = nconf > 0 ? (uint32_t)nconf : l->nntp;
	if (from > NET_DHCP_NTP_MAX)
		from = NET_DHCP_NTP_MAX;	/* want holds no more */
	for (i = 0; i < from; i++) {
		a = nconf > 0 ? conf[i] : ntohl(l->ntp[i]);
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
