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

#include "bus/bus_msg.h"

#include <stddef.h>

struct msg_info {
	uint64_t	type;
	uint64_t	payload_len;
	const char	*name;
};

static const struct msg_info msg_table[] = {
	{ BUS_MSG_HELLO,		sizeof(struct bus_hello),
	    "HELLO" },
	{ BUS_MSG_HELLO_ACK,		sizeof(struct bus_hello_ack),
	    "HELLO_ACK" },
	{ BUS_MSG_PING,			0,
	    "PING" },
	{ BUS_MSG_PONG,			0,
	    "PONG" },
	{ BUS_MSG_SHUTDOWN,		0,
	    "SHUTDOWN" },
	{ BUS_MSG_SURFACE_CREATE,	sizeof(struct bus_surface_create),
	    "SURFACE_CREATE" },
	{ BUS_MSG_SURFACE_DAMAGE,	sizeof(struct bus_surface_damage),
	    "SURFACE_DAMAGE" },
	{ BUS_MSG_SURFACE_RESIZE,	sizeof(struct bus_surface_resize),
	    "SURFACE_RESIZE" },
	{ BUS_MSG_SURFACE_DESTROY,	sizeof(struct bus_surface_destroy),
	    "SURFACE_DESTROY" },
	{ BUS_MSG_KEY,			sizeof(struct bus_key),
	    "KEY" },
	{ BUS_MSG_POINTER,		sizeof(struct bus_pointer),
	    "POINTER" },
	{ BUS_MSG_ENTER,		sizeof(struct bus_enter_leave),
	    "ENTER" },
	{ BUS_MSG_LEAVE,		sizeof(struct bus_enter_leave),
	    "LEAVE" },
	{ BUS_MSG_CLIP_OFFER,		sizeof(struct bus_clip_offer),
	    "CLIP_OFFER" },
	{ BUS_MSG_CLIP_REQUEST,		sizeof(struct bus_clip_request),
	    "CLIP_REQUEST" },
	{ BUS_MSG_CLIP_DATA,		sizeof(struct bus_clip_data),
	    "CLIP_DATA" },
	{ BUS_MSG_CLIP_DENY,		sizeof(struct bus_clip_deny),
	    "CLIP_DENY" },
};

#define MSG_TABLE_LEN	(sizeof(msg_table) / sizeof(msg_table[0]))

static const struct msg_info *
msg_lookup(uint64_t type)
{
	size_t	i;

	for (i = 0; i < MSG_TABLE_LEN; i++) {
		if (msg_table[i].type == type)
			return (&msg_table[i]);
	}
	return (NULL);
}

uint64_t
bus_msg_payload_len(uint64_t type, int *valid)
{
	const struct msg_info	*mi;

	mi = msg_lookup(type);
	if (mi == NULL) {
		if (valid != NULL)
			*valid = 0;
		return (0);
	}
	if (valid != NULL)
		*valid = 1;
	return (mi->payload_len);
}

const char *
bus_msg_type_name(uint64_t type)
{
	const struct msg_info	*mi;

	mi = msg_lookup(type);
	if (mi == NULL)
		return ("UNKNOWN");
	return (mi->name);
}

int
bus_msg_validate(const struct bus_hdr *hdr, uint64_t max_len)
{
	const struct msg_info	*mi;

	if (hdr == NULL)
		return (-1);

	mi = msg_lookup(hdr->type);
	if (mi == NULL)
		return (-1);

	/* Payload length must match exactly. */
	if (hdr->len != mi->payload_len)
		return (-1);

	/* Reject oversized messages. */
	if (hdr->len > max_len)
		return (-1);

	return (0);
}
