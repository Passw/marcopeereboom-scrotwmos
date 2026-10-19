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
 * gfxvm_agent -- the gfx VM's reader of its trunk; gfxvm_agent.h says
 * what it keeps and what it answers.
 */

#include "lib/libsession/gfxvm_agent.h"

#include <stdio.h>
#include <string.h>

static void
say_tag(const struct gfxvm_agent *a, const char *what, uint32_t tag)
{
	char	line[96];

	if (a->say == NULL)
		return;
	(void)snprintf(line, sizeof(line), "gfx: tag %u: %s\n", tag, what);
	a->say(line);
}

void
gfxvm_agent_init(struct gfxvm_agent *a, void (*say)(const char *))
{
	memset(a, 0, sizeof(*a));
	a->say = say;
}

/* The END of tag, as a record, at out. */
static size_t
put_end(uint8_t *out, uint32_t tag)
{
	struct {
		struct vgt_hdr	h;
		struct vgt_end	m;
	} r;

	memset(&r, 0, sizeof(r));
	r.h.word = VGT_WORD(VGT_CHAN_TRUNK, tag);
	r.h.len = sizeof(r.m);
	r.m.hdr.type = VGT_END;
	r.m.hdr.len = sizeof(r.m);
	memcpy(out, &r, sizeof(r));
	return (sizeof(r));
}

/* A trunk message of the VMM's: ADD or DEL.  0, or -1. */
static int
trunk_msg(struct gfxvm_agent *a, uint32_t tag)
{
	struct vgt_add	add;
	uint32_t	s = tag % GFXVM_SLOTS;

	switch (vgt_check(a->msg, a->hdr.len)) {
	case VGT_ADD:
		memcpy(&add, a->msg, sizeof(add));
		/* A tag new at each ADD, never one the slot had (decision 22). */
		if (add.slot != s + 1 || a->slot[s].live || add.ram == 0 ||
		    (a->slot[s].seen && tag <= a->slot[s].tag))
			return (-1);
		a->slot[s].seen = 1;
		a->slot[s].tag = tag;
		a->slot[s].live = 1;
		a->slot[s].ended = 0;
		say_tag(a, "added", tag);
		return (0);
	case VGT_DEL:
		if (!a->slot[s].live || a->slot[s].tag != tag)
			return (-1);
		a->slot[s].live = 0;
		say_tag(a, "deleted", tag);
		return (0);
	default:
		return (-1);
	}
}

/* One whole record.  0, or -1; *k the bytes put at out. */
static int
record(struct gfxvm_agent *a, uint8_t *out, size_t room, size_t *k)
{
	uint32_t	chan, tag, s;

	*k = 0;
	chan = a->hdr.word >> VGT_CHAN_SHIFT;
	tag = a->hdr.word & VGT_TAG_MASK;
	s = tag % GFXVM_SLOTS;
	if (chan == VGT_CHAN_TRUNK)
		return (trunk_msg(a, tag));
	if (chan != VGT_CHAN_WIRE || !a->slot[s].live ||
	    a->slot[s].tag != tag ||
	    !vgt_client_type(vgw_check(a->msg, a->hdr.len)))
		return (-1);
	if (a->slot[s].ended)
		return (0);
	if (room < GFXVM_AGENT_OUT)
		return (-1);
	*k = put_end(out, tag);
	a->slot[s].ended = 1;
	say_tag(a, "no vmm-gfx: its END", tag);
	return (0);
}

int
gfxvm_agent_feed(struct gfxvm_agent *a, const uint8_t *p, size_t n,
    uint8_t *out, size_t room, size_t *outn)
{
	size_t	k;

	*outn = 0;
	while (n > 0) {
		if (a->got < sizeof(a->hdr)) {
			k = sizeof(a->hdr) - a->got;
			if (k > n)
				k = n;
			memcpy((uint8_t *)&a->hdr + a->got, p, k);
			a->got += (uint32_t)k;
			p += k;
			n -= k;
			if (a->got == sizeof(a->hdr) &&
			    (a->hdr.len == 0 || a->hdr.len > VGT_MSG_MAX))
				return (-1);
			continue;
		}
		k = sizeof(a->hdr) + a->hdr.len - a->got;
		if (k > n)
			k = n;
		memcpy(a->msg + a->got - sizeof(a->hdr), p, k);
		a->got += (uint32_t)k;
		p += k;
		n -= k;
		if (a->got < sizeof(a->hdr) + a->hdr.len)
			continue;
		a->got = 0;
		if (record(a, out + *outn, room - *outn, &k) != 0)
			return (-1);
		*outn += k;
	}
	return (0);
}
