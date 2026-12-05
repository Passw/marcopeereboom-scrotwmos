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
#include <time.h>

#include "lib/libsession/session.h"	/* struct session_restart */
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */

struct mon_sync_rec;
struct session_config;

/*
 * The net VM's RAM: its conntrack table (NET_NAT_CT_NEED its most; an
 * entry is taken as a flow comes, so the clients that run fill it, not
 * the count), beside its
 * NICs' drivers, rings and firmware; all of it pinned for their DMA
 * (256 MiB with a device).
 *
 * Its cgroup's memory.max is that and the VMM's own.  Given a card, the
 * guest RAM is pinned whole, so the VMM's own is all the room left:
 * 3.1 MiB at its peak with an Intel BE200, the kernel read straight into
 * the guest's RAM; 41.5 MiB
 * when the VMM held a copy of it, which could pass 64 MiB.
 */
#define NET_TRUNK_RAM		(256ULL << 20)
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
 * (BUS_DESTROY_TIMEOUT_MS, 19 s for the session's own end, 19 more after
 * the SIGTERM) -- and it launches its configured sessions one after
 * another before its loop runs, so it can be away N x 68 s.  120 s
 * covers one hung launch; more costs one trunk
 * restart, never a hang.  Judged only after the pass has read the sync
 * channel.
 */
#define NET_TRUNK_RELAY_MS	120000

struct net_trunk {
	pid_t		pid;		/* the trunk's VMM; -1 when none */
	int		ctl;		/* the monitor's control end; -1 */
	int		chan;		/* mon_sync.h, the monitor's end; -1 */
	int		killed;		/* killed, not reaped: send nothing */
	int		kill_ours;	/* the monitor's kill ended it */
	uint64_t	gen;		/* + 1 at each start, kill and reap */
	int		ready;		/* READY of this gen taken */
	int		lease;		/* its uplink holds a lease (UPLINK) */
	uint64_t	ready_by;	/* READY due by then */
	/* Bit arrays, bit tag - 1 (setbit). */
	uint8_t		sent[NET_SWITCH_TAG_BYTES];	/* the trunk took its
							 * ADD */
	uint64_t	rate[NET_SWITCH_PORTS];	/* each sent port's, its last
						 * ADD's or RATE's */
	uint8_t		chan_sent[NET_SWITCH_TAG_BYTES]; /* its ADD went on
							  * the channel */
	uint8_t		dropping[NET_SWITCH_TAG_BYTES];	/* its DEL owed or
							 * gone, the slot held
							 * until DROPPED */
	uint8_t		del_owed[NET_SWITCH_TAG_BYTES];	/* its DEL waits for
							 * room */
	uint64_t	drop_ms[NET_SWITCH_PORTS];	/* when each tag's DEL
							 * was owed */
	int		chan_pend;	/* a record waits for room */
	uint64_t	pend_ms;	/* since the last ADD taken, one
					 * waits; 0 none */
	uint64_t	start_ms;	/* when this trunk started */
	struct session_restart rs;	/* its wait; BACKOFF said once */
	int		lived;		/* READY this start: it may reset */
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
 * UPLINK of a ready trunk: its lease set, UPLINK when it changed, NONE
 * when not; before READY, BAD.
 */
#define NET_TRUNK_REC_NONE	0
#define NET_TRUNK_REC_READY	1
#define NET_TRUNK_REC_FREE	2
#define NET_TRUNK_REC_FREE_KILL	3
#define NET_TRUNK_REC_KILL	4
#define NET_TRUNK_REC_BAD	5
#define NET_TRUNK_REC_TIME	6
#define NET_TRUNK_REC_UPLINK	7
int	net_trunk_chan_rec(struct net_trunk *t, const struct mon_sync_rec *r,
	    int fd);

/*
 * Send on the sync channel what is owed, once READY: a DEL for every tag
 * whose DEL waits, then an ADD, at the tag's plan and with its reach
 * (reach[tag - 1], SESSION_REACH_*), for every live port the trunk took
 * and the channel was not sent.  0 when all went or one waits for room
 * (net_trunk_chan_wants_write); -1 when a send failed otherwise.
 */
int	net_trunk_chan_owed(struct net_trunk *t, const int *ports,
	    const int *reach);

/*
 * Send an ADD for every live port the trunk was not sent, and a RATE for
 * one sent at another rate: ports[tag - 1] is the port's switch end, or
 * -1, rate[tag - 1] its rate (its burst NET_SWITCH_BURST's); a tag whose
 * bit is in taps (a bit array, bit tag - 1) is a container's tap, its
 * ADD an ADD_TAP.  0 when all went or one waits for room
 * (net_trunk_wants_write); -1 when the trunk must be killed: gone, a send
 * that failed otherwise, or none taken for NET_TRUNK_STALL_MS while one
 * waits -- a trunk that takes them slowly is not stalled.
 */
int	net_trunk_ctl_owed(struct net_trunk *t, const int *ports,
	    const uint64_t *rate, const uint8_t *taps, uint64_t now);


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

/*
 * The trunk was killed (a hang-up, a stall, a failed send, a reply
 * overdue, LOST): a new generation, so nothing the dying trunk sends is
 * taken, and nothing is sent until the reap.  ours is 0 when it had
 * ended before the monitor's kill -- of its own, or killed by another --
 * so its alert says what it died of, not the monitor's kill.
 */
void	net_trunk_killed(struct net_trunk *t, int ours);

/*
 * Where a nat session's network goes.  A VM: the switch when a trunk can run
 * and the net VM has a NIC (nic); else the dom0's tap when the dom0 holds a
 * lease (off PID 1 always); else none.  A container: the switch on the same
 * terms, its tap its port; else, on BYOL (off PID 1, privsep.h), the host's
 * NAT as a VM's, on a veth; else none, never the dom0's tap; none too as uid
 * 0, which could turn its netns's IPv6 back on through /proc/sys/net.
 * SESSION_NET_SWITCH, SESSION_NET_NAT (the dom0's tap, or a byol container's
 * veth) or SESSION_NET_NONE.
 */
/*
 * Whether a nat session has no network for want of a NIC alone: none now
 * (net_trunk_nat_path with no NIC), the switch once the net VM has one.
 * Such a session is ended when a NIC is approved (F5), so its next start
 * is on the switch.  1 or 0.
 */
int	net_trunk_nic_waits(int container, int can_run, int dom0_lease,
	    int byol, uid_t run_uid);

/*
 * A session as an approval sees it: its name, whether it runs, waits
 * for a NIC (net_trunk_nic_waits at its start), and is ending already
 * (a destroy's signals sent or due).
 */
struct net_trunk_waiter {
	const char	*name;
	int		 active;
	int		 waits;
	int		 ending;
};

/* How many of w[0..n) an approval ends: running, waiting, not ending. */
size_t	net_trunk_waits_n(const struct net_trunk_waiter *w, size_t n);

/*
 * The approval's ends: each of w[0..n) net_trunk_waits_n counts, waits
 * cleared and ending set; their names, ", " between, into names (len
 * bytes, at least 1; cut short at its end; "" none).  How many.
 */
size_t	net_trunk_waits_end(struct net_trunk_waiter *w, size_t n,
	    char *names, size_t len);

int	net_trunk_nat_path(int container, int can_run, int nic,
	    int dom0_lease, int byol, uid_t run_uid);

/*
 * Whether a /proc/<pid>/stat line says the task is exiting: its flags
 * word (field 9) carries PF_EXITING, set before a dying task gives up
 * its files -- so a trunk whose bus closed as it died reads so, where it
 * is not a zombie yet.  1, 0, or -1 when the line does not parse.
 */
#define NET_TRUNK_PF_EXITING	0x00000004U	/* include/linux/sched.h */
int	net_trunk_exiting(const char *stat);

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
/*
 * A NIC measure's scratch VM's config: the trunk's, under its own name
 * and uid (NET_NICM_NAME, NET_NICM_UID), so it runs beside the trunk.
 */
int	net_nicm_config(struct session_config *cfg, const char *daemon,
	    char *errbuf, size_t errlen);

#endif
