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

static int	failures, tests, skips;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define T0	1000000ULL	/* the test's clock starts here, in ms */
#define BIT(tag) (1ULL << ((tag) - 1))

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

static void
noports(int *ports)
{
	int	i;

	for (i = 0; i < NET_SWITCH_PORTS; i++)
		ports[i] = -1;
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
	int	link;

	return (net_switch_ctl(sw, t, T0, &link, tag) == 0 ? 0 : errno);
}

static void
test_start(void)
{
	struct net_trunk	tr;

	net_trunk_init(&tr);
	CHECK(tr.pid == -1 && tr.ctl == -1 && tr.sent == 0,
	    "init: no trunk, an empty book");
	CHECK(net_trunk_due_ms(&tr, 0, T0) == NET_TRUNK_NOT_DUE,
	    "due: no live switch port, no trunk");
	CHECK(net_trunk_due_ms(&tr, 1, T0) == 0,
	    "due: a live port and no wait: start one now");
	net_trunk_started(&tr, 100, 7, T0);
	CHECK(net_trunk_due_ms(&tr, 1, T0) == NET_TRUNK_NOT_DUE,
	    "due: one runs: not a second");
	net_trunk_init(&tr);
	net_trunk_start_failed(&tr, T0);
	CHECK(net_trunk_due_ms(&tr, 1, T0) == NET_TRUNK_RETRY_MS &&
	    net_trunk_due_ms(&tr, 1, T0 + NET_TRUNK_RETRY_MS - 1) == 1 &&
	    net_trunk_due_ms(&tr, 1, T0 + NET_TRUNK_RETRY_MS) == 0 &&
	    net_trunk_due_ms(&tr, 1, T0 + 2 * NET_TRUNK_RETRY_MS) == 0,
	    "due: a failed start waits NET_TRUNK_RETRY_MS, counted down");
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
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == 0 && tr.sent == 0,
	    "ctl: no trunk, nothing sent");
	net_trunk_started(&tr, 100, m, T0);
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == 0 &&
	    tr.sent == (BIT(1) | BIT(5)) && !net_trunk_wants_write(&tr),
	    "ctl: an ADD for each live port, the book says so");
	CHECK(take(&sw, t, &tag) == 0 && tag == 1 &&
	    take(&sw, t, &tag) == 0 && tag == 5 &&
	    take(&sw, t, &tag) == EAGAIN,
	    "the trunk takes ADD 1 and ADD 5, and nothing else");
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == 0 &&
	    take(&sw, t, &tag) == EAGAIN, "ctl again: nothing sent twice");
	CHECK(net_trunk_del(&tr, 1) == 0 && tr.sent == BIT(5) &&
	    take(&sw, t, &tag) == 0 && tag == 1 &&
	    sw.bytag[1] == 0, "del 1: the trunk was sent its ADD: a DEL");
	CHECK(net_trunk_del(&tr, 2) == 0 && net_trunk_del(&tr, 0) == 0 &&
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
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == 0 &&
	    tr.sent != 0 && tr.sent != (1ULL << NET_SWITCH_PORTS) - 1 &&
	    net_trunk_wants_write(&tr),
	    "ctl: a full end: some ADDs went, the rest wait for room");
	CHECK(net_trunk_ctl_owed(&tr, ports, T0 + NET_TRUNK_STALL_MS) == 0,
	    "ctl: waiting NET_TRUNK_STALL_MS is not a stall yet");
	CHECK(net_trunk_ctl_owed(&tr, ports, T0 + NET_TRUNK_STALL_MS + 1) == -1,
	    "ctl: waiting past it is: kill the trunk");
	/*
	 * A trunk that takes them slowly is not stalled: each ADD it takes
	 * restarts the clock.  Read one record, and past the stall from the
	 * first wait the next owed send still goes on.
	 */
	n = take(&sw, t, &tag) == 0;
	CHECK(net_trunk_ctl_owed(&tr, ports, T0 + NET_TRUNK_STALL_MS + 1) == 0,
	    "ctl: an ADD taken restarts the stall clock (slow is not stuck)");
	CHECK(net_trunk_ctl_owed(&tr, ports,
	    T0 + 2 * NET_TRUNK_STALL_MS + 2) == -1,
	    "ctl: and it runs again: none taken since, a stall");
	/* The trunk reads; each call sends what the room takes. */
	for (i = 0; i < 100 && net_trunk_wants_write(&tr); i++) {
		for (; take(&sw, t, &tag) == 0; n++)
			continue;
		(void)net_trunk_ctl_owed(&tr, ports,
		    T0 + 2 * NET_TRUNK_STALL_MS + 3);
	}
	for (; take(&sw, t, &tag) == 0; n++)
		continue;
	CHECK(tr.sent == (1ULL << NET_SWITCH_PORTS) - 1 &&
	    !net_trunk_wants_write(&tr) && tr.pend_ms == 0,
	    "ctl: as the trunk reads, the rest go, and nothing waits");
	CHECK(n == NET_SWITCH_PORTS, "the trunk took all 32, once each");
	net_trunk_killed(&tr);
	CHECK(!net_trunk_wants_write(&tr), "killed: the end is polled no more");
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
	(void)net_trunk_ctl_owed(&tr, ports, T0);
	(void)close(t);
	c2 = port(ports, 2);
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == -1,
	    "ctl: the trunk is gone (EPIPE): kill it");
	CHECK(net_trunk_del(&tr, 1) == -1 && tr.sent == 0,
	    "del to a gone trunk fails: kill it; the port is off the book");
	net_trunk_killed(&tr);
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == 0 && tr.sent == 0 &&
	    !net_trunk_wants_write(&tr),
	    "killed: nothing is sent until the reap");
	tr.sent = BIT(2);
	CHECK(net_trunk_del(&tr, 2) == 0 && tr.sent == 0,
	    "killed: a release sends no DEL and drops the port from the book");
	net_trunk_init(&tr);
	tr.sent = BIT(4);
	CHECK(net_trunk_del(&tr, 4) == 0 && tr.sent == 0,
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
	tr.sent = BIT(3);
	CHECK(net_trunk_reaped(&tr, 101, 0, now) == 0 && tr.pid == 100 &&
	    net_trunk_reaped(&tr, -1, 0, now) == 0,
	    "reaped: another pid is not the trunk");
	CHECK(net_trunk_reaped(&tr, 100, 0, now) != 0 && tr.pid == -1 &&
	    tr.ctl == -1 && tr.sent == 0 && fcntl(m, F_GETFD) == -1,
	    "reaped: the end closed, the book cleared");
	CHECK(net_trunk_due_ms(&tr, 1, now + NET_TRUNK_RETRY_MS - 1) == 1 &&
	    net_trunk_due_ms(&tr, 1, now + NET_TRUNK_RETRY_MS) == 0,
	    "backoff: the first end waits NET_TRUNK_RETRY_MS");
	CHECK(net_trunk_capped(&tr) == 0,
	    "capped: the first end is not at the longest wait");
	for (i = 0, said = 0; i < 20; i++) {
		now = tr.next_ms;
		net_trunk_started(&tr, 200, -1, now);
		(void)net_trunk_reaped(&tr, 200, 0, now + 1);
		said += net_trunk_capped(&tr);
	}
	CHECK(tr.next_ms - (now + 1) == NET_TRUNK_BACKOFF_MS,
	    "backoff: doubling, capped at NET_TRUNK_BACKOFF_MS");
	CHECK(said == 1, "capped: said once for twenty ends at the cap");
	now = tr.next_ms;
	net_trunk_started(&tr, 300, -1, now);
	tr.lived = 1;				/* its READY taken */
	(void)net_trunk_reaped(&tr, 300, 0, now + NET_TRUNK_STABLE_MS);
	CHECK(tr.next_ms == now + NET_TRUNK_STABLE_MS + NET_TRUNK_RETRY_MS &&
	    net_trunk_capped(&tr) == 0,
	    "backoff: a trunk that lived NET_TRUNK_STABLE_MS resets it");
	for (i = 0, said = 0; i < 20; i++) {
		now = tr.next_ms;
		net_trunk_started(&tr, 400, -1, now);
		(void)net_trunk_reaped(&tr, 400, 0, now + 1);
		said += net_trunk_capped(&tr);
	}
	CHECK(said == 1, "capped: after a reset, said once again at the cap");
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
static void
test_reap_end(void)
{
	struct net_trunk	tr;
	uint64_t		now = T0;
	int			i, said;

	net_trunk_init(&tr);
	net_trunk_started(&tr, 500, -1, now);
	CHECK(net_trunk_reaped(&tr, 500, EXITED(VMM_EXIT_CRASH), now) ==
	    ALERT_NET_CRASH, "end: its own crash");
	net_trunk_started(&tr, 501, -1, now);
	net_trunk_killed(&tr);
	CHECK(net_trunk_reaped(&tr, 501, SIGNALED(SIGKILL), now) ==
	    ALERT_NET_KILL, "end: the monitor's kill, which ended it");
	net_trunk_started(&tr, 502, -1, now);
	net_trunk_killed(&tr);
	CHECK(net_trunk_reaped(&tr, 502, SIGNALED(SIGSYS), now) ==
	    ALERT_NET_FILTER,
	    "end: killed, but dead of its filter first: its filter");
	net_trunk_started(&tr, 503, -1, now);
	CHECK(net_trunk_reaped(&tr, 503, SIGNALED(SIGKILL), now) ==
	    ALERT_NET_KILLED, "end: no kill carried to the next start");

	net_trunk_init(&tr);
	for (i = 0, said = 0; i < 20; i++) {
		net_trunk_start_failed(&tr, now);
		said += net_trunk_capped(&tr);
		now = tr.next_ms;
	}
	CHECK(said == 1, "capped: starts that failed reach the cap, said once");

	net_trunk_init(&tr);
	for (i = 0, said = 0; i < 20; i++) {
		net_trunk_started(&tr, 600, -1, now);
		net_trunk_killed(&tr);
		now += 2 * NET_TRUNK_STABLE_MS;	/* overdue, well past */
		(void)net_trunk_reaped(&tr, 600, SIGNALED(SIGKILL), now);
		said += net_trunk_capped(&tr);
		now = tr.next_ms;
	}
	CHECK(said == 1 && tr.fails > 0,
	    "backoff: killed before its READY, long lived or not, no reset: "
	    "the cap comes");
}

static void
test_config(void)
{
	struct session_config	cfg;
	char			err[128];

	memset(&cfg, 0x5a, sizeof(cfg));
	CHECK(net_trunk_config(&cfg, "/x/swm-vmm", err, sizeof(err)) == 0 &&
	    strcmp(cfg.name, NET_TRUNK_NAME) == 0 &&
	    strcmp(cfg.daemon_path, "/x/swm-vmm") == 0 &&
	    cfg.kind == SESSION_KIND_VM && cfg.net == SESSION_NET_TRUNK &&
	    cfg.session_uid == NET_TRUNK_UID && cfg.run_uid == NET_TRUNK_UID &&
	    cfg.seccomp == SESSION_SECCOMP_BASIC &&
	    cfg.vm_ram == NET_TRUNK_RAM &&
	    cfg.cg_mem_max == NET_TRUNK_RAM + NET_TRUNK_VMM_MEM &&
	    cfg.bus_fd == -1 && cfg.kernel_path == NULL && cfg.argv == NULL,
	    "config: from nothing: the trunk's name, uid, mode, RAM, limits");
	CHECK(session_config_validate(&cfg, err, sizeof(err)) == 0,
	    "config: it passes session_config_validate");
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
 * passwd line on the trunk's uid.  Skipped where no user namespace is
 * given (a kernel or an LSM refusing it).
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
	    "squat:x:%u:%u::/:/bin/sh\n", (unsigned)NET_TRUNK_UID,
	    (unsigned)NET_TRUNK_UID) < 0)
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
		exit(net_trunk_config(&cfg, "/x", err, sizeof(err)) == -1 &&
		    strstr(err, "real user") != NULL ? 0 : 1);
	}
	st = -1;
	(void)waitpid(pid, &st, 0);
	(void)unlink(path);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 3) {
		fprintf(stderr, "  skip: no user namespace; the trunk's uid "
		    "in passwd not run\n");
		skips++;
		return;
	}
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "config: the trunk's uid in passwd: refused");
}

/* --- the sync channel ----------------------------------------------------- */

/* A record from the compositor, as the monitor takes it; the action. */
static int
got(struct net_trunk *t, uint64_t op, uint64_t gen, uint64_t tag)
{
	struct mon_sync_rec	r;

	r.op = op;
	r.gen = gen;
	r.tag = tag;
	r.addr = 0;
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
	CHECK(tr.gen == 1 && !tr.ready && tr.ready_by ==
	    T0 + NET_TRUNK_RELAY_MS, "chan: started: generation 1, READY due");
	if (pipe(pv) != 0 || fcntl(pv[0], F_SETFL, O_NONBLOCK) != 0)
		exit(1);
	CHECK(net_trunk_bus(&tr, pv[1]) == 0, "chan: its bus sent");
	r = chan_rec(c, &fd);
	CHECK(r.op == MON_SYNC_TRUNK && r.gen == 1 && fd >= 0,
	    "chan: TRUNK of generation 1, the end with it");
	if (fd >= 0)
		(void)close(fd);
	CHECK(read(pv[0], &r, 1) == 0, "chan: the monitor kept no copy");
	(void)close(pv[0]);

	noports(ports);
	ports[1] = 5;
	tr.sent = BIT(2);
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && tr.chan_sent == 0 &&
	    chan_rec(c, &fd).op == 0, "chan: before READY: nothing sent");
	CHECK(got(&tr, MON_SYNC_READY, 2, 0) == NET_TRUNK_REC_NONE && !tr.ready,
	    "chan: a READY of another generation: stale, nothing");
	CHECK(got(&tr, MON_SYNC_TIME, 1, NET_TIME_OFFSET) ==
	    NET_TRUNK_REC_BAD, "chan: a TIME before READY: refused");
	CHECK(!net_trunk_overdue(&tr, T0 + NET_TRUNK_RELAY_MS) &&
	    net_trunk_overdue(&tr, T0 + NET_TRUNK_RELAY_MS + 1),
	    "chan: no READY past the relay's deadline: overdue");
	CHECK(got(&tr, MON_SYNC_READY, 1, 0) == NET_TRUNK_REC_READY &&
	    tr.ready &&
	    !net_trunk_overdue(&tr, T0 + 10 * NET_TRUNK_RELAY_MS),
	    "chan: READY of generation 1: ready, nothing overdue");
	CHECK(got(&tr, MON_SYNC_TIME, 1, NET_TIME_OFFSET) ==
	    NET_TRUNK_REC_TIME && got(&tr, MON_SYNC_TIME, 1, NET_TIME_STEP) ==
	    NET_TRUNK_REC_TIME, "chan: a TIME of the ready trunk: TIME");
	CHECK(got(&tr, MON_SYNC_TIME, 2, NET_TIME_OFFSET) ==
	    NET_TRUNK_REC_NONE && got(&tr, MON_SYNC_TIME, 1, 3) ==
	    NET_TRUNK_REC_BAD,
	    "chan: a TIME of another generation stale, of op 3 refused");
	net_trunk_killed(&tr);
	CHECK(tr.gen == 2 && !tr.ready &&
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
	CHECK(net_trunk_bus(&tr, pv[1]) == -1 && read(pv[0], &r, 1) == 0,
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
	CHECK(net_trunk_ctl_owed(&tr, ports, T0) == 0 &&
	    take(&sw, t, &tag) == 0,
	    "ports: the trunk took tag 2's control ADD");
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && tr.chan_sent == BIT(2),
	    "ports: once READY, tag 2 on the channel");
	r = chan_rec(c, &fd);
	(void)net_tap_plan(2, &nt);
	CHECK(r.op == MON_SYNC_ADD && r.gen == 1 && r.tag == 2 &&
	    r.addr == nt.guest_addr && fd == -1,
	    "ports: ADD of generation 1, tag 2, its plan");
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && chan_rec(c, &fd).op == 0,
	    "ports: sent once");

	CHECK(net_trunk_release(&tr, 2, T0 + 5) == 1 &&
	    tr.dropping == BIT(2) && tr.del_owed == BIT(2) &&
	    tr.chan_sent == 0 && tr.sent == BIT(2),
	    "ports: a release: held, its DEL owed, no control DEL yet");
	CHECK(got(&tr, MON_SYNC_DROPPED, 1, 2) == NET_TRUNK_REC_BAD &&
	    tr.dropping == BIT(2),
	    "ports: a DROPPED before its DEL went: refused");
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && tr.del_owed == 0,
	    "ports: the owed DEL goes");
	r = chan_rec(c, &fd);
	CHECK(r.op == MON_SYNC_DEL && r.tag == 2 && r.gen == 1,
	    "ports: DEL of generation 1, tag 2");
	CHECK(got(&tr, MON_SYNC_DROPPED, 1, 3) == NET_TRUNK_REC_BAD &&
	    got(&tr, MON_SYNC_DROPPED, 1, 0) == NET_TRUNK_REC_BAD &&
	    got(&tr, MON_SYNC_DROPPED, 1, 33) == NET_TRUNK_REC_BAD &&
	    got(&tr, MON_SYNC_DROPPED, 2, 2) == NET_TRUNK_REC_NONE &&
	    tr.dropping == BIT(2),
	    "ports: a DROPPED of a live tag, of 0, of 33: refused; of another "
	    "generation: stale");
	errno = 0;
	CHECK(take(&sw, t, &tag) == EAGAIN,
	    "ports: and no control DEL for any of them");
	CHECK(!net_trunk_overdue(&tr, T0 + 5 + NET_TRUNK_RELAY_MS) &&
	    net_trunk_overdue(&tr, T0 + 6 + NET_TRUNK_RELAY_MS),
	    "ports: a DROPPED past the relay's deadline: overdue");
	CHECK(got(&tr, MON_SYNC_DROPPED, 1, 2) == NET_TRUNK_REC_FREE &&
	    tr.dropping == 0 &&
	    tr.sent == 0 && take(&sw, t, &tag) == 0 && tag == 2,
	    "ports: the DROPPED: the control DEL, the slot free");
	CHECK(got(&tr, MON_SYNC_DROPPED, 1, 2) == NET_TRUNK_REC_BAD,
	    "ports: a second DROPPED: refused");
	CHECK(net_trunk_release(&tr, 5, T0) == 0 && tr.dropping == 0,
	    "ports: a tag never on the channel: free at once");
	CHECK(net_trunk_release(&tr, 0, T0) == 0 &&
	    net_trunk_release(&tr, 33, T0) == 0, "ports: tag 0, 33: nothing");

	/* A DEL owed goes before any ADD; the reap forgets the drop. */
	(void)close(ports[1]);
	ports[1] = -1;
	(void)close(cl);
	cl = port(ports, 3);
	(void)net_trunk_ctl_owed(&tr, ports, T0);
	(void)take(&sw, t, &tag);
	(void)net_trunk_chan_owed(&tr, ports);
	(void)chan_rec(c, &fd);
	CHECK(net_trunk_release(&tr, 3, T0) == 1, "ports: tag 3 held");
	(void)close(ports[2]);
	ports[2] = -1;
	(void)close(cl);
	cl = port(ports, 4);
	(void)net_trunk_ctl_owed(&tr, ports, T0);
	(void)take(&sw, t, &tag);
	(void)net_trunk_chan_owed(&tr, ports);
	CHECK(chan_rec(c, &fd).op == MON_SYNC_DEL &&
	    chan_rec(c, &fd).op == MON_SYNC_ADD,
	    "ports: the owed DEL first, then the ADD");
	CHECK(net_trunk_reaped(&tr, 100, 0, T0) != 0 && tr.dropping == 0 &&
	    tr.chan_sent == 0 && tr.del_owed == 0,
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
	for (i = 0; i < 100 && tr.sent != (1ULL << NET_SWITCH_PORTS) - 1;
	    i++) {
		(void)net_trunk_ctl_owed(&tr, ports, T0);
		while (take(&sw, t, &tag) == 0)
			continue;
	}
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 &&
	    net_trunk_chan_wants_write(&tr) &&
	    tr.chan_sent != (1ULL << NET_SWITCH_PORTS) - 1,
	    "full: the channel full: some ADDs wait, and room is asked for");
	k = tr;
	net_trunk_killed(&k);
	CHECK(!net_trunk_chan_wants_write(&k),
	    "full: killed, with ADDs waiting: no room asked for");
	for (n = 0, i = 0; i < 100 && net_trunk_chan_wants_write(&tr); i++) {
		while (chan_rec(c, &fd).op != 0)
			n++;
		(void)net_trunk_chan_owed(&tr, ports);
	}
	while (chan_rec(c, &fd).op != 0)
		n++;
	CHECK(n == NET_SWITCH_PORTS && !net_trunk_chan_wants_write(&tr) &&
	    tr.chan_sent == (1ULL << NET_SWITCH_PORTS) - 1,
	    "full: as the compositor reads, the rest go, each once");
	(void)net_trunk_release(&tr, 7, T0);
	(void)close(c);
	CHECK(net_trunk_chan_owed(&tr, ports) == -1,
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
	CHECK(net_trunk_chan_rec(&tr, &r, 7) == NET_TRUNK_REC_BAD,
	    "recs: a record with a descriptor: refused");
	CHECK(got(&tr, MON_SYNC_LOST, 1, 0) == NET_TRUNK_REC_KILL,
	    "recs: LOST of the live trunk: kill it");
	net_trunk_started(&tr, 101, m, T0);
	CHECK(got(&tr, MON_SYNC_LOST, 1, 0) == NET_TRUNK_REC_NONE &&
	    got(&tr, MON_SYNC_LOST, 2, 0) == NET_TRUNK_REC_KILL,
	    "recs: after a restart, the last one's LOST is stale");

	/* No port on the channel before the switch took it. */
	net_switch_init(&sw);
	noports(ports);
	cl = port(ports, 4);
	(void)got(&tr, MON_SYNC_READY, 2, 0);
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && tr.chan_sent == 0 &&
	    chan_rec(c, &fd).op == 0,
	    "recs: a live port the switch has not taken: not on the channel");
	(void)net_trunk_ctl_owed(&tr, ports, T0);
	(void)take(&sw, t, &tag);
	(void)net_trunk_chan_owed(&tr, ports);
	(void)chan_rec(c, &fd);
	CHECK(tr.chan_sent == BIT(4), "recs: taken, it goes");

	/* The control DEL fails after the DROPPED: free, and kill. */
	(void)net_trunk_release(&tr, 4, T0);
	(void)net_trunk_chan_owed(&tr, ports);
	(void)chan_rec(c, &fd);
	(void)close(t);
	CHECK(got(&tr, MON_SYNC_DROPPED, 2, 4) == NET_TRUNK_REC_FREE_KILL &&
	    tr.dropping == 0, "recs: the control DEL failed: free, and kill");

	/* After a kill a release frees at once, and nothing is owed. */
	net_trunk_killed(&tr);
	tr.chan_sent = BIT(5);
	CHECK(net_trunk_release(&tr, 5, T0) == 0 && tr.dropping == 0 &&
	    tr.del_owed == 0, "recs: a release after the kill: free at once");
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
		if (net_trunk_ctl_owed(&tr, ports, T0) != 0 || tr.sent != 0 ||
		    !net_trunk_wants_write(&tr))
			exit(1);
		tr.sent = BIT(2);
		if (net_trunk_chan_owed(&tr, ports) != 0 || tr.chan_sent != 0 ||
		    !net_trunk_chan_wants_write(&tr))
			exit(2);
		if (net_trunk_link(&tr, 1) != 0 || tr.link_sent != -1)
			exit(4);
		(void)cl;
		exit(0);	/* exit: a coverage build writes its counts */
	}
	CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0,
	    "nobufs: ENOBUFS waits for room on both sockets, nothing sent, "
	    "the carrier too");
}

/* The carrier of the one LINK the trunk's end t holds; -2 for none. */
static int
took_link(struct net_switch *sw, int t)
{
	uint32_t	tag;
	int		link;

	if (net_switch_ctl(sw, t, T0, &link, &tag) != 0 || link == -1)
		return (-2);
	return (link);
}

/*
 * The uplink's carrier: nothing before READY; then one LINK a
 * start and a change; none to a killed trunk; a full socket waits for
 * the next tick; a trunk gone: -1, kill.
 */
static void
test_link(void)
{
	struct net_trunk	tr;
	struct net_switch	sw;
	int			m, t, ch, c, i, sz = 1, want = 0;

	net_trunk_init(&tr);
	tr.ready = 1;
	CHECK(net_trunk_link(&tr, 1) == 0 && tr.link_sent == -1,
	    "link: no trunk: nothing sent");
	chan_trunk(&tr, &m, &t, &ch, &c);
	net_switch_init(&sw);
	CHECK(tr.link_sent == -1 && net_trunk_link(&tr, 1) == 0 &&
	    took_link(&sw, t) == -2, "link: before READY: nothing sent");
	(void)got(&tr, MON_SYNC_READY, 1, 0);
	CHECK(net_trunk_link(&tr, 1) == 0 && took_link(&sw, t) == 1 &&
	    tr.link_sent == 1, "link: READY: the carrier sent, up");
	CHECK(net_trunk_link(&tr, 1) == 0 && took_link(&sw, t) == -2,
	    "link: no change: nothing sent");
	CHECK(net_trunk_link(&tr, 0) == 0 && took_link(&sw, t) == 0 &&
	    net_trunk_link(&tr, 1) == 0 && took_link(&sw, t) == 1,
	    "link: each change sent once");
	CHECK(net_trunk_link(&tr, -1) == 0 && took_link(&sw, t) == 0,
	    "link: a link gone (-1) is down");

	net_trunk_killed(&tr);
	(void)net_trunk_reaped(&tr, 100, 0, T0);
	(void)close(t);
	pair(&m, &t);
	net_trunk_started(&tr, 101, m, T0);
	(void)got(&tr, MON_SYNC_READY, tr.gen, 0);
	CHECK(net_trunk_link(&tr, 0) == 0 && took_link(&sw, t) == 0,
	    "link: a new start is sent its carrier again, the same");
	net_trunk_killed(&tr);
	tr.ready = 1;		/* the guard on its own */
	CHECK(net_trunk_link(&tr, 1) == 0 && took_link(&sw, t) == -2,
	    "link: killed: nothing sent");
	tr.ready = 0;

	(void)net_trunk_reaped(&tr, 101, 0, T0);
	(void)close(t);
	pair(&m, &t);
	net_trunk_started(&tr, 102, m, T0);
	(void)got(&tr, MON_SYNC_READY, tr.gen, 0);
	(void)setsockopt(m, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	for (i = 0; i < 100000; i++) {
		want = tr.link_sent != 1;
		if (net_trunk_link(&tr, want) != 0 || tr.link_sent != want)
			break;
	}
	CHECK(i < 100000 && tr.link_sent != want &&
	    net_trunk_link(&tr, want) == 0,
	    "link: a full socket: 0, and the change waits");
	while (took_link(&sw, t) != -2)
		continue;
	CHECK(net_trunk_link(&tr, want) == 0 && tr.link_sent == want &&
	    took_link(&sw, t) == want, "link: with room, the change goes");
	(void)close(t);
	CHECK(net_trunk_link(&tr, !want) == -1,
	    "link: the trunk's end gone: -1, kill");
	net_switch_close(&sw);
	(void)net_trunk_reaped(&tr, 102, 0, T0);
	(void)close(ch);
	(void)close(c);
}

/*
 * The monitor's line for the uplink's carrier: the first reading said at
 * once; a change said at once past the quiet; flaps inside it counted, and
 * one line at its end with the state then; no change, no line.
 */
static void
test_carrier(void)
{
	struct net_trunk_carrier	c;
	uint64_t			q = T0 + NET_TRUNK_CARRIER_MS;

	net_trunk_carrier_init(&c);
	CHECK(c.state == NET_TRUNK_CARRIER_NONE && c.changes == 0,
	    "carrier: init: no reading, no change");
	CHECK(net_trunk_carrier(&c, 1, T0) == 1 && c.state == 1 &&
	    c.changes == 0, "carrier: the first reading: said, no change");
	CHECK(net_trunk_carrier(&c, 1, T0 + 1000) == 0,
	    "carrier: the same reading: nothing said");
	CHECK(net_trunk_carrier(&c, 0, T0 + 2000) == 0 &&
	    net_trunk_carrier(&c, 1, T0 + 3000) == 0 &&
	    net_trunk_carrier(&c, 0, q - 1) == 0 && c.changes == 3,
	    "carrier: flaps inside the quiet: counted, not said");
	CHECK(net_trunk_carrier(&c, 0, q) == 1 && c.state == 0 &&
	    c.changes == 3,
	    "carrier: the quiet's end: one line, the state then");
	CHECK(net_trunk_carrier(&c, 0, q + 2 * NET_TRUNK_CARRIER_MS) == 0,
	    "carrier: no change since: nothing said");
	CHECK(net_trunk_carrier(&c, -1, q + 2 * NET_TRUNK_CARRIER_MS) == 1 &&
	    c.state == -1 && c.changes == 4,
	    "carrier: a change past the quiet: said at once, a link gone too");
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
	tr.sent = BIT(2);
	tr.chan = -1;
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && tr.chan_sent == 0,
	    "guards: no channel: nothing sent on it");
	tr.chan = ch;
	net_trunk_killed(&tr);
	CHECK(net_trunk_chan_owed(&tr, ports) == 0 && tr.chan_sent == 0 &&
	    !net_trunk_wants_write(&tr) && !net_trunk_chan_wants_write(&tr) &&
	    !net_trunk_overdue(&tr, UINT64_MAX),
	    "guards: killed: nothing sent, nothing waited for, nothing due");

	/* A release whose control DEL fails: free, and kill. */
	net_trunk_started(&tr, 102, m, T0);
	tr.sent = BIT(3);
	(void)close(t);
	CHECK(net_trunk_release(&tr, 3, T0) == -1,
	    "guards: a release whose control DEL fails: free, and kill");

	/* No trunk at all. */
	(void)net_trunk_reaped(&tr, 102, 0, T0);
	tr.chan_sent = BIT(4);
	CHECK(net_trunk_release(&tr, 4, T0) == 0 && tr.dropping == 0 &&
	    net_trunk_chan_owed(&tr, ports) == 0 &&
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
	const char	*strict = getenv("FAIL_ON_SKIP");

	fprintf(stderr, "=== net_trunk ===\n");
	test_start();
	test_ctl_owed_del();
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
	test_link();
	test_carrier();
	test_guards();
	fprintf(stderr, "%d/%d passed, %d skipped\n", tests - failures, tests,
	    skips);
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (failures != 0);
}
