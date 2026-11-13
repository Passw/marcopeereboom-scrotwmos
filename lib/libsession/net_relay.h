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

#ifndef _NET_RELAY_H_
#define _NET_RELAY_H_

/*
 * net_relay -- the compositor's rules for the net VM's bus
 * (see below).  The compositor relays the
 * monitor's port plan (mon_sync.h) to the net VM's agent and relays back
 * what it asked for, composing nothing: the agent's handshake, as READY,
 * and a NET_PORT_DROPPED for each DEL it relayed in this generation,
 * once.  Anything else from the trunk -- a surface, a second ACK, a
 * DROPPED it did not ask for -- closes the trunk's bus, and the
 * compositor tells the monitor, which kills the trunk.  The rules live
 * here, apart from the compositor's loop, so a table can test them.
 */

#include <stdint.h>

#include "lib/libbus/bus_conn.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */

struct net_relay {
	uint64_t	gen;	/* the trunk's, from its TRUNK record */
	uint64_t	dels;	/* bit tag - 1: a DEL relayed, not answered */
	int		ready;	/* the handshake taken, minor 8 or more */
	int		timed;	/* a NET_TIME relayed, at time_ms */
	uint64_t	time_ms;
	uint64_t	drops;	/* NET_TIMEs dropped since, for the log */
	/*
	 * The net VM's Wi-Fi as it last said it (minor 10): its scan and
	 * its link, for F5 and the monitor's match; zeros before.
	 */
	struct bus_net_wifi_scan	wifi_scan;
	struct bus_net_wifi_link	wifi_link;
	/* The uplink's lease as it last said it (minor 10), for F5. */
	struct bus_net_uplink		uplink;
	/*
	 * Its counters, the last two it said (minor 13), for F5's network
	 * top: nstats of them, 0 to 2, stats the newer.
	 */
	struct bus_net_stats		stats;
	struct bus_net_stats		stats_was;
	int				nstats;
};
_Static_assert(NET_SWITCH_PORTS <= 64, "dels holds a bit a tag");

/* A new trunk bus, of generation gen: nothing relayed, not ready. */
void	net_relay_trunk(struct net_relay *r, uint64_t gen);

/*
 * Whether fd, as the monitor's TRUNK brought it, can be the trunk's bus:
 * a stream socket whose end takes no descriptor (SO_PASSRIGHTS off) --
 * the monitor made it so; checked again by the process that parses what
 * comes out of it.  1 or 0.
 */
int	net_relay_bus_valid(int fd);

/*
 * A record from the monitor, checked (mon_sync_comp_valid), not TRUNK:
 * 1 with *out the NET_PORT_ADD or NET_PORT_DEL to send on the trunk's
 * bus (a DEL is remembered in dels); 0, nothing to send, for a record of
 * another generation or one before READY (the monitor sends a port only
 * after it).
 */
int	net_relay_from_mon(struct net_relay *r, const struct mon_sync_rec *in,
	    struct bus_msg *out);

/*
 * A message the trunk's bus received (bus_conn_recv_nb on c): before
 * READY, only a HELLO_ACK that bus_conn_hello_take takes, from a peer at
 * minor 13 (BUS_MINOR_NET_STATS: its NET_STATS has the NICs) or more,
 * which gives READY; after, only
 * a NET_PORT_DROPPED of a tag in dels, which is cleared and gives
 * DROPPED; or a NET_TIME that bus_msg_validate_net_time takes (minor 3,
 * which 8 holds), which gives TIME; or a NET_WIFI_SCAN or NET_WIFI_LINK
 * the bus takes, kept in wifi_scan or wifi_link, or a NET_STATS, kept
 * in stats (the one before in stats_was), which give nothing (0)
 * -- one per NET_RELAY_TIME_MS by now
 * (ms of CLOCK_BOOTTIME, the monitor's clock); one sooner is dropped (0) and
 * counted in drops, never queued, so no flood of them fills the sync
 * channel ahead of READY and DROPPED, and a burst after the compositor
 * was away costs nothing but the record.  1 with *out that
 * record for the monitor; 0, nothing; -1 for anything else: close the
 * trunk's bus and send LOST.
 */
#define NET_RELAY_TIME_MS	32000
int	net_relay_from_trunk(struct net_relay *r, struct bus_conn *c,
	    const struct bus_msg *m, uint64_t now, struct mon_sync_rec *out);

/*
 * A port's rates, the uplink's (tag 0), or NIC n's (NET_RELAY_NIC(n)),
 * from the last two NET_STATS: KiB and packets a second each way, as the
 * session sees them, and the drops counted now; each NET_RATE_NONE when
 * not known -- fewer than two samples, the device not in both or not the
 * same device (its ifindex), the time not gone forward, or a counter gone
 * back: a reset, not a wrap, as a uint64_t wraps only past 2^63 of a
 * delta.  0 when the port, uplink or NIC is counted in the newer sample,
 * -1 when not.  NET_RELAY_KEYS: every tag and NIC.
 */
#define NET_RELAY_NIC(n)	(NET_SWITCH_PORTS + 1 + (n))
#define NET_RELAY_KEYS		NET_RELAY_NIC(BUS_NET_STATS_NICS)
#define NET_RATE_NONE	(-1)
struct net_rate {
	int		rx_kib;
	int		tx_kib;
	int		rx_pps;
	int		tx_pps;
	long long	drops;
	uint64_t	ifindex;	/* the newer sample's; 0 none */
};
int	net_relay_rate(const struct net_relay *r, uint32_t tag,
	    struct net_rate *out);

/*
 * The NIC of the newer NET_STATS at at, its PCI function in the net VM
 * (slot << 3 | function), as NET_STATUS of the trunk of generation gen
 * names each of the trunk's: its index; -1 when the net VM has no device
 * of it, or the relay's trunk is another's, whose functions sit elsewhere.
 */
int	net_relay_nic(const struct net_relay *r, uint64_t gen, uint64_t at);

/*
 * One counter's rate: (now - was) a second over ms, by unit (1024: KiB;
 * 1: packets), capped at INT_MAX; NET_RATE_NONE for ms 0, ms past
 * NET_RATE_MS_MAX (the net VM's clock, which says it, is not trusted to
 * keep ms * 1000 in 64 bits), or a delta past 2^63, a counter gone
 * back.  Modulo 2^64: a counter that wrapped is a small delta.
 */
#define NET_RATE_MS_MAX	3600000ULL	/* an hour between samples */
int	net_rate_of(uint64_t was, uint64_t now, uint64_t ms, uint64_t unit);

/* A LOST record of the relay's generation, for the monitor. */
void	net_relay_lost(const struct net_relay *r, struct mon_sync_rec *out);

#endif
