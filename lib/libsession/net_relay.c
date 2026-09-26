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

#include <string.h>

#include "lib/libsession/net_relay.h"

void
net_relay_trunk(struct net_relay *r, uint64_t gen)
{
	r->gen = gen;
	r->dels = 0;
	r->ready = 0;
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
net_relay_from_mon(struct net_relay *r, const struct net_chan_rec *in,
    struct bus_msg *out)
{
	memset(out, 0, sizeof(*out));
	if (in->gen != r->gen || !r->ready)
		return (0);
	if (in->op == NET_CHAN_ADD) {
		out->hdr.type = BUS_MSG_NET_PORT_ADD;
		out->hdr.len = sizeof(out->u.net_port_add);
		out->u.net_port_add.tag = in->tag;
		out->u.net_port_add.addr = in->addr;
		return (1);
	}
	if (in->op != NET_CHAN_DEL)
		return (0);
	r->dels |= 1U << (in->tag - 1);
	out->hdr.type = BUS_MSG_NET_PORT_DEL;
	out->hdr.len = sizeof(out->u.net_port_del);
	out->u.net_port_del.tag = in->tag;
	return (1);
}

int
net_relay_from_trunk(struct net_relay *r, struct bus_conn *c,
    const struct bus_msg *m, struct net_chan_rec *out)
{
	uint64_t	tag;

	memset(out, 0, sizeof(*out));
	out->gen = r->gen;
	if (!r->ready) {
		if (bus_conn_hello_take(c, m) != 0 ||
		    c->peer_minor < BUS_MINOR_NET_PORT)
			return (-1);
		r->ready = 1;
		out->op = NET_CHAN_READY;
		return (1);
	}
	if (m->hdr.type != BUS_MSG_NET_PORT_DROPPED ||
	    bus_msg_validate_net_port_dropped(&m->u.net_port_dropped,
	    NET_SWITCH_PORTS) != 0)
		return (-1);
	tag = m->u.net_port_dropped.tag;
	if ((r->dels & 1U << (tag - 1)) == 0)
		return (-1);
	r->dels &= ~(1U << (tag - 1));
	out->op = NET_CHAN_DROPPED;
	out->tag = tag;
	return (1);
}

void
net_relay_lost(const struct net_relay *r, struct net_chan_rec *out)
{
	memset(out, 0, sizeof(*out));
	out->op = NET_CHAN_LOST;
	out->gen = r->gen;
}
