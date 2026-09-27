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

#ifndef _MON_SYNC_H_
#define _MON_SYNC_H_

/*
 * mon_sync -- the monitor's sync channel to the compositor
 * (doc/open-questions.html #open-chan): what the monitor says unprompted
 * that is never lost unseen, each record acted on as it is read.  "Sync" is
 * that promise, not a blocking call: neither end ever blocks on it.  It
 * is the one asynchronous path from the monitor to the compositor,
 * beside the helper wire, which stays request and reply.  It carries the
 * net VM's port plan (#open-netvm, 5d): the monitor plans the ports; the
 * compositor relays the plan on the trunk's bus (net_relay.h) and what
 * the agent answers back.  Nothing is lost unseen: the monitor holds an
 * ADD or a DEL until there is room, and a TRUNK it cannot send restarts
 * the trunk; the compositor does not hold its answers: a READY or a
 * DROPPED it cannot send is lost, which the monitor's deadline
 * (net_trunk_overdue) turns into a restart, and a lost LOST, the trunk's
 * halt on its bus's hang-up.  Fixed records, one release, no version, over
 * the switch's record transport (net_rec_send, net_rec_recv in
 * net_switch.h: never blocking; errno EAGAIN, the peer gone, EPROTO).
 * Each record names the trunk's generation, bumped at each start, each
 * kill and each reap (net_trunk.h), so nothing from one trunk is taken
 * for the next's.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */

#define MON_SYNC_TRUNK		1	/* M->C: the trunk's bus end, SCM_RIGHTS */
#define MON_SYNC_ADD		2	/* M->C: tag, addr (host order) */
#define MON_SYNC_DEL		3	/* M->C: tag */
#define MON_SYNC_READY		4	/* C->M: the trunk's handshake done */
#define MON_SYNC_DROPPED	5	/* C->M: tag, as the agent answered */
#define MON_SYNC_LOST		6	/* C->M: the trunk's bus closed */
#define MON_SYNC_TIME		7	/* C->M: tag the op, addr d (net_time.h) */

/*
 * The most records either end reads in one wakeup: every port's ADD and
 * DEL and two more.  A peer that writes without a pause holds the other's
 * loop no longer.
 */
#define MON_SYNC_BURST		(2 * NET_SWITCH_PORTS + 2)

struct mon_sync_rec {
	uint64_t	op;	/* MON_SYNC_*, never 0 */
	uint64_t	gen;	/* the trunk's generation, never 0 */
	uint64_t	tag;	/* ADD, DEL, DROPPED: 1..NET_SWITCH_PORTS;
				 * TIME: NET_TIME_OFFSET or _STEP */
	uint64_t	addr;	/* ADD: net_tap_plan(tag)'s guest end;
				 * TIME: d, int64_t two's complement */
};
_Static_assert(sizeof(struct mon_sync_rec) == 32 &&
    offsetof(struct mon_sync_rec, op) == 0 &&
    offsetof(struct mon_sync_rec, gen) == 8 &&
    offsetof(struct mon_sync_rec, tag) == 16 &&
    offsetof(struct mon_sync_rec, addr) == 24,
    "the sync channel's record, both ends");

/*
 * The pair, made once, at the monitor's start: SOCK_SEQPACKET and
 * close-on-exec both ends; sv[0] the monitor's, which takes no
 * descriptor (SO_PASSRIGHTS off, Linux 6.16), sv[1] the compositor's,
 * which takes the trunk's bus.  0, or -1 with errno and nothing open
 * (ENOPROTOOPT on a kernel before 6.16); on -1 privsep does not start.
 */
int	mon_sync_pair(int sv[2]);

/*
 * Whether a record, with fd as it came (-1 for none), is one the
 * compositor takes: TRUNK with a descriptor, ADD at the tag's plan, DEL;
 * gen never 0; a tag 1..NET_SWITCH_PORTS where one is used; every field
 * an op does not use 0.  And one the monitor takes: READY, DROPPED,
 * LOST, TIME of either op and any d, the same rules, never a
 * descriptor.  1 or 0.
 */
int	mon_sync_comp_valid(const struct mon_sync_rec *r, int fd);
int	mon_sync_mon_valid(const struct mon_sync_rec *r, int fd);

#endif
