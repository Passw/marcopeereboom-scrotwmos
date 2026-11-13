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

/* Where the dom0 monitor writes the resolver file. */
#define NET_DHCP_RESOLV		"/etc/resolv.conf"

/* argv[1] of a binary exec'd as the engine. */
#define NET_DHCP_ENGINE_ARG	"--dhcp-engine"

/* The name servers a lease carries at most. */
#define NET_DHCP_DNS_MAX	3
/* The time servers (option 42, 3d) a lease carries at most. */
#define NET_DHCP_NTP_MAX	4

/*
 * The engine's timing (RFC 2131 4.1, capped low: one desk): a DISCOVER's
 * backoff in seconds, doubled from MIN to MAX and from MIN again at each
 * carrier edge, each wait JITTER ms more or less at random; and a
 * REQUEST's and an INIT-REBOOT's tries, a count.  An engine looks
 * for a server for as long as it runs: MAX and JITTER are the longest a
 * server that becomes reachable (a switch port out of spanning tree,
 * about 30 s after carrier) waits for the next DISCOVER.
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
 * the next NIC with carrier by index (around) after ROTATE with no lease
 * on a NIC that has carrier -- past a switch port's spanning tree (about
 * 30 s), the cap and the exchange, so a port that is late is not left
 * before its server can answer.  ms.
 */
#define NET_DHCP_REPICK_MIN	5000
#define NET_DHCP_ROTATE		45000

/*
 * "no offer" in the log (net_dhcp_link): first after NOOFFER_SAY with
 * carrier and no lease, then each NOOFFER_AGAIN while that lasts.  ms.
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
 */
#define NET_DHCP_MAGIC		0x44484350U	/* "DHCP" */
#define NET_DHCP_OP_BOUND	1U
#define NET_DHCP_OP_LOST	2U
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
	 * The router's rules for a lease about to be applied:
	 * called by net_dhcp_dispatch with the new lease before its address
	 * goes on, nd still holding the old; non-zero refuses the lease.
	 * NULL: none.  Set after net_dhcp_init.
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
	 * The engine's start, and when it last had no lease (its start, or
	 * the net_dhcp_link before the lease went), CLOCK_MONOTONIC ms; and
	 * when "no offer" was last said, 0: not yet.
	 */
	long long		 started_ms;
	long long		 unbound_ms;
	long long		 said_ms;
	/*
	 * Its default route's metric, set by the caller before the start:
	 * multihome's two leases, the lower one carries.  0: the kernel's.
	 */
	int			 metric;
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
 * net VM).  The log names the engine's owner who ("monitor", "net").
 * -1 when the file cannot be written.
 * Stub: -1.
 */
int	net_dhcp_init(struct net_dhcp *nd, const char *resolv,
	    const char *who);

/*
 * Pick the NIC (`ifname`, or NULL for a wired physical one: with carrier
 * first, then the lowest index), turn IPv6 off on it, bring it up and
 * start the engine on it; its carrier's count is nd->ups's baseline, and
 * with carrier LINK_UP goes at once (without, at net_dhcp_link's edge).
 * `max_ifindex` > 0 accepts only NICs whose index is at most that.  -2
 * when there is no NIC to take, -1 on a failure.  Stub: -1.
 */
int	net_dhcp_start(struct net_dhcp *nd, const char *ifname,
	    int max_ifindex);

/*
 * Whether the dom0's NIC (net_dhcp_start with no name) should be another:
 * its engine runs and has no lease, and net_dhcp_repick names another
 * wired NIC, index at most max_ifindex (0: any), each brought up so its
 * carrier is read (one plugged in late too).  1 and that NIC's name into
 * name: the caller stops the engine and starts one on it.  An address
 * held stays (nd->bound): such an engine is never moved.  Stub: 0.
 */
int	net_dhcp_moved(const struct net_dhcp *nd, int max_ifindex,
	    char *name, size_t len);

/*
 * The choice net_dhcp_moved makes, from the links c (net_if_cands), the
 * engine's NIC cur and its carrier (1 up), the engine's age and the time
 * with no lease (ms): the slot of the NIC to move to, or -1 to stay (the
 * timing at NET_DHCP_REPICK_MIN and NET_DHCP_ROTATE).  Only a wired NIC
 * with carrier, never cur.  It reads no link.
 */
struct net_if_cand;
int	net_dhcp_repick(const struct net_if_cand *c, size_t n,
	    const char *cur, int cur_carrier, long long age_ms,
	    long long unbound_ms);

/*
 * The highest interface index present now: every NIC that appears later
 * gets a higher one.  0 on failure.  Stub: 0.
 */
int	net_dhcp_ifindex_max(void);

/*
 * Read one record from the engine, check it and apply it -- nd's apply
 * first, when set, before the address goes on.  -1 when the engine is
 * gone or broke the protocol, or apply refused the lease (nothing of it
 * applied): the caller stops the engine, which takes the address away.
 * A lease whose address then fails is removed, apply's rules kept -- they
 * only block too much.  Stub: -1.
 */
int	net_dhcp_dispatch(struct net_dhcp *nd);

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
 * or a link that is not up.  Stub: -1.
 */
int	net_dhcp_carrier(const char *ifname);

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

/* The monitor's check of an engine record.  1: apply it; 0: refuse it. */
int	net_dhcp_lease_valid(const struct net_dhcp_lease *l);

/* Format the resolver file of a lease.  -1 when it does not fit. */
int	net_dhcp_resolv_format(const struct net_dhcp_lease *l, char *buf,
	    size_t len);
#endif

#endif
