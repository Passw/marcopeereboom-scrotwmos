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

#ifndef _NET_AGENT_H_
#define _NET_AGENT_H_

/*
 * net_agent -- the net VM's agent, one bus message at a time
 * (bus_msg.h's receiver rules).
 * The compositor relays the monitor's port plan; the agent brings a port
 * up on its ADD and down on its DEL, and answers every DEL with a
 * DROPPED once nothing keyed on the tag remains.  It keeps no other
 * state: a fresh net VM holds nothing, and the plan is replayed to it.
 */

#include <sys/types.h>

#include <stdint.h>

#include "lib/libbus/bus_msg.h"

struct net_agent {
	int		 s;		/* AF_INET, for the port ioctls */
	const char	*lower;		/* the trunk's device, "eth0" */
	uint64_t	 held;		/* bit tag - 1: a port it has up */
	uint64_t	 peer_minor;	/* the compositor's bus minor */
	void		(*say)(const char *line);	/* the log */
	int		 flush;		/* PID 1's end for a DEL's flush; -1 none */
};

/*
 * One message from the compositor.  NET_PORT_ADD: refused and said --
 * a tag past the switch's ports, held, or an address not the tag's
 * plan (net_port_add_valid) -- or the port brought up.  NET_PORT_DEL: the
 * port brought down, held or not; then, with flush, the tag's conntrack
 * flushed by PID 1 -- the tag, a uint32_t, written on flush and one
 * byte, 0, read back -- and a NET_PORT_DROPPED put in *reply for a peer
 * at minor 2 or more.  Any other type: said and dropped.
 * Returns 1 when *reply is to be sent, 0 when nothing is, and -1 when a
 * port could not go up or come down, or its flush was not said done: the
 * net VM stops, as a port half made or half gone is not served on, and
 * no DROPPED goes out.
 */
int	net_agent_msg(struct net_agent *a, const struct bus_msg *in,
	    struct bus_msg *reply);

/*
 * PID 1's side of a DEL's flush: one record from the agent's socket on
 * fd, taken without a wait -- a record of another length or a tag past
 * the switch's ports is the agent's failure -- the tag flushed by flush
 * (net_nat_ct_flush: the address is the tag's plan's, never the agent's
 * word), and one byte, 0, sent without a wait: an agent that reads no
 * answer cannot hold PID 1.  1 with *tag when it flushed one; 0 when
 * there was nothing to read, or EOF (the agent's reap says that); -1
 * with errno for a bad record, a failed flush or an answer not sent.
 */
int	net_agent_flush_serve(int fd, int (*flush)(uint32_t), uint32_t *tag);

/*
 * A record from the time socket (3d: swm-ntp's, n bytes of buf as read):
 * a struct bus_net_time that bus_msg_validate_net_time takes, put in
 * *out as the NET_TIME to send, for a compositor at minor 3 or more.  1
 * when *out is to be sent; 0 when nothing is -- a record of another
 * length or op -- n 0 among them, a record of no bytes -- or a
 * compositor before minor 3, said; -1 on a failed read (n < 0 but
 * EINTR), and the net VM stops.  PID 1 holds the other end for the net
 * VM's life: the socket gone is the caller's POLLHUP, never an n.
 */
int	net_agent_time(struct net_agent *a, const void *buf, ssize_t n,
	    struct bus_msg *out);

/*
 * The agent's cage, entered once its wire is open and its connection
 * set up: CAP_NET_ADMIN alone -- permitted, effective and bounding; none
 * inheritable or ambient; no_new_privs -- then a filter that lets through
 * read, write, writev, ppoll (the bus and the time socket), exit and
 * five interface ioctls (SIOCSIFVLAN,
 * SIOCSIFADDR, SIOCSIFNETMASK, SIOCSIFFLAGS, SIOCGIFFLAGS) and kills the
 * process on anything else.  What that holds: no open, so no sysctl --
 * ip_forward among them; no socket, so no netlink; no route ioctl, as it
 * is not among the five; no fork, no exec.  What it does not: seccomp
 * reads no ioctl argument, so those ioctls reach any device -- any
 * address and mask, any flag (eth0 down or promiscuous), any SIOCSIFVLAN
 * command (a VLAN on any device, the netns's name type, a VLAN's flags)
 * -- and the agent is trusted with which address sits on which port.  Its socket for the
 * ioctls is made before.  0, or -1 with errno and the process as it was
 * or half-caged: the caller exits.
 */
int	net_agent_cage(void);

#endif
