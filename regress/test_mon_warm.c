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
 * test_mon_warm -- the VMs' blobs warmed (mon_warm.h): the launch's
 * order out of an index, a blob read through by no link, and the child
 * on a fake kernel store.
 */

#include "lib/libsession/mon_warm.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SHA_GS	"86d4a2d45806ab37be636bb423dc8fb916d526fca1a9ebbea845700c20618656"
#define SHA_FW	"70c3caa57a692eff0ec621aed67c2c61277f54543bf08b9ecaf882a37eb4e084"
#define SHA_NET	"8cf5190567f5567849b00a214c2e7290671572578190bd5c633cd78bb1251c41"
#define SHA_SCR	"08175dc9f6289c6f997e533eedf05cf55cc66823a27ebbb567ba4f574ae4aa14"
#define SHA_GFX	"59c86b4e1a4878aa527251555c0a0ca72fe89afd1f17538c25497a2b43136755"
#define SHA_MAN	"d8c3fb813c5c809fd64a916739df76a3853699717abd920dca2194a5658b131c"

/* The store's index as kernel-verify.sh writes it, the launch's order not. */
static const char index_text[] =
	"gpu-fw-ga10x 595.112.07 " SHA_FW " " SHA_FW "\n"
	"nctx-mesa-manifest 26.2.3 " SHA_MAN " " SHA_MAN "\n"
	"screen 7.3 " SHA_SCR " " SHA_SCR "\n"
	"gfxvm 7.3 " SHA_GFX " " SHA_GFX "\n"
	"a bad line\n"
	"netvm 7.3 " SHA_NET " " SHA_NET "\n"
	"guest-std 7.3 " SHA_GS " " SHA_GS "\n";

static char	top[64];

/* A file under top/kernel of n bytes. */
static void
blob(const char *name, size_t n)
{
	char	path[320];
	FILE	*f;

	(void)snprintf(path, sizeof(path), "%s/kernel/%s", top, name);
	if ((f = fopen(path, "w")) == NULL) {
		printf("  FAIL: %s: %s\n", path, strerror(errno));
		exit(1);
	}
	while (n-- > 0)
		(void)fputc('k', f);
	(void)fclose(f);
}

static void
plan(void)
{
	char	names[MON_WARM_MAX][MON_WARM_NAME];
	int	n;

	n = mon_warm_plan(index_text, names, MON_WARM_MAX);
	tally_check(n == 6, "plan: the six blobs, the three-word line "
	    "passed over (%d)", n);
	tally_check(n == 6 && strcmp(names[0], SHA_GS) == 0 &&
	    strcmp(names[1], SHA_FW) == 0 && strcmp(names[2], SHA_NET) == 0,
	    "plan: guest-std's kernel, gpu-fw, the net VM's kernel first");
	tally_check(n == 6 && strcmp(names[3], SHA_MAN) == 0 &&
	    strcmp(names[4], SHA_SCR) == 0 && strcmp(names[5], SHA_GFX) == 0,
	    "plan: the rest in the index's order after them");
	n = mon_warm_plan(index_text, names, 2);
	tally_check(n == 2 && strcmp(names[1], SHA_FW) == 0,
	    "plan: held to max (%d)", n);
	n = mon_warm_plan("", names, MON_WARM_MAX);
	tally_check(n == 0, "plan: an empty index plans nothing (%d)", n);
}

static void
reads(void)
{
	char	path[320], to[320];
	int64_t	got;
	int	dfd;

	(void)snprintf(path, sizeof(path), "%s/kernel", top);
	dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	blob(SHA_GS, 3 * MON_WARM_CHUNK + 17);
	got = mon_warm_read(dfd, SHA_GS);
	tally_check(got == 3 * MON_WARM_CHUNK + 17,
	    "read: a blob of three chunks and 17 bytes, through (%lld)",
	    (long long)got);
	(void)snprintf(to, sizeof(to), "%s/kernel/%s", top, SHA_FW);
	(void)symlink(SHA_GS, to);
	got = mon_warm_read(dfd, SHA_FW);
	tally_check(got == -1, "read: a link in the store is not followed "
	    "(%lld)", (long long)got);
	got = mon_warm_read(dfd, SHA_NET);
	tally_check(got == -1, "read: a blob the store has not: -1 (%lld)",
	    (long long)got);
	got = mon_warm_read(dfd, ".");
	tally_check(got == -1, "read: a directory: -1 (%lld)",
	    (long long)got);
	(void)close(dfd);
	(void)unlink(to);
}

static void
child(void)
{
	char	path[320];
	pid_t	pid;
	int	st = -1;

	(void)snprintf(path, sizeof(path), "%s/kernel", top);
	pid = mon_warm_start(path);
	if (pid > 0 && waitpid(pid, &st, 0) != pid)
		st = -1;
	tally_check(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 1,
	    "child: no index: exits 1 (%d)", st);
	blob("index", 0);
	(void)snprintf(path, sizeof(path), "%s/kernel/index", top);
	{
		FILE	*f = fopen(path, "w");

		if (f != NULL) {
			(void)fputs(index_text, f);
			(void)fclose(f);
		}
	}
	blob(SHA_FW, 2 * MON_WARM_CHUNK);
	blob(SHA_SCR, 100);
	(void)snprintf(path, sizeof(path), "%s/kernel", top);
	pid = mon_warm_start(path);
	if (pid > 0 && waitpid(pid, &st, 0) != pid)
		st = -1;
	tally_check(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "child: the index's blobs read, the missing ones passed over: "
	    "exits 0 (%d)", st);
}

int
main(void)
{
	char	cmd[128];

	tally_plan(11);
	printf("=== test_mon_warm ===\n");
	(void)snprintf(top, sizeof(top), "%s/swmwarm.XXXXXX",
	    getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
	if (mkdtemp(top) == NULL) {
		printf("  FAIL: no temporary directory\n");
		return (1);
	}
	(void)snprintf(cmd, sizeof(cmd), "%s/kernel", top);
	(void)mkdir(cmd, 0755);
	plan();
	reads();
	child();
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", top);
	(void)system(cmd);
	return (tally_done());
}
