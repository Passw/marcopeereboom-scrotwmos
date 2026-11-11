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

#include <sys/socket.h>
#include <sys/syscall.h>

#include <linux/filter.h>
#include <linux/seccomp.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/net_agent.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */
#include "lib/libsession/net_tap.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/session_caps.h"

static int	join_down(struct net_agent *, const struct bus_net_wifi_join *);
static int	mode_down(struct net_agent *,
		    const struct bus_net_uplink_mode *);

_Static_assert(NET_SWITCH_PORTS <= 64, "held has a bit a tag");
_Static_assert(NET_SWITCH_PORTS == BUS_NET_STATS_PORTS,
    "NET_STATS has a count a port");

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
		/* What it reaches, before it carries a packet. */
		if ((reach != NULL && reach(*tag, rec[2]) != 0) ||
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
		a->held |= 1ULL << (tag - 1);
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
		a->held &= ~(1ULL << (tag - 1));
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
	if (a->wifi <= 0) {
		a->say("net: wifi: a join, and no card\n");
		return (0);
	}
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_WIFI_JOIN;
	r.u.join = *j;
	n = write(a->wifi, &r, sizeof(r));
	explicit_bzero(&r, sizeof(r));
	return (n == (ssize_t)sizeof(r) ? 0 : -1);
}

/*
 * The uplink's mode to PID 1, which picks between a wired NIC and a
 * radio: with no radio, there is nothing to pick.  0, or -1 when the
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
	if (a->wifi <= 0)
		return (0);
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_UPLINK_MODE;
	r.u.mode = *m;
	return (write(a->wifi, &r, sizeof(r)) == (ssize_t)sizeof(r) ? 0 : -1);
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

/* sys/dev/statistics/file's number (or sys/dev/file's), 0 none. */
static uint64_t
stat_num(const char *sys, const char *dev, const char *file)
{
	char		path[160], buf[32], *end;
	uint64_t	v;
	ssize_t		n;
	int		fd;

	if (snprintf(path, sizeof(path), "%s/%s/%s%s", sys, dev,
	    strcmp(file, "ifindex") == 0 ? "" : "statistics/", file) >=
	    (int)sizeof(path) || (fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	errno = 0;
	v = strtoull(buf, &end, 10);
	return (errno != 0 || end == buf ? 0 : v);
}

/* dev's counters into *c, rx and tx swapped when swap; 0, or -1: none. */
static int
count_read(const char *sys, const char *dev, int swap,
    struct bus_net_count *c)
{
	memset(c, 0, sizeof(*c));
	if ((c->ifindex = stat_num(sys, dev, "ifindex")) == 0)
		return (-1);
	c->rx_bytes = stat_num(sys, dev, swap ? "tx_bytes" : "rx_bytes");
	c->rx_pkts = stat_num(sys, dev, swap ? "tx_packets" : "rx_packets");
	c->tx_bytes = stat_num(sys, dev, swap ? "rx_bytes" : "tx_bytes");
	c->tx_pkts = stat_num(sys, dev, swap ? "rx_packets" : "tx_packets");
	c->drops = stat_num(sys, dev, "rx_dropped") +
	    stat_num(sys, dev, "tx_dropped");
	return (0);
}

void
net_agent_stats(const char *sys, const char *lower, const char *uplink,
    uint64_t ms, struct bus_net_stats *s)
{
	char		name[IFNAMSIZ];
	uint32_t	tag;

	memset(s, 0, sizeof(*s));
	s->ms = ms;
	if (uplink[0] != '\0' && count_read(sys, uplink, 0, &s->up) == 0)
		s->uplink = 1;
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++)
		if (net_port_name(name, sizeof(name), lower, tag) == 0 &&
		    count_read(sys, name, 1, &s->port[tag - 1]) == 0)
			s->held |= 1ULL << (tag - 1);
}
