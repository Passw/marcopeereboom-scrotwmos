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

#include "dom0_record.h"

#include <stdio.h>
#include <stdlib.h>

void
dom0_rec_init(struct dom0_rec *r, int64_t now)
{
	unsigned int	seq = r->last_seq;
	int		have = r->have_seq;

	r->start = now;
	r->due = r->n = r->over = r->fails = r->misses = 0;
	r->largest = 0;
	/* The vblank count runs on across rounds. */
	r->last_seq = seq;
	r->have_seq = have;
	r->due_since = 0;
}

void
dom0_rec_due(struct dom0_rec *r)
{
	r->due++;
	r->due_since = 1;
}

void
dom0_rec_time(struct dom0_rec *r, int64_t ns)
{
	if (ns < 0) {
		r->fails++;
		return;
	}
	if (ns > r->largest)
		r->largest = ns;
	if (r->n < DOM0_REC_SAMPLES)
		r->ns[r->n++] = ns;
	else
		r->over++;
}

void
dom0_rec_present(struct dom0_rec *r, unsigned int seq)
{
	if (seq == 0)
		return;
	if (r->have_seq && r->due_since && seq - r->last_seq > 1)
		r->misses += seq - r->last_seq - 1;
	r->last_seq = seq;
	r->have_seq = 1;
	r->due_since = 0;
}

static int
ns_cmp(const void *a, const void *b)
{
	int64_t	x = *(const int64_t *)a, y = *(const int64_t *)b;

	return (x < y ? -1 : x > y);
}

/* The p'th percentile of the n sorted times (nearest rank), in ms. */
static double
pct(const int64_t *s, unsigned int n, unsigned int p)
{
	unsigned int	k;

	if (n == 0)
		return (0);
	k = (n * p + 99) / 100;
	return ((double)s[k > 0 ? k - 1 : 0] / 1e6);
}

const char *
dom0_rec_line(struct dom0_rec *r, const char *out, int64_t now, char *buf,
    size_t len)
{
	if (now - r->start < DOM0_REC_ROUND_NS)
		return (NULL);
	qsort(r->ns, r->n, sizeof(r->ns[0]), ns_cmp);
	if (r->fails > 0)
		(void)snprintf(buf, len, "dom0: record %s: %u due, not "
		    "counted: %u timer failures", out, r->due, r->fails);
	else
		(void)snprintf(buf, len, "dom0: record %s: %u due, p50 %.2f "
		    "p95 %.2f p99 %.2f max %.2f ms, %u vblanks missed%s",
		    out, r->due, pct(r->ns, r->n, 50), pct(r->ns, r->n, 95),
		    pct(r->ns, r->n, 99), (double)r->largest / 1e6, r->misses,
		    r->over > 0 ? ", some times past the samples" : "");
	dom0_rec_init(r, now);
	return (buf);
}
