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
 * net_trunk -- the monitor's side of the net VM's trunk: the monitor's own
 * child, as its DHCP engine is, never a session slot.  This file keeps the
 * book -- which ports the trunk was sent, when it may start again -- and
 * makes the trunk's config; the monitor (privsep.c) launches it, polls its
 * control end and reaps it.
 *
 * The book: a bit a tag (tag = slot + 1), set when the trunk took the
 * port's ADD.  The monitor's tick sends an ADD for every live port whose
 * bit is clear -- the first start, a restart and a replay are the one
 * loop -- and a release sends a DEL only for a port whose bit is set.  A
 * send the trunk does not take at once (EAGAIN, ENOBUFS) waits, and the
 * control end is polled for room; any other failure, a DEL that fails,
 * the control end hanging up, or no send taken for NET_TRUNK_STALL_MS
 * while one waits, and the monitor kills the trunk.  Killed, it is sent nothing until the reap, which clears the
 * book: the next trunk takes every live port again.
 *
 * The restart: after any end -- whatever the exit code, since a guest can
 * make the VMM exit 1 (a KVM internal error) as well as a broken release
 * can -- a doubling backoff, capped, reset once a trunk lived
 * NET_TRUNK_STABLE_MS.  No latch, so neither a guest nor a compositor
 * word switches every client's network off, and nothing spins.  It starts
 * only while a switch port is live.
 *
 * The sync channel: the trunk's guest learns its ports from the
 * compositor, which relays the monitor's plan on the trunk's bus.  Each
 * start and each kill is a new generation, and every record names it.  A
 * second book says which ports went on the channel, once the relay said
 * READY; a release of such a port owes a DEL there and holds the slot --
 * its switch end open -- until the DROPPED of that generation comes
 * back; then the control DEL, and the slot is free.  No READY, or a
 * DROPPED NET_TRUNK_RELAY_MS late, and the monitor kills the trunk; its
 * reap frees every held slot, as a fresh net VM holds nothing.  The
 * monitor's tick is the one sender of the net's records on the channel
 * too; the only other record the monitor sends, a dead end, goes once,
 * before the loop.
 *
 * Not thread-safe: the monitor's loop alone calls it.  Time is the
 * caller's CLOCK_MONOTONIC, milliseconds.
 */

#include "lib/libsession/net_trunk.h"

#include "lib/libsession/alert.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "lib/libcompat/strl.h"

#include <sys/types.h>

#include <net/if_arp.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void
net_trunk_init(struct net_trunk *t)
{
	memset(t, 0, sizeof(*t));
	t->pid = -1;
	t->ctl = -1;
	t->chan = -1;
}

uint64_t
net_trunk_due_ms(const struct net_trunk *t, int live, uint64_t now)
{
	if (t->pid != -1 || live <= 0)
		return (NET_TRUNK_NOT_DUE);
	return (session_restart_due_ms(&t->rs, now));
}

/* The next start waits: RETRY, doubled for each end in a row, capped. */
static void
backoff(struct net_trunk *t, uint64_t now)
{
	session_restart_end(&t->rs, now, NET_TRUNK_RETRY_MS,
	    NET_TRUNK_BACKOFF_MS);
}

int
net_trunk_capped(struct net_trunk *t)
{
	return (session_restart_capped(&t->rs));
}

void
net_trunk_started(struct net_trunk *t, pid_t pid, int ctl, uint64_t now)
{
	t->pid = pid;
	t->ctl = ctl;
	t->killed = 0;
	t->kill_ours = 0;
	t->gen++;
	t->ready = 0;
	t->lease = 0;
	t->lived = 0;
	t->ready_by = now + NET_TRUNK_RELAY_MS;
	memset(t->sent, 0, sizeof(t->sent));
	memset(t->chan_sent, 0, sizeof(t->chan_sent));
	memset(t->dropping, 0, sizeof(t->dropping));
	memset(t->del_owed, 0, sizeof(t->del_owed));
	t->chan_pend = 0;
	t->pend_ms = 0;
	t->start_ms = now;
}

/* One record of this generation on the sync channel; net_rec_send's. */
static int
chan_send(struct net_trunk *t, uint64_t op, uint64_t tag, uint64_t addr,
    uint64_t reach, int fd)
{
	struct mon_sync_rec	r;

	r.op = op;
	r.gen = t->gen;
	r.tag = tag;
	r.addr = addr;
	r.reach = reach;
	return (net_rec_send(t->chan, &r, sizeof(r), fd));
}

int
net_trunk_bus(struct net_trunk *t, int fd)
{
	int	rc;

	rc = t->chan == -1 ? -1 : chan_send(t, MON_SYNC_TRUNK, 0, 0, 0, fd);
	(void)close(fd);
	return (rc == 0 ? 0 : -1);
}

int
net_trunk_chan_owed(struct net_trunk *t, const int *ports, const int *reach)
{
	struct net_tap	nt;
	uint32_t	tag;

	if (t->pid == -1 || t->killed || !t->ready || t->chan == -1)
		return (0);
	t->chan_pend = 0;
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++) {
		if (isclr(t->del_owed, tag - 1))
			continue;
		if (chan_send(t, MON_SYNC_DEL, tag, 0, 0, -1) != 0)
			goto pending;
		clrbit(t->del_owed, tag - 1);
	}
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++) {
		if (ports[tag - 1] < 0 || isclr(t->sent, tag - 1) ||
		    isset(t->chan_sent, tag - 1) || isset(t->dropping, tag - 1))
			continue;
		(void)net_tap_plan(tag, &nt);
		if (chan_send(t, MON_SYNC_ADD, tag, nt.guest_addr,
		    (uint64_t)reach[tag - 1], -1) != 0)
			goto pending;
		setbit(t->chan_sent, tag - 1);
	}
	return (0);
pending:
	if (errno != EAGAIN && errno != ENOBUFS)
		return (-1);
	t->chan_pend = 1;
	return (0);
}

void
net_trunk_start_failed(struct net_trunk *t, uint64_t now)
{
	backoff(t, now);
}

int
net_trunk_ctl_owed(struct net_trunk *t, const int *ports,
    const uint64_t *rate, const uint8_t *taps, uint64_t now)
{
	struct net_switch_ctl	r;
	uint32_t		tag;
	int			sent;

	if (t->pid == -1 || t->killed)
		return (0);
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++) {
		sent = isset(t->sent, tag - 1) != 0;
		if (ports[tag - 1] < 0 ||
		    (sent && t->rate[tag - 1] == rate[tag - 1]))
			continue;
		memset(&r, 0, sizeof(r));
		if (sent)
			r.op = NET_SWITCH_CTL_RATE;
		else
			r.op = isset(taps, tag - 1) ? NET_SWITCH_CTL_ADD_TAP :
			    NET_SWITCH_CTL_ADD;
		r.tag = tag;
		r.rate = rate[tag - 1];
		r.burst = NET_SWITCH_BURST(r.rate);
		if (net_switch_ctl_send(t->ctl, &r, sent ? -1 :
		    ports[tag - 1]) == 0) {
			setbit(t->sent, tag - 1);
			t->rate[tag - 1] = r.rate;
			t->pend_ms = 0;		/* it takes: no stall */
			continue;
		}
		if (errno != EAGAIN && errno != ENOBUFS)
			return (-1);		/* gone, or our bug: kill it */
		if (t->pend_ms == 0)
			t->pend_ms = now;
		return (now - t->pend_ms > NET_TRUNK_STALL_MS ? -1 : 0);
	}
	t->pend_ms = 0;
	return (0);
}

int
net_trunk_del(struct net_trunk *t, uint32_t tag)
{
	struct net_switch_ctl	r;

	if (tag < 1 || tag > NET_SWITCH_PORTS ||
	    isclr(t->sent, tag - 1))
		return (0);
	clrbit(t->sent, tag - 1);
	if (t->pid == -1 || t->killed)
		return (0);
	memset(&r, 0, sizeof(r));
	r.op = NET_SWITCH_CTL_DEL;
	r.tag = tag;
	return (net_switch_ctl_send(t->ctl, &r, -1));
}

int
net_trunk_release(struct net_trunk *t, uint32_t tag, uint64_t now)
{
	if (tag < 1 || tag > NET_SWITCH_PORTS)
		return (0);
	if (isclr(t->chan_sent, tag - 1) || t->pid == -1 ||
	    t->killed)
		return (net_trunk_del(t, tag) == 0 ? 0 : -1);
	clrbit(t->chan_sent, tag - 1);
	setbit(t->dropping, tag - 1);
	setbit(t->del_owed, tag - 1);
	t->drop_ms[tag - 1] = now;
	return (1);
}

int
net_trunk_chan_rec(struct net_trunk *t, const struct mon_sync_rec *r, int fd)
{
	uint32_t	tag;
	int		lease;

	if (!mon_sync_mon_valid(r, fd))
		return (NET_TRUNK_REC_BAD);
	/* Stale: a killed or gone trunk's generation is behind already;
	 * one that claims a killed trunk's new one is taken for nothing. */
	if (r->gen != t->gen || t->pid == -1 || t->killed)
		return (NET_TRUNK_REC_NONE);
	switch (r->op) {
	case MON_SYNC_READY:
		t->ready = 1;
		t->lived = 1;
		return (NET_TRUNK_REC_READY);
	case MON_SYNC_LOST:
		return (NET_TRUNK_REC_KILL);
	case MON_SYNC_TIME:
		return (t->ready ? NET_TRUNK_REC_TIME : NET_TRUNK_REC_BAD);
	case MON_SYNC_UPLINK:
		if (!t->ready)
			return (NET_TRUNK_REC_BAD);
		lease = r->tag == MON_SYNC_UPLINK_LEASE;
		if (lease == t->lease)
			return (NET_TRUNK_REC_NONE);
		t->lease = lease;
		return (NET_TRUNK_REC_UPLINK);
	default:	/* MON_SYNC_DROPPED, its tag 1..NET_SWITCH_PORTS */
		tag = (uint32_t)r->tag;
		if (isclr(t->dropping, tag - 1) ||
		    isset(t->del_owed, tag - 1))
			return (NET_TRUNK_REC_BAD);
		clrbit(t->dropping, tag - 1);
		return (net_trunk_del(t, tag) == 0 ? NET_TRUNK_REC_FREE :
		    NET_TRUNK_REC_FREE_KILL);
	}
}

int
net_trunk_overdue(const struct net_trunk *t, uint64_t now)
{
	uint32_t	tag;

	if (t->pid == -1 || t->killed)
		return (0);
	if (!t->ready && now > t->ready_by)
		return (1);
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++)
		if (isset(t->dropping, tag - 1) &&
		    now - t->drop_ms[tag - 1] > NET_TRUNK_RELAY_MS)
			return (1);
	return (0);
}

int
net_trunk_wants_write(const struct net_trunk *t)
{
	return (t->pid != -1 && !t->killed && t->pend_ms != 0);
}

int
net_trunk_chan_wants_write(const struct net_trunk *t)
{
	return (t->pid != -1 && !t->killed && t->chan_pend);
}

void
net_trunk_killed(struct net_trunk *t, int ours)
{
	t->killed = 1;
	t->kill_ours = ours;
	t->gen++;
	t->ready = 0;
	t->lease = 0;
}

int
net_trunk_nat_path(int container, int can_run, int nic, int dom0_lease,
    int byol, uid_t run_uid)
{
	if (container && run_uid == 0)
		return (SESSION_NET_NONE);
	if (can_run && nic)
		return (SESSION_NET_SWITCH);
	if (dom0_lease && (!container || byol))
		return (SESSION_NET_NAT);
	return (SESSION_NET_NONE);
}

int
net_trunk_nic_waits(int container, int can_run, int dom0_lease, int byol,
    uid_t run_uid)
{
	return (net_trunk_nat_path(container, can_run, 0, dom0_lease, byol,
	    run_uid) == SESSION_NET_NONE && net_trunk_nat_path(container,
	    can_run, 1, dom0_lease, byol, run_uid) == SESSION_NET_SWITCH);
}

static int
waiter_ends(const struct net_trunk_waiter *w)
{
	return (w->active && w->waits && !w->ending);
}

size_t
net_trunk_waits_n(const struct net_trunk_waiter *w, size_t n)
{
	size_t	i, k = 0;

	for (i = 0; i < n; i++)
		k += waiter_ends(&w[i]);
	return (k);
}

size_t
net_trunk_waits_end(struct net_trunk_waiter *w, size_t n, char *names,
    size_t len)
{
	size_t	i, k = 0;

	names[0] = '\0';
	for (i = 0; i < n; i++) {
		if (!waiter_ends(&w[i]))
			continue;
		w[i].waits = 0;
		w[i].ending = 1;
		if (k++ != 0)
			(void)strlcat(names, ", ", len);
		(void)strlcat(names, w[i].name, len);
	}
	return (k);
}

int
net_trunk_exiting(const char *stat)
{
	const char	*p;
	char		*e;
	unsigned long	 flags;
	int		 f;

	/* The comm may hold spaces and parens: fields follow the last. */
	if ((p = strrchr(stat, ')')) == NULL || p[1] != ' ')
		return (-1);
	p += 2;				/* field 3, the state */
	for (f = 3; f < 9; f++) {
		if ((p = strchr(p, ' ')) == NULL)
			return (-1);
		p++;
	}
	errno = 0;
	flags = strtoul(p, &e, 10);
	if (e == p || errno != 0 || (*e != ' ' && *e != '\0'))
		return (-1);
	return ((flags & NET_TRUNK_PF_EXITING) != 0);
}

uint32_t
net_trunk_reaped(struct net_trunk *t, pid_t pid, int status, uint64_t now)
{
	uint32_t	code;

	if (pid == -1 || pid != t->pid)
		return (0);
	code = alert_for_trunk_end(t->killed && t->kill_ours, status,
	    session_cgroup_oom(NET_TRUNK_NAME));
	if (t->ctl != -1)
		(void)close(t->ctl);
	/* Lived: it came up (READY) and stayed -- not killed at its due. */
	if (t->lived && now - t->start_ms >= NET_TRUNK_STABLE_MS) {
		session_restart_lived(&t->rs);
	}
	net_trunk_started(t, -1, -1, 0);
	backoff(t, now);
	return (code);
}

int
net_trunk_config(struct session_config *cfg, const char *daemon,
    char *errbuf, size_t errlen)
{
	if (session_monitor_vm_config(cfg, NET_TRUNK_NAME, daemon, NET_TRUNK_UID,
	    "the trunk", NET_TRUNK_RAM, NET_TRUNK_VMM_MEM, errbuf, errlen) != 0)
		return (-1);
	cfg->net = SESSION_NET_TRUNK;
	return (0);
}

int
net_nicm_config(struct session_config *cfg, const char *daemon,
    char *errbuf, size_t errlen)
{
	if (session_monitor_vm_config(cfg, NET_NICM_NAME, daemon,
	    NET_NICM_UID, "a NIC measure", NET_TRUNK_RAM, NET_TRUNK_VMM_MEM,
	    errbuf, errlen) != 0)
		return (-1);
	cfg->net = SESSION_NET_TRUNK;
	return (0);
}

