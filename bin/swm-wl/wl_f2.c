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
	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down scrolls    Esc: engines");
		return;
	}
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
