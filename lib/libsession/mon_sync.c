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

#include <errno.h>
#include <unistd.h>

#include "lib/libsession/alert.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS, SO_PASSRIGHTS */
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/session.h"	/* SESSION_REACH_* */
#include "lib/libsession/world_mark.h"

int
mon_sync_pair(int sv[2])
{
	return (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv));
}

/* A tag the switch has a port for; each such tag has a plan. */
_Static_assert(NET_SWITCH_PORTS < NET_TAP_MAX_INDEX,
    "every port's tag plans (net_tap_plan)");
static int
chan_tag(uint64_t tag)
{
	return (tag >= 1 && tag <= NET_SWITCH_PORTS);
}

/* A trunk's generation: never 0, never MON_SYNC_GEN_NONE. */
static int
chan_gen(uint64_t gen)
{
	return (gen != 0 && gen != MON_SYNC_GEN_NONE);
}

int
mon_sync_comp_valid(const struct mon_sync_rec *r, int fd)
{
	struct net_tap	nt;

	if (r->op == MON_SYNC_DEADEND)
		return (fd == -1 && r->gen == MON_SYNC_GEN_NONE &&
		    r->tag <= UINT32_MAX && alert_dead((uint32_t)r->tag) &&
		    alert_words((uint32_t)r->tag) != NULL && r->addr == 0 &&
		    r->reach == 0);
	if (r->op == MON_SYNC_DEVVM)
		return (fd != -1 && r->gen == MON_SYNC_GEN_NONE && r->tag == 0 &&
		    r->addr == 0 && r->reach == 0);
	if (r->op == MON_SYNC_MARK) {
		struct world_mark	m;

		return (fd == -1 && r->gen == MON_SYNC_GEN_NONE &&
		    world_mark_unpack(r->tag, &m) == 0 && r->addr == 0 &&
		    r->reach == 0);
	}
	/* The reach is the ADD's alone. */
	if (!chan_gen(r->gen) || (r->op != MON_SYNC_ADD && r->reach != 0))
		return (0);
	switch (r->op) {
	case MON_SYNC_TRUNK:
		return (fd != -1 && r->tag == 0 && r->addr == 0);
	case MON_SYNC_SCREEN:
		return (fd != -1 && r->tag >= MON_SYNC_SCREEN_BUS &&
		    r->tag <= MON_SYNC_SCREEN_IMPORT && r->addr == 0);
	case MON_SYNC_ADD:
		if (fd != -1 || !chan_tag(r->tag))
			return (0);
		(void)net_tap_plan((uint32_t)r->tag, &nt);	/* in range */
		return (r->addr == nt.guest_addr &&
		    r->reach >= SESSION_REACH_GUEST &&
		    r->reach <= SESSION_REACH_FULL);
	case MON_SYNC_DEL:
		return (fd == -1 && chan_tag(r->tag) && r->addr == 0);
	default:
		return (0);
	}
}

int
mon_sync_mon_valid(const struct mon_sync_rec *r, int fd)
{
	if (!chan_gen(r->gen) || fd != -1 || r->reach != 0)
		return (0);
	if (r->op == MON_SYNC_TIME)
		return (r->tag == NET_TIME_OFFSET || r->tag == NET_TIME_STEP);
	if (r->addr != 0)
		return (0);
	switch (r->op) {
	case MON_SYNC_READY:
	case MON_SYNC_LOST:
		return (r->tag == 0);
	case MON_SYNC_DROPPED:
		return (chan_tag(r->tag));
	case MON_SYNC_UPLINK:
		return (r->tag == MON_SYNC_UPLINK_NONE ||
		    r->tag == MON_SYNC_UPLINK_LEASE);
	default:
		return (0);
	}
}
