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
 * test_dom0_record -- the TEST release's record of dom0's frames on fake
 * timer values and present events (doc/design-dom0-priority.md):
 * p50, p95, p99 and the largest, the misses counted from seq, a -1 timer
 * counted as a failure and its round not counted, a round's line at 60 s
 * and not before.
 */

#include "bin/swm-wl/dom0_record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS	1000000LL

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

int
main(void)
{
	static struct dom0_rec	r;
	char			buf[256];
	const char		*l;
	unsigned int		i, seq;

	printf("dom0's frame record:\n");
	memset(&r, 0, sizeof(r));
	dom0_rec_init(&r, 0);

	/* 100 frames due, 1..100 ms: p50 50, p95 95, p99 99, max 100. */
	for (i = 1; i <= 100; i++) {
		dom0_rec_due(&r);
		dom0_rec_time(&r, (int64_t)i * MS);
	}
	check(dom0_rec_line(&r, "eDP-1", DOM0_REC_ROUND_NS - 1, buf,
	    sizeof(buf)) == NULL, "no line before 60 s");
	l = dom0_rec_line(&r, "eDP-1", DOM0_REC_ROUND_NS, buf, sizeof(buf));
	check(l != NULL && strcmp(l, "dom0: record eDP-1: 100 due, p50 50.00 "
	    "p95 95.00 p99 99.00 max 100.00 ms, 0 vblanks missed") == 0,
	    "the round's line: due, p50, p95, p99, the largest, no miss");
	if (l != NULL)
		printf("    %s\n", l);

	/* A new round: the counts cleared. */
	l = dom0_rec_line(&r, "eDP-1", 2 * DOM0_REC_ROUND_NS, buf,
	    sizeof(buf));
	check(l != NULL && strstr(l, ": 0 due,") != NULL,
	    "the next round starts empty");

	/* Misses: presents at seq 10, 11, then 15 with a frame due: 3. */
	dom0_rec_present(&r, 10);
	dom0_rec_due(&r);
	dom0_rec_time(&r, 4 * MS);
	dom0_rec_present(&r, 11);
	dom0_rec_due(&r);
	dom0_rec_time(&r, 30 * MS);
	dom0_rec_present(&r, 15);
	/* No frame due between 15 and 40: no miss. */
	dom0_rec_present(&r, 40);
	/* seq 0 (no vblank count): no word. */
	dom0_rec_present(&r, 0);
	l = dom0_rec_line(&r, "DP-2", 3 * DOM0_REC_ROUND_NS, buf,
	    sizeof(buf));
	check(l != NULL && strstr(l, ", 3 vblanks missed") != NULL,
	    "the vblanks missed while a frame was due, from seq");
	check(l != NULL && strstr(l, "max 30.00 ms") != NULL,
	    "the largest of the round");

	/* The count runs on across rounds and wraps. */
	seq = 0xfffffffeU;
	dom0_rec_present(&r, seq);
	dom0_rec_due(&r);
	dom0_rec_present(&r, 2);
	l = dom0_rec_line(&r, "DP-2", 4 * DOM0_REC_ROUND_NS, buf,
	    sizeof(buf));
	check(l != NULL && strstr(l, ", 3 vblanks missed") != NULL,
	    "the vblank count wraps: 0xfffffffe to 2 is three missed");

	/* A -1 timer: a failure, the round said and not counted. */
	dom0_rec_due(&r);
	dom0_rec_time(&r, 5 * MS);
	dom0_rec_due(&r);
	dom0_rec_time(&r, -1);
	l = dom0_rec_line(&r, "eDP-1", 5 * DOM0_REC_ROUND_NS, buf,
	    sizeof(buf));
	check(l != NULL && strcmp(l, "dom0: record eDP-1: 2 due, not counted: "
	    "1 timer failures") == 0, "a -1 timer: a failure, not counted");

	/* Past the samples: counted, said, the largest still seen. */
	for (i = 0; i < DOM0_REC_SAMPLES + 5; i++) {
		dom0_rec_due(&r);
		dom0_rec_time(&r, i == DOM0_REC_SAMPLES + 2 ? 900 * MS : MS);
	}
	l = dom0_rec_line(&r, "eDP-1", 6 * DOM0_REC_ROUND_NS, buf,
	    sizeof(buf));
	check(l != NULL && strstr(l, "max 900.00 ms") != NULL &&
	    strstr(l, "some times past the samples") != NULL,
	    "more frames than samples: said, the largest kept");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
