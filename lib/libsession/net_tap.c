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
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_switch.h"	/* NET_TAG_UPLINK */
#include "lib/libsession/sysfs.h"

#include <sys/ioctl.h>
#include <sys/param.h>	/* isclr */
#include <sys/socket.h>

#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>

#include <linux/if_tun.h>
#include <linux/if_vlan.h>
#include <linux/netlink.h>	/* NETLINK_ROUTE */
#include <linux/sockios.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
	nt->host_addr = base + NET_TAP_HOST;
	nt->guest_addr = base + NET_TAP_GUEST;
	nt->netmask = NET_TAP_MASK;
	r = snprintf(nt->ifname, sizeof(nt->ifname), NET_TAP_PREFIX "%u",
	    index);
	if (r < 0 || (size_t)r >= sizeof(nt->ifname))
		return (-1);
	return (0);
}

/* Zero an ifreq and point it at the named interface (net_tap.h). */
void
net_ifr(struct ifreq *ifr, const char *name)
{
	memset(ifr, 0, sizeof(*ifr));
	(void)strlcpy(ifr->ifr_name, name, sizeof(ifr->ifr_name));
}

/* The same, then set an IPv4 address (host order) into its address field. */
void
net_ifr_addr(struct ifreq *ifr, const char *name, uint32_t addr)
{
	struct sockaddr_in	*sin;

	net_ifr(ifr, name);
	sin = (struct sockaddr_in *)&ifr->ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(addr);
}

/* Write val to /proc/sys/net/<dir>/<rest> (net_tap.h). */
int
net_sysctl(const char *dir, const char *rest, const char *val, int absent_ok)
{
	char	path[160];
	int	r;

	r = snprintf(path, sizeof(path), "/proc/sys/net/%s/%s", dir, rest);
	if (r < 0 || (size_t)r >= sizeof(path))
		return (-1);
	if (sys_put(path, val) != 0)
		return (absent_ok && errno == ENOENT ? 0 : -1);
	return (0);
}

/* Write val to a per-interface sysctl (net_tap.h). */
int
net_if_sysctl(const char *dir, const char *ifname, const char *leaf,
    const char *val, int absent_ok)
{
	char	rest[96];
	int	r;

	r = snprintf(rest, sizeof(rest), "conf/%s/%s", ifname, leaf);
	if (r < 0 || (size_t)r >= sizeof(rest))
		return (-1);
	return (net_sysctl(dir, rest, val, absent_ok));
}

/* Whether the kernel has IPv6 (net_tap.h). */
int
net_ip6(void)
{
	int	s;

	if ((s = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0)) != -1) {
		(void)close(s);
		return (1);
	}
	return (errno == EAFNOSUPPORT ? 0 : -1);
}

/* Name up or down as up says, its other flags kept (net_tap.h). */
static int
net_if_set_up(int s, const char *name, int up)
{
	struct ifreq	ifr;

	net_ifr(&ifr, name);
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == -1)
		return (-1);
	if (((ifr.ifr_flags & IFF_UP) != 0) == (up != 0))
		return (0);
	if (up)
		ifr.ifr_flags |= IFF_UP;
	else
		ifr.ifr_flags &= ~IFF_UP;
	return (ioctl(s, SIOCSIFFLAGS, &ifr));
}

int
net_if_up(int s, const char *name)
{
	return (net_if_set_up(s, name, 1));
}

int
net_if_down(int s, const char *name)
{
	return (net_if_set_up(s, name, 0));
}

/*
 * Address name, then its netmask -- SIOCSIFADDR alone gives the classful
 * mask, and the netmask recomputes the broadcast -- then up (net_tap.h).
 */
int
net_if_addr_up(int s, const char *name, uint32_t addr, uint32_t mask)
{
	struct ifreq	ifr;

	net_ifr_addr(&ifr, name, addr);
	if (ioctl(s, SIOCSIFADDR, &ifr) == -1)
		return (-1);
	net_ifr_addr(&ifr, name, mask);
	if (ioctl(s, SIOCSIFNETMASK, &ifr) == -1)
		return (-1);
	return (net_if_up(s, name));
}

int
net_route_default(int s, const char *dev, uint32_t gw, int metric)
{
	struct rtentry		 rt;
	struct sockaddr_in	*sin;
	char			 d[IFNAMSIZ];

	memset(&rt, 0, sizeof(rt));
	sin = (struct sockaddr_in *)&rt.rt_dst;
	sin->sin_family = AF_INET;
	sin = (struct sockaddr_in *)&rt.rt_genmask;
	sin->sin_family = AF_INET;
	sin = (struct sockaddr_in *)&rt.rt_gateway;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(gw);
	rt.rt_flags = RTF_UP | RTF_GATEWAY;
	/* The kernel takes 1 off: 0 is its own. */
	rt.rt_metric = (short)(metric + 1);
	if (dev != NULL) {
		(void)strlcpy(d, dev, sizeof(d));
		rt.rt_dev = d;
	}
	return (ioctl(s, SIOCADDRT, &rt) != 0 && errno != EEXIST ? -1 : 0);
}

/*
 * A guest's host end, nt's, made in this netns: its address, up.  Then
 * strict reverse-path filtering: net_nat's rules hold a guest to the
 * block and to a /30's .2, and this holds it to its own .2 -- unless the
 * host's conf/all/rp_filter is 2, as the kernel takes the looser of the
 * two (not handled yet).  And IPv6 off: guests are IPv4-only, routed and
 * NAT'd, so a v6 path would be an unfiltered way to the host and other
 * guests.  0, or -1.
 */
static int
host_end(const struct net_tap *nt)
{
	int	s, rv;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	rv = net_if_addr_up(s, nt->ifname, nt->host_addr, nt->netmask);
	(void)close(s);
	if (rv != 0 ||
	    net_if_sysctl("ipv4", nt->ifname, "rp_filter", "1\n", 0) != 0 ||
	    net_if_sysctl("ipv6", nt->ifname, "disable_ipv6", "1\n", 1) != 0)
		return (-1);
	return (0);
}

int
net_tap_fd(const char *name, short flags)
{
	struct ifreq	ifr;
	int		fd;

	fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
	if (fd == -1)
		return (-1);
	net_ifr(&ifr, name);
	/*
	 * IFF_TUN_EXCL: a device of that name already there -- a stale
	 * persistent one, with its owner and its filter -- is EBUSY, never
	 * attached to.
	 */
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_TUN_EXCL | flags;
	if (ioctl(fd, TUNSETIFF, &ifr) == -1) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
net_tap_bridged(int rq, const char *name, const char *br)
{
	struct nl_link	b, l;
	char		dir[PATH_MAX], fl[32];
	int		fd;

	(void)snprintf(dir, sizeof(dir), "/sys/class/net/%s", name);
	if (nl_link_get(name, 0, &l) == 0 && sys_line(dir, "tun_flags", fl,
	    sizeof(fl)) == 0 && !(strtoul(fl, NULL, 16) & IFF_PERSIST)) {
		warnx("%s: running VM's tap: MAC ends as this one's, "
		    "give one another MAC", name);
		return (-1);
	}
	if (nl_link_get(name, 0, &l) == 0 && nl_link_del(rq, name) != 0) {
		warn("%s: stale one not deleted", name);
		return (-1);
	}
	if (nl_link_get(br, 0, &b) != 0) {
		warnx("%s: no bridge %s", name, br);
		return (-1);
	}
	if ((fd = net_tap_fd(name, IFF_VNET_HDR)) == -1) {
		warn("%s", name);
		return (-1);
	}
	if (nl_link_get(name, 0, &l) != 0 ||
	    net_if_sysctl("ipv6", name, "disable_ipv6", "1\n", 1) != 0 ||
	    nl_link_master(rq, l.index, b.index) != 0 ||
	    nl_link_up(rq, l.index, 1) != 0 || fcntl(fd, F_SETFD, 0) != 0) {
		warn("%s: not port of %s", name, br);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
net_tap_open(struct net_tap *nt)
{
	int	fd;

	if ((fd = net_tap_fd(nt->ifname, 0)) == -1)
		return (-1);
	if (host_end(nt) != 0) {
		(void)close(fd);
		return (-1);
	}
	nt->fd = fd;
	return (0);
}

int
net_veth_peer(const struct net_tap *nt, char *name, size_t len)
{
	int	r;

	r = snprintf(name, len, NET_VETH_PREFIX "%s",
	    nt->ifname + sizeof(NET_TAP_PREFIX) - 1);
	return (r < 0 || (size_t)r >= len ? -1 : 0);
}

/*
 * A stale veth of name over fd, deleted: a pair whose both ends are still
 * here, never moved -- one a monitor killed between its open and its
 * launch left.  A pair whose peer is in another netns is a live
 * session's, and a link of the name that is no veth -- a tap -- is no
 * veth of ours: both kept, never touched, and the make that follows
 * refused (EEXIST).
 */
static void
veth_stale(int fd, const char *name)
{
	struct nl_link	l;

	if (nl_link_get(name, 0, &l) == 0 && strcmp(l.kind, "veth") == 0 &&
	    l.link_nsid == -1)
		(void)nl_link_del(fd, name);
}

int
net_veth_pair(int fd, const char *host, const char *peer,
    const uint8_t *peer_mac)
{
	veth_stale(fd, host);
	veth_stale(fd, peer);
	return (nl_veth_add(fd, host, peer, peer_mac));
}

/*
 * The pair made (net_veth_pair), the peer down and with no address; then
 * the host end as a tap's.  A failure after the pair takes it down again.
 */
int
net_veth_open(const struct net_tap *nt)
{
	char	peer[IFNAMSIZ];
	int	fd, rv = -1;

	if (net_veth_peer(nt, peer, sizeof(peer)) != 0 ||
	    (fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	if (net_veth_pair(fd, nt->ifname, peer, NULL) == 0) {
		if (host_end(nt) == 0)
			rv = 0;
		else
			(void)nl_link_del(fd, nt->ifname);
	}
	(void)close(fd);
	return (rv);
}

int
net_veth_close(const struct net_tap *nt)
{
	int	fd, rv;

	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	rv = nl_link_del(fd, nt->ifname);
	if (rv != 0 && errno == ENODEV)
		rv = 0;
	(void)close(fd);
	return (rv);
}

int
net_ip_forward(int on)
{
	return (net_sysctl("ipv4", "ip_forward", on ? "1\n" : "0\n", 0));
}

/*
 * The net VM's policy, before its ports exist (net_tap.h).  ip_forward
 * first: writing it resets conf/all/accept_redirects.  Then conf/all,
 * which reaches the devices that exist, and conf/default, which every
 * VLAN device made after inherits: strict reverse path, ARP answered
 * only for an address on the device asked and announced from it, no
 * redirects either way.
 */
int
net_port_policy(void)
{
	static const struct {
		const char	*leaf, *val;
	} conf[] = {
		{ "rp_filter", "1\n" },
		{ "arp_ignore", "1\n" },
		{ "arp_announce", "2\n" },
		{ "accept_redirects", "0\n" },
		{ "send_redirects", "0\n" },
	};
	static const char	*dev[] = { "all", "default" };
	size_t			 i, j;

	if (net_ip_forward(0) != 0)
		return (-1);
	for (i = 0; i < sizeof(dev) / sizeof(dev[0]); i++)
		for (j = 0; j < sizeof(conf) / sizeof(conf[0]); j++)
			if (net_if_sysctl("ipv4", dev[i], conf[j].leaf,
			    conf[j].val, 0) != 0)
				return (-1);
	return (0);
}

/* The VLAN device the kernel makes of lower and tag: 0, or -1. */
static int
vlan_name(char *name, size_t len, const char *lower, uint32_t tag)
{
	int	r = snprintf(name, len, "%s.%u", lower, tag);

	if (r < 0 || (size_t)r >= len) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	return (0);
}

int
net_port_name(char *name, size_t len, const char *lower, uint32_t tag)
{
	if (tag < BUS_NET_TAG_MIN || tag > BUS_NET_TAG_MAX) {
		errno = EINVAL;
		return (-1);
	}
	if (tag != NET_TAG_UPLINK)
		return (vlan_name(name, len, lower, tag));
	if (strlcpy(name, NET_UPLINK_DEV, len) >= len) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	return (0);
}

/* VLAN device name removed: 0, or -1. */
static int
vlan_del(int s, const char *name)
{
	struct vlan_ioctl_args	va;

	memset(&va, 0, sizeof(va));
	va.cmd = DEL_VLAN_CMD;
	(void)strlcpy(va.device1, name, sizeof(va.device1));
	return (ioctl(s, SIOCSIFVLAN, &va) == -1 ? -1 : 0);
}

/*
 * One port of the net VM (net_tap.h): the VLAN device <lower>.<tag> on
 * the trunk's lower device, the tag's gateway on it, up.  dev.vm's,
 * NET_TAG_UPLINK, is a link and no client: renamed out of the ports'
 * prefix, which every client rule matches, with no address, and down.
 */
int
net_port_up(int s, const char *lower, uint32_t tag)
{
	struct vlan_ioctl_args	va;
	struct ifreq		ifr;
	struct net_tap		nt;
	char			name[IFNAMSIZ];
	int			saved;

	if (net_port_name(name, sizeof(name), lower, tag) != 0)
		return (-1);
	(void)net_tap_plan(tag, &nt);	/* a tag in range plans */
	memset(&va, 0, sizeof(va));
	va.cmd = ADD_VLAN_CMD;
	(void)strlcpy(va.device1, lower, sizeof(va.device1));
	va.u.VID = (int)tag;
	if (ioctl(s, SIOCSIFVLAN, &va) == -1)
		return (-1);
	if (tag == NET_TAG_UPLINK) {
		memset(&ifr, 0, sizeof(ifr));
		(void)vlan_name(ifr.ifr_name, sizeof(ifr.ifr_name), lower, tag);
		(void)strlcpy(ifr.ifr_newname, name, sizeof(ifr.ifr_newname));
		if (ioctl(s, SIOCSIFNAME, &ifr) == 0)
			return (0);
		saved = errno;
		(void)vlan_del(s, ifr.ifr_name);
		errno = saved;
		return (-1);
	}
	if (net_if_addr_up(s, name, nt.host_addr, nt.netmask) == 0)
		return (0);
	/* All or nothing: a half-made port would read as a held tag. */
	saved = errno;
	(void)vlan_del(s, name);
	errno = saved;
	return (-1);
}

/*
 * A port gone (net_tap.h): its VLAN device removed, which takes its
 * address, routes and neighbours with it before the ioctl returns.
 */
int
net_port_down(int s, const char *lower, uint32_t tag)
{
	char	name[IFNAMSIZ];

	if (net_port_name(name, sizeof(name), lower, tag) != 0)
		return (-1);
	return (vlan_del(s, name));
}

/* Whether the net VM takes an ADD (net_tap.h). */
int
net_port_add_valid(uint64_t tag, uint64_t addr, const uint8_t *held,
    uint64_t maxtag)
{
	struct net_tap	nt;

	return (tag >= BUS_NET_TAG_MIN && tag <= maxtag &&
	    maxtag <= BUS_NET_TAG_MAX && isclr(held, tag - 1) &&
	    net_tap_plan((uint32_t)tag, &nt) == 0 && addr == nt.guest_addr);
}

void
net_tap_close(struct net_tap *nt)
{
	if (nt->fd != -1)
		(void)close(nt->fd);
	nt->fd = -1;
}

/*
 * A sysfs line of the named NIC (sys_line), or (buf NULL) whether the
 * entry exists (net_tap.h).  -1 when absent.
 */
int
net_if_attr(const char *name, const char *leaf, char *buf, size_t len)
{
	char	dir[IFNAMSIZ + 32], path[IFNAMSIZ + 64];
	int	r;

	r = snprintf(dir, sizeof(dir), "/sys/class/net/%s", name);
	if (r < 0 || (size_t)r >= sizeof(dir))
		return (-1);
	if (buf != NULL)
		return (sys_line(dir, leaf, buf, len));
	r = snprintf(path, sizeof(path), "%s/%s", dir, leaf);
	if (r < 0 || (size_t)r >= sizeof(path))
		return (-1);
	return (access(path, F_OK));
}

/*
 * A wired, physical Ethernet NIC: ARPHRD_ETHER, a device behind it (not
 * a veth, a bridge or a tap), and no wireless side (net_tap.h).
 */
int
net_if_name_ok(const char *name)
{
	return (name[0] != '\0' && name[0] != '.' &&
	    strchr(name, '/') == NULL && strlen(name) < IFNAMSIZ);
}

int
net_if_wired(const char *name)
{
	char	buf[16];

	if (!net_if_name_ok(name))
		return (0);
	if (net_if_attr(name, "type", buf, sizeof(buf)) != 0 ||
	    strcmp(buf, "1") != 0)
		return (0);
	if (net_if_attr(name, "device", NULL, 0) != 0 ||
	    net_if_attr(name, "phy80211", NULL, 0) == 0 ||
	    net_if_attr(name, "wireless", NULL, 0) == 0)
		return (0);
	return (1);
}

/*
 * The carrier sysfs reads for a link: 1, 0, or -1 (a link that is down,
 * or a read that failed).  Kept apart from net_dhcp_carrier (netlink,
 * net_dhcp.c): that one reads only a link already up, and net_if_pick
 * runs over candidates before any of them is brought up.
 */
static int
net_if_carrier(const char *name)
{
	char	buf[8];

	if (net_if_attr(name, "carrier", buf, sizeof(buf)) != 0)
		return (-1);
	return (strcmp(buf, "1") == 0 ? 1 : 0);
}

int
net_if_choose(const struct net_if_cand *c, size_t n)
{
	size_t	i, best = n;
	int	up, best_up = 0;

	for (i = 0; i < n && i < INT_MAX; i++) {
		if (!c[i].wired)
			continue;
		up = c[i].carrier == 1;
		if (best == n || up > best_up ||
		    (up == best_up && c[i].index < c[best].index)) {
			best = i;
			best_up = up;
		}
	}
	return (best == n ? -1 : (int)best);
}

size_t
net_if_cands(struct net_if_cand **out, int max, int up_after)
{
	struct if_nameindex	*ifs, *p;
	struct net_if_cand	*c;
	size_t			 n = 0;

	*out = NULL;
	if ((ifs = if_nameindex()) == NULL)
		return (0);
	for (p = ifs; p->if_index != 0; p++)
		n++;
	if ((c = calloc(n + 1, sizeof(*c))) == NULL) {
		if_freenameindex(ifs);
		return (0);
	}
	n = 0;
	for (p = ifs; p->if_index != 0; p++) {
		if (max > 0 && p->if_index > (unsigned int)max)
			continue;
		(void)strlcpy(c[n].name, p->if_name, sizeof(c[n].name));
		c[n].index = p->if_index;
		c[n].wired = net_if_wired(p->if_name) &&
		    (p->if_index <= (unsigned int)up_after ||
		    net_if_up_nov6(p->if_name) == 0);
		c[n].carrier = c[n].wired ? net_if_carrier(p->if_name) : -1;
		n++;
	}
	if_freenameindex(ifs);
	*out = c;
	return (n);
}

int
net_if_pick(char *name, size_t len, int max, int up)
{
	struct net_if_cand	*c;
	size_t			 n;
	int			 w;

	n = net_if_cands(&c, max, up ? 0 : INT_MAX);
	if (c == NULL)
		return (-1);
	if ((w = net_if_choose(c, n)) != -1 &&
	    strlcpy(name, c[w].name, len) >= len)
		w = -1;
	free(c);
	return (w == -1 ? -1 : 0);
}

/*
 * IPv6 off, then up (net_tap.h).  No IPv6 on an uplink: bringing it up
 * would take a link-local address and a route from any router
 * advertisement, past every check of a lease.  The taps get the same
 * (net_tap_open).  Fail closed; a kernel with no IPv6 has nothing to turn
 * off.  -1 on failure, errno set.
 */
int
net_if_up_nov6(const char *name)
{
	int	s, rc;

	if (net_if_sysctl("ipv6", name, "disable_ipv6", "1\n", 1) != 0)
		return (-1);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
		return (-1);
	rc = net_if_up(s, name);
	(void)close(s);
	return (rc);
}

void
net_carrier_line_init(struct net_carrier_line *c)
{
	memset(c, 0, sizeof(*c));
	c->state = NET_CARRIER_NONE;
}

int
net_carrier_line(struct net_carrier_line *c, int r, uint64_t now)
{
	if (r != c->state) {
		if (c->state != NET_CARRIER_NONE)
			c->changes++;
		c->state = r;
		c->owed = 1;
	}
	if (!c->owed || now < c->quiet_ms)
		return (0);
	c->owed = 0;
	c->quiet_ms = now + NET_CARRIER_LINE_MS;
	return (1);
}
