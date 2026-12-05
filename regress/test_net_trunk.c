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
 * test_net_trunk -- the monitor's book for the net VM's trunk
 * (lib/libsession/net_trunk.c), with no VM: the trunk is the far end of
 * a SEQPACKET pair, decoded by the switch's own net_switch_ctl, and the
 * clock is a number the test moves.  As root it also runs the one case
 * that needs a passwd file of its own, in a mount namespace; with
 * FAIL_ON_SKIP=1 a skip is the failure.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "lib/libsession/alert.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/net_trunk.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "regress/fail_on.h"
#include "vmm/vmm_exit.h"
#include "tally.h"
#include "net_tags.h"

#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define T0	1000000ULL	/* the test's clock starts here, in ms */
#define BIT(tag) NET_TAG_BIT(tag)

static const uint8_t	none[NET_SWITCH_TAG_BYTES];


/* The monitor's end m (the book sends on it) and the trunk's end t. */
static void
pair(int *m, int *t)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		perror("socketpair");
		exit(1);
	}
	*m = sv[0];
	*t = sv[1];
}

/*
 * Each tag's reach, the monitor's: tag 2's lan, every other's guest; and
 * its rate, a gigabit.
 */
static int	reaches[NET_SWITCH_PORTS];
static uint64_t	gig[NET_SWITCH_PORTS];

static void
noports(int *ports)
{
	int	i;

	for (i = 0; i < NET_SWITCH_PORTS; i++) {
		ports[i] = -1;
		reaches[i] = i == 1 ? SESSION_REACH_LAN : SESSION_REACH_GUEST;
		gig[i] = NET_SWITCH_PORT_RATE;
	}
}

/* A port pair: the switch end into ports[tag - 1], the client end out. */
static int
port(int *ports, uint32_t tag)
{
	int	sv[2];

	if (net_switch_pair(sv) != 0) {
		perror("net_switch_pair");
		exit(1);
	}
	ports[tag - 1] = sv[0];
	return (sv[1]);
}

/* The trunk takes one record: 0 applied, else the errno. */
static int
take(struct net_switch *sw, int t, uint32_t *tag)
{
	return (net_switch_ctl(sw, t, T0, tag) == 0 ? 0 : errno);
}

static void
test_start(void)
{
	struct net_trunk	tr;

	net_trunk_init(&tr);
	tally_check(tr.pid == -1 && tr.ctl == -1 && net_tags_are(tr.sent, 0),
	    "init: no trunk, an empty book");
	tally_check(net_trunk_due_ms(&tr, 0, T0) == NET_TRUNK_NOT_DUE,
	    "due: no live switch port, no trunk");
	tally_check(net_trunk_due_ms(&tr, 1, T0) == 0,
	    "due: a live port and no wait: start one now");
	net_trunk_started(&tr, 100, 7, T0);
	tally_check(net_trunk_due_ms(&tr, 1, T0) == NET_TRUNK_NOT_DUE,
	    "due: one runs: not a second");
	net_trunk_init(&tr);
	net_trunk_start_failed(&tr, T0);
	tally_check(net_trunk_due_ms(&tr, 1, T0) == NET_TRUNK_RETRY_MS &&
	    net_trunk_due_ms(&tr, 1, T0 + NET_TRUNK_RETRY_MS - 1) == 1 &&
	    net_trunk_due_ms(&tr, 1, T0 + NET_TRUNK_RETRY_MS) == 0 &&
	    net_trunk_due_ms(&tr, 1, T0 + 2 * NET_TRUNK_RETRY_MS) == 0,
	    "due: a failed start waits NET_TRUNK_RETRY_MS, counted down");
}

/* A tap's tag goes as ADD_TAP, a socket's as ADD. */
/*
 * A late slot's port and the backup's: slot 199's tag 200, and the last
 * tag, NET_TAG_BACKUP, past every slot's -- each an ADD, each sent.
 */
static void
test_ctl_owed_late(void)
{
	struct net_trunk	tr;
	struct net_switch_ctl	ra, rb;
	int			ports[NET_SWITCH_PORTS], m, t, fa = -1, fb = -1;

	net_trunk_init(&tr);
	noports(ports);
	pair(&m, &t);
	(void)port(ports, 200);
	(void)port(ports, NET_TAG_BACKUP);
	net_trunk_started(&tr, 100, m, T0);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    net_rec_recv(t, &ra, sizeof(ra), &fa) == 0 &&
	    net_rec_recv(t, &rb, sizeof(rb), &fb) == 0 &&
	    ra.tag == 200 && ra.op == NET_SWITCH_CTL_ADD && fa != -1 &&
	    rb.tag == NET_TAG_BACKUP && rb.op == NET_SWITCH_CTL_ADD &&
	    fb != -1 && isset(tr.sent, 199) &&
	    isset(tr.sent, NET_TAG_BACKUP - 1),
	    "ctl: slot 199's tag 200 and the backup's last tag: each sent");
	if (fa != -1)
		close(fa);
	if (fb != -1)
		close(fb);
	close(t);
	net_trunk_started(&tr, -1, -1, T0);
}

static void
test_ctl_owed_tap(void)
{
	struct net_trunk	tr;
	struct net_switch_ctl	r1, r5;
	int			ports[NET_SWITCH_PORTS], m, t, f1 = -1, f5 = -1;
	uint8_t			taps[NET_SWITCH_TAG_BYTES];

	net_trunk_init(&tr);
	noports(ports);
	pair(&m, &t);
	(void)port(ports, 1);
	(void)port(ports, 5);
	net_trunk_started(&tr, 100, m, T0);
	net_tags_set(taps, BIT(5));
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, taps, T0) == 0 &&
	    net_rec_recv(t, &r1, sizeof(r1), &f1) == 0 &&
	    net_rec_recv(t, &r5, sizeof(r5), &f5) == 0 &&
	    r1.tag == 1 && r1.op == NET_SWITCH_CTL_ADD &&
	    r5.tag == 5 && r5.op == NET_SWITCH_CTL_ADD_TAP && f1 != -1 &&
	    f5 != -1, "ctl: a tap's tag an ADD_TAP, a socket's an ADD");
	if (f1 != -1)
		close(f1);
	if (f5 != -1)
		close(f5);
	close(t);
	net_trunk_started(&tr, -1, -1, T0);
}

static void
test_ctl_owed_del(void)
{
	struct net_switch	sw;
	struct net_trunk	tr;
	int			ports[NET_SWITCH_PORTS], m, t, c1, c5;
	uint32_t		tag;

	net_switch_init(&sw);
	net_trunk_init(&tr);
	noports(ports);
	pair(&m, &t);
	c1 = port(ports, 1);
	c5 = port(ports, 5);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    net_tags_are(tr.sent, 0),
	    "ctl: no trunk, nothing sent");
	net_trunk_started(&tr, 100, m, T0);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    net_tags_are(tr.sent, BIT(1) | BIT(5)) &&
	    !net_trunk_wants_write(&tr),
	    "ctl: an ADD for each live port, the book says so");
	tally_check(take(&sw, t, &tag) == 0 && tag == 1 &&
	    take(&sw, t, &tag) == 0 && tag == 5 &&
	    take(&sw, t, &tag) == EAGAIN,
	    "the trunk takes ADD 1 and ADD 5, and nothing else");
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    take(&sw, t, &tag) == EAGAIN, "ctl again: nothing sent twice");
	tally_check(net_trunk_del(&tr, 1) == 0 &&
	    net_tags_are(tr.sent, BIT(5)) &&
	    take(&sw, t, &tag) == 0 && tag == 1 &&
	    sw.bytag[1] == 0, "del 1: the trunk was sent its ADD: a DEL");
	tally_check(net_trunk_del(&tr, 2) == 0 && net_trunk_del(&tr, 0) == 0 &&
	    net_trunk_del(&tr, NET_SWITCH_PORTS + 1) == 0 &&
	    take(&sw, t, &tag) == EAGAIN,
	    "del of a port never sent, or out of range: nothing");
	(void)close(ports[0]);
	(void)close(ports[4]);
	(void)close(c1);
	(void)close(c5);
	net_switch_close(&sw);
	(void)close(t);
	(void)close(m);
}

/* A port sent at another rate: a RATE, no fd; the switch takes it. */
static void
test_ctl_owed_rate(void)
{
	struct net_switch	sw;
	struct net_trunk	tr;
	struct net_switch_ctl	r;
	uint64_t		rate[NET_SWITCH_PORTS];
	int			ports[NET_SWITCH_PORTS], m, t, c5, fd = -1;
	uint32_t		tag;

	net_switch_init(&sw);
	net_trunk_init(&tr);
	noports(ports);
	memcpy(rate, gig, sizeof(rate));
	pair(&m, &t);
	c5 = port(ports, 5);
	net_trunk_started(&tr, 100, m, T0);
	rate[4] = 312500000;	/* 2.5 Gbit/s */
	tally_check(net_trunk_ctl_owed(&tr, ports, rate, none, T0) == 0 &&
	    take(&sw, t, &tag) == 0 && tag == 5 &&
	    sw.port[sw.bytag[5] - 1].rate == 312500000 &&
	    sw.port[sw.bytag[5] - 1].burst == NET_SWITCH_BURST(312500000),
	    "ctl: a port's ADD at its own rate, the burst 16 ms of it");
	rate[4] = NET_SWITCH_PORT_RATE;
	tally_check(net_trunk_ctl_owed(&tr, ports, rate, none, T0) == 0 &&
	    net_rec_recv(t, &r, sizeof(r), &fd) == 0 && fd == -1 &&
	    r.op == NET_SWITCH_CTL_RATE && r.tag == 5 &&
	    r.rate == NET_SWITCH_PORT_RATE &&
	    r.burst == NET_SWITCH_BURST(NET_SWITCH_PORT_RATE) &&
	    tr.rate[4] == NET_SWITCH_PORT_RATE,
	    "ctl: its rate changed: a RATE with no fd, the book says so");
	tally_check(net_trunk_ctl_owed(&tr, ports, rate, none, T0) == 0 &&
	    take(&sw, t, &tag) == EAGAIN, "ctl again: the RATE not sent twice");
	(void)close(ports[4]);
	(void)close(c5);
	net_switch_close(&sw);
	(void)close(t);
	(void)close(m);
}

static void
test_wait_stall(void)
{
	struct net_switch	sw;
	struct net_trunk	tr;
	int			ports[NET_SWITCH_PORTS], cl[NET_SWITCH_PORTS];
	int			m, t, i, small = 1, n;
	uint32_t		tag;

	net_switch_init(&sw);
	net_trunk_init(&tr);
	noports(ports);
	pair(&m, &t);
	(void)setsockopt(m, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
	for (i = 1; i <= NET_SWITCH_PORTS; i++)
		cl[i - 1] = port(ports, (uint32_t)i);
	net_trunk_started(&tr, 100, m, T0);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    !net_tags_are(tr.sent, 0) && !net_tags_all(tr.sent) &&
	    net_trunk_wants_write(&tr),
	    "ctl: a full end: some ADDs went, the rest wait for room");
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none,
	    T0 + NET_TRUNK_STALL_MS) == 0,
	    "ctl: waiting NET_TRUNK_STALL_MS is not a stall yet");
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none,
	    T0 + NET_TRUNK_STALL_MS + 1) == -1,
	    "ctl: waiting past it is: kill the trunk");
	/*
	 * A trunk that takes them slowly is not stalled: each ADD it takes
	 * restarts the clock.  Read one record, and past the stall from the
	 * first wait the next owed send still goes on.
	 */
	n = take(&sw, t, &tag) == 0;
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none,
	    T0 + NET_TRUNK_STALL_MS + 1) == 0,
	    "ctl: an ADD taken restarts the stall clock (slow is not stuck)");
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none,
	    T0 + 2 * NET_TRUNK_STALL_MS + 2) == -1,
	    "ctl: and it runs again: none taken since, a stall");
	/* The trunk reads; each call sends what the room takes. */
	for (i = 0; i < 100 && net_trunk_wants_write(&tr); i++) {
		for (; take(&sw, t, &tag) == 0; n++)
			continue;
		(void)net_trunk_ctl_owed(&tr, ports, gig, none,
		    T0 + 2 * NET_TRUNK_STALL_MS + 3);
	}
	for (; take(&sw, t, &tag) == 0; n++)
		continue;
	tally_check(net_tags_all(tr.sent) &&
	    !net_trunk_wants_write(&tr) && tr.pend_ms == 0,
	    "ctl: as the trunk reads, the rest go, and nothing waits");
	tally_check(n == NET_SWITCH_PORTS,
	    "the trunk took all of them, once each");
	net_trunk_killed(&tr, 1);
	tally_check(!net_trunk_wants_write(&tr),
	    "killed: the end is polled no more");
	for (i = 0; i < NET_SWITCH_PORTS; i++) {
		(void)close(ports[i]);
		(void)close(cl[i]);
	}
	net_switch_close(&sw);
	(void)close(t);
	(void)close(m);
}

static void
test_gone_killed(void)
{
	struct net_trunk	tr;
	struct sigaction	sa, old;
	int			ports[NET_SWITCH_PORTS], m, t, c1, c2;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	(void)sigaction(SIGPIPE, &sa, &old);
	net_trunk_init(&tr);
	noports(ports);
	pair(&m, &t);
	c1 = port(ports, 1);
	net_trunk_started(&tr, 100, m, T0);
	(void)net_trunk_ctl_owed(&tr, ports, gig, none, T0);
	(void)close(t);
	c2 = port(ports, 2);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == -1,
	    "ctl: the trunk is gone (EPIPE): kill it");
	tally_check(net_trunk_del(&tr, 1) == -1 && net_tags_are(tr.sent, 0),
	    "del to a gone trunk fails: kill it; the port is off the book");
	net_trunk_killed(&tr, 1);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    net_tags_are(tr.sent, 0) &&
	    !net_trunk_wants_write(&tr),
	    "killed: nothing is sent until the reap");
	net_tags_set(tr.sent, BIT(2));
	tally_check(net_trunk_del(&tr, 2) == 0 && net_tags_are(tr.sent, 0),
	    "killed: a release sends no DEL and drops the port from the book");
	net_trunk_init(&tr);
	net_tags_set(tr.sent, BIT(4));
	tally_check(net_trunk_del(&tr, 4) == 0 && net_tags_are(tr.sent, 0),
	    "no trunk: a release drops the port from the book, sends nothing");
	(void)sigaction(SIGPIPE, &old, NULL);
	(void)close(ports[0]);
	(void)close(ports[1]);
	(void)close(c1);
	(void)close(c2);
}

static void
test_reap_backoff(void)
{
	struct net_trunk	tr;
	uint64_t		now = T0;
	int			m, t, i, said;

	net_trunk_init(&tr);
	pair(&m, &t);
	net_trunk_started(&tr, 100, m, now);
	net_tags_set(tr.sent, BIT(3));
	tally_check(net_trunk_reaped(&tr, 101, 0, now) == 0 && tr.pid == 100 &&
	    net_trunk_reaped(&tr, -1, 0, now) == 0,
	    "reaped: another pid is not the trunk");
	tally_check(net_trunk_reaped(&tr, 100, 0, now) != 0 && tr.pid == -1 &&
	    tr.ctl == -1 && net_tags_are(tr.sent, 0) && fcntl(m, F_GETFD) == -1,
	    "reaped: the end closed, the book cleared");
	tally_check(net_trunk_due_ms(&tr, 1,
	    now + NET_TRUNK_RETRY_MS - 1) == 1 &&
	    net_trunk_due_ms(&tr, 1, now + NET_TRUNK_RETRY_MS) == 0,
	    "backoff: the first end waits NET_TRUNK_RETRY_MS");
	tally_check(net_trunk_capped(&tr) == 0,
	    "capped: the first end is not at the longest wait");
	for (i = 0, said = 0; i < 20; i++) {
		now = tr.rs.next_ms;
		net_trunk_started(&tr, 200, -1, now);
		(void)net_trunk_reaped(&tr, 200, 0, now + 1);
		said += net_trunk_capped(&tr);
	}
	tally_check(tr.rs.next_ms - (now + 1) == NET_TRUNK_BACKOFF_MS,
	    "backoff: doubling, capped at NET_TRUNK_BACKOFF_MS");
	tally_check(said == 1,
	    "capped: said once for twenty ends at the cap");
	now = tr.rs.next_ms;
	net_trunk_started(&tr, 300, -1, now);
	tr.lived = 1;				/* its READY taken */
	(void)net_trunk_reaped(&tr, 300, 0, now + NET_TRUNK_STABLE_MS);
	tally_check(tr.rs.next_ms ==
	    now + NET_TRUNK_STABLE_MS + NET_TRUNK_RETRY_MS &&
	    net_trunk_capped(&tr) == 0,
	    "backoff: a trunk that lived NET_TRUNK_STABLE_MS resets it");
	for (i = 0, said = 0; i < 20; i++) {
		now = tr.rs.next_ms;
		net_trunk_started(&tr, 400, -1, now);
		(void)net_trunk_reaped(&tr, 400, 0, now + 1);
		said += net_trunk_capped(&tr);
	}
	tally_check(said == 1,
	    "capped: after a reset, said once again at the cap");
	now = tr.rs.next_ms;
	net_trunk_started(&tr, 500, -1, now);
	tr.lived = 1;
	(void)net_trunk_reaped(&tr, 500, 0, now + NET_TRUNK_STABLE_MS);
	tally_check(tr.rs.at_cap == 0 && net_trunk_capped(&tr) == 0,
	    "backoff: a lived trunk's restart leaves the cap");
	(void)close(t);
}

/* waitpid statuses, as the kernel lays them out. */
#define EXITED(c)	((c) << 8)
#define SIGNALED(s)	(s)

/*
 * The end's alert from the reap itself: its own end; the monitor's
 * kill only when the kill ended it; no kill carried to the next start;
 * the cap reached by starts that failed; and a trunk killed before its
 * READY -- overdue, every time -- never resets the backoff.
 */
/*
 * The cells where a container would get the host's network, or the NAT
 * off BYOL (the appliance, a test's init), with no lease or on the switch, or
 * uid 0 a path.
 */
static int
nat_path_container_cells(void)
{
	int	r, u, l, p, n, bad = 0;

	for (r = 0; r < 2; r++)
		for (u = 0; u < 2; u++)
			for (l = 0; l < 2; l++)
				for (p = 0; p < 2; p++) {
					n = net_trunk_nat_path(1, r, u, l, p,
					    1000);
					bad += n == SESSION_NET_HOST ||
					    (n == SESSION_NET_NAT &&
					    (!p || !l || (r && u))) ||
					    net_trunk_nat_path(1, r, u, l, p,
					    0) != SESSION_NET_NONE;
				}
	return (bad);
}

static void
test_reap_end(void)
{
	struct net_trunk	tr;
	uint64_t		now = T0;
	uint64_t		gen;
	int			i, said;

	net_trunk_init(&tr);
	net_trunk_started(&tr, 500, -1, now);
	tally_check(net_trunk_reaped(&tr, 500, EXITED(VMM_EXIT_CRASH), now) ==
	    ALERT_NET_CRASH, "end: its own crash");
	net_trunk_started(&tr, 501, -1, now);
	net_trunk_killed(&tr, 1);
	tally_check(net_trunk_reaped(&tr, 501, SIGNALED(SIGKILL), now) ==
	    ALERT_NET_KILL, "end: the monitor's kill, which ended it");
	net_trunk_started(&tr, 502, -1, now);
	net_trunk_killed(&tr, 1);
	tally_check(net_trunk_reaped(&tr, 502, SIGNALED(SIGSYS), now) ==
	    ALERT_NET_FILTER,
	    "end: killed, but dead of its filter first: its filter");
	net_trunk_started(&tr, 503, -1, now);
	tally_check(net_trunk_reaped(&tr, 503, SIGNALED(SIGKILL), now) ==
	    ALERT_NET_KILLED, "end: no kill carried to the next start");
	net_trunk_started(&tr, 504, -1, now);
	gen = tr.gen;
	net_trunk_killed(&tr, 0);
	tally_check(tr.killed && tr.gen == gen + 1 &&
	    net_trunk_reaped(&tr, 504, SIGNALED(SIGKILL), now) ==
	    ALERT_NET_KILLED, "end: dead before the monitor's kill (another's "
	    "SIGKILL): fenced all the same, its alert what killed it");

	/* A nat session's path, a VM's and a container's. */
	tally_check(net_trunk_nat_path(0, 1, 1, 0, 0,
	    1000) == SESSION_NET_SWITCH &&
	    net_trunk_nat_path(0, 1, 1, 1, 0, 1000) == SESSION_NET_SWITCH &&
	    net_trunk_nat_path(0, 1, 0, 1, 0, 1000) == SESSION_NET_NAT &&
	    net_trunk_nat_path(0, 0, 1, 1, 0, 1000) == SESSION_NET_NAT &&
	    net_trunk_nat_path(0, 0, 0, 0, 0, 1000) == SESSION_NET_NONE &&
	    net_trunk_nat_path(0, 1, 1, 0, 0, 0) == SESSION_NET_SWITCH,
	    "nat path: a VM on the switch with a trunk and a NIC; else "
	    "the dom0's tap with a lease; else none");
	/* Which sessions an approval ends: running, waiting, not ending. */
	{
		struct net_trunk_waiter	w[] = {
			{ "work", 1, 1, 0 },	/* ended */
			{ "dev", 1, 0, 0 },	/* on the switch, a tap */
			{ "mail", 1, 1, 1 },	/* a destroy under way */
			{ "gone", 0, 1, 0 },	/* its slot free */
			{ "play", 1, 1, 0 },	/* ended */
		};
		char			names[16];

		tally_check(net_trunk_waits_n(w, 5) == 2 &&
		    net_trunk_waits_end(w, 5, names, sizeof(names)) == 2 &&
		    strcmp(names, "work, play") == 0 && !w[0].waits &&
		    w[0].ending && w[4].ending && !w[1].ending &&
		    w[2].waits && w[3].waits && !w[3].ending &&
		    net_trunk_waits_n(w, 5) == 0 &&
		    net_trunk_waits_end(w, 5, names, sizeof(names)) == 0 &&
		    names[0] == '\0', "nic waits: an approval ends each "
		    "running session that waits, not one ending already, "
		    "not twice; their names");
		w[0].waits = w[4].waits = 1;
		w[0].ending = w[4].ending = 0;
		tally_check(net_trunk_waits_end(w, 5, names, 8) == 2 &&
		    strcmp(names, "work, p") == 0, "nic waits: the names "
		    "cut short, every one ended");
	}
	tally_check(net_trunk_nic_waits(0, 1, 0, 0, 1000) &&
	    net_trunk_nic_waits(1, 1, 0, 0, 1000) &&
	    !net_trunk_nic_waits(0, 1, 1, 0, 1000) &&
	    !net_trunk_nic_waits(1, 1, 1, 1, 1000) &&
	    !net_trunk_nic_waits(0, 0, 0, 0, 1000) &&
	    !net_trunk_nic_waits(1, 1, 0, 0, 0),
	    "nic waits: none for want of a NIC alone, a VM's or a "
	    "container's; not one on the dom0's tap or BYOL's NAT, with no "
	    "trunk, or a container as uid 0");
	tally_check(net_trunk_nat_path(1, 1, 1, 0, 0,
	    1000) == SESSION_NET_SWITCH &&
	    net_trunk_nat_path(1, 1, 0, 1, 0, 1000) == SESSION_NET_NONE &&
	    net_trunk_nat_path(1, 0, 1, 1, 0, 1000) == SESSION_NET_NONE &&
	    net_trunk_nat_path(1, 1, 1, 1, 0, 0) == SESSION_NET_NONE,
	    "nat path: a container on the switch with a trunk and a NIC; "
	    "else none; as uid 0 none");
	tally_check(net_trunk_nat_path(1, 1, 1, 0, 1,
	    1000) == SESSION_NET_SWITCH &&
	    net_trunk_nat_path(1, 0, 0, 1, 1, 1000) == SESSION_NET_NAT &&
	    net_trunk_nat_path(1, 1, 0, 1, 1, 1000) == SESSION_NET_NAT &&
	    net_trunk_nat_path(1, 0, 0, 1, 1, 0) == SESSION_NET_NONE &&
	    net_trunk_nat_path(0, 0, 0, 1, 1, 1000) == SESSION_NET_NAT &&
	    net_trunk_nat_path(0, 0, 0, 0, 1, 1000) == SESSION_NET_NONE,
	    "nat path, BYOL: a container on the switch "
	    "when there is one, else the host's NAT as a VM's, as uid 0 none; "
	    "a VM as on the appliance");
	tally_check(nat_path_container_cells() == 0,
	    "nat path: a container never the host's network, the NAT on "
	    "BYOL alone, with a lease and no switch, as uid 0 never any path, "
	    "in every cell");

	/* The exiting flag read from a stat line, parsed by its last paren. */
	tally_check(net_trunk_exiting(
	    "123 (swm-vmm) S 1 123 123 0 -1 4210756 5 "
	    "0") == 1 &&
	    net_trunk_exiting("123 (swm-vmm) S 1 123 123 0 -1 4210752 5 "
	    "0") == 0 &&
	    net_trunk_exiting("123 (a) b (c) R 1 2 3 4 5 4") == 1,
	    "exiting: PF_EXITING in field 9, set and not; a comm with parens");
	tally_check(net_trunk_exiting("123 swm-vmm S 1") == -1 &&
	    net_trunk_exiting("123 (x)R 1 2 3 4 5 4 0") == -1 &&
	    net_trunk_exiting("123 (x) R 1 2 3") == -1 &&
	    net_trunk_exiting("123 (x) R 1 2 3 4 5 z 0") == -1 &&
	    net_trunk_exiting("123 (x) R 1 2 3 4 5 4x 0") == -1 &&
	    net_trunk_exiting("123 (x) R 1 2 3 4 5 "
	    "99999999999999999999999 0") == -1,
	    "exiting: no paren, none after it, short, not a number, "
	    "overflow: -1");

	net_trunk_init(&tr);
	for (i = 0, said = 0; i < 20; i++) {
		net_trunk_start_failed(&tr, now);
		said += net_trunk_capped(&tr);
		now = tr.rs.next_ms;
	}
	tally_check(said == 1,
	    "capped: starts that failed reach the cap, said once");

	net_trunk_init(&tr);
	for (i = 0, said = 0; i < 20; i++) {
		net_trunk_started(&tr, 600, -1, now);
		net_trunk_killed(&tr, 1);
		now += 2 * NET_TRUNK_STABLE_MS;	/* overdue, well past */
		(void)net_trunk_reaped(&tr, 600, SIGNALED(SIGKILL), now);
		said += net_trunk_capped(&tr);
		now = tr.rs.next_ms;
	}
	tally_check(said == 1 && tr.rs.fails > 0,
	    "backoff: killed before its READY, long lived or not, no reset: "
	    "the cap comes");
}

static void
test_config(void)
{
	struct session_config	cfg;
	char			err[128];

	memset(&cfg, 0x5a, sizeof(cfg));
	tally_check(net_trunk_config(&cfg, "/x/swm-vmm", err,
	    sizeof(err)) == 0 &&
	    strcmp(cfg.name, NET_TRUNK_NAME) == 0 &&
	    strcmp(cfg.daemon_path, "/x/swm-vmm") == 0 &&
	    cfg.kind == SESSION_KIND_VM && cfg.net == SESSION_NET_TRUNK &&
	    cfg.session_uid == NET_TRUNK_UID && cfg.run_uid == NET_TRUNK_UID &&
	    cfg.seccomp == SESSION_SECCOMP_BASIC &&
	    cfg.vm_ram == NET_TRUNK_RAM &&
	    cfg.cg_mem_max == NET_TRUNK_RAM + NET_TRUNK_VMM_MEM &&
	    cfg.bus_fd == -1 && cfg.kernel_path == NULL && cfg.argv == NULL,
	    "config: from nothing: the trunk's name, uid, mode, RAM, limits");
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == 0,
	    "config: it passes session_config_validate");
	/* A NIC measure's: the trunk's, its own name and uid. */
	memset(&cfg, 0x5a, sizeof(cfg));
	tally_check(net_nicm_config(&cfg, "/x/swm-vmm", err,
	    sizeof(err)) == 0 &&
	    strcmp(cfg.name, NET_NICM_NAME) == 0 &&
	    strcmp(cfg.name, NET_TRUNK_NAME) != 0 &&
	    cfg.kind == SESSION_KIND_VM && cfg.net == SESSION_NET_TRUNK &&
	    cfg.session_uid == NET_NICM_UID && cfg.run_uid == NET_NICM_UID &&
	    NET_NICM_UID != NET_TRUNK_UID &&
	    cfg.vm_ram == NET_TRUNK_RAM &&
	    session_config_validate(&cfg, err, sizeof(err)) == 0,
	    "config: a NIC measure's, its own name and uid, valid");
}

/*
 * A user's own user namespace, its id mapped to itself as root there, so
 * a mount namespace of its own may be made and what it writes -- a
 * coverage build's counts -- stays the user's.  0 or -1.
 */
static int
own_ns(void)
{
	char	map[64];
	uid_t	uid = getuid();
	gid_t	gid = getgid();
	int	fd, n, bad = 0;

	if (unshare(CLONE_NEWUSER) != 0)
		return (-1);
	if ((fd = open("/proc/self/setgroups", O_WRONLY)) != -1) {
		bad |= write(fd, "deny", 4) != 4;
		(void)close(fd);
	}
	n = snprintf(map, sizeof(map), "%u %u 1\n", (unsigned)uid,
	    (unsigned)uid);
	if ((fd = open("/proc/self/uid_map", O_WRONLY)) == -1)
		return (-1);
	bad |= write(fd, map, (size_t)n) != n;
	(void)close(fd);
	n = snprintf(map, sizeof(map), "%u %u 1\n", (unsigned)gid,
	    (unsigned)gid);
	if ((fd = open("/proc/self/gid_map", O_WRONLY)) == -1)
		return (-1);
	bad |= write(fd, map, (size_t)n) != n;
	(void)close(fd);
	return (bad ? -1 : 0);
}

/*
 * In a mount namespace -- a user's own namespace when not root -- a
 * passwd line on the trunk's uid and one on a NIC measure's: each
 * config refused.  Skipped where no user namespace is given (a kernel
 * or an LSM refusing it).
 */
static void
test_config_real_user(void)
{
	struct session_config	cfg;
	char			err[128], path[] = "/tmp/trunkpw.XXXXXX";
	pid_t			pid;
	int			fd, st;

	if ((fd = mkstemp(path)) == -1 ||
	    dprintf(fd, "root:x:0:0::/root:/bin/sh\n"
	    "squat:x:%u:%u::/:/bin/sh\n"
	    "squat2:x:%u:%u::/:/bin/sh\n", (unsigned)NET_TRUNK_UID,
	    (unsigned)NET_TRUNK_UID, (unsigned)NET_NICM_UID,
	    (unsigned)NET_NICM_UID) < 0)
		exit(1);
	(void)close(fd);
	if ((pid = fork()) == 0) {
		if (geteuid() != 0 && own_ns() != 0)
			_exit(3);
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount(path, "/etc/passwd", NULL, MS_BIND, NULL) != 0)
			_exit(2);
		/* exit, not _exit: a coverage build writes its counts. */
		if (net_trunk_config(&cfg, "/x", err, sizeof(err)) != -1 ||
		    strstr(err, "real user") == NULL)
			exit(1);
		err[0] = '\0';
		exit(net_nicm_config(&cfg, "/x", err, sizeof(err)) == -1 &&
		    strstr(err, "real user") != NULL ? 0 : 1);
	}
	st = -1;
	(void)waitpid(pid, &st, 0);
	(void)unlink(path);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 3) {
		tally_skip_note(1, "no user namespace; the trunk's uid in "
		    "passwd not run");
		return;
	}
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "config: the trunk's uid, a NIC measure's, in passwd: refused");
}

/* --- the sync channel ------------------------------------------------ */

/* A record from the compositor, as the monitor takes it; the action. */
static int
got(struct net_trunk *t, uint64_t op, uint64_t gen, uint64_t tag)
{
	struct mon_sync_rec	r;

	r.op = op;
	r.gen = gen;
	r.tag = tag;
	r.addr = 0;
	r.reach = 0;
	return (net_trunk_chan_rec(t, &r, -1));
}

/* One record the compositor's end c holds, or op 0 when none waits. */
static struct mon_sync_rec
chan_rec(int c, int *fd)
{
	struct mon_sync_rec	r;

	if (net_rec_recv(c, &r, sizeof(r), fd) != 0)
		memset(&r, 0, sizeof(r));
	return (r);
}

/*
 * A trunk as the monitor starts it, the book's ends wired: ctl m to the
 * trunk's t, the sync channel ch to the compositor's c, and sent[] the
 * tags whose control ADD the trunk took.
 */
static void
chan_trunk(struct net_trunk *tr, int *m, int *t, int *ch, int *c)
{
	net_trunk_init(tr);
	pair(m, t);
	pair(ch, c);
	tr->chan = *ch;
	net_trunk_started(tr, 100, *m, T0);
}

/*
 * The trunk's bus and READY: TRUNK of the generation, with the
 * compositor's end, and no copy kept; nothing on the channel before
 * READY; a READY of another generation, or of a killed trunk, taken for
 * nothing; READY due by the start + NET_TRUNK_RELAY_MS.
 */
static void
test_chan_ready(void)
{
	struct net_trunk	tr;
	struct mon_sync_rec	r;
	int			m, t, ch, c, pv[2], fd, ports[NET_SWITCH_PORTS];

	chan_trunk(&tr, &m, &t, &ch, &c);
	tally_check(tr.gen == 1 && !tr.ready && tr.ready_by ==
	    T0 + NET_TRUNK_RELAY_MS, "chan: started: generation 1, READY due");
	if (pipe(pv) != 0 || fcntl(pv[0], F_SETFL, O_NONBLOCK) != 0)
		exit(1);
	tally_check(net_trunk_bus(&tr, pv[1]) == 0, "chan: its bus sent");
	r = chan_rec(c, &fd);
	tally_check(r.op == MON_SYNC_TRUNK && r.gen == 1 && fd >= 0,
	    "chan: TRUNK of generation 1, the end with it");
	if (fd >= 0)
		(void)close(fd);
	tally_check(read(pv[0], &r, 1) == 0, "chan: the monitor kept no copy");
	(void)close(pv[0]);

	noports(ports);
	ports[1] = 5;
	net_tags_set(tr.sent, BIT(2));
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_tags_are(tr.chan_sent, 0) &&
	    chan_rec(c, &fd).op == 0, "chan: before READY: nothing sent");
	tally_check(got(&tr, MON_SYNC_READY, 2, 0) == NET_TRUNK_REC_NONE &&
	    !tr.ready,
	    "chan: a READY of another generation: stale, nothing");
	tally_check(got(&tr, MON_SYNC_TIME, 1, NET_TIME_OFFSET) ==
	    NET_TRUNK_REC_BAD, "chan: a TIME before READY: refused");
	tally_check(got(&tr, MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE) ==
	    NET_TRUNK_REC_BAD && !tr.lease,
	    "chan: an UPLINK before READY: refused, no lease");
	tally_check(!net_trunk_overdue(&tr, T0 + NET_TRUNK_RELAY_MS) &&
	    net_trunk_overdue(&tr, T0 + NET_TRUNK_RELAY_MS + 1),
	    "chan: no READY past the relay's deadline: overdue");
	tally_check(got(&tr, MON_SYNC_READY, 1, 0) == NET_TRUNK_REC_READY &&
	    tr.ready &&
	    !net_trunk_overdue(&tr, T0 + 10 * NET_TRUNK_RELAY_MS),
	    "chan: READY of generation 1: ready, nothing overdue");
	tally_check(got(&tr, MON_SYNC_TIME, 1, NET_TIME_OFFSET) ==
	    NET_TRUNK_REC_TIME && got(&tr, MON_SYNC_TIME, 1, NET_TIME_STEP) ==
	    NET_TRUNK_REC_TIME, "chan: a TIME of the ready trunk: TIME");
	tally_check(got(&tr, MON_SYNC_TIME, 2, NET_TIME_OFFSET) ==
	    NET_TRUNK_REC_NONE && got(&tr, MON_SYNC_TIME, 1, 3) ==
	    NET_TRUNK_REC_BAD,
	    "chan: a TIME of another generation stale, of op 3 refused");
	tally_check(got(&tr, MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE) ==
	    NET_TRUNK_REC_UPLINK && tr.lease &&
	    got(&tr, MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE) ==
	    NET_TRUNK_REC_NONE && tr.lease,
	    "chan: an UPLINK's lease: UPLINK, the same again nothing");
	tally_check(got(&tr, MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_NONE) ==
	    NET_TRUNK_REC_UPLINK && !tr.lease &&
	    got(&tr, MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE) ==
	    NET_TRUNK_REC_UPLINK && tr.lease,
	    "chan: the lease gone, then back: UPLINK each");
	net_trunk_killed(&tr, 1);
	tally_check(tr.gen == 2 && !tr.ready && !tr.lease &&
	    got(&tr, MON_SYNC_TIME, 2, NET_TIME_OFFSET) == NET_TRUNK_REC_NONE &&
	    got(&tr, MON_SYNC_READY, 2, 0) == NET_TRUNK_REC_NONE &&
	    got(&tr, MON_SYNC_LOST, 2, 0) == NET_TRUNK_REC_NONE &&
	    got(&tr, MON_SYNC_DROPPED, 2, 3) == NET_TRUNK_REC_NONE &&
	    !net_trunk_overdue(&tr, UINT64_MAX) &&
	    !net_trunk_chan_wants_write(&tr),
	    "chan: killed: a new generation, and nothing claiming it taken");
	(void)close(m);
	(void)close(t);
	(void)close(ch);
	(void)close(c);

	net_trunk_init(&tr);
	if (pipe(pv) != 0 || fcntl(pv[0], F_SETFL, O_NONBLOCK) != 0)
		exit(1);
	tally_check(net_trunk_bus(&tr, pv[1]) == -1 && read(pv[0], &r, 1) == 0,
	    "chan: no channel: the bus not sent, and closed");
	(void)close(pv[0]);
}

/*
 * The ports on the channel: an ADD at the tag's plan for every live port
 * the trunk took, once; a release of one holds its slot, owes its DEL,
 * which goes before any ADD; only the DROPPED of this generation for a
 * dropping tag whose DEL went sends the control DEL and frees the slot;
 * a DROPPED NET_TRUNK_RELAY_MS late is overdue.
 */
static void
test_chan_ports(void)
{
	struct net_trunk	tr;
	struct net_switch	sw;
	struct mon_sync_rec	r;
	struct net_tap		nt;
	uint32_t		tag;
	int			m, t, ch, c, fd, ports[NET_SWITCH_PORTS], cl;

	chan_trunk(&tr, &m, &t, &ch, &c);
	net_switch_init(&sw);
	noports(ports);
	cl = port(ports, 2);
	tally_check(net_trunk_ctl_owed(&tr, ports, gig, none, T0) == 0 &&
	    take(&sw, t, &tag) == 0,
	    "ports: the trunk took tag 2's control ADD");
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_tags_are(tr.chan_sent, BIT(2)),
	    "ports: once READY, tag 2 on the channel");
	r = chan_rec(c, &fd);
	(void)net_tap_plan(2, &nt);
	tally_check(r.op == MON_SYNC_ADD && r.gen == 1 && r.tag == 2 &&
	    r.addr == nt.guest_addr && r.reach == SESSION_REACH_LAN &&
	    fd == -1 && mon_sync_comp_valid(&r, fd),
	    "ports: ADD of generation 1, tag 2, its plan, its reach, lan");
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    chan_rec(c, &fd).op == 0,
	    "ports: sent once");

	tally_check(net_trunk_release(&tr, 2, T0 + 5) == 1 &&
	    net_tags_are(tr.dropping, BIT(2)) &&
	    net_tags_are(tr.del_owed, BIT(2)) &&
	    net_tags_are(tr.chan_sent, 0) && net_tags_are(tr.sent, BIT(2)),
	    "ports: a release: held, its DEL owed, no control DEL yet");
	tally_check(got(&tr, MON_SYNC_DROPPED, 1, 2) == NET_TRUNK_REC_BAD &&
	    net_tags_are(tr.dropping, BIT(2)),
	    "ports: a DROPPED before its DEL went: refused");
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_tags_are(tr.del_owed, 0),
	    "ports: the owed DEL goes");
	r = chan_rec(c, &fd);
	tally_check(r.op == MON_SYNC_DEL && r.tag == 2 && r.gen == 1,
	    "ports: DEL of generation 1, tag 2");
	tally_check(got(&tr, MON_SYNC_DROPPED, 1, 3) == NET_TRUNK_REC_BAD &&
	    got(&tr, MON_SYNC_DROPPED, 1, 0) == NET_TRUNK_REC_BAD &&
	    got(&tr, MON_SYNC_DROPPED, 1, NET_SWITCH_PORTS + 1) ==
	    NET_TRUNK_REC_BAD &&
	    got(&tr, MON_SYNC_DROPPED, 2, 2) == NET_TRUNK_REC_NONE &&
	    net_tags_are(tr.dropping, BIT(2)),
	    "ports: a DROPPED of a live tag, of 0, past the ports: refused; of "
	    "another generation: stale");
	errno = 0;
	tally_check(take(&sw, t, &tag) == EAGAIN,
	    "ports: and no control DEL for any of them");
	tally_check(!net_trunk_overdue(&tr, T0 + 5 + NET_TRUNK_RELAY_MS) &&
	    net_trunk_overdue(&tr, T0 + 6 + NET_TRUNK_RELAY_MS),
	    "ports: a DROPPED past the relay's deadline: overdue");
	tally_check(got(&tr, MON_SYNC_DROPPED, 1, 2) == NET_TRUNK_REC_FREE &&
	    net_tags_are(tr.dropping, 0) &&
	    net_tags_are(tr.sent, 0) && take(&sw, t, &tag) == 0 && tag == 2,
	    "ports: the DROPPED: the control DEL, the slot free");
	tally_check(got(&tr, MON_SYNC_DROPPED, 1, 2) == NET_TRUNK_REC_BAD,
	    "ports: a second DROPPED: refused");
	tally_check(net_trunk_release(&tr, 5, T0) == 0 &&
	    net_tags_are(tr.dropping, 0),
	    "ports: a tag never on the channel: free at once");
	tally_check(net_trunk_release(&tr, 0, T0) == 0 &&
	    net_trunk_release(&tr, NET_SWITCH_PORTS + 1, T0) == 0,
	    "ports: tag 0, a tag past the ports: nothing");

	/* A DEL owed goes before any ADD; the reap forgets the drop. */
	(void)close(ports[1]);
	ports[1] = -1;
	(void)close(cl);
	cl = port(ports, 3);
	(void)net_trunk_ctl_owed(&tr, ports, gig, none, T0);
	(void)take(&sw, t, &tag);
	(void)net_trunk_chan_owed(&tr, ports, reaches);
	(void)chan_rec(c, &fd);
	tally_check(net_trunk_release(&tr, 3, T0) == 1, "ports: tag 3 held");
	(void)close(ports[2]);
	ports[2] = -1;
	(void)close(cl);
	cl = port(ports, 4);
	(void)net_trunk_ctl_owed(&tr, ports, gig, none, T0);
	(void)take(&sw, t, &tag);
	(void)net_trunk_chan_owed(&tr, ports, reaches);
	tally_check(chan_rec(c, &fd).op == MON_SYNC_DEL &&
	    chan_rec(c, &fd).op == MON_SYNC_ADD,
	    "ports: the owed DEL first, then the ADD");
	tally_check(net_trunk_reaped(&tr, 100, 0, T0) != 0 &&
	    net_tags_are(tr.dropping, 0) &&
	    net_tags_are(tr.chan_sent, 0) && net_tags_are(tr.del_owed, 0),
	    "ports: the reap: nothing held, nothing on the channel");
	(void)close(ports[3]);
	(void)close(cl);
	net_switch_close(&sw);
	(void)close(t);
	(void)close(ch);
	(void)close(c);
}

/*
 * The channel full: an ADD it cannot take leaves its bit clear and asks
 * for room; it goes when there is.  The compositor gone: -1, kill.
 */
static void
test_chan_full(void)
{
	struct net_trunk	tr, k;
	struct net_switch	sw;
	uint32_t		tag;
	int			m, t, ch, c, fd, n, cl[NET_SWITCH_PORTS];
	int			ports[NET_SWITCH_PORTS], sz = 1, i;

	chan_trunk(&tr, &m, &t, &ch, &c);
	net_switch_init(&sw);
	noports(ports);
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		cl[i] = port(ports, (uint32_t)i + 1);
	(void)setsockopt(ch, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	for (i = 0; i < 100 && !net_tags_all(tr.sent);
	    i++) {
		(void)net_trunk_ctl_owed(&tr, ports, gig, none, T0);
		while (take(&sw, t, &tag) == 0)
			continue;
	}
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_trunk_chan_wants_write(&tr) &&
	    !net_tags_all(tr.chan_sent),
	    "full: the channel full: some ADDs wait, and room is asked for");
	k = tr;
	net_trunk_killed(&k, 1);
	tally_check(!net_trunk_chan_wants_write(&k),
	    "full: killed, with ADDs waiting: no room asked for");
	for (n = 0, i = 0; i < 100 && net_trunk_chan_wants_write(&tr); i++) {
		while (chan_rec(c, &fd).op != 0)
			n++;
		(void)net_trunk_chan_owed(&tr, ports, reaches);
	}
	while (chan_rec(c, &fd).op != 0)
		n++;
	tally_check(n == NET_SWITCH_PORTS && !net_trunk_chan_wants_write(&tr) &&
	    net_tags_all(tr.chan_sent),
	    "full: as the compositor reads, the rest go, each once");
	(void)net_trunk_release(&tr, 7, T0);
	(void)close(c);
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == -1,
	    "full: the compositor gone: -1, kill the trunk");
	for (i = 0; i < NET_SWITCH_PORTS; i++) {
		(void)close(ports[i]);
		(void)close(cl[i]);
	}
	net_switch_close(&sw);
	(void)close(m);
	(void)close(t);
	(void)close(ch);
}

/*
 * The rest of the monitor's rules for a record: a descriptor with one,
 * refused; LOST of the live trunk kills it, of the last one is stale; a
 * control DEL that fails after a DROPPED frees and kills; no port goes on
 * the channel before the switch took it; a release after a kill frees at
 * once.
 */
static void
test_chan_recs(void)
{
	struct net_trunk	tr;
	struct net_switch	sw;
	struct mon_sync_rec	r;
	uint32_t		tag;
	int			m, t, ch, c, fd, ports[NET_SWITCH_PORTS], cl;

	chan_trunk(&tr, &m, &t, &ch, &c);
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	r.op = MON_SYNC_READY;
	r.gen = 1;
	r.tag = r.addr = 0;
	tally_check(net_trunk_chan_rec(&tr, &r, 7) == NET_TRUNK_REC_BAD,
	    "recs: a record with a descriptor: refused");
	tally_check(got(&tr, MON_SYNC_LOST, 1, 0) == NET_TRUNK_REC_KILL,
	    "recs: LOST of the live trunk: kill it");
	net_trunk_started(&tr, 101, m, T0);
	tally_check(got(&tr, MON_SYNC_LOST, 1, 0) == NET_TRUNK_REC_NONE &&
	    got(&tr, MON_SYNC_LOST, 2, 0) == NET_TRUNK_REC_KILL,
	    "recs: after a restart, the last one's LOST is stale");

	/* No port on the channel before the switch took it. */
	net_switch_init(&sw);
	noports(ports);
	cl = port(ports, 4);
	(void)got(&tr, MON_SYNC_READY, 2, 0);
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_tags_are(tr.chan_sent, 0) &&
	    chan_rec(c, &fd).op == 0,
	    "recs: a live port the switch has not taken: not on the channel");
	(void)net_trunk_ctl_owed(&tr, ports, gig, none, T0);
	(void)take(&sw, t, &tag);
	(void)net_trunk_chan_owed(&tr, ports, reaches);
	(void)chan_rec(c, &fd);
	tally_check(net_tags_are(tr.chan_sent, BIT(4)), "recs: taken, it goes");

	/* The control DEL fails after the DROPPED: free, and kill. */
	(void)net_trunk_release(&tr, 4, T0);
	(void)net_trunk_chan_owed(&tr, ports, reaches);
	(void)chan_rec(c, &fd);
	(void)close(t);
	tally_check(got(&tr, MON_SYNC_DROPPED, 2,
	    4) == NET_TRUNK_REC_FREE_KILL &&
	    net_tags_are(tr.dropping, 0),
	    "recs: the control DEL failed: free, and kill");

	/* After a kill a release frees at once, and nothing is owed. */
	net_trunk_killed(&tr, 1);
	net_tags_set(tr.chan_sent, BIT(5));
	tally_check(net_trunk_release(&tr, 5, T0) == 0 &&
	    net_tags_are(tr.dropping, 0) && net_tags_are(tr.del_owed, 0),
	    "recs: a release after the kill: free at once");
	(void)close(ports[3]);
	(void)close(cl);
	net_switch_close(&sw);
	(void)close(m);
	(void)close(ch);
	(void)close(c);
}

/*
 * A send the kernel cannot buffer (ENOBUFS, injected with fail_call in a
 * child) waits as EAGAIN does, on the control socket and on the channel:
 * nothing marked sent, and room asked for.  The child says by its exit.
 */
static void
test_nobufs(void)
{
	struct net_trunk	tr;
	pid_t			pid;
	int			m, t, ch, c, st, ports[NET_SWITCH_PORTS], cl;

	if ((pid = fork()) == -1)
		exit(1);
	if (pid == 0) {
		chan_trunk(&tr, &m, &t, &ch, &c);
		noports(ports);
		cl = port(ports, 2);
		tr.ready = 1;
		if (fail_call(SYS_sendmsg, ENOBUFS) != 0)
			exit(3);
		if (net_trunk_ctl_owed(&tr, ports, gig, none, T0) != 0 ||
		    !net_tags_are(tr.sent, 0) ||
		    !net_trunk_wants_write(&tr))
			exit(1);
		net_tags_set(tr.sent, BIT(2));
		if (net_trunk_chan_owed(&tr, ports, reaches) != 0 ||
		    !net_tags_are(tr.chan_sent, 0) ||
		    !net_trunk_chan_wants_write(&tr))
			exit(2);
		(void)cl;
		exit(0);	/* exit: a coverage build writes its counts */
	}
	tally_check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0,
	    "nobufs: ENOBUFS waits for room on both sockets, nothing sent");
}

/*
 * The book's guards, each on its own: no trunk, a killed one, no channel.
 */
static void
test_guards(void)
{
	struct net_trunk	tr;
	int			m, t, ch, c, fd, ports[NET_SWITCH_PORTS], cl;

	chan_trunk(&tr, &m, &t, &ch, &c);
	noports(ports);
	cl = port(ports, 2);
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	net_tags_set(tr.sent, BIT(2));
	tr.chan = -1;
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_tags_are(tr.chan_sent, 0),
	    "guards: no channel: nothing sent on it");
	tr.chan = ch;
	net_trunk_killed(&tr, 1);
	tally_check(net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    net_tags_are(tr.chan_sent, 0) &&
	    !net_trunk_wants_write(&tr) && !net_trunk_chan_wants_write(&tr) &&
	    !net_trunk_overdue(&tr, UINT64_MAX),
	    "guards: killed: nothing sent, nothing waited for, nothing due");

	/* A release whose control DEL fails: free, and kill. */
	net_trunk_started(&tr, 102, m, T0);
	net_tags_set(tr.sent, BIT(3));
	(void)close(t);
	tally_check(net_trunk_release(&tr, 3, T0) == -1,
	    "guards: a release whose control DEL fails: free, and kill");

	/* No trunk at all. */
	(void)net_trunk_reaped(&tr, 102, 0, T0);
	net_tags_set(tr.chan_sent, BIT(4));
	tally_check(net_trunk_release(&tr, 4, T0) == 0 &&
	    net_tags_are(tr.dropping, 0) &&
	    net_trunk_chan_owed(&tr, ports, reaches) == 0 &&
	    got(&tr, MON_SYNC_READY, tr.gen, 0) == NET_TRUNK_REC_NONE &&
	    !net_trunk_overdue(&tr, UINT64_MAX) &&
	    !net_trunk_chan_wants_write(&tr) && !net_trunk_wants_write(&tr),
	    "guards: no trunk: free at once, nothing taken, nothing due");
	(void)chan_rec(c, &fd);
	(void)close(ports[1]);
	(void)close(cl);
	(void)close(ch);
	(void)close(c);
}

int
main(void)
{
	tally_plan(108);

	fprintf(stderr, "=== net_trunk ===\n");
	test_start();
	test_ctl_owed_del();
	test_ctl_owed_tap();
	test_ctl_owed_rate();
	test_ctl_owed_late();
	test_wait_stall();
	test_gone_killed();
	test_reap_backoff();
	test_reap_end();
	test_config();
	test_config_real_user();
	test_chan_ready();
	test_chan_ports();
	test_chan_recs();
	test_chan_full();
	test_nobufs();
	test_guards();
	return (tally_done());
}
