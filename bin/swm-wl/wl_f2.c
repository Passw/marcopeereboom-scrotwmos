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
 * wl_f2.c -- F2's engine opened (wl_f2.h).
 */

#include "bin/swm-wl/wl_f2.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/gpu_top.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *
f2_tenths(char *buf, size_t len, int v)
{
	if (v == GPU_TOP_NONE)
		return ("-");
	(void)snprintf(buf, len, "%d.%d", v / 10, v % 10);
	return (buf);
}

/* The list's columns: the header's and each row's, sessions' and GPU's. */
#define F2_FMT		"%c %-12.12s %-9s %8s %-5s %6s %6s %8s %6s %10s"

void
f2_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, F2_FMT "  cpu, last 60 s", ' ', "session",
	    "kind", "uid", "state", "cpu %", "gpu %", "mem MiB", "tasks",
	    "up");
}

void
f2_row(char *raw, size_t len, const struct f2_cols *c)
{
	(void)snprintf(raw, len, F2_FMT, PANEL_DRILL, c->name, c->kind,
	    c->uid, c->state, c->cpu, c->gpu, c->mem, c->tasks, c->up);
}

void
f2_gpu_row(char *raw, size_t len, char mark, const char *name,
    const char *busy, bool head)
{
	(void)snprintf(raw, len, head ? F2_FMT "  gpu, last 60 s" : F2_FMT,
	    mark, name, "", "", "", "", busy, "", "", "");
}

void
f2d_line(char *raw, size_t len, int idx, const struct f2d *d,
    const char *name)
{
	raw[0] = '\0';
	if (d == NULL) {
		if (idx == 1)
			(void)snprintf(raw, len, "  %s: gone", name);
		return;
	}
	if (idx == 1)
		(void)snprintf(raw, len, "  %s   %s   %s   uid %s   %.24s "
		    "tasks   %.24s MiB   swap %.24s MiB", name, d->kind,
		    d->up ? "up" : "down", d->uid, d->tasks, d->mem, d->swap);
	else if (idx == 2 && d->up)
		(void)snprintf(raw, len, "  cpu, last 60 s");
	else if (idx == 4 && d->vm)
		(void)snprintf(raw, len, "  memory    given %s MiB   vmm "
		    "resident %s MiB   swap %s MiB", d->ram, d->mem, d->swap);
	else if (idx == 5 && d->vm)
		(void)snprintf(raw, len, "  processes  guest, not read");
	else if (idx == 4 && d->nproc == 0 && !d->up)
		(void)snprintf(raw, len, "  %s: down", name);
	else if (idx == 4 && d->nproc == 0)
		(void)snprintf(raw, len, "  no processes");
	else if (idx == 4)
		(void)snprintf(raw, len, "  %7s  %6s  %9s  %-15s  %10s", "pid",
		    "cpu %", "mem", "command", "since");
}

void
f2d_proc(char *raw, size_t len, const char *pid, const char *cpu,
    const char *mem, const char *comm, const char *age)
{
	(void)snprintf(raw, len, "  %7s  %6s  %9s  %-15s  %10s", pid, cpu, mem,
	    comm, age);
}

/* f2e_rows' sort: now and the class, a qsort has no argument. */
static const struct helper_gpu_top	*rows_now;
static int				 rows_k;

/* The busiest first, then by pid. */
static int
row_cmp(const void *a, const void *b)
{
	const struct helper_gpu_proc	*x = &rows_now->p[*(const int *)a];
	const struct helper_gpu_proc	*y = &rows_now->p[*(const int *)b];

	if (x->busy[rows_k] != y->busy[rows_k])
		return (x->busy[rows_k] < y->busy[rows_k] ? 1 : -1);
	return (x->pid < y->pid ? -1 : x->pid > y->pid);
}

int
f2e_rows(const struct helper_gpu_top *now, int k, int row[HELPER_GPU_PROCS])
{
	uint32_t	i;
	int		n = 0;

	if (k < 0 || k >= HELPER_GPU_CLASSES)
		return (0);
	for (i = 0; i < now->nc && i < HELPER_GPU_PROCS; i++)
		if (now->p[i].cls & 1U << k)
			row[n++] = (int)i;
	rows_now = now;
	rows_k = k;
	qsort(row, (size_t)n, sizeof(row[0]), row_cmp);
	return (n);
}

/* MHz, or "-" when not known. */
static const char *
mhz(char *buf, size_t len, int v)
{
	if (v == GPU_TOP_NONE)
		return ("-");
	(void)snprintf(buf, len, "%d", v);
	return (buf);
}

void
f2e_line(char *raw, size_t len, int idx, const char *engine,
    const struct helper_gpu_top *was, const struct helper_gpu_top *now,
    int top)
{
	const struct helper_gpu_proc	*p;
	char				 a[16], b[16], c[16], cls[24];
	int				 row[HELPER_GPU_PROCS], n, k;
	uint32_t			 i;

	raw[0] = '\0';
	for (i = 0; i < now->neng && strcmp(now->eng[i].name, engine) != 0;
	    i++)
		;
	if (i == now->neng) {
		if (idx == 1)
			(void)snprintf(raw, len, "  %.8s: gone", engine);
		return;
	}
	k = gpu_top_class(engine);
	if (idx == 1)
		(void)snprintf(raw, len, "  %-6s %-14s busy %5s %%   "
		    "wait %5s %%   sema %5s %%", engine, gpu_top_class_name(k),
		    f2_tenths(a, sizeof(a), gpu_top_engine(was, now, i)),
		    f2_tenths(b, sizeof(b), gpu_top_engine_of(was, now, i,
		    HELPER_GPU_WAIT)),
		    f2_tenths(c, sizeof(c), gpu_top_engine_of(was, now, i,
		    HELPER_GPU_SEMA)));
	else if (idx == F2E_GRAPH)
		(void)snprintf(raw, len, "  busy, last 60 s");
	else if (idx == 3)
		(void)snprintf(raw, len, "  gpu    actual %s MHz   requested "
		    "%s MHz   rc6 %s %%", mhz(a, sizeof(a), gpu_top_gpu(was,
		    now, HELPER_GPU_ACT)), mhz(b, sizeof(b), gpu_top_gpu(was,
		    now, HELPER_GPU_REQ)), f2_tenths(c, sizeof(c),
		    gpu_top_gpu(was, now, HELPER_GPU_RC6)));
	if (idx < F2E_ROW0 - 1)
		return;
	n = f2e_rows(now, k, row);
	if (idx == F2E_ROW0 - 1) {
		(void)snprintf(cls, sizeof(cls), "%s %%",
		    gpu_top_class_name(k));
		if (n == 0)
			(void)snprintf(raw, len, "  no clients");
		else
			(void)snprintf(raw, len, "  %7s  %-12s  %-15s  %16s",
			    "pid", "session", "command", cls);
		return;
	}
	if (top < 0 || idx - F2E_ROW0 + top >= n)
		return;
	p = &now->p[row[idx - F2E_ROW0 + top]];
	(void)snprintf(raw, len, "  %7u  %-12.12s  %-15.15s  %16s", p->pid,
	    p->owner[0] != '\0' ? p->owner : "dom0", p->comm,
	    f2_tenths(a, sizeof(a), gpu_top_proc_busy(now, p, k)));
}

static const struct panel_key	f2_list_key[] = {
	{ "Enter", "open", "open row: session's processes, engine's clients",
	    PANEL_S_ROWS },
	{ "d", "stop", "stop selected session, asks first",
	    PANEL_S_ROWS | F2_S_ENDS },
};

const struct panel_keys	f2_keys_list = { f2_list_key, 2, NULL, 0,
			    PANEL_S_ROWS | PANEL_S_SCROLLS };
const struct panel_keys	f2_keys_session = { NULL, 0, NULL, 0,
			    PANEL_S_BACK | PANEL_S_ROWS | PANEL_S_SCROLLS };
const struct panel_keys	f2_keys_engine = { NULL, 0, NULL, 0,
			    PANEL_S_BACK | PANEL_S_SCROLLS };

/* A count, or "-" when not known. */
static const char *
count(char *buf, size_t len, long long v)
{
	if (v < 0)
		return ("-");
	(void)snprintf(buf, len, "%lld", v);
	return (buf);
}

void
f2_end_confirm(struct f2_end *e, const char *name, long long tasks,
    long long mib)
{
	char	t[24], m[24];

	(void)strlcpy(e->name, name, sizeof(e->name));
	(void)snprintf(e->ask, sizeof(e->ask), "Stop session \"%s\"?",
	    e->name);
	(void)snprintf(e->cost, sizeof(e->cost), "Stops: %s tasks",
	    count(t, sizeof(t), tasks));
	(void)snprintf(e->frees, sizeof(e->frees), "Frees: %s MiB",
	    count(m, sizeof(m), mib));
	memset(&e->p, 0, sizeof(e->p));
	e->p.ask = e->ask;
	e->p.body[0] = "Shutdown first, then stop.";
	e->p.body[1] = "Kept: disk images, files";
	e->p.body[2] = e->cost;
	e->p.body[3] = e->frees;
	e->p.caution = "Save work first. Unsaved work is lost.";
	e->p.key = "y";
	e->p.label = "stop";
}
