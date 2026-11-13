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
 * test_net_dhcp_wire -- the dom0 DHCP client on a real wire; test_net_dhcp
 * is its parse and lease check, no root.  A server netns S runs
 * dhcp_serve on ds0, one end of a veth; a client netns C runs the
 * monitor's side (net_dhcp_run: net_dhcp_start, net_dhcp_dispatch, as
 * privsep.c) on dc0, the other end, and the engine it execs.  Each leg
 * bends the server and checks what lands on the client's interface, its
 * routes and its resolver file, how the engine ended, and that it ran as
 * its own uid, under seccomp, in its own netns.
 *
 * Every netns is the test's own, a fresh S and C each leg, made and wired
 * over netlink and gone when their descriptors close; the host's is never
 * touched.  C's state is read in C: its addresses by getifaddrs, its
 * default route by /proc/thread-self/net/route (the main table, as ip
 * route show default reads it).
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 *
 * usage: test_net_dhcp_wire BUILDDIR/regress
 */

#define _GNU_SOURCE	/* setns, unshare */

#include "lib/libsession/net_nl.h"

#include "e2e.h"
#include "tally.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <linux/if_link.h>
#include <linux/rtnetlink.h>

#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLAN		40
#define ROUTER		0x0a090001	/* 10.9.0.1, ds0 */

static struct {
	char		 run[1024];	/* net_dhcp_run */
	char		 serve[1024];	/* dhcp_serve */
	char		 work[64];	/* the files, a mkdtemp */
	char		 resolv[128], runlog[128], srvlog[128];
	int		 base, ns_c, ns_s;
	pid_t		 srv, cli;
	int		 srv_fd, cli_fd;	/* their pidfds */
	long long	 deadline;	/* the client's timeout(1) */
	ino_t		 ino;		/* the resolver file's, made */
	struct e2e_log	 rl, sl;	/* the client's log, the server's */
} T = { .ns_c = -1, .ns_s = -1, .srv = -1, .cli = -1, .srv_fd = -1,
	.cli_fd = -1 };

/* TERM, KILL after 2 s, reaped; nothing when it is not running. */
static void
reap(pid_t *pid, int *pfd)
{
	if (*pid > 0)
		(void)e2e_stop(*pid, *pfd, 2000);
	if (*pfd != -1)
		(void)close(*pfd);
	*pid = -1;
	*pfd = -1;
}

static void
unwire(void)
{
	if (T.ns_c != -1)
		(void)close(T.ns_c);
	if (T.ns_s != -1)
		(void)close(T.ns_s);
	T.ns_c = T.ns_s = -1;
}

/* What the test made, gone; a second signal is ignored, never fatal. */
static void
cleanup(void)
{
	reap(&T.cli, &T.cli_fd);
	reap(&T.srv, &T.srv_fd);
	(void)e2e_ns_enter(T.base);
	unwire();
	if (T.work[0] != '\0') {
		(void)unlink(T.resolv);
		(void)unlink(T.runlog);
		(void)unlink(T.srvlog);
		(void)rmdir(T.work);
	}
	T.work[0] = '\0';
}

static void __attribute__((noreturn))
done(void)
{
	int	rv;

	cleanup();
	rv = tally_done();
	exit(rv);
}

/* INT, TERM or HUP: the .sh's trap -- clean up, exit 1. */
static void
stopped(void)
{
	if (!e2e_stop_flag)
		return;
	printf("FAIL: stopped by signal %d\n", (int)e2e_stop_flag);
	fflush(stdout);
	cleanup();
	exit(1);
}

/* The wire could not be built: nothing after it would mean anything. */
static void __attribute__((noreturn))
broken(const char *why)
{
	tally_fail("the test wire: %s", why);
	done();
}

static void
show(void)
{
	e2e_log_show(&T.rl, "^", 0, 64);
	e2e_log_show(&T.sl, "^", 0, 64);
}

static long
await(struct e2e_log *l, const char *pat, int ms)
{
	long	at;

	at = e2e_log_wait(l, pat, 0, ms);
	stopped();
	return (at);
}

static int
seen(struct e2e_log *l, const char *pat)
{
	return (e2e_log_find(l, pat, 0) != -1);
}

/*
 * Fresh namespaces: the client's, and the server's with ds0 at
 * 10.9.0.1/24 wired to the client's dc0.  No netns at the first leg is
 * a skip; at a later one, after rows ran, the run is broken.
 */
static void
wire(void)
{
	static int	once;

	unwire();
	if ((T.ns_c = e2e_ns_new()) == -1 || (T.ns_s = e2e_ns_new()) == -1) {
		if (once)
			broken("cannot create a network namespace");
		cleanup();
		tally_skip("cannot create a network namespace");
	}
	once = 1;
	if (e2e_ns_enter(T.ns_s) != 0 ||
	    e2e_veth("ds0", NULL, "dc0", T.ns_c) != 0 ||
	    e2e_addr_up("ds0", ROUTER, 24) != 0 ||
	    e2e_link_set("lo", 1) != 0 ||
	    e2e_ns_enter(T.base) != 0)
		broken("cannot wire the veth");
}

static ino_t
ino(void)
{
	struct stat	st;

	return (stat(T.resolv, &st) == 0 ? st.st_ino : 0);
}

/* A log made anew, its reader reset: its fd, for a child's out. */
static int
log_new(struct e2e_log *l, const char *path)
{
	int	fd;

	e2e_log_close(l);
	(void)unlink(path);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_APPEND |
	    O_CLOEXEC, 0600)) == -1 || e2e_log_open(l, path) != 0)
		broken("cannot make a log");
	return (fd);
}

/* The client in C, its log run.log, for secs, killed at timeout. */
static void
client(const char *ifname, int secs, int timeout)
{
	struct e2e_child	 c;
	char			 s[16];
	char			*av[5];
	int			 out;

	out = log_new(&T.rl, T.runlog);
	(void)snprintf(s, sizeof(s), "%d", secs);
	av[0] = T.run;
	av[1] = (char *)ifname;
	av[2] = T.resolv;
	av[3] = s;
	av[4] = NULL;
	memset(&c, 0, sizeof(c));
	c.argv = av;
	c.netns = T.ns_c;
	c.out = out;
	c.in = -1;
	T.cli = e2e_spawn(&c, &T.cli_fd);
	(void)close(out);
	if (T.cli == -1)
		broken("cannot start net_dhcp_run");
	T.deadline = e2e_ms() + timeout * 1000LL;
}

/*
 * The client's end: by itself by the deadline, or TERMed then.  Whether
 * it ended by itself in time with exit status want.
 */
static int
client_wait(int want)
{
	long long	left;
	int		in_time, st;

	left = T.deadline - e2e_ms();
	in_time = e2e_pidfd_wait(T.cli_fd, left > 0 ? (int)left : 0) == 0;
	stopped();
	st = e2e_stop(T.cli, T.cli_fd, 2000);
	(void)close(T.cli_fd);
	T.cli = T.cli_fd = -1;
	return (in_time && WIFEXITED(st) && WEXITSTATUS(st) == want);
}

/*
 * <mode> <lease> <seconds>: a fresh wire, the server up, the client
 * running for <seconds>.
 */
static void
leg(const char *mode, int lease, int secs)
{
	struct e2e_child	 c;
	char			 l[16], s[16];
	char			*av[6];
	int			 fd, out;

	wire();
	if ((fd = open(T.resolv, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) == -1)
		broken("cannot make the resolver file");
	(void)close(fd);
	T.ino = ino();
	out = log_new(&T.sl, T.srvlog);
	(void)snprintf(l, sizeof(l), "%d", lease);
	(void)snprintf(s, sizeof(s), "%d", secs + 2);
	av[0] = T.serve;
	av[1] = (char *)"ds0";
	av[2] = (char *)mode;
	av[3] = l;
	av[4] = s;
	av[5] = NULL;
	memset(&c, 0, sizeof(c));
	c.argv = av;
	c.netns = T.ns_s;
	c.out = out;
	c.in = -1;
	T.srv = e2e_spawn(&c, &T.srv_fd);
	(void)close(out);
	if (T.srv == -1 || await(&T.sl, "up on", 5000) == -1)
		broken("the server did not come up");
	client("dc0", secs, secs + 15);
}

/*
 * The client and the server are done; an engine killed by a signal (a
 * seccomp kill) is a failure of whatever leg it was, and so is a client
 * that did not end by itself, exit 0, in time (timeout(1) hid that).
 */
static void
finish(const char *what)
{
	int	ok;

	ok = client_wait(0);
	reap(&T.srv, &T.srv_fd);
	if (seen(&T.rl, "engine killed by signal") || !ok) {
		show();
		tally_fail("%s: the engine was killed by a signal, or the "
		    "client did not end, exit 0, in time", what);
	} else
		tally_pass("%s: the engine ended without a signal", what);
}

/*
 * dc0's IPv4 addresses in C, "addr/len" each, a space apart ("" none;
 * "?" unread); *v6 whether it has an IPv6 one (-1 unread).
 */
static const char *
addr(int *v6)
{
	static char		 buf[256];
	struct ifaddrs		*ifa, *p;
	struct sockaddr_in	*sin, *nm;
	char			 a[INET_ADDRSTRLEN];
	size_t			 n;
	int			 six = 0;

	if (v6 != NULL)
		*v6 = -1;
	if (e2e_ns_enter(T.ns_c) != 0)
		return ("?");
	/* No dc0 is no read of it: an absence row fails, never passes. */
	if (if_nametoindex("dc0") == 0 || getifaddrs(&ifa) != 0) {
		if (e2e_ns_enter(T.base) != 0)
			broken("cannot return to the test's netns");
		return ("?");
	}
	if (e2e_ns_enter(T.base) != 0)
		broken("cannot return to the test's netns");
	buf[0] = '\0';
	for (p = ifa; p != NULL; p = p->ifa_next) {
		if (p->ifa_addr == NULL || strcmp(p->ifa_name, "dc0") != 0)
			continue;
		if (p->ifa_addr->sa_family == AF_INET6)
			six = 1;
		if (p->ifa_addr->sa_family != AF_INET || p->ifa_netmask == NULL)
			continue;
		sin = (struct sockaddr_in *)p->ifa_addr;
		nm = (struct sockaddr_in *)p->ifa_netmask;
		(void)inet_ntop(AF_INET, &sin->sin_addr, a, sizeof(a));
		n = strlen(buf);
		(void)snprintf(buf + n, sizeof(buf) - n, "%s%s/%d",
		    n > 0 ? " " : "", a,
		    __builtin_popcount(nm->sin_addr.s_addr));
	}
	freeifaddrs(ifa);
	if (v6 != NULL)
		*v6 = six;
	return (buf);
}

/*
 * C's default routes, the main table's: their count, or -1 unread; *via
 * whether one is via 10.9.0.1 dev dc0.
 */
static int
defaults(int *via)
{
	FILE		*fp = NULL;
	char		 line[256], ifn[IFNAMSIZ];
	unsigned long	 dst, gw, mask;
	unsigned int	 fl;
	int		 n = 0;

	*via = 0;
	if (e2e_ns_enter(T.ns_c) != 0)
		return (-1);
	if (if_nametoindex("dc0") == 0 ||
	    (fp = fopen("/proc/thread-self/net/route", "re")) == NULL)
		n = -1;
	while (fp != NULL && fgets(line, sizeof(line), fp) != NULL) {
		if (sscanf(line, "%15s %lx %lx %x %*d %*u %*d %lx", ifn, &dst,
		    &gw, &fl, &mask) != 5 || dst != 0 || mask != 0)
			continue;
		n++;
		if (strcmp(ifn, "dc0") == 0 && (fl & RTF_GATEWAY) != 0 &&
		    (uint32_t)gw == htonl(ROUTER))
			*via = 1;
	}
	if (fp != NULL)
		(void)fclose(fp);
	if (e2e_ns_enter(T.base) != 0)
		broken("cannot return to the test's netns");
	return (n);
}

/* The resolver file's lines that match pat: their count, or -1 unread. */
static int
ns_lines(const char *pat)
{
	FILE	*fp;
	char	 line[256];
	int	 n = 0;

	if ((fp = fopen(T.resolv, "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		n += e2e_match(pat, line);
	}
	(void)fclose(fp);
	return (n);
}

/* A dummy link in the netns entered: 0, or -1. */
static int
dummy(const char *name)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	size_t			 li;
	int			 rc;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, name);
	li = nl_nest(b, IFLA_LINKINFO);
	nl_attr_str(b, IFLA_INFO_KIND, "dummy");
	nl_nest_end(b, li);
	nl_msg_end(b);
	rc = e2e_rtnl(b);
	free(b);
	return (rc);
}

/* --- ok: a lease lands, whole --------------------------------------- */
static void
leg_ok(void)
{
	const char	*a;
	int		 via, six;

	leg("ok", 3600, 5);
	if (await(&T.rl, "run: bound", 4000) != -1)
		tally_pass("ok: the client is bound");
	else {
		show();
		tally_fail("ok: no lease in 4s");
	}
	a = addr(NULL);
	if (!tally_check(strcmp(a, "10.9.0.50/24") == 0,
	    "ok: 10.9.0.50/24 is on the NIC"))
		tally_detail("the NIC holds '%s'", a);
	(void)defaults(&via);
	tally_check(via, "ok: the default route is via the router");
	if (!tally_check(ns_lines("^nameserver") == 2 &&
	    ns_lines("^nameserver 10\\.9\\.0\\.53$") > 0 &&
	    ns_lines("^nameserver 9\\.9\\.9\\.9$") > 0 &&
	    T.ino != 0 && ino() == T.ino,
	    "ok: the resolver file names both servers, written in place"))
		tally_detail("%d nameserver lines", ns_lines("^nameserver"));
	if (!tally_check(seen(&T.rl, "^run: dns 10\\.9\\.0\\.53 refused none$"),
	    "ok: the switch's clients' resolver would be the first server"))
		show();
	(void)addr(&six);
	tally_check(six == 0, "ok: IPv6 is off on the NIC");
	(void)await(&T.rl, "run: engine uid", 3000);
	if (!tally_check(seen(&T.rl, "run: engine uid 499999 seccomp 2 "
	    "nonewprivs 1 netns own"), "ok: the engine runs as uid 499999, "
	    "seccomp filter, no new privs, own netns"))
		show();
	finish("ok");
	a = addr(NULL);
	if (!tally_check(seen(&T.rl, "engine stopped") && a[0] == '\0' &&
	    ns_lines("^nameserver") == 0, "ok: stopping the engine takes the "
	    "address and the servers away")) {
		tally_detail("addr '%s', %d nameserver lines", a,
		    ns_lines("^nameserver"));
		show();
	}
}

/* --- nak: a NAK binds nothing, and the client starts over ----------- */
static void
leg_nak(void)
{
	leg("nak", 3600, 7);
	finish("nak");
	if (!tally_check(seen(&T.sl, "REQUEST -> NAK"),
	    "nak: the server said NAK"))
		show();
	if (!tally_check(!seen(&T.rl, "run: bound") && addr(NULL)[0] == '\0',
	    "nak: nothing is bound, no address"))
		show();
	if (!tally_check(e2e_log_count(&T.sl, "DISCOVER", 0) >= 2,
	    "nak: the client starts over with a new DISCOVER"))
		show();
}

/* --- badrouter: the monitor refuses a lease the engine hands it ----- */
static void
leg_badrouter(void)
{
	const char	*a;
	int		 via;

	leg("badrouter", 3600, 4);
	if (await(&T.rl, "refused a lease from the engine", 4000) != -1)
		tally_pass("badrouter: the monitor refuses the record");
	else {
		show();
		tally_fail("badrouter: the monitor did not refuse the record");
	}
	a = addr(NULL);
	if (!tally_check(a[0] == '\0' && defaults(&via) == 0,
	    "badrouter: nothing was applied, not even for a moment"))
		tally_detail("addr '%s'", a);
	finish("badrouter");
}

/* --- baddns: one bad name server costs that server, not the lease --- */
static void
leg_baddns(void)
{
	leg("baddns", 3600, 4);
	if (await(&T.rl, "run: bound 10\\.9\\.0\\.50/24 router 10\\.9\\.0\\.1 "
	    "dns 1 ntp 1", 4000) != -1 &&
	    ns_lines("^nameserver 9\\.9\\.9\\.9$") > 0 &&
	    ns_lines("127\\.0\\.0\\.53") == 0)
		tally_pass("baddns: bound with the one good name server");
	else {
		show();
		tally_fail("baddns: the lease or its name servers are wrong");
	}
	if (!tally_check(seen(&T.rl, "^run: dns 9\\.9\\.9\\.9 refused none$"),
	    "baddns: the clients' resolver is the one the parse kept"))
		show();
	finish("baddns");
}

/* --- badntp: a loopback time server costs it, not the lease -------- */
static void
leg_badntp(void)
{
	leg("badntp", 3600, 4);
	if (!tally_check(await(&T.rl, "run: bound 10\\.9\\.0\\.50/24 router "
	    "10\\.9\\.0\\.1 dns 2 ntp 0", 4000) != -1,
	    "badntp: 127.0.0.123 dropped at bind, the lease kept"))
		show();
	finish("badntp");
}

/* --- the clients' resolver from a lease: refused servers, none ------- */
static void
leg_resolver(void)
{
	leg("refdns", 3600, 4);
	if (!tally_check(await(&T.rl, "run: dns", 4000) != -1 &&
	    seen(&T.rl, "^run: dns 10\\.9\\.0\\.53 refused 169\\.254\\.1\\.1$"),
	    "refdns: 169.254 refused as a resolver, the next one taken"))
		show();
	finish("refdns");

	leg("ownaddr", 3600, 4);
	if (!tally_check(await(&T.rl, "run: dns", 4000) != -1 &&
	    seen(&T.rl, "^run: dns none refused 10\\.9\\.0\\.50$") &&
	    seen(&T.rl, "run: bound 10\\.9\\.0\\.50"),
	    "ownaddr: the lease's own address refused: none, the lease kept"))
		show();
	finish("ownaddr");

	leg("nodns", 3600, 4);
	if (!tally_check(await(&T.rl, "run: dns", 4000) != -1 &&
	    seen(&T.rl, "^run: dns none refused none$"),
	    "nodns: a lease with no server: no resolver"))
		show();
	finish("nodns");
}

/* --- change: a renewal that moves the address ----------------------- */
static void
leg_change(void)
{
	const char	*a;
	int		 via;

	leg("change", 8, 8);
	if (!tally_check(await(&T.rl, "run: bound 10\\.9\\.0\\.60", 8000) != -1,
	    "change: the renewal moves the client to 10.9.0.60"))
		show();
	a = addr(NULL);
	if (!tally_check(strcmp(a, "10.9.0.60/24") == 0,
	    "change: only the new address is on the NIC"))
		tally_detail("the NIC holds '%s'", a);
	(void)defaults(&via);
	tally_check(via && T.ino != 0 && ino() == T.ino,
	    "change: the default route is back, the resolver file the same "
	    "file");
	finish("change");
}

/* --- silent2: the server stops answering, the lease runs out -------- */
static void
leg_silent2(void)
{
	const char	*a;
	long		 at;

	leg("silent2", 6, 14);
	if (!tally_check((at = await(&T.rl, "run: lost", 13000)) != -1,
	    "silent2: the lease expires when the server goes silent"))
		show();
	if (!tally_check(at != -1 && e2e_log_wait(&T.rl,
	    "^run: dns none refused none$", (size_t)at, 1000) != -1,
	    "silent2: the lease gone, no resolver"))
		show();
	a = addr(NULL);
	if (!tally_check(a[0] == '\0' && ns_lines("^nameserver") == 0,
	    "silent2: the expired lease is off the NIC and the resolver file"))
		tally_detail("addr '%s'", a);
	if (!tally_check(e2e_log_count(&T.sl, "REQUEST -> ACK", 0) == 2 &&
	    seen(&T.sl, "REQUEST, silent"),
	    "silent2: the client renewed once, then kept asking"))
		show();
	finish("silent2");
}

/* --- unplug: the NIC goes away under a bound engine ----------------- */
static void
leg_unplug(void)
{
	leg("ok", 3600, 6);
	if (await(&T.rl, "run: bound", 4000) != -1) {
		if (e2e_ns_enter(T.ns_c) == 0)
			(void)e2e_link_del("dc0");
		if (e2e_ns_enter(T.base) != 0)
			broken("cannot return to the test's netns");
		if (await(&T.rl, "engine exited 3: its NIC is gone",
		    3000) != -1)
			tally_pass("unplug: the engine ends, saying its NIC is "
			    "gone");
		else {
			show();
			tally_fail("unplug: the engine outlived its NIC");
		}
	} else {
		show();
		tally_fail("unplug: never bound, so never unplugged");
	}
	/*
	 * Never bound, the file was never written: nothing emptied it.  The
	 * exit is said in net_dhcp_stop before its lease_remove empties the
	 * file; "run: engine ended" comes after the stop returns.
	 */
	tally_check(seen(&T.rl, "run: bound") &&
	    await(&T.rl, "run: engine ended", 3000) != -1 &&
	    ns_lines("^nameserver") == 0,
	    "unplug: the resolver file is emptied");
	finish("unplug");
}

/*
 * --- pick: no physical wired NIC, so the monitor takes none ---------
 * net_if_pick reads /sys/class/net (net_if_wired): a sysfs of C's own,
 * as ip netns exec gave it, or the host's NICs are the candidates and
 * the row proves nothing.  Mounted in C (a sysfs is its mounter's netns's), in
 * the test's own mount ns, which ends with it.  The named legs read no
 * sysfs.
 */
static void
leg_pick(void)
{
	struct stat	st;
	int		ok;

	wire();
	if (e2e_ns_enter(T.ns_c) != 0 || dummy("dm0") != 0 ||
	    e2e_link_set("dm0", 1) != 0) {
		(void)e2e_ns_enter(T.base);
		broken("cannot add a dummy");
	}
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
	    stat("/sys/class/net/dc0", &st) != 0 ||
	    stat("/sys/class/net/dm0", &st) != 0) {
		(void)e2e_ns_enter(T.base);
		broken("no sysfs of C's on /sys");
	}
	if (e2e_ns_enter(T.base) != 0)
		broken("cannot return to the test's netns");
	client("-", 1, 15);
	ok = client_wait(1);
	if (!tally_check(ok && seen(&T.rl, "run: start failed") &&
	    !seen(&T.rl, "run: engine on"),
	    "pick: a veth and a dummy are no NIC to take"))
		show();
}

int
main(int argc, char *argv[])
{
	const char	*tmp;

	tally_plan(PLAN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	e2e_signals();
	if (argc != 2)
		tally_skip("usage: test_net_dhcp_wire BUILDDIR/regress");
	if (geteuid() != 0)
		tally_skip("needs root for network namespaces");
	(void)snprintf(T.run, sizeof(T.run), "%s/net_dhcp_run", argv[1]);
	(void)snprintf(T.serve, sizeof(T.serve), "%s/dhcp_serve", argv[1]);
	if (access(T.run, X_OK) != 0 || access(T.serve, X_OK) != 0)
		tally_skip("dhcp helpers not built");
	if ((T.base = e2e_ns_base()) == -1)
		tally_skip("cannot read the test's own netns");
	/* Private: the pick leg's sysfs is never the host's to see. */
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		broken("no mount namespace of its own");
	if ((tmp = getenv("TMPDIR")) == NULL || tmp[0] == '\0')
		tmp = "/tmp";
	if ((size_t)snprintf(T.work, sizeof(T.work), "%s/netdhcp.XXXXXX",
	    tmp) >= sizeof(T.work) || mkdtemp(T.work) == NULL) {
		T.work[0] = '\0';
		tally_skip("cannot make a work directory");
	}
	(void)snprintf(T.resolv, sizeof(T.resolv), "%s/resolv", T.work);
	(void)snprintf(T.runlog, sizeof(T.runlog), "%s/run.log", T.work);
	(void)snprintf(T.srvlog, sizeof(T.srvlog), "%s/srv.log", T.work);

	leg_ok();
	leg_nak();
	leg_badrouter();
	leg_baddns();
	leg_badntp();
	leg_resolver();
	leg_change();
	leg_silent2();
	leg_unplug();
	leg_pick();
	done();
}
