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

#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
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

static int
forward_reads_one(void)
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
	return (buf[0] == '1');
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

	CHECK(net_tap_forward_on() == 0 && forward_reads_one(),
	    "forward: ip_forward is enabled");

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
	return (failures != 0);
}
