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
 * net_trunk -- the monitor's side of the net VM's trunk (see
 * doc/open-questions.html #open-netvm): the monitor's own child, as its
 * DHCP engine is, never a session slot.  This file keeps the book -- which
 * ports the trunk was sent, when it may start again -- and makes the
 * trunk's config; the monitor (privsep.c) launches it, polls its control
 * end and reaps it.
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

_Static_assert(NET_SWITCH_PORTS <= 64, "a bit a port in the book");

#define TAG_BIT(tag)	NET_TRUNK_TAG_BIT(tag)

void
net_trunk_init(struct net_trunk *t)
{
	memset(t, 0, sizeof(*t));
	t->pid = -1;
	t->ctl = -1;
	t->chan = -1;
	t->link_sent = -1;
}

uint64_t
net_trunk_due_ms(const struct net_trunk *t, int live, uint64_t now)
{
	if (t->pid != -1 || live <= 0)
		return (NET_TRUNK_NOT_DUE);
	return (now >= t->next_ms ? 0 : t->next_ms - now);
}

/* The next start waits: RETRY, doubled for each end in a row, capped. */
static void
backoff(struct net_trunk *t, uint64_t now)
{
	uint64_t	wait;

	wait = session_backoff(&t->fails, NET_TRUNK_RETRY_MS,
	    NET_TRUNK_BACKOFF_MS);
	t->next_ms = now + wait;
	t->at_cap = wait >= NET_TRUNK_BACKOFF_MS;
}

int
net_trunk_capped(struct net_trunk *t)
{
	if (!t->at_cap || t->cap_said)
		return (0);
	t->cap_said = 1;
	return (1);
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
	t->lived = 0;
	t->quiet = 0;
	t->link_sent = -1;
	t->ready_by = now + NET_TRUNK_RELAY_MS;
	t->sent = 0;
	t->chan_sent = 0;
	t->dropping = 0;
	t->del_owed = 0;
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
		if ((t->del_owed & TAG_BIT(tag)) == 0)
			continue;
		if (chan_send(t, MON_SYNC_DEL, tag, 0, 0, -1) != 0)
			goto pending;
		t->del_owed &= ~TAG_BIT(tag);
	}
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++) {
		if (ports[tag - 1] < 0 || (t->sent & TAG_BIT(tag)) == 0 ||
		    ((t->chan_sent | t->dropping) & TAG_BIT(tag)) != 0)
			continue;
		(void)net_tap_plan(tag, &nt);
		if (chan_send(t, MON_SYNC_ADD, tag, nt.guest_addr,
		    (uint64_t)reach[tag - 1], -1) != 0)
			goto pending;
		t->chan_sent |= TAG_BIT(tag);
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
net_trunk_ctl_owed(struct net_trunk *t, const int *ports, uint64_t taps,
    uint64_t now)
{
	struct net_switch_ctl	r;
	uint32_t		tag;

	if (t->pid == -1 || t->killed)
		return (0);
	for (tag = 1; tag <= NET_SWITCH_PORTS; tag++) {
		if (ports[tag - 1] < 0 || (t->sent & TAG_BIT(tag)) != 0)
			continue;
		memset(&r, 0, sizeof(r));
		r.op = (taps & TAG_BIT(tag)) != 0 ? NET_SWITCH_CTL_ADD_TAP :
		    NET_SWITCH_CTL_ADD;
		r.tag = tag;
		r.rate = NET_SWITCH_PORT_RATE;
		r.burst = NET_SWITCH_PORT_BURST;
		if (net_switch_ctl_send(t->ctl, &r, ports[tag - 1]) == 0) {
			t->sent |= TAG_BIT(tag);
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
	    (t->sent & TAG_BIT(tag)) == 0)
		return (0);
	t->sent &= ~TAG_BIT(tag);
	if (t->pid == -1 || t->killed)
		return (0);
	memset(&r, 0, sizeof(r));
	r.op = NET_SWITCH_CTL_DEL;
	r.tag = tag;
	return (net_switch_ctl_send(t->ctl, &r, -1));
}

int
net_trunk_link(struct net_trunk *t, int up)
{
	struct net_switch_ctl	r;

	up = up == 1;
	if (t->pid == -1 || t->killed || !t->ready || up == t->link_sent)
		return (0);
	memset(&r, 0, sizeof(r));
	r.op = up ? NET_SWITCH_CTL_LINK_UP : NET_SWITCH_CTL_LINK_DOWN;
	if (net_switch_ctl_send(t->ctl, &r, -1) != 0)
		return (errno == EAGAIN || errno == ENOBUFS ? 0 : -1);
	t->link_sent = up;
	return (0);
}

int
net_trunk_release(struct net_trunk *t, uint32_t tag, uint64_t now)
{
	if (tag < 1 || tag > NET_SWITCH_PORTS)
		return (0);
	if ((t->chan_sent & TAG_BIT(tag)) == 0 || t->pid == -1 ||
	    t->killed)
		return (net_trunk_del(t, tag) == 0 ? 0 : -1);
	t->chan_sent &= ~TAG_BIT(tag);
	t->dropping |= TAG_BIT(tag);
	t->del_owed |= TAG_BIT(tag);
	t->drop_ms[tag - 1] = now;
	return (1);
}

int
net_trunk_chan_rec(struct net_trunk *t, const struct mon_sync_rec *r, int fd)
{
	uint32_t	tag;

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
	default:	/* MON_SYNC_DROPPED, its tag 1..NET_SWITCH_PORTS */
		tag = (uint32_t)r->tag;
		if ((t->dropping & TAG_BIT(tag)) == 0 ||
		    (t->del_owed & TAG_BIT(tag)) != 0)
			return (NET_TRUNK_REC_BAD);
		t->dropping &= ~TAG_BIT(tag);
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
		if ((t->dropping & TAG_BIT(tag)) != 0 &&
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
	/* An end of its own is a failure, a take's restart or not. */
	if (!ours)
		t->quiet = 0;
	t->gen++;
	t->ready = 0;
}

int
net_trunk_nat_path(int container, int can_run, int uplink, int dom0_lease,
    int pid1, uid_t run_uid)
{
	if (container && run_uid == 0)
		return (SESSION_NET_NONE);
	if (can_run && uplink)
		return (SESSION_NET_SWITCH);
	if (!container && dom0_lease)
		return (SESSION_NET_NAT);
	if (container && !pid1)
		return (SESSION_NET_HOST);
	return (SESSION_NET_NONE);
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
	int		quiet;

	if (pid == -1 || pid != t->pid)
		return (0);
	code = alert_for_trunk_end(t->killed && t->kill_ours, status);
	if (t->ctl != -1)
		(void)close(t->ctl);
	/* Lived: it came up (READY) and stayed -- not killed at its due. */
	if (t->lived && now - t->start_ms >= NET_TRUNK_STABLE_MS) {
		t->fails = 0;
		t->at_cap = 0;
		t->cap_said = 0;
	}
	quiet = t->quiet;
	net_trunk_started(t, -1, -1, 0);
	/* A restart for a take: no failure; the next starts at once. */
	if (quiet)
		t->next_ms = now;
	else
		backoff(t, now);
	return (code);
}

int
net_trunk_config(struct session_config *cfg, const char *daemon,
    char *errbuf, size_t errlen)
{
	const char	*real;

	/*
	 * The uid is the monitor's own for the trunk: a passwd or group
	 * entry on it would give some other process the trunk's identity.
	 */
	if ((real = session_id_real(NET_TRUNK_UID)) != NULL) {
		(void)snprintf(errbuf, errlen, "the trunk's uid %u is a real "
		    "%s", (unsigned)NET_TRUNK_UID, real);
		return (-1);
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = NET_TRUNK_NAME;
	cfg->rootfs = "/";		/* a VM never pivots */
	cfg->daemon_path = daemon;
	cfg->kind = SESSION_KIND_VM;
	cfg->net = SESSION_NET_TRUNK;
	cfg->seccomp = SESSION_SECCOMP_BASIC;
	cfg->session_uid = NET_TRUNK_UID;
	cfg->run_uid = NET_TRUNK_UID;
	cfg->run_gid = NET_TRUNK_UID;
	cfg->vm_ram = NET_TRUNK_RAM;
	cfg->cg_mem_max = NET_TRUNK_RAM + NET_TRUNK_VMM_MEM;
	cfg->bus_fd = -1;
	return (0);
}

static const uint8_t	mac_zero[NL_LINK_MAC];

void
net_trunk_pin_of(const struct nl_link *l, const char *driver,
    struct net_trunk_pin *p)
{
	memset(p, 0, sizeof(*p));
	if (memcmp(l->perm, mac_zero, sizeof(mac_zero)) != 0)
		memcpy(p->mac, l->perm, sizeof(p->mac));
	else if (strcmp(driver, "veth") == 0)
		memcpy(p->mac, l->own, sizeof(p->mac));
	else
		return;		/* random at each probe: no pin */
	if (!net_trunk_pin_none(p))
		(void)strlcpy(p->driver, driver, sizeof(p->driver));
}

int
net_trunk_pin_none(const struct net_trunk_pin *p)
{
	return (memcmp(p->mac, mac_zero, sizeof(mac_zero)) == 0);
}

int
net_trunk_pin_is(const struct net_trunk_pin *p, const struct nl_link *l,
    const char *driver)
{
	struct net_trunk_pin	q;

	if (net_trunk_pin_none(p))
		return (0);
	net_trunk_pin_of(l, driver, &q);
	return (memcmp(&q, p, sizeof(q)) == 0);
}

int
net_trunk_pin_near(const struct net_trunk_pin *p, const struct nl_link *l)
{
	return (!net_trunk_pin_none(p) &&
	    (memcmp(l->perm, p->mac, sizeof(p->mac)) == 0 ||
	    memcmp(l->own, p->mac, sizeof(p->mac)) == 0));
}

int
net_trunk_move(const struct nl_link *l, const char *name,
    const struct net_trunk_pin *pin, const char *driver)
{
	if (strcmp(l->name, name) != 0)
		return (NET_TRUNK_MOVE_RENAMED);
	if ((l->flags & IFF_UP) != 0)
		return (NET_TRUNK_MOVE_UP);
	if (l->master != 0)
		return (NET_TRUNK_MOVE_PORT);
	if (l->type != ARPHRD_ETHER)
		return (NET_TRUNK_MOVE_NOTETHER);
	if (pin != NULL && !net_trunk_pin_is(pin, l, driver))
		return (NET_TRUNK_MOVE_PIN);
	return (NET_TRUNK_MOVE_OK);
}

const char *
net_trunk_move_why(int verdict)
{
	switch (verdict) {
	case NET_TRUNK_MOVE_OK:		return ("it may be moved");
	case NET_TRUNK_MOVE_RENAMED:	return ("its name changed");
	case NET_TRUNK_MOVE_UP:		return ("it came up");
	case NET_TRUNK_MOVE_PORT:	return ("it became a port");
	case NET_TRUNK_MOVE_NOTETHER:	return ("it is not Ethernet");
	default:			return ("it is not the pinned NIC");
	}
}

/* The next take waits: 1 s doubling to 64 s. */
static void
uplink_wait(struct net_trunk_uplink *u, uint64_t now)
{
	u->next_ms = now + session_backoff(&u->fails,
	    NET_TRUNK_UPLINK_RETRY_MS, NET_TRUNK_UPLINK_BACKOFF_MS);
}

int
net_trunk_uplink_tick(struct net_trunk_uplink *u, int bound,
    const struct nl_link *links, const char *const *drivers, int n,
    const char *name, uint64_t now, int *which)
{
	struct net_trunk_pin	q;
	int			i;

	*which = -1;
	if (u->held) {
		if (bound) {
			/* Held long enough: the wait starts over. */
			if (u->fails != 0 &&
			    now - u->taken_ms >= NET_TRUNK_STABLE_MS) {
				u->fails = 0;
				u->at_cap = 0;
				u->capped = 0;
			}
			return (NET_TRUNK_UPLINK_NONE);
		}
		u->held = 0;
		u->gone_ms = now;
		/* Gone within a minute of its take: a flap, waited out. */
		if (now - u->taken_ms < NET_TRUNK_STABLE_MS)
			uplink_wait(u, now);
		return (NET_TRUNK_UPLINK_GONE);
	}
	if (!net_trunk_uplink_due(u, now))
		return (NET_TRUNK_UPLINK_NONE);
	for (i = 0; i < n; i++)
		if (net_trunk_pin_is(&u->pin, &links[i], drivers[i])) {
			*which = i;
			return (NET_TRUNK_UPLINK_TAKE);
		}
	for (i = 0; i < n; i++) {
		if (strcmp(links[i].name, name) != 0)
			continue;
		net_trunk_pin_of(&links[i], drivers[i], &q);
		/* Said already: the same pin, or, with none, the same link. */
		if (u->refusing && memcmp(&q, &u->refused, sizeof(q)) == 0 &&
		    (!net_trunk_pin_none(&q) ||
		    links[i].index == u->refused_index))
			return (NET_TRUNK_UPLINK_NONE);
		u->refused = q;
		u->refused_index = links[i].index;
		u->refusing = 1;
		*which = i;
		return (NET_TRUNK_UPLINK_REFUSE);
	}
	return (NET_TRUNK_UPLINK_NONE);
}

int
net_trunk_uplink_due(const struct net_trunk_uplink *u, uint64_t now)
{
	return (!u->held && !net_trunk_pin_none(&u->pin) && now >= u->next_ms);
}

void
net_trunk_uplink_taken(struct net_trunk_uplink *u, uint64_t now)
{
	u->held = 1;
	u->taken_ms = now;
	u->refusing = 0;
}

void
net_trunk_uplink_failed(struct net_trunk_uplink *u, uint64_t now)
{
	uplink_wait(u, now);
	u->at_cap = u->next_ms - now >= NET_TRUNK_UPLINK_BACKOFF_MS;
}

int
net_trunk_uplink_capped(struct net_trunk_uplink *u)
{
	if (!u->at_cap || u->capped)
		return (0);
	u->capped = 1;
	return (1);
}

int
net_trunk_uplink_gone_due(struct net_trunk_uplink *u, uint64_t now)
{
	if (u->held || u->gone_ms == 0 || net_trunk_pin_none(&u->pin) ||
	    now - u->gone_ms < NET_TRUNK_GONE_GRACE_MS)
		return (0);	/* no pin: ABSENT said it */
	u->gone_ms = 0;
	return (1);
}

int64_t
net_trunk_boot_gap(const struct timespec *boot, const struct timespec *mono)
{
	return (((int64_t)boot->tv_sec - (int64_t)mono->tv_sec) * 1000 +
	    ((int64_t)boot->tv_nsec - (int64_t)mono->tv_nsec) / 1000000);
}

int
net_trunk_resumed(int64_t *last, int64_t gap)
{
	int64_t	was = *last;

	*last = gap;
	return (was != -1 && gap - was > NET_TRUNK_RESUME_MS);
}
