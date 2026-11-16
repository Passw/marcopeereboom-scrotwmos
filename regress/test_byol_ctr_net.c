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
 * test_byol_ctr_net -- a byol container's network, in packets: the
 * routed /30 on a veth, the NAT and the reach, as a byol monitor makes
 * them (session_net_open, session_launch, net_veth_close).  This box's
 * netns is the host: an internet I past up0 and a LAN L on lan0, each a
 * netns of its own.  Three containers, one a reach: full, guest and lan.
 * Each has eth0 at its plan's .2, the default route via its .1 and its
 * gateway as its resolver; reaches I and L as its reach says,
 * masqueraded to the host's address on that link; and never another
 * client or another client's gateway; a source forged from its eth0 is
 * dropped.  The host end has strict reverse path and no IPv6.  A stale
 * pair of a veth's names, both ends here, is replaced, a live one refused;
 * a peer paired with a link of the host end's index in another netns is
 * refused after its move.  At the end each veth goes.
 *
 * Each negative row stands beside a positive one of the same path, and
 * its receiver is open before anything is sent to it; a receiver or a
 * sender that failed is a failure, never a drop.  I and L are anonymous,
 * held by their descriptors; the containers' netns are theirs.
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* setns */

#include "lib/libsession/net_tap.h"
#include "lib/libsession/session.h"

#include "e2e.h"
#include "net_world.h"	/* A4, ADDR_I, UP0 */
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLAN		37
#define NCTR		3

#define WAN		A4(192, 0, 2, 1)	/* past I: no subnet of ours */
#define LAN0		A4(192, 168, 77, 254)	/* the host, to L */
#define ADDR_L		A4(192, 168, 77, 1)

static struct ctr {
	const char	*name;
	int		 reach;
	uid_t		 uid;
	struct net_tap	 nt;
	pid_t		 pid;
	int		 ns;
} ctr[NCTR] = {
	{ "bcnfull", SESSION_REACH_FULL, SESSION_UID_FLOOR + 101, {0}, -1, -1 },
	{ "bcnguest", SESSION_REACH_GUEST, SESSION_UID_FLOOR + 102, {0}, -1,
	    -1 },
	{ "bcnlan", SESSION_REACH_LAN, SESSION_UID_FLOOR + 103, {0}, -1, -1 },
};

static int		ns_i = -1, ns_l = -1;
static uint16_t		port = 5000;

static void
home(void)
{
	(void)e2e_ns_enter(e2e_ns_base());
}

/* I past up0, L on lan0, the host's default route via I: 0, or -1. */
static int
wire(void)
{
	int	rv = -1;

	if ((ns_i = e2e_ns_new()) == -1 || (ns_l = e2e_ns_new()) == -1 ||
	    e2e_veth("up0", NULL, "iI", ns_i) != 0 ||
	    e2e_veth("lan0", NULL, "iL", ns_l) != 0 ||
	    e2e_addr_up("up0", UP0, 24) != 0 ||
	    e2e_addr_up("lan0", LAN0, 24) != 0 ||
	    e2e_link_set("lo", 1) != 0 || e2e_route(0, 0, ADDR_I, 1) != 0)
		return (-1);
	if (e2e_ns_enter(ns_i) == 0 && e2e_addr_up("iI", ADDR_I, 24) == 0 &&
	    e2e_addr_add("iI", WAN, 24) == 0 && e2e_ns_enter(ns_l) == 0 &&
	    e2e_addr_up("iL", ADDR_L, 24) == 0)
		rv = 0;
	home();
	return (rv);
}

/* name's IPv4 address, in the netns entered: host order, or 0. */
static uint32_t
if_addr(const char *name)
{
	struct ifreq	ifr;
	uint32_t	a = 0;
	int		s;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (0);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	if (ioctl(s, SIOCGIFADDR, &ifr) == 0)
		a = ntohl(((struct sockaddr_in *)&ifr.ifr_addr)->
		    sin_addr.s_addr);
	(void)close(s);
	return (a);
}

/* The default route's device and gateway, in the netns entered: 0, -1. */
static int
default_route(char *dev, size_t len, uint32_t *gw)
{
	FILE		*fp;
	char		 line[256], d[IFNAMSIZ];
	unsigned int	 dst, g;
	int		 rv = -1;

	if ((fp = fopen("/proc/self/net/route", "re")) == NULL)
		return (-1);
	while (rv == -1 && fgets(line, sizeof(line), fp) != NULL)
		if (sscanf(line, "%15s %x %x", d, &dst, &g) == 3 && dst == 0) {
			(void)strlcpy(dev, d, len);
			*gw = ntohl(g);
			rv = 0;
		}
	(void)fclose(fp);
	return (rv);
}

/*
 * The first line of /etc/resolv.conf as the mount namespace of pid sees
 * it, read by a child that enters it: 0, or -1.
 */
static int
resolver(pid_t pid, char *line, size_t len)
{
	char	path[64];
	pid_t	c;
	ssize_t	n;
	int	p[2], st;
	FILE	*fp;

	if (pipe2(p, O_CLOEXEC) != 0)
		return (-1);
	if ((c = fork()) == -1) {
		(void)close(p[0]);
		(void)close(p[1]);
		return (-1);
	}
	if (c == 0) {
		(void)snprintf(path, sizeof(path), "/proc/%d/ns/mnt", (int)pid);
		if ((st = open(path, O_RDONLY | O_CLOEXEC)) == -1 ||
		    setns(st, CLONE_NEWNS) != 0 ||
		    (fp = fopen("/etc/resolv.conf", "re")) == NULL ||
		    fgets(line, (int)len, fp) == NULL)
			_exit(1);
		_exit(write(p[1], line, strlen(line)) > 0 ? 0 : 1);
	}
	(void)close(p[1]);
	n = read(p[0], line, len - 1);
	(void)close(p[0]);
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0 || n <= 0)
		return (-1);
	line[n] = '\0';
	line[strcspn(line, "\n")] = '\0';
	return (0);
}

/*
 * A byol container's config, name of uid with reach, as the monitor
 * makes it: its nat, its gateway its resolver, a sleep its PID 1.
 */
static void
ctr_cfg(struct session_config *cfg, const char *name, uid_t uid, int reach)
{
	static const char *const	argv[] = { "/bin/sleep", "60", NULL };

	memset(cfg, 0, sizeof(*cfg));
	cfg->name = name;
	cfg->rootfs = "/";
	cfg->kind = SESSION_KIND_CONTAINER;
	cfg->daemon_path = argv[0];
	cfg->argv = argv;
	cfg->net = SESSION_NET_NAT;
	cfg->reach = reach;
	cfg->session_uid = cfg->run_uid = cfg->run_gid = uid;
	cfg->net_gw_dns = 1;
}

/*
 * The sleep of the launch pid: its relay's descendant, under PID 1, the
 * reaper (session_launch, reaper_exec).  Its pid, or 0.
 */
static pid_t
ctr_app(pid_t pid)
{
	pid_t	d[16], p[16];
	char	comm[32];
	int	n, i;

	if ((n = e2e_descendants(pid, d, p, 16)) <= 0)
		return (0);
	for (i = 0; i < n; i++)
		if (e2e_comm(d[i], comm, sizeof(comm)) == 0 &&
		    strcmp(comm, "sleep") == 0)
			return (d[i]);
	return (0);
}

/*
 * Container c launched as a byol monitor launches it: its nat, then the
 * launch; ready once its app is the sleep it execs, whose netns is then
 * held.  0, or -1 with the step that failed said.
 */
static int
launch(struct ctr *c)
{
	struct session_config	cfg;
	char			errbuf[256], path[64];
	pid_t			app = 0;
	int			i;

	ctr_cfg(&cfg, c->name, c->uid, c->reach);
	if (net_tap_plan(c->uid, &c->nt) != 0) {
		tally_detail("%s: no plan for uid %u", c->name,
		    (unsigned)c->uid);
		return (-1);
	}
	(void)session_cleanup(c->name);
	if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		tally_detail("%s: net open: %s", c->name, errbuf);
		return (-1);
	}
	if ((c->pid = session_launch(&cfg)) <= 0) {
		tally_detail("%s: session_launch failed", c->name);
		return (-1);
	}
	for (i = 0; i < 1000 && (app = ctr_app(c->pid)) == 0; i++)
		(void)poll(NULL, 0, 10);
	if (app == 0) {
		tally_detail("%s: no sleep under pid %d in 10 s", c->name,
		    (int)c->pid);
		return (-1);
	}
	(void)snprintf(path, sizeof(path), "/proc/%d/ns/net", (int)app);
	if ((c->ns = open(path, O_RDONLY | O_CLOEXEC)) == -1) {
		tally_detail("%s: %s: %s", c->name, path, strerror(errno));
		return (-1);
	}
	return (0);
}

/*
 * A datagram from the netns ns to dst, a receiver bound to raddr in rns:
 * 1 it arrived within 1 s, its source in *from; 0 not; -1 the receiver
 * or the sender failed.  Its source src, forged on a raw socket; 0 the
 * kernel's pick.  A fresh port a row, so no conntrack entry of another
 * row is reused.
 */
static int
arrives(int ns, uint32_t src, uint32_t dst, int rns, uint32_t raddr,
    uint32_t *from)
{
	struct sockaddr_in	sin;
	socklen_t		sl = sizeof(sin);
	char			b;
	int			fd = -1, sent = -1, r;

	port++;
	if (e2e_ns_enter(rns) == 0 &&
	    (fd = e2e_udp_bound(raddr, port)) != -1 && e2e_ns_enter(ns) == 0)
		sent = src != 0 ? e2e_forged(src, port, dst, port, 1) :
		    e2e_udp_send(dst, port, 0);
	home();
	if (fd == -1 || sent != 0) {
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	r = e2e_readable(fd, 1000);
	if (r == 1 && recvfrom(fd, &b, 1, 0, (struct sockaddr *)&sin,
	    &sl) >= 0)
		*from = ntohl(sin.sin_addr.s_addr);
	else if (r == 1)
		r = -1;
	(void)close(fd);
	return (r);
}

/* A sysctl of link name, in the netns entered: its first byte, or 0. */
static char
if_conf(const char *dir, const char *name, const char *leaf)
{
	char	path[128], v = 0;
	int	fd;

	(void)snprintf(path, sizeof(path), "/proc/sys/net/%s/conf/%s/%s", dir,
	    name, leaf);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) != -1) {
		if (read(fd, &v, 1) != 1)
			v = 0;
		(void)close(fd);
	}
	return (v);
}

/*
 * Container c as it runs: the host's end, strict reverse path and no
 * IPv6 on it; its eth0; its resolver.
 */
static void
seen(struct ctr *c)
{
	char		peer[IFNAMSIZ], dev[IFNAMSIZ], want[64], line[128];
	uint32_t	a = 0, gw = 0;
	int		ok;

	ok = net_veth_peer(&c->nt, peer, sizeof(peer)) == 0 &&
	    if_addr(c->nt.ifname) == c->nt.host_addr &&
	    !e2e_link_exists(peer);
	tally_check(ok, "%s: %s holds the gateway here; its peer gone from "
	    "here", c->name, c->nt.ifname);
	tally_check(if_conf("ipv4", c->nt.ifname, "rp_filter") == '1' &&
	    if_conf("ipv6", c->nt.ifname, "disable_ipv6") == '1',
	    "%s: %s: rp_filter 1, disable_ipv6 1", c->name, c->nt.ifname);
	ok = 0;
	if (e2e_ns_enter(c->ns) == 0) {
		a = if_addr("eth0");
		ok = default_route(dev, sizeof(dev), &gw) == 0 &&
		    strcmp(dev, "eth0") == 0;
	}
	home();
	tally_check(ok && a == c->nt.guest_addr && gw == c->nt.host_addr,
	    "%s: eth0 its plan's .2, the default route via its .1", c->name);
	(void)snprintf(want, sizeof(want), "nameserver %u.%u.%u.%u",
	    c->nt.host_addr >> 24 & 0xff, c->nt.host_addr >> 16 & 0xff,
	    c->nt.host_addr >> 8 & 0xff, c->nt.host_addr & 0xff);
	ok = resolver(c->pid, line, sizeof(line)) == 0 &&
	    strcmp(line, want) == 0;
	tally_check(ok, "%s: its resolver its gateway", c->name);
}

/* Container c's reach: I and L as it says, masqueraded; no client. */
static void
reach(struct ctr *c, struct ctr *o)
{
	uint32_t	from = 0;
	int		wan, lan, r;

	wan = c->reach != SESSION_REACH_LAN;
	lan = c->reach != SESSION_REACH_GUEST;
	r = arrives(c->ns, 0, WAN, ns_i, WAN, &from);
	tally_check(r == wan && (!wan || from == UP0), "%s: the internet %s",
	    c->name, wan ? "reached, from up0's address" : "not reached");
	r = arrives(c->ns, 0, ADDR_L, ns_l, ADDR_L, &from);
	tally_check(r == lan && (!lan || from == LAN0), "%s: the LAN %s",
	    c->name, lan ? "reached, from lan0's address" : "not reached");
	r = arrives(c->ns, 0, o->nt.guest_addr, o->ns, o->nt.guest_addr,
	    &from);
	tally_check(r == 0, "%s: %s not reached", c->name, o->name);
	r = arrives(c->ns, 0, o->nt.host_addr, e2e_ns_base(), o->nt.host_addr,
	    &from);
	tally_check(r == 0, "%s: %s's gateway, the host, not reached",
	    c->name, o->name);
}

/*
 * A source forged from c's eth0, to the internet it reaches: its own .2
 * passes, beside it another client's .2 is dropped.
 */
static void
spoof(struct ctr *c, struct ctr *o)
{
	uint32_t	from = 0;
	int		r;

	r = arrives(c->ns, c->nt.guest_addr, WAN, ns_i, WAN, &from);
	tally_check(r == 1 && from == UP0, "%s: its own .2 forged: reached, "
	    "masqueraded", c->name);
	r = arrives(c->ns, o->nt.guest_addr, WAN, ns_i, WAN, &from);
	tally_check(r == 0, "%s: %s's .2 forged from its eth0: dropped",
	    c->name, o->name);
}

/*
 * A stale pair of a veth's names, both ends here, never moved -- a
 * monitor killed between its open and its launch: replaced, the new
 * host end the gateway.  A pair whose peer is in another netns -- a live
 * session's -- refused, untouched.
 */
static void
stale(void)
{
	struct session_config	cfg;
	struct net_tap		nt;
	char			errbuf[256], peer[IFNAMSIZ];
	int			ok, kept = 0;

	ctr_cfg(&cfg, "bcnstale", SESSION_UID_FLOOR + 104, SESSION_REACH_FULL);
	ok = net_tap_plan(cfg.session_uid, &nt) == 0 &&
	    net_veth_peer(&nt, peer, sizeof(peer)) == 0 &&
	    e2e_veth(nt.ifname, NULL, peer, -1) == 0 &&
	    session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0 &&
	    if_addr(nt.ifname) == nt.host_addr && net_veth_close(&nt) == 0 &&
	    !e2e_link_exists(nt.ifname) && !e2e_link_exists(peer);
	tally_check(ok, "a stale pair %s, %s here: replaced", nt.ifname, peer);
	ctr_cfg(&cfg, "bcnlive", SESSION_UID_FLOOR + 106, SESSION_REACH_FULL);
	ok = net_tap_plan(cfg.session_uid, &nt) == 0 &&
	    e2e_veth(nt.ifname, NULL, "live", ns_i) == 0 &&
	    session_net_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "cannot bring up veth") != NULL &&
	    e2e_link_exists(nt.ifname);
	if (e2e_ns_enter(ns_i) == 0)
		kept = e2e_link_exists("live");
	home();
	ok = ok && kept && e2e_link_del(nt.ifname) == 0;
	tally_check(ok, "a live pair %s, its peer in another netns: refused, "
	    "untouched", nt.ifname);
}

/*
 * The peer the launcher moves by its name is proved the host end's by
 * its pair and the netns that pair is in: a swmv<uid> paired with a link
 * of the host end's very index, in another netns, is refused after its
 * move, SESSION_EXIT_NET; the host end stays the monitor's.  Each end is
 * made at its index: the kernel takes a peer's only beside its own.
 */
#define OTHER_INDEX	4000
static void
other(void)
{
	struct session_config	cfg;
	struct net_tap		nt;
	char			peer[IFNAMSIZ];
	pid_t			pid;
	int			ok, op = 0, st = -1;

	ctr_cfg(&cfg, "bcnother", SESSION_UID_FLOOR + 105, SESSION_REACH_FULL);
	ok = net_tap_plan(cfg.session_uid, &nt) == 0 &&
	    net_veth_peer(&nt, peer, sizeof(peer)) == 0 &&
	    e2e_veth_at(nt.ifname, OTHER_INDEX, "oh", ns_i, 0) == 0 &&
	    e2e_veth_at(peer, OTHER_INDEX + 1, "op", ns_i, OTHER_INDEX) == 0 &&
	    if_nametoindex(nt.ifname) == OTHER_INDEX;
	if (e2e_ns_enter(ns_i) == 0)
		op = (int)if_nametoindex("op");
	home();
	ok = ok && op == OTHER_INDEX;
	(void)session_cleanup(cfg.name);
	if (ok && (pid = session_launch(&cfg)) > 0)
		st = session_wait(pid);
	(void)session_cleanup(cfg.name);
	ok = ok && WIFEXITED(st) && WEXITSTATUS(st) == SESSION_EXIT_NET &&
	    e2e_link_exists(nt.ifname) && e2e_link_del(nt.ifname) == 0;
	tally_check(ok, "a %s paired with index %d in another netns: "
	    "SESSION_EXIT_NET; %s kept", peer, OTHER_INDEX, nt.ifname);
}

int
main(void)
{
	int	i, ok, st;

	/* The launches root on "/", as test_session's do. */
	session_allow_host_rootfs = 1;
	tally_plan(PLAN);
	if (geteuid() != 0)
		tally_skip("needs root for network namespaces");
	if (e2e_ns_base() == -1)
		tally_skip("no netns of its own");
	tally_check(wire() == 0, "wire: I past up0, L on lan0");
	stale();
	other();
	for (i = 0; i < NCTR; i++) {
		tally_check(launch(&ctr[i]) == 0, "%s: launched, %s",
		    ctr[i].name, session_reach_name(ctr[i].reach));
		seen(&ctr[i]);
	}
	for (i = 0; i < NCTR; i++)
		reach(&ctr[i], &ctr[(i + 1) % NCTR]);
	spoof(&ctr[0], &ctr[1]);
	for (i = 0; i < NCTR; i++) {
		if (ctr[i].pid > 0)
			(void)session_kill(ctr[i].pid, 0, 5000, &st);
		(void)session_cleanup(ctr[i].name);
		if (ctr[i].ns != -1)
			(void)close(ctr[i].ns);
		ok = net_veth_close(&ctr[i].nt) == 0 &&
		    !e2e_link_exists(ctr[i].nt.ifname);
		tally_check(ok, "%s: its end: %s gone", ctr[i].name,
		    ctr[i].nt.ifname);
	}
	tally_check(net_veth_close(&ctr[0].nt) == 0,
	    "a veth gone already: its delete done");
	return (tally_done());
}
