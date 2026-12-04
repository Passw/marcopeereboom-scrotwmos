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

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <net/if_arp.h>

#include <linux/filter.h>
#include <linux/seccomp.h>

#include <dirent.h>
#include <errno.h>
#include <limits.h>			/* PATH_MAX */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"
#include "lib/libsession/net_agent.h"
#include "lib/libsession/net_dhcp.h"	/* net_dhcp_carrier */
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */
#include "lib/libsession/net_tap.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/session_caps.h"
#include "lib/libsession/vfio_place.h"	/* VFIO_FN_MAX */

static int	join_down(struct net_agent *, const struct bus_net_wifi_join *);
static int	mode_down(struct net_agent *,
		    const struct bus_net_uplink_mode *);
static int	devvm_down(struct net_agent *, const struct bus_dev_link *);

_Static_assert(NET_SWITCH_PORTS == BUS_NET_STATS_PORTS,
    "NET_STATS has a count a port");
_Static_assert(BUS_NET_STATS_NICS == VFIO_FN_MAX,
    "NET_STATS has a count for each function the VMM takes");

static void
say(struct net_agent *a, const char *what, uint64_t tag)
{
	char	line[96];

	(void)snprintf(line, sizeof(line), "net: %s.%llu %s\n", a->lower,
	    (unsigned long long)tag, what);
	a->say(line);
}

/*
 * A port asked of PID 1 (net_agent.h): { op, tag, reach } written, one
 * byte read, 0.  A write or read (read and write alone are in the cage)
 * that fails or comes up short, EOF -- PID 1 gone -- or another byte is
 * -1.
 */
static int
ask(const struct net_agent *a, uint32_t op, uint32_t tag, uint32_t reach)
{
	uint32_t	rec[3] = { op, tag, reach };
	uint8_t		ok = 1;

	if (write(a->pid1, rec, sizeof(rec)) != (ssize_t)sizeof(rec) ||
	    read(a->pid1, &ok, sizeof(ok)) != (ssize_t)sizeof(ok))
		return (-1);
	return (ok == 0 ? 0 : -1);
}

int
net_agent_time(struct net_agent *a, const void *buf, ssize_t n,
    struct bus_msg *out)
{
	struct bus_net_time	r;

	memset(out, 0, sizeof(*out));
	if (n < 0 && errno == EINTR)
		return (0);
	if (n < 0)
		return (-1);
	if (n != (ssize_t)sizeof(r)) {	/* 0 too: a record of no bytes */
		a->say("net: time: a record of another length\n");
		return (0);
	}
	memcpy(&r, buf, sizeof(r));
	if (bus_msg_validate_net_time(&r) != 0) {
		a->say("net: time: a record of another op\n");
		return (0);
	}
	if (a->peer_minor < BUS_MINOR_NET_TIME) {
		a->say("net: time: the compositor takes none\n");
		return (0);
	}
	out->hdr.type = BUS_MSG_NET_TIME;
	out->hdr.len = sizeof(out->u.net_time);
	out->u.net_time = r;
	return (1);
}

int
net_agent_port_serve(int fd, int s, const char *lower,
    int (*flush)(uint32_t), int (*reach)(uint32_t, uint32_t), uint32_t *op,
    uint32_t *tag)
{
	uint32_t	rec[3];
	uint8_t		ok = 0;
	ssize_t		n;

	/* MSG_TRUNC: a longer record's length, not the 12 bytes taken. */
	n = recv(fd, rec, sizeof(rec), MSG_DONTWAIT | MSG_TRUNC);
	if (n == 0 || (n < 0 && (errno == EAGAIN || errno == EINTR)))
		return (0);
	if (n < 0)
		return (-1);
	if (n != (ssize_t)sizeof(rec) || (rec[0] != NET_AGENT_ADD &&
	    rec[0] != NET_AGENT_DEL) || rec[1] < 1 ||
	    rec[1] > NET_SWITCH_PORTS || (rec[0] == NET_AGENT_ADD ?
	    rec[2] < BUS_NET_REACH_GUEST || rec[2] > BUS_NET_REACH_FULL :
	    rec[2] != 0)) {
		errno = EINVAL;
		return (-1);
	}
	*op = rec[0];
	*tag = rec[1];
	if (*op == NET_AGENT_ADD) {
		/*
		 * What it reaches, before it carries a packet; dev.vm's is a
		 * link of this VM's and reaches nothing as a client.
		 */
		if ((*tag != NET_TAG_UPLINK && reach != NULL &&
		    reach(*tag, rec[2]) != 0) ||
		    net_port_up(s, lower, *tag) != 0)
			return (-1);
	} else {
		/* A tag never up has no device: nothing is left of it. */
		if (net_port_down(s, lower, *tag) != 0 && errno != ENODEV)
			return (-1);
		/*
		 * The device is gone, and with it an RCU grace period:
		 * nothing of the tag confirms an entry after this, so the
		 * flush is the last of its state.
		 */
		if (flush(*tag) != 0)
			return (-1);
	}
	if (send(fd, &ok, sizeof(ok), MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(ok))
		return (-1);
	return (1);
}

int
net_agent_cage(void)
{
	static const struct seccomp_rule	rules[] = {
		SECCOMP_ALLOW(SYS_read),
		SECCOMP_ALLOW(SYS_write),
		SECCOMP_ALLOW(SYS_writev),
		SECCOMP_ALLOW(SYS_ppoll),
		SECCOMP_ALLOW(SYS_exit),
		SECCOMP_ALLOW(SYS_exit_group),
		SECCOMP_ALLOW(SYS_rt_sigreturn),
		SECCOMP_ALLOW(SYS_restart_syscall),
	};

	return (session_caps_confine(rules,
	    sizeof(rules) / sizeof(rules[0])));
}

int
net_agent_msg(struct net_agent *a, const struct bus_msg *in,
    struct bus_msg *reply)
{
	char		line[96];
	uint64_t	tag;

	memset(reply, 0, sizeof(*reply));
	switch (in->hdr.type) {
	case BUS_MSG_NET_PORT_ADD:
		tag = in->u.net_port_add.tag;
		if (bus_msg_validate_net_port_add(&in->u.net_port_add,
		    NET_SWITCH_PORTS) != 0 || !net_port_add_valid(tag,
		    in->u.net_port_add.addr, a->held, NET_SWITCH_PORTS)) {
			say(a, "refused: past the ports, held, or not the "
			    "tag's plan", tag);
			return (0);
		}
		if (ask(a, NET_AGENT_ADD, (uint32_t)tag,
		    (uint32_t)in->u.net_port_add.reach) != 0) {
			say(a, "failed to come up", tag);
			return (-1);
		}
		setbit(a->held, tag - 1);
		say(a, "up", tag);
		return (0);
	case BUS_MSG_NET_PORT_DEL:
		tag = in->u.net_port_del.tag;
		if (bus_msg_validate_net_port_del(&in->u.net_port_del,
		    NET_SWITCH_PORTS) != 0) {
			say(a, "DEL refused: past the ports", tag);
			return (0);
		}
		/* Its device and its conntrack: until PID 1 says, no DROPPED. */
		if (ask(a, NET_AGENT_DEL, (uint32_t)tag, 0) != 0) {
			say(a, "failed to come down or was not flushed", tag);
			return (-1);
		}
		clrbit(a->held, tag - 1);
		say(a, "down", tag);
		if (a->peer_minor < BUS_MINOR_NET_PORT)
			return (0);
		reply->hdr.type = BUS_MSG_NET_PORT_DROPPED;
		reply->hdr.len = sizeof(reply->u.net_port_dropped);
		reply->u.net_port_dropped.tag = tag;
		return (1);
	case BUS_MSG_NET_WIFI_JOIN:
		return (join_down(a, &in->u.net_wifi_join));
	case BUS_MSG_NET_UPLINK_MODE:
		return (mode_down(a, &in->u.net_uplink_mode));
	case BUS_MSG_NET_DEVVM_LINK:
		return (devvm_down(a, &in->u.dev_link));
	default:
		(void)snprintf(line, sizeof(line), "net: a %s from the "
		    "compositor dropped\n", bus_msg_type_name(in->hdr.type));
		a->say(line);
		return (0);
	}
}

/*
 * The dom0's choice to PID 1, whole, in one record: never said, as it
 * holds the key.  0, or -1 when the socket fails.
 */
static int
join_down(struct net_agent *a, const struct bus_net_wifi_join *j)
{
	struct net_agent_rec	r;
	ssize_t			n;

	if (bus_msg_validate_net_wifi_join(j) != 0) {
		a->say("net: wifi: a join refused\n");
		return (0);
	}
	if (!a->card) {
		a->say("net: wifi: a join, and no card\n");
		return (0);
	}
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_WIFI_JOIN;
	r.u.join = *j;
	n = write(a->uplink, &r, sizeof(r));
	explicit_bzero(&r, sizeof(r));
	return (n == (ssize_t)sizeof(r) ? 0 : -1);
}

/*
 * The uplink's mode to PID 1, which picks between a wired link and a
 * radio, and dev.vm's place among the wired links.  0, or -1 when the
 * socket fails.
 */
static int
mode_down(struct net_agent *a, const struct bus_net_uplink_mode *m)
{
	struct net_agent_rec	r;

	if (bus_msg_validate_net_uplink_mode(m) != 0) {
		a->say("net: uplink: a mode refused\n");
		return (0);
	}
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_UPLINK_MODE;
	r.u.mode = *m;
	return (write(a->uplink, &r, sizeof(r)) == (ssize_t)sizeof(r) ? 0 :
	    -1);
}

/*
 * dev.vm's adapter to PID 1, whose links take it (the MAC's checks are
 * its).  0, or -1 when the socket fails.
 */
static int
devvm_down(struct net_agent *a, const struct bus_dev_link *l)
{
	struct net_agent_rec	r;

	if (bus_msg_validate_dev_link(l) != 0) {
		a->say("net: dev.vm: a link refused\n");
		return (0);
	}
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_DEVVM_LINK;
	r.u.devvm = *l;
	return (write(a->uplink, &r, sizeof(r)) == (ssize_t)sizeof(r) ? 0 :
	    -1);
}

int
net_agent_rec(struct net_agent *a, const void *buf, ssize_t n,
    struct bus_msg *out)
{
	struct net_agent_rec	r;

	memset(out, 0, sizeof(*out));
	if (n < 0 && errno == EINTR)
		return (0);
	if (n < 0)
		return (-1);
	memset(&r, 0, sizeof(r));
	if (n != (ssize_t)sizeof(r)) {
		a->say("net: uplink: a record of another length\n");
		return (0);
	}
	memcpy(&r, buf, sizeof(r));
	if (r.type == BUS_MSG_NET_UPLINK &&
	    bus_msg_validate_net_uplink(&r.u.uplink) == 0) {
		if (a->peer_minor < BUS_MINOR_NET_UPLINK)
			return (0);
		out->hdr.type = BUS_MSG_NET_UPLINK;
		out->hdr.len = sizeof(out->u.net_uplink);
		out->u.net_uplink = r.u.uplink;
		return (1);
	}
	if (r.type == BUS_MSG_NET_STATS &&
	    bus_msg_validate_net_stats(&r.u.stats) == 0) {
		if (a->peer_minor < BUS_MINOR_NET_STATS)
			return (0);
		out->hdr.type = BUS_MSG_NET_STATS;
		out->hdr.len = sizeof(out->u.net_stats);
		out->u.net_stats = r.u.stats;
		return (1);
	}
	if (a->peer_minor < BUS_MINOR_NET_WIFI)
		return (0);
	if (r.type == BUS_MSG_NET_WIFI_SCAN &&
	    bus_msg_validate_net_wifi_scan(&r.u.scan) == 0) {
		out->hdr.type = BUS_MSG_NET_WIFI_SCAN;
		out->hdr.len = sizeof(out->u.net_wifi_scan);
		out->u.net_wifi_scan = r.u.scan;
		return (1);
	}
	if (r.type == BUS_MSG_NET_WIFI_LINK &&
	    bus_msg_validate_net_wifi_link(&r.u.link) == 0) {
		out->hdr.type = BUS_MSG_NET_WIFI_LINK;
		out->hdr.len = sizeof(out->u.net_wifi_link);
		out->u.net_wifi_link = r.u.link;
		return (1);
	}
	a->say("net: uplink: a record refused\n");
	return (0);
}

int
net_agent_count(const struct nl_link *l, int swap, struct bus_net_count *c)
{
	memset(c, 0, sizeof(*c));
	if (l->index <= 0 || !l->counted)
		return (-1);
	c->ifindex = (uint64_t)l->index;
	c->rx_bytes = swap ? l->tx_bytes : l->rx_bytes;
	c->rx_pkts = swap ? l->tx_pkts : l->rx_pkts;
	c->tx_bytes = swap ? l->rx_bytes : l->tx_bytes;
	c->tx_pkts = swap ? l->rx_pkts : l->tx_pkts;
	c->drops = l->drops;
	return (0);
}

/* dev's counters, from rtnetlink, into *c: 0, or -1: none. */
static int
count_read(const char *dev, int swap, struct bus_net_count *c)
{
	struct nl_link	l;

	memset(c, 0, sizeof(*c));
	if (nl_link_get(dev, 0, &l) != 0)
		return (-1);
	return (net_agent_count(&l, swap, c));
}

/* The last part of the link path into buf: 0, or -1. */
static int
link_base(const char *path, char *buf, size_t len)
{
	char	to[PATH_MAX];
	char	*b;
	ssize_t	n;

	if ((n = readlink(path, to, sizeof(to) - 1)) < 0)
		return (-1);
	to[n] = '\0';
	b = strrchr(to, '/');
	return (strlcpy(buf, b != NULL ? b + 1 : to, len) < len ? 0 : -1);
}

int
net_agent_nics(const char *sys, struct net_nic *nic, int max)
{
	char		 dir[PATH_MAX], path[PATH_MAX], sub[16], addr[16];
	struct net_nic	 n;
	struct dirent	*d;
	DIR		*dp;
	unsigned	 slot, fn;
	char		 end;
	int		 k, i;

	k = 0;
	if (snprintf(dir, sizeof(dir), "%s/class/net", sys) >=
	    (int)sizeof(dir) || (dp = opendir(dir)) == NULL)
		return (0);
	while ((d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.' ||
		    strlen(d->d_name) >= sizeof(n.name) ||
		    snprintf(dir, sizeof(dir), "%s/class/net/%s/device", sys,
		    d->d_name) >= (int)sizeof(dir) ||
		    snprintf(path, sizeof(path), "%s/subsystem", dir) >=
		    (int)sizeof(path) ||
		    link_base(path, sub, sizeof(sub)) != 0 ||
		    strcmp(sub, "pci") != 0 ||
		    link_base(dir, addr, sizeof(addr)) != 0 ||
		    sscanf(addr, "0000:00:%2x.%1u%c", &slot, &fn, &end) != 2 ||
		    strlen(addr) != 12 || fn > 7 ||
		    !VFIO_PLACE_OK(slot << 3 | fn))
			continue;
		memset(&n, 0, sizeof(n));
		(void)strlcpy(n.name, d->d_name, sizeof(n.name));
		n.at = slot << 3 | fn;
		/* By function, the lowest max kept. */
		for (i = k; i > 0 && nic[i - 1].at > n.at; i--)
			if (i < max)
				nic[i] = nic[i - 1];
		if (i < max) {
			nic[i] = n;
			if (k < max)
				k++;
		}
	}
	(void)closedir(dp);
	return (k);
}

int
net_agent_links(int s, struct net_links *l)
{
	static const uint8_t	 tmac[] = NET_TRUNK_MAC;
	struct if_nameindex	*ifs, *p;
	struct ifreq		 ifr;

	memset(l, 0, sizeof(*l));
	if ((ifs = if_nameindex()) == NULL)
		return (-1);
	for (p = ifs; p->if_index != 0; p++) {
		net_ifr(&ifr, p->if_name);
		if (ioctl(s, SIOCGIFHWADDR, &ifr) != 0 ||
		    ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER)
			continue;
		if (memcmp(ifr.ifr_hwaddr.sa_data, tmac, sizeof(tmac)) == 0)
			(void)strlcpy(l->trunk, p->if_name, IFNAMSIZ);
		else if (strncmp(p->if_name, "wlan", 4) == 0) {
			if (l->nradio < NET_AGENT_LINKS)
				(void)strlcpy(l->radio[l->nradio++], p->if_name,
				    IFNAMSIZ);
		} else if (l->nwired < NET_AGENT_LINKS)
			(void)strlcpy(l->wired[l->nwired++], p->if_name,
			    IFNAMSIZ);
	}
	if_freenameindex(ifs);
	return (l->trunk[0] == '\0' ? -1 : 0);
}

const char *
net_agent_wired(const struct net_links *l, const char *cur, int *out,
    int devvm_first)
{
	int	i, on_dev, is_dev, first;

	/*
	 * The rank: dev.vm's link last, a NIC with carrier takes the uplink
	 * from it at once; first, it takes the uplink from a NIC at once.
	 */
	first = devvm_first != 0;
	on_dev = strcmp(cur, NET_UPLINK_DEV) == 0;
	for (i = 0; on_dev != first && i < l->nwired; i++) {
		is_dev = strcmp(l->wired[i], NET_UPLINK_DEV) == 0;
		if (is_dev == first && net_dhcp_carrier(l->wired[i]) == 1) {
			*out = 0;
			return (l->wired[i]);
		}
	}
	if (cur[0] != '\0' && net_dhcp_carrier(cur) != 0) {
		*out = 0;
		return (cur);
	}
	for (i = 0; i < l->nwired; i++) {
		if (net_dhcp_carrier(l->wired[i]) != 1)
			continue;
		if (cur[0] != '\0' && ++*out < NET_AGENT_HOLD)
			return (cur);
		*out = 0;
		return (l->wired[i]);
	}
	*out = 0;
	return (cur);
}

void
net_agent_stats(const char *lower, const char *uplink,
    const struct net_nic *nic, int nnic, uint64_t ms,
    struct bus_net_stats *s)
{
	char		name[IFNAMSIZ];
	uint32_t	tag;
	int		i;

	memset(s, 0, sizeof(*s));
	s->ms = ms;
	if (uplink[0] != '\0' && count_read(uplink, 0, &s->up) == 0)
		s->uplink = 1;
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++)
		if (net_port_name(name, sizeof(name), lower, tag) == 0 &&
		    count_read(name, 1, &s->port[tag - 1]) == 0)
			setbit(s->held, tag - 1);
	for (i = 0; i < nnic && i < BUS_NET_STATS_NICS; i++) {
		s->nic[i].at = nic[i].at;
		if (nic[i].name[0] != '\0')
			(void)count_read(nic[i].name, 0, &s->nic[i].c);
	}
	s->nnic = (uint64_t)i;
}
