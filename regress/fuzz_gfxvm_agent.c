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
 * fuzz_gfxvm_agent -- the gfx VM's reader of its trunk
 * (lib/libsession/gfxvm_agent.c; doc/design-gfx-vm.md) under
 * libFuzzer.  The input's first byte is a chunk size; the rest is the
 * trunk as read, fed in chunks of that size, with the room
 * GFXVM_AGENT_ROOM promises.  It must never read out of bounds, never
 * crash, and keep its promises: what it puts is within that room, each
 * answer an END, and no tag's END twice in the whole input.  A promise
 * broken is abort(); a refusal ends the input, as it ends the agent.
 */

#include "lib/libsession/gfxvm_agent.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint8_t	out[GFXVM_AGENT_ROOM(65536)];

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static struct gfxvm_agent	a;
	struct vgt_hdr			h;
	struct vgt_end			e;
	static uint32_t			ended[4096];
	size_t				chunk, k, nout, i, j, room, nended = 0;
	uint32_t			tag;

	if (size < 1)
		return (0);
	gfxvm_agent_init(&a, NULL);
	chunk = (size_t)data[0] + 1;
	data++;
	size--;
	while (size > 0) {
		k = size < chunk ? size : chunk;
		room = GFXVM_AGENT_ROOM(k);
		if (room > sizeof(out))
			abort();
		if (gfxvm_agent_feed(&a, data, k, out, room, &nout) != 0)
			break;		/* the agent ends: nothing more read */
		if (nout > room || nout % GFXVM_AGENT_OUT != 0)
			abort();
		for (i = 0; i < nout; i += GFXVM_AGENT_OUT) {
			memcpy(&h, out + i, sizeof(h));
			memcpy(&e, out + i + sizeof(h), sizeof(e));
			if (h.word >> VGT_CHAN_SHIFT != VGT_CHAN_TRUNK ||
			    h.len != sizeof(e) ||
			    vgt_check((const uint8_t *)&e, sizeof(e)) !=
			    VGT_END)
				abort();
			/* Each tag's END once, across every feed. */
			tag = h.word & VGT_TAG_MASK;
			for (j = 0; j < nended; j++)
				if (ended[j] == tag)
					abort();
			if (nended < sizeof(ended) / sizeof(ended[0]))
				ended[nended++] = tag;
		}
		data += k;
		size -= k;
	}
	return (0);
}
