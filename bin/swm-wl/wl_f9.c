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
 * ME's note above it and the table share F9's scrolled lines.  Enter
 * opens a row's detail: the lines F9 had of that device in its GPU part,
 * a label each.
 */

#include "bin/swm-wl/wl_f9.h"
#include "lib/libsession/session.h"	/* NET_TRUNK_NAME */

#include <stdarg.h>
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
			if (t->nbr < F9_DEVS) {
				(void)strlcpy(t->br[t->nbr].addr, fn[fi].addr,
				    sizeof(t->br[0].addr));
				t->br[t->nbr++].group = fn[fi].group;
			}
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

void
f9_paths(char *buf, size_t len, uint8_t paths)
{
	static const uint8_t	bit[] = { GPU_NCTX, GPU_GFXVM, GPU_VFIO };
	size_t			i;

	buf[0] = '\0';
	for (i = 0; i < sizeof(bit) / sizeof(bit[0]); i++)
		if (paths & bit[i])
			(void)snprintf(buf + strlen(buf), len - strlen(buf),
			    "%s%s", buf[0] != '\0' ? ", " : "",
			    gpu_path_words((size_t)gpu_path_slot(bit[i])));
	if (buf[0] == '\0')
		(void)strlcpy(buf, "no path", len);
}

void
f9_wrap(const char *s, int w, int hang, int k, char *raw, size_t len)
{
	const char	*p = s, *e, *brk;
	int		 n, in = 2;

	raw[0] = '\0';
	if (w < 8 + hang)
		w = 8 + hang;
	for (n = 0; *p != '\0'; n++, in = hang) {
		for (e = p, brk = NULL; *e != '\0' && in + (e - p) < w + 2;
		    e++)
			if (*e == ' ')
				brk = e;
		if (*e == '\0' || *e == ' ' || brk == NULL)
			brk = e;
		if (n == k) {
			(void)snprintf(raw, len, "%*s%.*s", in, "",
			    (int)(brk - p), p);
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

	for (n = 0; n < 16; n++) {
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
	return (0);
}

static void	f9_dadd(struct f9_detail *, const char *, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

/* d's next line: its label, then its text printf-style; none past F9_DLINES. */
static void
f9_dadd(struct f9_detail *d, const char *label, const char *fmt, ...)
{
	va_list	ap;
	int	n;

	if (d->n >= F9_DLINES)
		return;
	n = snprintf(d->l[d->n], F9_DCOLS, "%-*s ", F9_DLABEL, label);
	if (n < 0 || n >= F9_DCOLS)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(d->l[d->n] + n, F9_DCOLS - (size_t)n, fmt, ap);
	va_end(ap);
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
 * function in it, a row's kind, driver and who has it, a bridge's word.
 */
static void
f9_dgroup(struct f9_detail *d, const struct f9_table *t,
    const struct f9_dev *v)
{
	const struct f9_dev	*o;
	char			 buf[F9_DCOLS];
	size_t			 n;
	int			 i;

	if (v->group < 0) {
		f9_dadd(d, "group", "none");
		return;
	}
	(void)snprintf(buf, sizeof(buf), "%d%s: %s", v->group,
	    v->shared ? " shared" : "", v->addr);
	for (i = 0; i < t->n; i++) {
		o = &t->d[i];
		if (o == v || o->group != v->group)
			continue;
		n = strlen(buf);
		(void)snprintf(buf + n, sizeof(buf) - n, ", %s %s%s%s%s%s",
		    o->addr, o->wifi ? "wifi" : gpu_kind(o->cls),
		    o->drv[0] != '\0' ? " " : "", o->drv,
		    o->given[0] != '\0' ? " " : "", o->given);
	}
	for (i = 0; i < t->nbr; i++)
		if (t->br[i].group == v->group) {
			n = strlen(buf);
			(void)snprintf(buf + n, sizeof(buf) - n, ", %s bridge",
			    t->br[i].addr);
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
	const struct gpu_row	*r = NULL;
	const char		*gate = "gate";
	char			 w[160];
	size_t			 p, k;

	for (p = HELPER_GPU_PATHS; r == NULL && p-- > 0;)
		if (h->row[p] != GPU_ROW_NONE && h->row[p] < gpu_nrows)
			r = &gpu_rows[h->row[p]];
	f9_dadd(d, "role", "%s", h->where == GPU_DISPLAY ? "display" :
	    h->held ? "held" : "released");
	f9_dadd(d, "ATS", "%s", h->ats & HELPER_ATS_UNREAD ? "ATS not read" :
	    h->ats & HELPER_ATS_ON ? "ATS on" : h->ats & HELPER_ATS_CAP ?
	    "ATS off" : "no ATS");
	if (r != NULL)
		f9_dadd(d, "row", "'%s'", r->gpu);
	else
		f9_dadd(d, "row", "not in table");
	if (r == NULL && !h->held)
		return;
	f9_paths(w, sizeof(w), h->paths);
	f9_dadd(d, "paths", "%s", w);
	for (p = 0; p < HELPER_GPU_PATHS; p++)
		if (h->row[p] != GPU_ROW_NONE && h->row[p] < gpu_nrows &&
		    gpu_rows[h->row[p]].state != GPU_ALLOWED)
			f9_dadd(d, "refused", "%s %s (%s)", gpu_path_words(p),
			    gpu_state_words(gpu_rows[h->row[p]].state),
			    gpu_rows[h->row[p]].why);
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
	/* The hand-off's words (doc/design-gpu-handoff.md), a part a line. */
	gpu_hand_status_line(h, w, sizeof(w));
	f9_dsplit(d, "cycle", w);
}

/*
 * v's record in roms, as F9's records list had it: its state this boot
 * the GPU's cycle, or "here"; a record of the same address and ids.
 */
static void
f9_drecord(struct f9_detail *d, const struct f9_dev *v,
    const struct helper_gpu *h, const struct helper_gpu_roms *roms)
{
	const struct helper_gpu_rom	*r;
	char				 hw[160], line[F9_DCOLS];
	uint32_t			 i;

	if (roms == NULL) {
		f9_dadd(d, "record", "not read");
		return;
	}
	if (roms->status == HELPER_ROMS_NO_WORLD) {
		f9_dadd(d, "record", "none: no world's swmdata");
		return;
	}
	if (roms->status == HELPER_ROMS_UNREAD) {
		f9_dadd(d, "record", "not read: /swmdata/gpu");
		return;
	}
	for (i = 0; i < roms->n && i < HELPER_GPU_ROMS; i++) {
		r = &roms->r[i];
		if (strcmp(r->addr, v->addr) != 0 || r->vendor != v->vendor ||
		    r->device != v->device)
			continue;
		hw[0] = '\0';
		if (h != NULL)
			gpu_hand_status_line(h, hw, sizeof(hw));
		gpu_rom_line(r, hw[0] != '\0' ? hw : "here", line,
		    sizeof(line));
		f9_dadd(d, "record", "%s", line);
		return;
	}
	f9_dadd(d, "record", "none");
}

void
f9_detail_fill(struct f9_detail *d, const struct f9_table *t,
    const struct helper_gpu_status *gs, const struct helper_gpu_roms *roms,
    const char *preempt, const char *answer)
{
	const struct f9_dev	*v = NULL;
	const struct helper_gpu	*h;
	char			 hw[160];
	int			 i;

	d->n = 0;
	d->waits = false;
	for (i = 0; i < t->n && v == NULL; i++)
		if (strcmp(t->d[i].addr, d->addr) == 0)
			v = &t->d[i];
	if (v == NULL) {
		f9_dadd(d, "device", "%s gone", d->addr);
		d->ask = false;
		return;
	}
	d->vendor = v->vendor;
	d->device = v->device;
	h = f9_status(gs, v->addr);
	/* Its ROM waits (gpu_approvable): Enter here asks. */
	d->waits = h != NULL && gpu_approvable(h);
	/* A question of a card no longer waiting, or not this one, goes. */
	if (!d->waits || d->vendor != d->ask_vendor ||
	    d->device != d->ask_device)
		d->ask = false;
	f9_dadd(d, "device", "%s  %s  %04x:%04x  %s", v->addr,
	    v->wifi ? "wifi" : gpu_kind(v->cls), v->vendor, v->device,
	    v->drv[0] != '\0' ? v->drv : "no driver");
	if (answer != NULL && answer[0] != '\0')
		f9_dadd(d, "approve", "%s", answer);
	f9_dadd(d, "class", "%06x", v->cls);
	f9_dgroup(d, t, v);
	f9_dadd(d, "given to", "%s", v->given[0] != '\0' ? v->given : "-");
	if (h == NULL || h->cls == GPU_CLASS_NETWORK)
		f9_dadd(d, "state", "%s", v->state);
	if (h == NULL)
		return;
	f9_dgpu(d, h);
	f9_drecord(d, v, h, roms);
	if (h->where != GPU_DISPLAY)
		return;
	if (preempt != NULL && preempt[0] != '\0')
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
	if (i == -1 && d->ask)
		(void)snprintf(raw, len, "approve %s %04x:%04x ROM?   y yes   "
		    "other key: no", d->addr, d->vendor, d->device);
	else if (i == -1)
		(void)snprintf(raw, len, "%s%sEsc: devices",
		    f9_detail_lines(d, w) > rows ? "Up/Down scrolls    " : "",
		    d->waits ? "Enter approves (y confirms)    " : "");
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
f9_detail_press(struct f9_detail *d, int key, bool real, int w, int rows)
{
	if (d->ask) {
		d->ask = false;
		return (key == F9_YES && real ? F9_DK_APPROVE : F9_DK_NO);
	}
	if (key == F9_ENTER && !real)
		return (F9_DK_REFUSED);
	if (key == F9_ENTER && d->waits) {
		d->ask = true;
		d->ask_vendor = d->vendor;
		d->ask_device = d->device;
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
	return (d->waits && d->vendor == d->ask_vendor &&
	    d->device == d->ask_device);
}
