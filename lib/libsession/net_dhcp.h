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
 * net_dhcp -- the dom0's DHCPv4 client, in the dhcpleased shape.
 *
 * The root monitor picks the wired NIC, turns IPv6 off on it, brings it
 * up, opens a raw packet socket bound to it and forks, and the child
 * execs the binary again, with no environment, as the ENGINE
 * (net_dhcp_engine_main): a fresh image, nothing of the monitor's memory.
 * The engine drops to its own uid, enters an empty network namespace, and
 * runs under a seccomp list of receive, send-with-no-address (so only on
 * the bound NIC), poll, the clock and exit.  It speaks DHCP and parses
 * every reply, and hands the monitor one fixed record per lease (struct
 * net_dhcp_lease).  The monitor parses no packet: it checks the record
 * and applies it with ioctls, the way net_tap addresses a tap, and writes
 * the resolver file a container binds.
 *
 * Built only with SWM_DOM0_DHCP, the dom0 build's libsession (make
 * DOM0_DHCP=1), or SWM_NETVM_DHCP, the net VM's init, which runs it on
 * the uplink.  Without either the entry points are stubs and there
 * is no DHCP code in the binary.
 */

#ifndef _NET_DHCP_H_
#define _NET_DHCP_H_

#if defined(SWM_DOM0_DHCP) || defined(SWM_NETVM_DHCP)
#define NET_DHCP_BUILT
#endif

#include <net/if.h>		/* IFNAMSIZ */
#include <stdint.h>
#include <sys/types.h>

#include "lib/libsession/session_uid.h"	/* SESSION_UID_FLOOR */

/*
 * The engine's identity: one below the session floor, so it is no
 * session's uid and no user's (session_uid.h).  Nothing else runs as it.
 */
#define NET_DHCP_UID		(SESSION_UID_FLOOR - 1U)
#define NET_DHCP_GID		(SESSION_UID_FLOOR - 1U)

/* Where the dom0 monitor writes the resolver file. */
#define NET_DHCP_RESOLV		"/etc/resolv.conf"

/* argv[1] of a binary exec'd as the engine. */
#define NET_DHCP_ENGINE_ARG	"--dhcp-engine"

/* The name servers a lease carries at most. */
#define NET_DHCP_DNS_MAX	3
/* The time servers (option 42) a lease carries at most. */
#define NET_DHCP_NTP_MAX	4

/*
 * The engine's timing (RFC 2131 4.1, capped low: one desk): a DISCOVER's
 * backoff in seconds, doubled from MIN to MAX and from MIN again at each
 * carrier edge; a REQUEST's and an INIT-REBOOT's tries, a count, MIN
 * apart; every wait before a send JITTER ms more or less at random.  An
 * engine looks for a server for as long as it runs: MAX and JITTER are
 * the longest a server that becomes reachable (a switch port out of
 * spanning tree, up to NET_DHCP_STP_MS after carrier) waits for the next
 * DISCOVER.
 */
#define NET_DHCP_BACKOFF_MIN	4
#define NET_DHCP_BACKOFF_MAX	8
#define NET_DHCP_JITTER		1000
#define NET_DHCP_REQUEST_TRIES	4
#define NET_DHCP_REBOOT_TRIES	2

/*
 * The dom0's NIC pick again (net_dhcp_moved), with no lease: not sooner
 * than REPICK_MIN after an engine starts, so links that flap cannot spin
 * it; at once to another NIC with carrier when its own has none; and to
 * the next NIC with carrier by index (around) after ROTATE with carrier
 * and no sign of a server.  ROTATE is a switch port's worst wait before
 * it forwards (STP_MS: 802.1D max age 20 s and two forward delays of
 * 15 s) and two DISCOVER waits at their longest: a late port gets two
 * DISCOVERs through before it is left.  Its clock (net_dhcp.quiet_ms)
 * starts again at each LINK_UP sent and each lease lost; only a lease is
 * progress.  An exchange (the engine in REQUESTING, one xid, OFFER to
 * END or BOUND) holds a move off while it is in flight, at most
 * EXCHANGE_MS, REQUEST_TRIES waits at their longest; past ROTATE, one
 * exchange alone may hold it, so a server that NAKs each time or never
 * ACKs keeps the NIC ROTATE and one exchange at most.  ms.
 */
#define NET_DHCP_REPICK_MIN	5000
#define NET_DHCP_EXCHANGE_MS	(NET_DHCP_REQUEST_TRIES * \
	(NET_DHCP_BACKOFF_MIN * 1000 + NET_DHCP_JITTER))
#define NET_DHCP_STP_MS		50000
#define NET_DHCP_ROTATE		(NET_DHCP_STP_MS + \
	2 * (NET_DHCP_BACKOFF_MAX * 1000 + NET_DHCP_JITTER))

/*
 * A NIC the dom0 brings up (net_dhcp_moved, the start's pick), a slot
 * each, as many as the wired NICs listed: brought up once at most -- one
 * put down after stays down -- and one whose bring-up fails tried again
 * UP_RETRY_MS later, doubled each time, UP_TRIES times in all.
 */
#define NET_DHCP_UP_RETRY_MS	5000
#define NET_DHCP_UP_TRIES	5
struct net_dhcp_nic {
	unsigned int	index;		/* 0: a free slot */
	int		up;		/* came up once: never again */
	int		tries;		/* bring-ups that failed */
	long long	next_ms;	/* the next try, CLOCK_MONOTONIC */
};

/*
 * "no offer" in the log (net_dhcp_link): first NOOFFER_SAY after the
 * engine was last told LINK_UP, or last lost a lease, with carrier now;
 * then each NOOFFER_AGAIN while that lasts.  With offers since and no
 * lease, "offers, no lease" instead, at the same times.  ms.
 */
#define NET_DHCP_NOOFFER_SAY	60000
#define NET_DHCP_NOOFFER_AGAIN	600000

/*
 * The one record the monitor sends the engine, one byte: the link
 * has carrier -- at the start, or up again.  The engine sends nothing
 * before the first.  Anything else on that socket ends the engine.
 */
#define NET_DHCP_LINK_UP	1

/*
 * One record, engine to monitor.  Addresses are network byte order.
 * BOUND carries a lease; LOST says the lease is gone (NAK or expiry).
 * An exchange is the engine in REQUESTING for one offer, one xid: OFFER
 * says it starts, END that it ended with no lease (a NAK, its tries
 * spent, an edge, the expiry), each with that xid and nothing more; a
 * BOUND ends it with the lease.
 */
#define NET_DHCP_MAGIC		0x44484350U	/* "DHCP" */
#define NET_DHCP_OP_BOUND	1U
#define NET_DHCP_OP_LOST	2U
#define NET_DHCP_OP_OFFER	3U
#define NET_DHCP_OP_END		4U
struct net_dhcp_lease {
	uint32_t	magic;
	uint32_t	op;
	uint32_t	addr;
	uint32_t	mask;
	uint32_t	router;		/* 0: no default route */
	uint32_t	ndns;
	uint32_t	dns[NET_DHCP_DNS_MAX];
	uint32_t	nntp;
	uint32_t	ntp[NET_DHCP_NTP_MAX];
	uint32_t	xid;		/* OFFER, END: the exchange's; else 0 */
};

/* The monitor's side of one engine. */
struct net_dhcp {
	int			fd;		/* engine socket; -1: none */
	pid_t			pid;		/* the engine; -1: reaped */
	char			ifname[IFNAMSIZ];
	int			ifindex;
	int			bound;		/* lease is applied */
	struct net_dhcp_lease	lease;		/* the applied lease */
	const char		*resolv;	/* resolver file; NULL: none */
	const char		*who;		/* its owner, in its log */
	/*
	 * The router's rules for a lease about to be applied: called by
	 * net_dhcp_dispatch with the new lease before its address goes on,
	 * nd still holding the old; non-zero refuses the lease.  NULL:
	 * none.  Set after net_dhcp_init.
	 */
	int			(*apply)(const struct net_dhcp *,
				    const struct net_dhcp_lease *, const void *);
	const void		*apply_arg;
	/*
	 * The link's carrier_up_count as net_dhcp_link last read it, -1
	 * before the first reading; and holds, set by the caller when it
	 * says an edge: the next renewal that changes nothing says "the
	 * lease holds".
	 */
	long			 ups;
	int			 holds;
	/*
	 * LINK_UP owed to the engine: a send that failed, at the start or
	 * at an edge, sent again at the next net_dhcp_link.
	 */
	int			 link_owed;
	/*
	 * CLOCK_MONOTONIC ms: the engine's start; quiet_ms, when the engine
	 * last started to ask with no lease -- a LINK_UP sent (it DISCOVERs
	 * then), a lease gone -- 0 before the first LINK_UP; when "no offer"
	 * was last said, 0: not since quiet_ms; and the OFFERs since then.
	 */
	long long		 started_ms;
	long long		 quiet_ms;
	long long		 said_ms;
	int			 offers;
	/*
	 * The exchange in flight: its xid and start (CLOCK_MONOTONIC ms; 0:
	 * none), from its OFFER to its END or a lease; and the one exchange
	 * that has held a move past ROTATE since quiet_ms (its xid; 0: none).
	 */
	uint32_t		 exch_xid;
	long long		 exch_ms;
	uint32_t		 hold_xid;
	/*
	 * The NICs the dom0 brought up, or tried to: nnics slots, grown as
	 * NICs are met (index 0: a free one); kept across the engine's
	 * restarts.
	 */
	struct net_dhcp_nic	*nics;
	size_t			 nnics;
	/*
	 * Its default route's metric, set by the caller before the start:
	 * multihome's two leases, the lower one carries.  0: the kernel's.
	 */
	int			 metric;
	/*
	 * Set by the caller before the start, both 0 (none) for the dom0's:
	 * the resolver file as an fd opened before its owner gave up the
	 * right to open it by path (0: none, by the path, resolv), and v6,
	 * IPv6 left on the NIC as it is (a container's lan0: its link's
	 * advertisements) where the dom0 turns it off.
	 */
	int			 resolv_fd;
	int			 v6;
};

/*
 * Called first thing in main() of a binary that runs net_dhcp_start: when
 * argv says this is the engine, run it and never return; otherwise return
 * at once.  Stub: returns.
 */
void	net_dhcp_engine_main(int argc, char *argv[]);

/*
 * Get ready and write an empty resolver file at `resolv`, so a session
 * that binds it finds it before the first lease; NULL writes none (the
 * net VM, or a caller that sets resolv_fd after).  The log names the
 * engine's owner who ("monitor", "net", a container's name).  -1 when
 * the file cannot be written.
 * Stub: -1.
 */
int	net_dhcp_init(struct net_dhcp *nd, const char *resolv,
	    const char *who);

/*
 * Pick the NIC (`ifname`, or NULL for a wired physical one: with carrier
 * first, then the lowest index), turn IPv6 off on it, bring it up and
 * start the engine on it; its carrier's count is nd->ups's baseline, and
 * with carrier LINK_UP goes at once (without, at net_dhcp_link's edge).
 * With no name, each wired NIC is brought up first, as nd->nics allows
 * (once each; one that failed when due again), so its carrier is read;
 * one that came up once and is admin down now is no candidate.
 * `max_ifindex` > 0 accepts only NICs whose index is at most that.  -2
 * when there is no NIC to take, -1 on a failure.  Stub: -1.
 */
int	net_dhcp_start(struct net_dhcp *nd, const char *ifname,
	    int max_ifindex);

/*
 * Whether the dom0's NIC (net_dhcp_start with no name) should be another:
 * its engine runs and has no lease, and net_dhcp_repick names another
 * wired NIC, index at most max_ifindex (0: any; -1: the NICs the dom0
 * may take not known yet -- the cold-plug window -- so none).  It reads
 * the engine's own link only, until net_dhcp_repick_due says a move can
 * happen; then the links, as a read; and only then does it bring up a
 * NIC, by its slot in nd->nics: one never up before, or
 * one whose bring-up failed and is due again, so its carrier is read.
 * A NIC that came up once and was put down stays down.  1 and
 * that NIC's name into name: the caller stops the engine and starts one
 * on it.  An address held stays (nd->bound): such an engine is never
 * moved.  Stub: 0.
 */
int	net_dhcp_moved(struct net_dhcp *nd, int max_ifindex, char *name,
	    size_t len);

/*
 * Whether a move can happen at all, from the engine's own link alone:
 * its carrier (1 up), its age, the time since quiet_ms (0: none yet),
 * the age of the exchange in flight (-1: none), ms, and whether that
 * exchange may hold the move (no other has past ROTATE).  Not sooner
 * than NET_DHCP_REPICK_MIN after the start; with no carrier, at once;
 * with carrier, after NET_DHCP_ROTATE quiet, unless an exchange in
 * flight under NET_DHCP_EXCHANGE_MS may hold it.  It reads no link.
 */
int	net_dhcp_repick_due(int cur_carrier, long long age_ms,
	    long long quiet_ms, long long exch_ms, int may_hold);

/*
 * Which NIC, once net_dhcp_repick_due says a move is due: from the
 * links c (net_if_cands), the engine's NIC cur and its carrier (1 up).
 * Its own with no carrier: the lowest index with carrier; with carrier:
 * the next index with carrier after its own, around.  The slot, or -1
 * to stay.  Only a wired NIC with carrier, never cur.  It reads no link.
 */
struct net_if_cand;
int	net_dhcp_repick(const struct net_if_cand *c, size_t n,
	    const char *cur, int cur_carrier);

/*
 * The highest interface index present now: every NIC that appears later
 * gets a higher one.  0 on failure.  Stub: 0.
 */
int	net_dhcp_ifindex_max(void);

/*
 * Read one record from the engine, check it and apply it -- nd's apply
 * first, when set, before the address goes on.  -1 when the engine is
 * gone or broke the protocol; -2 when the lease was refused (invalid,
 * apply's rules refused it, its address failed), the engine whole: the
 * dom0 stops its engine for either, which takes the address away; a
 * caller that cannot start another (a container's keeper) asks again
 * (LINK_UP, link_owed).  A refused lease leaves the old one whole; one
 * whose address fails is removed, apply's rules kept -- they only block
 * too much.  Stub: -1.
 */
int	net_dhcp_dispatch(struct net_dhcp *nd);

/* The prefix length of a mask already known to be contiguous. */
int	net_dhcp_mask_bits(uint32_t m);

/*
 * The link's carrier_up_count over rtnetlink (RTM_GETLINK: the net VM
 * has no sysfs), or -1 when it cannot be read or the link is not admin
 * up (a reading of a link that is down would make its own bring-up an
 * edge).  net_dhcp_ups_of is that judgement of the link's flags and
 * count (-1: absent).  Stub: -1.
 */
long	net_dhcp_ups(const char *ifname);
long	net_dhcp_ups_of(unsigned int flags, long count);

/*
 * The link's carrier, over rtnetlink too: 1 up, 0 down, -1 unreadable
 * or a link that is not up.  NET_UPLINK_DEV's, dev.vm's link, 0 unless
 * net_dhcp_devvm said its adapter up, whether or not it is there: it is
 * no NIC's here.  Stub: -1.
 */
int	net_dhcp_carrier(const char *ifname);
void	net_dhcp_devvm(int up);

/*
 * An up edge: *was the last reading, now this one (-1: none).  No
 * reading keeps *was and is 0; the first sets it and is 0; a change is
 * 1 -- a count that grew, or a link made again.
 */
int	net_dhcp_edge(long *was, long now);

/*
 * The reading ups (net_dhcp_ups) through net_dhcp_edge on nd->ups; on an
 * edge, or with LINK_UP owed (nd->link_owed), with an engine, LINK_UP to
 * it (MSG_DONTWAIT, MSG_NOSIGNAL).  1 an edge (sent, or no engine to send
 * to), 0 none, -1 the edge's send failed: the engine is gone, which
 * dispatch and the reap see, or wedged, and LINK_UP stays owed.  The
 * caller's tick, about once a second: it also keeps nd's time with no
 * lease and says "no offer" (NET_DHCP_NOOFFER_SAY).  Stub: 0.
 */
int	net_dhcp_link(struct net_dhcp *nd, long ups);

/*
 * A reaper saw `pid` exit: when it is this engine, log how and forget the
 * pid, and return 1.  0 otherwise.  Stub: 0.
 */
int	net_dhcp_reaped(struct net_dhcp *nd, pid_t pid, int status);

/*
 * Close the engine's socket, kill and reap the engine, and remove the
 * lease.  Stub: no-op.
 */
void	net_dhcp_stop(struct net_dhcp *nd);

#ifdef NET_DHCP_BUILT
/*
 * The engine's pieces, exposed for regress/test_net_dhcp.c.
 */

/* DHCP message types (option 53). */
#define NET_DHCP_DISCOVER	1
#define NET_DHCP_OFFER		2
#define NET_DHCP_REQUEST	3
#define NET_DHCP_ACK		5
#define NET_DHCP_NAK		6

/* A request the engine sends.  Addresses are network byte order. */
struct net_dhcp_req {
	int		type;		/* DISCOVER or REQUEST */
	uint32_t	xid;
	uint8_t		mac[6];
	uint32_t	ciaddr;		/* renewing: the bound address */
	uint32_t	reqip;		/* option 50; 0: none */
	uint32_t	server;		/* option 54; 0: none */
	const char	*sname;		/* BOOTP sname, a test build's trace; NULL */
};

/* A reply the engine parsed. */
struct net_dhcp_reply {
	int		type;		/* OFFER, ACK or NAK */
	uint32_t	yiaddr;
	uint32_t	server;		/* option 54 */
	uint32_t	mask;		/* option 1; 0: absent */
	uint32_t	router;		/* option 3, the first; 0: absent */
	uint32_t	ndns;
	uint32_t	dns[NET_DHCP_DNS_MAX];
	uint32_t	nntp;		/* option 42 */
	uint32_t	ntp[NET_DHCP_NTP_MAX];
	uint32_t	lease;		/* option 51, seconds; 0: absent */
	uint32_t	t1, t2;		/* options 58, 59; 0: absent */
};

/* The longest IP packet the engine builds or reads (IP + UDP + BOOTP). */
#define NET_DHCP_PKT_MAX	1500

/* Build the IPv4 + UDP + BOOTP bytes of `rq` into buf.  0 on overflow. */
size_t	net_dhcp_build(uint8_t *buf, size_t len, const struct net_dhcp_req *rq);

/*
 * Parse one IPv4 packet as a reply to transaction `xid` for `mac`.  0 and
 * `rp` filled when it is a well-formed OFFER, ACK or NAK; -1 otherwise.
 * `csum_ready` 0 says the kernel has not filled the UDP checksum in yet
 * (TP_STATUS_CSUMNOTREADY: a checksum-offloaded packet from this host, a
 * veth or a virtio peer); the UDP checksum is then not checked.
 */
int	net_dhcp_parse(const uint8_t *pkt, size_t len, int csum_ready,
	    uint32_t xid, const uint8_t mac[6], struct net_dhcp_reply *rp);

/*
 * The clocks of an ACK, in seconds: the lease clamped, then T1 and T2
 * from the options when they fit inside it, else half and seven eighths.
 */
void	net_dhcp_timers(const struct net_dhcp_reply *rp, uint32_t *lease,
	    uint32_t *t1, uint32_t *t2);

/*
 * The monitor's check of an engine record: a BOUND, no xid (0), a lease
 * in shape.  1: apply it; 0: refuse it.
 */
int	net_dhcp_lease_valid(const struct net_dhcp_lease *l);

/* Format the resolver file of a lease.  -1 when it does not fit. */
int	net_dhcp_resolv_format(const struct net_dhcp_lease *l, char *buf,
	    size_t len);
#endif

#endif
