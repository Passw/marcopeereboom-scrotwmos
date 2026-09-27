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

#ifndef _NET_CHAN_H_
#define _NET_CHAN_H_

/*
 * net_chan -- the monitor's net channel to the compositor
 * -- the one asynchronous path
 * from the monitor to the compositor, beside the helper wire, which
 * stays request and reply.  The monitor plans the net VM's ports; the
 * compositor relays the plan on the trunk's bus (net_relay.h) and what
 * the agent answers back.  Fixed records, one release, no version, over
 * the switch's record transport (net_rec_send, net_rec_recv in
 * net_switch.h: never blocking; errno EAGAIN, the peer gone, EPROTO).
 * Each record names the trunk's generation, bumped at each start, each
 * kill and each reap (net_trunk.h), so nothing from one trunk is taken
 * for the next's.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */

#define NET_CHAN_TRUNK		1	/* M->C: the trunk's bus end, SCM_RIGHTS */
#define NET_CHAN_ADD		2	/* M->C: tag, addr (host order) */
#define NET_CHAN_DEL		3	/* M->C: tag */
#define NET_CHAN_READY		4	/* C->M: the trunk's handshake done */
#define NET_CHAN_DROPPED	5	/* C->M: tag, as the agent answered */
#define NET_CHAN_LOST		6	/* C->M: the trunk's bus closed */
#define NET_CHAN_TIME		7	/* C->M: tag the op, addr d (net_time.h) */

/*
 * The most records either end reads in one wakeup: every port's ADD and
 * DEL and two more.  A peer that writes without a pause holds the other's
 * loop no longer.
 */
#define NET_CHAN_BURST		(2 * NET_SWITCH_PORTS + 2)

struct net_chan_rec {
	uint64_t	op;	/* NET_CHAN_*, never 0 */
	uint64_t	gen;	/* the trunk's generation, never 0 */
	uint64_t	tag;	/* ADD, DEL, DROPPED: 1..NET_SWITCH_PORTS;
				 * TIME: NET_TIME_OFFSET or _STEP */
	uint64_t	addr;	/* ADD: net_tap_plan(tag)'s guest end;
				 * TIME: d, int64_t two's complement */
};
_Static_assert(sizeof(struct net_chan_rec) == 32 &&
    offsetof(struct net_chan_rec, op) == 0 &&
    offsetof(struct net_chan_rec, gen) == 8 &&
    offsetof(struct net_chan_rec, tag) == 16 &&
    offsetof(struct net_chan_rec, addr) == 24,
    "the net channel's record, both ends");

/*
 * The pair, made once, at the monitor's start: SOCK_SEQPACKET and
 * close-on-exec both ends; sv[0] the monitor's, which takes no
 * descriptor (SO_PASSRIGHTS off, Linux 6.16), sv[1] the compositor's,
 * which takes the trunk's bus.  0, or -1 with errno and nothing open: a
 * kernel before 6.16 (ENOPROTOOPT, EINVAL) makes no trunk.
 */
int	net_chan_pair(int sv[2]);

/*
 * Whether a record, with fd as it came (-1 for none), is one the
 * compositor takes: TRUNK with a descriptor, ADD at the tag's plan, DEL;
 * gen never 0; a tag 1..NET_SWITCH_PORTS where one is used; every field
 * an op does not use 0.  And one the monitor takes: READY, DROPPED,
 * LOST, TIME of either op and any d, the same rules, never a
 * descriptor.  1 or 0.
 */
int	net_chan_comp_valid(const struct net_chan_rec *r, int fd);
int	net_chan_mon_valid(const struct net_chan_rec *r, int fd);

#endif
