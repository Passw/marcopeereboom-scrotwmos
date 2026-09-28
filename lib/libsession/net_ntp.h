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
 * net_ntp -- which servers the net VM's ntpd asks (see
 * doc/open-questions.html): the applied lease's option 42, each server
 * held to net_dns_ok as a resolver is.  The net VM's PID 1 decides, and
 * starts swm-ntp on the list (bin/swm-ntp).  No NTP is parsed here.
 */

#ifndef _NET_NTP_H_
#define _NET_NTP_H_

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/net_dhcp.h"	/* NET_DHCP_NTP_MAX */

/* The net VM's ntpd's uid (_ntp, bin/swm-ntp), which its output rules name. */
#define NET_NTP_UID	123

struct net_dhcp;

/*
 * The servers wanted now: the applied lease's option 42 servers that pass
 * net_dns_ok against it, in its order, into want (host order); none with
 * no lease.  The count, 0..NET_DHCP_NTP_MAX; *refused is the first
 * address refused on the way (0: none), for the log.
 */
int	net_ntp_want(const struct net_dhcp *nd, uint32_t *want,
	    uint32_t *refused);

/*
 * swm-ntp's -f list for n servers (host order): "a.b.c.d[,a.b.c.d...]".
 * 0, or -1 when it does not fit in len or n is 0 or past
 * NET_DHCP_NTP_MAX.
 */
int	net_ntp_list(const uint32_t *a, int n, char *buf, size_t len);

#endif
