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
 * The `swmtool install' driver: read the answer, resolve the disk,
 * compute the plan, and either print it (--dry-run) or run it.  The
 * pieces it drives -- answer_parse, plan_compute -- are pure and tested
 * on their own; this ties them together and owns the command's surface.
 */

#include "installer/install.h"

#include <err.h>
#include <stdlib.h>
#include <string.h>

static void
install_usage(void)
{
	fprintf(stderr,
	    "usage: swmtool install [--dry-run] <answer-file>\n");
}

/*
 * Turn the answer's disk field into a /dev path.  A rule such as
 * "largest-nvme" is not resolved against the survey yet; only an
 * explicit /dev path is accepted, so the
 * plan and the dry run can be exercised end to end.
 */
static char *
resolve_disk(const char *rule)
{
	char	*disk;

	if (strncmp(rule, "/dev/", 5) == 0) {
		if ((disk = strdup(rule)) == NULL)
			err(1, "strdup");
		return (disk);
	}
	warnx("disk rule '%s' is not resolvable yet; name a /dev path",
	    rule);
	return (NULL);
}

int
cmd_install(int argc, char **argv)
{
	struct install_answer	 ans;
	struct plan		 plan;
	const char		*bits;
	char			*disk;
	int			 dry = 0, i = 1;

	if (i < argc && strcmp(argv[i], "--dry-run") == 0) {
		dry = 1;
		i++;
	}
	if (argc - i != 1) {
		install_usage();
		return (2);
	}
	if (answer_parse(argv[i], &ans) != 0)
		return (1);

	if ((disk = resolve_disk(ans.disk)) == NULL) {
		answer_free(&ans);
		return (1);
	}

	bits = getenv("SWM_BITS");
	if (bits == NULL)
		bits = INSTALL_BITS_DEFAULT;

	if (plan_compute(&ans, disk, INSTALL_TARGET, bits, &plan) != 0) {
		free(disk);
		answer_free(&ans);
		return (1);
	}

	if (dry) {
		plan_render(&plan, stdout);
	} else {
		/* plan_execute is not written; refuse loudly. */
		warnx("running the plan is not implemented yet; "
		    "use --dry-run to see it");
		plan_free(&plan);
		free(disk);
		answer_free(&ans);
		return (1);
	}

	plan_free(&plan);
	free(disk);
	answer_free(&ans);
	return (0);
}
