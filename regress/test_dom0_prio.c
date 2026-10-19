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
 * test_dom0_prio -- dom0's GPU priority line on fake reports
 * (doc/design-dom0-priority.md): what iris's two backends tell
 * swm_iris_priority, and the line swm-wl says after a renderer build.
 */

#include "bin/swm-wl/dom0_prio.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

/* The line after the reports so far, or "" for none. */
static const char *
line(void)
{
	static char	buf[128];

	return (dom0_prio_line(buf, sizeof(buf)) != NULL ? buf : "");
}

int
main(void)
{
	printf("dom0's GPU priority line:\n");

	dom0_prio_clear();
	check(dom0_prio_line((char [8]){ 0 }, 8) == NULL,
	    "no report (pixman): no line");

	/* Every context that asked high got it. */
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_HIGH, 0);
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_HIGH, 0);
	check(strcmp(line(), "dom0: GPU priority high") == 0,
	    "all high asked and got: high");

	/* A GBM context asks medium and gets it: still high. */
	swm_iris_priority(DOM0_PRIO_MEDIUM, DOM0_PRIO_MEDIUM, 0);
	check(strcmp(line(), "dom0: GPU priority high") == 0,
	    "medium asked and got beside high asked and got: high");

	/* One high asked, normal got, refused with EPERM (i915). */
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_MEDIUM, EPERM);
	check(strcmp(line(), "dom0: GPU priority normal (the kernel refused "
	    "high: EPERM)") == 0, "one refused with EPERM: normal, EPERM");

	/* Cleared at each build. */
	dom0_prio_clear();
	check(dom0_prio_line((char [8]){ 0 }, 8) == NULL,
	    "the counts cleared at a build");

	/* The same with ENODEV: no priorities in the scheduler. */
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_MEDIUM, ENODEV);
	check(strcmp(line(), "dom0: GPU priority normal (the kernel refused "
	    "high: ENODEV)") == 0, "refused with ENODEV: named apart");

	/* xe: the query answered normal, the create made at normal. */
	dom0_prio_clear();
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_MEDIUM, 0);
	check(strcmp(line(), "dom0: GPU priority normal (the kernel offers "
	    "normal)") == 0, "xe at normal by the query: offers normal");

	/* xe: the create refused at high (a dropped master), made again. */
	dom0_prio_clear();
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_HIGH, 0);
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_MEDIUM, EPERM);
	check(strcmp(line(), "dom0: GPU priority normal (the kernel refused "
	    "high: EPERM)") == 0, "one of two refused: normal");

	/* Another errno is said by its number. */
	dom0_prio_clear();
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_LOW, EIO);
	check(strstr(line(), "refused high: errno ") != NULL,
	    "another errno: its number");

	/* Medium alone, high never asked: said so, not "high". */
	dom0_prio_clear();
	swm_iris_priority(DOM0_PRIO_MEDIUM, DOM0_PRIO_MEDIUM, 0);
	check(strcmp(line(), "dom0: GPU priority normal (high not asked)") ==
	    0, "high never asked: normal, said so");

	/* Low asked and got: got what it asked. */
	dom0_prio_clear();
	swm_iris_priority(DOM0_PRIO_LOW, DOM0_PRIO_LOW, 0);
	swm_iris_priority(DOM0_PRIO_HIGH, DOM0_PRIO_HIGH, 0);
	check(strcmp(line(), "dom0: GPU priority high") == 0,
	    "low asked and got beside high: high");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
