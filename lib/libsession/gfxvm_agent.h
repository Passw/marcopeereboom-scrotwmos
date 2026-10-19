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

#ifndef _GFXVM_AGENT_H_
#define _GFXVM_AGENT_H_

/*
 * gfxvm_agent -- the gfx VM's agent, its reader of the trunk
 * inside the gfx VM: the
 * records its VMM writes on /dev/vport0p2, fed as they are read, and the
 * records it answers.  Pure: it makes no system call but its log, so a
 * test and a fuzzer drive it on bytes alone, and PID 1's caged child
 * (bin/scrotwmd/guest.c) only reads and writes for it.
 *
 * It keeps each slot's tag from ADD to DEL, and answers a tag's
 * first record with its END, once: the gfx VM has no vmm-gfx yet
 * to run, and END is how a client's VMM learns its device is
 * gone.
 *
 * The records come from the gfx VM's VMM, which checked each one, so
 * one of another shape is the VMM's or a broken release's: the agent
 * ends, and the gfx VM with it.
 */

#include "vmm/vgpu_trunk.h"

#include <stddef.h>
#include <stdint.h>

struct gfxvm_agent {
	struct {
		uint32_t	tag;
		int		live;	/* ADD read, DEL not yet */
		int		ended;	/* its END written */
		int		seen;	/* a tag added: the next must be newer */
	}		 slot[GFXVM_SLOTS];
	void		(*say)(const char *line);	/* the log */
	/* The stream: the record being read. */
	uint32_t	 got;
	struct vgt_hdr	 hdr;
	uint8_t		 msg[VGT_MSG_MAX];
};

/* The records it writes for a record read, at most: one END. */
#define GFXVM_AGENT_OUT		(sizeof(struct vgt_hdr) + \
				    sizeof(struct vgt_end))
/*
 * The shortest record it takes: a DEL's, 24 bytes; a client's message,
 * whose shortest is 24, makes a longer one.  So n bytes end at most
 * n / 24 + 1 records, and the room for their answers is this.
 */
#define GFXVM_AGENT_SHORTEST	(sizeof(struct vgt_hdr) + \
				    sizeof(struct vgt_end))
#define GFXVM_AGENT_ROOM(n)	(((n) / GFXVM_AGENT_SHORTEST + 1) * \
				    GFXVM_AGENT_OUT)

_Static_assert(sizeof(struct vgt_end) <= sizeof(struct vgw_ctx_destroy) &&
    sizeof(struct vgt_end) <= sizeof(struct vgw_res_unref) &&
    sizeof(struct vgt_end) <= sizeof(struct vgw_hello),
    "a record shorter than a DEL's would outrun GFXVM_AGENT_ROOM");

/* Nothing read, no slot live. */
void	gfxvm_agent_init(struct gfxvm_agent *a, void (*say)(const char *));

/*
 * n bytes of the trunk, as read: each record whole is taken, and what
 * it answers is put in out, room bytes, *outn the bytes put; room
 * GFXVM_AGENT_ROOM(n) is always enough.  0, or -1 when a record is not
 * one the VMM writes -- a length of 0 or past VGT_MSG_MAX, a trunk
 * message not ADD or DEL or not of its size, an ADD of a slot out of
 * range or not its tag's, a second ADD of a live slot, an ADD of a
 * tag not newer than the slot's last, a DEL or a
 * record of a tag not live, a wire message that fails vgw_check or is
 * not of a type a client's VMM sends, any other channel -- or out has
 * no room: the agent ends.
 */
int	gfxvm_agent_feed(struct gfxvm_agent *a, const uint8_t *p, size_t n,
	    uint8_t *out, size_t room, size_t *outn);

#endif
