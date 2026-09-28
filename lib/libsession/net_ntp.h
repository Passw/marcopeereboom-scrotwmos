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
 * see below): the operator's net_ntp (dom0.conf),
 * else the applied lease's option 42, each server held to net_dns_ok as a
 * resolver is.  The net VM's PID 1 decides, and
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
struct stat;

/*
 * net_ntp as the config gives it, decided for the monitor as
 * net_dns_conf decides net_dns: found is conf_early's result for the key,
 * v its value and st the file it read; uplink whether a net_uplink was
 * read, from upst.  0: none (absent, or no net_uplink).  1: a (host order)
 * and *n -- 1..NET_DHCP_NTP_MAX addresses, "," between, no space, none
 * twice, each passing net_dns_ok.  -1: anything else, or another file
 * than net_uplink's (the monitor starts no trunk).
 */
int	net_ntp_conf(int found, const char *v, const struct stat *st,
	    int uplink, const struct stat *upst, uint32_t *a, int *n);

/*
 * The servers wanted now, into want (host order), in order: with no bound
 * lease, none -- there is no route, and a start would spend the boot's
 * one step.  Then conf's nconf servers (net_ntp) that pass net_dns_ok
 * against the lease -- none passing is none, never the lease's -- or,
 * with nconf 0, the lease's option 42 servers that do.  The count,
 * 0..NET_DHCP_NTP_MAX; *refused is the first address refused on the way
 * (0: none), for the log.
 */
int	net_ntp_want(const uint32_t *conf, int nconf,
	    const struct net_dhcp *nd, uint32_t *want, uint32_t *refused);

/*
 * swm-ntp's -f list for n servers (host order): "a.b.c.d[,a.b.c.d...]".
 * 0, or -1 when it does not fit in len or n is 0 or past
 * NET_DHCP_NTP_MAX.
 */
int	net_ntp_list(const uint32_t *a, int n, char *buf, size_t len);

#endif
