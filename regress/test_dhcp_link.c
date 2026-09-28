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

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define PLAN		28		/* the checks every leg makes */
#define MIN_MS		(NET_DHCP_BACKOFF_MIN * 1000)
#define LEASE_ADDR	"10.9.0.50"

/* One line of dhcp_serve's: a DISCOVER or a REQUEST it read. */
struct seen {
	long long	ms;
	int		disc;		/* a DISCOVER; else a REQUEST */
	char		cls[8];		/* select, renew, reboot */
	uint32_t	xid;
	char		ciaddr[16], req[16], sid[16];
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
} L;

static long long
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int
enter(int ns)
{
	return (setns(ns, CLONE_NEWNET));
}

/* A new netns, left again at once: its descriptor, or -1. */
static int
ns_new(void)
{
	int	fd = -1;

	if (unshare(CLONE_NEWNET) == 0)
		fd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	if (enter(L.base) != 0)
		return (-1);
	return (fd);
}

/* One rtnetlink message, in the netns entered, acked. */
static int
rtnl(struct nlbuf *b)
{
	int	fd, rv;

	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	rv = nl_talk(fd, b, 1);
	(void)close(fd);
	return (rv);
}

/* A veth, name here and peer in the netns peer_ns. */
static int
link_veth(const char *name, const char *peer, int peer_ns)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi;
	size_t			li, data, pi;
	void			*p;

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(&b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	nl_attr_str(&b, IFLA_IFNAME, name);
	li = nl_nest(&b, IFLA_LINKINFO);
	nl_attr_str(&b, IFLA_INFO_KIND, "veth");
	data = nl_nest(&b, IFLA_INFO_DATA);
	pi = nl_nest(&b, VETH_INFO_PEER);
	if ((p = nl_put(&b, sizeof(ifi))) != NULL)
		memcpy(p, &ifi, sizeof(ifi));
	nl_attr_str(&b, IFLA_IFNAME, peer);
	nl_attr(&b, IFLA_NET_NS_FD, &peer_ns, sizeof(peer_ns));
	nl_nest_end(&b, pi);
	nl_nest_end(&b, data);
	nl_nest_end(&b, li);
	nl_msg_end(&b);
	return (rtnl(&b));
}

/* The server's address on ds0, and ds0 up, in S. */
static int
server_link(void)
{
	struct nlbuf		b;
	struct ifaddrmsg	ifa;
	uint32_t		a;
	int			s, rv;

	memset(&b, 0, sizeof(b));
	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	ifa.ifa_prefixlen = 24;
	if ((ifa.ifa_index = if_nametoindex("ds0")) == 0)
		return (-1);
	(void)inet_pton(AF_INET, "10.9.0.1", &a);
	nl_msg(&b, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifa, sizeof(ifa));
	nl_attr(&b, IFA_LOCAL, &a, sizeof(a));
	nl_attr(&b, IFA_ADDRESS, &a, sizeof(a));
	nl_msg_end(&b);
	if (rtnl(&b) != 0)
		return (-1);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	rv = net_if_up(s, "ds0");
	(void)close(s);
	return (rv);
}

/* ds0 up (1) or down (0), from S; back in C after. */
static int
ds0(int up)
{
	struct ifreq	ifr;
	int		s, rv = -1;

	if (enter(L.ns_s) != 0)
		return (-1);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) != -1) {
		memset(&ifr, 0, sizeof(ifr));
		(void)strlcpy(ifr.ifr_name, "ds0", sizeof(ifr.ifr_name));
		if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
			if (up)
				ifr.ifr_flags |= IFF_UP;
			else
				ifr.ifr_flags &= ~IFF_UP;
			rv = ioctl(s, SIOCSIFFLAGS, &ifr);
		}
		(void)close(s);
	}
	if (enter(L.ns_c) != 0)
		return (-1);
	return (rv);
}

/* dhcp_serve's lines so far, the "seen" ones into the log. */
static void
serve_read(void)
{
	struct seen	*e;
	ssize_t		 n;
	char		*nl, *line;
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
				L.del_ms = mono_ms();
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
	long long	end = mono_ms() + ms, t;
	int		r;

	while (mono_ms() < end) {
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
		if ((t = mono_ms()) >= L.tick) {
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
	L.bound_ms = mono_ms();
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
 * after the start, as net_watch reads it.  0, or -1.
 */
static int
leg_up(const char *mode, int lease)
{
	struct sockaddr_nl	sa;
	char			l[16], secs[16];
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
	if ((L.ns_c = ns_new()) == -1 || (L.ns_s = ns_new()) == -1)
		return (-1);
	if (enter(L.ns_c) != 0 || link_veth("dc0", "ds0", L.ns_s) != 0 ||
	    enter(L.ns_s) != 0 || server_link() != 0 || enter(L.ns_c) != 0)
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
	if ((L.srv = fork()) == -1)
		return (-1);
	if (L.srv == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
		    enter(L.ns_s) != 0 || dup2(p[1], STDOUT_FILENO) == -1)
			_exit(127);
		execl(L.serve, "dhcp_serve", "ds0", mode, l, secs,
		    (char *)NULL);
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
	L.blen = 0;

	/* As net_watch: a read before the start, the start, a read after. */
	L.nedge += net_dhcp_link(&L.nd, net_dhcp_ups("dc0")) == 1;
	if (net_dhcp_start(&L.nd, "dc0", 0) != 0)
		return (-1);
	L.tick = mono_ms();
	return (0);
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
	(void)enter(L.base);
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
	long long	end = mono_ms() + ms;
	int		i, n;

	while (mono_ms() < end) {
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
 * xid in the first backoff, no reboot REQUEST.
 */
static int
leg_boot(void)
{
	uint32_t	xid;
	int		i, other = 0;

	if (leg_up("reboot", 3600) != 0)
		return (leg_skip("boot"));
	(void)pump(MIN_MS - 500, NULL);
	xid = first(NULL, 0) != NULL ? first(NULL, 0)->xid : 0;
	for (i = 0; i < L.nlog; i++)
		other += L.log[i].disc && L.log[i].xid != xid;
	CHECK(L.nedge == 0 && L.nd.ups != -1,
	    "boot: no edge through the start; the baseline after it");
	CHECK(xid != 0 && other == 0 && count("reboot", 0) == 0 &&
	    is_bound(),
	    "boot: one DISCOVER xid in the first backoff, no reboot REQUEST");
	leg_down();
	return (0);
}

/*
 * reboot: bound, a flap, one reboot REQUEST -- ciaddr 0, option 50 the
 * lease, no 54, a new xid -- ACKed with a new name server: the address
 * never off dc0, never unbound, no DISCOVER, the lease changed in place,
 * the same engine.
 */
static int
leg_reboot(void)
{
	const struct seen	*r;
	long long		 t, up;
	int			 n;
	pid_t			 pid;
	uint32_t		 dns;

	if (leg_up("reboot", 3600) != 0)
		return (leg_skip("reboot"));
	if (!bound())
		return (leg_fail("reboot"));
	pid = L.nd.pid;
	t = mono_ms();
	/* Down past a tick: the edge is the up, read after it, not the down. */
	if (flap(1500) != 0)
		return (leg_skip("reboot"));
	up = mono_ms();
	n = L.nedge;
	(void)pump(4000, NULL);
	r = first("reboot", t);
	(void)inet_pton(AF_INET, "10.9.0.54", &dns);
	CHECK(n == 0 && L.nedge == 1 && L.edge[0] >= up,
	    "reboot: one edge, at the up");
	CHECK(r != NULL && count("reboot", t) == 1 &&
	    strcmp(r->ciaddr, "none") == 0 && strcmp(r->req, LEASE_ADDR) == 0 &&
	    strcmp(r->sid, "none") == 0 && !xid_before(r->xid, t),
	    "reboot: one REQUEST, ciaddr 0, option 50 the lease, no 54, a new "
	    "xid");
	CHECK(L.dels == 0 && L.lost == 0 && count(NULL, t) == 0,
	    "reboot: the address never off dc0, never unbound, no DISCOVER");
	CHECK(L.nd.bound && L.nd.lease.dns[0] == dns && L.nd.pid == pid,
	    "reboot: the ACK taken in place (a new name server), the same "
	    "engine");
	leg_down();
	return (0);
}

/* reboot twice: a second flap while REBOOTING goes again, a new xid. */
static int
leg_twice(void)
{
	const struct seen	*a, *b;
	long long		 t, e;

	if (leg_up("rebootsilent", 3600) != 0)
		return (leg_skip("twice"));
	if (!bound())
		return (leg_fail("twice"));
	t = mono_ms();
	if (flap(300) != 0 || (e = edge_wait(2500)) == 0)
		return (leg_fail("twice"));
	(void)pump(500, NULL);
	if (flap(300) != 0 || (e = edge_wait(2500)) == 0)
		return (leg_fail("twice"));
	(void)pump(1000, NULL);
	a = first("reboot", t);
	b = a != NULL ? first("reboot", a->ms + 1) : NULL;
	CHECK(a != NULL && b != NULL && b->xid != a->xid &&
	    b->ms >= e && b->ms <= e + 1000,
	    "twice: an edge while REBOOTING: a REQUEST at once, a new xid");
	leg_down();
	return (0);
}

/* rebootnak: NAK; unbound between the leases; DISCOVER at once; .60. */
static int
leg_nak(void)
{
	const struct seen	*r, *d;
	long long		 t;

	if (leg_up("rebootnak", 3600) != 0)
		return (leg_skip("nak"));
	if (!bound())
		return (leg_fail("nak"));
	t = mono_ms();
	if (flap(300) != 0)
		return (leg_skip("nak"));
	(void)pump(6000, NULL);
	r = first("reboot", t);
	d = r != NULL ? first(NULL, r->ms) : NULL;
	CHECK(r != NULL && count("reboot", t) == 1 && d != NULL &&
	    d->ms - r->ms <= 1000,
	    "nak: one reboot REQUEST, NAKed; a DISCOVER within 1 s");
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
	long long		 t;
	uint32_t		 dns;

	if (leg_up("rebootsilent", 3600) != 0)
		return (leg_skip("silent"));
	if (!bound())
		return (leg_fail("silent"));
	t = mono_ms();
	if (flap(300) != 0)
		return (leg_skip("silent"));
	(void)pump(NET_DHCP_REBOOT_TRIES * MIN_MS + 4000, NULL);
	d = first(NULL, t);
	(void)inet_pton(AF_INET, "10.9.0.54", &dns);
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
 * held asks for it again -- a reboot REQUEST, no DISCOVER for 2 backoffs.
 */
static int
leg_dark(void)
{
	const struct seen	*d;
	long long		 t, e;
	int			 n;

	if (leg_up("expiry", 3600) != 0)
		return (leg_skip("dark"));
	if (!bound())
		return (leg_fail("dark"));
	t = mono_ms();
	if (flap(300) != 0)
		return (leg_skip("dark"));
	(void)pump(NET_DHCP_REBOOT_TRIES * MIN_MS + 2000, NULL);
	if ((d = first(NULL, t)) == NULL)
		return (leg_fail("dark"));
	if (flap(300) != 0 || (e = edge_wait(2500)) == 0)
		return (leg_fail("dark"));
	(void)pump(MIN_MS - 500, NULL);
	n = count("reboot", e);
	(void)pump(MIN_MS, NULL);
	CHECK(n == 1 && first("reboot", e)->ms <= e + 1000 &&
	    count(NULL, e) == 0 && L.dels == 0,
	    "dark: SELECTING with the address held: a reboot REQUEST at once, "
	    "no DISCOVER");
	leg_down();
	return (0);
}

/*
 * long: no server at all after the flap, past NET_DHCP_SELECT_MAX: the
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
	t = mono_ms();
	if (flap(300) != 0)
		return (leg_skip("long"));
	(void)pump(NET_DHCP_REBOOT_TRIES * MIN_MS +
	    NET_DHCP_SELECT_MAX * 1000 + 5000, NULL);
	CHECK(L.dels == 0 && L.lost == 0 && L.nd.bound && !L.dead &&
	    count(NULL, t) >= 2,
	    "long: no server past NET_DHCP_SELECT_MAX: the address held, the "
	    "engine on");
	leg_down();
	return (0);
}

/* rebootforeign: an ACK for another address ignored; then SELECTING. */
static int
leg_foreign(void)
{
	long long	t;

	if (leg_up("rebootforeign", 3600) != 0)
		return (leg_skip("foreign"));
	if (!bound())
		return (leg_fail("foreign"));
	t = mono_ms();
	if (flap(300) != 0)
		return (leg_skip("foreign"));
	(void)pump(NET_DHCP_REBOOT_TRIES * MIN_MS + 3000, NULL);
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
 * address held -- a DISCOVER before it goes -- and the address off by
 * expiry + 0.5 s, no later.
 */
static int
leg_expiry(void)
{
	const struct seen	*d;
	long long		 b, x;

	if (leg_up("expiry", 16) != 0)
		return (leg_skip("expiry"));
	if (!bound())
		return (leg_fail("expiry"));
	b = L.bound_ms;
	x = b + 16000;
	(void)pump((int)(b + 2000 - mono_ms()), NULL);
	if (flap(300) != 0)
		return (leg_skip("expiry"));
	(void)pump((int)(x + 500 - mono_ms()), NULL);
	d = first(NULL, b);
	CHECK(count("reboot", b) == NET_DHCP_REBOOT_TRIES && d != NULL &&
	    L.del_ms != 0 && d->ms < L.del_ms,
	    "expiry: the reboot sends, then SELECTING with the address held");
	CHECK(L.dels >= 1 && L.del_ms <= x + 500 && !L.nd.bound && L.lost == 1,
	    "expiry: the address off dc0 by expiry + 0.5 s");
	leg_down();
	return (0);
}

/* renew, rebind: an edge after a renewal, then a rebind: one reboot. */
static int
leg_renew(const char *mode, int past_t2)
{
	const struct seen	*r;
	long long		 b, e;
	char			 name[96];

	if (leg_up(mode, 3600) != 0)
		return (leg_skip(mode));
	if (!bound())
		return (leg_fail(mode));
	b = L.bound_ms;
	r = NULL;
	while (mono_ms() < b + 6000) {
		(void)pump(100, NULL);
		r = first("renew", past_t2 ? b + 2000 : b);
		if (r != NULL)
			break;
	}
	if (r == NULL || flap(200) != 0 || (e = edge_wait(2500)) == 0)
		return (leg_fail(mode));
	(void)pump(1500, NULL);
	(void)snprintf(name, sizeof(name), "%s: an edge after a %s: one "
	    "reboot REQUEST at once", mode, past_t2 ? "rebind" : "renewal");
	CHECK(count("reboot", e) == 1 && first("reboot", e)->ms <= e + 1000,
	    name);
	leg_down();
	return (0);
}

/*
 * selecting, soon: the server silent to DISCOVER; an edge just after D2
 * -- the next DISCOVER at D2 + MIN, a new xid, the one after MIN later.
 */
static int
leg_soon(void)
{
	const struct seen	*d2, *x, *y;
	long long		 e;

	if (leg_up("silentdisc", 3600) != 0)
		return (leg_skip("soon"));
	d2 = disc_wait(2, 3 * MIN_MS);
	if (d2 == NULL || flap(100) != 0 || (e = edge_wait(1500)) == 0 ||
	    e > d2->ms + 2000)
		return (leg_fail("soon"));
	(void)pump(2 * MIN_MS + 1000, NULL);
	x = first(NULL, d2->ms + 1);
	y = x != NULL ? first(NULL, x->ms + 1) : NULL;
	CHECK(x != NULL && x->xid != d2->xid &&
	    x->ms >= d2->ms + MIN_MS - 1000 && x->ms <= d2->ms + MIN_MS + 1000,
	    "soon: the next DISCOVER at D2 + MIN, a new xid");
	CHECK(y != NULL && y->ms - x->ms >= MIN_MS - 1000 &&
	    y->ms - x->ms <= MIN_MS + 1000,
	    "soon: the one after MIN later (the backoff reset)");
	leg_down();
	return (0);
}

/* selecting, late: an edge at D2 + MIN + 1 s: a DISCOVER at once. */
static int
leg_late(void)
{
	const struct seen	*d2, *x, *y;
	long long		 e;

	if (leg_up("silentdisc", 3600) != 0)
		return (leg_skip("late"));
	d2 = disc_wait(2, 3 * MIN_MS);
	if (d2 == NULL)
		return (leg_fail("late"));
	(void)pump((int)(d2->ms + MIN_MS + 200 - mono_ms()), NULL);
	if (flap(100) != 0 || (e = edge_wait(1500)) == 0 ||
	    e > d2->ms + 2 * MIN_MS - 1000)
		return (leg_fail("late"));
	(void)pump(MIN_MS + 1500, NULL);
	x = first(NULL, e);
	y = x != NULL ? first(NULL, x->ms + 1) : NULL;
	CHECK(x != NULL && x->xid != d2->xid && x->ms <= e + 1000,
	    "late: a DISCOVER within 1 s of the edge, a new xid");
	CHECK(y != NULL && y->ms - x->ms >= MIN_MS - 1000 &&
	    y->ms - x->ms <= MIN_MS + 1000,
	    "late: the next MIN later");
	leg_down();
	return (0);
}

/* requesting: the select REQUEST unanswered; an edge: a DISCOVER. */
static int
leg_requesting(void)
{
	const struct seen	*d, *x;
	long long		 e;

	if (leg_up("silentreq", 3600) != 0)
		return (leg_skip("requesting"));
	d = disc_wait(1, 2 * MIN_MS);
	(void)pump(500, NULL);
	if (d == NULL || count("select", 0) < 1)
		return (leg_fail("requesting"));
	(void)pump((int)(d->ms + MIN_MS + 1000 - mono_ms()), NULL);
	if (flap(100) != 0 || (e = edge_wait(1500)) == 0)
		return (leg_fail("requesting"));
	(void)pump(1500, NULL);
	x = first(NULL, e);
	CHECK(x != NULL && x->xid != d->xid && x->ms <= e + 1000,
	    "requesting: an edge: a DISCOVER within 1 s, a new xid");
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
