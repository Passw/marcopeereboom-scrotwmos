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
 * 1 where the user is, 3 to 5 the fields, 7 the answer, 9 the list's
 * header, the list from F11_LIST; a question is a box over the list's
 * top.  Line 0 is the keys line, at the foot, naming only the keys that
 * work now.  o turns points on or off, d deletes every point, p lists the
 * USB disks to make one the backup place; each asks first, y does it.
 */

#include "bin/swm-wl/wl_f11.h"
#include "lib/libsession/mon_place.h"	/* place_code_name */
#include "lib/libsession/mon_points.h"	/* POINTS_* */

#include <stdio.h>
#include <string.h>

#define F11_BOX		76	/* a question's box, inside its edges */
/* The longest sentence a box line is made from, before its cut to the box. */
#define F11_SENTENCE	(F11_BOX + 32)

const char *
panel_gib(char *buf, size_t len, long long mib)
{
	if (mib < 0)
		return ("-");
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

/* t as the clock says it, then its distance back from now. */
static const char *
f11_when(char *buf, size_t len, time_t t, time_t now)
{
	char	c[32], a[24];

	(void)snprintf(buf, len, "%s (%s)", f11_clock(c, sizeof(c), t, now - t <
	    20 * 3600), f11_ago(a, sizeof(a), t, now));
	return (buf);
}

static const char *
f11_kind(uint32_t kind)
{
	return (kind == KEYS_PLACE_USB ? "USB disk" : kind == KEYS_PLACE_NFS ?
	    "NFS share" : kind == KEYS_PLACE_SMB ? "SMB share" : "?");
}

const char *
panel_copied(char *buf, size_t len, const char *last, int placed,
    time_t now)
{
	time_t	t;

	if (!placed)
		return ("no place");
	if (last[0] == '\0' || points_hour_parse(last, &t) != 0)
		return ("never");
	return (f11_ago(buf, len, t, now));
}

/* The last copy a place holds, "none" for none. */
static const char *
f11_copy(char *buf, size_t len, const char *last, time_t now)
{
	time_t	t;

	if (last[0] == '\0' || points_hour_parse(last, &t) != 0)
		return ("none");
	return (f11_when(buf, len, t, now));
}

void
panel_place(char *raw, size_t len, const struct helper_disk_place *p,
    time_t now)
{
	char	c[48], g[32];

	if (p->state == HELPER_PLACE_NONE && p->kind == 0)
		(void)snprintf(raw, len, "none");
	else if (p->flags & HELPER_PLACE_F_OLDHDR)
		(void)snprintf(raw, len, "%s, still under the old password "
		    "until the next copy reaches it", f11_kind(p->kind));
	else if (p->flags & HELPER_PLACE_F_NONET)
		(void)snprintf(raw, len, "%s, no network, last copy %s",
		    f11_kind(p->kind), f11_copy(c, sizeof(c), p->last, now));
	else if (p->flags & HELPER_PLACE_F_LATE && p->state !=
	    HELPER_PLACE_RUNNING)
		(void)snprintf(raw, len, "%s, copies keep timing out, last "
		    "copy %s", f11_kind(p->kind), f11_copy(c, sizeof(c),
		    p->last, now));
	else if (p->state == HELPER_PLACE_ABSENT ||
	    p->state == HELPER_PLACE_NONE)
		(void)snprintf(raw, len, "%s, not there, last copy %s",
		    f11_kind(p->kind), f11_copy(c, sizeof(c), p->last, now));
	else if (p->state == HELPER_PLACE_RUNNING)
		(void)snprintf(raw, len, "%s, copying", f11_kind(p->kind));
	else
		(void)snprintf(raw, len, "%s, last copy %s: %s, %s free%s",
		    f11_kind(p->kind), f11_copy(c, sizeof(c), p->last, now),
		    place_code_name((int)p->code), f11_gib(g, sizeof(g),
		    p->free), p->flags & HELPER_PLACE_F_NOREFLINK ?
		    ", a whole copy each day" :
		    "");
}

void
f11_pass_clear(struct f11 *f)
{
	explicit_bzero(f->pass, sizeof(f->pass));
	f->plen = f->pchars = 0;
}

/* F11 opened: the top level, nothing asked. */
void
f11_reset(struct f11 *f)
{
	f->level = F11_TOP;
	f->share = false;
	f->sel = f->top = 0;
	f->ask = 0;
	f->msg[0] = '\0';
	f11_pass_clear(f);
}

/* The rows of the list the level shows. */
static int
f11_nrows(const struct f11 *f)
{
	if (f->level == F11_BROWSE)
		return (f->rows_state == F11_ROWS_OK ? (int)f->rows.count : 0);
	if (f->level == F11_VERSIONS)
		return (f->st.look == HELPER_TM_OPEN_DONE ?
		    (int)f->st.nversions : 0);
	return (f->level == F11_PLACE ? (int)f->st.ndisks :
	    (int)f->st.npoints);
}

/* A new answer from the monitor: the cursor kept on the list. */
void
f11_sampled(struct f11 *f)
{
	int	n = f->ok ? f11_nrows(f) : 0;

	if (f->level == F11_PLACE && f->ok && f->st.place.kind != 0)
		f->level = F11_TOP;	/* made: the disks are done */
	/* The open refused, or the point closed elsewhere: the points. */
	if (f->level == F11_BROWSE && f->ok && (f->st.open ==
	    HELPER_TM_OPEN_REFUSED || (f->st.open != HELPER_TM_OPEN_RUNNING &&
	    f->st.open_hour != (int64_t)f->hour))) {
		f->level = F11_TOP;
		f->sel = f->top = 0;
		if (f->st.open == HELPER_TM_OPEN_REFUSED)
			(void)snprintf(f->msg, sizeof(f->msg), "Not opened: %s",
			    f->st.open_why);
	}
	if (f->level == F11_BROWSE)
		return;		/* its rows are TM_LIST's */
	if (f->sel >= n)
		f->sel = n > 0 ? n - 1 : 0;
	if (f->top > f->sel)
		f->top = f->sel;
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

static bool
f11_live(const struct f11 *f)
{
	return (f->ok && f->st.home);
}

/* The keys line: the keys that work now, and only those. */
static void
f11_keys(const struct f11 *f, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;

	if (f->ask == HELPER_TM_PLACE)
		(void)snprintf(raw, len, "type the password    Enter make it    "
		    "Esc cancel");
	else if (f->ask != 0)
		(void)snprintf(raw, len, "y yes    any other key no");
	else if (!f11_live(f))
		(void)snprintf(raw, len, "Esc close");
	else if (f->level == F11_VERSIONS)
		(void)snprintf(raw, len, "%sEsc back", f11_nrows(f) > 0 ?
		    "Left older    Right newer    Up/Down select    Enter open "
		    "this version    " : "");
	else if (f->level == F11_BROWSE)
		(void)snprintf(raw, len, "%s%s%s%sc close the point    Esc back",
		    f11_nrows(f) > 0 ? "Up/Down select    " : "",
		    f11_brow_dir(f) ? "Enter open directory    " : "",
		    f->path[0] != '\0' ? "Backspace up    " : "",
		    f11_brow(f, f->sel) != NULL ? "v versions    " : "");
	else if (f->level == F11_PLACE)
		(void)snprintf(raw, len, "%sEsc back", s->ndisks > 0 ?
		    "Up/Down select    Enter make this disk the backup place    " :
		    "");
	else if (f->share)
		(void)snprintf(raw, len, "%s%ss my home    Esc close",
		    s->npoints > 0 ? "Up/Down select    Enter open    " : "",
		    s->open_hour != 0 ? "c close the point    " : "");
	else
		(void)snprintf(raw, len, "%s%so turn %s    %s%s%sEsc close",
		    s->npoints == 0 ? "" : s->vm ? "Up/Down select    " :
		    "Up/Down select    Enter open    ",
		    s->open_hour != 0 ? "c close the point    " : "", s->on ?
		    "off" : "on", s->npoints > 0 ? "d delete every point    " :
		    "", s->place.kind == 0 ? "p make a backup place    " : "",
		    s->share_there ? "s the share    " : "");
}

/* Where a point of the image opens: /points, or the share's below it. */
static const char *
f11_base(const struct f11 *f)
{
	return (f->share ? SESSION_POINTS_ROOT "/share" : SESSION_POINTS_ROOT);
}

/* Line 1: the session, and where in it F11 is. */
static void
f11_title(const struct f11 *f, char *raw, size_t len)
{
	char	c[32];

	c[0] = '\0';
	if (f->level == F11_BROWSE)
		(void)f11_clock(c, sizeof(c), f->hour, false);
	if (f->level == F11_VERSIONS)
		(void)snprintf(raw, len, "Session %s%s > versions of %s",
		    f->session, f->share ? " > share" : "", f->look_path);
	else if (f->level == F11_BROWSE)
		(void)snprintf(raw, len, "Session %s%s > %s > %s%s", f->session,
		    f->share ? " > share" : "", c, f->path,
		    f->path[0] != '\0' ? "/" : "");
	else
		(void)snprintf(raw, len, "Session %s%s", f->session[0] != '\0' ?
		    f->session : "-", f->level == F11_PLACE ?
		    " > make a backup place" : f->share ? " > share" : "");
}

/* 1: hour's point is open in the session. */
static bool
f11_opened(const struct helper_tm_status *s, int64_t hour)
{
	uint32_t	i;

	for (i = 0; i < s->nopened && i < HELPER_TM_OPENED; i++)
		if (s->opened[i] == hour)
			return (true);
	return (false);
}

/*
 * The Open field: the latest point open in the session, at its own
 * /points/<hour> and at /points/open, how many more are open, or the
 * open's end.
 */
static void
f11_open(const struct f11 *f, time_t now, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[48], h[POINTS_HOUR_LEN + 1];
	char				 more[32];

	/* A VM's disk: never mounted in dom0 (doc/design-points-later.md). */
	if (s->vm)
		(void)snprintf(raw, len, "  Open      a VM's points are not "
		    "opened here: rescue rolls the disk back (swmtool "
		    "points --back)");
	else if (s->open == HELPER_TM_OPEN_RUNNING)
		(void)snprintf(raw, len, "  Open      working...");
	else if (s->open == HELPER_TM_OPEN_REFUSED)
		(void)snprintf(raw, len, "  Open      not done: %s",
		    s->open_why);
	else if (s->open_hour != 0 && points_hour((time_t)s->open_hour,
	    h) == 0) {
		more[0] = '\0';
		if (s->nopened > 1)
			(void)snprintf(more, sizeof(more), "; %u more open",
			    s->nopened - 1);
		(void)snprintf(raw, len, "  Open      %s at %s/open%s%s, %s/%s "
		    "too%s    c closes it", f11_when(a, sizeof(a),
		    (time_t)s->open_hour, now), f11_base(f),
		    f->level == F11_VERSIONS ? "/" : "",
		    f->level == F11_VERSIONS ? f->look_path : "",
		    f11_base(f), h, more);
	}
}

/* The last point child's end, as the Points field says it. */
static const char *
f11_last(uint32_t last)
{
	switch (last) {
	case POINTS_TAKEN + 1:
	case POINTS_EXISTS + 1:
		return ("taken");
	case POINTS_UNCHANGED + 1:
		return ("no change this hour");
	case POINTS_NOREFLINK + 1:
		return ("this disk cannot keep points: it shares no blocks");
	case POINTS_THINNED + 1:
		return ("old points thinned out");
	case POINTS_FAILED + 1:
		return ("the last point failed; the next hour takes one again");
	default:
		return (NULL);
	}
}

static void
f11_points(const struct f11 *f, time_t now, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	const char			*r = f11_last(s->last);
	char				 a[48];

	if (!s->on && s->npoints > 0)
		(void)snprintf(raw, len, "  Points    off         the %u kept "
		    "points still use space as your home changes", s->npoints);
	else if (!s->on)
		(void)snprintf(raw, len, "  Points    off");
	else if (s->npoints == 0)
		(void)snprintf(raw, len, "  Points    on          none yet%s%s",
		    r != NULL ? ": " : "", r != NULL ? r : "");
	else
		(void)snprintf(raw, len, "  Points    on          last %s%s%s%s",
		    f11_when(a, sizeof(a), (time_t)s->hours[0], now),
		    !s->vm ? "" : s->newest_qz == POINTS_QZ_CLEAN ? ", clean" :
		    ", crash-consistent", r != NULL ? ": " : "",
		    r != NULL ? r : "");
}

static void
f11_space(const struct f11 *f, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[32], b[32], c[32], d[32];

	(void)f11_gib(a, sizeof(a), s->store_free);
	(void)f11_gib(b, sizeof(b), s->store_size);
	(void)f11_gib(c, sizeof(c), s->home_bytes);
	if (s->room == POINTS_ROOM_LOW)
		(void)snprintf(raw, len, "  Space     %s free of %s: under %d%% "
		    "free, no new points    home %s", a, b, POINTS_LOW_PCT, c);
	else if (s->room != POINTS_ROOM_OK)
		(void)snprintf(raw, len, "  Space     %s free of %s: under %d%% "
		    "free, every point deleted    home %s", a, b,
		    POINTS_FULL_PCT, c);
	else if (s->anchor_bytes > 0)
		(void)snprintf(raw, len, "  Space     %s free of %s    home %s, "
		    "%s more for the next backup", a, b, c, f11_gib(d,
		    sizeof(d), s->anchor_bytes));
	else
		(void)snprintf(raw, len, "  Space     %s free of %s    home %s",
		    a, b, c);
}

/* Line k of the box over the list, F11_BOX wide inside its edges. */
static void
f11_box(const struct f11 *f, int k, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 w[F11_SENTENCE], a[32], b[32];
	uint64_t			 low, full;
	int				 n = 0;

	w[0] = '\0';
	low = s->store_size / 100 * POINTS_LOW_PCT;
	full = s->store_size / 100 * POINTS_FULL_PCT;
	switch (f->ask) {
	case HELPER_TM_ON:
		n = 9;
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Turn points on?");
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "Points keep what your home "
			    "changes, on the disk that holds your home.");
		else if (k == 3)
			(void)snprintf(w, sizeof(w), "%s until %d%% free, where "
			    "new points stop;", f11_gib(a, sizeof(a),
			    s->store_free > low ? s->store_free - low : 0),
			    POINTS_LOW_PCT);
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "%s until %d%% free, where "
			    "every point is deleted.", f11_gib(a, sizeof(a),
			    s->store_free > full ? s->store_free - full : 0),
			    POINTS_FULL_PCT);
		else if (k == 5 && s->nfree < 2)
			(void)snprintf(w, sizeof(w), "No free space readings "
			    "since this boot.");
		else if (k == 5 && s->frees[0] >= s->frees[s->nfree - 1])
			(void)snprintf(w, sizeof(w), "Last %u hours: free space "
			    "fell by %s, your home's growth too.", s->nfree - 1,
			    f11_gib(a, sizeof(a), s->frees[0] -
			    s->frees[s->nfree - 1]));
		else if (k == 5)
			(void)snprintf(w, sizeof(w), "Last %u hours: free space "
			    "grew by %s.", s->nfree - 1, f11_gib(a, sizeof(a),
			    s->frees[s->nfree - 1] - s->frees[0]));
		else if (k == 6)
			(void)snprintf(w, sizeof(w), "Worst case: about %u x "
			    "your home, %s.", s->keep_week, f11_gib(b, sizeof(b),
			    (uint64_t)s->keep_week * s->home_bytes));
		else if (k == 8)
			(void)snprintf(w, sizeof(w), "%-36s%s", "y turns them on",
			    "any other key keeps them off");
		break;
	case HELPER_TM_OFF:
		n = 6;
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Turn points off?");
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "The %u points kept stay, "
			    "and old ones still thin out.", s->npoints);
		else if (k == 3)
			(void)snprintf(w, sizeof(w), "No new point is taken and "
			    "no new copy goes to the backup place.");
		else if (k == 5)
			(void)snprintf(w, sizeof(w), "%-36s%s", "y turns them off",
			    "any other key keeps them on");
		break;
	case HELPER_TM_DELETE:
		n = 5;
		if (k == 1)
			(void)snprintf(w, sizeof(w), "Delete every point: %u "
			    "points?", f->count);
		else if (k == 2)
			(void)snprintf(w, sizeof(w), "The copies on the backup "
			    "place stay.");
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "%-36s%s", "y deletes them",
			    "any other key keeps them");
		break;
	case HELPER_TM_PLACE:
		n = 5;
		if (k == 1) {
			(void)snprintf(w, sizeof(w), "Make %s the backup place.",
			    f->sel < (int)s->ndisks ? s->disks[f->sel].name :
			    "the disk");
		} else if (k == 2)
			(void)snprintf(w, sizeof(w), "Password: %.*s_",
			    (int)(f->pchars < 60 ? f->pchars : 60),
			    "************************************************"
			    "************");
		else if (k == 4)
			(void)snprintf(w, sizeof(w), "%-36s%s", "Enter makes it",
			    "Esc cancels");
		break;
	default:
		return;
	}
	if (k < 0 || k > n)
		return;
	if (k == 0 || k == n) {
		memset(w, '-', F11_BOX);
		w[F11_BOX] = '\0';
		(void)snprintf(raw, len, "  +%s+", w);
	} else
		(void)snprintf(raw, len, "  | %-*.*s |", F11_BOX - 2,
		    F11_BOX - 2, w);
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
	if (f->level == F11_VERSIONS)
		(void)snprintf(raw, len, "  %-20s %-14s %10s  %-30s%*s", "When",
		    "Ago", "Size", "What", F11_WIDTH - 80, pos);
	else if (f->level == F11_BROWSE)
		(void)snprintf(raw, len, "  %-34s %-10s %10s  %-18s%*s", "Name",
		    "Kind", "Size", "Modified", F11_WIDTH - 78, pos);
	else if (f->level == F11_PLACE)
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

/* Row k of the browse list: a name, its kind, size and modify time. */
static void
f11_brow_line(const struct f11 *f, int k, char *raw, size_t len)
{
	static const char *const	 kind[] = { "", "file", "directory",
					     "link", "other" };
	const struct helper_tm_row	*r = f11_brow(f, k);
	struct tm			 tm;
	char				 n[NAME_MAX + 2], sz[32], m[32];
	time_t				 t;

	/* On the first row the screen shows, wherever the list is. */
	if (k == f->top && f->rows_state == F11_ROWS_NEED) {
		(void)snprintf(raw, len, "  working...");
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
	(void)snprintf(n, sizeof(n), "%s%s", r->name, r->kind ==
	    HELPER_TM_KIND_DIR ? "/" : "");
	sz[0] = m[0] = '\0';
	if (r->kind == HELPER_TM_KIND_FILE)
		(void)panel_bytes(sz, sizeof(sz), r->size);
	t = (time_t)r->mtime;
	if (localtime_r(&t, &tm) != NULL)
		(void)strftime(m, sizeof(m), "%a %d %b %Y %H:%M", &tm);
	(void)snprintf(raw, len, "%c %-34.34s %-10s %10s  %s", k == f->sel ?
	    '>' : ' ', n, kind[r->kind], sz, m);
}

/* A version's What: from the one before it. */
static void
f11_what(const struct helper_tm_version *v, char *buf, size_t len)
{
	if (v->what == HELPER_TM_WHAT_ADDED)
		(void)snprintf(buf, len, "added");
	else if (v->what == HELPER_TM_WHAT_GONE)
		(void)snprintf(buf, len, "gone");
	else if (v->what == HELPER_TM_WHAT_OLDEST)
		(void)snprintf(buf, len, "in the oldest point");
	else if (v->kind == HELPER_TM_KIND_DIR && (v->added | v->gone |
	    v->changed) != 0)
		(void)snprintf(buf, len, "+%u, %u gone, %u changed", v->added,
		    v->gone, v->changed);
	else
		(void)snprintf(buf, len, "changed");
}

/* Row k of the versions: when, how long ago, its size and what. */
static void
f11_version_line(const struct f11 *f, time_t now, int k, char *raw,
    size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	const struct helper_tm_version	*v;
	char				 c[32], a[48], sz[32], w[48];
	time_t				 t;

	if (k == f->top && s->look == HELPER_TM_OPEN_RUNNING) {
		(void)snprintf(raw, len, "  looking: %u of %u points",
		    s->look_done, s->look_of);
		return;
	}
	if (k == f->top && s->look == HELPER_TM_OPEN_REFUSED) {
		(void)snprintf(raw, len, "  Not looked: %s", s->look_why);
		return;
	}
	if (k == 0 && s->look == HELPER_TM_OPEN_DONE && s->nversions == 0) {
		(void)snprintf(raw, len, "  It is in no point.");
		return;
	}
	if (s->look != HELPER_TM_OPEN_DONE || k >= (int)s->nversions)
		return;
	v = &s->versions[k];
	t = (time_t)v->hour;
	sz[0] = '\0';
	(void)f11_clock(c, sizeof(c), t, false);
	(void)f11_ago(a, sizeof(a), t, now);
	if (v->kind == HELPER_TM_KIND_FILE)
		(void)panel_bytes(sz, sizeof(sz), v->size);
	f11_what(v, w, sizeof(w));
	(void)snprintf(raw, len, "%c %-20s %-14s %10s  %s%s", k == f->sel ?
	    '>' : ' ', c, a, sz, w, f11_opened(s, v->hour) ? "    open" : "");
}

/*
 * The Timeline: each version on one line from the oldest point to the
 * newest, [*] the one the cursor is on.
 */
static void
f11_timeline(const struct f11 *f, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 l[64];
	int64_t				 lo, hi;
	uint32_t			 i;
	int				 w = (int)sizeof(l) - 1, x, sx = -1;

	if (s->npoints == 0 || f11_nrows(f) == 0)
		return;
	hi = s->hours[0];
	lo = s->hours[s->npoints - 1];
	memset(l, '-', (size_t)w);
	l[w] = '\0';
	for (i = 0; i < s->nversions; i++) {
		x = hi > lo ? (int)((s->versions[i].hour - lo) * (w - 3) /
		    (hi - lo)) + 1 : w / 2;
		/* A version of a point thinned since: at the edge, in l. */
		if (x < 1)
			x = 1;
		if (x > w - 2)
			x = w - 2;
		l[x] = '*';
		if ((int)i == f->sel)
			sx = x;
	}
	if (sx >= 1) {
		l[sx - 1] = '[';
		l[sx + 1] = ']';
	}
	(void)snprintf(raw, len, "  Timeline  oldest |%s| newest", l);
}

/* Lines 3 to 5 of the versions: the one under the cursor, its path. */
static void
f11_version_head(const struct f11 *f, time_t now, int idx, char *raw,
    size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[48];

	if (f11_nrows(f) == 0)
		return;
	if (idx == 3)
		(void)snprintf(raw, len, "  Version   %d of %d    %s", f->sel +
		    1, f11_nrows(f), f11_when(a, sizeof(a),
		    (time_t)s->versions[f->sel].hour, now));
	else if (idx == 4)
		f11_open(f, now, raw, len);
	else if (idx == 5)
		f11_timeline(f, raw, len);
}

/* Row k of the list. */
static void
f11_row(const struct f11 *f, time_t now, int k, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[48], c[32];
	time_t				 t;

	if (f->level == F11_BROWSE) {
		f11_brow_line(f, k, raw, len);
		return;
	}
	if (f->level == F11_VERSIONS) {
		f11_version_line(f, now, k, raw, len);
		return;
	}
	if (f->level == F11_PLACE) {
		if (k == 0 && s->ndisks == 0)
			(void)snprintf(raw, len, "  No USB disk.  Plug one in "
			    "that has a file system, and accept it in F7.");
		else if (k < (int)s->ndisks)
			(void)snprintf(raw, len, "%c %-12s %s", k == f->sel ?
			    '>' : ' ', s->disks[k].name, f11_gib(a, sizeof(a),
			    s->disks[k].bytes));
		return;
	}
	if (k == 0 && s->npoints == 0) {
		(void)snprintf(raw, len, "  %s", s->on ? "No points yet: the "
		    "first is taken at the next hour." : "Points are off: o "
		    "turns them on.");
		return;
	}
	if (k >= (int)s->npoints)
		return;
	t = (time_t)s->hours[k];
	(void)f11_clock(c, sizeof(c), t, false);
	(void)f11_ago(a, sizeof(a), t, now);
	(void)snprintf(raw, len, "%c %-20s %-16s %s", k == f->sel ? '>' : ' ',
	    c, a, f11_opened(s, s->hours[k]) ? "open" : "");
}

void
f11_line(const struct f11 *f, time_t now, int idx, char *raw, size_t len)
{
	const struct helper_tm_status	*s = &f->st;
	char				 a[160];

	raw[0] = '\0';
	if (idx == 0) {
		f11_keys(f, raw, len);
		return;
	}
	if (idx == 1) {
		f11_title(f, raw, len);
		return;
	}
	if (f->session[0] == '\0') {
		if (idx == 3)
			(void)snprintf(raw, len, "  No session on this "
			    "workspace: no points.");
		return;
	}
	if (!f->ok) {
		if (idx == 3)
			(void)snprintf(raw, len, "  Cannot read the points: the "
			    "monitor did not answer.  Esc closes.");
		return;
	}
	if (!s->home) {
		if (idx == 3)
			(void)snprintf(raw, len, "  No points here: this session "
			    "has no home image.");
		return;
	}
	if (f->level == F11_VERSIONS && idx >= 3 && idx <= 7) {
		if (idx == 7 && f->msg[0] != '\0')
			(void)snprintf(raw, len, "  %s", f->msg);
		else
			f11_version_head(f, now, idx, raw, len);
		return;
	}
	switch (idx) {
	case 3:
		f11_points(f, now, raw, len);
		return;
	case 4:
		f11_space(f, raw, len);
		return;
	case 5:
		if (f->share && s->place.kind == 0)
			(void)snprintf(raw, len, "  Backup    none        the "
			    "share's copies go beside a session's, once one "
			    "has a place");
		else if (s->place.kind == 0)
			(void)snprintf(raw, len, "  Backup    none        p makes "
			    "a USB disk the backup place");
		else {
			panel_place(a, sizeof(a), &s->place, now);
			(void)snprintf(raw, len, "  Backup    %s", a);
		}
		return;
	case 6:
		f11_open(f, now, raw, len);
		return;
	case 7:
		if (s->make == HELPER_TM_MAKE_RUNNING)
			(void)snprintf(raw, len, "  working: the backup place is "
			    "being made");
		else if (f->msg[0] != '\0')
			(void)snprintf(raw, len, "  %s", f->msg);
		else if (s->make == HELPER_TM_MAKE_REFUSED)
			(void)snprintf(raw, len, "  Not made: %s", s->make_why);
		else if (s->make == HELPER_TM_MAKE_DONE)
			(void)snprintf(raw, len, "  %s", s->make_why);
		return;
	case 9:
		f11_header(f, raw, len);
		return;
	default:
		break;
	}
	if (idx < F11_LIST || idx >= F11_LIST + F11_ROWS)
		return;
	if (f->ask != 0) {
		f11_box(f, idx - F11_LIST, raw, len);
		if (raw[0] != '\0')
			return;
	}
	f11_row(f, now, f->top + idx - F11_LIST, raw, len);
}

/* The cursor moved by d rows, or to an end; the list scrolled to it. */
static enum f11_do
f11_move(struct f11 *f, int d)
{
	int	n = f11_nrows(f), sel = f->sel + d, end;

	if (n == 0)
		return (F11_NONE);
	if (sel < 0)
		sel = 0;
	if (sel > n - 1)
		sel = n - 1;
	f->sel = sel;
	if (f->sel < f->top)
		f->top = f->sel;
	else if (f->sel >= f->top + F11_ROWS)
		f->top = f->sel - F11_ROWS + 1;
	/* A browse page that no longer holds what shows: the one that does. */
	end = f->top + F11_ROWS < n ? f->top + F11_ROWS : n;
	if (f->level == F11_BROWSE && (f->top < f->rows_off ||
	    end > f->rows_off + (int)f->rows.n))
		f->rows_state = F11_ROWS_NEED;
	return (F11_DRAW);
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

/* The looked path's directory, the browse list's path. */
static void
f11_look_dir(struct f11 *f)
{
	(void)strlcpy(f->path, f->look_path, sizeof(f->path));
	f11_path_up(f->path);
}

/*
 * The browse list at path anew: its first page wanted, asked for by
 * the panel (f11_wants_list) as every page is.
 */
static void
f11_browse(struct f11 *f)
{
	f->sel = f->top = f->rows_off = 0;
	f->rows_state = F11_ROWS_NEED;
}

/*
 * A key on the versions: Left and Right one older or newer, the point
 * of that version opened, so /points/open/<path> is the version under
 * the cursor; Enter that version's point opened and browsed, its path's
 * directory.
 */
static enum f11_do
f11_version_key(struct f11 *f, xkb_keysym_t sym, f11_gate *may, void *arg)
{
	int	n = f11_nrows(f), sel = f->sel;

	if (sym == XKB_KEY_Left && sel + 1 < n)
		sel++;
	else if (sym == XKB_KEY_Right && sel > 0)
		sel--;
	else if (sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter)
		return (F11_NONE);
	if (n == 0 || !may(f, HELPER_TM_OPEN, arg))
		return (F11_DRAW);
	(void)f11_move(f, sel - f->sel);
	f->open_to = sym == XKB_KEY_Left || sym == XKB_KEY_Right ?
	    F11_VERSIONS : F11_BROWSE;
	f->hour = (time_t)f->st.versions[f->sel].hour;
	/* That point open already: no open, the browse at once. */
	if (f->st.open_hour == (int64_t)f->hour) {
		if (f->open_to == F11_VERSIONS)
			return (F11_DRAW);
		f->level = F11_BROWSE;
		f11_look_dir(f);
		f11_browse(f);
		return (F11_DRAW);
	}
	f->ask = HELPER_TM_OPEN;
	return (F11_POINT);
}

/* A key of the place's password. */
static enum f11_do
f11_typed(struct f11 *f, xkb_keysym_t sym, const char *utf8,
    size_t utf8_len)
{
	if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
		if (f->plen == 0) {
			f->ask = 0;
			f11_pass_clear(f);
			return (F11_DRAW);
		}
		f->ask = 0;
		(void)snprintf(f->msg, sizeof(f->msg), "working...");
		return (F11_MAKE);
	}
	if (sym == XKB_KEY_BackSpace) {
		while (f->plen > 0) {
			f->plen--;
			if (((unsigned char)f->pass[f->plen] & 0xc0) != 0x80)
				break;
		}
		explicit_bzero(f->pass + f->plen, sizeof(f->pass) - f->plen);
		if (f->pchars > 0)
			f->pchars--;
		return (F11_DRAW);
	}
	if (utf8 != NULL && utf8_len > 0 && (unsigned char)utf8[0] >= 0x20 &&
	    utf8[0] != 0x7f && f->plen + utf8_len <= KEYS_SCREEN_PASS_MAX) {
		memcpy(f->pass + f->plen, utf8, utf8_len);
		f->plen += utf8_len;
		f->pchars++;
		return (F11_DRAW);
	}
	return (F11_NONE);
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
	if (mode == HELPER_TM_PLACE) {
		f->dev = f->st.disks[f->sel].dev;
		f11_pass_clear(f);
	}
	return (F11_DRAW);
}

/*
 * A key on F11.  On a question y does it, after the gate, and any other
 * key keeps things as they are; in the password box every key is the
 * password's, each one gated.
 */
enum f11_do
f11_press(struct f11 *f, xkb_keysym_t sym, const char *utf8,
    size_t utf8_len, f11_gate *may, void *arg)
{
	const struct helper_tm_status	*s = &f->st;
	char				 p[sizeof(f->path)];
	uint32_t			 mode;

	if (f->ask == HELPER_TM_PLACE) {
		if (!may(f, HELPER_TM_PLACE, arg)) {
			f->ask = 0;
			f11_pass_clear(f);
			return (F11_DRAW);
		}
		return (f11_typed(f, sym, utf8, utf8_len));
	}
	f->msg[0] = '\0';
	if (f->ask != 0) {
		mode = f->ask;
		f->ask = 0;
		if (sym != XKB_KEY_y || !may(f, mode, arg))
			return (F11_DRAW);
		f->ask = mode;	/* f11_answer clears it */
		(void)snprintf(f->msg, sizeof(f->msg), "working...");
		return (F11_SET);
	}
	if (!f11_live(f))
		return (F11_NONE);
	switch (sym) {
	case XKB_KEY_Up:
		return (f11_move(f, -1));
	case XKB_KEY_Down:
		return (f11_move(f, 1));
	case XKB_KEY_Prior:
		return (f11_move(f, -F11_ROWS));
	case XKB_KEY_Next:
		return (f11_move(f, F11_ROWS));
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
	if (f->level == F11_BROWSE && (sym == XKB_KEY_Return ||
	    sym == XKB_KEY_KP_Enter)) {
		if (!f11_brow_dir(f) || f11_path_join(p, sizeof(p), f->path,
		    f11_brow(f, f->sel)->name) != 0)
			return (F11_NONE);
		memcpy(f->path, p, sizeof(f->path));
		f11_browse(f);
		return (F11_DRAW);
	}
	if (f->level == F11_BROWSE && sym == XKB_KEY_BackSpace) {
		if (f->path[0] == '\0')
			return (F11_NONE);
		f11_path_up(f->path);
		f11_browse(f);
		return (F11_DRAW);
	}
	if (f->level == F11_BROWSE && sym == XKB_KEY_v &&
	    f11_brow(f, f->sel) != NULL) {
		if (f11_path_join(f->look_path, sizeof(f->look_path), f->path,
		    f11_brow(f, f->sel)->name) != 0)
			return (F11_NONE);
		return (F11_LOOK);
	}
	if (f->level == F11_VERSIONS)
		return (f11_version_key(f, sym, may, arg));
	if (f->level == F11_BROWSE && sym != XKB_KEY_c)
		return (F11_NONE);
	/* A point opened at once, no question: it loses nothing. */
	if (!s->vm && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter ||
	    (sym == XKB_KEY_c && s->open_hour != 0)) &&
	    (sym == XKB_KEY_c || f->sel < (int)s->npoints)) {
		f->ask = sym == XKB_KEY_c ? HELPER_TM_CLOSE : HELPER_TM_OPEN;
		if (!may(f, f->ask, arg)) {
			f->ask = 0;
			return (F11_DRAW);
		}
		f->hour = f->ask == HELPER_TM_OPEN ? (time_t)s->hours[f->sel] :
		    0;
		return (F11_POINT);
	}
	/* s: the world's share's points, or back to the home's. */
	if (sym == XKB_KEY_s && (f->share || s->share_there)) {
		f->share = !f->share;
		f->sel = f->top = 0;
		f->msg[0] = '\0';
		return (F11_SAMPLE);
	}
	if (f->share)	/* its switch, delete and place are no session's */
		return (F11_NONE);
	if (sym == XKB_KEY_o)
		return (f11_ask(f, s->on ? HELPER_TM_OFF : HELPER_TM_ON, may,
		    arg));
	if (sym == XKB_KEY_d && s->npoints > 0)
		return (f11_ask(f, HELPER_TM_DELETE, may, arg));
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
	f->msg[0] = '\0';
	if (f->ask != 0) {
		f->ask = 0;
		f11_pass_clear(f);
		return (true);
	}
	if (f->level == F11_PLACE || f->level == F11_BROWSE) {
		f->level = F11_TOP;	/* a point open stays open */
		f->sel = f->top = 0;
		return (true);
	}
	/* The versions: the browse, in the point now open, its directory. */
	if (f->level == F11_VERSIONS) {
		f->level = F11_BROWSE;
		f->hour = (time_t)f->st.open_hour;
		f11_look_dir(f);
		f11_browse(f);
		return (true);
	}
	return (false);
}

/* The monitor's answer to F11_SET or F11_MAKE, on the answer line. */
void
f11_answer(struct f11 *f, uint32_t mode, int rc, const char *err)
{
	f->ask = 0;
	f11_pass_clear(f);
	if (rc != 0)
		(void)snprintf(f->msg, sizeof(f->msg), "Refused: %s", err);
	else if (mode == HELPER_TM_ON)
		(void)snprintf(f->msg, sizeof(f->msg), "Points on: the first "
		    "is taken at the next hour");
	else if (mode == HELPER_TM_OFF)
		(void)snprintf(f->msg, sizeof(f->msg), "Points off: the kept "
		    "points stay");
	else if (mode == HELPER_TM_DELETE)
		(void)snprintf(f->msg, sizeof(f->msg), "The %u points are being "
		    "deleted", f->count);
	else
		f->msg[0] = '\0';	/* the make's or the open's state says it */
	/*
	 * An open asked: down to its top directory, or from the versions
	 * the looked path's, or the versions kept (Left, Right); a look: its
	 * versions; a close: the points.
	 */
	if (rc == 0 && mode == HELPER_TM_OPEN && !(f->level == F11_VERSIONS &&
	    f->open_to == F11_VERSIONS)) {
		if (f->level == F11_VERSIONS)
			f11_look_dir(f);
		else
			f->path[0] = '\0';
		f->level = F11_BROWSE;
		f11_browse(f);
	} else if (rc == 0 && mode == HELPER_TM_LOOK) {
		f->level = F11_VERSIONS;
		f->sel = f->top = 0;
	} else if (rc == 0 && mode == HELPER_TM_CLOSE) {
		f->level = F11_TOP;
		f->sel = f->top = 0;
	}
}

/* The browse page wanted: the open asked for is done. */
bool
f11_wants_list(const struct f11 *f)
{
	return (f->level == F11_BROWSE && f->rows_state == F11_ROWS_NEED &&
	    f->ok && f->st.open == HELPER_TM_OPEN_DONE &&
	    f->st.open_hour == (int64_t)f->hour);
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
