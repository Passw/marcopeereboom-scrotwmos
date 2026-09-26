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
#include <sys/syscall.h>

#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <linux/sockios.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "lib/libsession/net_agent.h"
#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */
#include "lib/libsession/net_tap.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/session_caps.h"

_Static_assert(NET_SWITCH_PORTS <= 64, "held has a bit a tag");

static void
say(struct net_agent *a, const char *what, uint64_t tag)
{
	char	line[96];

	(void)snprintf(line, sizeof(line), "net: %s.%llu %s\n", a->lower,
	    (unsigned long long)tag, what);
	a->say(line);
}

int
net_agent_cage(void)
{
	static const struct seccomp_rule	rules[] = {
		SECCOMP_ALLOW(SYS_read),
		SECCOMP_ALLOW(SYS_write),
		SECCOMP_ALLOW(SYS_writev),
		SECCOMP_ALLOW(SYS_exit),
		SECCOMP_ALLOW(SYS_exit_group),
		SECCOMP_ALLOW(SYS_rt_sigreturn),
		SECCOMP_ALLOW(SYS_restart_syscall),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCSIFVLAN),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCSIFADDR),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCSIFNETMASK),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCSIFFLAGS),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCGIFFLAGS),
	};
	const uint64_t				keep = 1ULL << CAP_NET_ADMIN;

	if (session_caps_drop_phase1(keep) != 0 ||
	    session_caps_drop_phase2(keep) != 0)
		return (-1);
	return (seccomp_install_rules(rules, sizeof(rules) / sizeof(rules[0]),
	    SECCOMP_RET_KILL_PROCESS));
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
		if (net_port_up(a->s, a->lower, (uint32_t)tag) != 0) {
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
		/* A tag it never had up has no device: nothing is left. */
		if (net_port_down(a->s, a->lower, (uint32_t)tag) != 0 &&
		    errno != ENODEV) {
			say(a, "failed to come down", tag);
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
	default:
		(void)snprintf(line, sizeof(line), "net: a %s from the "
		    "compositor dropped\n", bus_msg_type_name(in->hdr.type));
		a->say(line);
		return (0);
	}
}
