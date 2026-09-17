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
 * test_disk — disk selection against a fixture /sys/block.  A fake tree
 * of block devices (each with a size and a removable flag, some with
 * partition children) plus a fake mounts file drive block_scan and
 * disk_resolve: the rules pick the right device, virtual and removable
 * devices are ignored, and a rule refuses a disk that already holds data
 * unless it is forced.  Links disk.c alone; the run sits under a
 * watchdog.
 */

#include "installer/install.h"

#include <sys/stat.h>

#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	20

static int	failures;
static int	tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

static char	 sysroot[] = "/tmp/sysblock.XXXXXX";
static char	 mounts[64];

static void
put(const char *path, const char *text)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL)
		err(1, "fopen %s", path);
	if (fputs(text, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);
}

/* Create sysroot/<name>/{size,removable} and any partition child dirs. */
static void
mkdev(const char *name, const char *sectors, const char *removable,
    const char *part)
{
	char	dir[256], path[320];

	if (snprintf(dir, sizeof(dir), "%s/%s", sysroot, name) >=
	    (int)sizeof(dir))
		errx(1, "name too long");
	if (mkdir(dir, 0755) != 0)
		err(1, "mkdir %s", dir);
	(void)snprintf(path, sizeof(path), "%s/size", dir);
	put(path, sectors);
	(void)snprintf(path, sizeof(path), "%s/removable", dir);
	put(path, removable);
	if (part != NULL) {
		(void)snprintf(path, sizeof(path), "%s/%s", dir, part);
		if (mkdir(path, 0755) != 0)
			err(1, "mkdir %s", path);
	}
}

static int
resolves_to(const char *rule, int force, const char *want)
{
	char	*got = disk_resolve(rule, force, sysroot, mounts);
	int	 ok;

	if (got == NULL)
		return (want == NULL);
	ok = want != NULL && strcmp(got, want) == 0;
	free(got);
	return (ok);
}

int
main(void)
{
	struct sigaction	sa;
	char			mpath[64];

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	if (mkdtemp(sysroot) == NULL)
		err(1, "mkdtemp");

	/* An empty mounts file, for the not-mounted cases. */
	(void)snprintf(mounts, sizeof(mounts), "%s/mounts", sysroot);
	put(mounts, "");

	/*
	 * Two real disks -- a 512 GiB NVMe and a 1 TiB SATA -- plus the
	 * kinds of thing a rule must ignore: a removable USB stick and a
	 * loop device.  Sizes are in 512-byte sectors.
	 */
	mkdev("nvme0n1", "1073741824", "0", NULL);	/* 512 GiB */
	mkdev("sda",     "2147483648", "0", NULL);	/* 1 TiB   */
	mkdev("sdb",     "30000000",   "1", NULL);	/* USB, removable */
	mkdev("loop0",   "20000",      "0", NULL);	/* virtual */

	/* --- block_scan ignores the removable and the virtual --- */
	{
		struct blockdev	devs[16];
		int		n = block_scan(sysroot, devs, 16);
		int		saw_nvme = 0, saw_sda = 0, saw_bad = 0, i;

		for (i = 0; i < n; i++) {
			if (strcmp(devs[i].name, "nvme0n1") == 0)
				saw_nvme = devs[i].is_nvme &&
				    devs[i].size == 1073741824ULL * 512;
			else if (strcmp(devs[i].name, "sda") == 0)
				saw_sda = !devs[i].is_nvme;
			else if (strcmp(devs[i].name, "sdb") == 0 ||
			    strcmp(devs[i].name, "loop0") == 0)
				saw_bad = 1;
		}
		check(n == 2, "scan sees two real disks, not the USB or loop");
		check(saw_nvme, "the NVMe is tagged nvme with its byte size");
		check(saw_sda, "the SATA disk is not tagged nvme");
		check(!saw_bad, "the removable and virtual devices are absent");
	}

	/* --- the rules --- */
	check(resolves_to("largest", 0, "/dev/sda"),
	    "'largest' picks the 1 TiB SATA disk");
	check(resolves_to("largest-nvme", 0, "/dev/nvme0n1"),
	    "'largest-nvme' picks the NVMe even though it is smaller");
	check(resolves_to("only", 0, NULL),
	    "'only' refuses when there is more than one disk");
	check(resolves_to("/dev/whatever", 0, "/dev/whatever"),
	    "an explicit /dev path is taken as-is");
	check(resolves_to("nonsense", 0, NULL),
	    "an unknown rule is refused");

	/* --- 'only' resolves with exactly one eligible disk --- */
	{
		char	dir[256];

		/* Remove the SATA disk so only the NVMe remains eligible. */
		(void)snprintf(dir, sizeof(dir), "%s/sda/size", sysroot);
		(void)unlink(dir);
		(void)snprintf(dir, sizeof(dir), "%s/sda/removable", sysroot);
		(void)unlink(dir);
		(void)snprintf(dir, sizeof(dir), "%s/sda", sysroot);
		(void)rmdir(dir);
		check(resolves_to("only", 0, "/dev/nvme0n1"),
		    "'only' resolves to the single remaining disk");
	}

	/* --- blank check: partitions (vdb is now the largest) --- */
	mkdev("vdb", "3000000000", "0", "vdb1");	/* has a partition */
	check(resolves_to("largest", 0, NULL),
	    "a disk with partitions is refused by a rule");
	check(resolves_to("largest", 1, "/dev/vdb"),
	    "--force takes the disk with partitions anyway");

	/* --- blank check: mounted, and the explicit-path guard (HIGH-3) --- */
	{
		(void)snprintf(mpath, sizeof(mpath), "%s/mounts", sysroot);
		put(mpath, "/dev/nvme0n1p1 / xfs rw 0 0\n");
		check(resolves_to("largest-nvme", 0, NULL),
		    "a disk with a mounted filesystem is refused by a rule");
		check(resolves_to("largest-nvme", 1, "/dev/nvme0n1"),
		    "--force takes the mounted disk anyway");
		/* An explicit path gets the same blank check now. */
		check(resolves_to("/dev/nvme0n1", 0, NULL),
		    "an explicit mounted path is refused (blank check applies)");
		check(resolves_to("/dev/nvme0n1", 1, "/dev/nvme0n1"),
		    "--force takes the explicit mounted path");
	}

	/* --- mount prefix collision: nvme0n1 vs nvme0n10p1 --- */
	{
		/* A different disk's partition is mounted; ours is not. */
		put(mpath, "/dev/nvme0n10p1 / xfs rw 0 0\n");
		check(resolves_to("/dev/nvme0n1", 0, "/dev/nvme0n1"),
		    "nvme0n1 is not seen as mounted by nvme0n10p1 (no collision)");
		/* sda vs sda1 boundary: a true partition still counts. */
		put(mpath, "/dev/nvme0n1p1 / xfs rw 0 0\n");
		check(resolves_to("/dev/nvme0n1", 0, NULL),
		    "nvme0n1 IS seen as mounted by its own partition nvme0n1p1");
		put(mpath, "");			/* clear for later cases */
	}

	/* --- the loop-device guard predicate --- */
	check(disk_is_loop("/dev/loop0"), "/dev/loop0 is a loop device");
	check(disk_is_loop("/dev/loop12"), "/dev/loop12 is a loop device");
	check(!disk_is_loop("/dev/nvme1n1"), "a real NVMe is not a loop");
	check(!disk_is_loop("/dev/sda"), "a real SATA disk is not a loop");
	check(!disk_is_loop("/dev/loopcontrol"),
	    "/dev/loop with no digit is not a loop device");

	/* --- tie-break and empty scan, in a fresh fixture --- */
	{
		char	 tb[] = "/tmp/tieblk.XXXXXX";
		char	 empty[] = "/tmp/emptyblk.XXXXXX";
		char	 em[80], cmd[400], *save, *got;

		if (mkdtemp(tb) == NULL)
			err(1, "mkdtemp");
		(void)snprintf(em, sizeof(em), "%s/mounts", tb);
		put(em, "");

		/* Two same-size disks; the lexicographically smaller wins. */
		save = strdup(sysroot);		/* mkdev writes under sysroot */
		if (save == NULL)
			err(1, "strdup");
		(void)snprintf(sysroot, sizeof(sysroot), "%s", tb);
		mkdev("sdz", "1000000", "0", NULL);
		mkdev("sdb", "1000000", "0", NULL);
		(void)snprintf(sysroot, sizeof(sysroot), "%s", save);
		free(save);

		got = disk_resolve("largest", 0, tb, em);
		check(got != NULL && strcmp(got, "/dev/sdb") == 0,
		    "a size tie breaks to the smaller name (sdb < sdz)");
		free(got);

		/* An empty /sys/block resolves no disk for a rule. */
		if (mkdtemp(empty) == NULL)
			err(1, "mkdtemp");
		(void)snprintf(em, sizeof(em), "%s/mounts", empty);
		put(em, "");
		check(disk_resolve("largest", 0, empty, em) == NULL,
		    "an empty /sys/block resolves no disk");

		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s' '%s'",
		    tb, empty, sysroot);
		(void)system(cmd);
	}

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
