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

#include <sys/stat.h>

#include <err.h>
#include <libgen.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Locate bits.sh relative to the running binary, so a real install does
 * not depend on being run from the repo root.  Tries the build-tree
 * layout (<repo>/build/installer/swmtool -> <repo>/installer/bits.sh)
 * and an installed sibling, else the cwd-relative default.
 */
static const char *
resolve_bits(void)
{
	static char	buf[PATH_MAX];
	char		exe[PATH_MAX], *dir;
	ssize_t		n;

	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0)
		return (INSTALL_BITS_DEFAULT);
	exe[n] = '\0';
	dir = dirname(exe);

	if (snprintf(buf, sizeof(buf), "%s/../../installer/bits.sh", dir) <
	    (int)sizeof(buf) && access(buf, R_OK) == 0)
		return (buf);
	if (snprintf(buf, sizeof(buf), "%s/bits.sh", dir) <
	    (int)sizeof(buf) && access(buf, R_OK) == 0)
		return (buf);
	return (INSTALL_BITS_DEFAULT);
}

static void
install_usage(void)
{
	fprintf(stderr,
	    "usage: swmtool install [--dry-run] [--force] "
	    "[--allow-real-disk] <answer-file>\n");
}

int
cmd_install(int argc, char **argv)
{
	struct install_answer	 ans;
	struct plan		 plan;
	const char		*bits, *target;
	char			*disk;
	int			 dry = 0, force = 0, allow_real = 0, i = 1;

	for (; i < argc; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry = 1;
		else if (strcmp(argv[i], "--force") == 0)
			force = 1;
		else if (strcmp(argv[i], "--allow-real-disk") == 0)
			allow_real = 1;
		else
			break;
	}
	if (argc - i != 1) {
		install_usage();
		return (2);
	}
	if (answer_parse(argv[i], &ans) != 0)
		return (1);

	/*
	 * Resolve the disk against the real /sys/block.  --force lifts the
	 * refusal to select a rule's disk that already holds data.
	 */
	if ((disk = disk_resolve(ans.disk, force, NULL, NULL)) == NULL) {
		answer_free(&ans);
		return (1);
	}

	/*
	 * SWM_BITS / SWM_TARGET are test hooks and only honoured when the
	 * disk is a loop device (the test path).  A real-disk install runs
	 * as root and must not let an inherited environment redirect
	 * provisioning to an attacker's script or aim it at a live target,
	 * so it uses the trusted defaults regardless of the environment.
	 */
	bits = resolve_bits();
	target = INSTALL_TARGET;
	if (disk_is_loop(disk)) {
		if (getenv("SWM_BITS") != NULL)
			bits = getenv("SWM_BITS");
		if (getenv("SWM_TARGET") != NULL)
			target = getenv("SWM_TARGET");
	}

	if (plan_compute(&ans, disk, target, bits, &plan) != 0) {
		free(disk);
		answer_free(&ans);
		return (1);
	}

	if (dry) {
		plan_render(&plan, stdout);
	} else if (!allow_real && !disk_is_loop(disk)) {
		/*
		 * Death-proofing: the executor partitions and formats.  By
		 * default it will only do that to a loop device -- a file
		 * standing in for a disk -- so a rule that resolved to a real
		 * disk cannot destroy it by accident.  A real install opts in
		 * with --allow-real-disk, deliberately.
		 */
		warnx("refusing to install to %s: it is not a loop device.",
		    disk);
		warnx("test against a file (losetup -fP), or pass "
		    "--allow-real-disk to install to a real disk on purpose.");
		plan_free(&plan);
		free(disk);
		answer_free(&ans);
		return (1);
	} else if (geteuid() != 0) {
		/* The plan partitions and formats a disk; that needs root. */
		warnx("install must run as root (it partitions %s)", disk);
		plan_free(&plan);
		free(disk);
		answer_free(&ans);
		return (1);
	} else if (!disk_is_block(disk)) {
		/* Verify the target is really a block device, not a name. */
		warnx("refusing to install to %s: not a block device", disk);
		plan_free(&plan);
		free(disk);
		answer_free(&ans);
		return (1);
	} else if (plan_execute(&plan) != 0) {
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
