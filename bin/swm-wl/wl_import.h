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
 * wl_import -- dom0's end of the screen's import channel
 * (doc/design-gfx-all-vm.md, decision 5; vmm/vgpu_frame.h): IMPORT gives
 * the screen's vmm-gfx a dma-buf dom0 checked, by an id dom0 gives once
 * in that screen's life; IMPORT_REPLY says whether it is held; DROP
 * takes it back, unanswered.  vmm-gfx answers in order, so the replies
 * are matched to the IMPORTs out, oldest first.  No wlroots and no event
 * loop: the caller watches the descriptor, so a test drives both ends.
 */

#ifndef WL_IMPORT_H
#define WL_IMPORT_H

#include <stdint.h>

#include "vmm/vgpu_frame.h"

struct imp {
	int		 fd;			/* -1: none */
	uint64_t	 seq;			/* the last IMPORT's */
	uint32_t	 out[VGF_IMPORTS_MAX];	/* ids, oldest first */
	uint64_t	 out_seq[VGF_IMPORTS_MAX];
	unsigned	 head, n;
};

/* fd, a SOCK_SEQPACKET end, or -1. */
void	imp_init(struct imp *, int fd);

/*
 * IMPORT of id, 1 to VGF_IMPORT_ID_MAX, with buf, a dma-buf the caller
 * keeps, never waiting: 0, out; -1, not sent (vmm-gfx gone or full).
 */
int	imp_import(struct imp *, uint32_t id, int buf);

/* DROP of id: 0, or -1 when it cannot be sent. */
int	imp_drop(struct imp *, uint32_t id);

/* What one read found. */
#define IMP_NONE	0	/* nothing to read */
#define IMP_REPLY	1	/* *id's IMPORT answered *code */
#define IMP_ENDED	2	/* the channel ended */
#define IMP_BROKE	3	/* the protocol broken, *why: close it */

/* One reply read, never waiting. */
int	imp_reply(struct imp *, uint32_t *id, uint32_t *code,
	    const char **why);

/* The end closed; IMPORTs out are forgotten. */
void	imp_close(struct imp *);

#endif
