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

#ifndef _MON_LOG_H_
#define _MON_LOG_H_

/*
 * mon_log -- a session's output through the monitor
 * (doc/design-gpu-blame.md, "Session output through the monitor").  A
 * launch's standard error is a pipe the monitor reads; this cuts what it
 * reads into lines, holds each session to its budget and every pass to
 * its cap, and hands each whole line to the caller's writer, which puts
 * it on the monitor's own standard error: the kernel's log on dom0.  No
 * session then writes the kernel's ring itself.  Pure code on a pipe and
 * a clock the caller passes.
 */

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

/* A session's budget, in bytes of lines, and its refill a second. */
#define MON_LOG_BUDGET		(64 * 1024)
#define MON_LOG_REFILL		(4 * 1024)
/* What all sessions' lines may come to in one pass of the monitor. */
#define MON_LOG_PASS		(32 * 1024)
/* What one pass reads of one pipe, at most. */
#define MON_LOG_READ		4096
/* A line, its newline in: one write(2) of a pipe's atomic size. */
#define MON_LOG_LINE		PIPE_BUF
/*
 * The name the budget's line gives, NUL in: a session's (SESSION_NAME_MAX,
 * 64) after a word such as "vmm-gfx ".
 */
#define MON_LOG_NAME		80

/* One launch's output pipe, in the monitor. */
struct mon_log {
	int		fd;		/* the read end; -1 none */
	char		name[MON_LOG_NAME];
	char		line[MON_LOG_LINE];
	size_t		len;		/* held, no newline yet */
	int64_t		budget;		/* bytes left (bucket.h) */
	uint64_t	stamp;		/* the budget refilled to here, ns */
	int		spent;		/* this spell's line said */
};

/* Where a whole line goes: one call, one write. */
typedef void	mon_log_out_fn(void *arg, const char *line, size_t len);

/* Nothing open. */
void	mon_log_init(struct mon_log *l);

/*
 * The pipe's read end fd, non-blocking, of the launch named name, its
 * budget whole at now_ms.  An open log is closed first (mon_log_close,
 * its lines out through out).
 */
void	mon_log_open(struct mon_log *l, int fd, const char *name,
	    uint64_t now_ms, mon_log_out_fn *out, void *arg);

/*
 * n bytes of the session's output: each line, cut at MON_LOG_LINE with a
 * newline added, out through out while the budget holds; past it,
 * dropped, and one line for the spell.  What went out, in bytes, the
 * spell's line too.
 */
size_t	mon_log_feed(struct mon_log *l, const char *buf, size_t n,
	    uint64_t now_ms, mon_log_out_fn *out, void *arg);

/*
 * One pass's read of l's pipe, at most MON_LOG_READ and no more than the
 * pass's cap still allows, *pass the pass's bytes so far, grown by what
 * went out.  1 when the pipe hung up (l closed, the held part out as a
 * line), else 0.
 */
int	mon_log_read(struct mon_log *l, uint64_t now_ms, size_t *pass,
	    mon_log_out_fn *out, void *arg);

/*
 * Whether the monitor polls l's pipe now: not while its budget is spent
 * and has not come back to a line's worth.  A session that writes past
 * its budget then fills its own pipe and waits on it, at the refill's
 * rate, and costs the monitor no read it would only drop.  1 or 0.
 */
int	mon_log_wants(struct mon_log *l, uint64_t now_ms);

/*
 * The launch ended: what is left in the pipe read, under the budget but
 * not the pass's cap, the held part out as a line, the read end closed.
 * Safe on a log not open.
 */
void	mon_log_close(struct mon_log *l, uint64_t now_ms,
	    mon_log_out_fn *out, void *arg);

#endif /* _MON_LOG_H_ */
