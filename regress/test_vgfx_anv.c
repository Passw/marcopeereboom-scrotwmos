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
 * test_vgfx_anv -- the count of anv's i915 objects, intel_gem_count.c,
 * a new file of mesa.patch taken from it alone (doc/design-vmm-gfx.md,
 * "Bounds"), compiled alone: every create and destroy of a context, of anv's VM, and every
 * open and close of its DRM files take and give here.  Off, nothing is
 * refused; on, the 17th context and VM and the 9th file are, each file
 * holding its default context and VM; a give frees the slot; an open
 * refused half-way, or failed, holds nothing.  The files are /dev/null.
 */

#include <errno.h>
#include <stdio.h>
#include <fcntl.h>

#include "intel_gem_count.h"

#define DEVNULL	"/dev/null"

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

/* n takes of what; how many were granted. */
static int
take(enum intel_gem_count what, int n)
{
	int	i, got = 0;

	for (i = 0; i < n; i++)
		got += intel_gem_count_take(what);
	return (got);
}

static void
give(enum intel_gem_count what, int n)
{
	while (n-- > 0)
		intel_gem_count_give(what);
}

/* n opens; how many were granted, their descriptors in fd. */
static int
opens(int *fd, int n)
{
	int	i, got = 0;

	for (i = 0; i < n; i++) {
		fd[i] = intel_gem_count_open(DEVNULL, O_RDONLY | O_CLOEXEC);
		got += fd[i] >= 0;
	}
	return (got);
}

static void
closes(int *fd, int n)
{
	int	i;

	for (i = 0; i < n; i++)
		if (fd[i] >= 0)
			intel_gem_count_close(fd[i]);
}

int
main(void)
{
	int	fd[INTEL_GEM_FILE_MAX + 4];
	int	c, v, f;

	printf("anv's i915 objects, counted:\n");

	/* Off, as in swm-wl and the agent: nothing refused. */
	c = take(INTEL_GEM_COUNT_CONTEXT, 4 * INTEL_GEM_CONTEXT_MAX);
	v = take(INTEL_GEM_COUNT_VM, 4 * INTEL_GEM_VM_MAX);
	f = opens(fd, INTEL_GEM_FILE_MAX + 4);
	closes(fd, INTEL_GEM_FILE_MAX + 4);
	check(c == 4 * INTEL_GEM_CONTEXT_MAX && v == 4 * INTEL_GEM_VM_MAX &&
	    f == INTEL_GEM_FILE_MAX + 4,
	    "off by default: every context, VM and file granted");
	give(INTEL_GEM_COUNT_CONTEXT, c);
	give(INTEL_GEM_COUNT_VM, v);

	intel_gem_count_on();

	c = take(INTEL_GEM_COUNT_CONTEXT, INTEL_GEM_CONTEXT_MAX);
	errno = 0;
	check(c == INTEL_GEM_CONTEXT_MAX &&
	    !intel_gem_count_take(INTEL_GEM_COUNT_CONTEXT) && errno == ENOSPC,
	    "on: 16 contexts granted, the 17th refused, ENOSPC");
	give(INTEL_GEM_COUNT_CONTEXT, 1);
	check(intel_gem_count_take(INTEL_GEM_COUNT_CONTEXT) &&
	    !intel_gem_count_take(INTEL_GEM_COUNT_CONTEXT),
	    "a destroyed context's slot taken again, once");
	give(INTEL_GEM_COUNT_CONTEXT, INTEL_GEM_CONTEXT_MAX);

	v = take(INTEL_GEM_COUNT_VM, INTEL_GEM_VM_MAX);
	errno = 0;
	check(v == INTEL_GEM_VM_MAX &&
	    !intel_gem_count_take(INTEL_GEM_COUNT_VM) && errno == ENOSPC,
	    "16 VMs granted, the 17th refused, ENOSPC");
	give(INTEL_GEM_COUNT_VM, 1);
	check(intel_gem_count_take(INTEL_GEM_COUNT_VM) &&
	    !intel_gem_count_take(INTEL_GEM_COUNT_VM),
	    "a destroyed VM's slot taken again, once");

	/* Every VM held: an open gives back its file and context. */
	errno = 0;
	check(intel_gem_count_open(DEVNULL, O_RDONLY) == -1 &&
	    errno == ENOSPC, "an open with no VM left refused, ENOSPC");
	give(INTEL_GEM_COUNT_VM, INTEL_GEM_VM_MAX);
	check(intel_gem_count_open("/nonexistent/renderD128", O_RDWR) == -1 &&
	    errno == ENOENT, "an open that fails refused as it failed");

	f = opens(fd, INTEL_GEM_FILE_MAX);
	errno = 0;
	fd[INTEL_GEM_FILE_MAX] = intel_gem_count_open(DEVNULL, O_RDONLY);
	check(f == INTEL_GEM_FILE_MAX && fd[INTEL_GEM_FILE_MAX] == -1 &&
	    errno == ENOSPC,
	    "8 files granted, the 9th refused: neither refused open held one");
	c = take(INTEL_GEM_COUNT_CONTEXT, INTEL_GEM_CONTEXT_MAX);
	v = take(INTEL_GEM_COUNT_VM, INTEL_GEM_VM_MAX);
	check(c == INTEL_GEM_CONTEXT_MAX - INTEL_GEM_FILE_MAX &&
	    v == INTEL_GEM_VM_MAX - INTEL_GEM_FILE_MAX,
	    "each file holds its default context and VM, nothing more");
	give(INTEL_GEM_COUNT_CONTEXT, c);
	give(INTEL_GEM_COUNT_VM, v);

	intel_gem_count_close(fd[0]);
	fd[0] = intel_gem_count_open(DEVNULL, O_RDONLY);
	check(fd[0] >= 0 && intel_gem_count_open(DEVNULL, O_RDONLY) == -1,
	    "a closed file's slot taken again, once");
	closes(fd, INTEL_GEM_FILE_MAX);
	f = opens(fd, INTEL_GEM_FILE_MAX);
	closes(fd, INTEL_GEM_FILE_MAX);
	c = take(INTEL_GEM_COUNT_CONTEXT, INTEL_GEM_CONTEXT_MAX + 1);
	v = take(INTEL_GEM_COUNT_VM, INTEL_GEM_VM_MAX + 1);
	check(f == INTEL_GEM_FILE_MAX && c == INTEL_GEM_CONTEXT_MAX &&
	    v == INTEL_GEM_VM_MAX,
	    "every close gave back its file, its context and its VM");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
