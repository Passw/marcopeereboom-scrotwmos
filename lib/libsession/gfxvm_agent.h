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
 * gfxvm_agent -- the gfx VM's agent (doc/design-gfx-vm.md, "Inside the
 * gfx VM", decisions 26 to 31): between the trunk, /dev/vport0p2, whose
 * records its VMM writes, and one vmm-gfx a tag, each on its own socket.
 * Pure: it makes no system call but through its callbacks and its log,
 * so a test and a fuzzer drive it on bytes alone; PID 1's caged child
 * (bin/scrotwmd/guest.c) reads, writes and polls for it, and PID 1 makes
 * and ends each vmm-gfx's jail when the agent asks (gfxvm_jail.h).
 *
 * At an ADD it asks for that tag's vmm-gfx; a tag that gets none, as
 * with no vmm-gfx in the image (decision 29), is ended by its END at
 * once.  Each client message goes to its tag's vmm-gfx.  Each message of
 * a vmm-gfx is held to what vmm-gfx sends -- vgw_check, CAPSET, REPLY,
 * FENCE_SIGNALED, a MAP_REPLY not OK, MAP_GEM -- and to none: the gfx
 * VM's vmm-gfx sends no descriptor.  A MAP_GEM becomes the trunk's GEM
 * record, G for the gfx VM's VMM to check (decisions 34 and 39; it
 * replaces decision 30's answer).  Anything else ends that vmm-gfx:
 * killed, its socket closed, its END written.  A vmm-gfx that hangs up,
 * or will not take a message, ends the same way.  At a DEL its vmm-gfx
 * is killed.
 *
 * The records come from the gfx VM's VMM, which checked each one, so
 * one of another shape is the VMM's or a broken release's: the agent
 * ends, and the gfx VM with it.  A vmm-gfx's bad message ends that
 * vmm-gfx alone.
 */

#include "vmm/vgpu_trunk.h"

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

/*
 * What the agent asks of the world.  spawn: the tag's vmm-gfx, made
 * by PID 1 in its jail, and the agent's end of its socket, which takes
 * descriptors, or -1.  kill: the slot's vmm-gfx ended, and its jail.
 * send: one message to a vmm-gfx, without a wait: 0, or -1 when it did
 * not take it.  close: a descriptor done with.
 */
struct gfxvm_agent_ops {
	void	*ctx;
	int	(*spawn)(void *ctx, uint32_t slot, uint32_t tag, uint64_t ram,
		    uint32_t cpu);
	void	(*kill)(void *ctx, uint32_t slot);
	int	(*send)(void *ctx, int fd, const void *msg, size_t len);
	void	(*close)(void *ctx, int fd);
};

struct gfxvm_agent {
	struct {
		uint32_t	tag;
		int		live;	/* ADD read, DEL not yet */
		int		ended;	/* its END written */
		int		seen;	/* a tag added: the next must be newer */
		int		fd;	/* its vmm-gfx's socket, or -1 */
	}		 slot[GFXVM_SLOTS];
	void		(*say)(const char *line);	/* the log */
	const struct gfxvm_agent_ops	*ops;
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

/*
 * A vmm-gfx's message, read: room for one byte past its longest, a
 * CAPSET, and the record it makes, the one it answers at most.
 */
#define GFXVM_AGENT_GFX_READ	VGW_READ_SETUP
#define GFXVM_AGENT_GFX_ROOM	(sizeof(struct vgt_hdr) + VGW_READ_SETUP)

/*
 * PID 1's side of spawn and kill, on a socket pair between the two
 * (decision 31): the agent's request, then one byte back, 0 when done,
 * beside a spawn's socket end by SCM_RIGHTS.
 */
#define GFXVM_REQ_SPAWN		1
#define GFXVM_REQ_KILL		2

struct gfxvm_req {
	uint32_t	op;
	uint32_t	slot;		/* 1 to GFXVM_SLOTS */
	uint32_t	tag;
	uint32_t	cpu;
	uint64_t	ram;
};

_Static_assert(sizeof(struct gfxvm_req) == 24,
    "gfxvm_req is not its documented length");

/* Nothing read, no slot live; ops NULL asks for no vmm-gfx. */
void	gfxvm_agent_init(struct gfxvm_agent *a, void (*say)(const char *),
	    const struct gfxvm_agent_ops *ops);

/*
 * n bytes of the trunk, as read: each record whole is taken, and what
 * it answers is put in out, room bytes, *outn the bytes put; room
 * GFXVM_AGENT_ROOM(n) is always enough.  0, or -1 when a record is not
 * one the VMM writes -- a length of 0 or past VGT_MSG_MAX, a trunk
 * message not ADD or DEL or not of its size, an ADD of a slot out of
 * range or not its tag's, a cpu.max past GFXVM_CPU_MAX_PCT, a second ADD
 * of a live slot, an ADD of a tag not newer than the slot's last
 * (decision 22), a DEL or a record of a tag not live, a wire message
 * that fails vgw_check or is not of a type a client's VMM sends, any
 * other channel -- or out has no room: the agent ends.
 */
int	gfxvm_agent_feed(struct gfxvm_agent *a, const uint8_t *p, size_t n,
	    uint8_t *out, size_t room, size_t *outn);

/*
 * One read of slot's vmm-gfx (1 to GFXVM_SLOTS): n bytes of m, -1 or 0
 * for an error or its hang-up, with fds[0..nfd) beside it (the agent
 * closes each).  What it answers on the trunk into out, room at least
 * GFXVM_AGENT_GFX_ROOM, *outn its bytes.  0; -1 only when out has no
 * room.
 */
int	gfxvm_agent_gfx(struct gfxvm_agent *a, uint32_t slot,
	    const uint8_t *m, ssize_t n, const int *fds, int nfd, uint8_t *out,
	    size_t room, size_t *outn);

#endif
