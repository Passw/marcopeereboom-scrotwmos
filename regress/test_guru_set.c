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
 * test_guru_set -- the alerts that wait to be shown (guru_set.c): merged
 * by (code, object), counts that saturate, the eviction by class with a
 * dead end never evicted, the lost line and what is shown first.
 */

#include "bin/swm-wl/guru_set.h"
#include "lib/libsession/alert.h"
#include "tally.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>


/* The set with n alerts of code, objects 1..n. */
static void
fill_set(struct guru_set *s, uint32_t code, int n)
{
	struct guru_alert	g;
	int			i;

	memset(s, 0, sizeof(*s));
	for (i = 0; i < n; i++)
		(void)guru_set_raise(s, code, (uint32_t)i + 1, NULL, 1, &g);
}

static int
head_is(const struct guru_set *s, uint32_t code, uint32_t object,
    uint32_t count)
{
	struct guru_alert	h;

	return (guru_set_head(s, &h) == 1 && h.code == code &&
	    h.object == object && h.count == count);
}

static void
test_empty(void)
{
	struct guru_set		s;
	struct guru_alert	h;

	memset(&s, 0, sizeof(s));
	tally_check(guru_set_head(&s, &h) == 0 && guru_set_dismiss(&s) == 0 &&
	    guru_set_waiting(&s) == 0, "empty: nothing shown, nothing waits");
}

static void
test_merge(void)
{
	struct guru_set		s;
	struct guru_alert	g, h;
	char			longname[3 * SESSION_NAME_MAX];

	memset(&s, 0, sizeof(s));
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 1, "work", 1, &g) ==
	    GURU_SET_RAISED && head_is(&s, ALERT_END_FAILED, 1, 1) &&
	    guru_set_waiting(&s) == 1, "raise: one waits, shown");
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 1, "work", 2, &g) ==
	    GURU_SET_MERGED && head_is(&s, ALERT_END_FAILED, 1, 3) &&
	    guru_set_waiting(&s) == 1,
	    "merge: same code, object and session, counted");
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 1, "bank", 1, &g) ==
	    GURU_SET_RAISED && guru_set_waiting(&s) == 2 &&
	    guru_set_head(&s, &h) == 1 && strcmp(h.name, "work") == 0 &&
	    strcmp(s.a[1].name, "bank") == 0,
	    "merge: another session in the same slot is another alert");
	(void)guru_set_dismiss(&s);
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 2, NULL, 1, &g) ==
	    GURU_SET_RAISED && guru_set_waiting(&s) == 2,
	    "merge: another object is another alert");
	tally_check(guru_set_raise(&s, ALERT_END_KILLED, 1, NULL, 1, &g) ==
	    GURU_SET_RAISED && guru_set_waiting(&s) == 3,
	    "merge: another code is another alert");
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 2, NULL, UINT32_MAX,
	    &g) ==
	    GURU_SET_MERGED && s.a[1].count == UINT32_MAX,
	    "merge: a count saturates");
	tally_check(s.a[1].name[0] == '\0', "raise: no name is \"\"");
	memset(longname, 'x', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	(void)guru_set_raise(&s, ALERT_END_KILLED, 9, longname, 1, &g);
	tally_check(strlen(s.a[3].name) == SESSION_NAME_MAX - 1,
	    "raise: a long name is cut to fit");
}

static void
test_evict(void)
{
	struct guru_set		s;
	struct guru_alert	g;

	fill_set(&s, ALERT_END_FAILED, GURU_SET_MAX);
	tally_check(guru_set_waiting(&s) == GURU_SET_MAX,
	    "evict: the set full");
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 99, "new", 1, &g) ==
	    GURU_SET_EVICTED && g.object == 1 && s.n == GURU_SET_MAX &&
	    s.a[GURU_SET_MAX - 1].object == 99 &&
	    strcmp(s.a[GURU_SET_MAX - 1].name, "new") == 0,
	    "evict: the oldest of one class goes, the new one waits");
	tally_check(s.lost == 1 && s.worst == ALERT_END_FAILED &&
	    guru_set_waiting(&s) == GURU_SET_MAX + 1,
	    "evict: what went is on the lost line, which waits too");

	fill_set(&s, ALERT_END_HOSTILE, GURU_SET_MAX);
	tally_check(guru_set_raise(&s, ALERT_END_FAILED, 99, NULL, 3, &g) ==
	    GURU_SET_LOST && g.code == ALERT_END_FAILED && g.count == 3 &&
	    s.lost == 3 && s.a[0].object == 1,
	    "evict: below every one waiting, the new one goes");

	fill_set(&s, ALERT_END_HOSTILE, GURU_SET_MAX);
	s.a[5].code = ALERT_END_FAILED;
	tally_check(guru_set_raise(&s, ALERT_END_FILTER, 99, NULL, 1, &g) ==
	    GURU_SET_EVICTED && g.code == ALERT_END_FAILED && g.object == 6,
	    "evict: the lowest class goes before an older higher one");
	tally_check(s.worst == ALERT_END_FAILED && s.a[0].object == 1,
	    "evict: the hostile ends all wait");

	fill_set(&s, ALERT_SWMDATA_TWO, GURU_SET_MAX);
	tally_check(guru_set_raise(&s, ALERT_END_HOSTILE, 99, NULL, 1, &g) ==
	    GURU_SET_LOST && s.n == GURU_SET_MAX &&
	    s.a[0].code == ALERT_SWMDATA_TWO,
	    "evict: a dead end never goes");
	tally_check(guru_set_raise(&s, ALERT_SWMDATA_NONE, 99, NULL, 1, &g) ==
	    GURU_SET_LOST && s.worst == ALERT_SWMDATA_NONE,
	    "evict: sixteen dead ends: a seventeenth is lost, and named");
}

static void
test_lost(void)
{
	struct guru_set		s;
	struct guru_alert	g;

	memset(&s, 0, sizeof(s));
	tally_check(guru_set_raise(&s, ALERT_LOST, ALERT_END_FAILED, ".", 4,
	    &g) ==
	    GURU_SET_LOST && head_is(&s, ALERT_LOST, ALERT_END_FAILED, 4) &&
	    guru_set_waiting(&s) == 1 && s.n == 0,
	    "lost: the monitor's ALERT_LOST is the lost line");
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_HOSTILE, NULL, 1, &g);
	tally_check(head_is(&s, ALERT_LOST, ALERT_END_HOSTILE, 5),
	    "lost: counts add, the most severe named");
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_KILLED, NULL,
	    UINT32_MAX, &g);
	tally_check(head_is(&s, ALERT_LOST, ALERT_END_HOSTILE, UINT32_MAX),
	    "lost: a less severe code leaves it; the count saturates");

	/* Dismissed, the line starts again: its worst the next lost. */
	(void)guru_set_dismiss(&s);
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_FAILED, NULL, 1, &g);
	tally_check(head_is(&s, ALERT_LOST, ALERT_END_FAILED, 1),
	    "lost: dismissed, the next loss names its own code");
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_KILLED, NULL, 1, &g);
	tally_check(head_is(&s, ALERT_LOST, ALERT_END_FAILED, 2),
	    "lost: of equal rank, the first named stays");
}

static void
test_order(void)
{
	struct guru_set		s;
	struct guru_alert	g;

	memset(&s, 0, sizeof(s));
	(void)guru_set_raise(&s, ALERT_END_FAILED, 1, NULL, 1, &g);
	(void)guru_set_raise(&s, ALERT_END_KILLED, 2, NULL, 1, &g);
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_CRASH, NULL, 2, &g);
	(void)guru_set_raise(&s, ALERT_SWMDATA_KEY, ALERT_OBJ_NONE, NULL, 1,
	    &g);
	tally_check(guru_set_waiting(&s) == 4 &&
	    head_is(&s, ALERT_SWMDATA_KEY, ALERT_OBJ_NONE, 1),
	    "order: a dead end first, though raised last");
	tally_check(guru_set_dismiss(&s) == 1 &&
	    head_is(&s, ALERT_LOST, ALERT_END_CRASH, 2),
	    "order: then the lost line");
	tally_check(guru_set_dismiss(&s) == 1 && s.lost == 0 &&
	    head_is(&s, ALERT_END_FAILED, 1, 1), "order: then the oldest");
	tally_check(guru_set_dismiss(&s) == 1 && head_is(&s, ALERT_END_KILLED,
	    2, 1),
	    "order: then the next");
	tally_check(guru_set_dismiss(&s) == 1 && guru_set_waiting(&s) == 0 &&
	    guru_set_dismiss(&s) == 0, "order: then none");

	(void)guru_set_raise(&s, ALERT_SWMDATA_TWO, ALERT_OBJ_NONE, NULL, 1,
	    &g);
	tally_check(guru_set_raise(&s, ALERT_SWMDATA_TWO, ALERT_OBJ_NONE, NULL,
	    1,
	    &g) == GURU_SET_MERGED && head_is(&s, ALERT_SWMDATA_TWO,
	    ALERT_OBJ_NONE, 2), "order: a dead end raised again, merged");
	(void)guru_set_raise(&s, ALERT_SWMDATA_NONE, ALERT_OBJ_NONE, NULL, 1,
	    &g);
	tally_check(head_is(&s, ALERT_SWMDATA_TWO, ALERT_OBJ_NONE, 2) &&
	    guru_set_dismiss(&s) == 1 &&
	    head_is(&s, ALERT_SWMDATA_NONE, ALERT_OBJ_NONE, 1),
	    "order: two dead ends, the older first");
}

/*
 * F4 follows an alert by its serial: kept by a merge, its own for the
 * same end raised after a dismiss, the lost line's from its first loss;
 * past the last, 1, never 0.
 */
static void
test_serial(void)
{
	struct guru_set		s;
	struct guru_alert	g, a, b, l;

	memset(&s, 0, sizeof(s));
	(void)guru_set_raise(&s, ALERT_END_KILLED, 3, "work", 1, &g);
	(void)guru_set_head(&s, &a);
	(void)guru_set_raise(&s, ALERT_END_KILLED, 3, "work", 1, &g);
	(void)guru_set_head(&s, &b);
	tally_check(a.serial != 0 && guru_set_same(&a, &b) && b.count == 2,
	    "serial: kept by a merge");
	(void)guru_set_dismiss(&s);
	(void)guru_set_raise(&s, ALERT_END_KILLED, 3, "work", 1, &g);
	(void)guru_set_head(&s, &b);
	tally_check(!guru_set_same(&a, &b), "serial: the same end raised "
	    "again is another alert");
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_KILLED, NULL, 1, &g);
	(void)guru_set_head(&s, &l);
	(void)guru_set_raise(&s, ALERT_LOST, ALERT_END_FILTER, NULL, 1, &g);
	(void)guru_set_head(&s, &a);
	tally_check(l.code == ALERT_LOST && l.serial != 0 &&
	    guru_set_same(&l, &a) && !guru_set_same(&l, &b),
	    "serial: the lost line keeps its own as its worst changes");
	memset(&s, 0, sizeof(s));
	s.serials = UINT32_MAX;
	(void)guru_set_raise(&s, ALERT_END_KILLED, 3, "work", 1, &g);
	(void)guru_set_head(&s, &a);
	tally_check(a.serial == 1, "serial: past the last, 1, never 0");
}

int
main(void)
{
	tally_plan(33);
	printf("=== guru_set ===\n");
	test_empty();
	test_merge();
	test_evict();
	test_lost();
	test_order();
	test_serial();
	return (tally_done());
}
