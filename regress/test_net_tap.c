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
#include "lib/libsession/net_tap.h"

#include <sys/ioctl.h>
#include <sys/socket.h>

#include <net/if.h>
#include <netinet/in.h>

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures;
static int	skips;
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
	return (bus_msg_validate_net_port_add(&pa) == 0);
}

static void
test_plan(void)
{
	struct net_tap	nt;

	CHECK(net_tap_plan(0, &nt) == 0 && nt.fd == -1 &&
	    nt.host_addr == BASE + 1 && nt.guest_addr == BASE + 2 &&
	    nt.netmask == 0xFFFFFFFCU && strcmp(nt.ifname, "swmt0") == 0,
	    "plan: index 0 is 100.64.0.1/30, guest .2, named swmt0");

	CHECK(net_tap_plan(1, &nt) == 0 &&
	    nt.host_addr == BASE + 5 && nt.guest_addr == BASE + 6 &&
	    strcmp(nt.ifname, "swmt1") == 0,
	    "plan: index 1 is the next /30 up");

	/* The last /30 in the block, still inside 100.64.0.0/10. */
	CHECK(net_tap_plan(NET_TAP_MAX_INDEX - 1, &nt) == 0 &&
	    nt.host_addr == BASE + (NET_TAP_MAX_INDEX - 1) * 4 + 1 &&
	    (nt.host_addr & 0xFFC00000U) == BASE &&
	    strcmp(nt.ifname, "swmt1048575") == 0,
	    "plan: the last index stays inside the block");

	/* host and guest share the /30; the network is host & mask. */
	(void)net_tap_plan(42, &nt);
	CHECK(nt.guest_addr == nt.host_addr + 1 &&
	    (nt.host_addr & nt.netmask) == (nt.guest_addr & nt.netmask) &&
	    (nt.host_addr & nt.netmask) == nt.host_addr - 1,
	    "plan: host and guest sit in one /30, host is address 1");

	CHECK(plan_is_a_port(0) && plan_is_a_port(1) &&
	    plan_is_a_port(NET_TAP_MAX_INDEX - 1),
	    "plan: every plan is a port record the net VM accepts");

	CHECK(net_tap_plan(NET_TAP_MAX_INDEX, &nt) == -1,
	    "plan: an index past the block is refused");
	CHECK(net_tap_plan(0xFFFFFFFFU, &nt) == -1,
	    "plan: a wild index is refused");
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

/* Whether /proc/net/vlan/config names dev as VID vid on lower. */
static int
vlan_is(const char *dev, unsigned vid, const char *lower)
{
	char		 line[160], want[160], sq[160], *o;
	const char	*i;
	FILE		*f;
	int		 found = 0;

	(void)snprintf(want, sizeof(want), "%s | %u | %s", dev, vid, lower);
	if ((f = fopen("/proc/net/vlan/config", "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		/* The kernel pads the name column: squeeze runs of spaces. */
		o = sq;
		for (i = line; *i != '\0' && o < sq + sizeof(sq) - 1; i++)
			if (*i != ' ' || o == sq || o[-1] != ' ')
				*o++ = *i;
		*o = '\0';
		if (strcmp(sq, want) == 0)
			found = 1;
	}
	(void)fclose(f);
	return (found);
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

	CHECK(net_port_policy() == 0 && forward_reads('0'),
	    "port policy: forwarding off");
	for (i = 0, ok = 1; i < sizeof(dev) / sizeof(dev[0]); i++)
		ok = ok && if_sysctl("ipv4", dev[i], "rp_filter") == '1' &&
		    if_sysctl("ipv4", dev[i], "arp_ignore") == '1' &&
		    if_sysctl("ipv4", dev[i], "arp_announce") == '2' &&
		    if_sysctl("ipv4", dev[i], "accept_redirects") == '0' &&
		    if_sysctl("ipv4", dev[i], "send_redirects") == '0';
	CHECK(ok, "port policy: strict rp, ARP on the device asked, no "
	    "redirects, on all and default");

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1) {
		CHECK(0, "ports: a socket");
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
	(void)snprintf(name, sizeof(name), "%s.1", lower);
	(void)net_tap_plan(1, &p);
	CHECK(vlan_is(name, 1, lower) && if_addr(name) == p.host_addr &&
	    if_mask(name) == p.netmask && if_is_up(name),
	    "port 1: lower.1, VID 1 on the lower, the tag's gateway /30, up");
	CHECK(if_rpfilter(name) == '1' &&
	    if_sysctl("ipv4", name, "arp_ignore") == '1',
	    "port 1: the new device took default's policy");
	(void)snprintf(name, sizeof(name), "%s.%u", lower,
	    (unsigned)BUS_NET_TAG_MAX);
	(void)net_tap_plan(BUS_NET_TAG_MAX, &p);
	CHECK(net_port_up(s, lower, BUS_NET_TAG_MAX) == 0 &&
	    vlan_is(name, BUS_NET_TAG_MAX, lower) &&
	    if_addr(name) == p.host_addr,
	    "port 4094: the highest tag is a port");
	errno = 0;
	CHECK(net_port_up(s, lower, 0) == -1 && errno == EINVAL,
	    "port 0: refused (EINVAL), though the kernel would take VID 0");
	errno = 0;
	CHECK(net_port_up(s, lower, BUS_NET_TAG_MAX + 1) == -1 &&
	    errno == EINVAL, "port 4095: refused (EINVAL)");
	(void)snprintf(name, sizeof(name), "%s.1", lower);
	CHECK(net_port_up(s, lower, 1) == -1 && vlan_is(name, 1, lower),
	    "port 1 again: refused, the device exists and is kept");
	/*
	 * All or nothing: a VLAN device cannot come up on a lower device
	 * that is down (ENETDOWN), the last step; the device made before it
	 * is removed.
	 */
	(void)snprintf(name, sizeof(name), "%s.2", lower);
	errno = 0;
	CHECK(if_down(s, lower) == 0 && net_port_up(s, lower, 2) == -1 &&
	    errno == ENETDOWN && !vlan_is(name, 2, lower) &&
	    if_nametoindex(name) == 0,
	    "port 2, the lower down: refused, and no device left");
	CHECK(net_if_up(s, lower) == 0 && net_port_up(s, lower, 2) == 0 &&
	    vlan_is(name, 2, lower),
	    "port 2, the lower up again: a port");
	CHECK(net_port_up(s, "swmnone", 2) == -1,
	    "a port on a lower device that is not there: refused");
	(void)close(s);
}

static void
test_privileged(void)
{
	struct net_tap	nt;

	if (geteuid() != 0) {
		/*
		 * No privilege: opening the tap must fail cleanly.  This is
		 * the failure path, and it leaves nothing behind.
		 */
		(void)net_tap_plan(3, &nt);
		CHECK(net_tap_open(&nt) == -1 && nt.fd == -1,
		    "open: a tap without CAP_NET_ADMIN is refused");
		fprintf(stderr, "  note: not root; live tap not run\n");
		return;
	}

	/* Root: work in a throwaway netns so the host is never touched. */
	if (unshare(CLONE_NEWNET) != 0) {
		fprintf(stderr, "  note: no netns; live tap not run\n");
		return;
	}

	(void)net_tap_plan(7, &nt);
	CHECK(net_tap_open(&nt) == 0 && nt.fd >= 0,
	    "open: the tap is created");
	CHECK(if_nametoindex(nt.ifname) != 0, "open: the interface exists");
	CHECK(if_addr(nt.ifname) == nt.host_addr,
	    "open: the host end carries its /30 address");
	CHECK(if_is_up(nt.ifname), "open: the host end is up");
	CHECK(if_rpfilter(nt.ifname) == '1',
	    "open: strict rp_filter is set on the tap (anti-spoof)");
	CHECK(if_disable_ipv6(nt.ifname) != '0',
	    "open: IPv6 is disabled on the tap (no unfiltered v6 path)");

	CHECK(net_ip_forward(1) == 0 && forward_reads('1'),
	    "forward: ip_forward is enabled");

	test_ports(nt.ifname);

	net_tap_close(&nt);
	CHECK(nt.fd == -1 && if_nametoindex(nt.ifname) == 0,
	    "close: the interface is gone");
	net_tap_close(&nt);		/* idempotent */
}

int
main(void)
{
	test_plan();
	test_privileged();
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	if (skips > 0 && getenv("FAIL_ON_SKIP") != NULL &&
	    strcmp(getenv("FAIL_ON_SKIP"), "1") == 0)
		return (1);
	return (failures != 0);
}
