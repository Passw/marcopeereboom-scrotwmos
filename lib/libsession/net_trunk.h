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

#include "lib/libsession/net_nl.h"		/* struct nl_link */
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
	int		quiet;		/* a restart for a take: its
					 * end no failure */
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
 * whose DEL waits, then an ADD, at the tag's plan and with its reach
 * (reach[tag - 1], SESSION_REACH_*), for every live port the trunk took
 * and the channel was not sent.  0 when all went or one waits for room
 * (net_trunk_chan_wants_write); -1 when a send failed otherwise.
 */
int	net_trunk_chan_owed(struct net_trunk *t, const int *ports,
	    const int *reach);

/*
 * Send an ADD for every live port the trunk was not sent: ports[tag - 1]
 * is the port's switch end, or -1; a tag whose bit is in taps
 * (NET_TRUNK_TAG_BIT) is a container's tap, its ADD an ADD_TAP.  0 when
 * all went or one waits for room (net_trunk_wants_write); -1 when the
 * trunk must be killed: gone, a send that failed otherwise, or none taken
 * for NET_TRUNK_STALL_MS while one waits -- a trunk that takes them
 * slowly is not stalled.
 */
#define NET_TRUNK_TAG_BIT(tag)	(1ULL << ((tag) - 1))
int	net_trunk_ctl_owed(struct net_trunk *t, const int *ports,
	    uint64_t taps, uint64_t now);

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
 * Stage 5: where a nat session's network goes.  A VM: the switch when a
 * trunk can run and an uplink is held; else the dom0's tap when the dom0
 * holds a lease (a dev run always); else none.  A container: the switch
 * on the same terms, its tap its port; else, on BYOL (byol = 1, privsep.h),
 * the host's network; else none, a dev run too,
 * never the dom0's tap; none too as uid 0, which
 * could turn its netns's IPv6 back on through /proc/sys/net.
 * SESSION_NET_SWITCH, SESSION_NET_NAT (the dom0's tap),
 * SESSION_NET_HOST or SESSION_NET_NONE.
 */
int	net_trunk_nat_path(int container, int can_run, int uplink,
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
 * The uplink taken again by its pinned MAC, found by it under any name,
 * no restart when it goes.
 * The pin of a link: its permanent MAC and its driver;
 * a veth, which has no permanent MAC, its own; any other link with no
 * permanent MAC none -- its MAC is random at each probe, so it is never
 * the same NIC again.  A pin of all zeros is none, and never matches.
 */
#define NET_TRUNK_DRIVER	32		/* ETHTOOL_GDRVINFO's, cut */
struct net_trunk_pin {
	uint8_t		mac[NL_LINK_MAC];
	char		driver[NET_TRUNK_DRIVER];
};
void	net_trunk_pin_of(const struct nl_link *l, const char *driver,
	    struct net_trunk_pin *p);
int	net_trunk_pin_is(const struct net_trunk_pin *p,
	    const struct nl_link *l, const char *driver);
int	net_trunk_pin_none(const struct net_trunk_pin *p);
/* Whether l may be the pin's (its MAC, own or permanent, is the pin's). */
int	net_trunk_pin_near(const struct net_trunk_pin *p,
	    const struct nl_link *l);

/*
 * Whether link l, read just before its move into the uplink's netns, may
 * be moved as name: still name, down, no port of a master, Ethernet,
 * and pin's (NULL: no pin) with driver.  OK, or the first reason not;
 * net_trunk_move_why says each.
 */
#define NET_TRUNK_MOVE_OK	0
#define NET_TRUNK_MOVE_RENAMED	1
#define NET_TRUNK_MOVE_UP	2
#define NET_TRUNK_MOVE_PORT	3
#define NET_TRUNK_MOVE_NOTETHER	4
#define NET_TRUNK_MOVE_PIN	5
int	net_trunk_move(const struct nl_link *l, const char *name,
	    const struct net_trunk_pin *pin, const char *driver);
const char *net_trunk_move_why(int verdict);

/*
 * The monitor's book for the uplink, on its tick, pure.  held: a socket
 * is bound to it.  A take that fails, or a link that goes within
 * NET_TRUNK_STABLE_MS of its take, waits the next: 1 s doubling to 64 s;
 * the wait resets once a take has been held NET_TRUNK_STABLE_MS.  Only a
 * take that failed counts toward the cap's NOTTAKEN.  refused: the pin
 * of the link last refused under the name, said once.  gone_ms: when it
 * went, for GONE said only if no take follows within
 * NET_TRUNK_GONE_GRACE_MS (a dock that re-enumerates at resume).
 */
struct net_trunk_uplink {
	struct net_trunk_pin	pin;
	int			held;
	struct net_trunk_pin	refused;
	int			refusing;	/* refused holds one */
	int			refused_index;	/* its link, when no pin */
	unsigned int		fails;
	uint64_t		next_ms;
	uint64_t		taken_ms;
	uint64_t		gone_ms;	/* 0: not gone, or said */
	int			at_cap;		/* a failed take: the longest */
	int			capped;		/* NOTTAKEN said at the cap */
};
#define NET_TRUNK_UPLINK_NONE	0
#define NET_TRUNK_UPLINK_GONE	1	/* held, unbound: drop it */
#define NET_TRUNK_UPLINK_TAKE	2	/* the pin's link: take it */
#define NET_TRUNK_UPLINK_REFUSE	3	/* another link under the name */
#define NET_TRUNK_UPLINK_RETRY_MS	1000
#define NET_TRUNK_UPLINK_BACKOFF_MS	64000
#define NET_TRUNK_GONE_GRACE_MS		10000

/*
 * The tick's verdict.  bound: net_uplink_bound, when held.  links[0..n)
 * the links now that may matter (net_trunk_pin_near, or under name),
 * drivers[i] each one's; name the configured one.  *which the link to
 * take or refuse, an index into links.
 */
int	net_trunk_uplink_tick(struct net_trunk_uplink *u, int bound,
	    const struct nl_link *links, const char *const *drivers, int n,
	    const char *name, uint64_t now, int *which);

/* The take worked (held from now) or failed (the wait, toward the cap). */
void	net_trunk_uplink_taken(struct net_trunk_uplink *u, uint64_t now);
void	net_trunk_uplink_failed(struct net_trunk_uplink *u, uint64_t now);

/* Whether a take is due to be looked for: not held, a pin, the wait over. */
int	net_trunk_uplink_due(const struct net_trunk_uplink *u, uint64_t now);

/*
 * Whether the failed takes' wait has come to its longest and has not
 * said so since a take was held: 1 once -- the monitor's NOTTAKEN.
 */
int	net_trunk_uplink_capped(struct net_trunk_uplink *u);

/*
 * Whether GONE is to be said now: gone NET_TRUNK_GONE_GRACE_MS ago and
 * not taken since, with a pin -- a NIC with none never comes back, and
 * ABSENT says so.  1 once a going.
 */
int	net_trunk_uplink_gone_due(struct net_trunk_uplink *u, uint64_t now);

/*
 * A host resume: net_trunk_boot_gap, CLOCK_BOOTTIME less
 * CLOCK_MONOTONIC in ms, grown by more than NET_TRUNK_RESUME_MS since
 * *last -- the box slept.  *last is -1 before the first call, which sets
 * it and is 0.  1 or 0.  The monitor then holds the trunk's LINK down
 * for NET_TRUNK_RESUME_HOLD_MS, so the VMM applies down and up apart.
 */
#define NET_TRUNK_RESUME_MS	1000
#define NET_TRUNK_RESUME_HOLD_MS	3000
int64_t	net_trunk_boot_gap(const struct timespec *boot,
	    const struct timespec *mono);
int	net_trunk_resumed(int64_t *last, int64_t gap);

#endif
