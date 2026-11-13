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
 * test_dhcp_link -- 4c-2 on a wire: the DHCP engine told the link came
 * up again (net_dhcp_link), and what it sends then.  Each leg makes two
 * netns of its own over netlink, a client C and a server S, a veth dc0
 * (C) to ds0 (S); dhcp_serve (its path argv[1]) on ds0, a child in S,
 * its classified lines read off a pipe; the engine started in C as
 * net_watch starts it, this binary exec'd again; the link read each
 * second as net_watch reads it, over rtnetlink in C (no sysfs: the net VM
 * has none, and the test mounts none).  A flap is ds0 down and up --
 * the server's end: the client's carrier, never its admin state.  An
 * RTNLGRP_IPV4_IFADDR watch on C sees any address taken off dc0.  Times
 * are CLOCK_MONOTONIC ms, the server's and the test's alike.
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 *
 * usage: test_dhcp_link BUILDDIR/regress/dhcp_serve
 */

#define _GNU_SOURCE	/* setns, unshare */

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libcompat/strl.h"

#include "e2e.h"

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int	failures;
static int	tests;
static void	log_dump(void);

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		log_dump();						\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define PLAN		34		/* the checks every leg makes */
#define MIN_MS		(NET_DHCP_BACKOFF_MIN * 1000)
/*
 * The rows check the engine's decisions, not the box's scheduler: this
 * build's engine (-DNET_DHCP_TRACE) puts in each packet's sname what it
 * decided the send on, on its own clock -- the send's time, the planned
 * time that fired, the last LINK_UP it read and the last reply it took --
 * and dhcp_serve logs it.  "At once on an edge" is a plan no later than
 * that LINK_UP's read; a wait is the plan less the last send's time,
 * its backoff and JIT_MS either way.  The engine runs at nice 19, so on
 * a loaded box its sends come late: wall-clock bounds are SANE_MS, a
 * sanity limit only, and each wait is for its event, not a set time.
 */
#define JIT_MS		NET_DHCP_JITTER
#define SANE_MS		5000
/* The engine's longest run of unanswered reboot REQUESTs, ms. */
#define REBOOT_WAITS	(NET_DHCP_REBOOT_TRIES * (MIN_MS + JIT_MS))
#define LEASE_ADDR	"10.9.0.50"

/*
 * The engine's clock near boot: CLOCK_BOOTTIME, through the link's
 * --wrap=clock_gettime, reads BOOT_MS at a process's first reading of
 * it -- the engine's, this binary exec'd again -- as the net VM's PID 1
 * reads it about a second after its boot.  Other clocks as they are.
 */
#define BOOT_MS		500
int	__real_clock_gettime(clockid_t id, struct timespec *ts);
int	__wrap_clock_gettime(clockid_t id, struct timespec *ts);

int
__wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
	static long long	off = -1;
	long long		ns;
	int			rv;

	if ((rv = __real_clock_gettime(id, ts)) != 0 || id != CLOCK_BOOTTIME)
		return (rv);
	ns = (long long)ts->tv_sec * 1000000000LL + ts->tv_nsec;
	if (off == -1)
		off = ns - BOOT_MS * 1000000LL;
	ns -= off;
	ts->tv_sec = (time_t)(ns / 1000000000LL);
	ts->tv_nsec = (long)(ns % 1000000000LL);
	return (0);
}

/* One line of dhcp_serve's: a DISCOVER or a REQUEST it read. */
struct seen {
	long long	ms;
	int		disc;		/* a DISCOVER; else a REQUEST */
	char		cls[8];		/* select, renew, reboot */
	uint32_t	xid;
	char		ciaddr[16], req[16], sid[16];
	int		traced;		/* the engine's decision came */
	long long	at, plan, link, rx;	/* its clock: net_dhcp.c */
};

/* One leg's state. */
static struct {
	const char	*serve;		/* dhcp_serve's path */
	int		 base, ns_c, ns_s;
	pid_t		 srv;		/* dhcp_serve */
	int		 out;		/* its stdout */
	char		 buf[16384];
	size_t		 blen;
	struct seen	 log[256];
	int		 nlog;
	int		 watch;		/* RTNLGRP_IPV4_IFADDR in C */
	int		 dels;		/* RTM_DELADDR seen */
	long long	 del_ms;	/* the first, or 0 */
	struct net_dhcp	 nd;
	int		 was_bound, lost, dead;
	long long	 tick;		/* the next carrier read */
	long long	 bound_ms;	/* when the lease came */
	long long	 edge[16];	/* when net_dhcp_link said an edge */
	int		 nedge;
	long long	 quiet_ms;	/* dhcp_serve answers from then; 0 */
	long long	 start_ms;	/* the engine's start */
} L;

/* ds0 up (1) or down (0), from S; back in C after. */
static int
ds0(int up)
{
	int	rv;

	if (e2e_ns_enter(L.ns_s) != 0)
		return (-1);
	rv = e2e_link_set("ds0", up);
	if (e2e_ns_enter(L.ns_c) != 0)
		return (-1);
	return (rv);
}

/* dhcp_serve's lines so far, the "seen" ones into the log. */
static void
serve_read(void)
{
	struct seen	*e;
	ssize_t		 n;
	char		*nl, *line, *t;
	char		 kind[16];

	while (L.blen < sizeof(L.buf) - 1 &&
	    (n = read(L.out, L.buf + L.blen, sizeof(L.buf) - 1 - L.blen)) > 0)
		L.blen += (size_t)n;
	L.buf[L.blen] = '\0';
	line = L.buf;
	while ((nl = strchr(line, '\n')) != NULL) {
		*nl = '\0';
		e = &L.log[L.nlog];
		if (L.nlog < (int)(sizeof(L.log) / sizeof(L.log[0])))
			memset(e, 0, sizeof(*e));
		if (L.nlog < (int)(sizeof(L.log) / sizeof(L.log[0])) &&
		    (t = strstr(line, " trace t ")) != NULL)
			e->traced = sscanf(t, " trace t %lld %lld %lld %lld",
			    &e->at, &e->plan, &e->link, &e->rx) == 4;
		if (L.nlog < (int)(sizeof(L.log) / sizeof(L.log[0])) &&
		    sscanf(line, "dhcp_serve: seen %lld %15s", &e->ms,
		    kind) == 2) {
			if (strcmp(kind, "DISCOVER") == 0 &&
			    sscanf(line, "dhcp_serve: seen %*s DISCOVER xid %x",
			    &e->xid) == 1) {
				e->disc = 1;
				L.nlog++;
			} else if (sscanf(line, "dhcp_serve: seen %*s REQUEST "
			    "%7s xid %x ciaddr %15s req %15s sid %15s", e->cls,
			    &e->xid, e->ciaddr, e->req, e->sid) == 5)
				L.nlog++;
		}
		line = nl + 1;
	}
	L.blen -= (size_t)(line - L.buf);
	memmove(L.buf, line, L.blen);
}

/* The address watch: count RTM_DELADDR. */
static void
watch_read(void)
{
	char		 b[8192];
	struct nlmsghdr	*h;
	ssize_t		 n;
	int		 len;

	while ((n = recv(L.watch, b, sizeof(b), MSG_DONTWAIT)) > 0) {
		len = (int)n;
		for (h = (struct nlmsghdr *)b; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len))
			if (h->nlmsg_type == RTM_DELADDR &&
			    L.dels++ == 0)
				L.del_ms = e2e_ms();
	}
}

/*
 * Run the client as net_watch does for ms, or until done() says so:
 * dispatch each engine record, the carrier read on a 1 s deadline.
 */
static int
pump(int ms, int (*done)(void))
{
	struct pollfd	pfd[3];
	long long	end = e2e_ms() + ms, t;
	int		r;

	while (e2e_ms() < end) {
		if (done != NULL && done())
			return (1);
		pfd[0].fd = L.dead ? -1 : L.nd.fd;
		pfd[1].fd = L.out;
		pfd[2].fd = L.watch;
		pfd[0].events = pfd[1].events = pfd[2].events = POLLIN;
		pfd[0].revents = pfd[1].revents = pfd[2].revents = 0;
		(void)poll(pfd, 3, 50);
		if (pfd[0].revents != 0 && net_dhcp_dispatch(&L.nd) != 0)
			L.dead = 1;
		if (L.was_bound && !L.nd.bound)
			L.lost++;
		L.was_bound = L.nd.bound;
		serve_read();
		watch_read();
		if ((t = e2e_ms()) >= L.tick) {
			L.tick = t + 1000;
			/* The edge's time before the send: its reply after. */
			r = net_dhcp_link(&L.nd, net_dhcp_ups("dc0"));
			if (r == 1 && L.nedge < 16)
				L.edge[L.nedge++] = t;
		}
	}
	return (done != NULL && done());
}

static int
is_bound(void)
{
	return (L.nd.bound);
}

/*
 * Bound within 10 s, then settled: the bind's own lines and address
 * events read (its netmask is a delete and an add), so a leg's rows see
 * the flap's alone.
 */
static int
bound(void)
{
	if (!pump(10000, is_bound))
		return (0);
	L.bound_ms = e2e_ms();
	(void)pump(300, NULL);
	L.dels = 0;
	L.del_ms = 0;
	L.lost = 0;
	return (1);
}

/* The lease on dc0 now, as text. */
static const char *
bound_addr(void)
{
	static char	a[INET_ADDRSTRLEN];

	if (!L.nd.bound)
		return ("none");
	return (inet_ntop(AF_INET, &L.nd.lease.addr, a, sizeof(a)));
}

/* Lines of a kind at or after ms: DISCOVERs (cls NULL) or REQUESTs. */
static int
count(const char *cls, long long ms)
{
	int	i, n = 0;

	for (i = 0; i < L.nlog; i++)
		if (L.log[i].ms >= ms && (cls == NULL ? L.log[i].disc :
		    !L.log[i].disc && strcmp(L.log[i].cls, cls) == 0))
			n++;
	return (n);
}

/* The first line of a kind at or after ms, or NULL. */
static const struct seen *
first(const char *cls, long long ms)
{
	int	i;

	for (i = 0; i < L.nlog; i++)
		if (L.log[i].ms >= ms && (cls == NULL ? L.log[i].disc :
		    !L.log[i].disc && strcmp(L.log[i].cls, cls) == 0))
			return (&L.log[i]);
	return (NULL);
}

/*
 * first(), waited for: pumped until that line comes or the clock passes
 * by, the latest the engine's waits allow.  Its line, or NULL.
 */
static const struct seen *
first_by(const char *cls, long long ms, long long by)
{
	const struct seen	*s;

	while ((s = first(cls, ms)) == NULL && e2e_ms() <= by)
		(void)pump(50, NULL);
	return (s);
}

/* The highest LINK_UP read that a traced line before ms names; -1. */
static long long
link_before(long long ms)
{
	long long	l = -1;
	int		i;

	for (i = 0; i < L.nlog; i++)
		if (L.log[i].traced && L.log[i].ms < ms && L.log[i].link > l)
			l = L.log[i].link;
	return (l);
}

/*
 * The first line of a kind at or after ms that the engine decided on a
 * LINK_UP read after link -- the reaction to a later edge, never a send
 * it had planned before -- waited for until by.  Its line, or NULL.
 */
static const struct seen *
first_link(const char *cls, long long ms, long long link, long long by)
{
	int	i;

	for (;;) {
		for (i = 0; i < L.nlog; i++)
			if (L.log[i].ms >= ms && L.log[i].traced &&
			    L.log[i].link > link && (cls == NULL ? L.log[i].disc :
			    !L.log[i].disc && strcmp(L.log[i].cls, cls) == 0))
				return (&L.log[i]);
		if (e2e_ms() > by)
			return (NULL);
		(void)pump(50, NULL);
	}
}

/* Sent at once on the LINK_UP it names: planned no later than its read. */
static int
at_once(const struct seen *x)
{
	return (x != NULL && x->traced && x->plan <= x->link);
}

static int	waited(const struct seen *, const struct seen *, long long);

/*
 * One reboot exchange from ms: its REQUESTs one xid, each after the
 * first a retry the engine planned MIN_MS (JIT_MS either way) after the
 * one before -- sent before it read the reply, on a box that ran it
 * late -- and none decided after rx (the reply's read; -1: unknown).
 * Their count into *n.
 */
static int
one_exchange(long long ms, long long rx, int *n)
{
	const struct seen	*p = NULL;
	int			 i, ok = 1;

	*n = 0;
	for (i = 0; i < L.nlog; i++) {
		if (L.log[i].disc || L.log[i].ms < ms ||
		    strcmp(L.log[i].cls, "reboot") != 0)
			continue;
		if (!L.log[i].traced || (p != NULL && (L.log[i].xid != p->xid ||
		    !waited(&L.log[i], p, MIN_MS))) ||
		    (rx >= 0 && L.log[i].at > rx))
			ok = 0;
		p = &L.log[i];
		(*n)++;
	}
	return (ok && *n >= 1);
}

/* x planned ms after p's send, JIT_MS either way: the engine's wait. */
static int
waited(const struct seen *x, const struct seen *p, long long ms)
{
	return (x != NULL && p != NULL && x->traced && p->traced &&
	    x->plan - p->at >= ms - JIT_MS && x->plan - p->at <= ms + JIT_MS);
}

/* A failed row's evidence: the leg's lines, with the engine's decisions. */
static void
log_dump(void)
{
	int	i;

	for (i = 0; i < L.nlog; i++)
		fprintf(stderr, "    %lld %s %s xid %08x at %lld plan %lld link "
		    "%lld rx %lld\n", L.log[i].ms, L.log[i].disc ? "DISCOVER" :
		    "REQUEST", L.log[i].disc ? "-" : L.log[i].cls, L.log[i].xid,
		    L.log[i].at, L.log[i].plan, L.log[i].link, L.log[i].rx);
}

/* Whether xid was any line's before ms. */
static int
xid_before(uint32_t xid, long long ms)
{
	int	i;

	for (i = 0; i < L.nlog; i++)
		if (L.log[i].ms < ms && L.log[i].xid == xid)
			return (1);
	return (0);
}

/*
 * A leg: two netns, the veth, dhcp_serve in S in mode with lease, the
 * address watch, and the engine started -- the carrier read before and
 * after the start, as net_watch reads it.  leg_upx: dhcp_serve quiet
 * its first quiet seconds (0: never); dark, ds0 down through the start,
 * so dc0 comes up with no carrier, as a NIC on metal does before its
 * link is negotiated.  0, or -1.
 */
static int
leg_upx(const char *mode, int lease, int quiet, int dark)
{
	struct sockaddr_nl	sa;
	char			l[16], secs[16], q[16], *u;
	int			p[2], n;

	if (net_dhcp_init(&L.nd, NULL, "test") != 0)
		return (-1);
	L.out = L.watch = -1;
	L.srv = -1;
	L.blen = 0;
	L.buf[0] = '\0';
	L.nlog = L.dels = L.lost = L.dead = L.was_bound = L.nedge = 0;
	L.del_ms = 0;
	L.tick = 0;
	L.quiet_ms = 0;
	if ((L.ns_c = e2e_ns_new()) == -1 || (L.ns_s = e2e_ns_new()) == -1)
		return (-1);
	if (e2e_ns_enter(L.ns_c) != 0 ||
	    e2e_veth("dc0", NULL, "ds0", L.ns_s) != 0 ||
	    e2e_ns_enter(L.ns_s) != 0 ||
	    e2e_addr_up("ds0", 0x0a090001, 24) != 0 ||
	    e2e_ns_enter(L.ns_c) != 0)
		return (-1);
	L.watch = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    NETLINK_ROUTE);
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_IPV4_IFADDR;
	if (L.watch == -1 || bind(L.watch, (struct sockaddr *)&sa,
	    sizeof(sa)) != 0)
		return (-1);

	if (pipe2(p, O_CLOEXEC) != 0)
		return (-1);
	(void)snprintf(l, sizeof(l), "%d", lease);
	(void)snprintf(secs, sizeof(secs), "%d", 120);
	(void)snprintf(q, sizeof(q), "%d", quiet);
	if ((L.srv = fork()) == -1)
		return (-1);
	if (L.srv == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
		    e2e_ns_enter(L.ns_s) != 0 || dup2(p[1], STDOUT_FILENO) == -1)
			_exit(127);
		execl(L.serve, "dhcp_serve", "ds0", mode, l, secs,
		    quiet > 0 ? q : (char *)NULL, (char *)NULL);
		_exit(127);
	}
	(void)close(p[1]);
	L.out = p[0];
	if (fcntl(L.out, F_SETFL, O_NONBLOCK) != 0)
		return (-1);
	for (n = 0; strstr(L.buf, "up on") == NULL; n++) {
		if (n > 500 || L.blen >= sizeof(L.buf) - 1)
			return (-1);
		if (read(L.out, L.buf + L.blen, 1) == 1) {
			L.blen++;
			L.buf[L.blen] = '\0';
		} else
			(void)poll(NULL, 0, 10);
	}
	if ((u = strstr(L.buf, "quiet until ")) != NULL)
		L.quiet_ms = strtoll(u + strlen("quiet until "), NULL, 10);
	L.blen = 0;
	if ((quiet > 0 && L.quiet_ms == 0) || (dark && ds0(0) != 0))
		return (-1);

	/* As net_watch: a read before the start, the start, a read after. */
	L.nedge += net_dhcp_link(&L.nd, net_dhcp_ups("dc0")) == 1;
	L.start_ms = e2e_ms();
	if (net_dhcp_start(&L.nd, "dc0", 0) != 0)
		return (-1);
	L.tick = e2e_ms();
	return (0);
}

static int
leg_up(const char *mode, int lease)
{
	return (leg_upx(mode, lease, 0, 0));
}

static void
leg_down(void)
{
	int	st;

	net_dhcp_stop(&L.nd);
	if (L.srv > 0) {
		(void)kill(L.srv, SIGKILL);
		(void)waitpid(L.srv, &st, 0);
	}
	L.srv = -1;
	if (L.out != -1)
		(void)close(L.out);
	if (L.watch != -1)
		(void)close(L.watch);
	L.out = L.watch = -1;
	(void)e2e_ns_enter(L.base);
	(void)close(L.ns_c);
	(void)close(L.ns_s);
}

/* A flap from S: ds0 down ms, then up; the client pumped through it. */
static int
flap(int ms)
{
	if (ds0(0) != 0)
		return (-1);
	(void)pump(ms, NULL);
	return (ds0(1));
}

/* The next edge net_dhcp_link says, within ms: its time, or 0. */
static long long
edge_wait(int ms)
{
	int	n = L.nedge;

	while (L.nedge == n && ms > 0) {
		(void)pump(100, NULL);
		ms -= 100;
	}
	return (L.nedge > n ? L.edge[n] : 0);
}

/* The nth DISCOVER (1 the first), within ms: its line, or NULL. */
static const struct seen *
disc_wait(int nth, int ms)
{
	long long	end = e2e_ms() + ms;
	int		i, n;

	while (e2e_ms() < end) {
		(void)pump(100, NULL);
		for (i = 0, n = 0; i < L.nlog; i++)
			if (L.log[i].disc && ++n == nth)
				return (&L.log[i]);
	}
	return (NULL);
}

static int
leg_skip(const char *what)
{
	fprintf(stderr, "  skip: %s leg: its wiring failed (%s)\n", what,
	    strerror(errno));
	leg_down();
	return (1);
}

/* A leg the code under test failed (no lease, no edge): a failed row. */
static int
leg_fail(const char *what)
{
	char	name[96];

	(void)snprintf(name, sizeof(name), "%s: the leg ran to its rows (a "
	    "lease, an edge)", what);
	CHECK(0, name);
	leg_down();
	return (0);
}

/*
 * boot: the link admin down until the start, as the net VM's uplink is:
 * no edge through the start, the baseline taken after it, one DISCOVER
 * xid then the lease, no reboot REQUEST; and the first DISCOVER planned
 * at the start's LINK_UP, though the engine's clock reads BOOT_MS (the
 * net VM's, a second after its boot): a plan at the last DISCOVER and a
 * backoff from 0 would be MIN_MS on that clock, past the read.
 */
static int
leg_boot(void)
{
	const struct seen	*d;
	uint32_t		 xid;
	int			 i, other = 0;

	if (leg_up("reboot", 3600) != 0)
		return (leg_skip("boot"));
	(void)pump(2 * SANE_MS, is_bound);
	xid = first(NULL, 0) != NULL ? first(NULL, 0)->xid : 0;
	for (i = 0; i < L.nlog; i++)
		other += L.log[i].disc && L.log[i].xid != xid;
	CHECK(L.nedge == 0 && L.nd.ups != -1,
	    "boot: no edge through the start; the baseline after it");
	CHECK(xid != 0 && other == 0 && count("reboot", 0) == 0 &&
	    is_bound(),
	    "boot: one DISCOVER xid, then the lease; no reboot REQUEST");
	d = first(NULL, 0);
	CHECK(at_once(d) && d->ms - L.start_ms <= SANE_MS,
	    "boot: the first DISCOVER planned at the start's LINK_UP, the "
	    "clock near boot");
	leg_down();
	return (0);
}

/*
 * reboot: bound, a flap, one reboot REQUEST -- ciaddr 0, option 50 the
 * lease, no 54, a new xid, at once on the edge -- ACKed with a new name
 * server: the address never off dc0, never unbound, no DISCOVER, the
 * lease changed in place, the same engine.
 */
static int
leg_reboot(void)
{
	const struct seen	*r;
	long long		 t, up, by;
	int			 n, nr;
	pid_t			 pid;
	uint32_t		 dns;

	if (leg_up("reboot", 3600) != 0)
		return (leg_skip("reboot"));
	if (!bound())
		return (leg_fail("reboot"));
	pid = L.nd.pid;
	t = e2e_ms();
	/* Down past a tick: the edge is the up, read after it, not the down. */
	if (flap(1500) != 0)
		return (leg_skip("reboot"));
	up = e2e_ms();
	n = L.nedge;
	(void)inet_pton(AF_INET, "10.9.0.54", &dns);
	(void)edge_wait(SANE_MS);
	r = first_by("reboot", t, e2e_ms() + SANE_MS);
	for (by = e2e_ms() + SANE_MS; L.nd.lease.dns[0] != dns &&
	    e2e_ms() <= by; )
		(void)pump(50, NULL);
	CHECK(n == 0 && L.nedge == 1 && L.edge[0] >= up,
	    "reboot: one edge, at the up");
	CHECK(r != NULL && one_exchange(t, -1, &nr) && at_once(r) &&
	    strcmp(r->ciaddr, "none") == 0 && strcmp(r->req, LEASE_ADDR) == 0 &&
	    strcmp(r->sid, "none") == 0 && !xid_before(r->xid, t),
	    "reboot: one exchange, its REQUEST at once on the edge, ciaddr 0, "
	    "option 50 the lease, no 54, a new xid");
	CHECK(L.dels == 0 && L.lost == 0 && count(NULL, t) == 0,
	    "reboot: the address never off dc0, never unbound, no DISCOVER");
	CHECK(L.nd.bound && L.nd.lease.dns[0] == dns && L.nd.pid == pid,
	    "reboot: the ACK taken in place (a new name server), the same "
	    "engine");
	leg_down();
	return (0);
}

/*
 * reboot twice: a second flap while REBOOTING goes again at once on its
 * LINK_UP, a new xid -- the REQUEST decided on the second read, never
 * the first's retry.
 */
static int
leg_twice(void)
{
	const struct seen	*a, *b;
	long long		 t, e;

	if (leg_up("rebootsilent", 3600) != 0)
		return (leg_skip("twice"));
	if (!bound())
		return (leg_fail("twice"));
	t = e2e_ms();
	if (flap(300) != 0 || edge_wait(SANE_MS) == 0 ||
	    (a = first_by("reboot", t, e2e_ms() + SANE_MS)) == NULL)
		return (leg_fail("twice"));
	if (flap(300) != 0 || (e = edge_wait(SANE_MS)) == 0)
		return (leg_fail("twice"));
	b = first_link("reboot", a->ms + 1, a->link, e2e_ms() + SANE_MS);
	CHECK(b != NULL && b->xid != a->xid && at_once(b) &&
	    b->ms - e <= SANE_MS,
	    "twice: an edge while REBOOTING: a REQUEST at once on it, a new "
	    "xid");
	leg_down();
	return (0);
}

/*
 * rebootnak: NAK; unbound between the leases; a DISCOVER planned at the
 * NAK's arrival; .60.
 */
static int
leg_nak(void)
{
	const struct seen	*r, *d;
	long long		 t, by;
	int			 nr;

	if (leg_up("rebootnak", 3600) != 0)
		return (leg_skip("nak"));
	if (!bound())
		return (leg_fail("nak"));
	t = e2e_ms();
	if (flap(300) != 0)
		return (leg_skip("nak"));
	r = first_by("reboot", t, e2e_ms() + SANE_MS);
	d = r != NULL ? first_by(NULL, r->ms, e2e_ms() + SANE_MS) : NULL;
	for (by = e2e_ms() + SANE_MS;
	    strcmp(bound_addr(), "10.9.0.60") != 0 && e2e_ms() <= by; )
		(void)pump(50, NULL);
	CHECK(r != NULL && d != NULL && d->traced &&
	    one_exchange(t, d->rx, &nr) && d->plan == d->rx && d->rx >= r->at,
	    "nak: one reboot exchange, NAKed; a DISCOVER planned at the NAK");
	CHECK(L.lost == 1 && L.dels >= 1 &&
	    strcmp(bound_addr(), "10.9.0.60") == 0,
	    "nak: the lease lost between, then the new one");
	leg_down();
	return (0);
}

/* rebootsilent: TRIES reboot REQUESTs, then a DISCOVER; the lease kept. */
static int
leg_silent(void)
{
	const struct seen	*d;
	long long		 t, e, by;
	uint32_t		 dns;

	if (leg_up("rebootsilent", 3600) != 0)
		return (leg_skip("silent"));
	if (!bound())
		return (leg_fail("silent"));
	t = e2e_ms();
	if (flap(300) != 0)
		return (leg_skip("silent"));
	if ((e = edge_wait(SANE_MS)) == 0)
		return (leg_fail("silent"));
	d = first_by(NULL, e, e + REBOOT_WAITS + SANE_MS);
	(void)inet_pton(AF_INET, "10.9.0.54", &dns);
	for (by = e2e_ms() + SANE_MS; d != NULL && L.nd.lease.dns[0] != dns &&
	    e2e_ms() <= by; )
		(void)pump(50, NULL);
	CHECK(d != NULL && count("reboot", t) == NET_DHCP_REBOOT_TRIES &&
	    first("reboot", d->ms) == NULL,
	    "silent: NET_DHCP_REBOOT_TRIES reboot REQUESTs, then a DISCOVER");
	CHECK(L.dels == 0 && L.lost == 0 &&
	    strcmp(bound_addr(), LEASE_ADDR) == 0 && L.nd.lease.dns[0] == dns,
	    "silent: the address kept, bound again (the server's new name "
	    "server)");
	leg_down();
	return (0);
}

/*
 * dark: after a silent reboot, an edge in SELECTING with the address
 * held asks for it again -- a reboot REQUEST at once on it, and no
 * DISCOVER until its tries are spent, by the engine's clock.
 */
static int
leg_dark(void)
{
	const struct seen	*r, *d;
	long long		 e, lk;
	int			 n;

	if (leg_up("expiry", 3600) != 0)
		return (leg_skip("dark"));
	if (!bound())
		return (leg_fail("dark"));
	if (flap(300) != 0)
		return (leg_skip("dark"));
	if ((e = edge_wait(SANE_MS)) == 0 ||
	    first_by(NULL, e, e + REBOOT_WAITS + SANE_MS) == NULL)
		return (leg_fail("dark"));
	if (flap(300) != 0 || (e = edge_wait(SANE_MS)) == 0)
		return (leg_fail("dark"));
	lk = link_before(e);
	r = first_link("reboot", 0, lk, e2e_ms() + SANE_MS);
	d = first_link(NULL, 0, lk, e2e_ms() + REBOOT_WAITS + SANE_MS);
	n = r != NULL && d != NULL ? count("reboot", r->ms) -
	    count("reboot", d->ms) : -1;
	CHECK(at_once(r) && d != NULL && d->traced &&
	    n == NET_DHCP_REBOOT_TRIES &&
	    d->at - r->at >= NET_DHCP_REBOOT_TRIES * (MIN_MS - JIT_MS) &&
	    L.dels == 0,
	    "dark: SELECTING with the address held: a reboot REQUEST at once, "
	    "no DISCOVER until its tries are spent");
	leg_down();
	return (0);
}

/*
 * long: no server at all after the flap, for a minute and more: the
 * address held -- the engine with one never gives up for lack of a
 * server, only at a NAK, a new lease or expiry.
 */
static int
leg_long(void)
{
	long long	t;

	if (leg_up("expiry", 3600) != 0)
		return (leg_skip("long"));
	if (!bound())
		return (leg_fail("long"));
	t = e2e_ms();
	if (flap(300) != 0)
		return (leg_skip("long"));
	(void)pump(NET_DHCP_REBOOT_TRIES * MIN_MS + 65000, NULL);
	CHECK(L.dels == 0 && L.lost == 0 && L.nd.bound && !L.dead &&
	    count(NULL, t) >= 2,
	    "long: no server for a minute: the address held, the "
	    "engine on");
	leg_down();
	return (0);
}

/*
 * The longest the engine plans between two DISCOVERs, on its clock: the
 * backoff's cap, 8 s (RFC 2131 4.1's doubling, capped low), and the
 * jitter.
 */
#define GAP_MS		(NET_DHCP_BACKOFF_MAX * 1000 + JIT_MS)

/* The lease's time since ms: printed, for the before and after. */
static long long
took(const char *what, long long ms)
{
	long long	d = L.nd.bound ? L.bound_ms - ms : -1;

	fprintf(stderr, "  time: %s: %lld ms\n", what, d);
	return (d);
}

/* The first edge net_dhcp_link said at or after ms: its time, or 0. */
static long long
edge_after(long long ms)
{
	int	i;

	for (i = 0; i < L.nedge; i++)
		if (L.edge[i] >= ms)
			return (L.edge[i]);
	return (0);
}

/*
 * carrier: dc0 up with no carrier (ds0 down), its carrier CARRIER_MS
 * later: the first DISCOVER goes at that edge, planned at its LINK_UP,
 * not before it into a link that drops it, not at a backoff (the third,
 * 12 s from the start, before).
 */
#define CARRIER_MS	5000
static int
leg_carrier(void)
{
	const struct seen	*x;
	long long		 c, e, d;

	if (leg_upx("ok", 3600, 0, 1) != 0)
		return (leg_skip("carrier"));
	(void)pump(CARRIER_MS, NULL);
	c = e2e_ms();
	if (ds0(1) != 0)
		return (leg_skip("carrier"));
	if (pump(2 * SANE_MS, is_bound))
		L.bound_ms = e2e_ms();
	(void)took("carrier late, carrier to lease", c);
	e = edge_after(c);
	x = first(NULL, 0);
	d = x != NULL && e != 0 ? x->ms - e : -1;
	fprintf(stderr, "  time: carrier late, edge to DISCOVER: %lld ms\n",
	    d);
	CHECK(e != 0 && at_once(x) && d >= 0 && d <= SANE_MS && L.nd.bound,
	    "carrier: no carrier at the start: the first DISCOVER at its "
	    "edge's LINK_UP, a lease");
	leg_down();
	return (0);
}

/*
 * stp: the server quiet its first quiet seconds, as a switch port that
 * forwards nothing until spanning tree lets it (about 30 s), or one
 * down longer; PID 1 starts an engine again 5 s after one ends, as
 * net_watch does (GUEST_DHCP_RETRY_MS).  One engine throughout, each
 * DISCOVER planned at most GAP_MS after the one before, on its clock;
 * the first after the quiet's end is the one answered -- its select
 * REQUEST, same xid, planned at the OFFER's arrival -- and the lease.
 */
static int
leg_stp(int quiet)
{
	char		 name[96];
	long long	 f, again = 0, gap = 0, end;
	int		 i, ends = 0, untraced = 0;
	const struct seen *p = NULL, *x, *r;

	if (leg_upx("ok", 3600, quiet, 0) != 0)
		return (leg_skip("stp"));
	end = L.quiet_ms + 30000;
	while (!L.nd.bound && e2e_ms() < end) {
		(void)pump(100, is_bound);
		if (L.dead && L.nd.fd != -1) {
			net_dhcp_stop(&L.nd);
			ends++;
			again = e2e_ms() + 5000;
		}
		if (L.nd.fd == -1 && e2e_ms() >= again) {
			if (net_dhcp_start(&L.nd, "dc0", 0) != 0)
				break;
			L.dead = 0;
		}
	}
	if (L.nd.bound)
		L.bound_ms = e2e_ms();
	for (i = 0; i < L.nlog; i++) {
		if (!L.log[i].disc)
			continue;
		untraced += !L.log[i].traced;
		if (p != NULL && L.log[i].plan - p->at > gap)
			gap = L.log[i].plan - p->at;
		p = &L.log[i];
	}
	(void)snprintf(name, sizeof(name), "quiet %d s, answer to lease",
	    quiet);
	(void)took(name, L.quiet_ms);
	x = first(NULL, L.quiet_ms);
	f = x != NULL ? x->ms - L.quiet_ms : -1;
	r = x != NULL ? first("select", x->ms) : NULL;
	fprintf(stderr, "  time: quiet %d s, answer to DISCOVER: %lld ms\n",
	    quiet, f);
	(void)snprintf(name, sizeof(name), "stp %d s: the first DISCOVER "
	    "after the quiet answered, its REQUEST at the OFFER; the lease",
	    quiet);
	CHECK(f >= 0 && f <= GAP_MS + SANE_MS && r != NULL &&
	    r->xid == x->xid && r->traced && r->plan == r->rx &&
	    L.nd.bound, name);
	(void)snprintf(name, sizeof(name), "stp %d s: one engine, its "
	    "DISCOVERs planned at most GAP_MS apart", quiet);
	CHECK(ends == 0 && untraced == 0 && gap <= GAP_MS, name);
	leg_down();
	return (0);
}

/* rebootforeign: an ACK for another address ignored; then SELECTING. */
static int
leg_foreign(void)
{
	long long	t, e;

	if (leg_up("rebootforeign", 3600) != 0)
		return (leg_skip("foreign"));
	if (!bound())
		return (leg_fail("foreign"));
	t = e2e_ms();
	if (flap(300) != 0)
		return (leg_skip("foreign"));
	if ((e = edge_wait(SANE_MS)) == 0)
		return (leg_fail("foreign"));
	(void)first_by(NULL, e, e + REBOOT_WAITS + SANE_MS);
	CHECK(count("reboot", t) == NET_DHCP_REBOOT_TRIES &&
	    count(NULL, t) >= 1 && L.dels == 0 && L.lost == 0 &&
	    strcmp(bound_addr(), LEASE_ADDR) == 0,
	    "foreign: an ACK for 10.9.0.70 ignored, then SELECTING, the lease "
	    "kept");
	leg_down();
	return (0);
}

/*
 * expiry: a 16 s lease (T1 8 s, T2 14 s), the server silent after it; the
 * flap at the bind + 2 s: the reboot sends, then SELECTING with the
 * address held -- a DISCOVER before it goes -- and the address off at
 * expiry, not before: the first DISCOVER after it is planned no sooner
 * than the ACK's arrival (which the reboot REQUEST names) and 16 s, by
 * the engine's clock; off within SANE_MS of it by the wall.
 */
static int
leg_expiry(void)
{
	const struct seen	*d, *rb, *dl;
	long long		 b, x;

	if (leg_up("expiry", 16) != 0)
		return (leg_skip("expiry"));
	if (!bound())
		return (leg_fail("expiry"));
	b = L.bound_ms;
	x = b + 16000;
	(void)pump((int)(b + 2000 - e2e_ms()), NULL);
	if (flap(300) != 0)
		return (leg_skip("expiry"));
	while (L.dels == 0 && e2e_ms() <= x + SANE_MS)
		(void)pump(50, NULL);
	d = first(NULL, b);
	rb = first("reboot", b);
	dl = L.del_ms != 0 ? first_by(NULL, L.del_ms, e2e_ms() + SANE_MS) :
	    NULL;
	CHECK(count("reboot", b) == NET_DHCP_REBOOT_TRIES && d != NULL &&
	    L.del_ms != 0 && d->ms < L.del_ms,
	    "expiry: the reboot sends, then SELECTING with the address held");
	CHECK(rb != NULL && rb->traced && dl != NULL && dl->traced &&
	    dl->plan >= rb->rx + 16000 && L.dels >= 1 &&
	    L.del_ms <= x + SANE_MS && !L.nd.bound && L.lost == 1,
	    "expiry: the address off at expiry, not before, by the engine's "
	    "clock");
	leg_down();
	return (0);
}

/* renew, rebind: an edge after a renewal, then a rebind: one reboot. */
static int
leg_renew(const char *mode, int past_t2)
{
	const struct seen	*r, *rb;
	long long		 b, e;
	char			 name[96];
	int			 nr;

	if (leg_up(mode, 3600) != 0)
		return (leg_skip(mode));
	if (!bound())
		return (leg_fail(mode));
	b = L.bound_ms;
	r = NULL;
	while (e2e_ms() < b + 6000 + SANE_MS) {
		(void)pump(100, NULL);
		r = first("renew", past_t2 ? b + 2000 : b);
		if (r != NULL)
			break;
	}
	if (r == NULL || flap(200) != 0 || (e = edge_wait(SANE_MS)) == 0)
		return (leg_fail(mode));
	rb = first_by("reboot", e, e2e_ms() + SANE_MS);
	/* An ACK ends it: no retry, the soonest MIN - JIT after. */
	(void)pump(MIN_MS - JIT_MS, NULL);
	(void)snprintf(name, sizeof(name), "%s: an edge after a %s: one "
	    "reboot exchange, at once", mode, past_t2 ? "rebind" : "renewal");
	CHECK(one_exchange(e, -1, &nr) && at_once(rb), name);
	leg_down();
	return (0);
}

/*
 * selecting, soon: the server silent to DISCOVER; an edge read before D2
 * + MIN -- the next DISCOVER planned at D2 + MIN exactly (the flap's
 * floor, no jitter), a new xid; the one after MIN later, the jitter
 * either way.
 */
static int
leg_soon(void)
{
	const struct seen	*d2, *x, *y;

	if (leg_up("silentdisc", 3600) != 0)
		return (leg_skip("soon"));
	d2 = disc_wait(2, 3 * MIN_MS + SANE_MS);
	if (d2 == NULL || !d2->traced || flap(100) != 0 ||
	    edge_wait(SANE_MS) == 0)
		return (leg_fail("soon"));
	x = first_link(NULL, d2->ms + 1, d2->link, e2e_ms() + MIN_MS +
	    SANE_MS);
	/* The edge read too late for this leg: the box, not the engine. */
	if (x == NULL || x->link >= d2->at + MIN_MS)
		return (leg_fail("soon"));
	y = first_by(NULL, x->ms + 1, e2e_ms() + MIN_MS + JIT_MS + SANE_MS);
	CHECK(x->xid != d2->xid && x->plan == d2->at + MIN_MS,
	    "soon: the next DISCOVER planned at D2 + MIN, a new xid");
	CHECK(waited(y, x, MIN_MS),
	    "soon: the one after MIN later (the backoff reset)");
	leg_down();
	return (0);
}

/*
 * selecting, late: an edge read past D2 + MIN, before the backoff's next
 * DISCOVER could be due (D2 + MAX - JIT): a DISCOVER at once on it, a
 * new xid; the next MIN later, the jitter either way.
 */
static int
leg_late(void)
{
	const struct seen	*d2, *x, *y;

	if (leg_up("silentdisc", 3600) != 0)
		return (leg_skip("late"));
	d2 = disc_wait(2, 3 * MIN_MS + SANE_MS);
	if (d2 == NULL || !d2->traced)
		return (leg_fail("late"));
	(void)pump((int)(d2->ms + MIN_MS + 200 - e2e_ms()), NULL);
	if (flap(100) != 0 || edge_wait(SANE_MS) == 0)
		return (leg_fail("late"));
	x = first_link(NULL, d2->ms + 1, d2->link, e2e_ms() + SANE_MS);
	if (x == NULL || x->link < d2->at + MIN_MS ||
	    x->link >= d2->at + NET_DHCP_BACKOFF_MAX * 1000 - JIT_MS)
		return (leg_fail("late"));
	y = first_by(NULL, x->ms + 1, e2e_ms() + MIN_MS + JIT_MS + SANE_MS);
	CHECK(x->xid != d2->xid && at_once(x),
	    "late: a DISCOVER at once on the edge, a new xid");
	CHECK(waited(y, x, MIN_MS), "late: the next MIN later");
	leg_down();
	return (0);
}

/* requesting: the select REQUEST unanswered; an edge: a DISCOVER. */
static int
leg_requesting(void)
{
	const struct seen	*d, *x;

	if (leg_up("silentreq", 3600) != 0)
		return (leg_skip("requesting"));
	d = disc_wait(1, 2 * MIN_MS + SANE_MS);
	if (d == NULL || !d->traced ||
	    first_by("select", 0, e2e_ms() + SANE_MS) == NULL)
		return (leg_fail("requesting"));
	(void)pump((int)(d->ms + MIN_MS + 1000 - e2e_ms()), NULL);
	if (flap(100) != 0 || edge_wait(SANE_MS) == 0)
		return (leg_fail("requesting"));
	x = first_link(NULL, d->ms + 1, d->link, e2e_ms() + SANE_MS);
	CHECK(x != NULL && x->xid != d->xid && at_once(x),
	    "requesting: an edge: a DISCOVER at once on it, a new xid");
	leg_down();
	return (0);
}

/*
 * framing: a record the engine does not take ends it, exit 0 (the
 * monitor hung up), never a signal: two bytes, another byte, a zero
 * byte, and the socket closed.
 */
static int
leg_framing(void)
{
	static const struct {
		const char	*what;
		uint8_t		 b[2];
		size_t		 n;
		int		 fd;	/* with an fd */
	} rec[] = {
		{ "[1,1]", { 1, 1 }, 2, 0 },
		{ "[2]", { 2, 0 }, 1, 0 },
		{ "[0]", { 0, 0 }, 1, 0 },
		{ "[1] with an fd", { 1, 0 }, 1, 1 },
		{ "a close", { 0, 0 }, 0, 0 },
	};
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}		 cm;
	struct msghdr	 msg;
	struct iovec	 iov;
	char		 name[96];
	pid_t		 pid;
	size_t		 i;
	int		 st, n, fd;

	for (i = 0; i < sizeof(rec) / sizeof(rec[0]); i++) {
		if (leg_up("silentdisc", 3600) != 0)
			return (leg_skip("framing"));
		pid = L.nd.pid;
		memset(&msg, 0, sizeof(msg));
		iov.iov_base = (void *)rec[i].b;
		iov.iov_len = rec[i].n;
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		if (rec[i].fd && (fd = open("/dev/null", O_RDONLY)) != -1) {
			memset(&cm, 0, sizeof(cm));
			msg.msg_control = cm.b;
			msg.msg_controllen = sizeof(cm.b);
			cm.h.cmsg_level = SOL_SOCKET;
			cm.h.cmsg_type = SCM_RIGHTS;
			cm.h.cmsg_len = CMSG_LEN(sizeof(int));
			memcpy(CMSG_DATA(&cm.h), &fd, sizeof(fd));
			(void)sendmsg(L.nd.fd, &msg, MSG_NOSIGNAL);
			(void)close(fd);
		} else if (rec[i].n > 0)
			(void)sendmsg(L.nd.fd, &msg, MSG_NOSIGNAL);
		else {
			(void)close(L.nd.fd);
			L.nd.fd = -1;
		}
		st = 0;
		for (n = 0; n < 300 && waitpid(pid, &st, WNOHANG) != pid; n++)
			(void)poll(NULL, 0, 10);
		if (n < 300)
			L.nd.pid = -1;	/* reaped; else leg_down kills it */
		(void)snprintf(name, sizeof(name), "framing: %s: the engine "
		    "exits 0, no signal", rec[i].what);
		/* 0: ENGINE_EXIT_MONITOR, net_dhcp.c's "the monitor hung up" */
		CHECK(n < 300 && WIFEXITED(st) && WEXITSTATUS(st) == 0, name);
		leg_down();
	}
	return (0);
}

int
main(int argc, char *argv[])
{
	const char	*strict = getenv("FAIL_ON_SKIP");
	int		 skips = 0;

	net_dhcp_engine_main(argc, argv);	/* the engine: never back */
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (argc != 2 || geteuid() != 0 ||
	    (L.base = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC)) == -1) {
		fprintf(stderr, "  skip: not root, no dhcp_serve, or no "
		    "namespaces of its own\n");
		return (strict != NULL && strcmp(strict, "1") == 0);
	}
	L.serve = argv[1];
	L.srv = -1;
	skips += leg_boot();
	skips += leg_reboot();
	skips += leg_twice();
	skips += leg_nak();
	skips += leg_silent();
	skips += leg_dark();
	skips += leg_foreign();
	skips += leg_long();
	skips += leg_carrier();
	skips += leg_stp(30);
	skips += leg_stp(50);
	skips += leg_expiry();
	skips += leg_renew("renew", 0);
	skips += leg_renew("rebind", 1);
	skips += leg_soon();
	skips += leg_late();
	skips += leg_requesting();
	skips += leg_framing();
	fprintf(stderr, "--- %d/%d passed, %d skipped ---\n",
	    tests - failures, tests, skips);
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (failures != 0 || (skips == 0 && tests != PLAN));
}
