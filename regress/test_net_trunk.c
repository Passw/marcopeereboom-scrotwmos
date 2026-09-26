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

#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_trunk.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"

#include <sys/mount.h>
#include <sys/socket.h>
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
	return (net_switch_ctl(sw, t, T0, tag) == 0 ? 0 : errno);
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
test_sync_del(void)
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
	CHECK(net_trunk_sync(&tr, ports, T0) == 0 && tr.sent == 0,
	    "sync: no trunk, nothing sent");
	net_trunk_started(&tr, 100, m, T0);
	CHECK(net_trunk_sync(&tr, ports, T0) == 0 &&
	    tr.sent == (BIT(1) | BIT(5)) && !net_trunk_wants_write(&tr),
	    "sync: an ADD for each live port, the book says so");
	CHECK(take(&sw, t, &tag) == 0 && tag == 1 &&
	    take(&sw, t, &tag) == 0 && tag == 5 &&
	    take(&sw, t, &tag) == EAGAIN,
	    "the trunk takes ADD 1 and ADD 5, and nothing else");
	CHECK(net_trunk_sync(&tr, ports, T0) == 0 &&
	    take(&sw, t, &tag) == EAGAIN, "sync again: nothing sent twice");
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
	CHECK(net_trunk_sync(&tr, ports, T0) == 0 &&
	    tr.sent != 0 && tr.sent != (1ULL << NET_SWITCH_PORTS) - 1 &&
	    net_trunk_wants_write(&tr),
	    "sync: a full end: some ADDs went, the rest wait for room");
	CHECK(net_trunk_sync(&tr, ports, T0 + NET_TRUNK_STALL_MS) == 0,
	    "sync: waiting NET_TRUNK_STALL_MS is not a stall yet");
	CHECK(net_trunk_sync(&tr, ports, T0 + NET_TRUNK_STALL_MS + 1) == -1,
	    "sync: waiting past it is: kill the trunk");
	/*
	 * A trunk that takes them slowly is not stalled: each ADD it takes
	 * restarts the clock.  Read one record, and past the stall from the
	 * first wait the next sync still goes on.
	 */
	n = take(&sw, t, &tag) == 0;
	CHECK(net_trunk_sync(&tr, ports, T0 + NET_TRUNK_STALL_MS + 1) == 0,
	    "sync: an ADD taken restarts the stall clock (slow is not stuck)");
	CHECK(net_trunk_sync(&tr, ports, T0 + 2 * NET_TRUNK_STALL_MS + 2) ==
	    -1, "sync: and it runs again: none taken since, a stall");
	/* The trunk reads; each sync sends what the room takes. */
	for (i = 0; i < 100 && net_trunk_wants_write(&tr); i++) {
		for (; take(&sw, t, &tag) == 0; n++)
			continue;
		(void)net_trunk_sync(&tr, ports,
		    T0 + 2 * NET_TRUNK_STALL_MS + 3);
	}
	for (; take(&sw, t, &tag) == 0; n++)
		continue;
	CHECK(tr.sent == (1ULL << NET_SWITCH_PORTS) - 1 &&
	    !net_trunk_wants_write(&tr) && tr.pend_ms == 0,
	    "sync: as the trunk reads, the rest go, and nothing waits");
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
	(void)net_trunk_sync(&tr, ports, T0);
	(void)close(t);
	c2 = port(ports, 2);
	CHECK(net_trunk_sync(&tr, ports, T0) == -1,
	    "sync: the trunk is gone (EPIPE): kill it");
	CHECK(net_trunk_del(&tr, 1) == -1 && tr.sent == 0,
	    "del to a gone trunk fails: kill it; the port is off the book");
	net_trunk_killed(&tr);
	CHECK(net_trunk_sync(&tr, ports, T0) == 0 && tr.sent == 0 &&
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
	int			m, t, i;

	net_trunk_init(&tr);
	pair(&m, &t);
	net_trunk_started(&tr, 100, m, now);
	tr.sent = BIT(3);
	CHECK(net_trunk_reaped(&tr, 101, now) == 0 && tr.pid == 100 &&
	    net_trunk_reaped(&tr, -1, now) == 0,
	    "reaped: another pid is not the trunk");
	CHECK(net_trunk_reaped(&tr, 100, now) == 1 && tr.pid == -1 &&
	    tr.ctl == -1 && tr.sent == 0 && fcntl(m, F_GETFD) == -1,
	    "reaped: the end closed, the book cleared");
	CHECK(net_trunk_due_ms(&tr, 1, now + NET_TRUNK_RETRY_MS - 1) == 1 &&
	    net_trunk_due_ms(&tr, 1, now + NET_TRUNK_RETRY_MS) == 0,
	    "backoff: the first end waits NET_TRUNK_RETRY_MS");
	for (i = 0; i < 20; i++) {
		now = tr.next_ms;
		net_trunk_started(&tr, 200, -1, now);
		(void)net_trunk_reaped(&tr, 200, now + 1);
	}
	CHECK(tr.next_ms - (now + 1) == NET_TRUNK_BACKOFF_MS,
	    "backoff: doubling, capped at NET_TRUNK_BACKOFF_MS");
	now = tr.next_ms;
	net_trunk_started(&tr, 300, -1, now);
	(void)net_trunk_reaped(&tr, 300, now + NET_TRUNK_STABLE_MS);
	CHECK(tr.next_ms == now + NET_TRUNK_STABLE_MS + NET_TRUNK_RETRY_MS,
	    "backoff: a trunk that lived NET_TRUNK_STABLE_MS resets it");
	(void)close(t);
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

/* As root, in a mount namespace: a passwd line on the trunk's uid. */
static void
test_config_real_user(void)
{
	struct session_config	cfg;
	char			err[128], path[] = "/tmp/trunkpw.XXXXXX";
	pid_t			pid;
	int			fd, st;

	if (geteuid() != 0) {
		fprintf(stderr, "  skip: not root; the passwd case not run\n");
		skips++;
		return;
	}
	if ((pid = fork()) == 0) {
		if ((fd = mkstemp(path)) == -1 ||
		    dprintf(fd, "root:x:0:0::/root:/bin/sh\n"
		    "squat:x:%u:%u::/:/bin/sh\n", (unsigned)NET_TRUNK_UID,
		    (unsigned)NET_TRUNK_UID) < 0 ||
		    unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount(path, "/etc/passwd", NULL, MS_BIND, NULL) != 0)
			_exit(2);
		/* exit, not _exit: a coverage build writes its counts. */
		exit(net_trunk_config(&cfg, "/x", err, sizeof(err)) == -1 &&
		    strstr(err, "real user") != NULL ? 0 : 1);
	}
	st = -1;
	(void)waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "config: the trunk's uid in passwd: refused");
	(void)unlink(path);
}

int
main(void)
{
	const char	*strict = getenv("FAIL_ON_SKIP");

	fprintf(stderr, "=== net_trunk ===\n");
	test_start();
	test_sync_del();
	test_wait_stall();
	test_gone_killed();
	test_reap_backoff();
	test_config();
	test_config_real_user();
	fprintf(stderr, "%d/%d passed, %d skipped\n", tests - failures, tests,
	    skips);
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (failures != 0);
}
