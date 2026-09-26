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


#ifndef _NET_TRUNK_H_
#define _NET_TRUNK_H_

/*
 * net_trunk -- the monitor's book for the net VM's trunk (net_trunk.c
 * says the rules).
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

struct session_config;

#define NET_TRUNK_RAM		(64ULL << 20)	/* the guest's RAM; chosen */
#define NET_TRUNK_VMM_MEM	(64ULL << 20)	/* the VMM's own, over it */
#define NET_TRUNK_RETRY_MS	1000		/* the first restart's wait */
#define NET_TRUNK_BACKOFF_MS	64000		/* the longest wait */
#define NET_TRUNK_STABLE_MS	60000		/* lived this long: reset */
#define NET_TRUNK_STALL_MS	10000		/* no ADD taken this long */

struct net_trunk {
	pid_t		pid;		/* the trunk's VMM; -1 when none */
	int		ctl;		/* the monitor's control end; -1 */
	int		killed;		/* killed, not reaped: send nothing */
	uint64_t	sent;		/* bit tag - 1: the trunk took its ADD */
	uint64_t	pend_ms;	/* since the last ADD taken, one
					 * waits; 0 none */
	uint64_t	start_ms;	/* when this trunk started */
	uint64_t	next_ms;	/* no start before */
	unsigned	fails;		/* ends in a row, for the backoff */
};

/* No trunk, an empty book, no wait. */
void	net_trunk_init(struct net_trunk *t);

/*
 * Milliseconds until a trunk is due to start: 0 when it is due now (none
 * runs, a switch port is live, the wait is over), NET_TRUNK_NOT_DUE when
 * none will be (one runs, or no switch port is live).
 */
#define NET_TRUNK_NOT_DUE	UINT64_MAX
uint64_t	net_trunk_due_ms(const struct net_trunk *t, int live,
		    uint64_t now);

/* A trunk started with this pid and control end: an empty book.  Or the
 * start failed: wait before the next. */
void	net_trunk_started(struct net_trunk *t, pid_t pid, int ctl,
	    uint64_t now);
void	net_trunk_start_failed(struct net_trunk *t, uint64_t now);

/*
 * Send an ADD for every live port the trunk was not sent: ports[tag - 1]
 * is the port's switch end, or -1.  0 when all went or one waits for room
 * (net_trunk_wants_write); -1 when the trunk must be killed: gone, a send
 * that failed otherwise, or none taken for NET_TRUNK_STALL_MS while one
 * waits -- a trunk that takes them slowly is not stalled.
 */
int	net_trunk_sync(struct net_trunk *t, const int *ports, uint64_t now);

/*
 * The port for tag is released: a DEL if the trunk was sent its ADD.  0
 * when sent or nothing to send; -1 when the DEL failed: kill the trunk.
 */
int	net_trunk_del(struct net_trunk *t, uint32_t tag);

/* Whether to poll the control end for POLLOUT (never for input). */
int	net_trunk_wants_write(const struct net_trunk *t);

/* The trunk was killed (a hang-up, a stall, a failed send): send nothing
 * until the reap. */
void	net_trunk_killed(struct net_trunk *t);

/*
 * pid ended: if it is the trunk, close the control end, clear the book,
 * and set the wait before the next start.  1 when it was the trunk.
 */
int	net_trunk_reaped(struct net_trunk *t, pid_t pid, uint64_t now);

/*
 * The trunk's config, made from nothing -- no compositor word: its name,
 * uid, net mode (the -T control pair), RAM and limits, and daemon, the
 * VMM the monitor found in its own tree.  -1 with errbuf when the trunk's
 * uid is a real user or group.
 */
int	net_trunk_config(struct session_config *cfg, const char *daemon,
	    char *errbuf, size_t errlen);

#endif
