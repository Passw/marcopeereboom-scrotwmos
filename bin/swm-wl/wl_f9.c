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
 * wl_f9.c -- F9's device table (wl_panel.c): a row a PCI
 * function, its kind, ids, driver, group, who has it and its state; the
 * GPU part above it and the table share F9's scrolled lines.
 */

#include "bin/swm-wl/wl_f9.h"
#include "lib/libsession/session.h"	/* NET_TRUNK_NAME */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define F9_BRIDGE	0x06	/* a bridge's base class: counted, no row */
#define F9_DEV_ROW	"%c %-12.12s  %-11.11s  %-9.9s  %-13.13s  %-10.10s  " \
			"%-12s  %s"

static int
f9_addrcmp(const void *a, const void *b)
{
	return (strcmp(((const struct f9_dev *)a)->addr,
	    ((const struct f9_dev *)b)->addr));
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
 * d's state: a network function's (dev_net_state's words); a GPU's
 * label (gpu_hand_label); any other's, by its driver.
 */
static void
f9_state(struct f9_dev *d, const struct helper_gpu *h)
{
	const char	*w;

	if (h != NULL && h->cls == GPU_CLASS_NETWORK) {
		w = gpu_net_words(h->net);
		(void)strlcpy(d->state, w != NULL ? w : "-", sizeof(d->state));
	} else if (h != NULL)
		gpu_hand_label(h, d->state, sizeof(d->state));
	else
		(void)strlcpy(d->state, d->given[0] != '\0' &&
		    strcmp(d->given, "dom0") != 0 ? "in use" :
		    d->drv[0] == '\0' ? "no driver" : f9_holds(d->drv) ?
		    "held" : "in use", sizeof(d->state));
}

void
f9_table_fill(struct f9_table *t, const struct gpu_fn *fn, size_t nfn,
    const struct helper_gpu_status *gs)
{
	const struct helper_gpu	*h;
	struct f9_dev		*all, *d;
	size_t			 fi;
	uint32_t		 k;
	int			 i, j, m, n = 0;

	memset(t, 0, sizeof(*t));
	if ((all = calloc(nfn > 0 ? nfn : 1, sizeof(*all))) == NULL)
		return;
	for (fi = 0; fi < nfn; fi++) {
		if (fn[fi].cls >> 16 == F9_BRIDGE) {
			t->bridges++;
			continue;
		}
		d = &all[n++];
		(void)strlcpy(d->addr, fn[fi].addr, sizeof(d->addr));
		d->vendor = (uint16_t)fn[fi].vendor;
		d->device = (uint16_t)fn[fi].device;
		d->cls = fn[fi].cls;
		d->group = fn[fi].group;
		(void)strlcpy(d->drv, fn[fi].drv, sizeof(d->drv));
		if (d->drv[0] != '\0' && !f9_holds(d->drv))
			(void)strlcpy(d->given, "dom0", sizeof(d->given));
	}
	qsort(all, (size_t)n, sizeof(all[0]), f9_addrcmp);
	/* Shared: another row in its group; the IOMMU keeps neither apart. */
	for (i = 0; i < n; i++) {
		for (j = m = 0; j < n; j++)
			if (all[j].group == all[i].group)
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
			    "net VM" : h->user);
	}
	for (i = 0; i < n; i++)
		f9_state(&all[i], f9_status(gs, all[i].addr));
	/* Cut after it all: the first F9_DEVS by address, the rest counted. */
	t->n = n < F9_DEVS ? n : F9_DEVS;
	t->more = n - t->n;
	memcpy(t->d, all, (size_t)t->n * sizeof(all[0]));
	free(all);
}

/* Whether the table has its last line: bridges, or rows past F9_DEVS. */
static bool
f9_tail(const struct f9_table *t)
{
	return (t->more > 0 || t->bridges > 0);
}

int
f9_table_lines(const struct f9_table *t, int rows, int part)
{
	int	need = 1 + (t->n > 0 ? t->n : 1) + f9_tail(t);
	int	room = rows - part, half = (rows + 1) / 2, n;

	if (rows <= 0)
		return (0);
	n = need <= room ? need : room > half ? room : half;
	if (n > need)
		n = need;
	return (n > rows ? rows : n);
}

/* The table's rows shown in its tl lines: less the header and the last. */
static int
f9_body(const struct f9_table *t, int tl)
{
	int	b = tl - 1 - (f9_tail(t) && tl >= 3);

	return (b > 0 ? b : 0);
}

void
f9_view_fix(struct f9_view *v, const struct f9_table *t, int rows, int part)
{
	int	tl = f9_table_lines(t, rows, part), b = f9_body(t, tl), max;

	if (v->sel > t->n - 1)
		v->sel = t->n - 1;
	if (v->sel < 0)
		v->sel = 0;
	if (b > 0 && v->sel < v->btop)
		v->btop = v->sel;
	if (b > 0 && v->sel >= v->btop + b)
		v->btop = v->sel - b + 1;
	if (v->btop > (max = t->n - b > 0 ? t->n - b : 0))
		v->btop = max;
	if (v->btop < 0)
		v->btop = 0;
	if (v->top > (max = part - (rows - tl) > 0 ? part - (rows - tl) : 0))
		v->top = max;
	if (v->top < 0)
		v->top = 0;
}

int
f9_view_key(struct f9_view *v, const struct f9_table *t, int rows,
    int part, int key)
{
	struct f9_view	was = *v;
	int		page = rows - f9_table_lines(t, rows, part) - 1;

	if (page < 1)
		page = 1;
	if (key == F9_UP)
		v->sel--;
	else if (key == F9_DOWN)
		v->sel++;
	else if (key == F9_PGUP)
		v->top -= page;
	else if (key == F9_PGDN)
		v->top += page;
	f9_view_fix(v, t, rows, part);
	return (memcmp(&was, v, sizeof(was)) != 0);
}

/* d's row, sel marked with '>'. */
static void
f9_row(const struct f9_dev *d, bool sel, char *raw, size_t len)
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
	(void)snprintf(raw, len, F9_DEV_ROW, sel ? '>' : ' ', d->addr,
	    d->wifi ? "wifi" : gpu_kind(d->cls), ids,
	    d->drv[0] != '\0' ? d->drv : "-", grp, given, d->state);
}

int
f9_view_line(const struct f9_view *v, const struct f9_table *t, int rows,
    int part, int i, char *raw, size_t len)
{
	int	tl = f9_table_lines(t, rows, part), b = f9_body(t, tl), j, r;

	raw[0] = '\0';
	if (i < rows - tl)
		return (v->top + i < part ? v->top + i : -1);
	j = i - (rows - tl);
	if (j == 0)
		(void)snprintf(raw, len, F9_DEV_ROW, ' ', "device", "kind",
		    "ids", "driver", "group", "given to", "state");
	else if (j == 1 && t->n == 0)
		(void)snprintf(raw, len, "  no devices");
	else if (j <= b && (r = v->btop + j - 1) < t->n)
		f9_row(&t->d[r], r == v->sel, raw, len);
	else if (j == b + 1 && f9_tail(t) && tl >= 3) {
		if (t->more > 0 && t->bridges > 0)
			(void)snprintf(raw, len, "  and %d more, %d bridge%s",
			    t->more, t->bridges, t->bridges == 1 ? "" : "s");
		else if (t->more > 0)
			(void)snprintf(raw, len, "  and %d more", t->more);
		else
			(void)snprintf(raw, len, "  and %d bridge%s",
			    t->bridges, t->bridges == 1 ? "" : "s");
	}
	return (-1);
}

void
f9_view_more(const struct f9_view *v, const struct f9_table *t, int rows,
    int part, bool *above, bool *below)
{
	int	tl = f9_table_lines(t, rows, part), b = f9_body(t, tl);

	*above = v->top > 0 || v->btop > 0;
	*below = v->top + rows - tl < part || v->btop + b < t->n;
}
