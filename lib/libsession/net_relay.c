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

#include <sys/socket.h>

#include <limits.h>
#include <string.h>

#include "lib/libsession/net_relay.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/session.h"	/* SESSION_REACH_* */

_Static_assert(BUS_NET_TIME_OFFSET == NET_TIME_OFFSET &&
    BUS_NET_TIME_STEP == NET_TIME_STEP, "the time ops, bus and channel");
_Static_assert(BUS_NET_REACH_GUEST == SESSION_REACH_GUEST &&
    BUS_NET_REACH_LAN == SESSION_REACH_LAN &&
    BUS_NET_REACH_FULL == SESSION_REACH_FULL, "the reach, bus and channel");
_Static_assert(BUS_NET_UPLINK_NONE == MON_SYNC_UPLINK_NONE &&
    BUS_NET_UPLINK_LEASE == MON_SYNC_UPLINK_LEASE,
    "the uplink's lease, bus and channel");

void
net_relay_trunk(struct net_relay *r, uint64_t gen)
{
	r->gen = gen;
	memset(r->dels, 0, sizeof(r->dels));
	r->ready = 0;
	r->timed = 0;
	r->time_ms = 0;
	r->drops = 0;
	/* A new net VM says its Wi-Fi and its lease again: none kept. */
	memset(&r->wifi_scan, 0, sizeof(r->wifi_scan));
	memset(&r->wifi_link, 0, sizeof(r->wifi_link));
	memset(&r->uplink, 0, sizeof(r->uplink));
	memset(&r->stats, 0, sizeof(r->stats));
	memset(&r->stats_was, 0, sizeof(r->stats_was));
	r->nstats = 0;
}

int
net_relay_bus_valid(int fd)
{
	socklen_t	len;
	int		type = 0, rights = 1;

	len = sizeof(type);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 ||
	    type != SOCK_STREAM)
		return (0);
	len = sizeof(rights);
	return (getsockopt(fd, SOL_SOCKET, SO_PASSRIGHTS, &rights,
	    &len) == 0 && rights == 0);
}

int
net_relay_from_mon(struct net_relay *r, const struct mon_sync_rec *in,
    struct bus_msg *out)
{
	memset(out, 0, sizeof(*out));
	if (in->gen != r->gen || !r->ready)
		return (0);
	if (in->op == MON_SYNC_ADD) {
		out->hdr.type = BUS_MSG_NET_PORT_ADD;
		out->hdr.len = sizeof(out->u.net_port_add);
		out->u.net_port_add.tag = in->tag;
		out->u.net_port_add.addr = in->addr;
		out->u.net_port_add.reach = in->reach;
		return (1);
	}
	if (in->op != MON_SYNC_DEL)
		return (0);
	setbit(r->dels, in->tag - 1);
	out->hdr.type = BUS_MSG_NET_PORT_DEL;
	out->hdr.len = sizeof(out->u.net_port_del);
	out->u.net_port_del.tag = in->tag;
	return (1);
}

int
net_relay_from_trunk(struct net_relay *r, struct bus_conn *c,
    const struct bus_msg *m, uint64_t now, struct mon_sync_rec *out)
{
	uint64_t	tag;

	memset(out, 0, sizeof(*out));
	out->gen = r->gen;
	if (!r->ready) {
		if (bus_conn_hello_take(c, m) != 0 ||
		    c->peer_minor < BUS_MINOR_NET_STATS)
			return (-1);
		r->ready = 1;
		out->op = MON_SYNC_READY;
		return (1);
	}
	if (m->hdr.type == BUS_MSG_NET_TIME) {
		if (bus_msg_validate_net_time(&m->u.net_time) != 0)
			return (-1);
		if (r->timed && now - r->time_ms < NET_RELAY_TIME_MS) {
			r->drops++;
			return (0);
		}
		r->timed = 1;
		r->time_ms = now;
		out->op = MON_SYNC_TIME;
		out->tag = m->u.net_time.op;
		out->addr = m->u.net_time.ns;
		return (1);
	}
	if (m->hdr.type == BUS_MSG_NET_UPLINK) {
		if (bus_msg_validate_net_uplink(&m->u.net_uplink) != 0)
			return (-1);
		r->uplink = m->u.net_uplink;
		out->op = MON_SYNC_UPLINK;
		out->tag = m->u.net_uplink.state;
		return (1);
	}
	/* The Wi-Fi's: kept, the newest, for F5 and the monitor's match. */
	if (m->hdr.type == BUS_MSG_NET_WIFI_SCAN) {
		if (bus_msg_validate_net_wifi_scan(&m->u.net_wifi_scan) != 0)
			return (-1);
		r->wifi_scan = m->u.net_wifi_scan;
		return (0);
	}
	if (m->hdr.type == BUS_MSG_NET_WIFI_LINK) {
		if (bus_msg_validate_net_wifi_link(&m->u.net_wifi_link) != 0)
			return (-1);
		r->wifi_link = m->u.net_wifi_link;
		/* A radio off scans nothing: its last scan is gone too. */
		if (r->wifi_link.state == BUS_WIFI_LINK_DOWN)
			memset(&r->wifi_scan, 0, sizeof(r->wifi_scan));
		return (0);
	}
	/* The counters: the last two, for F5's rates. */
	if (m->hdr.type == BUS_MSG_NET_STATS) {
		if (bus_msg_validate_net_stats(&m->u.net_stats) != 0)
			return (-1);
		r->stats_was = r->stats;
		r->stats = m->u.net_stats;
		if (r->nstats < 2)
			r->nstats++;
		return (0);
	}
	if (m->hdr.type != BUS_MSG_NET_PORT_DROPPED ||
	    bus_msg_validate_net_port_dropped(&m->u.net_port_dropped,
	    NET_SWITCH_PORTS) != 0)
		return (-1);
	tag = m->u.net_port_dropped.tag;
	if (isclr(r->dels, tag - 1))
		return (-1);
	clrbit(r->dels, tag - 1);
	out->op = MON_SYNC_DROPPED;
	out->tag = tag;
	return (1);
}

_Static_assert(NET_SWITCH_PORTS == BUS_NET_STATS_PORTS,
    "NET_STATS has a count a port");

int
net_rate_of(uint64_t was, uint64_t now, uint64_t ms, uint64_t unit)
{
	uint64_t	d = now - was, v;

	if (ms == 0 || ms > NET_RATE_MS_MAX || d > INT64_MAX)
		return (NET_RATE_NONE);
	d /= unit;
	if (d / ms > INT_MAX / 1000)
		return (INT_MAX);
	/* d * 1000 / ms, without the product's overflow. */
	v = d / ms * 1000 + d % ms * 1000 / ms;
	return (v > INT_MAX ? INT_MAX : (int)v);
}

int
net_relay_rate(const struct net_relay *r, uint32_t tag,
    struct net_rate *out)
{
	const struct bus_net_count	*now, *was;
	int				 in_now, in_was;
	uint64_t			 ms;

	out->rx_kib = out->tx_kib = NET_RATE_NONE;
	out->rx_pps = out->tx_pps = NET_RATE_NONE;
	out->drops = NET_RATE_NONE;
	out->ifindex = 0;
	if (tag >= NET_RELAY_KEYS || r->nstats < 1)
		return (-1);
	if (tag == 0) {
		now = &r->stats.up;
		was = &r->stats_was.up;
		in_now = r->stats.uplink == 1;
		in_was = r->stats_was.uplink == 1;
	} else if (tag >= NET_RELAY_NIC(0)) {
		tag -= NET_RELAY_NIC(0);
		now = &r->stats.nic[tag].c;
		was = &r->stats_was.nic[tag].c;
		in_now = now->ifindex != 0;
		in_was = was->ifindex != 0;
	} else {
		now = &r->stats.port[tag - 1];
		was = &r->stats_was.port[tag - 1];
		in_now = isset(r->stats.held, tag - 1) != 0;
		in_was = isset(r->stats_was.held, tag - 1) != 0;
	}
	if (!in_now)
		return (-1);
	out->ifindex = now->ifindex;
	out->drops = now->drops > LLONG_MAX ? LLONG_MAX :
	    (long long)now->drops;
	if (r->nstats < 2 || !in_was || was->ifindex != now->ifindex ||
	    r->stats.ms <= r->stats_was.ms)
		return (0);
	ms = r->stats.ms - r->stats_was.ms;
	out->rx_kib = net_rate_of(was->rx_bytes, now->rx_bytes, ms, 1024);
	out->tx_kib = net_rate_of(was->tx_bytes, now->tx_bytes, ms, 1024);
	out->rx_pps = net_rate_of(was->rx_pkts, now->rx_pkts, ms, 1);
	out->tx_pps = net_rate_of(was->tx_pkts, now->tx_pkts, ms, 1);
	return (0);
}

int
net_relay_nic(const struct net_relay *r, uint64_t gen, uint64_t at)
{
	uint64_t	i;

	for (i = 0; gen == r->gen && r->nstats > 0 && i < r->stats.nnic; i++)
		if (r->stats.nic[i].at == at)
			return ((int)i);
	return (-1);
}

void
net_relay_lost(const struct net_relay *r, struct mon_sync_rec *out)
{
	memset(out, 0, sizeof(*out));
	out->op = MON_SYNC_LOST;
	out->gen = r->gen;
}
