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

#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */

struct mon_sync_rec;
struct session_config;

/*
 * The net VM's RAM: its conntrack table at the full count (NET_NAT_CT_NEED)
 * in half its free memory.
 */
#define NET_TRUNK_RAM		(128ULL << 20)
#define NET_TRUNK_VMM_MEM	(64ULL << 20)	/* the VMM's own, over it */
#define NET_TRUNK_RETRY_MS	1000		/* the first restart's wait */
#define NET_TRUNK_BACKOFF_MS	64000		/* the longest wait */
#define NET_TRUNK_STABLE_MS	60000		/* lived this long: reset */
#define NET_TRUNK_STALL_MS	10000		/* no ADD taken this long */

/*
 * The deadline for a reply that crosses the compositor: READY after a
 * start, DROPPED after a DEL.  The compositor can be away from its loop
 * for one blocking client launch at a time -- a handshake
 * (BUS_HANDSHAKE_TIMEOUT_S, 30 s) and a destroy on failure
 * (BUS_DESTROY_TIMEOUT_MS, 5 s) -- and it launches its configured
 * sessions one after another before its loop runs, so it can be away N x
 * 35 s.  120 s covers three hung launches in a row; more costs one trunk
 * restart, never a hang.  Judged only after the pass has read the sync
 * channel.
 */
#define NET_TRUNK_RELAY_MS	120000

struct net_trunk {
	pid_t		pid;		/* the trunk's VMM; -1 when none */
	int		ctl;		/* the monitor's control end; -1 */
	int		chan;		/* mon_sync.h, the monitor's end; -1 */
	int		killed;		/* killed, not reaped: send nothing */
	uint64_t	gen;		/* + 1 at each start, kill and reap */
	int		ready;		/* READY of this gen taken */
	uint64_t	ready_by;	/* READY due by then */
	uint64_t	sent;		/* bit tag - 1: the trunk took its ADD */
	uint64_t	chan_sent;	/* bit: its ADD went on the channel */
	uint64_t	dropping;	/* bit: its DEL owed or gone, the slot
					 * held until DROPPED */
	uint64_t	del_owed;	/* bit: its DEL waits for room */
	uint64_t	drop_ms[NET_SWITCH_PORTS];	/* when each tag's DEL
							 * was owed */
	int		chan_pend;	/* a record waits for room */
	uint64_t	pend_ms;	/* since the last ADD taken, one
					 * waits; 0 none */
	uint64_t	start_ms;	/* when this trunk started */
	uint64_t	next_ms;	/* no start before */
	unsigned	fails;		/* ends in a row, for the backoff */
	int		at_cap;		/* the last wait was the longest */
	int		cap_said;	/* BACKOFF said; until a reset */
	int		lived;		/* READY this start: it may reset */
	int		link_sent;	/* the carrier this start was sent;
					 * -1 none */
};

/* No trunk, an empty book, no wait. */
void	net_trunk_init(struct net_trunk *t);

/*
 * Whether the backoff has come to its longest wait and has not said so
 * since it last reset (a trunk that lived NET_TRUNK_STABLE_MS): 1 once,
 * then 0 until then -- the monitor's ALERT_NET_BACKOFF.
 */
int	net_trunk_capped(struct net_trunk *t);

/*
 * Milliseconds until a trunk is due to start: 0 when it is due now (none
 * runs, a switch port is live, the wait is over), NET_TRUNK_NOT_DUE when
 * none will be (one runs, or no switch port is live).
 */
#define NET_TRUNK_NOT_DUE	UINT64_MAX
uint64_t	net_trunk_due_ms(const struct net_trunk *t, int live,
		    uint64_t now);

/* A trunk started with this pid and control end: an empty book, a new
 * generation, READY due by now + NET_TRUNK_RELAY_MS.  Or the start
 * failed: wait before the next. */
void	net_trunk_started(struct net_trunk *t, pid_t pid, int ctl,
	    uint64_t now);
void	net_trunk_start_failed(struct net_trunk *t, uint64_t now);

/*
 * The compositor's end of the trunk's bus, fd, sent to it on the sync
 * channel as TRUNK of this generation, and closed here: the monitor keeps
 * no copy, so the compositor's close is the trunk's hang-up.  0, or -1
 * when it did not go (EAGAIN too): kill the trunk.
 */
int	net_trunk_bus(struct net_trunk *t, int fd);

/*
 * A record the monitor read from the sync channel (fd as it came, -1 for
 * none), and what to do.  Refused -- not a record the compositor may
 * send (mon_sync_mon_valid), or a DROPPED of this generation for a tag
 * not dropping, or whose DEL has not gone -- BAD: count it.  Of another
 * generation, or of a trunk killed or gone: NONE, a stale one.  READY:
 * the trunk is ready.  LOST: KILL.  DROPPED of a dropping tag whose DEL
 * went: the tag no longer dropping, the control DEL sent (net_trunk_del),
 * FREE its slot -- or FREE_KILL when that DEL failed.  TIME of a ready
 * trunk: TIME, for the monitor to judge (net_time.h); before READY, BAD.
 */
#define NET_TRUNK_REC_NONE	0
#define NET_TRUNK_REC_READY	1
#define NET_TRUNK_REC_FREE	2
#define NET_TRUNK_REC_FREE_KILL	3
#define NET_TRUNK_REC_KILL	4
#define NET_TRUNK_REC_BAD	5
#define NET_TRUNK_REC_TIME	6
int	net_trunk_chan_rec(struct net_trunk *t, const struct mon_sync_rec *r,
	    int fd);

/*
 * Send on the sync channel what is owed, once READY: a DEL for every tag
 * whose DEL waits, then an ADD, at the tag's plan, for every live port the
 * trunk took and the channel was not sent.  0 when all went or one waits
 * for room (net_trunk_chan_wants_write); -1 when a send failed otherwise.
 */
int	net_trunk_chan_owed(struct net_trunk *t, const int *ports);

/*
 * Send an ADD for every live port the trunk was not sent: ports[tag - 1]
 * is the port's switch end, or -1.  0 when all went or one waits for room
 * (net_trunk_wants_write); -1 when the trunk must be killed: gone, a send
 * that failed otherwise, or none taken for NET_TRUNK_STALL_MS while one
 * waits -- a trunk that takes them slowly is not stalled.
 */
int	net_trunk_ctl_owed(struct net_trunk *t, const int *ports, uint64_t now);

/*
 * The uplink's carrier for a ready trunk, up as net_uplink_running
 * reads it: 1 up; 0, or -1 for a link gone, down.  A LINK when this
 * start was not sent it yet, or was sent the other.  Not before READY:
 * the net VM has booted, so its VMM serves both devices.  0 when sent,
 * when there is nothing to send, or when it waits for room (the next
 * tick sends it); -1 when the send failed otherwise: kill the trunk.
 */
int	net_trunk_link(struct net_trunk *t, int up);

/*
 * The monitor's line for the uplink's carrier: state the last reading
 * (net_uplink_running's 1, 0 or -1; NET_TRUNK_CARRIER_NONE before the
 * first), changes the changes since.  A change is said at once, then at
 * most one line in NET_TRUNK_CARRIER_MS, which says the state then: a
 * flapping cable writes a line a minute, not a line a flap.
 */
#define NET_TRUNK_CARRIER_NONE	(-2)
#define NET_TRUNK_CARRIER_MS	60000
struct net_trunk_carrier {
	int		state;
	unsigned int	changes;
	int		owed;		/* a change not said yet */
	uint64_t	quiet_ms;	/* no line before */
};

/* NONE, no change, nothing owed. */
void	net_trunk_carrier_init(struct net_trunk_carrier *c);

/* The reading r at now: 1 when a line is due, which says c's state. */
int	net_trunk_carrier(struct net_trunk_carrier *c, int r, uint64_t now);

/*
 * The port for tag is released: a DEL if the trunk was sent its ADD.  0
 * when sent or nothing to send; -1 when the DEL failed: kill the trunk.
 */
int	net_trunk_del(struct net_trunk *t, uint32_t tag);

/*
 * The port for tag is released.  If its ADD went on the sync channel, a
 * DEL goes there (or is owed), the tag is dropping, and 1: hold the slot,
 * its switch end open, until DROPPED.  Else as net_trunk_del: 0, the
 * slot is free; -1, free, and kill the trunk.
 */
int	net_trunk_release(struct net_trunk *t, uint32_t tag, uint64_t now);

/* Whether a reply that crosses the compositor is overdue: READY past
 * ready_by, or a DROPPED NET_TRUNK_RELAY_MS after its DEL.  Kill then. */
int	net_trunk_overdue(const struct net_trunk *t, uint64_t now);

/* Whether to poll the sync channel for POLLOUT. */
int	net_trunk_chan_wants_write(const struct net_trunk *t);

/* Whether to poll the control end for POLLOUT (never for input). */
int	net_trunk_wants_write(const struct net_trunk *t);

/* The trunk was killed (a hang-up, a stall, a failed send, a reply
 * overdue, LOST): a new generation, so nothing the dying trunk sends is
 * taken, and nothing is sent until the reap. */
void	net_trunk_killed(struct net_trunk *t);

/*
 * pid ended with status (as waitpid gives it): if it is the trunk, close
 * the control end, clear the book -- every dropping tag with it, as the
 * VMM that held the switch is gone: the caller frees every held slot --
 * and set the wait before the next start; a trunk that sent READY and
 * lived NET_TRUNK_STABLE_MS resets the backoff.  The end's alert
 * (alert_for_trunk_end: the monitor's kill named only when it caused the
 * end), never 0; 0 when pid is not the trunk's.
 */
uint32_t	net_trunk_reaped(struct net_trunk *t, pid_t pid, int status,
		    uint64_t now);

/*
 * The trunk's config, made from nothing -- no compositor word: its name,
 * uid, net mode (the -T control pair), RAM and limits, and daemon, the
 * VMM the monitor found in its own tree.  -1 with errbuf when the trunk's
 * uid is a real user or group.
 */
int	net_trunk_config(struct session_config *cfg, const char *daemon,
	    char *errbuf, size_t errlen);

#endif
