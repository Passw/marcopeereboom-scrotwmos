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
 * test_net_uplink -- the net VM's uplink maker (lib/libsession/
 * net_uplink.c) on real links, in a network and mount namespace of the
 * test's own -- a user namespace too when not root -- with sysfs mounted
 * for that netns.  The links are made with the same netlink builder
 * (net_nl.h).  The table of links the check refuses; then a veth's end
 * made the uplink: gone from this netns, alone with a lo that is down in
 * its own, IPv6 and GRO off, MTU 1500; the filter frame by frame from the
 * other end; its own frames not read back; and the netns gone with the
 * socket.  No user namespace, no veth: a skip, which FAIL_ON_SKIP=1
 * makes the failure.
 */

#define _GNU_SOURCE	/* unshare, setns */

#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_trunk.h"
#include "lib/libsession/net_uplink.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <linux/ethtool.h>
#include <linux/if_link.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <linux/veth.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures, tests, skips;
static int	nl;			/* NETLINK_ROUTE, this netns */
static uint32_t	seq = 1;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define SKIP(why) do {							\
	fprintf(stderr, "  skip: %s\n", (why));				\
	skips++;							\
} while (0)

#define ETH_EXP	0x88b5		/* IEEE local experimental ethertype */

static const uint8_t	mac_up[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t	mac_other[6] = { 0x52, 0x54, 0x00, 0x99, 0x99, 0x99 };
static const uint8_t	mac_bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t	mac_mcast[6] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x01 };

/* A link of kind, with a veth's peer when peer is not NULL.  0 or -1. */
static int
link_add(const char *name, const char *kind, const char *peer)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi, *pi;
	size_t			li, data, pinfo;

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	nl_msg(&b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, seq++, &ifi, sizeof(ifi));
	nl_attr_str(&b, IFLA_IFNAME, name);
	li = nl_nest(&b, IFLA_LINKINFO);
	nl_attr_str(&b, IFLA_INFO_KIND, kind);
	if (peer != NULL) {
		data = nl_nest(&b, IFLA_INFO_DATA);
		pinfo = nl_nest(&b, VETH_INFO_PEER);
		if ((pi = nl_put(&b, sizeof(*pi))) != NULL)
			memset(pi, 0, sizeof(*pi));
		nl_attr_str(&b, IFLA_IFNAME, peer);
		nl_nest_end(&b, pinfo);
		nl_nest_end(&b, data);
	}
	nl_nest_end(&b, li);
	nl_msg_end(&b);
	return (nl_talk(nl, &b, 1));
}

/* A link made a port of master.  0 or -1. */
static int
link_master(const char *name, const char *master)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi;
	uint32_t		m = if_nametoindex(master);

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_index = (int)if_nametoindex(name);
	nl_msg(&b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, seq++, &ifi,
	    sizeof(ifi));
	nl_attr(&b, IFLA_MASTER, &m, sizeof(m));
	nl_msg_end(&b);
	return (nl_talk(nl, &b, 1));
}

/* An IPv6 address, fd00::1/64, on a link.  0 or -1. */
static int
addr6_add(const char *name)
{
	struct nlbuf		b;
	struct ifaddrmsg	ifa;
	struct in6_addr		a;

	memset(&b, 0, sizeof(b));
	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET6;
	ifa.ifa_prefixlen = 64;
	ifa.ifa_index = if_nametoindex(name);
	(void)inet_pton(AF_INET6, "fd00::1", &a);
	nl_msg(&b, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, seq++, &ifa, sizeof(ifa));
	nl_attr(&b, IFA_LOCAL, &a, sizeof(a));
	nl_attr(&b, IFA_ADDRESS, &a, sizeof(a));
	nl_msg_end(&b);
	return (nl_talk(nl, &b, 1));
}

/* An ioctl on a link, from an AF_INET socket.  0 or -1. */
static int
if_ioctl(unsigned long req, struct ifreq *ifr)
{
	int	s, rc;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	rc = ioctl(s, req, ifr);
	(void)close(s);
	return (rc);
}

static int
if_mac(const char *name, const uint8_t *mac)
{
	struct ifreq	ifr;

	net_ifr(&ifr, name);
	ifr.ifr_hwaddr.sa_family = 1;	/* ARPHRD_ETHER */
	memcpy(ifr.ifr_hwaddr.sa_data, mac, 6);
	return (if_ioctl(SIOCSIFHWADDR, &ifr));
}

static int
if_mtu(const char *name, int mtu)
{
	struct ifreq	ifr;

	net_ifr(&ifr, name);
	ifr.ifr_mtu = mtu;
	return (if_ioctl(SIOCSIFMTU, &ifr));
}

static int
if_up(const char *name)
{
	int	s, rc;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	rc = net_if_up(s, name);
	(void)close(s);
	return (rc);
}

/* A link set down.  0 or -1. */
static int
if_down(const char *name)
{
	struct ifreq	ifr;

	net_ifr(&ifr, name);
	if (if_ioctl(SIOCGIFFLAGS, &ifr) != 0)
		return (-1);
	ifr.ifr_flags &= ~IFF_UP;
	return (if_ioctl(SIOCSIFFLAGS, &ifr));
}

/* A tap or a tun, held open by the test.  The fd, or -1. */
static int
tun_add(const char *name, short flags)
{
	struct ifreq	ifr;
	int		fd;

	if ((fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) == -1)
		return (-1);
	net_ifr(&ifr, name);
	ifr.ifr_flags = flags | IFF_NO_PI;
	if (ioctl(fd, TUNSETIFF, &ifr) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* Whether the check refuses name with a reason holding what. */
static int
refused(const char *name, const char *what)
{
	char	why[160];

	why[0] = '\0';
	if (net_uplink_check(name, why, sizeof(why)) == 0)
		return (0);
	if (strstr(why, what) == NULL) {
		fprintf(stderr, "    %s: \"%s\"\n", name, why);
		return (0);
	}
	return (1);
}

/* The table of links the check refuses, and the one it takes. */
static void
test_check(void)
{
	struct ifreq	ifr;
	char		name[IFNAMSIZ];
	int		tap, tun;

	CHECK(refused("", "not a link name") &&
	    refused("a/b", "not a link name") &&
	    refused(".x", "not a link name") &&
	    refused("abcdefghijklmnop", "not a link name"),
	    "check: empty, a slash, a dot first, IFNAMSIZ: not a name");
	CHECK(refused("upnone", "does not exist"),
	    "check: a link that does not exist");
	CHECK(refused("lo", "not a wired NIC or a veth"),
	    "check: lo is not a wired NIC or a veth");
	if ((tap = tun_add("foo0", IFF_TAP)) == -1) {
		SKIP("no tap here: the tap row not run");
	} else {
		CHECK(refused("foo0", "a tun or tap"),
		    "check: a tap not named swmt is a tap");
		(void)close(tap);
	}
	if ((tun = tun_add("upt0", IFF_TUN)) == -1) {
		SKIP("no tun here: the tun row not run");
	} else {
		CHECK(refused("upt0", "a tun or tap"),
		    "check: a tun is a tun or tap");
		(void)close(tun);
	}
	if (link_add("upbr", "bridge", NULL) != 0 ||
	    link_add("upb0", "veth", "upb1") != 0 ||
	    link_master("upb0", "upbr") != 0) {
		SKIP("no bridge here: the bridge port row not run");
	} else {
		CHECK(refused("upb0", "bridge or bond port"),
		    "check: a bridge port");
	}
	if (link_add("updum", "dummy", NULL) != 0) {
		SKIP("no dummy here: its row not run");
	} else {
		CHECK(refused("updum", "not a wired NIC or a veth"),
		    "check: a dummy is not a wired NIC or a veth");
	}
	(void)link_add("upu0", "veth", "upu1");
	(void)if_up("upu0");
	CHECK(refused("upu0", "is up"), "check: a link up is in use");
	(void)link_add("upa0", "veth", "upa1");
	net_ifr_addr(&ifr, "upa0", 0x0a090807);
	CHECK(if_ioctl(SIOCSIFADDR, &ifr) == 0 &&
	    if_ioctl(SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) == 0 &&
	    refused("upa0", "holds an address"),
	    "check: a link down with an IPv4 address");
	(void)link_add("up60", "veth", "up61");
	CHECK(addr6_add("up60") == 0 && refused("up60", "holds an address"),
	    "check: a link down with an IPv6 address only");
	CHECK(net_uplink_check("upv0", (char [160]){ 0 }, 160) == 0,
	    "check: a veth end, down, with no address: taken");
	if (link_add(NET_UPLINK_AUTO, "veth", "upauto") != 0) {
		SKIP("no veth named auto: its row not run");
	} else {
		CHECK(refused(NET_UPLINK_AUTO, "reserved name"),
		    "check: a link named auto: a reserved name");
	}
	/* net_uplink = auto's pick: veths, a dummy and lo, no wired NIC. */
	net_ifr(&ifr, "upv0");
	CHECK(net_if_pick(name, sizeof(name), 0, 0) == -1 &&
	    if_ioctl(SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) == 0,
	    "check: auto with no wired NIC: none, and no link brought up");
}

/* One frame from the peer's packet socket: dst, ethertype, len bytes. */
static int
frame_send(int ps, const uint8_t *dst, uint16_t type, size_t len, char mark)
{
	static uint8_t	f[4096];

	memset(f, mark, sizeof(f));
	memcpy(f, dst, 6);
	memcpy(f + 6, mac_other, 6);
	f[12] = type >> 8;
	f[13] = type & 0xff;
	return (send(ps, f, len, 0) == (ssize_t)len ? 0 : -1);
}

/*
 * One tagged frame, tpid 802.1Q or 802.1ad, VLAN 5, ETH_EXP inside: were
 * the tag let through in auxdata, the frame read would be one of ours.
 */
static int
frame_send_tagged(int ps, uint16_t tpid, char mark)
{
	uint8_t	f[64];

	memset(f, mark, sizeof(f));
	memcpy(f, mac_up, 6);
	memcpy(f + 6, mac_other, 6);
	f[12] = tpid >> 8;
	f[13] = tpid & 0xff;
	f[14] = 0;
	f[15] = 5;
	f[16] = ETH_EXP >> 8;
	f[17] = ETH_EXP & 0xff;
	return (send(ps, f, sizeof(f), 0) == (ssize_t)sizeof(f) ? 0 : -1);
}

/* The next frame of ours (ETH_EXP) on fd within ms: its mark (the byte
 * at 14), or 0.  What the kernel says on the link besides is skipped. */
static char
frame_next(int fd, int ms)
{
	struct pollfd	pfd;
	uint8_t		f[9100];
	ssize_t		n;

	pfd.fd = fd;
	pfd.events = POLLIN;
	while (poll(&pfd, 1, ms) > 0) {
		n = recv(fd, f, sizeof(f), MSG_DONTWAIT);
		if (n >= 15 && f[12] == ETH_EXP >> 8 && f[13] == (ETH_EXP & 0xff))
			return ((char)f[14]);
		if (n < 0 && errno != EAGAIN && errno != ENETDOWN)
			return (0);
	}
	return (0);
}

/* A packet socket on name, this netns, every protocol.  -1 on failure. */
static int
peer_socket(const char *name)
{
	struct sockaddr_ll	sll;
	int			ps;

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = (int)if_nametoindex(name);
	if ((ps = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	if (bind(ps, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
		(void)close(ps);
		return (-1);
	}
	return (ps);
}

/* The first take as the monitor does it: by the name's index, no pin. */
static int
take_name(const char *name, char *why, size_t len)
{
	return (net_uplink_open(name, (int)if_nametoindex(name), NULL, why,
	    len));
}

/*
 * In the uplink's netns (entered through its socket, SIOCGSKNS), in a
 * child: exactly lo, down, and upv0, up at MTU 1500 with IPv6 and GRO
 * off; with mtu, upv0's MTU is set to it instead.  0 or the first
 * failing step.
 */
static int
in_uplink_ns(int fd, int mtu)
{
	struct if_nameindex	*ifs;
	struct ethtool_value	 ev;
	struct ifreq		 ifr;
	char			 buf[8];
	pid_t			 pid;
	int			 ns, st, n, fd6;

	if ((ns = ioctl(fd, SIOCGSKNS)) == -1)
		return (90);
	if ((pid = fork()) == 0) {
		if (setns(ns, CLONE_NEWNET) != 0)
			_exit(91);
		if (mtu != 0)
			_exit(if_mtu("upv0", mtu) == 0 ? 0 : 92);
		if ((ifs = if_nameindex()) == NULL)
			_exit(93);
		for (n = 0; ifs[n].if_index != 0; n++)
			if (strcmp(ifs[n].if_name, "lo") != 0 &&
			    strcmp(ifs[n].if_name, "upv0") != 0)
				_exit(94);
		if (n != 2)
			_exit(95);
		net_ifr(&ifr, "lo");
		if (if_ioctl(SIOCGIFFLAGS, &ifr) != 0 ||
		    (ifr.ifr_flags & IFF_UP) != 0)
			_exit(96);
		net_ifr(&ifr, "upv0");
		if (if_ioctl(SIOCGIFFLAGS, &ifr) != 0 ||
		    (ifr.ifr_flags & IFF_UP) == 0 ||
		    if_ioctl(SIOCGIFMTU, &ifr) != 0 || ifr.ifr_mtu != 1500)
			_exit(97);
		if ((fd6 = open("/proc/sys/net/ipv6/conf/upv0/disable_ipv6",
		    O_RDONLY | O_CLOEXEC)) != -1 &&
		    (read(fd6, buf, 2) != 2 || buf[0] != '1'))
			_exit(98);
		memset(&ev, 0, sizeof(ev));
		ev.cmd = ETHTOOL_GGRO;
		net_ifr(&ifr, "upv0");
		ifr.ifr_data = (void *)&ev;
		if (if_ioctl(SIOCETHTOOL, &ifr) != 0 || ev.data != 0)
			_exit(99);
		_exit(0);
	}
	(void)close(ns);
	if (pid == -1 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (89);
	return (WEXITSTATUS(st));
}

/* The uplink made from upv0 -- GRO on first -- and what it passes. */
static void
test_open(void)
{
	struct ethtool_value	ev;
	struct ifreq		ifr;
	struct sockaddr_ll	sll;
	socklen_t		len;
	char			why[160];
	int			fd, ps, i, rc, on = 0;

	why[0] = '\0';
	CHECK(take_name("upu0", why, sizeof(why)) == -1 &&
	    strstr(why, "is up") != NULL,
	    "open: a refused link: -1, and why");
	memset(&ev, 0, sizeof(ev));
	ev.cmd = ETHTOOL_SGRO;
	ev.data = 1;
	net_ifr(&ifr, "upv0");
	ifr.ifr_data = (void *)&ev;
	(void)if_ioctl(SIOCETHTOOL, &ifr);
	ev.cmd = ETHTOOL_GGRO;
	ev.data = 0;
	CHECK(if_ioctl(SIOCETHTOOL, &ifr) == 0 && ev.data == 1,
	    "open: GRO on before, for the maker to turn off");
	fd = take_name("upv0", why, sizeof(why));
	if (fd == -1)
		fprintf(stderr, "    open: %s\n", why);
	CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC,
	    "open: a socket, close-on-exec");
	if (fd == -1)
		return;
	len = sizeof(on);
	CHECK(getsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &on,
	    &len) == 0 && on == 1, "open: what it sends is not copied back");
	len = sizeof(sll);
	CHECK(if_nametoindex("upv0") == 0,
	    "open: the link is gone from this netns");
	memset(&sll, 0, sizeof(sll));
	CHECK(getsockname(fd, (struct sockaddr *)&sll, &len) == 0 &&
	    sll.sll_family == AF_PACKET && sll.sll_ifindex > 0 &&
	    sll.sll_halen == 6 && memcmp(sll.sll_addr, mac_up, 6) == 0,
	    "open: bound to the link; its MAC read from the socket");
	rc = in_uplink_ns(fd, 0);
	if (rc != 0)
		fprintf(stderr, "    its netns: step %d\n", rc);
	CHECK(rc == 0, "open: its netns holds lo, down, and the link: up, "
	    "MTU 1500, IPv6 and GRO off");

	if (net_if_sysctl("ipv6", "upv1", "disable_ipv6", "1\n", 1) != 0 ||
	    if_up("upv1") != 0 || (ps = peer_socket("upv1")) == -1) {
		SKIP("the peer end: no packet socket; frame rows not run");
		(void)close(fd);
		return;
	}
	(void)frame_next(fd, 200);	/* what the link said coming up */
	CHECK(frame_send(ps, mac_bcast, ETH_EXP, 60, 'A') == 0 &&
	    frame_next(fd, 1000) == 'A', "filter: a broadcast passes");
	CHECK(frame_send(ps, mac_mcast, ETH_EXP, 60, 'M') == 0 &&
	    frame_next(fd, 1000) == 'M', "filter: a multicast passes");
	CHECK(frame_send(ps, mac_other, ETH_EXP, 60, 'B') == 0 &&
	    frame_send_tagged(ps, 0x8100, 'C') == 0 &&
	    frame_send_tagged(ps, 0x88a8, 'c') == 0 &&
	    frame_send(ps, mac_up, ETH_EXP, 1000, 'D') == 0 &&
	    frame_next(fd, 1000) == 'D',
	    "filter: another host's frame, 802.1Q and 802.1ad dropped; "
	    "one to this host passes");
	rc = in_uplink_ns(fd, 9000);
	CHECK(rc == 0 && if_mtu("upv1", 9000) == 0 &&
	    frame_send(ps, mac_up, ETH_EXP, 4000, 'E') == 0 &&
	    frame_send(ps, mac_up, ETH_EXP, 1000, 'F') == 0 &&
	    frame_next(fd, 1000) == 'F',
	    "filter: at MTU 9000, 4000 bytes dropped, 1000 passes");
	for (i = 0; i < 3 && frame_next(ps, 100) != 0; i++)
		continue;	/* the peer's queue, empty */
	{
		uint8_t	f[64];

		memset(f, 'G', sizeof(f));
		memcpy(f, mac_bcast, 6);
		memcpy(f + 6, mac_up, 6);
		f[12] = ETH_EXP >> 8;
		f[13] = ETH_EXP & 0xff;
		CHECK(send(fd, f, sizeof(f), 0) == (ssize_t)sizeof(f) &&
		    frame_next(ps, 1000) == 'G' && frame_next(fd, 300) == 0,
		    "filter: its own frame goes out and is not read back");
	}
	(void)close(ps);
	(void)close(fd);
	for (i = 0; i < 600 && if_nametoindex("upv1") != 0; i++)
		(void)poll(NULL, 0, 50);
	CHECK(if_nametoindex("upv1") == 0,
	    "close: the netns goes with the socket, the veth with it");
}

/* A link deleted, by name (a veth's peer goes with it).  0 or -1. */
static int
link_del(const char *name)
{
	struct nlbuf		b;
	struct ifinfomsg	ifi;

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_index = (int)if_nametoindex(name);
	nl_msg(&b, RTM_DELLINK, NLM_F_REQUEST | NLM_F_ACK, seq++, &ifi,
	    sizeof(ifi));
	nl_msg_end(&b);
	return (nl_talk(nl, &b, 1));
}

/* nl_link_all's keep for the take rows: upk0 alone. */
static int
keep_upk0(const struct nl_link *l, void *arg)
{
	(void)arg;
	return (strcmp(l->name, "upk0") == 0);
}

/*
 * A real NIC's permanent MAC, read as the pin reads it: on each
 * host link ethtool gives a permanent MAC for, nl_link_get's is the same.
 * Read-only, in the test's first netns.  No such link here: a skip.
 */
static void
test_host_perm(void)
{
	struct if_nameindex	*ifs, *p;
	struct {
		struct ethtool_perm_addr	h;
		uint8_t				mac[32];
	}			 pa;
	struct nl_link		 l;
	struct ifreq		 ifr;
	static const uint8_t	 zero[6];
	int			 seen = 0, ok = 1;

	if ((ifs = if_nameindex()) == NULL) {
		SKIP("host: no link list: the permanent MAC row not run");
		return;
	}
	for (p = ifs; p->if_index != 0; p++) {
		memset(&pa, 0, sizeof(pa));
		pa.h.cmd = ETHTOOL_GPERMADDR;
		pa.h.size = sizeof(pa.mac);
		net_ifr(&ifr, p->if_name);
		ifr.ifr_data = (void *)&pa;
		if (if_ioctl(SIOCETHTOOL, &ifr) != 0 || pa.h.size != 6 ||
		    memcmp(pa.h.data, zero, 6) == 0)
			continue;
		seen++;
		memset(&l, 0xa5, sizeof(l));
		ok &= nl_link_get(p->if_name, 0, &l) == 0 &&
		    memcmp(l.perm, pa.h.data, 6) == 0;
	}
	if_freenameindex(ifs);
	if (seen == 0) {
		SKIP("host: no NIC with a permanent MAC: the row not run");
		return;
	}
	CHECK(ok, "host: a real NIC's permanent MAC, read as the pin reads "
	    "it, is ethtool's");
}

/*
 * The take by index: the link as rtnetlink says it (net_nl.h, the
 * struct poisoned first); every link; a tun, not Ethernet; a take of the
 * name at another link's index refused, the name left here; a pin that
 * is not the link's refused in the child, before the move; the take not
 * waited for, its end through poll.
 */
static void
test_take(void)
{
	struct net_trunk_pin	pin;
	struct nl_link		l, all[64];
	struct pollfd		pfd;
	char			why[160];
	pid_t			pid;
	int			n, i, found, ch, fd, tun;

	if (link_add("upk0", "veth", "upk1") != 0 ||
	    if_mac("upk0", mac_up) != 0) {
		CHECK(0, "take: a veth to take");
		return;
	}
	memset(&l, 0xa5, sizeof(l));
	CHECK(nl_link_get("upk0", 0, &l) == 0 &&
	    l.index == (int)if_nametoindex("upk0") &&
	    strcmp(l.name, "upk0") == 0 && l.type == ARPHRD_ETHER &&
	    memcmp(l.own, mac_up, 6) == 0 && l.perm[0] == 0 &&
	    l.perm[5] == 0 && l.master == 0 && (l.flags & IFF_UP) == 0,
	    "take: a veth read: its index, name, Ethernet, its MAC, none "
	    "permanent");
	memset(&l, 0xa5, sizeof(l));
	CHECK(nl_link_get(NULL, (int)if_nametoindex("upk1"), &l) == 0 &&
	    strcmp(l.name, "upk1") == 0 && nl_link_get("upnone", 0, &l) == -1,
	    "take: read by index; a name with no link: -1");
	n = nl_link_all(all, 64, NULL, NULL);
	for (i = 0, found = 0; i < n; i++)
		found += all[i].index == (int)if_nametoindex("upk0") &&
		    memcmp(all[i].own, mac_up, 6) == 0;
	CHECK(n >= 3 && found == 1, "take: every link, the veth among them");
	CHECK(nl_link_all(all, 64, keep_upk0, NULL) == 1 &&
	    strcmp(all[0].name, "upk0") == 0,
	    "take: the links a keep takes, alone");
	memset(&all[1], 0xa5, sizeof(all[1]));
	l = all[1];
	CHECK(nl_link_all(all, 1, NULL, NULL) == -1 &&
	    memcmp(&all[1], &l, sizeof(l)) == 0,
	    "take: more links than fit: -1, none dropped unsaid, none past");
	CHECK(nl_link_all(all, 1, keep_upk0, NULL) == 1,
	    "take: exactly as many kept as fit: all of them");
	if (link_add("upbr0", "bridge", NULL) == 0 &&
	    link_master("upk1", "upbr0") == 0) {
		CHECK(nl_link_get("upk1", 0, &l) == 0 &&
		    l.master == (int)if_nametoindex("upbr0"),
		    "take: a port read: its master's index");
		(void)link_del("upbr0");
	} else
		SKIP("take: no bridge here: the master row not run");
	if ((tun = tun_add("upt0", IFF_TUN)) != -1) {
		CHECK(nl_link_get("upt0", 0, &l) == 0 &&
		    l.type != ARPHRD_ETHER && l.own[0] == 0 && l.own[5] == 0,
		    "take: a tun: not Ethernet, no MAC");
		(void)close(tun);
	} else
		SKIP("take: no tun here: the non-Ethernet row not run");

	why[0] = '\0';
	CHECK(net_uplink_open("upk0", (int)if_nametoindex("upk1"), NULL, why,
	    sizeof(why)) == -1 && strstr(why, "index") != NULL &&
	    if_nametoindex("upk0") != 0,
	    "take: the name at another link's index: refused, left here");
	(void)nl_link_get("upk0", 0, &l);
	net_trunk_pin_of(&l, "veth", &pin);
	pin.mac[5] ^= 1;
	why[0] = '\0';
	CHECK(net_uplink_open("upk0", l.index, &pin, why, sizeof(why)) ==
	    -1 && strstr(why, "not the pinned NIC") != NULL &&
	    if_nametoindex("upk0") != 0,
	    "take: not the pinned NIC: refused in the child, left here");
	pin.mac[5] ^= 1;
	ch = net_uplink_open_start("upk0", l.index, &pin, &pid, why,
	    sizeof(why));
	pfd.fd = ch;
	pfd.events = POLLIN;
	pfd.revents = 0;
	fd = -1;
	if (ch != -1) {
		(void)poll(&pfd, 1, NET_UPLINK_WAIT_MS);
		fd = net_uplink_open_end(ch, pid, why, sizeof(why));
	}
	CHECK(fd >= 0 && net_uplink_bound(fd) && if_nametoindex("upk0") == 0,
	    "take: not waited for: its end through poll, the socket, the "
	    "link gone from here");
	if (fd >= 0)
		(void)close(fd);
}

/*
 * An uplink whose link goes away (a NIC unplugged; here a veth, deleted
 * by its peer): bound while it is there, unbound for good after.
 */
static void
test_bound(void)
{
	char	why[160];
	int	fd, i, bound = 1;

	if (link_add("upw0", "veth", "upw1") != 0 ||
	    (fd = take_name("upw0", why, sizeof(why))) == -1) {
		CHECK(0, "bound: an uplink to delete");
		return;
	}
	CHECK(net_uplink_bound(fd), "bound: while its link is there");
	CHECK(link_del("upw1") == 0, "bound: its veth deleted, by its peer");
	for (i = 0; i < 100 && (bound = net_uplink_bound(fd)); i++)
		(void)poll(NULL, 0, 50);
	CHECK(!bound, "bound: unbound for good once its link is gone");
	(void)close(fd);
}

/* Wait up to 5 s for the uplink's carrier to read want; what it read. */
static int
running_wait(int fd, int want)
{
	int	i, r = -2;

	for (i = 0; i < 100 && (r = net_uplink_running(fd)) != want; i++)
		(void)poll(NULL, 0, 50);
	return (r);
}

/*
 * The uplink's carrier, read through its socket in its netns: a
 * veth's is its peer's, up, then down, then up; a socket bound to no
 * link, or not a packet socket, and a link gone read -1.
 */
static void
test_running(void)
{
	int	fd, s;
	char	why[160];

	if (link_add("upc0", "veth", "upc1") != 0 ||
	    (fd = take_name("upc0", why, sizeof(why))) == -1) {
		CHECK(0, "running: an uplink to watch");
		return;
	}
	CHECK(if_up("upc1") == 0 && running_wait(fd, 1) == 1,
	    "running: its peer up: carrier");
	CHECK(if_down("upc1") == 0 && running_wait(fd, 0) == 0,
	    "running: its peer down: no carrier");
	CHECK(if_up("upc1") == 0 && running_wait(fd, 1) == 1,
	    "running: its peer up again: carrier");
	s = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0);
	CHECK(s != -1 && net_uplink_running(s) == -1,
	    "running: a packet socket bound to no link: -1");
	if (s != -1)
		(void)close(s);
	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	CHECK(s != -1 && net_uplink_running(s) == -1,
	    "running: not a packet socket: -1");
	if (s != -1)
		(void)close(s);
	CHECK(link_del("upc1") == 0 && running_wait(fd, -1) == -1,
	    "running: its link gone: -1");
	(void)close(fd);
}

/*
 * Whether the monitor may take the uplink (net_uplink_allowed), a table,
 * in the test's first namespaces: /tmp as the host has it, the config a
 * file of the test's in a directory of its own, the test's uid the
 * operator.
 */
static void
test_allowed(void)
{
	struct net_uplink_from	f;
	struct stat		st;
	char			dir[] = "/tmp/uplinkconf.XXXXXX", conf[64];
	char			other[64], why[256];
	int			fd;

	/* Root not mapped (a user namespace): / is no one's, no config. */
	if (stat("/", &st) == 0 && st.st_uid != 0) {
		SKIP("allowed: root not mapped: / trusts no one");
		return;
	}
	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	(void)snprintf(conf, sizeof(conf), "%s/c", dir);
	(void)snprintf(other, sizeof(other), "%s/o", dir);
	if ((fd = open(conf, O_WRONLY | O_CREAT | O_EXCL, 0644)) == -1 ||
	    fstat(fd, &st) != 0)
		err(1, "the config");
	(void)close(fd);
	memset(&f, 0, sizeof(f));
	f.conf = conf;
	f.dev = st.st_dev;
	f.ino = st.st_ino;
	f.operator = getuid();
	f.trunk = 1;
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == 0,
	    "allowed: off PID 1, the operator's config, the file read");
	f.dhcp = 1;
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "dom0_net = dhcp") != NULL,
	    "allowed: never beside dom0_net = dhcp");
	f.dhcp = 0;
	f.trunk = 0;
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "no net trunk") != NULL,
	    "allowed: never without a trunk");
	f.trunk = 1;
	f.pid1 = 1;
	f.conf = NULL;
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == 0,
	    "allowed: as PID 1, the endorsed config");
	f.pid1 = 0;
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "cannot be found") != NULL,
	    "allowed: off PID 1 with no config: refused");
	f.conf = conf;
	(void)chmod(conf, 0666);
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "only root or the operator") != NULL,
	    "allowed: a config others can write: refused");
	(void)chmod(conf, 0644);
	/* Another's: as root, a file given away; else another operator. */
	if (getuid() == 0)
		(void)chown(conf, 1, 1);
	else
		f.operator = getuid() + 1;
	CHECK(net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "only root or the operator") != NULL,
	    "allowed: a config of another's: refused");
	(void)chown(conf, getuid(), getgid());
	f.operator = getuid();
	if ((fd = open(other, O_WRONLY | O_CREAT | O_EXCL, 0644)) == -1)
		err(1, "the other file");
	(void)close(fd);
	CHECK(rename(other, conf) == 0 &&
	    net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "not the file it was read from") != NULL,
	    "allowed: another file where the config was read: refused");
	(void)unlink(conf);
	CHECK(symlink("/etc/hostname", conf) == 0 &&
	    net_uplink_allowed(&f, why, sizeof(why)) == -1 &&
	    strstr(why, "not the file it was read from") != NULL,
	    "allowed: a link to a root file where it was: refused");
	(void)unlink(conf);
	(void)rmdir(dir);
}

/* The test's own namespaces: a user namespace too when not root. */
static int
own_ns(void)
{
	char	map[64];
	uid_t	uid = getuid();
	gid_t	gid = getgid();
	int	fd, n, bad = 0;

	if (geteuid() == 0)
		return (unshare(CLONE_NEWNET | CLONE_NEWNS));
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWNS) != 0)
		return (-1);
	if ((fd = open("/proc/self/setgroups", O_WRONLY)) != -1) {
		bad |= write(fd, "deny", 4) != 4;
		(void)close(fd);
	}
	n = snprintf(map, sizeof(map), "0 %u 1\n", (unsigned)uid);
	if ((fd = open("/proc/self/uid_map", O_WRONLY)) == -1)
		return (-1);
	bad |= write(fd, map, (size_t)n) != n;
	(void)close(fd);
	n = snprintf(map, sizeof(map), "0 %u 1\n", (unsigned)gid);
	if ((fd = open("/proc/self/gid_map", O_WRONLY)) == -1)
		return (-1);
	bad |= write(fd, map, (size_t)n) != n;
	(void)close(fd);
	return (bad ? -1 : 0);
}

int
main(void)
{
	const char	*strict = getenv("FAIL_ON_SKIP");

	setvbuf(stderr, NULL, _IOLBF, 0);
	test_allowed();
	test_host_perm();
	if (own_ns() != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
	    (nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		fprintf(stderr, "  skip: no namespaces of our own (%s); "
		    "nothing run\n", strerror(errno));
		skips++;
	} else if (link_add("upv0", "veth", "upv1") != 0 ||
	    if_mac("upv0", mac_up) != 0) {
		fprintf(stderr, "  skip: no veth (%s); nothing run\n",
		    strerror(errno));
		skips++;
	} else {
		test_check();
		test_open();
		test_bound();
		test_running();
		test_take();
	}
	fprintf(stderr, "--- %d/%d passed, %d skipped ---\n",
	    tests - failures, tests, skips);
	if (skips > 0 && strict != NULL && strcmp(strict, "1") == 0)
		return (1);
	return (failures > 0);
}
