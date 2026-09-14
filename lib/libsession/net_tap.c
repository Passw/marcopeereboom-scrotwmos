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

#include "net_tap.h"

#include <sys/ioctl.h>
#include <sys/socket.h>

#include <net/if.h>
#include <netinet/in.h>

#include <linux/if_tun.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * The shared-address block the guests carve /30s from: 100.64.0.0/10
 * (RFC 6598), chosen so a guest subnet never collides with the host's
 * own RFC 1918 LAN.
 */
#define NET_TAP_BASE	0x64400000U	/* 100.64.0.0 */

int
net_tap_plan(uint32_t index, struct net_tap *nt)
{
	uint32_t	base;
	int		r;

	if (index >= NET_TAP_MAX_INDEX)
		return (-1);
	memset(nt, 0, sizeof(*nt));
	nt->fd = -1;
	base = NET_TAP_BASE + index * 4U;	/* this guest's /30 */
	nt->host_addr = base + 1U;
	nt->guest_addr = base + 2U;
	nt->netmask = 0xFFFFFFFCU;		/* /30 */
	r = snprintf(nt->ifname, sizeof(nt->ifname), "swmt%u", index);
	if (r < 0 || (size_t)r >= sizeof(nt->ifname))
		return (-1);
	return (0);
}

/* Zero an ifreq and point it at the named interface. */
static void
tap_ifr(struct ifreq *ifr, const char *name)
{
	memset(ifr, 0, sizeof(*ifr));
	(void)strlcpy(ifr->ifr_name, name, sizeof(ifr->ifr_name));
}

/* The same, then set an IPv4 address into the ifreq's address field. */
static void
tap_addr(struct ifreq *ifr, const char *name, uint32_t addr)
{
	struct sockaddr_in	*sin;

	tap_ifr(ifr, name);
	sin = (struct sockaddr_in *)&ifr->ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(addr);
}

/* Write "1\n" to a per-interface sysctl.  `absent_ok` tolerates ENOENT. */
static int
net_tap_sysctl1(const char *dir, const char *ifname, const char *leaf,
    int absent_ok)
{
	char	path[160];
	int	fd, r;
	ssize_t	n;

	r = snprintf(path, sizeof(path), "/proc/sys/net/%s/conf/%s/%s",
	    dir, ifname, leaf);
	if (r < 0 || (size_t)r >= sizeof(path))
		return (-1);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd == -1)
		return (absent_ok && errno == ENOENT ? 0 : -1);
	n = write(fd, "1\n", 2);
	(void)close(fd);
	return (n == 2 ? 0 : -1);
}

int
net_tap_open(struct net_tap *nt)
{
	struct ifreq	ifr;
	int		fd, s;

	fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
	if (fd == -1)
		return (-1);
	tap_ifr(&ifr, nt->ifname);
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	if (ioctl(fd, TUNSETIFF, &ifr) == -1)
		goto fail;

	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s == -1)
		goto fail;
	tap_addr(&ifr, nt->ifname, nt->host_addr);
	if (ioctl(s, SIOCSIFADDR, &ifr) == -1)
		goto fail_s;
	tap_addr(&ifr, nt->ifname, nt->netmask);
	if (ioctl(s, SIOCSIFNETMASK, &ifr) == -1)
		goto fail_s;
	tap_ifr(&ifr, nt->ifname);
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == -1)
		goto fail_s;
	ifr.ifr_flags |= IFF_UP;
	if (ioctl(s, SIOCSIFFLAGS, &ifr) == -1)
		goto fail_s;
	(void)close(s);
	/*
	 * Strict reverse-path filtering on the tap is defense in depth (the
	 * enforced anti-spoof is an nftables rule in net_nat, which does not
	 * depend on the host's global rp_filter mode).  Disable IPv6 on the
	 * tap: guests are IPv4-only, routed and NAT'd, so a v6 path would be
	 * an unfiltered way to the host and other guests.
	 */
	if (net_tap_sysctl1("ipv4", nt->ifname, "rp_filter", 0) != 0 ||
	    net_tap_sysctl1("ipv6", nt->ifname, "disable_ipv6", 1) != 0)
		goto fail;
	nt->fd = fd;
	return (0);
fail_s:
	(void)close(s);
fail:
	(void)close(fd);
	return (-1);
}

int
net_tap_forward_on(void)
{
	int	fd;
	ssize_t	n;

	fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY | O_CLOEXEC);
	if (fd == -1)
		return (-1);
	n = write(fd, "1\n", 2);
	(void)close(fd);
	return (n == 2 ? 0 : -1);
}

void
net_tap_close(struct net_tap *nt)
{
	if (nt->fd != -1)
		(void)close(nt->fd);
	nt->fd = -1;
}
