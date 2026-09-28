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

#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <linux/sockios.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

/*
 * The tag's conntrack flushed by PID 1 (net_agent.h): the tag written,
 * one byte read, 0.  A write or read (read and write alone are in the
 * cage) that fails or comes up short, EOF -- PID 1 gone -- or another
 * byte is -1.
 */
static int
flush_tag(const struct net_agent *a, uint32_t tag)
{
	uint8_t	ok = 1;

	if (write(a->flush, &tag, sizeof(tag)) != (ssize_t)sizeof(tag) ||
	    read(a->flush, &ok, sizeof(ok)) != (ssize_t)sizeof(ok))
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
net_agent_flush_serve(int fd, int (*flush)(uint32_t), uint32_t *tag)
{
	uint8_t	ok = 0;
	ssize_t	n;

	/* MSG_TRUNC: a longer record's length, not the 4 bytes taken. */
	n = recv(fd, tag, sizeof(*tag), MSG_DONTWAIT | MSG_TRUNC);
	if (n == 0 || (n < 0 && (errno == EAGAIN || errno == EINTR)))
		return (0);
	if (n < 0)
		return (-1);
	if (n != (ssize_t)sizeof(*tag) || *tag < 1 ||
	    *tag > NET_SWITCH_PORTS) {
		errno = EINVAL;
		return (-1);
	}
	if (flush(*tag) != 0)
		return (-1);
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
		/*
		 * The device is gone, and with it an RCU grace period: nothing
		 * of the tag confirms an entry after this, so PID 1's flush
		 * is the last of its state.  Until PID 1 says so, no DROPPED.
		 */
		if (a->flush != -1 && flush_tag(a, (uint32_t)tag) != 0) {
			say(a, "was not flushed", tag);
			return (-1);
		}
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
