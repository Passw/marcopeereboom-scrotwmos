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

#include "lib/libsession/net_chan.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS, SO_PASSRIGHTS */
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_time.h"

int
net_chan_pair(int sv[2])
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

int
net_chan_comp_valid(const struct net_chan_rec *r, int fd)
{
	struct net_tap	nt;

	if (r->gen == 0)
		return (0);
	switch (r->op) {
	case NET_CHAN_TRUNK:
		return (fd != -1 && r->tag == 0 && r->addr == 0);
	case NET_CHAN_ADD:
		if (fd != -1 || !chan_tag(r->tag))
			return (0);
		(void)net_tap_plan((uint32_t)r->tag, &nt);	/* in range */
		return (r->addr == nt.guest_addr);
	case NET_CHAN_DEL:
		return (fd == -1 && chan_tag(r->tag) && r->addr == 0);
	default:
		return (0);
	}
}

int
net_chan_mon_valid(const struct net_chan_rec *r, int fd)
{
	if (r->gen == 0 || fd != -1)
		return (0);
	if (r->op == NET_CHAN_TIME)
		return (r->tag == NET_TIME_OFFSET || r->tag == NET_TIME_STEP);
	if (r->addr != 0)
		return (0);
	switch (r->op) {
	case NET_CHAN_READY:
	case NET_CHAN_LOST:
		return (r->tag == 0);
	case NET_CHAN_DROPPED:
		return (chan_tag(r->tag));
	default:
		return (0);
	}
}
