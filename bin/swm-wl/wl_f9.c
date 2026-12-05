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
 * wl_f9.c -- F9's device table (wl_panel.c): a row a PCI function, its kind,
 * ids, driver, group, who has it and its state, the bridges last; the
 * records' table; the part above the device table and the table share F9's
 * scrolled lines, the table straight under the part.  Enter opens a row's
 * detail: the lines F9 had of that device in its GPU part, a label each, and
 * what Enter asks there: a ROM's approval, a NIC's measure, its approval.
 */

#include "bin/swm-wl/wl_f9.h"
#include "lib/libsession/gpu_rom.h"	/* gpu_rom_src_words */
#include "lib/libsession/mon_nicm.h"	/* mon_nicm_words */
#include "lib/libsession/session.h"	/* NET_TRUNK_NAME */

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define F9_BRIDGE	0x06	/* a bridge's base class: a row, last */
#define F9_DEV_ROW	"%c %-12.12s  %-11.11s  %-9.9s  %-13.13s  %-10.10s  " \
			"%-12s  %s"
#define F9_ROM_ROW	"%c %-12.12s  %-4s  %-9s  %-9s  %-18s  %s"

/* A row's place: one that waits, a function, a bridge; then its address. */
static int
f9_rank(const struct f9_dev *d)
{
	return (d->waits ? 0 : d->bridge ? 2 : 1);
}

static int
f9_rowcmp(const void *a, const void *b)
{
	const struct f9_dev	*x = a, *y = b;

	if (f9_rank(x) != f9_rank(y))
		return (f9_rank(x) - f9_rank(y));
	return (strcmp(x->addr, y->addr));
}

/* gs's function at addr, or NULL. */
static const struct helper_gpu *
f9_status(const struct helper_gpu_status *gs, const char *addr)
{
	uint32_t	i;

	for (i = 0; gs != NULL && i < gs->n && i < HELPER_GPUS; i++)
		if (strcmp(gs->g[i].addr, addr) == 0)
			return (&gs->g[i]);
	return (NULL);
}

/* A driver that holds a function for a VM: none of the dom0's. */
static bool
f9_holds(const char *drv)
{
	return (strcmp(drv, "pci-stub") == 0 || strcmp(drv, "vfio-pci") == 0);
}

/* Whether h, a GPU_STATUS (NULL none), is the xHCI given to dev.vm. */
static bool
f9_devvm_row(const struct helper_gpu *h)
{
	return (h != NULL && h->where == GPU_USB && h->usb == HELPER_USB_DEVVM);
}

/*
 * What Enter asks of dev.vm's uplink (up, NULL: not read): its consent
 * taken back while it stands; given, while one device is let in.
 */
static int
f9_uplink_act(const struct f9_uplink *up)
{
	if (up == NULL || !up->read)
		return (F9_ACT_NONE);
	if (up->m.consent)
		return (F9_ACT_UPLINK_OFF);
	return (up->let_in == 1 ? F9_ACT_UPLINK : F9_ACT_NONE);
}

/*
 * What Enter asks on v's row, h its GPU_STATUS (NULL none): its ROM's
 * approval (gpu_approvable), a NIC's measure's, its measure; on dev.vm's
 * xHCI, of its uplink (up).
 */
static int
f9_act_of(const struct helper_gpu *h, const struct f9_dev *v,
    const struct f9_uplink *up)
{
	if (h != NULL && gpu_approvable(h))
		return (F9_ACT_ROM);
	if (v->meas == F9_MEAS_OK)
		return (F9_ACT_NIC);
	if (v->meas == F9_MEAS_CAN)
		return (F9_ACT_MEASURE);
	if (f9_devvm_row(h))
		return (f9_uplink_act(up));
	return (F9_ACT_NONE);
}

/* Each of n rows in at's group, at too: given to who. */
static void
f9_give(struct f9_dev *d, int n, int at, const char *who)
{
	int	i;

	for (i = 0; i < n; i++)
		if (i == at || (d[at].group >= 0 && d[i].group == d[at].group))
			(void)strlcpy(d[i].given, who, sizeof(d[i].given));
}

/*
 * Network function d's measure: NET_STATUS
 * ns's of this card, its step; else none run, h's reason UNMEASURED.
 */
static void
f9_meas(struct f9_dev *d, const struct helper_gpu *h,
    const struct helper_net_status *ns)
{
	bool	mine = ns != NULL &&
	    ns->measure_step != HELPER_NICM_STEP_NONE &&
	    strcmp(ns->measure_addr, d->addr) == 0;

	if (h->net == HELPER_NET_UPLINK_MEASURING)
		d->meas = F9_MEAS_RUN;
	if (mine && ns->measure_step == HELPER_NICM_STEP_OK) {
		d->meas = F9_MEAS_OK;
		d->ends = ns->measure_ends;
		(void)strlcpy(d->meas_w, "OK", sizeof(d->meas_w));
		(void)strlcpy(d->state, "waits: approve", sizeof(d->state));
		return;
	}
	if (mine && ns->measure_step == HELPER_NICM_STEP_FAILED) {
		(void)snprintf(d->meas_w, sizeof(d->meas_w), "FAILED: %s",
		    mon_nicm_words(ns->measure_fail));
		(void)snprintf(d->state, sizeof(d->state), "measure %s",
		    d->meas_w);
	} else if (mine && ns->measure_step == HELPER_NICM_STEP_APPROVED)
		(void)strlcpy(d->meas_w, "approved", sizeof(d->meas_w));
	else if (mine) {
		d->meas = F9_MEAS_RUN;
		(void)strlcpy(d->meas_w, mon_nicm_words(ns->measure_step),
		    sizeof(d->meas_w));
		(void)snprintf(d->state, sizeof(d->state), "measuring: %s",
		    d->meas_w);
		return;
	}
	if (h->net != HELPER_NET_UPLINK_UNMEASURED)
		return;
	d->meas = F9_MEAS_CAN;
	/* The gate failed: the monitor refuses its START, by that check. */
	if (h->first != 0 && h->first != GPU_GATE_NOT_RUN) {
		(void)snprintf(d->meas_w, sizeof(d->meas_w),
		    "FAILED: check %u: %s", h->first,
		    gpu_check_words(h->first, GPU_WHY7_NONE));
		(void)snprintf(d->state, sizeof(d->state),
		    "measure FAILED: check %u", h->first);
	}
}

void
f9_meas_answer(char *buf, size_t len, uint32_t act, int rc,
    const struct helper_gpu_status *gs, const char *addr)
{
	const struct helper_gpu	*h = f9_status(gs, addr);

	if (rc == HELPER_NICM_OK)
		(void)strlcpy(buf, act == HELPER_NICM_START ? "measuring" :
		    "approved: NIC recorded", len);
	else if (rc == HELPER_NICM_GATE && h != NULL && h->first != 0 &&
	    h->first != GPU_GATE_NOT_RUN)
		(void)snprintf(buf, len, "measure refused: check %u: %s",
		    h->first, gpu_check_words(h->first, GPU_WHY7_NONE));
	else
		(void)snprintf(buf, len, "%s: %s", act == HELPER_NICM_START ?
		    "measure refused" : "not approved", mon_nicm_answer(rc < 0 ?
		    HELPER_NICM_MAX + 1 : (uint32_t)rc));
}

/*
 * d's state: a network function's (dev_net_state's words, its measure's
 * in ns); a GPU's label (gpu_hand_label); any other's, by its driver.
 */
static void
f9_state(struct f9_dev *d, const struct helper_gpu *h,
    const struct helper_net_status *ns)
{
	const char	*w;

	if (h != NULL && h->cls == GPU_CLASS_NETWORK) {
		/* Not measured yet, in F9's words: what m does next. */
		w = h->net == HELPER_NET_UPLINK_UNMEASURED ? "waits: measure" :
		    gpu_net_words(h->net);
		(void)strlcpy(d->state, w != NULL ? w : "-", sizeof(d->state));
		f9_meas(d, h, ns);
	} else if (h != NULL)
		gpu_hand_label(h, d->state, sizeof(d->state));
	else
		(void)strlcpy(d->state, d->given[0] != '\0' &&
		    strcmp(d->given, "dom0") != 0 ? "in use" :
		    d->drv[0] == '\0' ? "no driver" : f9_holds(d->drv) ?
		    "held" : "in use", sizeof(d->state));
}

/* d a row of a function: none of its fields read yet. */
static void
f9_dev_init(struct f9_dev *d, const char *addr, uint16_t vendor,
    uint16_t device, unsigned int cls, int group, const char *drv)
{
	(void)strlcpy(d->addr, addr, sizeof(d->addr));
	d->vendor = vendor;
	d->device = device;
	d->cls = cls;
	d->group = group;
	(void)strlcpy(d->drv, drv, sizeof(d->drv));
	if (d->drv[0] != '\0' && !f9_holds(d->drv))
		(void)strlcpy(d->given, "dom0", sizeof(d->given));
}

void
f9_table_fill(struct f9_table *t, const struct gpu_fn *fn, size_t nfn,
    const struct helper_gpu_status *gs, const struct helper_gpu_roms *roms,
    const struct helper_net_status *ns)
{
	const struct helper_gpu		*h;
	struct f9_dev			*all;
	size_t				 fi;
	uint32_t			 k;
	int				 i, j, m, n = 0;

	memset(t, 0, sizeof(*t));
	t->rlines = f9_rom_lines(roms);
	t->nrec = t->rlines > 1 ? (int)(roms->n < HELPER_GPU_ROMS ? roms->n :
	    HELPER_GPU_ROMS) : 0;
	if ((all = calloc(nfn + HELPER_GPUS, sizeof(*all))) == NULL)
		return;
	for (fi = 0; fi < nfn; fi++) {
		f9_dev_init(&all[n], fn[fi].addr, (uint16_t)fn[fi].vendor,
		    (uint16_t)fn[fi].device, fn[fi].cls, fn[fi].group,
		    fn[fi].drv);
		all[n++].bridge = fn[fi].cls >> 16 == F9_BRIDGE;
	}
	/* A function the monitor has that this scan missed: a row too. */
	for (k = 0; gs != NULL && k < gs->n && k < HELPER_GPUS; k++) {
		h = &gs->g[k];
		for (j = 0; j < n && strcmp(all[j].addr, h->addr) != 0; j++)
			;
		if (j == n)
			f9_dev_init(&all[n++], h->addr, h->vendor, h->device,
			    (unsigned int)h->cls << 16, -1, h->drv);
	}
	/*
	 * Shared: another row in its group, not a bridge; the IOMMU keeps
	 * neither apart.
	 */
	for (i = 0; i < n; i++) {
		for (j = m = 0; j < n; j++)
			if (all[j].group == all[i].group &&
			    (j == i || !all[j].bridge))
				m++;
		all[i].shared = all[i].group >= 0 && m > 1;
	}
	/*
	 * A guest's VMM has a unit, or a NIC's measurement its scratch VM:
	 * its group's rows are that VM's.
	 */
	for (k = 0; gs != NULL && k < gs->n && k < HELPER_GPUS; k++) {
		h = &gs->g[k];
		for (j = 0; j < n && strcmp(all[j].addr, h->addr) != 0; j++)
			;
		if (j == n)
			continue;
		all[j].wifi = h->wifi != 0;
		if (h->cls == GPU_CLASS_NETWORK &&
		    h->net == HELPER_NET_UPLINK_MEASURING)
			f9_give(all, n, j, "measure VM");
		else if (h->hand == GPU_HAND_IN_USE && h->user[0] != '\0')
			f9_give(all, n, j, strcmp(h->user, NET_TRUNK_NAME) == 0 ?
			    "net VM" : strcmp(h->user, NET_NICM_NAME) == 0 ?
			    "measure VM" : h->user);
	}
	for (i = 0; i < n; i++) {
		h = f9_status(gs, all[i].addr);
		f9_state(&all[i], h, ns);
		all[i].waits = f9_act_of(h, &all[i], NULL) != F9_ACT_NONE;
		t->measuring = t->measuring || all[i].meas == F9_MEAS_RUN;
	}
	/*
	 * The rows that wait, the functions, the bridges, each by address;
	 * cut after it all: the first F9_DEVS, the rest counted.
	 */
	qsort(all, (size_t)n, sizeof(all[0]), f9_rowcmp);
	t->n = n < F9_DEVS ? n : F9_DEVS;
	t->more = n - t->n;
	memcpy(t->d, all, (size_t)t->n * sizeof(all[0]));
	free(all);
}

/* A day of s since 1970, as F9 says it; "?" for none. */
static void
f9_day(uint64_t when, char *day, size_t len)
{
	struct tm	tm;
	time_t		t = (time_t)when;

	if (gmtime_r(&t, &tm) == NULL || strftime(day, len, "%Y-%m-%d",
	    &tm) == 0)
		(void)strlcpy(day, "?", len);
}

int
f9_rom_lines(const struct helper_gpu_roms *roms)
{
	uint32_t	n;

	if (roms == NULL || roms->status != HELPER_ROMS_OK || roms->n == 0)
		return (1);
	n = roms->n < HELPER_GPU_ROMS ? roms->n : HELPER_GPU_ROMS;
	return (1 + (int)n + (roms->more > 0));
}

/*
 * Record r's card: t's row at its address with its ids, NULL for none.
 * A card has a ROM record and a NIC record; each finds the one row.
 */
static const struct f9_dev *
f9_rec_dev(const struct f9_table *t, const struct helper_gpu_rom *r)
{
	int	i;

	for (i = 0; i < t->n; i++)
		if (strcmp(t->d[i].addr, r->addr) == 0 &&
		    t->d[i].vendor == r->vendor && t->d[i].device == r->device)
			return (&t->d[i]);
	return (NULL);
}

/* Record r's state: its card's row's, or "not in box". */
static const char *
f9_rom_state(const struct f9_table *t, const struct helper_gpu_rom *r)
{
	const struct f9_dev	*v = f9_rec_dev(t, r);

	return (v != NULL ? v->state : "not in box");
}

void
f9_rom_line(const struct helper_gpu_roms *roms, const struct f9_table *t,
    int k, char *raw, size_t len)
{
	const struct helper_gpu_rom	*r;
	char				 ids[16], day[16], when[24];
	int				 n = f9_rom_lines(roms);

	raw[0] = '\0';
	if (k < 0 || k >= n)
		return;
	if (k == 0 && roms == NULL)
		(void)panel_status(raw, len, "records",
		    "not read: no monitor");
	else if (k == 0 && roms->status == HELPER_ROMS_NO_WORLD)
		(void)panel_status(raw, len, "records",
		    "none: no world open");
	else if (k == 0 && roms->status != HELPER_ROMS_OK)
		(void)panel_status(raw, len, "records",
		    "not read: /swmdata/gpu");
	else if (k == 0 && roms->n == 0)
		(void)panel_status(raw, len, "records", "none");
	else if (k == 0)
		(void)snprintf(raw, len, F9_ROM_ROW, ' ', "record", "kind",
		    "ids", "source", "approved", "state");
	else if (k == n - 1 && roms->more > 0)
		(void)snprintf(raw, len, "  and %u more", roms->more);
	else if (k > 0 && k < n) {
		r = &roms->r[k - 1];
		(void)snprintf(ids, sizeof(ids), "%04x:%04x", r->vendor,
		    r->device);
		f9_day(r->when, day, sizeof(day));
		(void)snprintf(when, sizeof(when), "%s %s",
		    r->how == GPU_ROM_HOW_INSTALL ? "install" : "here", day);
		(void)snprintf(raw, len, F9_ROM_ROW, PANEL_DRILL, r->addr,
		    r->kind == HELPER_ROM_KIND_NIC ? "NIC" : "ROM", ids,
		    r->kind == HELPER_ROM_KIND_NIC ? "-" :
		    gpu_rom_src_words(r->src), when, f9_rom_state(t, r));
	}
}

/* The scrolled lines: the part, the table's header, rows, "and N more". */
static int
f9_total(const struct f9_table *t, int part)
{
	return (part + 1 + (t->n > 0 ? t->n : 1) + (t->more > 0));
}

/* Whether the header is pinned on the first line: scrolled past it. */
static bool
f9_pinned(const struct f9_view *v, int part)
{
	return (v->top > part);
}

/* The scrolled line on screen line i. */
static int
f9_at(const struct f9_view *v, int part, int i)
{
	return (f9_pinned(v, part) && i == 0 ? part : v->top + i);
}

/* The list's items: the records' rows, then the devices'. */
static int
f9_items(const struct f9_table *t)
{
	return (t->nrec + t->n);
}

/*
 * Item s's scrolled line: a record's in the part, its table's last
 * lines but the one under it; a device's under the header.
 */
static int
f9_line_of(const struct f9_table *t, int part, int s)
{
	return (s < t->nrec ? part - t->rlines + s : part + 1 + s - t->nrec);
}

void
f9_view_fix(struct f9_view *v, const struct f9_table *t, int rows, int part)
{
	int	max = f9_total(t, part) - rows;

	if (v->sel > f9_items(t) - 1)
		v->sel = f9_items(t) - 1;
	if (v->sel < 0)
		v->sel = 0;
	if (v->top > max)
		v->top = max;
	if (v->top < 0)
		v->top = 0;
}

void
f9_view_filled(struct f9_view *v, const struct f9_table *t)
{
	if (v->opened && t->n > 0 && t->d[0].waits)
		v->sel = t->nrec;
	v->opened = false;
}

int
f9_view_key(struct f9_view *v, const struct f9_table *t, int rows,
    int part, int key)
{
	struct f9_view	was;
	int		page = rows > 2 ? rows - 2 : 1, p, first, last, s;

	v->opened = false;
	was = *v;
	if (key == F9_UP)
		v->sel--;
	else if (key == F9_DOWN)
		v->sel++;
	else if (key == F9_PGUP)
		v->top -= page;
	else if (key == F9_PGDN)
		v->top += page;
	f9_view_fix(v, t, rows, part);
	if ((key == F9_UP || key == F9_DOWN) && rows >= 2 && f9_items(t) > 0) {
		/*
		 * The item selected shown, under the header pinned; the
		 * last row, the lines' end with it.
		 */
		p = v->sel == f9_items(t) - 1 && t->n > 0 ?
		    f9_total(t, part) - 1 : f9_line_of(t, part, v->sel);
		if (p > v->top + rows - 1)
			v->top = p - rows + 1;
		if (f9_pinned(v, part) && p < v->top + 1)
			v->top = p - 1;
		if (p < v->top)
			v->top = p;
		f9_view_fix(v, t, rows, part);
	} else if (key == F9_PGUP || key == F9_PGDN) {
		/* The selection in what shows, when an item shows. */
		first = f9_pinned(v, part) ? v->top + 1 : v->top;
		last = v->top + rows - 1;
		for (s = 0; s < f9_items(t) &&
		    f9_line_of(t, part, s) < first; s++)
			;
		if (s < f9_items(t) && f9_line_of(t, part, s) <= last &&
		    v->sel < s)
			v->sel = s;
		for (s = f9_items(t) - 1; s >= 0 &&
		    f9_line_of(t, part, s) > last; s--)
			;
		if (s >= 0 && f9_line_of(t, part, s) >= first && v->sel > s)
			v->sel = s;
	}
	return (memcmp(&was, v, sizeof(was)) != 0);
}

int
f9_view_rec(const struct f9_view *v, const struct f9_table *t)
{
	return (v->sel >= 0 && v->sel < t->nrec ? v->sel : -1);
}

int
f9_view_dev(const struct f9_view *v, const struct f9_table *t)
{
	return (v->sel >= t->nrec && v->sel < f9_items(t) ?
	    v->sel - t->nrec : -1);
}

/* d's kind word: a record's, F5's Wi-Fi card's, its class's. */
static const char *
f9_kind(const struct f9_dev *d)
{
	return (d->bridge ? "bridge" : d->wifi ?
	    "wifi" : gpu_kind(d->cls));
}

/* d's row, PANEL_DRILL first: Enter opens it. */
static void
f9_row(const struct f9_dev *d, char *raw, size_t len)
{
	char	ids[16], grp[24], given[F9_GIVEN + 1];

	(void)snprintf(ids, sizeof(ids), "%04x:%04x", d->vendor, d->device);
	if (d->group < 0)
		(void)strlcpy(grp, "-", sizeof(grp));
	else
		(void)snprintf(grp, sizeof(grp), "%d%s", d->group,
		    d->shared ? " shared" : "");
	/* Cut at its column, a ~ the mark. */
	(void)strlcpy(given, d->given[0] != '\0' ? d->given : "-",
	    sizeof(given));
	if (strlen(d->given) > F9_GIVEN)
		given[F9_GIVEN - 1] = '~';
	(void)snprintf(raw, len, F9_DEV_ROW, PANEL_DRILL, d->addr,
	    f9_kind(d), ids,
	    d->drv[0] != '\0' ? d->drv : "-", grp, given, d->state);
}

int
f9_view_line(const struct f9_view *v, const struct f9_table *t, int rows,
    int part, int i, char *raw, size_t len)
{
	int	j, r;

	raw[0] = '\0';
	if (i < 0 || i >= rows)
		return (-1);
	if ((j = f9_at(v, part, i)) < part)
		return (j);
	if ((r = j - part - 1) < 0)
		(void)snprintf(raw, len, F9_DEV_ROW, ' ', "device", "kind",
		    "ids", "driver", "group", "given to", "state");
	else if (r == 0 && t->n == 0)
		(void)snprintf(raw, len, "  no devices");
	else if (r < t->n)
		f9_row(&t->d[r], raw, len);
	else if (r == t->n && t->more > 0)
		(void)snprintf(raw, len, "  and %d more", t->more);
	return (-1);
}

void
f9_view_more(const struct f9_view *v, const struct f9_table *t, int rows,
    int part, bool *above, bool *below)
{
	*above = v->top > 0;
	*below = v->top + rows < f9_total(t, part);
}

int
f9_view_sel(const struct f9_view *v, const struct f9_table *t, int rows,
    int part)
{
	int	i;

	if (f9_items(t) == 0)
		return (-1);
	i = f9_line_of(t, part, v->sel) - v->top;
	/* Under the header pinned on line 0, or not shown. */
	if (i < (f9_pinned(v, part) ? 1 : 0) || i >= rows)
		return (-1);
	return (i);
}

void
f9_unparen(char *buf, size_t len, const char *s)
{
	size_t	o = 0;
	int	depth = 0;

	for (; *s != '\0' && o + 1 < len; s++) {
		if (*s == '(') {
			if (depth++ == 0 && o > 0 && buf[o - 1] == ' ')
				o--;
		} else if (*s == ')' && depth > 0)
			depth--;
		else if (depth == 0)
			buf[o++] = *s;
	}
	if (len > 0)
		buf[o] = '\0';
}

void
f9_paths(char *buf, size_t len, uint8_t paths)
{
	static const uint8_t	bit[] = { GPU_NCTX, GPU_GFXVM, GPU_VFIO };
	char			w[32];
	size_t			i;

	buf[0] = '\0';
	for (i = 0; i < sizeof(bit) / sizeof(bit[0]); i++)
		if (paths & bit[i]) {
			/* "gfx VM (Venus)" as F9 says it: "gfx VM". */
			f9_unparen(w, sizeof(w), gpu_path_words((size_t)
			    gpu_path_slot(bit[i])));
			(void)snprintf(buf + strlen(buf), len - strlen(buf),
			    "%s%s", buf[0] != '\0' ? ", " : "", w);
		}
	if (buf[0] == '\0')
		(void)strlcpy(buf, "no path", len);
}

void
f9_gpus_line(const struct helper_gpu_status *gs, char *buf, size_t len)
{
	char		w[96];
	uint32_t	i, gave = 0;
	size_t		n;

	for (i = 0; gs != NULL && i < gs->n && i < HELPER_GPUS; i++)
		gave |= gs->g[i].paths;
	f9_paths(w, sizeof(w), (uint8_t)gave);
	if (gs == NULL)
		(void)strlcpy(buf, "not read: no monitor", len);
	else if (gs->box == GPU_BOX_NOT_PID1)
		(void)strlcpy(buf, "not held: not PID 1", len);
	else if (gs->box == GPU_BOX_NO_STUB)
		(void)strlcpy(buf, "not held: no pci-stub", len);
	else if (gs->box == GPU_BOX_SCAN_FAILED)
		(void)strlcpy(buf, "none: PCI not read", len);
	else if (gs->box == GPU_BOX_NO_DISPLAY)
		(void)strlcpy(buf, "none: no display GPU", len);
	else if (gs->box == GPU_BOX_SHARED)
		(void)snprintf(buf, len, "%s, shared, none held", w);
	else
		(void)strlcpy(buf, w, len);
	/* GPUs past the monitor's answer: counted, rows of none. */
	if (gs != NULL && gs->more > 0 && (n = strlen(buf)) < len)
		(void)snprintf(buf + n, len - n, ", and %u more GPUs",
		    gs->more);
}

void
f9_wrap(const char *s, int w, int hang, int k, char *raw, size_t len)
{
	const char	*p = s, *e, *brk;
	int		 n, in = F9_WRAP_INDENT;

	raw[0] = '\0';
	if (w < F9_WRAP_MIN + hang)
		w = F9_WRAP_MIN + hang;
	for (n = 0; *p != '\0' && n < F9_WRAP_MAX; n++, in = hang) {
		for (e = p, brk = NULL; *e != '\0' &&
		    in + (e - p) < w + F9_WRAP_INDENT; e++)
			if (*e == ' ')
				brk = e;
		if (*e == '\0' || *e == ' ' || brk == NULL)
			brk = e;
		if (n == k) {
			(void)snprintf(raw, len, "%*s%.*s", in, "",
			    (int)(brk - p), p);
			/* The last line kept, more past it: a ~ the mark. */
			for (e = brk; *e == ' '; e++)
				;
			if (n == F9_WRAP_MAX - 1 && *e != '\0' &&
			    strlen(raw) > 0)
				raw[strlen(raw) - 1] = '~';
			return;
		}
		for (p = brk; *p == ' '; p++)
			;
	}
}

int
f9_wrap_n(const char *s, int w, int hang)
{
	char	raw[F9_DCOLS];
	int	n;

	for (n = 0; n < F9_WRAP_MAX; n++) {
		f9_wrap(s, w, hang, n, raw, sizeof(raw));
		if (raw[0] == '\0')
			break;
	}
	return (n);
}

int
f9_detail_open(struct f9_detail *d, const struct f9_table *t, int sel)
{
	if (sel < 0 || sel >= t->n)
		return (-1);
	memset(d, 0, sizeof(*d));
	(void)strlcpy(d->addr, t->d[sel].addr, sizeof(d->addr));
	d->vendor = t->d[sel].vendor;
	d->device = t->d[sel].device;
	return (0);
}

int
f9_detail_rec(struct f9_detail *d, const struct helper_gpu_roms *roms,
    int k)
{
	if (roms == NULL || roms->status != HELPER_ROMS_OK || k < 0 ||
	    (uint32_t)k >= roms->n || k >= HELPER_GPU_ROMS)
		return (-1);
	memset(d, 0, sizeof(*d));
	(void)strlcpy(d->addr, roms->r[k].addr, sizeof(d->addr));
	d->vendor = (uint16_t)roms->r[k].vendor;
	d->device = (uint16_t)roms->r[k].device;
	d->kind = roms->r[k].kind;
	d->rec = true;
	return (0);
}

static void	f9_dadd(struct f9_detail *, const char *, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

/*
 * d's next line: its label, then its text printf-style, a ~ where it is
 * cut; none past F9_DLINES.
 */
static void
f9_dadd(struct f9_detail *d, const char *label, const char *fmt, ...)
{
	va_list	ap;
	char	v[F9_DCOLS];
	int	m;

	if (d->n >= F9_DLINES)
		return;
	va_start(ap, fmt);
	m = vsnprintf(v, sizeof(v), fmt, ap);
	va_end(ap);
	if (m < 0)
		return;
	/* f9_wrap indents it: the label from its first cell. */
	if (panel_status_in(d->l[d->n], F9_DCOLS, 0, label, v) >= F9_DCOLS)
		d->l[d->n][F9_DCOLS - 2] = '~';
	d->n++;
}

/* s's parts between "; ", the first under label, the rest under none. */
static void
f9_dsplit(struct f9_detail *d, const char *label, const char *s)
{
	const char	*e;

	for (; *s != '\0'; label = "") {
		e = strstr(s, "; ");
		f9_dadd(d, label, "%.*s", e != NULL ? (int)(e - s) :
		    (int)strlen(s), s);
		if (e == NULL)
			break;
		s = e + 2;
	}
}

/*
 * v's group: its number, shared or not, v's address, then each other
 * row in it, its kind, driver and who has it; "and N more" for those
 * past the line's room.
 */
static void
f9_dgroup(struct f9_detail *d, const struct f9_table *t,
    const struct f9_dev *v)
{
	char	buf[F9_DCOLS], one[F9_DCOLS];
	size_t	n;
	int	i, more = 0;

	if (v->group < 0) {
		f9_dadd(d, "group", "none");
		return;
	}
	(void)snprintf(buf, sizeof(buf), "%d%s: %s", v->group,
	    v->shared ? " shared" : "", v->addr);
	for (i = 0; i < t->n; i++) {
		if (&t->d[i] == v || t->d[i].group != v->group)
			continue;
		(void)snprintf(one, sizeof(one), ", %s %s%s%s%s%s",
		    t->d[i].addr, f9_kind(&t->d[i]),
		    t->d[i].drv[0] != '\0' ? " " : "", t->d[i].drv,
		    t->d[i].given[0] != '\0' ? " " : "", t->d[i].given);
		/* Room kept for ", and NN more" after it. */
		n = strlen(buf);
		if (more > 0 || n + strlen(one) + F9_DMORE >= sizeof(buf))
			more++;
		else
			(void)strlcpy(buf + n, one, sizeof(buf) - n);
	}
	if (more > 0) {
		n = strlen(buf);
		(void)snprintf(buf + n, sizeof(buf) - n, ", and %d more",
		    more);
	}
	f9_dadd(d, "group", "%s", buf);
}

/*
 * h's lines, F9's GPU part had of it: its role, its ATS, its row;
 * for one held or in the table, its paths, each path its row refuses,
 * the gate and its checks, and its cycle.
 */
static void
f9_dgpu(struct f9_detail *d, const struct helper_gpu *h)
{
	const struct gpu_row	*r = gpu_status_row(h), *no;
	const char		*gate = "gate";
	char			 w[160], path[32];
	size_t			 p, k;

	f9_dadd(d, "role", "%s", h->where == GPU_DISPLAY ? "display" :
	    h->held ? "held" : "released");
	f9_dadd(d, "ATS", "%s", h->ats & HELPER_ATS_UNREAD ? "not read" :
	    h->ats & HELPER_ATS_ON ? "on" : h->ats & HELPER_ATS_CAP ?
	    "off" : "none");
	if (r != NULL) {
		f9_unparen(w, sizeof(w), r->gpu);
		f9_dadd(d, "model", "%s", w);
	} else
		f9_dadd(d, "model", "not in table");
	if (r == NULL && !h->held)
		return;
	f9_paths(w, sizeof(w), h->paths);
	f9_dadd(d, "paths", "%s", w);
	/* Each path refused, why; a path not measured is "untested". */
	for (p = 0; p < HELPER_GPU_PATHS; p++) {
		if (h->row[p] == GPU_ROW_NONE || h->row[p] >= gpu_nrows ||
		    gpu_rows[h->row[p]].state == GPU_ALLOWED)
			continue;
		no = &gpu_rows[h->row[p]];
		f9_unparen(path, sizeof(path), gpu_path_words(p));
		f9_unparen(w, sizeof(w), no->why);
		if (no->state == GPU_UNMEASURED ||
		    strcmp(w, "not measured") == 0)
			f9_dadd(d, "refused", "%s: untested", path);
		else
			f9_dadd(d, "refused", "%s: %s, %s", path,
			    gpu_state_words(no->state), w);
	}
	if (h->held && h->first == GPU_GATE_NOT_RUN) {
		f9_dadd(d, gate, "not run");
		gate = "";
	} else if (h->held && h->fails == 0 && h->unproven == 0) {
		f9_dadd(d, gate, "passed");
		gate = "";
	}
	for (k = 0; h->held && k < gpu_nchecks; k++)
		if (h->fails & (1U << gpu_checks[k].code)) {
			f9_dadd(d, gate, "%u: %s", gpu_checks[k].code,
			    gpu_checks[k].words);
			gate = "";
		} else if ((h->unproven & (1U << gpu_checks[k].code)) &&
		    gpu_checks[k].unproven != NULL) {
			f9_dadd(d, gate, "%s", gpu_checks[k].unproven);
			gate = "";
		}
	/* The hand-off's words, a part a line. */
	gpu_hand_status_line(h, w, sizeof(w));
	f9_dsplit(d, "cycle", w);
}

/*
 * Record r's lines: what it is and when, where its ROM came from, how
 * much is watched, its digest, the card's subsystem.
 */
static void
f9_drom(struct f9_detail *d, const struct helper_gpu_rom *r)
{
	char		day[16], sha[2 * sizeof(r->sha) + 1];
	size_t		i;

	f9_day(r->when, day, sizeof(day));
	f9_dadd(d, "record", "%s %s%s", r->kind == HELPER_ROM_KIND_NIC ?
	    "NIC" : "ROM", r->how == GPU_ROM_HOW_INSTALL ?
	    "approved at install " : r->kind == HELPER_ROM_KIND_NIC ?
	    "measured here " : "approved ", day);
	if (r->kind != HELPER_ROM_KIND_NIC)
		f9_dadd(d, "source", "%s", gpu_rom_src_words(r->src));
	if (r->kind != HELPER_ROM_KIND_NIC && r->src != GPU_ROM_SRC_NONE) {
		for (i = 0; i < sizeof(r->sha); i++)
			(void)snprintf(sha + 2 * i, sizeof(sha) - 2 * i,
			    "%02x", r->sha[i]);
		f9_dadd(d, "watched", "%llu of %llu KiB",
		    (unsigned long long)(r->watched / 1024),
		    (unsigned long long)(r->len / 1024));
		f9_dadd(d, "sha256", "%s", sha);
	}
	f9_dadd(d, "subsystem", "%04x:%04x", r->subvendor, r->subdevice);
}

/*
 * v's records in roms, a ROM's and a NIC's: each one's lines; another
 * card's at its address, "other ids"; none, said for a function the
 * monitor lists (h).
 */
static void
f9_drecord(struct f9_detail *d, const struct f9_dev *v,
    const struct helper_gpu *h, const struct helper_gpu_roms *roms)
{
	uint32_t	i;
	bool		any = false;

	if (roms == NULL || roms->status != HELPER_ROMS_OK) {
		if (h != NULL)
			f9_dadd(d, "record", "%s", roms == NULL ? "not read" :
			    roms->status == HELPER_ROMS_NO_WORLD ?
			    "none: no world open" :
			    "not read: /swmdata/gpu");
		return;
	}
	for (i = 0; i < roms->n && i < HELPER_GPU_ROMS; i++)
		if (strcmp(roms->r[i].addr, v->addr) == 0 &&
		    roms->r[i].vendor == v->vendor &&
		    roms->r[i].device == v->device) {
			f9_drom(d, &roms->r[i]);
			any = true;
		}
	if (any)
		return;
	for (i = 0; i < roms->n && i < HELPER_GPU_ROMS; i++)
		if (strcmp(roms->r[i].addr, v->addr) == 0) {
			f9_dadd(d, "record", "other ids %04x:%04x",
			    roms->r[i].vendor, roms->r[i].device);
			return;
		}
	if (h != NULL)
		f9_dadd(d, "record", "none");
}

void
f9_usb_read(struct f9_usbs *u, const char *sysroot, const char *addr,
    const struct helper_gpu_status *gs)
{
	const struct helper_gpu	*h = f9_status(gs, addr);
	char			 port[F9_USBS][SYS_USB_PORT], dev[PATH_MAX];
	char			 v[4];
	size_t			 n;
	int			 i;

	memset(u, 0, sizeof(*u));
	u->unread = true;
	if (h == NULL || h->where != GPU_USB || f9_devvm_row(h))
		return;
	u->unread = sys_usb_under(sysroot, addr, port, F9_USBS, &n) != 0;
	u->n = n < F9_USBS ? (int)n : F9_USBS;
	u->more = (int)n - u->n;
	for (i = 0; i < u->n; i++) {
		(void)strlcpy(u->u[i].port, port[i], sizeof(u->u[i].port));
		f7_classes(sysroot, port[i], u->u[i].what,
		    sizeof(u->u[i].what), u->u[i].seen);
		(void)snprintf(dev, sizeof(dev), "%s/bus/usb/devices/%s",
		    sysroot, port[i]);
		u->u[i].in = sys_line(dev, "authorized", v, sizeof(v)) == 0 &&
		    strcmp(v, "1") == 0;
	}
}

/*
 * What the dom0 does with a device on a controller it keeps, by its classes:
 * a radio or a network adapter needs dev.vm; a class the dom0's kernel has
 * no driver for (a camera, audio, a printer, a smart card) has none, a
 * headset's buttons beside its audio too; a keyboard or mouse it let in is
 * its own; one not let in, a disk or a hub too, waits for F7.  NULL for a
 * disk or a hub let in, and for classes unread or the vendor's own: nothing
 * known to say.
 */
static const char *
f9_usb_rule(const unsigned char seen[F7_SEEN], bool in)
{
	static const uint8_t	none[] = { 0x01, 0x06, 0x07, 0x0b, 0x0d,
				    0x0e, 0x0f, 0x10, 0x13 };
	size_t			i;

	if (F7_HAS(seen, 0xe0) || F7_HAS(seen, 0x02) || F7_HAS(seen, 0x0a))
		return ("needs a second USB controller");
	for (i = 0; i < sizeof(none); i++)
		if (F7_HAS(seen, none[i]))
			return ("no driver in dom0");
	if (F7_HAS(seen, 0x03))
		return (in ? "must be in dom0" : "waits for F7");
	if (F7_HAS(seen, 0x08) || F7_HAS(seen, 0x09))
		return (in ? NULL : "waits for F7");
	return (NULL);
}

/*
 * An xHCI's lines (h): why it is not dev.vm's; on a controller the dom0
 * keeps, each device on it in usb, its classes and its rule.  dev.vm's
 * says so in "given to".
 */
static void
f9_dusb(struct f9_detail *d, const struct helper_gpu *h,
    const struct f9_usbs *usb)
{
	const char	*w = gpu_usb_words(h->usb), *rule;
	int		 i;

	if (f9_devvm_row(h))
		return;
	f9_dadd(d, h->usb <= HELPER_USB_OFF ? "dev.vm" : "not in dev.vm",
	    "%s", w != NULL ? w : "-");
	if (usb == NULL || (usb->unread && usb->n == 0)) {
		f9_dadd(d, "devices", "not read");
		return;
	}
	if (usb->n == 0)
		f9_dadd(d, "devices", "none");
	for (i = 0; i < usb->n; i++) {
		rule = f9_usb_rule(usb->u[i].seen, usb->u[i].in);
		f9_dadd(d, i == 0 ? "devices" : "", "%s  %s%s%s",
		    usb->u[i].port, usb->u[i].what, rule != NULL ? "  " : "",
		    rule != NULL ? rule : "");
	}
	if (usb->more > 0)
		f9_dadd(d, "", "and %d more", usb->more);
	if (usb->unread)
		f9_dadd(d, "", "and others not read");
}

/*
 * dev.vm's uplink's lines: off, and the adapter a consent would name;
 * on, its port the switch's; or waits, and why.  Ids only: a device's
 * strings are dev.vm's to make up.
 */
static void
f9_duplink(struct f9_detail *d, const struct f9_uplink *up)
{
	if (up == NULL || !up->read) {
		f9_dadd(d, "uplink", "not read");
		return;
	}
	if (!up->m.consent) {
		f9_dadd(d, "uplink", "off");
		if (up->let_in == 1)
			f9_dadd(d, "adapter", "%s:%s",
			    up->one.attr[BUS_DEV_VENDOR],
			    up->one.attr[BUS_DEV_PRODUCT]);
		else if (up->let_in == 0)
			f9_dadd(d, "adapter", "not let in");
		else
			f9_dadd(d, "adapter", "%zu devices let in",
			    up->let_in);
		return;
	}
	if (up->m.open)
		f9_dadd(d, "uplink", "on");
	else
		f9_dadd(d, "uplink", "waits: %s", up->let_in == 0 ?
		    "adapter not let in" : "other devices let in");
	f9_dadd(d, "adapter", "%s:%s", up->m.dev.attr[BUS_DEV_VENDOR],
	    up->m.dev.attr[BUS_DEV_PRODUCT]);
}

/* A digest in hex, whole. */
static void
f9_hex(const uint8_t *b, size_t n, char *buf, size_t len)
{
	size_t	i;

	buf[0] = '\0';
	for (i = 0; i < n && 2 * i + 2 < len; i++)
		(void)snprintf(buf + 2 * i, len - 2 * i, "%02x", b[i]);
}

/*
 * A record's detail (d->rec): its record in roms by address, ids and
 * kind, each field; its state and the device it binds, t's row at its
 * address with its ids, or "not in box".
 */
static void
f9_drec(struct f9_detail *d, const struct f9_table *t,
    const struct helper_gpu_roms *roms)
{
	const struct helper_gpu_rom	*r = NULL;
	const struct f9_dev		*v;
	char				 day[16], sha[2 * sizeof(r->sha) + 1];
	uint32_t			 k;

	for (k = 0; roms != NULL && roms->status == HELPER_ROMS_OK &&
	    k < roms->n && k < HELPER_GPU_ROMS && r == NULL; k++)
		if (strcmp(roms->r[k].addr, d->addr) == 0 &&
		    roms->r[k].vendor == d->vendor &&
		    roms->r[k].device == d->device &&
		    roms->r[k].kind == d->kind)
			r = &roms->r[k];
	if (r == NULL) {
		f9_dadd(d, "record", "%s gone", d->addr);
		return;
	}
	v = f9_rec_dev(t, r);
	f9_dadd(d, "record", "%s  %s  %04x:%04x", r->addr,
	    r->kind == HELPER_ROM_KIND_NIC ? "NIC" : "ROM", r->vendor,
	    r->device);
	f9_dadd(d, "subsystem", "%04x:%04x", r->subvendor, r->subdevice);
	f9_day(r->when, day, sizeof(day));
	f9_dadd(d, "approved", "%s %s", r->how == GPU_ROM_HOW_INSTALL ?
	    "at install" : r->kind == HELPER_ROM_KIND_NIC ? "measured here" :
	    "here", day);
	f9_hex(r->sha, sizeof(r->sha), sha, sizeof(sha));
	if (r->kind == HELPER_ROM_KIND_NIC)
		f9_dadd(d, "kernel", "net VM sha256 %s", sha);
	else {
		f9_dadd(d, "source", "%s", gpu_rom_src_words(r->src));
		f9_dadd(d, "watched", "%llu of %llu KiB",
		    (unsigned long long)(r->watched / 1024),
		    (unsigned long long)(r->len / 1024));
		f9_dadd(d, "sha256", "%s", r->src != GPU_ROM_SRC_NONE ? sha :
		    "-");
	}
	if (v == NULL) {
		f9_dadd(d, "device", "not in box");
		f9_dadd(d, "state", "not in box");
		return;
	}
	f9_dadd(d, "device", "%s  %s  %04x:%04x  %s", v->addr, f9_kind(v),
	    v->vendor, v->device, v->drv[0] != '\0' ? v->drv : "no driver");
	f9_dadd(d, "state", "%s", v->state);
}

/* Whether gs has the display GPU: else each GPU's detail has the hangs. */
static bool
f9_has_display(const struct helper_gpu_status *gs)
{
	uint32_t	i;

	for (i = 0; gs != NULL && i < gs->n && i < HELPER_GPUS; i++)
		if (gs->g[i].where == GPU_DISPLAY)
			return (true);
	return (false);
}

/* Whether act asks the screen's password: a ROM's, the uplink's consent. */
static bool
f9_pass_act(int act)
{
	return (act == F9_ACT_ROM || act == F9_ACT_UPLINK);
}

/* d's question gone, the password typed for it wiped. */
static void
f9_unask(struct f9_detail *d)
{
	d->ask = false;
	ans_pass_clear(&d->pw);
}

void
f9_detail_fill(struct f9_detail *d, const struct f9_table *t,
    const struct helper_gpu_status *gs, const struct helper_gpu_roms *roms,
    const struct f9_usbs *usb, const struct f9_uplink *up,
    const char *preempt, const char *answer)
{
	const struct f9_dev	*v = NULL;
	const struct helper_gpu	*h;
	char			 hw[160];
	int			 i;

	d->n = 0;
	d->act = F9_ACT_NONE;
	if (d->rec) {
		f9_drec(d, t, roms);
		f9_unask(d);
		return;
	}
	/* Its row: a function by address. */
	for (i = 0; i < t->n && v == NULL; i++)
		if (strcmp(t->d[i].addr, d->addr) == 0)
			v = &t->d[i];
	if (v == NULL) {
		f9_dadd(d, "device", "%s gone", d->addr);
		f9_unask(d);
		return;
	}
	d->vendor = v->vendor;
	d->device = v->device;
	h = f9_status(gs, v->addr);
	d->act = f9_act_of(h, v, up);
	memset(&d->up_dev, 0, sizeof(d->up_dev));
	if (d->act == F9_ACT_UPLINK)
		d->up_dev = up->one;
	/*
	 * A question of a card no longer asked so, or not this one, goes; of
	 * the uplink, of another adapter than the one asked about.
	 */
	if (!f9_detail_confirm(d))
		f9_unask(d);
	if (d->act == F9_ACT_ROM)
		f9_dadd(d, "waits", "ROM approval");
	else if (d->act == F9_ACT_NIC)
		f9_dadd(d, "waits", "NIC approval");
	f9_dadd(d, "device", "%s  %s  %04x:%04x  %s", v->addr,
	    f9_kind(v), v->vendor, v->device,
	    v->drv[0] != '\0' ? v->drv : "no driver");
	if (answer != NULL && answer[0] != '\0')
		f9_dadd(d, "answer", "%s", answer);
	f9_dgroup(d, t, v);
	f9_dadd(d, "given to", "%s", v->given[0] != '\0' ? v->given : "-");
	if (h == NULL || h->cls == GPU_CLASS_NETWORK)
		f9_dadd(d, "state", "%s", v->state);
	if (v->meas_w[0] != '\0')
		f9_dadd(d, "measure", "%s", v->meas_w);
	if (h != NULL && h->where == GPU_USB)
		f9_dusb(d, h, usb);
	if (f9_devvm_row(h))
		f9_duplink(d, up);
	if (h != NULL)
		f9_dgpu(d, h);
	f9_drecord(d, v, h, roms);
	if (h == NULL || (h->where != GPU_DISPLAY &&
	    (f9_has_display(gs) || h->cls == GPU_CLASS_NETWORK)))
		return;
	if (h->where == GPU_DISPLAY && preempt != NULL && preempt[0] != '\0')
		f9_dadd(d, "preempt", "%s", preempt);
	for (i = 0; gpu_hang_line(&gs->hangs, i, hw, sizeof(hw)); i++)
		f9_dadd(d, i == 0 ? "hangs" : "", "%s", hw);
}

int
f9_detail_lines(const struct f9_detail *d, int w)
{
	int	i, n = 0;

	for (i = 0; i < d->n; i++)
		n += f9_wrap_n(d->l[i], w - 2, F9_DHANG);
	return (n);
}

/* d's first line shown in rows at w: its top, kept in its lines. */
static int
f9_dtop(const struct f9_detail *d, int w, int rows)
{
	int	max = f9_detail_lines(d, w) - rows;

	if (max < 0)
		max = 0;
	return (d->top < 0 ? 0 : d->top > max ? max : d->top);
}

void
f9_detail_line(const struct f9_detail *d, int w, int rows, int i, char *raw,
    size_t len)
{
	int	k, n;

	raw[0] = '\0';
	if (i < 0 || i >= rows)
		return;
	i += f9_dtop(d, w, rows);
	for (k = 0; k < d->n; k++, i -= n)
		if (i < (n = f9_wrap_n(d->l[k], w - 2, F9_DHANG))) {
			f9_wrap(d->l[k], w - 2, F9_DHANG, i, raw, len);
			return;
		}
}

int
f9_detail_key(struct f9_detail *d, int w, int rows, int key)
{
	int	was = f9_dtop(d, w, rows), page = rows > 1 ? rows - 1 : 1;

	d->top = was;
	if (key == F9_UP)
		d->top--;
	else if (key == F9_DOWN)
		d->top++;
	else if (key == F9_PGUP)
		d->top -= page;
	else if (key == F9_PGDN)
		d->top += page;
	d->top = f9_dtop(d, w, rows);
	return (d->top != was);
}

void
f9_detail_more(const struct f9_detail *d, int w, int rows, bool *above,
    bool *below)
{
	int	top = f9_dtop(d, w, rows);

	*above = top > 0;
	*below = top + rows < f9_detail_lines(d, w);
}

int
f9_detail_press(struct f9_detail *d, int key, const char *utf8,
    size_t utf8_len, bool real, int w, int rows)
{
	/* A password's act: its box takes every key. */
	if (d->ask && f9_pass_act(d->ask_act)) {
		if (!real) {
			f9_unask(d);
			return (F9_DK_REFUSED);
		}
		switch (ans_pass_key(&d->pw, key == F9_ENTER ? ANS_PASS_ENTER :
		    key == F9_BACK ? ANS_PASS_BACK : ANS_PASS_CHAR, utf8,
		    utf8_len)) {
		case ANS_PASS_DONE:
			d->ask = false;	/* the password F9 sends next */
			return (F9_DK_APPROVE);
		case ANS_PASS_EMPTY:
			f9_unask(d);
			return (F9_DK_NO);
		case ANS_PASS_DRAW:
			return (F9_DK_DRAW);
		default:
			return (F9_DK_NONE);
		}
	}
	if (d->ask) {
		d->ask = false;
		return (key == F9_YES && real ? F9_DK_APPROVE : F9_DK_NO);
	}
	if (key == F9_ENTER && !real)
		return (F9_DK_REFUSED);
	if (key == F9_ENTER && d->act != F9_ACT_NONE) {
		d->ask = true;
		d->ask_act = d->act;
		d->ask_vendor = d->vendor;
		d->ask_device = d->device;
		d->ask_dev = d->up_dev;
		ans_pass_clear(&d->pw);
		return (F9_DK_DRAW);
	}
	if (key >= F9_UP && key <= F9_PGDN &&
	    f9_detail_key(d, w, rows, key))
		return (F9_DK_DRAW);
	return (F9_DK_NONE);
}

bool
f9_detail_confirm(const struct f9_detail *d)
{
	return (d->act != F9_ACT_NONE && d->act == d->ask_act &&
	    d->vendor == d->ask_vendor &&
	    d->device == d->ask_device &&
	    memcmp(&d->up_dev, &d->ask_dev, sizeof(d->ask_dev)) == 0);
}

static const struct panel_key	f9_list_key[] = {
	{ "Enter", "open", "open selected device or record", PANEL_S_ROWS },
	{ "m", "measure", "measure selected network card, asks first",
	    PANEL_S_ROWS | F9_S_MEASURE },
	{ "d", "delete", "delete selected ROM or NIC record, asks first",
	    PANEL_S_ROWS | F9_S_RECORD },
};
static const struct panel_key	f9_open_key[] = {
	{ "Enter", "approve", "approve this card's ROM or NIC, asks first",
	    F9_S_APPROVE },
	{ "Enter", "measure", "measure this network card, asks first",
	    F9_S_MEASURE },
	{ "Enter", "uplink on", "use dev.vm's adapter as the uplink, asks "
	    "first", F9_S_UPLINK },
	{ "Enter", "uplink off", "stop the uplink through dev.vm, asks first",
	    F9_S_UPLINK_OFF },
};
static const char *const	f9_note[] = {
	"lazy: the IOMMU frees a mapping late; a device can reach memory just",
	"freed, for a short time.",
	"not isolated: the IOMMU does not translate; each device in the group",
	"reaches all memory.",
};

const struct panel_keys	f9_keys_list = { f9_list_key, 3, f9_note, 4,
			    PANEL_S_ROWS | PANEL_S_SCROLLS };
const struct panel_keys	f9_keys_open = { f9_open_key, 4, f9_note, 4,
			    PANEL_S_BACK | PANEL_S_SCROLLS };

/* A card's word in a question, by its class: GPU, network card, card. */
static const char *
f9_card(const struct f9_table *t, const char *addr)
{
	int	i;

	for (i = 0; i < t->n; i++)
		if (strcmp(t->d[i].addr, addr) == 0)
			return (t->d[i].cls >> 16 == GPU_CLASS_DISPLAY ? "GPU" :
			    t->d[i].cls >> 16 == GPU_CLASS_NETWORK ?
			    "network card" : "card");
	return ("card");
}

/* p's line k of its body, printf-style. */
static void	f9_pop_line(struct f9_pop *, int, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

static void
f9_pop_line(struct f9_pop *p, int k, const char *fmt, ...)
{
	va_list	ap;

	if (k < 0 || k >= F9_POP_BODY)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(p->body[k], sizeof(p->body[k]), fmt, ap);
	va_end(ap);
	p->p.body[k] = p->body[k];
}

/*
 * Each act's confirm word, its popup's key and its name, the popup's
 * label, and its detail's key state.
 */
static const struct {
	const char	*confirm;
	const char	*key;
	const char	*name;
	int		 state;
} f9_acts[] = {
	[F9_ACT_NONE] =		{ "APPROVE", "y", "approve", 0 },
	[F9_ACT_ROM] =		{ "APPROVE", "Enter", "approve", F9_S_APPROVE },
	[F9_ACT_MEASURE] =	{ "MEASURE", "y", "measure", F9_S_MEASURE },
	[F9_ACT_NIC] =		{ "APPROVE", "y", "approve", F9_S_APPROVE },
	[F9_ACT_UPLINK] =	{ "UPLINK", "Enter", "uplink on", F9_S_UPLINK },
	[F9_ACT_UPLINK_OFF] =	{ "UPLINK", "y", "uplink off",
	    F9_S_UPLINK_OFF },
};

static int
f9_act_ix(int act)
{
	return (act > 0 && (size_t)act < sizeof(f9_acts) / sizeof(f9_acts[0]) ?
	    act : F9_ACT_NONE);
}

const char *
f9_act_confirm(int act)
{
	return (f9_acts[f9_act_ix(act)].confirm);
}

const char *
f9_act_name(int act)
{
	return (f9_acts[f9_act_ix(act)].name);
}

/* p empty, its question ask's words, its key and label. */
static void
f9_pop_start(struct f9_pop *p, const char *key, const char *label)
{
	memset(p, 0, sizeof(*p));
	p->p.ask = p->ask;
	p->p.key = key;
	p->p.label = label;
}

/* p's field: the world's password as typed in d; the monitor checks it. */
static void
f9_pop_pass(struct f9_pop *p, const struct f9_detail *d)
{
	char	line[ANS_PASS_LINE];

	ans_pass_line(&d->pw, line, sizeof(line));
	(void)snprintf(p->field, sizeof(p->field), "World password:%s",
	    line + strlen("Password:"));
	p->p.field = p->field;
}

void
f9_pop_ask(struct f9_pop *p, const struct f9_detail *d,
    const struct f9_table *t, const struct helper_gpu_status *gs)
{
	const struct helper_gpu	*h = f9_status(gs, d->addr);
	const char		*card = f9_card(t, d->addr);
	uint32_t		 ends = 0;
	int			 i, k = 0;

	for (i = 0; i < t->n; i++)
		if (strcmp(t->d[i].addr, d->addr) == 0)
			ends = t->d[i].ends;
	f9_pop_start(p, f9_acts[f9_act_ix(d->ask_act)].key,
	    f9_act_name(d->ask_act));
	if (d->ask_act == F9_ACT_ROM) {
		(void)snprintf(p->ask, sizeof(p->ask), "Trust the ROM of %s "
		    "%s?", card, d->addr);
		if (h != NULL && h->rom_src != GPU_ROM_SRC_NONE)
			f9_pop_line(p, k++, "ROM record: %u KiB, from %s",
			    h->rom_kib, gpu_rom_src_words(h->rom_src));
		f9_pop_pass(p, d);
	} else if (d->ask_act == F9_ACT_UPLINK) {
		(void)snprintf(p->ask, sizeof(p->ask), "Use adapter %s:%s in "
		    "dev.vm as the uplink?", d->ask_dev.attr[BUS_DEV_VENDOR],
		    d->ask_dev.attr[BUS_DEV_PRODUCT]);
		f9_pop_line(p, k++, "dev.vm: hostile");
		f9_pop_line(p, k++, "Traffic: all seen by dev.vm");
		f9_pop_line(p, k++, "Paused: while another device is let in");
		f9_pop_line(p, k++, "Kept: through reboots");
		f9_pop_pass(p, d);
	} else if (d->ask_act == F9_ACT_UPLINK_OFF) {
		(void)snprintf(p->ask, sizeof(p->ask), "Stop the uplink "
		    "through dev.vm?");
	} else if (d->ask_act == F9_ACT_MEASURE) {
		(void)snprintf(p->ask, sizeof(p->ask), "Measure %s %s?", card,
		    d->addr);
		f9_pop_line(p, k++, "Time: up to %d s",
		    MON_NICM_DEADLINE_MS / 1000);
		f9_pop_line(p, k++, "Sleep: blocked until done");
	} else {
		(void)snprintf(p->ask, sizeof(p->ask), "Approve %s %s?", card,
		    d->addr);
		f9_pop_line(p, k++, "Net VM: restarts");
		if (ends > 0)
			f9_pop_line(p, k++, "Stops: %u session%s", ends,
			    ends == 1 ? "" : "s");
	}
}

void
f9_pop_delete(struct f9_pop *p, const struct helper_gpu_rom *r)
{
	f9_pop_start(p, "y", "delete");
	if (r->kind == HELPER_ROM_KIND_NIC) {
		(void)snprintf(p->ask, sizeof(p->ask), "Delete the NIC record "
		    "of %s?", r->addr);
		f9_pop_line(p, 0, "Net VM: restarts");
	} else
		(void)snprintf(p->ask, sizeof(p->ask), "Delete the ROM record "
		    "of %s?", r->addr);
}

int
f9_view_state(const struct f9_view *v, const struct f9_table *t, int rows,
    int part)
{
	bool	above, below;
	int	dev = f9_view_dev(v, t), rec = f9_view_rec(v, t);

	f9_view_more(v, t, rows, part, &above, &below);
	return ((rec >= 0 || dev >= 0 ? PANEL_S_ROWS : 0) |
	    (above || below ? PANEL_S_SCROLLS : 0) |
	    (dev >= 0 && t->d[dev].meas == F9_MEAS_CAN ? F9_S_MEASURE : 0) |
	    (rec >= 0 ? F9_S_RECORD : 0));
}

int
f9_detail_state(const struct f9_detail *d, int w, int rows)
{
	return (PANEL_S_BACK | (f9_detail_lines(d, w) > rows ?
	    PANEL_S_SCROLLS : 0) | f9_acts[f9_act_ix(d->act)].state);
}

void
f9_cpu_line(char *raw, size_t len, const char *virt)
{
	(void)panel_status(raw, len, "cpu", virt[0] != '\0' ? virt :
	    "none or off in firmware");
}

void
f9_iommu_line(char *raw, size_t len, const char *kind, int units)
{
	char	v[64];

	if (kind[0] == '\0')
		(void)strlcpy(v, "none: devices reach all memory", sizeof(v));
	else
		(void)snprintf(v, sizeof(v), "%s, %d unit%s", kind, units,
		    units == 1 ? "" : "s");
	(void)panel_status(raw, len, "iommu", v);
}

void
f9_groups_line(char *raw, size_t len, int n, const int types[F9_GTYPES])
{
	/* Strict DMA not said: the others, each a word. */
	static const char	*type[F9_GTYPES] = { NULL, "lazy",
				    "not isolated", "blocked", "unknown" };
	size_t			 at;
	char			 v[16];
	int			 k;

	(void)snprintf(v, sizeof(v), "%d", n);
	(void)panel_status(raw, len, "groups", v);
	for (k = 1; k < F9_GTYPES; k++)
		if (types[k] > 0 && (at = strlen(raw)) < len)
			(void)snprintf(raw + at, len - at, ", %d %s", types[k],
			    type[k]);
}

void
f9_unit_line(char *raw, size_t len, const char *name, bool amd,
    uint64_t cap, uint64_t ecap)
{
	if (name == NULL)
		(void)snprintf(raw, len, "  %-8s %-10s %-13s %-13s %-9s %s",
		    "unit", "irq remap", "queued inval", "pass-through",
		    "scalable", "posted irq");
	else if (amd)
		(void)snprintf(raw, len, "  %-8.8s", name);
	else
		/* VT-d: ecap QI 1, IR 3, PT 6, SMTS 43; cap PI 59. */
		(void)snprintf(raw, len, "  %-8.8s %-10s %-13s %-13s %-9s %s",
		    name, ecap >> 3 & 1 ? "yes" : "no",
		    ecap >> 1 & 1 ? "yes" : "no",
		    ecap >> 6 & 1 ? "yes" : "no",
		    ecap >> 43 & 1 ? "yes" : "no",
		    cap >> 59 & 1 ? "yes" : "no");
}

void
f9_me_note(char *note, size_t len, bool read, const char *what,
    const char *ver)
{
	bool	psp = what != NULL && strcmp(what, "AMD PSP") == 0;

	if (!read)
		(void)snprintf(note, len, "NOTE: Intel ME, AMD PSP: not read, "
		    "no monitor to ask");
	else if (what == NULL)
		(void)snprintf(note, len, "NOTE: no Intel ME or AMD PSP "
		    "answered");
	else
		(void)snprintf(note, len, "NOTE: %s is ON, firmware %.20s: %s "
		    "own computer in the %s, under the OS and the IOMMU. It "
		    "reads all memory, and you cannot turn it off.%s",
		    what, ver, psp ? "AMD's" : "Intel's", psp ? "CPU" :
		    "chipset", psp ? "" : " The US government can.");
}

/* A device's name, from its row: the words before the row's first ",". */
static void
f9_dev_name(const struct helper_gpu *h, char *buf, size_t len)
{
	const struct gpu_row	*r = gpu_status_row(h);
	char			 w[128];

	if (r != NULL) {
		f9_unparen(w, sizeof(w), r->gpu);
		(void)snprintf(buf, len, "%.*s", (int)strcspn(w, ","), w);
	} else
		(void)strlcpy(buf, h->cls == GPU_CLASS_NETWORK ?
		    "network card" : "GPU", len);
}

void
f9_appr_line(char *raw, size_t len, const struct f9_table *t,
    const struct helper_gpu_status *gs, const char *tag, const char *answer)
{
	const char	*at = NULL;
	char		 name[64], w[96];
	char		 v[192];
	int		 i, k;

	if ((k = gpu_approve_wait(gs, w, sizeof(w))) >= 0) {
		f9_dev_name(&gs->g[k], name, sizeof(name));
		at = gs->g[k].addr;
	}
	for (i = 0; at == NULL && i < t->n; i++)
		if (t->d[i].meas == F9_MEAS_OK) {
			(void)strlcpy(name, "network card", sizeof(name));
			at = t->d[i].addr;
		}
	/* The answer, and the next that waits: none hidden. */
	if (answer[0] != '\0' && at != NULL) {
		(void)snprintf(v, sizeof(v), "%s    APPROVE  %s %s", answer,
		    name, at);
		(void)panel_status(raw, len, tag, v);
	} else if (answer[0] != '\0')
		(void)panel_status(raw, len, tag, answer);
	else if (at != NULL) {
		(void)snprintf(v, sizeof(v), "%s %s", name, at);
		(void)panel_status(raw, len, "APPROVE", v);
	} else
		(void)panel_status(raw, len, "APPROVE", "nothing waits");
}

int
f9_ask_key(struct f9_detail *d, enum panel_answer a, const char *utf8,
    size_t len, bool may, int w, int rows)
{
	/* Esc on the password box: closed, nothing sent. */
	if (a == PANEL_CANCEL && f9_pass_act(d->ask_act)) {
		f9_unask(d);
		return (F9_DK_NO);
	}
	return (f9_detail_press(d, a == PANEL_ERASE ? F9_BACK :
	    a == PANEL_TYPED || a == PANEL_CANCEL ? F9_OTHER :
	    f9_pass_act(d->ask_act) ? F9_ENTER : F9_YES, utf8, len, may, w,
	    rows));
}
