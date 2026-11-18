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
 * wl_f11.c -- F11, the time travel panel (doc/design-timemachine.md,
 * "The screen").  The body's lines keep their rows in every state: line
 * 1 where the user is, F11_FIELD to F11_FIELD_END the fields, a label and
 * one value each, F11_ANSWER the answer, F11_HEADER the list's header,
 * the list from F11_LIST; a question is a box in the middle of the body,
 * over what is there.  Line 0, at the foot, is the keys line: the keys
 * that work now, as many as fit, then h help, a page of every key and
 * what it does, and Esc.
 */

#include "bin/swm-wl/wl_f11.h"
#include "lib/libsession/mon_place.h"	/* PLACE_* */
#include "lib/libsession/mon_points.h"	/* POINTS_* */

#include <stdio.h>
#include <string.h>

#define F11_BOX		76	/* a question's box, inside its edges */
/* The box's left edge, the box in the middle of the body. */
#define F11_BOX_LEFT	((F11_WIDTH - F11_BOX - 2) / 2)
/* The longest sentence a box line is made from, before its cut to the box. */
#define F11_SENTENCE	(F11_BOX + 32)

const char *
panel_gib(char *buf, size_t len, long long mib)
{
	if (mib < 0)
		return ("-");
	if (mib < 1024)		/* never "0.0 GiB" */
		(void)snprintf(buf, len, "%lld MiB", mib);
	else
		(void)snprintf(buf, len, "%lld.%lld GiB", mib / 1024,
		    (mib % 1024) * 10 / 1024);
	return (buf);
}

const char *
panel_rate(char *buf, size_t len, int kib)
{
	if (kib < 0)
		return ("-");
	if (kib < 1024)
		(void)snprintf(buf, len, "%d KiB/s", kib);
	else if (kib < 1024 * 1024)
		(void)snprintf(buf, len, "%d.%d MiB/s", kib / 1024,
		    kib % 1024 * 10 / 1024);
	else
		(void)snprintf(buf, len, "%d.%d GiB/s", kib / (1024 * 1024),
		    kib % (1024 * 1024) * 10 / (1024 * 1024));
	return (buf);
}

/* A count, or "-" below 0. */
static const char *
panel_count(char *buf, size_t len, long long v)
{
	if (v < 0)
		return ("-");
	(void)snprintf(buf, len, "%lld", v);
	return (buf);
}

void
panel_net_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, "  %-12s %-7s %11s %11s %9s %9s %8s  "
	    "last minute", "port", "role", "rx/s", "tx/s", "rx pkt/s",
	    "tx pkt/s", "drops");
}

void
panel_net_row(char *raw, size_t len, const char *name, const char *role,
    const struct net_rate *rt)
{
	char	a[32], b[32], c[24], d[24], e[24];

	(void)snprintf(raw, len, "  %-12.12s %-7.7s %11s %11s %9s %9s %8s",
	    name, role, panel_rate(a, sizeof(a), rt->rx_kib),
	    panel_rate(b, sizeof(b), rt->tx_kib),
	    panel_count(c, sizeof(c), rt->rx_pps),
	    panel_count(d, sizeof(d), rt->tx_pps),
	    panel_count(e, sizeof(e), rt->drops));
}

int
panel_net_top(int first, int last, int nrow, int top)
{
	int	room = last - first, max = nrow - room;

	if (max < 0)
		max = 0;
	return (top < 0 ? 0 : top > max ? max : top);
}

int
panel_net_at(int idx, int first, int last, int nrow, int top, int *row)
{
	int	room = last - first, k;

	*row = 0;
	if (idx < first || idx > last || room < 1)
		return (PANEL_NET_NONE);
	if (idx == first)
		return (PANEL_NET_HEAD);
	k = panel_net_top(first, last, nrow, top) + idx - first - 1;
	if (k >= nrow)
		return (PANEL_NET_NONE);
	*row = k;
	return (PANEL_NET_ROW);
}

/* A NIC's kind as the net VM tells them: wired, or a radio. */
static bool
nic_wired(const struct helper_net_card *c)
{
	return ((c->cls >> 8) == 0x0200);	/* GPU_NET_WIRED */
}

int
panel_nic_role(const struct helper_net_card *nic, uint32_t n, uint32_t i,
    const struct bus_net_uplink *u, const char *up)
{
	uint32_t	j, kind;

	if (i >= n)
		return (PANEL_NIC_NONE);
	for (j = 0; j < i; j++)
		if (nic_wired(&nic[j]) == nic_wired(&nic[i]))
			return (PANEL_NIC_NONE);	/* not the first */
	if (u->state != BUS_NET_UPLINK_LEASE)
		return (up[0] != '\0' && strcmp(nic[i].name, up) == 0 ?
		    PANEL_NIC_UPLINK : PANEL_NIC_NONE);
	kind = nic_wired(&nic[i]) ? BUS_NET_UPLINK_WIRED : BUS_NET_UPLINK_WIFI;
	if (u->kind == kind)
		return (PANEL_NIC_UPLINK);
	return (u->sb_kind == kind ? PANEL_NIC_STANDBY : PANEL_NIC_NONE);
}

const char *
panel_nic_role_name(int role)
{
	return (role == PANEL_NIC_UPLINK ? "uplink" :
	    role == PANEL_NIC_STANDBY ? "standby" : "none");
}

static const char *
f11_gib(char *buf, size_t len, uint64_t b)
{
	return (panel_gib(buf, len, (long long)(b >> 20)));
}

/* t as the clock says it: the hour alone (brief), or its day too. */
static const char *
f11_clock(char *buf, size_t len, time_t t, bool brief)
{
	struct tm	tm;

	buf[0] = '\0';
	if (localtime_r(&t, &tm) != NULL)
		(void)strftime(buf, len, brief ? "%H:%M" : "%a %d %b %H:%M",
		    &tm);
	return (buf);
}

/* t's distance back from now, in words. */
static const char *
f11_ago(char *buf, size_t len, time_t t, time_t now)
{
	time_t	d = now > t ? now - t : 0;

	if (d < 60)
		(void)snprintf(buf, len, "just now");
	else if (d < 3600)
		(void)snprintf(buf, len, "%lld min ago", (long long)(d / 60));
	else if (d < 48 * 3600)
		(void)snprintf(buf, len, "%lld h ago", (long long)(d / 3600));
	else
		(void)snprintf(buf, len, "%lld days ago",
		    (long long)(d / 86400));
	return (buf);
}

const char *
panel_copied(char *buf, size_t len, const char *last, int placed,
    time_t now)
{
	time_t	t;

	if (!placed)
		return ("NOT enabled");
	if (points_hour_parse(last, &t) != 0)
		return ("never");
	return (f11_ago(buf, len, t, now));
}

const char *
panel_place_kind(const struct helper_disk_place *p)
{
	switch (p->kind) {
	case 0:
		return ("not enabled");
	case KEYS_PLACE_USB:
		return ("USB disk");
	case KEYS_PLACE_NFS:
		return ("NFS share");
	case KEYS_PLACE_SMB:
		return ("SMB share");
	default:
		return ("unknown");
	}
}

/*
 * The place's address as F11's Backup line says it (doc/design-timemachine
 * .md, "F11: disaster recovery"): nfs://host/path, smb://host/share, or a
 * disk's bus, its file system's UUID and, while it is plugged in, its
 * device.  Places are
 * USB disks, so the bus is USB.  No place: "not enabled"; an
 * address of no shape known: the place's kind.
 */
static const char *
panel_place_addr(char *buf, size_t len, const struct helper_disk_place *p)
{
	const char	*a = p->addr, *slash;
	int		 n;

	if (p->kind == KEYS_PLACE_NFS && strncmp(a, "nfs:", 4) == 0 &&
	    (slash = strchr(a + 4, ':')) != NULL && slash[1] == '/') {
		n = (int)(slash - (a + 4));
		(void)snprintf(buf, len, "nfs://%.*s%s", n, a + 4, slash + 1);
	} else if (p->kind == KEYS_PLACE_SMB && strncmp(a, "smb://", 6) == 0)
		(void)snprintf(buf, len, "%s", a);
	else if (p->kind == KEYS_PLACE_USB && strncmp(a, "usb:", 4) == 0 &&
	    (slash = strchr(a + 4, '/')) != NULL && slash != a + 4) {
		n = (int)(slash - (a + 4));
		if (p->dev[0] != '\0')
			(void)snprintf(buf, len, "USB disk %.*s %s", n, a + 4,
			    p->dev);
		else
			(void)snprintf(buf, len, "USB disk %.*s", n, a + 4);
	} else
		return (panel_place_kind(p));
	return (buf);
}

/* The last job's end, when it is a failure: its words, or NULL. */
static const char *
place_failed(const struct helper_disk_place *p)
{
	switch (p->code) {
	case PLACE_ABSENT:
		return (p->kind == KEYS_PLACE_USB ? "not plugged in" :
		    "not reachable");
	case PLACE_UNREACHABLE:
		return ("not reachable");
	case PLACE_LOCKED:
		return ("locked by another box");
	case PLACE_FULL:
		return ("full");
	case PLACE_WRITER:
		return ("used by another box");
	case PLACE_BEHIND:
		return ("clock behind");
	case PLACE_DAMAGED:
		return ("damaged");
	case PLACE_LATE:
		return ("timing out");
	case PLACE_REFUSED:
	case PLACE_FAILED:
		return ("failed");
	default:
		return (NULL);
	}
}

/*
 * One value, the most pressing first: a backup running, no network for
 * one, the last one failed, the header under the old password, backups
 * timing out, none tried yet this boot, then ok.
 */
const char *
panel_place_state(const struct helper_disk_place *p)
{
	const char	*w;

	if (p->kind == 0)
		return ("");
	if (p->state == HELPER_PLACE_RUNNING)
		return ("backing up");
	if (p->flags & HELPER_PLACE_F_NONET)
		return ("no network");
	if (p->state == HELPER_PLACE_DONE && (w = place_failed(p)) != NULL)
		return (w);
	if (p->flags & HELPER_PLACE_F_OLDHDR)
		return ("old password");
	if (p->flags & HELPER_PLACE_F_LATE)
		return ("timing out");
	if (p->state != HELPER_PLACE_DONE)
		return ("not tried yet");
	return (p->flags & HELPER_PLACE_F_NOREFLINK ? "daily full backups" :
	    "ok");
}

/* F11 opened: the top level, nothing asked, no state but a sample's:
 * nothing acts on the state of an F11 opened before, or of the other
 * image's view, until the monitor answers again.
 */
void
f11_reset(struct f11 *f)
{
	f->ok = false;
	f->reading = true;	/* "Reading the points." until it answers */
	memset(&f->st, 0, sizeof(f->st));
	f->level = F11_TOP;
	f->share = false;
	f->sel = f->top = 0;
	f->ask = 0;
	f->mount = f->mounting = f->now = f->nowing = 0;
	f->browse_hour = 0;
	f->ds_ok = f->ds_bad = false;	/* asked anew: "-" until said */
	f->msg[0] = '\0';
	ans_pass_clear(&f->pw);
}

static int	f11_dr_nrows(const struct f11 *);
static bool	f11_dr_shown(const struct f11 *);
static bool	f11_brow_dir(const struct f11 *);
static void	f11_browse_top(struct f11 *);
static int	f11_window(const struct f11 *);

/* The rows of the list the level shows; a point's details has none. */
static int
f11_nrows(const struct f11 *f)
{
	if (f->level == F11_POINT)
		return (0);
	if (f->level == F11_BROWSE)
		return (f->rows_state == F11_ROWS_OK ? (int)f->rows.count : 0);
	if (f->level == F11_DRPAGE)
		return (f11_dr_nrows(f));
	return (f->level == F11_PLACE ? (int)f->st.ndisks :
	    (int)f->st.npoints);
}

/* The point of f->hour in the list: its index, or -1 gone. */
static int
f11_point_at(const struct f11 *f)
{
	uint32_t	i;

	for (i = 0; i < f->st.npoints; i++)
		if (f->st.hours[i] == (int64_t)f->hour)
			return ((int)i);
	return (-1);
}

/*
 * The end of an n or a c into the answer line: the point taken and when,
 * no change since the newest, or how many points went.
 */
static void
f11_now_said(struct f11 *f)
{
	const struct helper_tm_status	*s = &f->st;
	char				 c[32];

	if (s->now_mode == HELPER_TM_CONSOLIDATE && s->now_code != 0 &&
	    s->now_code != POINTS_THINNED + 1)
		(void)snprintf(f->msg, sizeof(f->msg), "The thinning failed");
	else if (s->now_mode == HELPER_TM_CONSOLIDATE && s->now_count == 0)
		(void)snprintf(f->msg, sizeof(f->msg), "Nothing to delete");
	else if (s->now_mode == HELPER_TM_CONSOLIDATE)
		(void)snprintf(f->msg, sizeof(f->msg), "%u point%s deleted",
		    s->now_count, s->now_count == 1 ? "" : "s");
	else if (s->now_code == POINTS_TAKEN + 1)
		(void)snprintf(f->msg, sizeof(f->msg), "Point taken %s",
		    f11_clock(c, sizeof(c), (time_t)s->now_time, true));
	else if (s->now_code == POINTS_UNCHANGED + 1)
		(void)snprintf(f->msg, sizeof(f->msg), "No change since %s",
		    f11_clock(c, sizeof(c), (time_t)s->now_time, true));
	else if (s->now_code == POINTS_NOREFLINK + 1)
		(void)snprintf(f->msg, sizeof(f->msg), "Points are not "
		    "possible on this disk");
	else
		(void)snprintf(f->msg, sizeof(f->msg), "The point failed");
}

/*
 * The cursor kept on a list of n rows: on its last when past it, on the
 * Disaster recovery row when the home's top level has no point; the
 * list scrolled no further than fills the window.
 */
static void
f11_cursor_kept(struct f11 *f, int n)
{
	int	last = n - f11_window(f);	/* the top filling the window */

	if (f->sel >= n)
		f->sel = n > 0 ? n - 1 : f11_dr_shown(f) ? F11_SEL_DR : 0;
	if (f->top > last)
		f->top = last > 0 ? last : 0;
	if (f->top > f->sel)
		f->top = f->sel > 0 ? f->sel : 0;
}

/*
 * A new answer from the monitor: the cursor kept on the list, the one
 * under a point's details too.  The disaster recovery page's rows are
 * DISK_STATUS's (f11_disks).
 */
void
f11_sampled(struct f11 *f)
{
	int	n, k;
	time_t	h;

	f->reading = false;
	/* Made: the disks are done, and what came of it is the answer. */
	if (f->level == F11_PLACE && f->ok && f->st.place.kind != 0) {
		f->level = F11_TOP;
		if (f->st.make == HELPER_TM_MAKE_DONE)
			(void)snprintf(f->msg, sizeof(f->msg), "%s",
			    f->st.make_why);
	}
	/* A mount or an unmount asked has ended: its words, once. */
	if (f->mounting != 0 && f->ok && f->st.open != HELPER_TM_OPEN_RUNNING) {
		if (f->st.open == HELPER_TM_OPEN_REFUSED)
			(void)snprintf(f->msg, sizeof(f->msg), "Not %s: %s",
			    f->mounting == HELPER_TM_OPEN ? "mounted" :
			    "unmounted", f->st.open_why);
		else if (f->st.open == HELPER_TM_OPEN_DONE)
			(void)snprintf(f->msg, sizeof(f->msg), "%s",
			    f->st.open_why);
		f->mounting = 0;
	}
	/*
	 * b's mount ended (not still to be sent, nor running): the browse,
	 * once the point is mounted, if F11 is where b was, on that point.
	 */
	if (f->browse_hour != 0 && f->mount == 0 && f->mounting == 0 &&
	    f->ok) {
		h = f->browse_hour;
		f->browse_hour = 0;
		if (f->level == f->browse_from && (f->level != F11_POINT ||
		    f->hour == h)) {
			f->hour = h;
			if ((k = f11_point_at(f)) >= 0 && f->st.mounted[k])
				f11_browse_top(f);
		}
	}
	/* An n or a c asked has ended: its words, once. */
	if (f->nowing != 0 && f->ok && f->st.now != HELPER_TM_MAKE_RUNNING) {
		if (f->st.now == HELPER_TM_MAKE_DONE)
			f11_now_said(f);
		f->nowing = 0;
	}
	/* The point browsed, unmounted elsewhere or gone: where b was. */
	if (f->level == F11_BROWSE && f->ok && ((k = f11_point_at(f)) < 0 ||
	    !f->st.mounted[k])) {
		(void)f11_back(f);
		(void)snprintf(f->msg, sizeof(f->msg), "That point is no "
		    "longer mounted.");
	}
	/* The point the details are of, thinned or deleted: the list. */
	if (f->level == F11_POINT && f->ok && f11_point_at(f) < 0) {
		f->level = F11_TOP;
		(void)snprintf(f->msg, sizeof(f->msg), "That point is gone.");
	}
	/*
	 * No answer: no list to keep the cursor in, so it stays.  The
	 * browse list is TM_LIST's (f11_listed).
	 */
	if (f->level == F11_BROWSE || f->level == F11_HELP || (!f->ok &&
	    f->level != F11_DRPAGE))
		return;
	n = f->level == F11_DRPAGE ? f11_dr_nrows(f) : f->level == F11_POINT ?
	    (int)f->st.npoints : f11_nrows(f);
	f11_cursor_kept(f, n);
}

/* DISK_STATUS's answer: the disaster recovery page's cursor kept. */
void
f11_disks(struct f11 *f, const struct helper_disk_status *ds, bool ok)
{
	f->ds_ok = ok;
	f->ds_bad = !ok;
	if (ok)
		f->ds = *ds;
	else
		memset(&f->ds, 0, sizeof(f->ds));
	if (f->level == F11_DRPAGE)
		f11_cursor_kept(f, f11_dr_nrows(f));
}

static bool
f11_live(const struct f11 *f)
{
	return (f->ok && f->st.home);
}

/*
 * The point m and u are for: the details' point, or the one under the
 * cursor.  Its index, or -1 none.
 */
static int
f11_target(const struct f11 *f)
{
	if (f->level == F11_POINT)
		return (f11_point_at(f));
	return (f->level == F11_TOP && f->sel < (int)f->st.npoints ? f->sel :
	    -1);
}

/* 1: some point of the image is mounted in the session. */
static bool
f11_any_mounted(const struct helper_tm_status *s)
{
	uint32_t	i;

	for (i = 0; i < s->npoints; i++)
		if (s->mounted[i])
			return (true);
	return (false);
}

/*
 * A mount, an unmount, an n or a c is asked or runs: the monitor takes
 * one at a time, and its end is the answer line's, so no other is asked
 * and the view stays.
 */
static bool
f11_busy(const struct f11 *f)
{
	return (f->mount != 0 || f->mounting != 0 || f->now != 0 ||
	    f->nowing != 0 || f->st.open == HELPER_TM_OPEN_RUNNING ||
	    f->st.now == HELPER_TM_MAKE_RUNNING);
}

/*
 * The mode m or u asks for the point now, HELPER_TM_OPEN or _CLOSE: 0
 * for a VM's disk, no point, or while busy (f11_busy).
 */
static uint32_t
f11_mount_mode(const struct f11 *f)
{
	int	k = f11_target(f);

	if (k < 0 || f->st.vm || f11_busy(f))
		return (0);
	return (f->st.mounted[k] ? HELPER_TM_CLOSE : HELPER_TM_OPEN);
}

/*
 * n and d's old points, when they work now: at the top level of the
 * home's points, not busy (f11_busy); n with points on, d with points
 * to delete.
 */
static bool
f11_now_ok(const struct f11 *f, uint32_t mode)
{
	const struct helper_tm_status	*s = &f->st;

	if (f->level != F11_TOP || f->share || f11_busy(f))
		return (false);
	return (mode == HELPER_TM_TAKE ? s->on &&
	    s->last != POINTS_NOREFLINK + 1 : s->npoints > 0);
}

/* s, when it works now: a share there to show, or back from it, idle. */
static bool
f11_share_ok(const struct f11 *f)
{
	return ((f->share || f->st.share_there) && !f11_busy(f));
}

/*
 * b, when it works now: on a point, the details' or the one under the
 * cursor, not a VM's disk, nothing busy (f11_busy).  Mounted, it browses
 * it; not, it mounts it first.
 */
static bool
f11_browse_ok(const struct f11 *f)
{
	return ((f->level == F11_TOP || f->level == F11_POINT) &&
	    f11_target(f) >= 0 && !f->st.vm && !f11_busy(f));
}

/* That mode's key on the keys line, "" none. */
static const char *
f11_mount_key(const struct f11 *f)
{
	switch (f11_mount_mode(f)) {
	case HELPER_TM_OPEN:
		return ("m mount");
	case HELPER_TM_CLOSE:
		return ("u unmount");
	default:
		return ("");
	}
}

/*
 * A keys line being made: raw, len its buffer, room the columns its keys
 * may take; full once one did not fit, so none after it goes on.
 */
struct f11_keyline {
	char	*raw;
	size_t	 len;
	size_t	 room;
	bool	 full;
};

/* key onto the line, four spaces before it but the first; "" nothing. */
static void
f11_key_add(struct f11_keyline *k, const char *key)
{
	size_t	n = strlen(k->raw), sep = n > 0 ? 4 : 0;

	if (key[0] == '\0' || k->full)
		return;
	if (n + sep + strlen(key) > k->room || n + sep + strlen(key) >=
	    k->len) {
		k->full = true;
		return;
	}
	(void)snprintf(k->raw + n, k->len - n, "%s%s", sep > 0 ? "    " : "",
	    key);
}

/*
 * The keys that work now, and only those, as many as fit in room.
 */
static void
f11_keys_in(const struct f11 *f, char *raw, size_t len, size_t room)
{
	const struct helper_tm_status	*s = &f->st;
	static const char		 tail[] = "h help";
	struct f11_keyline		 k = { raw, len, len, false };
	int				 n = f11_nrows(f);

	raw[0] = '\0';
	/* A question: its own keys, in the box's words. */
	if (HELPER_TM_ASKS(f->ask)) {
		(void)snprintf(raw, len, "Esc cancels    Enter %s",
		    f->ask == HELPER_TM_PLACE ? "uses it" : f->ask ==
		    HELPER_TM_OFF ? "turns them off" : "deletes them");
		return;
	}
	if (f->ask == F11_ASK_DELETE) {
		(void)snprintf(raw, len, "any other key cancels    o old points%s",
		    f11_any_mounted(s) ? "" : "    a all points");
		return;
	}
	if (f->ask != 0) {
		(void)snprintf(raw, len, "any other key cancels    y turns "
		    "them on");
		return;
	}
	/*
	 * Every level the same: Esc, then Up/Down and PgUp/PgDn where there
	 * are rows, then the level's own keys, the most used first, as many
	 * as fit; h help last, always.
	 */
	k.room = room < sizeof(tail) + 4 ? 0 : room - sizeof(tail) - 3;
	f11_key_add(&k, f->level == F11_TOP ? "Esc close" : "Esc back");
	if (f->level == F11_HELP)
		return;
	if (f11_live(f) || f->level == F11_DRPAGE) {
		if (n > 0 || (f->level == F11_TOP && f11_dr_shown(f)))
			f11_key_add(&k, "Up/Down select");
		if (n > f11_window(f))
			f11_key_add(&k, "PgUp/PgDn scroll");
	}
	if (f->level == F11_BROWSE) {
		if (f11_brow_dir(f))
			f11_key_add(&k, "Enter open folder");
		if (f->path[0] != '\0')
			f11_key_add(&k, "Backspace up");
	} else if (f->level == F11_PLACE) {
		if (s->ndisks > 0)
			f11_key_add(&k, "Enter use this disk");
	} else if (f->level == F11_POINT && f11_live(f)) {
		f11_key_add(&k, f11_mount_key(f));
		if (f11_browse_ok(f))
			f11_key_add(&k, "b browse");
	} else if (f->level == F11_TOP && f11_live(f)) {
		if (n > 0 || f11_dr_shown(f))
			f11_key_add(&k, "Enter details");
		f11_key_add(&k, f11_mount_key(f));
		if (f11_browse_ok(f))
			f11_key_add(&k, "b browse");
		if (!f->share && s->place.kind == 0)
			f11_key_add(&k, "p set backup disk");
		if (!f->share)
			f11_key_add(&k, s->on ? "o stop points" :
			    "o start points");
		if (f11_share_ok(f))
			f11_key_add(&k, f->share ? "s my home" :
			    "s shared folder");
		if (f11_now_ok(f, HELPER_TM_CONSOLIDATE))
			f11_key_add(&k, "d delete points");
		if (f11_now_ok(f, HELPER_TM_TAKE))
			f11_key_add(&k, "n take point");
	}
	k.room = len;	/* the tail always */
	k.full = false;
	f11_key_add(&k, tail);
}

/* The keys line, at the foot: as many as fit the body's width. */
static void
f11_keys(const struct f11 *f, char *raw, size_t len)
{
	f11_keys_in(f, raw, len, F11_WIDTH);
}

void
f11_keys_all(const struct f11 *f, char *raw, size_t len)
{
	f11_keys_in(f, raw, len, len);
}

/* Line 1: the session, and where in it F11 is. */
static void
f11_title(const struct f11 *f, char *raw, size_t len)
{
	char	c[32];

	if (f->level == F11_POINT)
		(void)snprintf(raw, len, "Session %s%s > %s", f->session,
		    f->share ? " > share" : "", f11_clock(c, sizeof(c), f->hour,
		    false));
	else if (f->level == F11_BROWSE)
		(void)snprintf(raw, len, "Session %s%s > %s > %s%s", f->session,
		    f->share ? " > share" : "", f11_clock(c, sizeof(c), f->hour,
		    false), f->path, f->path[0] != '\0' ? "/" : "");
	else if (f->level == F11_DRPAGE)
		(void)snprintf(raw, len, "Session %s > disaster recovery",
		    f->session);
	else if (f->level == F11_HELP)
		(void)snprintf(raw, len, "Session %s > help", f->session);
	else
		(void)snprintf(raw, len, "Session %s%s", f->session[0] != '\0' ?
		    f->session : "-", f->level == F11_PLACE ?
		    " > set up a backup place" : f->share ? " > share" : "");
}

/* An hour ("YYYYMMDDTHHZ") as the clock says it, its day too; "never". */
static const char *
f11_day(char *buf, size_t len, const char *hour)
{
	time_t	t;

	if (points_hour_parse(hour, &t) != 0)
		return ("never");
	return (f11_clock(buf, len, t, false));
}

/*
 * Disaster recovery (doc/design-timemachine.md, "F11: disaster
 * recovery"): the world comes back on a new box when every image of
 * every session, running or stopped, and the share has a copy on its
 * backup place, and the phrase was shown.  The time is the oldest of
 * those latest copies: the point the whole world would come back to.
 * false (N/A), or true with it in *when.
 */
bool
f11_dr_when(const struct helper_disk_status *ds, time_t *when)
{
	const struct helper_disk_session	*s;
	uint32_t				 i, k;
	time_t					 t;

	*when = 0;
	if (ds->phrase == 0)
		return (false);
	for (i = 0; i < ds->n && i < HELPER_DISK_SESSIONS; i++) {
		s = &ds->s[i];
		for (k = 0; k < s->nimg && k < HELPER_DISK_IMAGES; k++) {
			if (points_hour_parse(s->img[k].last, &t) != 0)
				return (false);
			if (*when == 0 || t < *when)
				*when = t;
		}
	}
	if (ds->share) {
		if (points_hour_parse(ds->share_place.last, &t) != 0)
			return (false);
		if (*when == 0 || t < *when)
			*when = t;
	}
	return (*when != 0);
}

/* The disaster recovery page's rows: each image, the share, the phrase. */
static int
f11_dr_nrows(const struct f11 *f)
{
	uint32_t	i;
	int		n = 1;

	for (i = 0; i < f->ds.n && i < HELPER_DISK_SESSIONS; i++)
		n += (int)f->ds.s[i].nimg;
	return (n + (f->ds.share ? 1 : 0));
}

/* The Disaster recovery row is on the home's top level. */
static bool
f11_dr_shown(const struct f11 *f)
{
	return (f->level == F11_TOP && !f->share);
}

/*
 * An image's name, as DISK_STATUS orders them (F6's rule too): the
 * second the home; the first a VM's disk or a container's root.
 */
static const char *
f11_dr_image(const struct helper_disk_session *s, uint32_t k)
{
	return (k == 1 ? "home" : s->kind == HELPER_DISK_VM ? "disk" : "root");
}

/*
 * The page's row k: an image of a session, the share, or the phrase,
 * each its session, image, backup place, last backup and state.
 */
static void
f11_dr_row(const struct f11 *f, int k, char *raw, size_t len)
{
	const struct helper_disk_status		*ds = &f->ds;
	const struct helper_disk_session	*s = NULL;
	const struct helper_disk_place		*pl;
	const char				*name, *img, *last, *st;
	char					 a[32], b[32];
	uint32_t				 i;
	time_t					 t;

	for (i = 0; i < ds->n && i < HELPER_DISK_SESSIONS && s == NULL; i++)
		if (k < (int)ds->s[i].nimg)
			s = &ds->s[i];
		else
			k -= (int)ds->s[i].nimg;
	if (s != NULL) {
		name = s->name;
		img = f11_dr_image(s, (uint32_t)k);
		pl = &s->place;
		last = s->img[k].last;
	} else if (ds->share && k == 0) {
		name = img = "share";
		pl = &ds->share_place;
		last = pl->last;
	} else {
		t = (time_t)ds->phrase;
		(void)snprintf(raw, len, "  %-11s %-7s %-14s %-18s %s",
		    "phrase", "-", "-", t != 0 ? f11_clock(a, sizeof(a), t,
		    false) : "-", t != 0 ? "shown" : "never shown");
		return;
	}
	st = pl->kind == 0 ? "not enabled" : s != NULL &&
	    s->stopped ? "stopped" : panel_place_state(pl);
	(void)snprintf(raw, len, "  %-11.11s %-7s %-14s %-18s %s", name, img,
	    pl->kind == 0 ? "-" : panel_place_kind(pl), last[0] != '\0' ?
	    f11_day(b, sizeof(b), last) : "-", st);
}

/* Line F11_DR: the Disaster recovery row, its time or N/A. */
static void
f11_dr_line(const struct f11 *f, char *raw, size_t len)
{
	char	c[32];
	time_t	t;

	(void)snprintf(raw, len, "%c %-18s%s", f->sel == F11_SEL_DR ? '>' :
	    ' ', "Disaster recovery", f->ds_bad ? "not read" : !f->ds_ok ? "-" :
	    f11_dr_when(&f->ds, &t) ? f11_clock(c, sizeof(c), t, false) :
	    "N/A");
}

/* Lines F11_FIELD to F11_FIELD_END, the fields: a label, one value. */
static void
f11_field(const struct f11 *f, int idx, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	const struct helper_disk_place	*p = &s->place;
	const char			*v;
	char				 a[48], b[32];
	char				 ad[HELPER_PLACE_ADDR + 32];

	switch (idx) {
	case F11_FIELD:
		v = !s->on ? "off" : s->last == POINTS_NOREFLINK + 1 ?
		    "not possible on this disk" : s->room == POINTS_ROOM_OK ?
		    "on" : NULL;
		if (v != NULL)
			(void)snprintf(raw, len, "  %-14s%s", "Points", v);
		else
			(void)snprintf(raw, len, "  %-14s%s under %d%% free",
			    "Points", s->room == POINTS_ROOM_LOW ? "paused" :
			    "all deleted", s->room == POINTS_ROOM_LOW ?
			    POINTS_LOW_PCT : POINTS_FULL_PCT);
		return;
	case F11_FIELD + 1:
		(void)snprintf(raw, len, "  %-14s%u", "Points count",
		    s->npoints);
		return;
	case F11_FIELD + 2:
		(void)snprintf(raw, len, "  %-14s%s", "Last point",
		    s->npoints > 0 ? f11_clock(a, sizeof(a),
		    (time_t)s->hours[0], false) : s->on ? "none yet" : "none");
		return;
	case F11_FIELD + 3:
		(void)snprintf(raw, len, "  %-14s%s of %s", "Free space",
		    f11_gib(a, sizeof(a), s->store_free), f11_gib(b,
		    sizeof(b), s->store_size));
		return;
	case F11_FIELD + 4:
		(void)snprintf(raw, len, "  %-14s%s", f->share ? "Share size" :
		    s->vm ? "Disk size" : "Home size", f11_gib(a, sizeof(a),
		    s->home_bytes));
		return;
	case F11_FIELD + 5:
		/* Past the body's edge, cut and said so. */
		v = panel_place_addr(ad, sizeof(ad), p);
		if (strlen(v) > F11_WIDTH - 16)
			(void)snprintf(raw, len, "  %-14s%.*s...", "Backup",
			    F11_WIDTH - 19, v);
		else
			(void)snprintf(raw, len, "  %-14s%s", "Backup", v);
		return;
	default:
		break;
	}
	if (p->kind == 0)
		return;
	if (idx == F11_FIELD + 6)
		(void)snprintf(raw, len, "  %-14s%s", "Backup state",
		    panel_place_state(p));
	else if (idx == F11_FIELD + 7)
		(void)snprintf(raw, len, "  %-14s%s", "Last backup",
		    f11_day(a, sizeof(a), p->last));
	else if (idx == F11_FIELD_END && p->state == HELPER_PLACE_DONE)
		(void)snprintf(raw, len, "  %-14s%s", "Backup free",
		    f11_gib(a, sizeof(a), p->free));
}


/*
 * A point's details (doc/design-timemachine.md, "A point's details"):
 * when it was taken, the bytes its file takes, and where it is mounted,
 * or no.
 */
static void
f11_point_field(const struct f11 *f, int idx, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[48], h[POINTS_HOUR_LEN + 1];
	int				 k = f11_point_at(f);

	if (k < 0)
		return;
	if (idx == F11_FIELD)
		(void)snprintf(raw, len, "  %-14s%s", "Taken", f11_clock(a,
		    sizeof(a), f->hour, false));
	else if (idx == F11_FIELD + 1)
		(void)snprintf(raw, len, "  %-14s%s", "Size", panel_bytes(a,
		    sizeof(a), s->bytes[k]));
	else if (idx == F11_FIELD + 2 && s->vm)
		(void)snprintf(raw, len, "  %-14s%s", "Mounted",
		    "not possible for a VM");
	else if (idx == F11_FIELD + 2 && s->mounted[k] &&
	    points_hour(f->hour, h) == 0)
		(void)snprintf(raw, len, "  %-14s%s%s/%s", "Mounted",
		    SESSION_POINTS_ROOT, f->share ? "/share" : "", h);
	else if (idx == F11_FIELD + 2)
		(void)snprintf(raw, len, "  %-14s%s", "Mounted", "no");
}

/*
 * The answer line when nothing was answered: a mount or an unmount
 * under way, the last point failed, or the share's backups waiting for
 * a session's place.  A mount's end is the answer once (f11_sampled).
 * NULL for none.
 */
static const char *
f11_idle(const struct f11 *f)
{
	const struct helper_tm_status	*s = &f->st;

	if (s->open == HELPER_TM_OPEN_RUNNING)
		return (f->mounting == HELPER_TM_CLOSE ?
		    "Unmounting the point." : "Mounting the point.");
	if (s->now == HELPER_TM_MAKE_RUNNING)
		return (s->now_mode == HELPER_TM_TAKE ? "Taking a point." :
		    "Deleting points.");
	if (s->last == POINTS_FAILED + 1)
		return ("The last point failed. The next hour tries again.");
	if (f->share && s->place.kind == 0)
		return ("The share is backed up with a session's backup "
		    "place.");
	return (NULL);
}

/* The question's lines, its edges among them: 0 when nothing is asked. */
static int
f11_box_n(const struct f11 *f)
{
	switch (f->ask) {
	case HELPER_TM_ON:
		return (9);
	case HELPER_TM_OFF:
		return (7);
	case F11_ASK_DELETE:
		return (7);
	case HELPER_TM_DELETE:
	case HELPER_TM_PLACE:
		return (6);
	default:
		return (0);
	}
}

/*
 * Line k of the question's box, in the middle of the body, F11_BOX wide
 * inside its edges; true when k is one of its lines.
 */
static bool
f11_box(const struct f11 *f, int k, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 w[F11_SENTENCE], a[32], b[32];
	uint64_t			 low;
	int				 n = f11_box_n(f) - 1;

	if (n < 1 || k < -1 || k > n + 1)
		return (false);
	if (k == -1 || k == n + 1)
		return (true);	/* a blank line over and under it */
	w[0] = '\0';
	low = s->store_size / 100 * POINTS_LOW_PCT;
	switch (f->ask) {
	case HELPER_TM_ON:
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Turn on hourly points?");
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "Every hour, your home is "
			    "saved as a point on this computer's disk.");
		else if (k == 3)
			(void)snprintf(w, sizeof(w), "Points can use %s. At %d%% "
			    "free disk, no new points are taken.", f11_gib(a,
			    sizeof(a), s->store_free > low ? s->store_free -
			    low : 0), POINTS_LOW_PCT);
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "CAUTION: At %d%% free disk, "
			    "all points are deleted to make room.", POINTS_FULL_PCT);
		else if (k == 5 && s->nfree < 2)
			(void)snprintf(w, sizeof(w), "F11 cannot yet tell how fast "
			    "your disk fills.");
		else if (k == 5 && s->frees[0] >= s->frees[s->nfree - 1])
			(void)snprintf(w, sizeof(w), "In the last %u hours, free "
			    "disk space went down by %s.", s->nfree - 1,
			    f11_gib(a, sizeof(a), s->frees[0] -
			    s->frees[s->nfree - 1]));
		else if (k == 5)
			(void)snprintf(w, sizeof(w), "In the last %u hours, free "
			    "disk space went up by %s.", s->nfree - 1,
			    f11_gib(a, sizeof(a), s->frees[s->nfree - 1] -
			    s->frees[0]));
		else if (k == 6)
			(void)snprintf(w, sizeof(w), "Points use at most %s, %u "
			    "times the size of your home.", f11_gib(b, sizeof(b),
			    (uint64_t)s->keep_week * s->home_bytes), s->keep_week);
		else if (k == 7)
			(void)snprintf(w, sizeof(w), "%-36s%s", "y turns them on",
			    "any other key cancels");
		break;
	case HELPER_TM_OFF:
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Turn off hourly points?");
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "No new points are taken. "
			    "Nothing new goes to the backup place.");
		else if (k == 3)
			(void)snprintf(w, sizeof(w), s->npoints == 1 ? "Your one "
			    "point stays." : "Your %u points stay. Older ones are "
			    "cut to one a day, then one a week.", s->npoints);
		else if (k == 4)
			ans_pass_line(&f->pw, w, sizeof(w));
		else if (k == 5)
			(void)snprintf(w, sizeof(w), "%-36s%s",
			    "Enter turns them off", "Esc cancels");
		break;
	case F11_ASK_DELETE:
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Delete points?");
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "o  Delete the old points "
			    "now, the ones the next hour would delete.");
		else if (k == 3 && f11_any_mounted(s))
			(void)snprintf(w, sizeof(w), "a  Not now: a point is "
			    "mounted. Unmount it first with u.");
		else if (k == 3)
			(void)snprintf(w, sizeof(w), f->count == 1 ? "a  Delete "
			    "your one point, after your password." : "a  Delete "
			    "all %u points, after your password.", f->count);
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "The backups on the backup "
			    "place stay.");
		else if (k == 5)
			(void)snprintf(w, sizeof(w), "any other key cancels");
		break;
	case HELPER_TM_DELETE:
		if (k == 1)
			(void)snprintf(w, sizeof(w), f->count == 1 ?
			    "Delete your one point?" : "Delete all %u points?",
			    f->count);
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "You cannot undo this. The "
			    "backups on the backup place stay.");
		else if (k == 3)
			ans_pass_line(&f->pw, w, sizeof(w));
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "%-36s%s",
			    "Enter deletes them", "Esc cancels");
		break;
	case HELPER_TM_PLACE:
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Use %s as the backup place?",
			    f->sel < (int)s->ndisks ? s->disks[f->sel].name :
			    "this disk");
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "Your points are backed up to "
			    "it. Nothing on it is erased.");
		else if (k == 3)
			ans_pass_line(&f->pw, w, sizeof(w));
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "%-36s%s", "Enter uses it",
			    "Esc cancels");
		break;
	}
	if (k == 0 || k == n) {
		memset(w, '-', F11_BOX);
		w[F11_BOX] = '\0';
		(void)snprintf(raw, len, "%*s+%s+", F11_BOX_LEFT, "", w);
	} else
		(void)snprintf(raw, len, "%*s| %-*.*s |", F11_BOX_LEFT, "",
		    F11_BOX - 2, F11_BOX - 2, w);
	return (true);
}

/* The list's header, its position at the right end. */
static void
f11_header(const struct f11 *f, char *raw, size_t len)
{
	char	pos[48];
	int	n = f11_nrows(f);

	pos[0] = '\0';
	if (n > F11_ROWS)
		(void)snprintf(pos, sizeof(pos), "%d-%d of %d", f->top + 1,
		    f->top + F11_ROWS < n ? f->top + F11_ROWS : n, n);
	if (f->level == F11_PLACE)
		(void)snprintf(raw, len, "  %-12s %-12s%*s", "USB disk", "Size",
		    F11_WIDTH - 27, pos);
	else
		(void)snprintf(raw, len, "  %-20s %-16s%*s", "When", "Ago",
		    F11_WIDTH - 40, pos);
}

const char *
panel_bytes(char *buf, size_t len, uint64_t b)
{
	static const char *const	u[] = { "B", "KiB", "MiB", "GiB",
					    "TiB" };
	int				i = 0;
	uint64_t			w = b, f = 0;

	while (w >= 1024 && i < 4) {
		f = w % 1024;
		w /= 1024;
		i++;
	}
	if (i == 0)
		(void)snprintf(buf, len, "%llu B", (unsigned long long)b);
	else
		(void)snprintf(buf, len, "%llu.%llu %s", (unsigned long long)w,
		    (unsigned long long)(f * 10 / 1024), u[i]);
	return (buf);
}

/* Row k of the list. */
static void
f11_row(const struct f11 *f, time_t now, int k, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[48], c[32];
	time_t				 t;

	if (f->level == F11_PLACE) {
		if (k == 0 && s->ndisks == 0)
			(void)snprintf(raw, len, "  No USB disk. Plug one in "
			    "that has a file system, and accept it on the USB "
			    "screen.");
		else if (k < (int)s->ndisks)
			(void)snprintf(raw, len, "%c %-12s %s", k == f->sel ?
			    '>' : ' ', s->disks[k].name, f11_gib(a, sizeof(a),
			    s->disks[k].bytes));
		return;
	}
	if (k == 0 && s->npoints == 0) {
		(void)snprintf(raw, len, "  %s", s->on ? "No points yet: the "
		    "first is taken at the next hour." : "Points are off.");
		return;
	}
	if (k >= (int)s->npoints)
		return;
	t = (time_t)s->hours[k];
	(void)f11_clock(c, sizeof(c), t, false);
	(void)f11_ago(a, sizeof(a), t, now);
	(void)snprintf(raw, len, "%c %-20s %-16s %s", k == f->sel ? '>' : ' ',
	    c, a, s->mounted[k] ? "mounted" : "");
}

/*
 * A page of its own (the disaster recovery page, the browse): on line
 * F11_DR its header head, the position at its right end; under it,
 * F11_DR_ROWS rows from top, each row()'s.
 */
static void
f11_table(const struct f11 *f, int idx, const char *head,
    void (*row)(const struct f11 *, int, char *, size_t), char *raw,
    size_t len)
{
	char	pos[48];
	int	n = f11_nrows(f);

	if (idx == F11_DR) {
		pos[0] = '\0';
		if (n > F11_DR_ROWS)
			(void)snprintf(pos, sizeof(pos), "%d-%d of %d",
			    f->top + 1, f->top + F11_DR_ROWS < n ? f->top +
			    F11_DR_ROWS : n, n);
		(void)snprintf(raw, len, "%s%*s", head, F11_WIDTH - 1 -
		    (int)strlen(head), pos);
	} else if (idx > F11_DR && idx <= F11_DR + F11_DR_ROWS)
		row(f, f->top + idx - F11_DR - 1, raw, len);
}

/* The disaster recovery page's row k: the sessions read, or why not. */
static void
f11_dr_page_row(const struct f11 *f, int k, char *raw, size_t len)
{
	if (k >= f11_dr_nrows(f))
		return;
	if (!f->ds_ok) {
		if (k == 0)
			(void)snprintf(raw, len, "  %s", f->ds_bad ?
			    "Cannot read the sessions: the monitor did not "
			    "answer." : "Reading the sessions.");
		return;
	}
	f11_dr_row(f, k, raw, len);
	if (k == f->sel)
		raw[0] = '>';
}

/* The browse list's row k, loaded: NULL when it is not in the page. */
static const struct helper_tm_row *
f11_brow(const struct f11 *f, int k)
{
	if (f->rows_state != F11_ROWS_OK || k < f->rows_off ||
	    k >= f->rows_off + (int)f->rows.n)
		return (NULL);
	return (&f->rows.row[k - f->rows_off]);
}

/* The browse cursor on a directory. */
static bool
f11_brow_dir(const struct f11 *f)
{
	const struct helper_tm_row	*r = f11_brow(f, f->sel);

	return (r != NULL && r->kind == HELPER_TM_KIND_DIR);
}

/* Row k of the browse list: a name, its kind, size and modify time. */
static void
f11_brow_line(const struct f11 *f, int k, char *raw, size_t len)
{
	static const char *const	 kind[] = { "", "file", "directory",
					     "link", "other" };
	const struct helper_tm_row	*r = f11_brow(f, k);
	struct tm			 tm;
	char				 sz[32], m[32];
	time_t				 t;

	/* On the first row the screen shows, wherever the list is. */
	if (k == f->top && f->rows_state == F11_ROWS_NEED) {
		(void)snprintf(raw, len, "  Reading the directory.");
		return;
	}
	if (k == f->top && f->rows_state == F11_ROWS_BAD) {
		(void)snprintf(raw, len, "  Cannot read it: %s", f->rows_why);
		return;
	}
	if (k == 0 && f->rows_state == F11_ROWS_OK && f->rows.count == 0) {
		(void)snprintf(raw, len, "  This directory is empty.");
		return;
	}
	if (r == NULL)
		return;
	sz[0] = m[0] = '\0';
	if (r->kind == HELPER_TM_KIND_FILE)
		(void)panel_bytes(sz, sizeof(sz), r->size);
	t = (time_t)r->mtime;
	if (localtime_r(&t, &tm) != NULL)
		(void)strftime(m, sizeof(m), "%a %d %b %Y %H:%M", &tm);
	(void)snprintf(raw, len, "%c %-34.34s %-10s %10s  %s", k == f->sel ?
	    '>' : ' ', r->name, kind[r->kind], sz, m);
}

/* path's parent: its last part off, "" the top's. */
static void
f11_path_up(char *path)
{
	char	*sl;

	*((sl = strrchr(path, '/')) != NULL ? sl : path) = '\0';
}

/* path/name into dst; -1 when it does not fit. */
static int
f11_path_join(char *dst, size_t len, const char *path, const char *name)
{
	return ((size_t)snprintf(dst, len, "%s%s%s", path, path[0] != '\0' ?
	    "/" : "", name) < len ? 0 : -1);
}

/*
 * The browse list at path anew: its first page wanted, asked for by the
 * panel (f11_wants_list) as every page is.
 */
static void
f11_browse(struct f11 *f)
{
	f->sel = f->top = f->rows_off = 0;
	f->rows_state = F11_ROWS_NEED;
}

/* The browse of f->hour's point, mounted, from its top. */
static void
f11_browse_top(struct f11 *f)
{
	f->level = F11_BROWSE;
	f->path[0] = '\0';
	f11_browse(f);
}

/*
 * h's page: what F11 is, then every key and what it does, whether it
 * works now or not, from line F11_DR.
 */
static const char *const f11_help[] = {
	"A point holds your home as it was at one hour. When points are on, F11 "
	    "takes one",
	"each hour and keeps it on this computer's disk. A backup place is a USB "
	    "disk",
	"that holds a second set of your points. The shared folder, /share, is "
	    "the one",
	"your sessions have in common; it has points of its own.",
	"",
	"Up/Down    Select a point.",
	"PgUp/PgDn  Scroll a screen up or down. Home and End go to the first and "
	    "the last.",
	"Enter      Show the selected point: when it was taken, its size, "
	    "where it is mounted.",
	"           On the Disaster recovery line: each session's last backup "
	    "and the recovery phrase.",
	"m          Mount the selected point: a read-only folder of it at "
	    "/points/<hour>.",
	"u          Unmount the selected point: its folder goes.",
	"b          Show the files in the selected point. If it is not mounted, "
	    "b mounts it first.",
	"           In the files: Enter opens a folder, Backspace goes up one.",
	"p          Set up a USB disk as the backup place. Type your password "
	    "to confirm.",
	"o          Start or stop hourly points. To stop them, type your "
	    "password.",
	"s          Show the shared folder's points, or go back to your home's.",
	"d          Delete points: o the old ones now, as the next hour would, or "
	    "a all of them.",
	"           Deleting all asks for your password.",
	"n          Take a point now.",
	"h          Show this help: every key and what it does.",
	"Esc        Go back one screen, or close F11. Every screen has h.",
};

static void
f11_help_line(int idx, char *raw, size_t len)
{
	int	k = idx - F11_DR;

	if (k >= 0 && k < (int)(sizeof(f11_help) / sizeof(f11_help[0])))
		(void)snprintf(raw, len, "  %s", f11_help[k]);
}

void
f11_line(const struct f11 *f, time_t now, int idx, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	const char			*w;
	char				 head[F11_WIDTH + 1];
	int				 top;

	raw[0] = '\0';
	if (idx == 0) {
		f11_keys(f, raw, len);
		return;
	}
	if (idx == 1) {
		f11_title(f, raw, len);
		return;
	}
	/*
	 * A question: its box, a blank line over and under it, in the middle
	 * of the lines under line 1, F11_BODY to the last, over what is
	 * there.  top is the blank line over it.
	 */
	top = F11_BODY + (F11_LINES - F11_BODY - (f11_box_n(f) + 2)) / 2;
	if (f11_box(f, idx - top - 1, raw, len))
		return;
	if (f->session[0] == '\0') {
		if (idx == 3)
			(void)snprintf(raw, len, "  No session on this "
			    "workspace: no points.");
		return;
	}
	/* The page is the world's, DISK_STATUS's: the points' state aside. */
	if (f->level == F11_DRPAGE) {
		(void)snprintf(head, sizeof(head), "  %-11s %-7s %-14s %-18s %s",
		    "Session", "Image", "Backup place", "Last backup", "State");
		f11_table(f, idx, head, f11_dr_page_row, raw, len);
		return;
	}
	if (f->level == F11_HELP) {
		f11_help_line(idx, raw, len);
		return;
	}
	/* The page is TM_LIST's, of the point browsed. */
	if (f->level == F11_BROWSE) {
		(void)snprintf(head, sizeof(head), "  %-34s %-10s %10s  %s",
		    "Name", "Kind", "Size", "Modified");
		f11_table(f, idx, head, f11_brow_line, raw, len);
		return;
	}
	if (!f->ok) {
		if (idx == 3 && f->reading)
			(void)snprintf(raw, len, "  Reading the points.");
		else if (idx == 3)
			(void)snprintf(raw, len, "  Cannot read the points: the "
			    "monitor did not answer.");
		return;
	}
	if (!s->home) {
		if (idx == 3)
			(void)snprintf(raw, len, "  No points here: this session "
			    "has no home image.");
		return;
	}
	if (idx == F11_DR) {
		if (f11_dr_shown(f))
			f11_dr_line(f, raw, len);
		return;
	}
	if (idx >= F11_FIELD && idx <= F11_FIELD_END) {
		if (f->level == F11_POINT)
			f11_point_field(f, idx, raw, len);
		else
			f11_field(f, idx, raw, len);
		return;
	}
	if (idx == F11_ANSWER) {
		if (s->make == HELPER_TM_MAKE_RUNNING)
			(void)snprintf(raw, len, "  Setting the backup place.");
		else if (f->msg[0] != '\0')
			(void)snprintf(raw, len, "  %s", f->msg);
		else if (f->level == F11_PLACE &&
		    s->make == HELPER_TM_MAKE_REFUSED)
			(void)snprintf(raw, len, "  Not set: %s", s->make_why);
		else if ((w = f11_idle(f)) != NULL)
			(void)snprintf(raw, len, "  %s", w);
		return;
	}
	if (f->level == F11_POINT)
		return;
	if (idx == F11_HEADER) {
		f11_header(f, raw, len);
		return;
	}
	if (idx < F11_LIST || idx >= F11_LIST + F11_ROWS)
		return;
	f11_row(f, now, f->top + idx - F11_LIST, raw, len);
}

/* The rows the level shows at once. */
static int
f11_window(const struct f11 *f)
{
	return (f->level == F11_DRPAGE || f->level == F11_BROWSE ? F11_DR_ROWS :
	    F11_ROWS);
}

/*
 * The cursor moved by d rows, or to an end; the list scrolled to it.  On
 * the home's top level the Disaster recovery row is above the first.
 */
static enum f11_do
f11_move(struct f11 *f, int d)
{
	int	n = f11_nrows(f), sel = f->sel + d;
	int	first = f11_dr_shown(f) ? F11_SEL_DR : 0;
	int	rows = f11_window(f);

	if (n == 0 && first == 0)
		return (F11_NONE);
	if (sel > n - 1)
		sel = n - 1;
	if (sel < first)
		sel = first;
	f->sel = sel;
	if (f->sel < f->top)
		f->top = f->sel > 0 ? f->sel : 0;
	else if (f->sel >= f->top + rows)
		f->top = f->sel - rows + 1;
	/* A browse page that no longer holds what shows: the one that does. */
	if (f->level == F11_BROWSE && (f->top < f->rows_off ||
	    (f->top + rows < n ? f->top + rows : n) > f->rows_off +
	    (int)f->rows.n))
		f->rows_state = F11_ROWS_NEED;
	return (F11_DRAW);
}

/*
 * A key of the password an off, a delete or a place asks (ans_pass_key):
 * Enter with one typed does it, F11_SET or F11_MAKE, nothing left asked.
 */
static enum f11_do
f11_typed(struct f11 *f, xkb_keysym_t sym, const char *utf8,
    size_t utf8_len)
{
	uint32_t	mode = f->ask;

	switch (ans_pass_key(&f->pw, sym == XKB_KEY_Return ||
	    sym == XKB_KEY_KP_Enter ? ANS_PASS_ENTER : sym ==
	    XKB_KEY_BackSpace ? ANS_PASS_BACK : ANS_PASS_CHAR, utf8,
	    utf8_len)) {
	case ANS_PASS_EMPTY:
		f->ask = 0;
		return (F11_DRAW);
	case ANS_PASS_DONE:
		f->ask = 0;
		(void)snprintf(f->msg, sizeof(f->msg), "working...");
		return (mode == HELPER_TM_PLACE ? F11_MAKE : F11_SET);
	case ANS_PASS_DRAW:
		return (F11_DRAW);
	default:
		return (F11_NONE);
	}
}

/* Ask mode, when the keyboard may. */
static enum f11_do
f11_ask(struct f11 *f, uint32_t mode, f11_gate *may, void *arg)
{
	if (!may(f, mode, arg))
		return (F11_DRAW);
	f->ask = mode;
	if (mode == HELPER_TM_DELETE)
		f->count = f->st.npoints;
	if (mode == HELPER_TM_PLACE)
		f->dev = f->st.disks[f->sel].dev;
	ans_pass_clear(&f->pw);
	return (F11_DRAW);
}

/*
 * A key on F11.  On a question y does it, after the gate, and any other
 * key keeps things as they are; in the password box (an off, a delete, a
 * place) every key is the password's, each one gated.
 */
enum f11_do
f11_press(struct f11 *f, xkb_keysym_t sym, const char *utf8,
    size_t utf8_len, f11_gate *may, void *arg)
{
	const struct helper_tm_status	*s = &f->st;
	uint32_t			 mode;
	char				 p[sizeof(f->path)];
	int				 k;

	if (HELPER_TM_ASKS(f->ask)) {
		if (!may(f, f->ask, arg)) {
			f->ask = 0;
			ans_pass_clear(&f->pw);
			return (F11_DRAW);
		}
		return (f11_typed(f, sym, utf8, utf8_len));
	}
	f->msg[0] = '\0';
	/*
	 * d's question: o deletes the old points now, as the next hour would,
	 * no password; a asks the password to delete them all.  Any other key
	 * cancels.
	 */
	if (f->ask == F11_ASK_DELETE) {
		f->ask = 0;
		if (sym == XKB_KEY_o && f11_now_ok(f, HELPER_TM_CONSOLIDATE)) {
			if (!may(f, HELPER_TM_CONSOLIDATE, arg))
				return (F11_DRAW);
			f->now = HELPER_TM_CONSOLIDATE;
			return (F11_NOW);
		}
		if (sym == XKB_KEY_a && !f11_any_mounted(s))
			return (f11_ask(f, HELPER_TM_DELETE, may, arg));
		return (F11_DRAW);
	}
	if (f->ask != 0) {
		mode = f->ask;
		f->ask = 0;
		if (sym != XKB_KEY_y || !may(f, mode, arg))
			return (F11_DRAW);
		f->ask = mode;	/* f11_answer clears it */
		(void)snprintf(f->msg, sizeof(f->msg), "working...");
		return (F11_SET);
	}
	if (f->level == F11_HELP)	/* a page to read: Esc alone, f11_back */
		return (F11_NONE);
	/* h, on every level: every key and what it does; Esc back here. */
	if (sym == XKB_KEY_h) {
		f->help_from = f->level;
		f->level = F11_HELP;
		return (F11_DRAW);
	}
	/* The disaster recovery page is DISK_STATUS's, not the points'. */
	if (!f11_live(f) && f->level != F11_DRPAGE)
		return (F11_NONE);
	switch (sym) {
	case XKB_KEY_Up:
		return (f11_move(f, -1));
	case XKB_KEY_Down:
		return (f11_move(f, 1));
	case XKB_KEY_Prior:
		return (f11_move(f, -f11_window(f)));
	case XKB_KEY_Next:
		return (f11_move(f, f11_window(f)));
	case XKB_KEY_Home:
		return (f11_move(f, -f11_nrows(f)));
	case XKB_KEY_End:
		return (f11_move(f, f11_nrows(f)));
	default:
		break;
	}
	if (f->level == F11_PLACE) {
		if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
		    f->sel < (int)s->ndisks)
			return (f11_ask(f, HELPER_TM_PLACE, may, arg));
		return (F11_NONE);
	}
	/* The browse: Enter into a directory, Backspace up a level. */
	if (f->level == F11_BROWSE) {
		if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
		    f11_brow_dir(f) && f11_path_join(p, sizeof(p), f->path,
		    f11_brow(f, f->sel)->name) == 0) {
			memcpy(f->path, p, sizeof(f->path));
			f11_browse(f);
			return (F11_DRAW);
		}
		if (sym == XKB_KEY_BackSpace && f->path[0] != '\0') {
			f11_path_up(f->path);
			f11_browse(f);
			return (F11_DRAW);
		}
		return (F11_NONE);
	}
	/*
	 * m, u, the one the keys line names: the point mounted or
	 * unmounted at once, it loses nothing.
	 */
	mode = sym == XKB_KEY_m ? HELPER_TM_OPEN : sym == XKB_KEY_u ?
	    HELPER_TM_CLOSE : 0;
	if (mode != 0 && mode == f11_mount_mode(f)) {
		if (!may(f, mode, arg))
			return (F11_DRAW);
		f->hour = (time_t)s->hours[f11_target(f)];
		f->mount = mode;
		return (F11_MOUNT);
	}
	/*
	 * b: the point browsed, mounted first when it is not (its mount
	 * as m's; the browse once it ends, f11_sampled).
	 */
	if (sym == XKB_KEY_b && f11_browse_ok(f)) {
		k = f11_target(f);
		f->hour = (time_t)s->hours[k];
		f->browse_from = f->level;
		if (s->mounted[k]) {
			f11_browse_top(f);
			return (F11_DRAW);
		}
		if (!may(f, HELPER_TM_OPEN, arg))
			return (F11_DRAW);
		f->mount = HELPER_TM_OPEN;
		f->browse_hour = f->hour;
		return (F11_MOUNT);
	}
	if (f->level != F11_TOP)
		return (F11_NONE);
	/* n: a point now, no question. */
	mode = sym == XKB_KEY_n ? HELPER_TM_TAKE : 0;
	if (mode != 0 && f11_now_ok(f, mode)) {
		if (!may(f, mode, arg))
			return (F11_DRAW);
		f->now = mode;
		return (F11_NOW);
	}
	/* Enter on the Disaster recovery row: its page, each image. */
	if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
	    f->sel == F11_SEL_DR && f11_dr_shown(f)) {
		f->level = F11_DRPAGE;
		f->sel = f->top = 0;
		return (F11_DRAW);
	}
	/* Enter: the point's details, nothing asked of the monitor. */
	if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
	    f->sel >= 0 && f->sel < (int)s->npoints) {
		f->hour = (time_t)s->hours[f->sel];
		f->level = F11_POINT;
		return (F11_DRAW);
	}
	/* s: the world's share's points, or back to the home's. */
	if (sym == XKB_KEY_s && f11_share_ok(f)) {
		f->share = !f->share;
		f->sel = f->top = 0;
		f->msg[0] = '\0';
		f->ok = false;		/* nothing acts on the other's state */
		f->reading = true;
		return (F11_SAMPLE);
	}
	if (f->share)	/* its switch, delete and place are no session's */
		return (F11_NONE);
	if (sym == XKB_KEY_o)
		return (f11_ask(f, s->on ? HELPER_TM_OFF : HELPER_TM_ON, may,
		    arg));
	/* d: which points, a question of F11's own (F11_ASK_DELETE). */
	if (sym == XKB_KEY_d && f11_now_ok(f, HELPER_TM_CONSOLIDATE)) {
		if (!may(f, HELPER_TM_CONSOLIDATE, arg))
			return (F11_DRAW);	/* as o and p: gated first */
		f->ask = F11_ASK_DELETE;
		f->count = s->npoints;
		return (F11_DRAW);
	}
	if (sym == XKB_KEY_p && s->place.kind == 0) {
		f->level = F11_PLACE;
		f->sel = f->top = 0;
		return (F11_DRAW);
	}
	return (F11_NONE);
}

/* Esc: back one level; false on the top level, where it closes F11. */
bool
f11_back(struct f11 *f)
{
	int	k;

	f->msg[0] = '\0';
	if (f->ask != 0) {
		f->ask = 0;
		ans_pass_clear(&f->pw);
		return (true);
	}
	/* From the browse, where b was: the details, or the list on it. */
	if (f->level == F11_BROWSE && f->browse_from == F11_POINT) {
		f->level = F11_POINT;	/* the point stays mounted */
		return (true);
	}
	/* From a point's details or its browse, the list on that point. */
	if (f->level == F11_POINT || f->level == F11_BROWSE) {
		k = f11_point_at(f);
		f->level = F11_TOP;	/* a point mounted stays mounted */
		f->sel = f->top = 0;	/* the browse's, if from it */
		(void)f11_move(f, (k >= 0 ? k : 0) - f->sel);
		return (true);
	}
	if (f->level == F11_PLACE) {
		f->level = F11_TOP;
		f->sel = f->top = 0;
		f11_cursor_kept(f, (int)f->st.npoints);
		return (true);
	}
	/* From the help, where h was, its cursor kept on what is there now. */
	if (f->level == F11_HELP) {
		f->level = f->help_from;
		if (f->level == F11_TOP || f->level == F11_PLACE)
			f11_cursor_kept(f, f11_nrows(f));
		return (true);
	}
	/* From the disaster recovery page, the list on its row. */
	if (f->level == F11_DRPAGE) {
		f->level = F11_TOP;
		f->sel = F11_SEL_DR;
		f->top = 0;
		return (true);
	}
	return (false);
}

/* The monitor's answer to F11_SET, F11_MAKE, F11_MOUNT or F11_NOW. */
void
f11_answer(struct f11 *f, uint32_t mode, int rc, const char *err)
{
	f->ask = 0;
	ans_pass_clear(&f->pw);
	if (rc != 0)
		(void)snprintf(f->msg, sizeof(f->msg), "Refused: %s", err);
	else if (mode == HELPER_TM_ON)
		(void)snprintf(f->msg, sizeof(f->msg), "Points started: the "
		    "first is taken at the next hour");
	else if (mode == HELPER_TM_OFF)
		(void)snprintf(f->msg, sizeof(f->msg), "Points stopped: the "
		    "kept points stay");
	else if (mode == HELPER_TM_DELETE)
		(void)snprintf(f->msg, sizeof(f->msg), "The %u points are being "
		    "deleted", f->count);
	else
		f->msg[0] = '\0';	/* its state in TM_STATUS says it */
	if (mode == HELPER_TM_OPEN || mode == HELPER_TM_CLOSE) {
		f->mount = 0;
		f->mounting = rc == 0 ? mode : 0;
		if (rc != 0)
			f->browse_hour = 0;	/* b's mount refused */
	}
	if (mode == HELPER_TM_TAKE || mode == HELPER_TM_CONSOLIDATE) {
		f->now = 0;
		f->nowing = rc == 0 ? mode : 0;
	}
}

/* The browse page wanted: the point browsed is mounted. */
bool
f11_wants_list(const struct f11 *f)
{
	int	k;

	return (f->level == F11_BROWSE && f->rows_state == F11_ROWS_NEED &&
	    f->ok && (k = f11_point_at(f)) >= 0 && f->st.mounted[k]);
}

/*
 * TM_LIST's answer: the page from top, or why there is none; being
 * read (1), still wanted, asked again the next tick.
 */
void
f11_listed(struct f11 *f, int rc, const char *err)
{
	if (rc > 0)
		return;
	if (rc != 0) {
		f->rows_state = F11_ROWS_BAD;
		(void)snprintf(f->rows_why, sizeof(f->rows_why), "%s", err);
		return;
	}
	f->rows_state = F11_ROWS_OK;
	f->rows_off = f->top;
	if (f->sel >= (int)f->rows.count)
		f->sel = f->rows.count > 0 ? (int)f->rows.count - 1 : 0;
}
