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
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	20

static int	failures;
static int	tests;
static int	skipped;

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

/* The loop device and image the claim legs make, removed on every exit. */
static char	claim_img[] = "/tmp/claim.XXXXXX";
static char	claim_loop[64];

static void
claim_cleanup(void)
{
	char	cmd[128];

	if (claim_loop[0] != '\0') {
		(void)snprintf(cmd, sizeof(cmd), "losetup -d '%s'", claim_loop);
		(void)system(cmd);
		claim_loop[0] = '\0';
	}
	if (claim_img[sizeof(claim_img) - 7] != 'X')
		(void)unlink(claim_img);
}

/*
 * The kernel's word, as root on a partitioned loop device: free, it can
 * be claimed; held -- the whole disk, or (the usual case) one of its
 * partitions, the way a mount or swap holds it -- it cannot.  The holds
 * are exclusive claims that sysfs and the mounts file do not show.
 */
static void
claim_legs(void)
{
	char	 cmd[256], part[80];
	FILE	*pf;
	int	 fd, hold;

	if (atexit(claim_cleanup) != 0)
		err(1, "atexit");
	if ((fd = mkstemp(claim_img)) < 0 || ftruncate(fd, 16 << 20) != 0)
		err(1, "mkstemp");
	(void)close(fd);
	(void)snprintf(cmd, sizeof(cmd), "printf 'label: gpt\\n,\\n' | "
	    "sfdisk -q '%s' > /dev/null && losetup -fP --show '%s'",
	    claim_img, claim_img);
	if ((pf = popen(cmd, "r")) == NULL ||
	    fgets(claim_loop, sizeof(claim_loop), pf) == NULL) {
		if (pf != NULL)
			(void)pclose(pf);
		errx(1, "sfdisk/losetup");
	}
	(void)pclose(pf);
	claim_loop[strcspn(claim_loop, "\n")] = '\0';
	(void)snprintf(part, sizeof(part), "%sp1", claim_loop);
	check(disk_claim(claim_loop) == 0, "a free loop device can be claimed");
	if ((hold = open(claim_loop, O_RDONLY | O_EXCL)) < 0)
		err(1, "hold %s", claim_loop);
	check(disk_claim(claim_loop) == -1,
	    "a disk the kernel holds (an exclusive claim) is refused");
	(void)close(hold);
	check(disk_claim(claim_loop) == 0, "released, it can be claimed again");
	if ((hold = open(part, O_RDONLY | O_EXCL)) < 0)
		err(1, "hold %s", part);
	check(disk_claim(claim_loop) == -1,
	    "a disk whose partition the kernel holds is refused");
	(void)close(hold);
	claim_cleanup();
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

	/* --- block_scan lists the removable, flagged, and not the virtual --- */
	{
		struct blockdev	devs[16];
		int		n = block_scan(sysroot, devs, 16);
		int		saw_nvme = 0, saw_sda = 0, saw_usb = 0, saw_bad = 0;
		int		i;

		for (i = 0; i < n; i++) {
			if (strcmp(devs[i].name, "nvme0n1") == 0)
				saw_nvme = devs[i].is_nvme &&
				    devs[i].size == 1073741824ULL * 512;
			else if (strcmp(devs[i].name, "sda") == 0)
				saw_sda = !devs[i].is_nvme;
			else if (strcmp(devs[i].name, "sdb") == 0)
				saw_usb = devs[i].removable;
			else if (strcmp(devs[i].name, "loop0") == 0)
				saw_bad = 1;
			if (strcmp(devs[i].name, "sdb") != 0 &&
			    devs[i].removable)
				saw_bad = 1;
		}
		check(n == 3, "scan sees the two disks and the USB, not the loop");
		check(saw_usb, "the USB stick is flagged removable, the rest not");
		check(saw_nvme, "the NVMe is tagged nvme with its byte size");
		check(saw_sda, "the SATA disk is not tagged nvme");
		check(!saw_bad, "the virtual device is absent");
	}

	/* --- the rules --- */
	check(resolves_to("largest", 0, "/dev/sda"),
	    "'largest' picks the 1 TiB SATA disk");
	check(resolves_to("largest-nvme", 0, "/dev/nvme0n1"),
	    "'largest-nvme' picks the NVMe even though it is smaller");
	check(resolves_to("only", 0, NULL),
	    "'only' refuses when there is more than one disk");
	check(resolves_to("/dev/sda", 0, "/dev/sda"),
	    "an explicit whole disk is taken");
	check(resolves_to("/dev/whatever", 0, NULL) &&
	    resolves_to("/dev/disk/by-label/swmdata", 0, NULL) &&
	    resolves_to("/dev/sda1", 1, NULL) &&
	    resolves_to("/dev/mapper/swmdata", 1, NULL),
	    "a path that is no scanned whole disk (an alias, a partition, a "
	    "mapper) is refused, forced or not");
	check(resolves_to("nonsense", 0, NULL),
	    "an unknown rule is refused");

	/* A removable disk bigger than all: still no rule picks it. */
	mkdev("sdc", "8589934592", "1", NULL);	/* 4 TiB, removable */
	check(resolves_to("largest", 0, "/dev/sda"),
	    "'largest' passes over a bigger removable disk");
	check(resolves_to("/dev/sdc", 0, "/dev/sdc"),
	    "a removable disk named by path is taken");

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
		check(resolves_to("largest-nvme", 1, NULL),
		    "--force does not take a mounted disk");
		/* An explicit path gets the same blank check now. */
		check(resolves_to("/dev/nvme0n1", 0, NULL),
		    "an explicit mounted path is refused (blank check applies)");
		check(resolves_to("/dev/nvme0n1", 1, NULL),
		    "--force does not take an explicit mounted path");
	}

	/* --- removable, held and empty devices named by path --- */
	{
		char	dir[512];

		mkdev("sde", "30000000", "1", "sde1");	/* a USB stick in use */
		check(resolves_to("/dev/sde", 0, NULL) &&
		    resolves_to("/dev/sde", 1, "/dev/sde"),
		    "a removable disk with partitions needs --force, like any");
		mkdev("sdf", "4000000", "0", NULL);
		(void)snprintf(dir, sizeof(dir), "%s/sdf/holders", sysroot);
		if (mkdir(dir, 0755) != 0)
			err(1, "mkdir %s", dir);
		(void)snprintf(dir, sizeof(dir), "%s/sdf/holders/dm-0",
		    sysroot);
		if (mkdir(dir, 0755) != 0)
			err(1, "mkdir %s", dir);
		check(resolves_to("/dev/sdf", 1, NULL),
		    "a disk another device is built on is refused, even forced");
		mkdev("sdg", "4000000", "0", "sdg1");
		(void)snprintf(dir, sizeof(dir), "%s/sdg/sdg1/holders",
		    sysroot);
		if (mkdir(dir, 0755) != 0)
			err(1, "mkdir %s", dir);
		(void)snprintf(dir, sizeof(dir), "%s/sdg/sdg1/holders/dm-1",
		    sysroot);
		if (mkdir(dir, 0755) != 0)
			err(1, "mkdir %s", dir);
		check(resolves_to("/dev/sdg", 1, NULL),
		    "a disk with a partition in use is refused, even forced");
		mkdev("sdh", "0", "1", NULL);		/* an empty card slot */
		check(resolves_to("/dev/sdh", 1, NULL),
		    "an empty card slot (size 0) is no disk");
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

	/* --- the loop predicate is strict; the exemption is loops only --- */
	check(!disk_is_loop("/dev/loop0p1"),
	    "a loop partition (/dev/loop0p1) is not a loop device");
	check(!disk_is_loop("/dev/loop7junk"),
	    "/dev/loop7junk is not a loop device");
	check(!disk_is_loop("/dev/loop"), "/dev/loop alone is no loop device");
	check(resolves_to("/dev/loop5", 0, "/dev/loop5"),
	    "a loop device named by path is taken (the tests' target)");
	check(resolves_to("/dev/loop0p1", 1, NULL),
	    "a loop partition named by path is refused, even forced");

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

	/* --- a fresh fixture: USB by bus, the model, 'only' on its own --- */
	{
		char	 fx[] = "/tmp/fxblk.XXXXXX";
		char	 em[80], p[256], q[512], cmd[400], *save;
		struct blockdev	 devs[8];
		int	 n, i, usb = -1, sata = -1;

		if (mkdtemp(fx) == NULL)
			err(1, "mkdtemp");
		save = strdup(sysroot);
		if (save == NULL)
			err(1, "strdup");
		(void)snprintf(sysroot, sizeof(sysroot), "%s", fx);
		(void)snprintf(em, sizeof(em), "%s/mounts", fx);
		put(em, "");

		/*
		 * Real /sys/block entries are links into the device tree.  A
		 * USB disk that reports removable 0 (a UAS SSD) is on a usbN
		 * bus; a SATA one is not.
		 */
		(void)snprintf(p, sizeof(p), "%s/devices/pci0/usb2/2-1/sdu",
		    fx);
		(void)snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", p);
		if (system(cmd) != 0)
			errx(1, "%s", cmd);
		(void)snprintf(q, sizeof(q), "%s/size", p);
		put(q, "900000000");
		(void)snprintf(q, sizeof(q), "%s/removable", p);
		put(q, "0");
		(void)snprintf(q, sizeof(q), "%s/sdu", fx);
		if (symlink("devices/pci0/usb2/2-1/sdu", q) != 0)
			err(1, "symlink");
		(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata1/sdv", fx);
		(void)snprintf(cmd, sizeof(cmd), "mkdir -p '%s/device'", p);
		if (system(cmd) != 0)
			errx(1, "%s", cmd);
		(void)snprintf(q, sizeof(q), "%s/size", p);
		put(q, "100000000");
		(void)snprintf(q, sizeof(q), "%s/removable", p);
		put(q, "0");
		(void)snprintf(q, sizeof(q), "%s/device/model", p);
		put(q, "Samsung SSD 870  \n");
		(void)snprintf(q, sizeof(q), "%s/sdv", fx);
		if (symlink("devices/pci0/ata1/sdv", q) != 0)
			err(1, "symlink");

		n = block_scan(fx, devs, 8);
		for (i = 0; i < n; i++) {
			if (strcmp(devs[i].name, "sdu") == 0)
				usb = i;
			if (strcmp(devs[i].name, "sdv") == 0)
				sata = i;
		}
		check(n == 2 && usb >= 0 && sata >= 0 && devs[usb].removable &&
		    !devs[sata].removable,
		    "a disk on a USB bus is removable though its flag says 0");
		check(sata >= 0 &&
		    strcmp(devs[sata].model, "Samsung SSD 870") == 0 &&
		    usb >= 0 && devs[usb].model[0] == '\0',
		    "the model is read and trimmed; none is \"\"");
		check(disk_resolve("largest", 0, fx, em) != NULL &&
		    resolves_to("largest", 0, "/dev/sdv"),
		    "'largest' passes over a bigger USB disk to the SATA one");
		check(resolves_to("only", 0, "/dev/sdv"),
		    "'only' counts the one fixed disk, not the USB one");
		mkdev("sdw", "100000000", "0", NULL);
		check(resolves_to("only", 0, NULL),
		    "'only' refuses two fixed disks");

		/* An SD card in a native slot: removable 0, but type SD. */
		mkdev("mmcblk0", "60000000", "0", NULL);
		(void)snprintf(p, sizeof(p), "%s/mmcblk0/device", fx);
		if (mkdir(p, 0755) != 0)
			err(1, "mkdir %s", p);
		(void)snprintf(q, sizeof(q), "%s/type", p);
		put(q, "SD\n");
		(void)snprintf(q, sizeof(q), "%s/model", p);
		put(q, "SD\x1b[2Jcard\n");	/* an escape, from the device */
		n = block_scan(fx, devs, 8);
		for (i = 0, usb = -1; i < n; i++)
			if (strcmp(devs[i].name, "mmcblk0") == 0)
				usb = i;
		check(usb >= 0 && devs[usb].removable,
		    "an SD card (device/type SD) is removable");
		check(usb >= 0 && strcmp(devs[usb].model, "SD?[2Jcard") == 0,
		    "a model's control bytes are shown as '?'");
		check(block_scan(fx, devs, 1) == 1,
		    "a scan stops at its cap (and says so)");

		(void)snprintf(sysroot, sizeof(sysroot), "%s", save);
		free(save);
		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", fx);
		(void)system(cmd);
	}

	/* --- the kernel's word: an exclusive open (root, loop devices) --- */
	if (geteuid() != 0) {
		printf("  SKIP: disk_claim needs root (loop devices)\n");
		skipped++;
	} else
		claim_legs();
	check(disk_claim("/dev/swm-no-such-disk") == -1,
	    "a disk that is not there cannot be claimed");

	printf("--- %d/%d passed, %d skipped ---\n", tests - failures, tests,
	    skipped);
	if (skipped > 0 && getenv("FAIL_ON_SKIP") != NULL &&
	    strcmp(getenv("FAIL_ON_SKIP"), "1") == 0)
		return (1);
	return (failures > 0 ? 1 : 0);
}
