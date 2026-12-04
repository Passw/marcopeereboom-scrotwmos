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
 * test_net_tap -- the routed-tap module.
 *
 * The address math is pure and runs everywhere.  Creating the tap needs
 * CAP_NET_ADMIN, so the privileged half runs only as root, and there in
 * a throwaway network namespace: the tap, its address, and the
 * ip_forward flag all live in that netns and vanish when the test
 * exits, so the host is never touched.  Unprivileged, the one thing that
 * is proven is that opening the tap is refused -- the failure path.
 */

#define _GNU_SOURCE	/* unshare(2), CLONE_NEWNET */

#include "lib/libbus/bus_msg.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/net_agent.h"
#include "lib/libsession/net_nl.h"
#include "tally.h"
#include "net_tags.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */
#include "lib/libsession/net_relay.h"
#include "lib/libsession/net_tap.h"

#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <net/if.h>
#include <net/if_arp.h>
#include <net/route.h>
#include <netinet/in.h>

#include <linux/if_tun.h>
#include <linux/netlink.h>
#include <linux/if_vlan.h>
#include <linux/sockios.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	skips;

/* 100.64.0.0 + index * 4, the base of the guest's /30. */
#define BASE	0x64400000U

/* --- the pure address plan ----------------------------------------------- */

/*
 * The plan for index as the NET_PORT_ADD the net VM is sent: the record
 * carries the guest's address and the net VM takes the one below it, so
 * a plan the record refused, or one laid out otherwise, would be a port
 * that never comes up.
 */
static int
plan_is_a_port(uint32_t index)
{
	struct bus_net_port_add	pa;
	struct net_tap		nt;

	if (net_tap_plan(index, &nt) != 0 || nt.netmask != 0xFFFFFFFCU ||
	    nt.host_addr != nt.guest_addr - 1)
		return (0);
	pa.tag = BUS_NET_TAG_MIN;
	pa.addr = nt.guest_addr;
	pa.reach = BUS_NET_REACH_GUEST;
	return (bus_msg_validate_net_port_add(&pa, BUS_NET_TAG_MAX) == 0);
}

static void
test_plan(void)
{
	struct net_tap	nt;

	tally_check(net_tap_plan(0, &nt) == 0 && nt.fd == -1 &&
	    nt.host_addr == BASE + 1 && nt.guest_addr == BASE + 2 &&
	    nt.netmask == 0xFFFFFFFCU && strcmp(nt.ifname, "swmt0") == 0,
	    "plan: index 0 is 100.64.0.1/30, guest .2, named swmt0");

	tally_check(net_tap_plan(1, &nt) == 0 &&
	    nt.host_addr == BASE + 5 && nt.guest_addr == BASE + 6 &&
	    strcmp(nt.ifname, "swmt1") == 0,
	    "plan: index 1 is the next /30 up");

	/* The last /30 in the block, still inside 100.64.0.0/10. */
	tally_check(net_tap_plan(NET_TAP_MAX_INDEX - 1, &nt) == 0 &&
	    nt.host_addr == BASE + (NET_TAP_MAX_INDEX - 1) * 4 + 1 &&
	    (nt.host_addr & 0xFFC00000U) == BASE &&
	    strcmp(nt.ifname, "swmt1048575") == 0,
	    "plan: the last index stays inside the block");

	/* host and guest share the /30; the network is host & mask. */
	(void)net_tap_plan(42, &nt);
	tally_check(nt.guest_addr == nt.host_addr + 1 &&
	    (nt.host_addr & nt.netmask) == (nt.guest_addr & nt.netmask) &&
	    (nt.host_addr & nt.netmask) == nt.host_addr - 1,
	    "plan: host and guest sit in one /30, host is address 1");

	tally_check(plan_is_a_port(0) && plan_is_a_port(1) &&
	    plan_is_a_port(NET_TAP_MAX_INDEX - 1),
	    "plan: every plan is a port record the net VM accepts");

	tally_check(net_tap_plan(NET_TAP_MAX_INDEX, &nt) == -1,
	    "plan: an index past the block is refused");
	tally_check(net_tap_plan(0xFFFFFFFFU, &nt) == -1,
	    "plan: a wild index is refused");
}

/* --- PID 1's side of a port (net_agent_port_serve) ---------------------- */

static uint32_t	flushed;	/* the tag stub_flush was given; 0 none */
static int	flush_fails;
static char	flush_dev[IFNAMSIZ];	/* the tag's device, gone at a flush */
static int	flush_saw_dev;		/* it was there at the flush */

static int
stub_flush(uint32_t tag)
{
	flushed = tag;
	flush_saw_dev = flush_dev[0] != '\0' && if_nametoindex(flush_dev) != 0;
	return (flush_fails ? -1 : 0);
}

static uint32_t	reached;	/* the tag stub_reach was given; 0 none */
static uint32_t	reached_as;	/* its reach */
static int	reach_fails;
static char	reach_dev[IFNAMSIZ];	/* the tag's device, not up yet */
static int	reach_saw_dev;		/* it was there at the reach */

static int
stub_reach(uint32_t tag, uint32_t reach)
{
	reached = tag;
	reached_as = reach;
	reach_saw_dev = reach_dev[0] != '\0' && if_nametoindex(reach_dev) != 0;
	return (reach_fails ? -1 : 0);
}

/* PID 1's serve, with the stubs. */
static int
serve(int fd, int s, const char *lower, uint32_t *op, uint32_t *tag)
{
	return (net_agent_port_serve(fd, s, lower, stub_flush, stub_reach, op,
	    tag));
}

/*
 * One record from the agent, played by the test on sv[0]: an ADD's reach
 * guest, a DEL's 0, as the agent sends them.
 */
static int
port_ask(int sv[2], uint32_t op, uint32_t tag)
{
	uint32_t	rec[3] = { op, tag,
	    op == NET_AGENT_ADD ? BUS_NET_REACH_GUEST : 0 };

	return (write(sv[0], rec, sizeof(rec)) == (ssize_t)sizeof(rec) ? 0 :
	    -1);
}

/* Whether sv[0] has no answer waiting. */
static int
no_answer(int sv[2])
{
	uint8_t	b;

	return (recv(sv[0], &b, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

/*
 * Whether a bad record from the agent is refused: -1 EINVAL, no reach,
 * no flush, no answer.  On no socket, s -1: a record let through to an
 * ioctl would be EBADF.
 */
static int
refused(int sv[2], const void *rec, size_t len)
{
	uint32_t	op, tag;

	flushed = 0;
	reached = 0;
	errno = 0;
	return (write(sv[0], rec, len) == (ssize_t)len &&
	    serve(sv[1], -1, "swmnone", &op, &tag) == -1 && errno == EINVAL &&
	    flushed == 0 && reached == 0 && no_answer(sv));
}

/*
 * The records PID 1 refuses, and a port it cannot do, on no socket.
 * Nothing to read: 0.  A record of 4 or 16 bytes, op 0 or 3, tag 0 or
 * one past the ports, an ADD's reach 0, none or past full, a DEL's not
 * 0: refused.  A DEL whose device does not go: -1, no flush, no answer
 * -- the flush is after the device.  An ADD whose reach is not set: -1,
 * no answer, never up.  An ADD that does not come up: its reach set
 * first, -1, no answer.  With no router (reach NULL), an ADD goes
 * straight to its port.  The agent gone: 0.
 */
static void
test_port_serve_refused(void)
{
	uint32_t	big[4] = { NET_AGENT_DEL, 3, 0, 3 };
	uint32_t	op, tag, t = NET_AGENT_DEL, rec[3];
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	flushed = 0;
	tally_check(serve(sv[1], -1, "swmnone", &op, &tag) == 0 && flushed == 0,
	    "port serve: nothing to read: 0, no flush");
	tally_check(refused(sv, &t, sizeof(t)),
	    "port serve: a 4-byte record: refused");
	tally_check(refused(sv, big, sizeof(big)),
	    "port serve: a 16-byte record: refused, not cut to its 12");
	rec[0] = 0;
	rec[1] = 3;
	rec[2] = 0;
	tally_check(refused(sv, rec, sizeof(rec)), "port serve: op 0: refused");
	rec[0] = NET_AGENT_DEL + 1;
	tally_check(refused(sv, rec, sizeof(rec)), "port serve: op 3: refused");
	rec[0] = NET_AGENT_DEL;
	rec[1] = 0;
	tally_check(refused(sv, rec, sizeof(rec)),
	    "port serve: tag 0: refused");
	rec[1] = NET_SWITCH_PORTS + 1;
	tally_check(refused(sv, rec, sizeof(rec)),
	    "port serve: a tag past the ports: refused");
	rec[1] = 3;
	rec[2] = BUS_NET_REACH_GUEST;
	tally_check(refused(sv, rec, sizeof(rec)),
	    "port serve: a DEL with a reach: refused");
	rec[0] = NET_AGENT_ADD;
	rec[2] = 0;
	tally_check(refused(sv, rec, sizeof(rec)),
	    "port serve: an ADD of reach 0: refused");
	rec[2] = BUS_NET_REACH_GUEST - 1;
	tally_check(refused(sv, rec, sizeof(rec)),
	    "port serve: an ADD of reach none: refused, a port reaches some");
	rec[2] = BUS_NET_REACH_FULL + 1;
	tally_check(refused(sv, rec, sizeof(rec)),
	    "port serve: an ADD of a reach past full: refused");
	flushed = 0;
	tally_check(port_ask(sv, NET_AGENT_DEL, 3) == 0 &&
	    serve(sv[1], -1, "swmnone", &op, &tag) == -1 && errno == EBADF &&
	    flushed == 0 && no_answer(sv),
	    "port serve: a DEL whose device does not go: -1, no flush, no "
	    "answer");
	reach_fails = 1;
	reached = 0;
	errno = 0;
	tally_check(port_ask(sv, NET_AGENT_ADD, 3) == 0 &&
	    serve(sv[1], -1, "swmnone", &op, &tag) == -1 && reached == 3 &&
	    errno != EBADF && no_answer(sv),
	    "port serve: an ADD whose reach is not set: -1, no answer, never "
	    "up");
	reach_fails = 0;
	reached = 0;
	tally_check(port_ask(sv, NET_AGENT_ADD, 3) == 0 &&
	    serve(sv[1], -1, "swmnone", &op, &tag) == -1 && reached == 3 &&
	    reached_as == BUS_NET_REACH_GUEST && flushed == 0 &&
	    no_answer(sv),
	    "port serve: an ADD that does not come up: its reach set first, "
	    "-1, no answer");
	reached = 0;
	errno = 0;
	tally_check(port_ask(sv, NET_AGENT_ADD, 3) == 0 &&
	    net_agent_port_serve(sv[1], -1, "swmnone", stub_flush, NULL, &op,
	    &tag) == -1 && errno == EBADF && reached == 0 && no_answer(sv),
	    "port serve: no router (no uplink): an ADD sets no reach, and its "
	    "port comes up");
	(void)close(sv[0]);
	tally_check(serve(sv[1], -1, "swmnone", &op,
	    &tag) == 0, "port serve: the agent gone (EOF): 0");
	(void)close(sv[1]);
}

/* --- the privileged half ------------------------------------------------- */

/* Read an interface's address back through the kernel; 0 on any failure. */
static uint32_t
if_addr(const char *name)
{
	struct ifreq		ifr;
	struct sockaddr_in	*sin;
	uint32_t		a = 0;
	int			s;

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1)
		return (0);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
		sin = (struct sockaddr_in *)&ifr.ifr_addr;
		a = ntohl(sin->sin_addr.s_addr);
	}
	(void)close(s);
	return (a);
}

static int
if_is_up(const char *name)
{
	struct ifreq	ifr;
	int		s, up = 0;

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1)
		return (0);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0)
		up = (ifr.ifr_flags & IFF_UP) != 0;
	(void)close(s);
	return (up);
}

/* The first byte of a per-interface sysctl leaf, or 0 on failure. */
static char
if_sysctl(const char *dir, const char *name, const char *leaf)
{
	char	path[160], c = 0;
	int	fd, r;

	r = snprintf(path, sizeof(path), "/proc/sys/net/%s/conf/%s/%s",
	    dir, name, leaf);
	if (r < 0 || (size_t)r >= sizeof(path))
		return (0);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd == -1)
		return (0);
	if (read(fd, &c, 1) != 1)
		c = 0;
	(void)close(fd);
	return (c);
}

static char
if_rpfilter(const char *name)
{
	return (if_sysctl("ipv4", name, "rp_filter"));
}

static char
if_disable_ipv6(const char *name)
{
	return (if_sysctl("ipv6", name, "disable_ipv6"));
}

/* ip_forward reads c. */
static int
forward_reads(char c)
{
	char	buf[8];
	int	fd;
	ssize_t	n;

	fd = open("/proc/sys/net/ipv4/ip_forward", O_RDONLY | O_CLOEXEC);
	if (fd == -1)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	return (buf[0] == c);
}

/* The mask an interface carries, host order; 0 on failure. */
static uint32_t
if_mask(const char *name)
{
	struct ifreq		ifr;
	struct sockaddr_in	*sin;
	uint32_t		m = 0;
	int			s;

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1)
		return (0);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	if (ioctl(s, SIOCGIFNETMASK, &ifr) == 0) {
		sin = (struct sockaddr_in *)&ifr.ifr_addr;
		m = ntohl(sin->sin_addr.s_addr);
	}
	(void)close(s);
	return (m);
}

/* The port's name as the product names it, or the rig is wrong. */
static void
vlan_name(char name[IFNAMSIZ], const char *lower, unsigned tag)
{
	if (net_port_name(name, IFNAMSIZ, lower, tag) != 0)
		err(1, "%s.%u", lower, tag);
}

/*
 * Whether dev is a VLAN device of VID vid on lower, as the kernel says
 * (SIOCGIFVLAN): /proc/net/vlan/config is root's alone, and a user in a
 * namespace of its own cannot read it.
 */
static int
vlan_is(const char *dev, unsigned vid, const char *lower)
{
	struct vlan_ioctl_args	va;
	int			s, ok;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (0);
	memset(&va, 0, sizeof(va));
	va.cmd = GET_VLAN_VID_CMD;
	(void)strlcpy(va.device1, dev, sizeof(va.device1));
	ok = ioctl(s, SIOCGIFVLAN, &va) == 0 && va.u.VID == (int)vid;
	memset(&va, 0, sizeof(va));
	va.cmd = GET_VLAN_REALDEV_NAME_CMD;
	(void)strlcpy(va.device1, dev, sizeof(va.device1));
	ok = ok && ioctl(s, SIOCGIFVLAN, &va) == 0 &&
	    strcmp(va.u.device2, lower) == 0;
	(void)close(s);
	return (ok);
}

/* Take name down, its other flags kept.  -1 on failure. */
static int
if_down(int s, const char *name)
{
	struct ifreq	ifr;

	net_ifr(&ifr, name);
	if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0)
		return (-1);
	ifr.ifr_flags &= ~IFF_UP;
	return (ioctl(s, SIOCSIFFLAGS, &ifr));
}

/* Whether /proc/net/<file> has a line holding both a and b. */
static int
proc_net_has(const char *file, const char *a, const char *b)
{
	char	 path[64], line[256];
	FILE	*f;
	int	 found = 0;

	(void)snprintf(path, sizeof(path), "/proc/net/%s", file);
	if ((f = fopen(path, "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strstr(line, a) != NULL && strstr(line, b) != NULL)
			found = 1;
	(void)fclose(f);
	return (found);
}

/*
 * A port down (net_port_down): its device goes, and with it the
 * gateway's address, the /30's route and a neighbour on it, before the
 * ioctl returns; a second DEL is ENODEV, the "not held" the agent
 * answers as dropped.
 */
static void
test_port_down(int s, const char *lower)
{
	struct arpreq		 ar;
	struct sockaddr_in	*sin;
	struct net_tap		 p;
	char			 name[IFNAMSIZ];

	vlan_name(name, lower, 9);
	(void)net_tap_plan(9, &p);
	if (net_port_up(s, lower, 9) != 0) {
		tally_check(0, "down: port 9 up first");
		return;
	}
	memset(&ar, 0, sizeof(ar));
	sin = (struct sockaddr_in *)&ar.arp_pa;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(p.guest_addr);
	ar.arp_ha.sa_family = ARPHRD_ETHER;
	memcpy(ar.arp_ha.sa_data, "\x02\x00\x64\x40\x00\x26", 6);
	ar.arp_flags = ATF_COM | ATF_PERM;
	(void)strlcpy(ar.arp_dev, name, sizeof(ar.arp_dev));
	tally_check(ioctl(s, SIOCSARP, &ar) == 0 &&
	    proc_net_has("arp", "100.64.0.38", name) &&
	    proc_net_has("route", name, "240040"),
	    "down: port 9 with its /30's route and a neighbour");
	tally_check(net_port_down(s, lower, 9) == 0 &&
	    if_nametoindex(name) == 0 &&
	    !vlan_is(name, 9, lower) && !proc_net_has("arp", "100.64.0.38",
	    name) && !proc_net_has("route", name, "240040"),
	    "down: the device, its address, route and neighbour all gone");
	errno = 0;
	tally_check(net_port_down(s, lower, 9) == -1 && errno == ENODEV,
	    "down: again: ENODEV, nothing held");
	errno = 0;
	tally_check(net_port_down(s, lower, 0) == -1 && errno == EINVAL &&
	    net_port_down(s, lower, BUS_NET_TAG_MAX + 1) == -1,
	    "down: tag 0 or 4095: EINVAL");
}

/* The ADD the net VM takes: tag in range, not held, the tag's plan. */
static void
test_add_ok(void)
{
	struct net_tap	p1, p200, pn, past;
	uint8_t		none[NET_SWITCH_TAG_BYTES] = { 0 };
	uint8_t		one[NET_SWITCH_TAG_BYTES] = { 0 };
	const uint32_t	n = NET_SWITCH_PORTS;

	setbit(one, 0);
	(void)net_tap_plan(1, &p1);
	(void)net_tap_plan(200, &p200);
	(void)net_tap_plan(n, &pn);
	(void)net_tap_plan(n + 1, &past);
	tally_check(net_port_add_valid(1, p1.guest_addr, none, n) &&
	    net_port_add_valid(200, p200.guest_addr, none, n) &&
	    net_port_add_valid(n, pn.guest_addr, none, n),
	    "add ok: tags 1, 200 and the last, the backup's, at their plans");
	tally_check(!net_port_add_valid(0, p1.guest_addr, none, n) &&
	    !net_port_add_valid(n + 1, past.guest_addr, none, n),
	    "add ok: tag 0 and one past the ports refused");
	tally_check(!net_port_add_valid(1, p1.guest_addr, one, n) &&
	    net_port_add_valid(2, p1.guest_addr + 4, one, n),
	    "add ok: a held tag refused, the next taken");
	tally_check(!net_port_add_valid(1, p1.host_addr, none, n) &&
	    !net_port_add_valid(1, p200.guest_addr, none, n) &&
	    !net_port_add_valid(1, p1.guest_addr | 1ULL << 32, none, n),
	    "add ok: not the tag's plan (its .1, another's, bit 32) refused");
	tally_check(!net_port_add_valid(1, p1.guest_addr, none,
	    BUS_NET_TAG_MAX + 1),
	    "add ok: a bound past the wire's tags passes nothing");
}

static char	said[256];

static void
agent_say(const char *line)
{
	(void)strlcpy(said, line, sizeof(said));
}

/* One message into the agent; its answer. */
static int
agent(struct net_agent *a, uint64_t type, uint64_t tag, uint64_t addr,
    struct bus_msg *reply)
{
	struct bus_msg	in;

	memset(&in, 0, sizeof(in));
	in.hdr.type = type;
	if (type == BUS_MSG_NET_PORT_ADD) {
		in.u.net_port_add.tag = tag;
		in.u.net_port_add.addr = addr;
		in.u.net_port_add.reach = BUS_NET_REACH_LAN;
	} else
		in.u.net_port_del.tag = tag;
	said[0] = '\0';
	return (net_agent_msg(a, &in, reply));
}

/*
 * Whether PID 1's end, sv[0], holds the record { op, tag, reach }: an
 * ADD's reach the one agent() sends, lan; a DEL's 0.
 */
static int
asked(int sv[2], uint32_t op, uint32_t tag)
{
	uint32_t	rec[3];

	return (read(sv[0], rec, sizeof(rec)) == (ssize_t)sizeof(rec) &&
	    rec[0] == op && rec[1] == tag && rec[2] ==
	    (op == NET_AGENT_ADD ? BUS_NET_REACH_LAN : 0));
}

/*
 * A port asked of PID 1, PID 1 played by the test on the other end of a
 * pair: the answer queued first, so the agent's read returns at once.
 * 0: { ADD, 4 } written, then held; { DEL, 5 }, then DROPPED.  1: -1,
 * an ADD not held, a DEL no DROPPED.  The record read and no answer,
 * PID 1 gone (the read's EOF): -1.  PID 1 gone before (the write's
 * EPIPE): -1, no DROPPED.
 */
static void
test_agent_pid1(void)
{
	struct net_agent	a;
	struct bus_msg		r;
	struct net_tap		p4;
	uint32_t		rec[3];
	uint8_t			b;
	pid_t			pid;
	int			sv[2], st;

	memset(&a, 0, sizeof(a));
	a.lower = "eth0";
	a.peer_minor = 2;
	a.say = agent_say;
	(void)net_tap_plan(4, &p4);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		(void)close(sv[1]);
		_exit(read(sv[0], rec, sizeof(rec)) == (ssize_t)sizeof(rec) ?
		    0 : 1);
	}
	(void)close(sv[0]);
	a.pid1 = sv[1];
	tally_check(agent(&a, BUS_MSG_NET_PORT_DEL, 5, 0, &r) == -1 &&
	    r.hdr.type == 0 && waitpid(pid, &st, 0) == pid &&
	    WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "agent: PID 1 took the DEL and went (EOF): stopped, no DROPPED");
	(void)close(sv[1]);

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	a.pid1 = sv[1];
	b = 1;
	tally_check(write(sv[0], &b, 1) == 1 &&
	    agent(&a, BUS_MSG_NET_PORT_ADD, 4, p4.guest_addr, &r) == -1 &&
	    net_tags_are(a.held, 0) && asked(sv, NET_AGENT_ADD, 4),
	    "agent: an ADD PID 1 did not do: stopped, not held");
	b = 0;
	tally_check(write(sv[0], &b, 1) == 1 &&
	    agent(&a, BUS_MSG_NET_PORT_ADD, 4, p4.guest_addr, &r) == 0 &&
	    net_tags_are(a.held, NET_TAG_BIT(4)) &&
	    asked(sv, NET_AGENT_ADD, 4) &&
	    strstr(said, ".4 up") != NULL,
	    "agent: an ADD asks PID 1 for { ADD, 4 }, then held");
	tally_check(write(sv[0], &b, 1) == 1 &&
	    agent(&a, BUS_MSG_NET_PORT_DEL, 5, 0, &r) == 1 &&
	    r.u.net_port_dropped.tag == 5 && asked(sv, NET_AGENT_DEL, 5),
	    "agent: a DEL asks PID 1 for { DEL, 5 }, then DROPPED");
	b = 1;
	tally_check(write(sv[0], &b, 1) == 1 &&
	    agent(&a, BUS_MSG_NET_PORT_DEL, 4, 0, &r) == -1 &&
	    r.hdr.type == 0 && net_tags_are(a.held, NET_TAG_BIT(4)),
	    "agent: a DEL PID 1 did not do: stopped, no DROPPED, still held");
	(void)read(sv[0], rec, sizeof(rec));
	(void)close(sv[0]);
	tally_check(agent(&a, BUS_MSG_NET_PORT_DEL, 5, 0, &r) == -1 &&
	    r.hdr.type == 0,
	    "agent: PID 1 gone before the DEL (EPIPE): stopped, no DROPPED");
	(void)close(sv[1]);
}

/*
 * PID 1 played by a child on the tap: each record served on s and lower
 * (serve) until the agent's end goes; exit 0
 * then, 1 on a serve that failed.  The agent's end in *fd.
 */
static pid_t
pid1_start(int s, const char *lower, int *fd)
{
	struct pollfd	p;
	uint32_t	op, tag;
	pid_t		pid;
	int		sv[2], r;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		(void)close(sv[0]);
		p.fd = sv[1];
		p.events = POLLIN;
		for (;;) {
			if (poll(&p, 1, -1) < 0 && errno != EINTR)
				_exit(1);
			if ((r = serve(sv[1], s, lower, &op, &tag)) < 0)
				_exit(1);
			if (r == 0 && (p.revents & POLLHUP))
				_exit(0);
		}
	}
	(void)close(sv[1]);
	*fd = sv[0];
	return (pid);
}

/* The agent's end closed, PID 1's child reaped: whether it served all. */
static int
pid1_stop(pid_t pid, int fd)
{
	int	st;

	(void)close(fd);
	return (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

/*
 * PID 1's side of a port on the tap as the trunk's lower device, the
 * agent played by the test on a pair.  ADD 3: lower.3 at its plan, up,
 * no flush, 0 sent; again: -1 (EEXIST), no answer, the device kept.
 * DEL 3: the device gone, then the tag flushed, 0 sent.  DEL 5, never
 * up (ENODEV): flushed all the same.  A failed flush: -1, no answer.  An
 * agent that asks and reads no answer: the answers fill the pair's
 * buffer, and the serve fails with EAGAIN -- it never waits.  The agent
 * gone with answers unread: -1.
 */
static void
test_port_serve(int s, const char *lower)
{
	struct net_tap	p;
	uint32_t	op, tag;
	uint8_t		b = 1;
	char		name[IFNAMSIZ];
	int		sv[2], i, r = 0;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	(void)net_tap_plan(3, &p);
	vlan_name(name, lower, 3);
	flushed = 0;
	reached = 0;
	(void)strlcpy(reach_dev, name, sizeof(reach_dev));
	reach_saw_dev = 1;
	tally_check(port_ask(sv, NET_AGENT_ADD, 3) == 0 &&
	    serve(sv[1], s, lower, &op, &tag) == 1 && op == NET_AGENT_ADD &&
	    tag == 3 && reached == 3 && reached_as == BUS_NET_REACH_GUEST &&
	    !reach_saw_dev && vlan_is(name, 3, lower) &&
	    if_addr(name) == p.host_addr && if_is_up(name) && flushed == 0 &&
	    read(sv[0], &b, 1) == 1 && b == 0,
	    "port serve: ADD 3: its reach set before lower.3 is there, then "
	    "lower.3 at its plan, up, no flush, 0 sent");
	reach_dev[0] = '\0';
	tally_check(port_ask(sv, NET_AGENT_ADD, 3) == 0 &&
	    serve(sv[1], s, lower, &op,
	    &tag) == -1 && errno == EEXIST && no_answer(sv) &&
	    vlan_is(name, 3, lower),
	    "port serve: ADD 3 again: -1 (EEXIST), no answer, kept");
	(void)strlcpy(flush_dev, name, sizeof(flush_dev));
	flush_saw_dev = 1;
	b = 1;
	tally_check(port_ask(sv, NET_AGENT_DEL, 3) == 0 &&
	    serve(sv[1], s, lower, &op,
	    &tag) == 1 && op == NET_AGENT_DEL && tag == 3 &&
	    if_nametoindex(name) == 0 && flushed == 3 && !flush_saw_dev &&
	    read(sv[0], &b, 1) == 1 && b == 0,
	    "port serve: DEL 3: the device gone, then its tag flushed, 0 sent");
	flush_dev[0] = '\0';
	flushed = 0;
	b = 1;
	tally_check(port_ask(sv, NET_AGENT_DEL, 5) == 0 &&
	    serve(sv[1], s, lower, &op,
	    &tag) == 1 && flushed == 5 && read(sv[0], &b, 1) == 1 && b == 0,
	    "port serve: DEL 5, never up (ENODEV): flushed all the same");
	flush_fails = 1;
	tally_check(port_ask(sv, NET_AGENT_DEL, 5) == 0 &&
	    serve(sv[1], s, lower, &op,
	    &tag) == -1 && no_answer(sv),
	    "port serve: a failed flush: -1, no answer");
	flush_fails = 0;
	for (i = 0; i < 100000; i++) {
		if (port_ask(sv, NET_AGENT_DEL, 5) != 0)
			break;
		if ((r = serve(sv[1], s, lower, &op, &tag)) != 1)
			break;
	}
	tally_check(r == -1 && errno == EAGAIN && i > 0 && i < 100000,
	    "port serve: an agent that reads no answer: EAGAIN, no wait");
	/* Gone with answers unread, the agent leaves ECONNRESET: -1. */
	(void)close(sv[0]);
	tally_check(serve(sv[1], s, lower, &op,
	    &tag) == -1 && errno == ECONNRESET,
	    "port serve: the agent gone, answers unread: -1");
	(void)close(sv[1]);
}

/*
 * The agent's contract (bus_msg.h's receiver rules), PID 1 a child on
 * the tap as the trunk's lower device: an ADD at the plan goes up; a
 * held tag, a tag past the ports or another address is refused and
 * said, with no reply; every DEL, held or not, goes down and is answered
 * with DROPPED to a peer at minor 2, not to one at 1; a DEL past the
 * ports is refused; any other type is said and dropped.
 */
static void
test_agent(int s, const char *lower)
{
	struct net_agent	a;
	struct bus_msg		r;
	struct net_tap		p3, p4;
	char			name[IFNAMSIZ];
	pid_t			pid;

	memset(&a, 0, sizeof(a));
	a.lower = lower;
	a.peer_minor = 2;
	a.say = agent_say;
	pid = pid1_start(s, lower, &a.pid1);
	(void)net_tap_plan(3, &p3);
	(void)net_tap_plan(4, &p4);
	vlan_name(name, lower, 3);

	tally_check(agent(&a, BUS_MSG_NET_PORT_ADD, 3, p3.guest_addr,
	    &r) == 0 &&
	    net_tags_are(a.held, NET_TAG_BIT(3)) && vlan_is(name, 3, lower) &&
	    strstr(said, ".3 up") != NULL && r.hdr.type == 0,
	    "agent: ADD tag 3 at its plan: up, held, said, no reply");
	tally_check(agent(&a, BUS_MSG_NET_PORT_ADD, 3, p3.guest_addr,
	    &r) == 0 &&
	    strstr(said, "refused") != NULL && r.hdr.type == 0,
	    "agent: ADD tag 3 again: refused, said");
	tally_check(agent(&a, BUS_MSG_NET_PORT_ADD, 4, p3.guest_addr,
	    &r) == 0 &&
	    strstr(said, "refused") != NULL &&
	    net_tags_are(a.held, NET_TAG_BIT(3)),
	    "agent: ADD tag 4 at tag 3's address: refused");
	tally_check(agent(&a, BUS_MSG_NET_PORT_ADD, NET_SWITCH_PORTS + 1,
	    p4.guest_addr, &r) == 0 && strstr(said, "refused") != NULL,
	    "agent: ADD a tag past the ports: refused");
	tally_check(agent(&a, BUS_MSG_NET_PORT_DEL, 3, 0, &r) == 1 &&
	    r.hdr.type == BUS_MSG_NET_PORT_DROPPED &&
	    r.hdr.len == sizeof(r.u.net_port_dropped) &&
	    r.u.net_port_dropped.tag == 3 && net_tags_are(a.held, 0) &&
	    if_nametoindex(name) == 0 && strstr(said, ".3 down") != NULL,
	    "agent: DEL tag 3: down, not held, DROPPED 3");
	tally_check(agent(&a, BUS_MSG_NET_PORT_DEL, 5, 0, &r) == 1 &&
	    r.u.net_port_dropped.tag == 5,
	    "agent: DEL tag 5, never up: DROPPED all the same");
	tally_check(agent(&a, BUS_MSG_NET_PORT_DEL, NET_SWITCH_PORTS + 1, 0,
	    &r) ==
	    0 && r.hdr.type == 0 && strstr(said, "refused") != NULL,
	    "agent: DEL a tag past the ports: refused, no reply");
	a.peer_minor = 1;
	tally_check(agent(&a, BUS_MSG_NET_PORT_DEL, 5, 0, &r) == 0 &&
	    r.hdr.type == 0, "agent: DEL to a minor 1 peer: no DROPPED");
	a.peer_minor = 2;
	tally_check(agent(&a, BUS_MSG_PING, 0, 0, &r) == 0 && r.hdr.type == 0 &&
	    strstr(said, "PING") != NULL, "agent: a PING: said, dropped");
	tally_check(pid1_stop(pid, a.pid1),
	    "agent: PID 1 served every port asked");
}

/* The cage's log: a write, which the cage lets through. */
static void
cage_say(const char *line)
{
	(void)write(STDERR_FILENO, line, strlen(line));
}

/*
 * One child in the cage (net_agent_cage): what it does after, by how it
 * ends.  0: a port up -- held -- and down through net_agent_msg, asked
 * of PID 1 on rd, a line said, and exit 0.  1: open.  2: a netlink
 * socket.  3: a route ioctl.  4: an address ioctl on lower, the hole the
 * cage closes.  5: close.  6: block on a pipe until the parent has read
 * its /proc status.  No core: a kill by the filter would leave one as
 * root.
 */
static void __attribute__((__noreturn__))
caged(int what, int s, const char *lower, int rd, int wr)
{
	struct net_agent	a;
	struct bus_msg		in, reply;
	struct net_tap		p;
	struct rtentry		rt;
	struct ifreq		ifr;
	struct rlimit		nocore = { 0, 0 };
	char			c;

	/* The cage lets no close through: the pipe's write end goes first,
	 * or the read below would wait on itself. */
	if (wr != -1)
		(void)close(wr);
	if (setrlimit(RLIMIT_CORE, &nocore) != 0 || net_agent_cage() != 0)
		_exit(9);
	switch (what) {
	case 0:
		memset(&a, 0, sizeof(a));
		a.lower = lower;
		a.peer_minor = BUS_MINOR_NET_PORT;
		a.say = cage_say;
		a.pid1 = rd;
		(void)net_tap_plan(6, &p);
		memset(&in, 0, sizeof(in));
		in.hdr.type = BUS_MSG_NET_PORT_ADD;
		in.u.net_port_add.tag = 6;
		in.u.net_port_add.addr = p.guest_addr;
		in.u.net_port_add.reach = BUS_NET_REACH_GUEST;
		if (net_agent_msg(&a, &in, &reply) != 0 ||
		    !net_tags_are(a.held, NET_TAG_BIT(6)))
			_exit(1);
		in.hdr.type = BUS_MSG_NET_PORT_DEL;
		if (net_agent_msg(&a, &in, &reply) != 1)
			_exit(2);
		_exit(0);
	case 1:
		(void)open("/", O_RDONLY);
		break;
	case 2:
		(void)socket(AF_NETLINK, SOCK_RAW, 0);
		break;
	case 3:
		memset(&rt, 0, sizeof(rt));
		(void)ioctl(s, SIOCADDRT, &rt);
		break;
	case 4:
		net_ifr_addr(&ifr, lower, 0xc0a80101);	/* a LAN address */
		(void)ioctl(s, SIOCSIFADDR, &ifr);
		break;
	case 5:
		(void)close(s);
		break;
	default:
		(void)read(rd, &c, 1);
		_exit(0);
	}
	_exit(8);	/* the cage let it through */
}

/* A line of /proc/<pid>/status, its value in hex, or ~0 when none. */
static unsigned long long
status_hex(pid_t pid, const char *key)
{
	char			 path[64], line[128];
	unsigned long long	 v = ~0ULL;
	FILE			*f;
	size_t			 n = strlen(key);

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((f = fopen(path, "re")) == NULL)
		return (v);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, key, n) == 0)
			(void)sscanf(line + n, "%llx", &v);
	(void)fclose(f);
	return (v);
}

/*
 * The agent's cage, entered in a child: a port still comes up and down
 * through the agent, asked of PID 1, and a line is said; open, a netlink
 * socket, a route ioctl, an address ioctl and close each kill it
 * (SIGSYS); and it holds no capability, no_new_privs, a filter -- read
 * from its /proc status while it waits.
 */
static void
test_cage(int s, const char *lower)
{
	static const char	*what[] = {
		"cage: a port up and down, asked of PID 1, a line said, a "
		    "clean exit",
		"cage: open kills it",
		"cage: a netlink socket kills it",
		"cage: a route ioctl kills it",
		"cage: an address ioctl kills it: no device is the agent's",
		"cage: close kills it",
	};
	pid_t			 pid, p1 = -1;
	int			 i, st, pv[2], fd = -1, ok;

	for (i = 0; i < 6; i++) {
		if (i == 0)
			p1 = pid1_start(s, lower, &fd);
		if ((pid = fork()) == -1)
			exit(1);
		if (pid == 0)
			caged(i, s, lower, fd, -1);
		ok = waitpid(pid, &st, 0) == pid && (i == 0 ?
		    WIFEXITED(st) && WEXITSTATUS(st) == 0 :
		    WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS);
		if (i == 0)
			ok = pid1_stop(p1, fd) && ok;
		tally_check(ok, "%s", what[i]);
		fd = -1;
	}
	if (pipe(pv) != 0 || (pid = fork()) == -1)
		exit(1);
	if (pid == 0)
		caged(6, s, lower, pv[0], pv[1]);
	(void)close(pv[0]);
	for (i = 0; i < 100 && status_hex(pid, "Seccomp:\t") != 2; i++)
		(void)poll(NULL, 0, 10);
	tally_check(status_hex(pid, "CapEff:\t") == 0 &&
	    status_hex(pid, "CapPrm:\t") == 0 &&
	    status_hex(pid, "CapBnd:\t") == 0 &&
	    status_hex(pid, "CapInh:\t") == 0 &&
	    status_hex(pid, "CapAmb:\t") == 0 &&
	    status_hex(pid, "NoNewPrivs:\t") == 1 &&
	    status_hex(pid, "Seccomp:\t") == 2,
	    "cage: no capability, no_new_privs, a filter");
	(void)close(pv[1]);
	(void)waitpid(pid, &st, 0);
}

/*
 * F5's counters as PID 1 reads them, live, in this test's own netns:
 * lower as the uplink, its ports 1 and 2.  The net VM keeps no sysfs
 * (net_sys), and a netns's devices are never in a sysfs mounted outside
 * it, so a read of /sys/class/net finds none of these: the bus carried
 * zeros, F5 drew "-" in every column.
 */
static void
test_stats_live(const char *lower)
{
	struct bus_net_stats	st;
	uint8_t			rest[BUS_NET_STATS_HELD];
	struct net_nic		nic[3];
	char			name[IFNAMSIZ];
	unsigned int		up, p1, p2;

	up = if_nametoindex(lower);
	vlan_name(name, lower, 1);
	p1 = if_nametoindex(name);
	vlan_name(name, lower, 2);
	p2 = if_nametoindex(name);
	memset(nic, 0, sizeof(nic));
	(void)strlcpy(nic[0].name, lower, sizeof(nic[0].name));
	nic[0].at = 2 << 3;
	(void)strlcpy(nic[1].name, "swmnone", sizeof(nic[1].name));
	nic[1].at = 3 << 3;
	nic[2].at = 4 << 3;		/* the radio's, read in its netns */
	net_agent_stats(lower, lower, nic, 3, 7, &st);
	tally_check(up != 0 && st.ms == 7 && st.uplink == 1 &&
	    st.up.ifindex == up,
	    "stats live: the uplink counted, by its ifindex");
	tally_check(st.nnic == 3 && st.nic[0].at == (2 << 3) &&
	    st.nic[0].c.ifindex == up && st.nic[1].at == (3 << 3) &&
	    st.nic[1].c.ifindex == 0 && st.nic[2].at == (4 << 3) &&
	    st.nic[2].c.ifindex == 0 && st.nic[3].at == 0,
	    "stats live: each NIC by its function, one with no device and "
	    "one unnamed zeros");
	tally_check(p1 != 0 && p2 != 0 && isset(st.held, 0) &&
	    isset(st.held, 1) &&
	    st.port[0].ifindex == p1 && st.port[1].ifindex == p2,
	    "stats live: ports 1 and 2 held, each its VLAN's ifindex");
	memcpy(rest, st.held, sizeof(rest));
	rest[0] &= ~3;
	tally_check(net_tags_are(rest, 0), "stats live: no other port held");
	tally_check(bus_msg_validate_net_stats(&st) == 0,
	    "stats live: what PID 1 reads, the bus takes");
	net_agent_stats(lower, "", NULL, 0, 7, &st);
	tally_check(st.uplink == 0 && st.up.ifindex == 0 &&
	    isset(st.held, 0) &&
	    isset(st.held, 1) && st.nnic == 0,
	    "stats live: no uplink, no NIC: none counted");
}

/*
 * The net VM's side of a port, on the tap as the trunk's lower device
 * (a tap is an ethernet device, as the trunk's virtio NIC is): the
 * policy on conf/all and conf/default, then VLAN devices with their
 * tag's gateway.  No 802.1Q in this kernel: said, and not run.
 */
static void
test_ports(const char *lower)
{
	static const char	*dev[] = { "all", "default" };
	struct net_tap		 p;
	char			 name[IFNAMSIZ];
	size_t			 i;
	int			 s, ok;

	tally_check(net_port_policy() == 0 && forward_reads('0'),
	    "port policy: forwarding off");
	for (i = 0, ok = 1; i < sizeof(dev) / sizeof(dev[0]); i++)
		ok = ok && if_sysctl("ipv4", dev[i], "rp_filter") == '1' &&
		    if_sysctl("ipv4", dev[i], "arp_ignore") == '1' &&
		    if_sysctl("ipv4", dev[i], "arp_announce") == '2' &&
		    if_sysctl("ipv4", dev[i], "accept_redirects") == '0' &&
		    if_sysctl("ipv4", dev[i], "send_redirects") == '0';
	tally_check(ok, "port policy: strict rp, ARP on the device asked, no "
	    "redirects, on all and default");

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1) {
		tally_check(0, "ports: a socket");
		return;
	}
	/*
	 * No 802.1Q in this kernel is the one reason not to run (ENOPKG, and
	 * nothing else: an EINVAL is a bug here), and it is a skip:
	 * FAIL_ON_SKIP=1 turns it into the failure.
	 */
	errno = 0;
	if (net_port_up(s, lower, 1) != 0 && errno == ENOPKG) {
		fprintf(stderr, "  skip: no 802.1Q in this kernel; ports not "
		    "run\n");
		skips++;
		(void)close(s);
		return;
	}
	vlan_name(name, lower, 1);
	(void)net_tap_plan(1, &p);
	tally_check(vlan_is(name, 1, lower) && if_addr(name) == p.host_addr &&
	    if_mask(name) == p.netmask && if_is_up(name),
	    "port 1: lower.1, VID 1 on the lower, the tag's gateway /30, up");
	tally_check(if_rpfilter(name) == '1' &&
	    if_sysctl("ipv4", name, "arp_ignore") == '1',
	    "port 1: the new device took default's policy");
	vlan_name(name, lower, BUS_NET_TAG_MAX);
	(void)net_tap_plan(BUS_NET_TAG_MAX, &p);
	tally_check(net_port_up(s, lower, BUS_NET_TAG_MAX) == 0 &&
	    vlan_is(name, BUS_NET_TAG_MAX, lower) &&
	    if_addr(name) == p.host_addr,
	    "port 4094: the highest tag is a port");
	errno = 0;
	tally_check(net_port_up(s, lower, 0) == -1 && errno == EINVAL,
	    "port 0: refused (EINVAL), though the kernel would take VID 0");
	errno = 0;
	tally_check(net_port_up(s, lower, BUS_NET_TAG_MAX + 1) == -1 &&
	    errno == EINVAL, "port 4095: refused (EINVAL)");
	errno = 0;
	tally_check(net_port_up(s, "swmlower15bytes", 1) == -1 &&
	    errno == ENAMETOOLONG &&
	    net_port_down(s, "swmlower15bytes", 1) == -1 &&
	    errno == ENAMETOOLONG,
	    "port 1 on a lower of 15 bytes: no name fits (ENAMETOOLONG)");
	vlan_name(name, lower, 1);
	tally_check(net_port_up(s, lower, 1) == -1 && vlan_is(name, 1, lower),
	    "port 1 again: refused, the device exists and is kept");
	/*
	 * All or nothing: a VLAN device cannot come up on a lower device
	 * that is down (ENETDOWN), the last step; the device made before it
	 * is removed.
	 */
	vlan_name(name, lower, 2);
	errno = 0;
	tally_check(if_down(s, lower) == 0 && net_port_up(s, lower, 2) == -1 &&
	    errno == ENETDOWN && !vlan_is(name, 2, lower) &&
	    if_nametoindex(name) == 0,
	    "port 2, the lower down: refused, and no device left");
	tally_check(net_if_up(s, lower) == 0 && net_port_up(s, lower, 2) == 0 &&
	    vlan_is(name, 2, lower),
	    "port 2, the lower up again: a port");
	/* dev.vm's: a link of the net VM's, out of the ports' prefix. */
	vlan_name(name, lower, NET_TAG_UPLINK);
	tally_check(strcmp(name, NET_UPLINK_DEV) == 0 &&
	    net_port_up(s, lower, NET_TAG_UPLINK) == 0 &&
	    vlan_is(name, NET_TAG_UPLINK, lower) && if_addr(name) == 0 &&
	    !if_is_up(name) && net_port_down(s, lower, NET_TAG_UPLINK) == 0 &&
	    if_nametoindex(name) == 0,
	    "dev.vm's tag: " NET_UPLINK_DEV ", VID %u on the lower, no address, "
	    "down; gone at its DEL", (unsigned)NET_TAG_UPLINK);
	test_stats_live(lower);
	test_port_down(s, lower);
	test_port_serve(s, lower);
	test_agent(s, lower);
	test_cage(s, lower);
	tally_check(net_port_up(s, "swmnone", 2) == -1,
	    "a port on a lower device that is not there: refused");
	(void)close(s);
}

/*
 * A tap named name left persistent, no fd attached (on), or taken back and
 * gone (off).  Only such a one tells IFF_TUN_EXCL: a second open of a name
 * still attached is EBUSY without the flag too.  0, or -1.
 */
static int
tap_persist(const char *name, int on)
{
	struct ifreq	ifr;
	int		fd, rv;

	if ((fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) == -1)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	rv = ioctl(fd, TUNSETIFF, &ifr) == 0 &&
	    ioctl(fd, TUNSETPERSIST, on) == 0 ? 0 : -1;
	(void)close(fd);
	return (rv);
}

/*
 * An open of index's tap, one of its name left persistent: EBUSY, no fd,
 * never attached to; the one left taken back after.
 */
static int
tap_open_busy(uint32_t index)
{
	struct net_tap	again;
	int		busy;

	(void)net_tap_plan(index, &again);
	if (tap_persist(again.ifname, 1) != 0)
		return (0);
	errno = 0;
	busy = net_tap_open(&again) == -1 && errno == EBUSY &&
	    again.fd == -1;
	return (tap_persist(again.ifname, 0) == 0 &&
	    if_nametoindex(again.ifname) == 0 && busy);
}

/*
 * The net VM's links (net_agent_links) and which wired NIC carries
 * (net_agent_wired), in the throwaway netns test_privileged made: veth
 * ends as the net VM's devices, their peers in a second netns, where
 * each peer's state is each cable.  The trunk by its MAC; two wired, two
 * radios, each kept; the wired one with carrier carries, the one that
 * does holds while it has carrier, or while it cannot be read.
 */
static int
links_up(int fd, const char *name, int up)
{
	unsigned int	i = if_nametoindex(name);

	return (i != 0 && nl_link_up(fd, (int)i, up) == 0 ? 0 : -1);
}

/* Peer p in the far netns, its cable, plugged or not: 0, or -1. */
static int
links_cable(int home, int far, const char *p, int in)
{
	int	fd, rc;

	if (setns(far, CLONE_NEWNET) != 0)
		return (-1);
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	rc = fd >= 0 ? links_up(fd, p, in) : -1;
	if (fd >= 0)
		(void)close(fd);
	if (setns(home, CLONE_NEWNET) != 0)
		abort();
	return (rc);
}

/*
 * net_agent_wired asked ticks times in a row, cur kept as it says,
 * dev.vm's link first while links_first.
 */
static int	links_first;

static const char *
links_ticks(const struct net_links *l, const char *cur, int ticks)
{
	int	out = 0;

	while (ticks-- > 0)
		cur = net_agent_wired(l, cur, &out, links_first);
	return (cur);
}

static void
test_links(void)
{
	static const uint8_t	 tmac[] = NET_TRUNK_MAC;
	static const char *const dev[] = { "eth0", "eth1", "eth2", "wlan0",
				    "wlan1" };
	static struct net_links	 l;
	char			 p[IFNAMSIZ];
	size_t			 i;
	int			 fd, s, home, far, ok = 1;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	home = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	far = -1;
	if (fd >= 0 && s >= 0 && home >= 0 && unshare(CLONE_NEWNET) == 0) {
		far = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
		if (setns(home, CLONE_NEWNET) != 0)
			abort();
	}
	if (far < 0) {
		fprintf(stderr, "  skip: no second netns; links not run\n");
		skips++;
		(void)close(fd);
		(void)close(s);
		(void)close(home);
		return;
	}
	for (i = 0; ok && i < sizeof(dev) / sizeof(dev[0]); i++) {
		(void)snprintf(p, sizeof(p), "p%zu", i);
		ok = nl_veth_add(fd, p, dev[i], i == 0 ? tmac : NULL) == 0 &&
		    nl_link_move(fd, (int)if_nametoindex(p), far, p) == 0 &&
		    links_up(fd, dev[i], 1) == 0;
	}
	tally_check(ok && net_agent_links(s, &l) == 0 &&
	    strcmp(l.trunk, "eth0") == 0 && l.nwired == 2 &&
	    strcmp(l.wired[0], "eth1") == 0 &&
	    strcmp(l.wired[1], "eth2") == 0 && l.nradio == 2 &&
	    strcmp(l.radio[0], "wlan0") == 0 &&
	    strcmp(l.radio[1], "wlan1") == 0,
	    "links: the trunk by its MAC; both wired and both radios kept");
	tally_check(links_cable(home, far, "p2", 1) == 0 &&
	    strcmp(links_ticks(&l, "eth1", NET_AGENT_HOLD - 1), "eth1") == 0 &&
	    strcmp(links_ticks(&l, "eth1", NET_AGENT_HOLD), "eth2") == 0 &&
	    strcmp(links_ticks(&l, "", 1), "eth2") == 0,
	    "links: the first wired's cable out, the second's in: the second "
	    "carries once the first has had none NET_AGENT_HOLD ticks; none "
	    "yet, at once");
	tally_check(links_cable(home, far, "p1", 1) == 0 &&
	    strcmp(links_ticks(&l, "eth2", NET_AGENT_HOLD), "eth2") == 0 &&
	    strcmp(links_ticks(&l, "", 1), "eth1") == 0,
	    "links: both cables in: the one that carries holds; none yet, "
	    "the first");
	tally_check(links_cable(home, far, "p2", 0) == 0 &&
	    strcmp(links_ticks(&l, "eth2", NET_AGENT_HOLD), "eth1") == 0,
	    "links: its cable out: the other one with carrier carries");
	tally_check(links_cable(home, far, "p1", 0) == 0 &&
	    strcmp(links_ticks(&l, "eth1", NET_AGENT_HOLD), "eth1") == 0,
	    "links: no cable in: the one that carried stays");
	tally_check(links_cable(home, far, "p2", 1) == 0 &&
	    links_up(fd, "eth1", 0) == 0 &&
	    strcmp(links_ticks(&l, "eth1", NET_AGENT_HOLD), "eth1") == 0,
	    "links: its carrier not read, the link down: it holds");
	/* dev.vm's link, the last wired one: its carrier dev.vm's word. */
	ok = nl_veth_add(fd, "p5", NET_UPLINK_DEV, NULL) == 0 &&
	    nl_link_move(fd, (int)if_nametoindex("p5"), far, "p5") == 0 &&
	    links_up(fd, NET_UPLINK_DEV, 1) == 0 &&
	    links_cable(home, far, "p5", 1) == 0;
	(void)strlcpy(l.wired[l.nwired++], NET_UPLINK_DEV, IFNAMSIZ);
	ok = ok && net_dhcp_carrier(NET_UPLINK_DEV) == 0;
	net_dhcp_devvm(1);
	tally_check(ok && net_dhcp_carrier(NET_UPLINK_DEV) == 1,
	    "links: dev.vm's down until dev.vm says its adapter up, then its "
	    "carrier");
	tally_check(links_up(fd, "eth1", 1) == 0 &&
	    strcmp(links_ticks(&l, NET_UPLINK_DEV, 1), "eth2") == 0,
	    "links: dev.vm's carries: a NIC with carrier takes it at once");
	links_first = 1;
	tally_check(strcmp(links_ticks(&l, "eth2", 1), NET_UPLINK_DEV) == 0 &&
	    strcmp(links_ticks(&l, NET_UPLINK_DEV, NET_AGENT_HOLD),
	    NET_UPLINK_DEV) == 0 && strcmp(links_ticks(&l, "", 1),
	    NET_UPLINK_DEV) == 0,
	    "links: dev.vm's first: it takes the uplink from a NIC at once, "
	    "and holds");
	links_first = 0;
	tally_check(links_cable(home, far, "p2", 0) == 0 &&
	    strcmp(links_ticks(&l, "eth2", NET_AGENT_HOLD), NET_UPLINK_DEV) ==
	    0 && strcmp(links_ticks(&l, NET_UPLINK_DEV, NET_AGENT_HOLD),
	    NET_UPLINK_DEV) == 0,
	    "links: no NIC's cable in: dev.vm's carries, and holds");
	net_dhcp_devvm(0);
	tally_check(net_dhcp_carrier(NET_UPLINK_DEV) == 0 &&
	    nl_link_del(fd, NET_UPLINK_DEV) == 0 &&
	    net_dhcp_carrier(NET_UPLINK_DEV) == 0,
	    "links: dev.vm's adapter down, or its port gone: no carrier");
	l.nwired--;
	tally_check(nl_link_del(fd, "eth0") == 0 &&
	    net_agent_links(s, &l) == -1 && l.nwired == 2,
	    "links: no trunk: -1, the NICs listed all the same");
	(void)close(far);
	(void)close(home);
	(void)close(s);
	(void)close(fd);
}

static void
test_privileged(void)
{
	struct net_tap	nt;

	if (geteuid() != 0) {
		/*
		 * No privilege: opening the tap must fail cleanly.  This is
		 * the failure path, and it leaves nothing behind.  Then the
		 * rest as a user who owns a namespace of its own, where
		 * CAP_NET_ADMIN is ours: a user, not root, runs it all.
		 */
		(void)net_tap_plan(3, &nt);
		tally_check(net_tap_open(&nt) == -1 && nt.fd == -1,
		    "open: a tap without CAP_NET_ADMIN is refused");
		if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) {
			fprintf(stderr, "  skip: no user namespace (%s); live "
			    "tap not run\n", strerror(errno));
			skips++;
			return;
		}
	} else if (unshare(CLONE_NEWNET) != 0) {
		/* Root: a throwaway netns, so the host is never touched. */
		fprintf(stderr, "  skip: no netns; live tap not run\n");
		skips++;
		return;
	}

	(void)net_tap_plan(7, &nt);
	tally_check(net_tap_open(&nt) == 0 && nt.fd >= 0,
	    "open: the tap is created");
	tally_check(if_nametoindex(nt.ifname) != 0,
	    "open: the interface exists");
	tally_check(if_addr(nt.ifname) == nt.host_addr,
	    "open: the host end carries its /30 address");
	tally_check(if_is_up(nt.ifname), "open: the host end is up");
	tally_check(if_rpfilter(nt.ifname) == '1',
	    "open: strict rp_filter is set on the tap (anti-spoof)");
	tally_check(if_disable_ipv6(nt.ifname) != '0',
	    "open: IPv6 is disabled on the tap (no unfiltered v6 path)");
	tally_check(tap_open_busy(8),
	    "open: a tap of that name left persistent: EBUSY, never attached "
	    "to (IFF_TUN_EXCL)");

	tally_check(net_ip_forward(1) == 0 && forward_reads('1'),
	    "forward: ip_forward is enabled");

	test_ports(nt.ifname);

	net_tap_close(&nt);
	tally_check(nt.fd == -1 && if_nametoindex(nt.ifname) == 0,
	    "close: the interface is gone");
	net_tap_close(&nt);		/* idempotent */
	test_links();
}

/*
 * The time socket's record into NET_TIME (net_agent_time), and the
 * socket's two ends shut as the agent and swm-ntp shut them: the one way
 * each takes fails.
 */
static void
test_agent_time(void)
{
	struct net_agent	a;
	struct bus_net_time	r;
	struct bus_msg		out;
	uint8_t			big[sizeof(r) + 1];
	int			sv[2];
	char			c = 'x';

	memset(&a, 0, sizeof(a));
	a.lower = "eth0";
	a.say = agent_say;
	a.peer_minor = BUS_MINOR_NET_TIME;
	r.op = BUS_NET_TIME_STEP;
	r.ns = (uint64_t)-181000000000LL;
	tally_check(net_agent_time(&a, &r, sizeof(r), &out) == 1 &&
	    out.hdr.type == BUS_MSG_NET_TIME &&
	    out.hdr.len == sizeof(out.u.net_time) &&
	    out.u.net_time.op == BUS_NET_TIME_STEP &&
	    (int64_t)out.u.net_time.ns == -181000000000LL,
	    "time: a STEP of -181 s: NET_TIME, as it came");
	memset(big, 0, sizeof(big));
	memcpy(big, &r, sizeof(r));
	said[0] = '\0';
	tally_check(net_agent_time(&a, big, sizeof(big), &out) == 0 &&
	    out.hdr.type == 0 && strstr(said, "another length") != NULL,
	    "time: a record a byte long: none sent, said");
	tally_check(net_agent_time(&a, big, sizeof(r) - 1, &out) == 0,
	    "time: a record a byte short: none sent");
	r.op = 3;
	said[0] = '\0';
	tally_check(net_agent_time(&a, &r, sizeof(r), &out) == 0 &&
	    strstr(said, "another op") != NULL, "time: op 3: none, said");
	r.op = BUS_NET_TIME_OFFSET;
	a.peer_minor = BUS_MINOR_NET_TIME - 1;
	said[0] = '\0';
	tally_check(net_agent_time(&a, &r, sizeof(r), &out) == 0 &&
	    strstr(said, "takes none") != NULL,
	    "time: a compositor at minor 2: none sent, said");
	said[0] = '\0';
	tally_check(net_agent_time(&a, &r, 0, &out) == 0 &&
	    strstr(said, "another length") != NULL,
	    "time: a record of no bytes: none sent, said -- never taken for "
	    "EOF, which is POLLHUP");
	errno = EBADF;
	tally_check(net_agent_time(&a, &r, -1, &out) == -1,
	    "time: a failed read: the net VM stops");
	errno = EINTR;
	tally_check(net_agent_time(&a, &r, -1, &out) == 0,
	    "time: EINTR: nothing, and on");
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
		tally_check(0, "time: socketpair");
		return;
	}
	(void)shutdown(sv[0], SHUT_RD);		/* swm-ntp's */
	(void)shutdown(sv[1], SHUT_WR);		/* the agent's */
	tally_check(send(sv[1], &c, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == -1 &&
	    errno == EPIPE, "time: the agent's end writes nothing");
	tally_check(recv(sv[0], &c, 1, MSG_DONTWAIT) == 0,
	    "time: swm-ntp's end reads nothing");
	tally_check(send(sv[0], &r, sizeof(r), MSG_DONTWAIT) ==
	    (ssize_t)sizeof(r) && recv(sv[1], big, sizeof(big), 0) ==
	    (ssize_t)sizeof(r), "time: swm-ntp to the agent, a record");
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * The Wi-Fi records: PID 1's SCAN and LINK onto the bus at minor 10, refused
 * below it and when they do not validate; a JOIN from the bus down PID 1's
 * socket whole, or dropped with no card.
 */
static void
test_agent_wifi(void)
{
	static struct net_agent_rec	r, got;
	struct net_agent		a;
	static struct bus_msg		in, out;
	int				sv[2];

	memset(&a, 0, sizeof(a));
	a.lower = "eth0";
	a.say = agent_say;
	a.peer_minor = BUS_MINOR_NET_WIFI;
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_WIFI_LINK;
	r.u.link.state = BUS_WIFI_LINK_OFF;
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 1 &&
	    out.hdr.type == BUS_MSG_NET_WIFI_LINK &&
	    out.u.net_wifi_link.state == BUS_WIFI_LINK_OFF,
	    "wifi: a LINK from PID 1 onto the bus");
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_WIFI_SCAN;
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 1 &&
	    out.hdr.type == BUS_MSG_NET_WIFI_SCAN && out.u.net_wifi_scan.n == 0,
	    "wifi: a SCAN of none onto the bus");
	r.u.scan.n = BUS_WIFI_SCAN_MAX + 1;
	said[0] = '\0';
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 0 &&
	    strstr(said, "refused") != NULL,
	    "wifi: a SCAN the bus refuses: none sent, said");
	r.u.scan.n = 0;
	a.peer_minor = BUS_MINOR_NET_WIFI - 1;
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 0,
	    "wifi: a compositor below minor 10: none sent");
	a.peer_minor = BUS_MINOR_NET_WIFI;
	tally_check(net_agent_rec(&a, &r, sizeof(r) - 1, &out) == 0,
	    "wifi: a record of another length: none sent");
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_UPLINK;
	r.u.uplink.state = BUS_NET_UPLINK_LEASE;
	r.u.uplink.addr = htonl(0xc0a80154);
	r.u.uplink.kind = BUS_NET_UPLINK_WIFI;
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 1 &&
	    out.hdr.type == BUS_MSG_NET_UPLINK &&
	    out.u.net_uplink.state == BUS_NET_UPLINK_LEASE &&
	    out.u.net_uplink.addr == htonl(0xc0a80154),
	    "uplink: a lease from PID 1 onto the bus, its address with it");
	r.u.uplink.state = BUS_NET_UPLINK_LEASE + 1;
	said[0] = '\0';
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 0 &&
	    strstr(said, "refused") != NULL,
	    "uplink: a state the bus refuses: none sent, said");
	r.u.uplink.state = BUS_NET_UPLINK_NONE;
	r.u.uplink.addr = 0;
	r.u.uplink.kind = 0;
	a.peer_minor = BUS_MINOR_NET_UPLINK - 1;
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 0,
	    "uplink: a compositor below minor 10: none sent");
	a.peer_minor = BUS_MINOR_NET_WIFI;

	memset(&in, 0, sizeof(in));
	in.hdr.type = BUS_MSG_NET_WIFI_JOIN;
	in.u.net_wifi_join.kind = BUS_WIFI_JOIN_SAE;
	in.u.net_wifi_join.ssid_len = 4;
	memcpy(in.u.net_wifi_join.ssid, "home", 4);
	in.u.net_wifi_join.key_len = 8;
	memcpy(in.u.net_wifi_join.key, "password", 8);
	a.card = 0;
	said[0] = '\0';
	tally_check(net_agent_msg(&a, &in, &out) == 0 &&
	    strstr(said, "no card") != NULL &&
	    strstr(said, "password") == NULL && strstr(said, "home") == NULL,
	    "wifi: a JOIN and no card: dropped, said, neither key nor SSID");
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
		tally_check(0, "wifi: socketpair");
		return;
	}
	a.card = 1;
	a.uplink = sv[0];
	tally_check(net_agent_msg(&a, &in, &out) == 0 &&
	    recv(sv[1], &got, sizeof(got), MSG_DONTWAIT) ==
	    (ssize_t)sizeof(got) && got.type == BUS_MSG_NET_WIFI_JOIN &&
	    memcmp(&got.u.join, &in.u.net_wifi_join, sizeof(got.u.join)) == 0,
	    "wifi: a JOIN to PID 1, whole");
	in.u.net_wifi_join.key_len = 7;
	tally_check(net_agent_msg(&a, &in, &out) == 0 &&
	    recv(sv[1], &got, sizeof(got), MSG_DONTWAIT) == -1,
	    "wifi: a JOIN the bus refuses: nothing to PID 1");
	(void)close(sv[1]);
	in.u.net_wifi_join.key_len = 8;
	tally_check(net_agent_msg(&a, &in, &out) == -1,
	    "wifi: PID 1's socket gone: the net VM stops");
	(void)close(sv[0]);
	explicit_bzero(&in, sizeof(in));

	/* dev.vm's adapter: to PID 1 whole, a card or none. */
	in.hdr.type = BUS_MSG_NET_DEVVM_LINK;
	memcpy(in.u.dev_link.mac, "\x02\x11\x22\x33\x44\x55", 6);
	in.u.dev_link.carrier = 1;
	in.u.dev_link.mbps = 1000;
	a.card = 0;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
		tally_check(0, "dev.vm: socketpair");
		return;
	}
	a.uplink = sv[0];
	tally_check(net_agent_msg(&a, &in, &out) == 0 &&
	    recv(sv[1], &got, sizeof(got), MSG_DONTWAIT) ==
	    (ssize_t)sizeof(got) && got.type == BUS_MSG_NET_DEVVM_LINK &&
	    memcmp(&got.u.devvm, &in.u.dev_link, sizeof(got.u.devvm)) == 0,
	    "dev.vm: its link to PID 1, whole, with no card");
	in.u.dev_link.carrier = 2;
	tally_check(net_agent_msg(&a, &in, &out) == 0 &&
	    recv(sv[1], &got, sizeof(got), MSG_DONTWAIT) == -1,
	    "dev.vm: a link the bus refuses: nothing to PID 1");
	(void)close(sv[0]);
	(void)close(sv[1]);
	explicit_bzero(&got, sizeof(got));
}

/*
 * The counters PID 1 reads (F5's network top), one link's: the uplink's
 * own; a port's VLAN's swapped to the session's rx and tx; a link with no
 * index or no IFLA_STATS64 none.  The live read is test_stats_live's.
 * Then a STATS onto the bus at minor 13, none below.
 */
/* dir/path made, each part a directory. */
static void
mkpath(const char *dir, const char *path)
{
	char	p[PATH_MAX], *s;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, path);
	for (s = p + strlen(dir) + 1; (s = strchr(s, '/')) != NULL; s++) {
		*s = '\0';
		if (mkdir(p, 0755) != 0 && errno != EEXIST)
			err(1, "mkdir %s", p);
		*s = '/';
	}
	if (mkdir(p, 0755) != 0 && errno != EEXIST)
		err(1, "mkdir %s", p);
}

/* A link under dir, path, to what. */
static void
mklink(const char *dir, const char *path, const char *what)
{
	char	p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", dir, path);
	if (symlink(what, p) != 0)
		err(1, "%s", p);
}

/* A network device name under sys, its device dev (NULL: none). */
static void
mknet(const char *sys, const char *name, const char *dev)
{
	char	p[PATH_MAX], to[PATH_MAX];

	(void)snprintf(p, sizeof(p), "class/net/%s", name);
	mkpath(sys, p);
	if (dev == NULL)
		return;
	(void)snprintf(p, sizeof(p), "class/net/%s/device", name);
	(void)snprintf(to, sizeof(to), "../../../devices/%s", dev);
	mklink(sys, p, to);
}

/* A device under sys, on bus. */
static void
mkdev(const char *sys, const char *dev, const char *bus)
{
	char	p[PATH_MAX], to[PATH_MAX];

	(void)snprintf(p, sizeof(p), "devices/%s", dev);
	mkpath(sys, p);
	(void)snprintf(p, sizeof(p), "devices/%s/subsystem", dev);
	(void)snprintf(to, sizeof(to), "../../bus/%s", bus);
	mklink(sys, p, to);
}

static int
rm_one(const char *path, const struct stat *st, int flag, struct FTW *f)
{
	return (remove(path));
}

/* A made sysfs: in the build tree, beside this test; removed by rm_sys. */
static void
mk_sys(char *sys, size_t len)
{
	char	self[PATH_MAX], *slash;
	ssize_t	n;

	if ((n = readlink("/proc/self/exe", self, sizeof(self) - 1)) < 0)
		err(1, "/proc/self/exe");
	self[n] = '\0';
	if ((slash = strrchr(self, '/')) != NULL)
		*slash = '\0';
	if (snprintf(sys, len, "%s/net-nics.XXXXXX", self) >= (int)len)
		errx(1, "%s: too long a path", self);
	if (mkdtemp(sys) == NULL)
		err(1, "mkdtemp %s", sys);
}

static void
rm_sys(const char *sys)
{
	if (nftw(sys, rm_one, 16, FTW_DEPTH | FTW_PHYS) != 0)
		warn("%s: left", sys);
}

/*
 * The net VM's NICs as net_sys reads them (net_agent_nics), on a sysfs
 * made here: the trunk's virtio device, a VLAN, lo, a function off bus 0,
 * one off domain 0 and one on a slot the VMM gives no -A function (its
 * own, 01, or past -A's) are no NIC's; each PCI function's netdev by its
 * function, not its name; at most max, the lowest.
 */
static void
test_agent_nics(void)
{
	char		sys[PATH_MAX];
	struct net_nic	nic[BUS_NET_STATS_NICS];
	int		n;

	mk_sys(sys, sizeof(sys));
	tally_check(net_agent_nics(sys, nic, BUS_NET_STATS_NICS) == 0,
	    "nics: no class/net: none");
	mkdev(sys, "virtio0", "virtio");
	mkdev(sys, "0000:00:02.0", "pci");
	mkdev(sys, "0000:00:02.1", "pci");
	mkdev(sys, "0000:00:04.0", "pci");
	mkdev(sys, "0000:01:00.0", "pci");
	mkdev(sys, "0001:00:05.0", "pci");
	mkdev(sys, "0000:00:01.0", "pci");	/* a slot the VMM's own */
	mkdev(sys, "0000:00:0a.0", "pci");	/* past -A's slots */
	mknet(sys, "eth0", "virtio0");
	mknet(sys, "eth0.1", NULL);
	mknet(sys, "lo", NULL);
	mknet(sys, "wlan0", "0000:00:04.0");
	mknet(sys, "eth2", "0000:00:02.1");
	mknet(sys, "eth1", "0000:00:02.0");
	mknet(sys, "eth3", "0000:01:00.0");
	mknet(sys, "eth4", "0001:00:05.0");
	mknet(sys, "eth5", "0000:00:01.0");
	mknet(sys, "eth6", "0000:00:0a.0");
	n = net_agent_nics(sys, nic, BUS_NET_STATS_NICS);
	tally_check(n == 3 && strcmp(nic[0].name, "eth1") == 0 &&
	    nic[0].at == (2 << 3) && strcmp(nic[1].name, "eth2") == 0 &&
	    nic[1].at == (2 << 3 | 1) && strcmp(nic[2].name, "wlan0") == 0 &&
	    nic[2].at == (4 << 3),
	    "nics: each PCI function's netdev by its function; no trunk, "
	    "VLAN, lo, other bus or domain, or slot not -A's");
	n = net_agent_nics(sys, nic, 2);
	tally_check(n == 2 && strcmp(nic[0].name, "eth1") == 0 &&
	    strcmp(nic[1].name, "eth2") == 0,
	    "nics: at most max, the lowest functions");
	rm_sys(sys);
}

/*
 * F5's NIC rows end to end: the monitor's list of the trunk's functions
 * (dev_net_trunk, from -A), the net VM's devices (net_agent_nics), and
 * the relay's match (net_relay_nic).  Two identical dual-port cards, the
 * first one group of two functions, the second's ports two groups; a
 * Wi-Fi card between; the first card's second port with no netdev, a
 * duplicate of its ids after it: its row "-", no other row moved.  A
 * card's other function, not a NIC's, no row.
 */
static void
test_nic_rows(void)
{
	static const struct {
		const char	*addr;
		unsigned int	 cls;
	} fn[] = {
		{ "0000:03:00.0", 0x020000 }, { "0000:03:00.1", 0x020000 },
		{ "0000:04:00.0", 0x028000 }, { "0000:05:00.0", 0x020000 },
		{ "0000:05:00.1", 0x020000 }, { "0000:05:00.2", 0x0c0330 },
	};
	static const char	*fns = "0000:03:00.0,0000:03:00.1,0000:04:00.0,"
				    "0000:05:00.0,0000:05:00.1,0000:05:00.2";
	struct gpu_fn		 f[6], g[VFIO_FN_MAX];
	struct dev_box		 box, box8;
	struct helper_net_card	 card[HELPER_NET_NICS];
	uint32_t		 at[HELPER_NET_NICS];
	struct net_nic		 nic[BUS_NET_STATS_NICS];
	struct net_relay	 r;
	char			 sys[PATH_MAX];
	uint32_t		 n, i;
	int			 nn, k[5];

	memset(f, 0, sizeof(f));
	memset(&box, 0, sizeof(box));
	memset(&box8, 0, sizeof(box8));
	for (i = 0; i < 6; i++) {
		(void)strlcpy(f[i].addr, fn[i].addr, sizeof(f[i].addr));
		f[i].vendor = 0x8086;
		f[i].device = fn[i].cls == 0x028000 ? 0x2723 : 0x15f3;
		f[i].cls = fn[i].cls;
	}
	box.fn = f;
	box.n = 6;
	n = dev_net_trunk(&box, fns, card, at);
	tally_check(n == 5 && strcmp(card[0].name, "0000:03:00.0") == 0 &&
	    at[0] == (2 << 3) && at[1] == (2 << 3 | 1) &&
	    at[2] == (3 << 3) && card[2].device == 0x2723 &&
	    at[3] == (4 << 3) && at[4] == (4 << 3 | 1) &&
	    strcmp(card[4].name, "0000:05:00.1") == 0,
	    "rows: a function each, where the VMM puts it; the USB "
	    "function none");
	tally_check(dev_net_trunk(&box, "0000:03:00.0,0000:03:00.0", card,
	    at) == 0 && dev_net_trunk(&box, "", card, at) == 0,
	    "rows: a list the VMM refuses, or none: no row");
	/* The most the VMM takes, eight one-port cards: a row each. */
	memset(g, 0, sizeof(g));
	for (i = 0; i < VFIO_FN_MAX; i++) {
		(void)snprintf(g[i].addr, sizeof(g[i].addr), "0000:%02x:00.0",
		    0x10 + i);
		g[i].cls = 0x020000;
	}
	box8.fn = g;
	box8.n = VFIO_FN_MAX;
	n = dev_net_trunk(&box8, "0000:10:00.0,0000:11:00.0,0000:12:00.0,"
	    "0000:13:00.0,0000:14:00.0,0000:15:00.0,0000:16:00.0,"
	    "0000:17:00.0", card, at);
	tally_check(n == VFIO_FN_MAX && at[0] == (VFIO_SLOT << 3) &&
	    at[7] == ((VFIO_SLOT + 7) << 3) &&
	    strcmp(card[7].name, "0000:17:00.0") == 0,
	    "rows: the VMM's most functions, a row each");
	tally_check(dev_net_trunk(&box8, "0000:10:00.0,0000:11:00.0,"
	    "0000:12:00.0,0000:13:00.0,0000:14:00.0,0000:15:00.0,"
	    "0000:16:00.0,0000:17:00.0,0000:18:00.0", card, at) == 0,
	    "rows: past the VMM's most: none");
	/* The NUC's: its Wi-Fi at 00:14.3 alone, function 0 in the guest. */
	(void)strlcpy(g[0].addr, "0000:00:14.3", sizeof(g[0].addr));
	g[0].cls = 0x028000;
	(void)strlcpy(g[1].addr, "0000:59:00.0", sizeof(g[1].addr));
	box8.n = 2;
	n = dev_net_trunk(&box8, "0000:00:14.3,0000:59:00.0", card, at);
	tally_check(n == 2 && at[0] == (VFIO_SLOT << 3) &&
	    at[1] == ((VFIO_SLOT + 1) << 3) &&
	    strcmp(card[0].name, "0000:00:14.3") == 0,
	    "rows: a function alone at .3 is its slot's function 0");
	n = dev_net_trunk(&box, fns, card, at);

	mk_sys(sys, sizeof(sys));
	mkdev(sys, "0000:00:02.0", "pci");
	mkdev(sys, "0000:00:02.1", "pci");	/* no netdev */
	mkdev(sys, "0000:00:03.0", "pci");
	mkdev(sys, "0000:00:04.0", "pci");
	mkdev(sys, "0000:00:04.1", "pci");
	mknet(sys, "eth0", "0000:00:02.0");
	mknet(sys, "wlan0", "0000:00:03.0");
	mknet(sys, "eth1", "0000:00:04.0");
	mknet(sys, "eth2", "0000:00:04.1");
	nn = net_agent_nics(sys, nic, BUS_NET_STATS_NICS);
	rm_sys(sys);
	memset(&r, 0, sizeof(r));
	net_relay_trunk(&r, 7);
	net_agent_stats("swmnone", "", nic, nn, 1, &r.stats);
	r.nstats = 1;
	for (i = 0; i < 5; i++)
		k[i] = net_relay_nic(&r, 7, at[i]);
	tally_check(nn == 4 && k[0] >= 0 && strcmp(nic[k[0]].name, "eth0") == 0 &&
	    k[1] == -1 && k[2] >= 0 && strcmp(nic[k[2]].name, "wlan0") == 0 &&
	    k[3] >= 0 && strcmp(nic[k[3]].name, "eth1") == 0 &&
	    k[4] >= 0 && strcmp(nic[k[4]].name, "eth2") == 0,
	    "rows: each its own function's device; a port with none \"-\", "
	    "the identical card after it its own");
	tally_check(net_relay_nic(&r, 6, at[0]) == -1,
	    "rows: NET_STATUS of another trunk: no counters");
}

static void
test_agent_stats(void)
{
	static struct net_agent_rec	r;
	static struct bus_msg		out;
	struct net_agent		a;
	struct nl_link			l;
	struct bus_net_count		c;

	memset(&l, 0, sizeof(l));
	l.index = 3;
	l.counted = 1;
	l.rx_bytes = 5000;
	l.tx_bytes = 600;
	l.rx_pkts = 50;
	l.tx_pkts = 6;
	l.drops = 3;
	tally_check(net_agent_count(&l, 0, &c) == 0 && c.ifindex == 3 &&
	    c.rx_bytes == 5000 && c.tx_bytes == 600 && c.rx_pkts == 50 &&
	    c.tx_pkts == 6 && c.drops == 3,
	    "stats: the uplink's own, its drops both ways");
	tally_check(net_agent_count(&l, 1, &c) == 0 && c.ifindex == 3 &&
	    c.rx_bytes == 600 && c.tx_bytes == 5000 && c.rx_pkts == 6 &&
	    c.tx_pkts == 50 && c.drops == 3,
	    "stats: a port's, as the session sees it");
	l.counted = 0;
	tally_check(net_agent_count(&l, 0, &c) == -1 && c.ifindex == 0,
	    "stats: no IFLA_STATS64: none");
	l.counted = 1;
	l.index = 0;
	tally_check(net_agent_count(&l, 0, &c) == -1, "stats: no index: none");

	memset(&a, 0, sizeof(a));
	a.lower = "eth0";
	a.say = agent_say;
	a.peer_minor = BUS_MINOR_NET_STATS;
	r.type = BUS_MSG_NET_STATS;
	net_agent_stats("swmnone", "swmnone", NULL, 0, 9, &r.u.stats);
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 1 &&
	    out.hdr.type == BUS_MSG_NET_STATS && out.u.net_stats.ms == 9,
	    "stats: a STATS from PID 1 onto the bus");
	a.peer_minor = BUS_MINOR_NET_STATS - 1;
	said[0] = '\0';
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 0 &&
	    said[0] == '\0', "stats: a compositor below minor 13: none "
	    "sent, unsaid");
	a.peer_minor = BUS_MINOR_NET_STATS;
	r.u.stats.uplink = 2;
	tally_check(net_agent_rec(&a, &r, sizeof(r), &out) == 0 &&
	    strstr(said, "refused") != NULL,
	    "stats: one the bus refuses: none sent, said");
}

#define C0	1000000ULL	/* the carrier rows' clock, in ms */

/*
 * A carrier's line: the first reading said at once; a change said
 * at once past the quiet; flaps inside it counted, and one line at its
 * end with the state then; no change, no line.
 */
static void
test_carrier(void)
{
	struct net_carrier_line	c;
	uint64_t		q = C0 + NET_CARRIER_LINE_MS;

	net_carrier_line_init(&c);
	tally_check(c.state == NET_CARRIER_NONE && c.changes == 0,
	    "carrier: init: no reading, no change");
	tally_check(net_carrier_line(&c, 1, C0) == 1 && c.state == 1 &&
	    c.changes == 0, "carrier: the first reading: said, no change");
	tally_check(net_carrier_line(&c, 1, C0 + 1000) == 0,
	    "carrier: the same reading: nothing said");
	tally_check(net_carrier_line(&c, 0, C0 + 2000) == 0 &&
	    net_carrier_line(&c, 1, C0 + 3000) == 0 &&
	    net_carrier_line(&c, 0, q - 1) == 0 && c.changes == 3,
	    "carrier: flaps inside the quiet: counted, not said");
	tally_check(net_carrier_line(&c, 0, q) == 1 && c.state == 0 &&
	    c.changes == 3,
	    "carrier: the quiet's end: one line, the state then");
	tally_check(net_carrier_line(&c, 0, q + 2 * NET_CARRIER_LINE_MS) == 0,
	    "carrier: no change since: nothing said");
	tally_check(net_carrier_line(&c, -1,
	    q + 2 * NET_CARRIER_LINE_MS) == 1 &&
	    c.state == -1 && c.changes == 4,
	    "carrier: a change past the quiet: said at once, a link gone too");
}

int
main(void)
{
	tally_unplanned();
	test_plan();
	test_add_ok();
	test_port_serve_refused();
	test_agent_pid1();
	test_agent_time();
	test_agent_wifi();
	test_agent_stats();
	test_agent_nics();
	test_nic_rows();
	test_privileged();
	test_carrier();
	if (skips > 0 && getenv("FAIL_ON_SKIP") != NULL &&
	    strcmp(getenv("FAIL_ON_SKIP"), "1") == 0)
		return (1);
	return (tally_done());
}
