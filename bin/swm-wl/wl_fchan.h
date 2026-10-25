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
 * wl_fchan -- dom0's end of a VM's frame channel
 * (doc/design-vm-frames.md): the EXPORT dom0 sends its vmm-gfx for a
 * BUF_ADD that names a resource, and every check on the reply before its
 * descriptor meets fbuf_check.  One EXPORT is out at a time; while it is,
 * the caller reads none of the VM's bus.  No wlroots and no event loop
 * here: the caller watches the descriptor and keeps the timer, so a test
 * can drive both ends.
 */

#ifndef WL_FCHAN_H
#define WL_FCHAN_H

#include <stdint.h>

#include "lib/libbus/bus_msg.h"

/* Timed-out EXPORTs whose late reply is still known by its number. */
#define FCHAN_LATE	2
/* An EXPORT waits this for vmm-gfx's reply, the bus it came on not read. */
#define FCHAN_EXPORT_MS	1000

struct fchan {
	int			 fd;		/* -1: none, or closed */
	uint64_t		 seq;		/* the last EXPORT's number */
	int			 out;		/* an EXPORT has no reply yet */
	struct bus_buf_add	 ba;		/* its BUF_ADD */
	uint64_t		 late[FCHAN_LATE];	/* 0: none */
	uint32_t		 late_res[FCHAN_LATE];
};

/* fd, a SOCK_SEQPACKET end that takes descriptors, or -1: taken. */
void	fchan_init(struct fchan *fc, int fd);

/*
 * EXPORT of ba->res for ba, a VM's BUF_ADD past check 0, never waiting:
 * 0, the EXPORT out; -1 when it cannot be sent (vmm-gfx is gone).
 */
int	fchan_export(struct fchan *fc, const struct bus_buf_add *ba);

/* What one read of the channel found. */
#define FCHAN_NONE	0	/* nothing to read, or nothing to do */
#define FCHAN_BUF	1	/* *fdp a descriptor for *ba: check it */
#define FCHAN_REFUSED	2	/* UNKNOWN or KIND: one refusal, *why */
#define FCHAN_FAILED	3	/* vmm-gfx failed: a line, no refusal */
#define FCHAN_BROKE	4	/* the protocol broken, *why: close it */
#define FCHAN_ENDED	5	/* vmm-gfx's end: close it */

/*
 * One reply, never waiting.  A reply of a timed-out EXPORT, or of an
 * EXPORT whose BUF_ADD is not of epoch, the current one, is closed and
 * gives FCHAN_NONE.  After any but FCHAN_NONE, no EXPORT is out.
 */
int	fchan_reply(struct fchan *fc, uint64_t epoch, int *fdp,
	    struct bus_buf_add *ba, const char **why);

/* The EXPORT out had no reply in time: dropped, its number kept. */
void	fchan_timeout(struct fchan *fc);

/* The channel closed, nothing out. */
void	fchan_close(struct fchan *fc);

#endif /* WL_FCHAN_H */
