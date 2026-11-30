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
 * unless it is forced; a disk's size is read from the same tree.  As
 * root, on loop devices, disk_claim holds a free disk open and locked and
 * refuses a held or locked one, and a partition is the held disk's only
 * by the kernel.  Links disk.c alone; the run sits under a watchdog.
 */

#include "installer/install.h"
#include "lib/libcompat/le.h"
#include "lib/libkeys/keys.h"
#include "tally.h"

#include <sys/file.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	60	/* the lock legs wait out 5 s tries */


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

/*
 * A partition at sysroot-relative dir (its sysfs entry, its uevent naming
 * its GPT name, or none), and with label, its node under dev: a FAT32
 * boot sector labelled so, as mkfs.vfat -F 32 -n writes it.
 */
static void
mkpart(const char *dir, const char *gptname, const char *dev,
    const char *label)
{
	unsigned char	 sb[512];
	char		 p[600];
	FILE		*f;

	if (mkdir(dir, 0755) != 0)
		err(1, "mkdir %s", dir);
	(void)snprintf(p, sizeof(p), "%s/uevent", dir);
	if (gptname != NULL) {
		char	ev[200];

		(void)snprintf(ev, sizeof(ev), "MAJOR=8\nPARTN=1\n"
		    "PARTNAME=%s\n", gptname);
		put(p, ev);
	} else
		put(p, "MAJOR=8\nPARTN=1\n");
	if (label == NULL)
		return;
	memset(sb, 0, sizeof(sb));
	memcpy(sb + 82, "FAT32   ", 8);
	memset(sb + 71, ' ', 11);
	memcpy(sb + 71, label, strlen(label));
	sb[510] = 0x55;
	sb[511] = 0xaa;
	if ((f = fopen(dev, "w")) == NULL)
		err(1, "fopen %s", dev);
	if (fwrite(sb, sizeof(sb), 1, f) != 1 || fclose(f) != 0)
		err(1, "write %s", dev);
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
	char	*got = disk_resolve(rule, force, sysroot, mounts, NULL);
	int	 ok;

	if (got == NULL)
		return (want == NULL);
	ok = want != NULL && strcmp(got, want) == 0;
	free(got);
	return (ok);
}

/* The loop devices and image the claim legs make, removed on every exit. */
static char	claim_img[] = "/tmp/claim.XXXXXX";
static char	claim_loop[64], other_loop[64];

static void
claim_cleanup(void)
{
	char	cmd[128];

	if (claim_loop[0] != '\0') {
		(void)snprintf(cmd, sizeof(cmd), "losetup -d '%s'", claim_loop);
		(void)system(cmd);
		claim_loop[0] = '\0';
	}
	if (other_loop[0] != '\0') {
		(void)snprintf(cmd, sizeof(cmd), "losetup -d '%s'", other_loop);
		(void)system(cmd);
		other_loop[0] = '\0';
	}
	if (claim_img[sizeof(claim_img) - 7] != 'X')
		(void)unlink(claim_img);
}

/*
 * The watchdog fired: the claim legs' loop devices and image go too (a
 * death by the signal itself would skip atexit), then a failure.
 */
static void
watchdog(int sig)
{
	(void)sig;
	(void)write(STDOUT_FILENO, "  FAIL: the watchdog fired\n", 27);
	claim_cleanup();
	_exit(1);
}

/* The image on a new loop device, its partitions scanned, into dev. */
static void
loop_on(char *dev, size_t cap)
{
	char	 cmd[128];
	FILE	*pf;

	(void)snprintf(cmd, sizeof(cmd), "losetup -fP --show '%s'", claim_img);
	if ((pf = popen(cmd, "r")) == NULL || fgets(dev, (int)cap, pf) ==
	    NULL) {
		if (pf != NULL)
			(void)pclose(pf);
		errx(1, "losetup");
	}
	(void)pclose(pf);
	dev[strcspn(dev, "\n")] = '\0';
}

/*
 * The kernel's word, as root on a partitioned loop device: free, it can
 * be claimed, and the claim is the disk held open and locked; held -- the
 * whole disk, or (the usual case) one of its partitions, the way a mount
 * or swap holds it -- or locked by another claim, it cannot.  The holds
 * are exclusive claims that sysfs and the mounts file do not show.  Then
 * a partition is the held disk's only by the kernel: its number and its
 * parent, not its name -- the same image on a second loop device has a
 * partition 1 that is not this disk's.
 */
static void
claim_legs(void)
{
	struct stat	 d, h, psb;
	unsigned long long start = 0, size = 0, seq, oseq;
	char		 beside[80], cmd[256], opart[80], part[80];
	int		 fd, hold, c, c2, reg;

	if (atexit(claim_cleanup) != 0)
		err(1, "atexit");
	if ((fd = mkstemp(claim_img)) < 0 || ftruncate(fd, 16 << 20) != 0)
		err(1, "mkstemp");
	(void)close(fd);
	(void)snprintf(cmd, sizeof(cmd), "printf 'label: gpt\\n"
	    "name=fixture\\n' | sfdisk -q '%s' > /dev/null", claim_img);
	if (system(cmd) != 0)
		errx(1, "sfdisk");
	loop_on(claim_loop, sizeof(claim_loop));
	(void)snprintf(part, sizeof(part), "%sp1", claim_loop);
	seq = disk_seq(NULL, claim_loop);
	tally_check(seq != 0, "a disk has a sequence number (diskseq)");

	c = disk_claim(claim_loop, seq, DISK_CLAIM_LOCK);
	tally_check(c >= 0 && fstat(c, &h) == 0 && stat(claim_loop, &d) == 0 &&
	    h.st_rdev == d.st_rdev, "a free loop device is claimed: its fd");
	if ((hold = open(claim_loop, O_RDONLY | O_CLOEXEC)) < 0)
		err(1, "%s", claim_loop);
	tally_check(flock(hold, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK,
	    "the claim holds the disk locked");
	(void)close(hold);
	tally_check(disk_claim(claim_loop, seq, DISK_CLAIM_LOCK) == -1,
	    "a disk another claim holds locked is refused");
	c2 = disk_claim(claim_loop, seq, 0);
	tally_check(c2 >= 0, "unlocked, the claim does not wait on the lock");
	if (c2 >= 0)
		(void)close(c2);

	tally_check(disk_part_extent(c, part, 1, NULL, &start, &size) == 0 &&
	    start == 2048 && size > 0 && size < 32768 &&
	    disk_part_extent(c, part, 1, "fixture", &start, &size) == 0,
	    "partition 1's extent: its start and size, in sectors, by its "
	    "number, and by its GPT name");
	tally_check(stat(part, &psb) == 0 && disk_part_beside(psb.st_rdev,
	    "fixture", beside, sizeof(beside)) == 0 && strcmp(beside, part) ==
	    0 && disk_part_beside(psb.st_rdev, "no such name", beside,
	    sizeof(beside)) == -1, "the partition beside one by its GPT name: "
	    "its node; none of that name: none");
	tally_check(disk_part_of(c, part, 1, start, size) == 1 &&
	    disk_part_of(c, part, 1, start, 0) == 1,
	    "its partition 1 is the held disk's, where it lies, by the kernel");
	tally_check(disk_part_of(c, part, 1, start + 8, size) == 0 &&
	    disk_part_of(c, part, 1, start, size - 8) == 0,
	    "a partition 1 elsewhere, or of another size, is not the one");
	tally_check(disk_part_of(c, part, 2, start, 0) == 0,
	    "its partition 1 is not the held disk's partition 2");
	tally_check(disk_part_of(c, claim_loop, 1, 0, 0) == 0 &&
	    disk_part_of(c, "/dev/null", 1, 0, 0) == 0 &&
	    disk_part_of(c, "/dev/swm-no-such-part", 1, 0, 0) == 0,
	    "the disk itself, a char device, nothing: not partitions of it");
	if ((reg = open(claim_img, O_RDONLY | O_CLOEXEC)) < 0)
		err(1, "%s", claim_img);
	tally_check(disk_part_of(reg, part, 1, start, 0) == 0 &&
	    disk_part_extent(reg, part, 1, NULL, &start, &size) == -1,
	    "a disk fd that is not a block device holds no partitions");
	(void)close(reg);
	loop_on(other_loop, sizeof(other_loop));
	(void)snprintf(opart, sizeof(opart), "%sp1", other_loop);
	tally_check(disk_part_of(c, opart, 1, 2048, 0) == 0,
	    "another disk's partition 1 (the same image) is not the held one's");
	tally_check(disk_part_extent(c, opart, 1, NULL, &start, &size) == -1 &&
	    disk_part_extent(c, claim_loop, 1, NULL, &start, &size) == -1 &&
	    disk_part_extent(c, part, 2, NULL, &start, &size) == -1 &&
	    disk_part_extent(c, part, 1, "no such name", &start, &size) == -1,
	    "no extent for another disk's partition, the disk itself, another "
	    "number or another GPT name");
	tally_check(disk_bytes(NULL, claim_loop) == 16 << 20,
	    "the disk's size, from /sys/block");
	(void)close(c);

	c = disk_claim(claim_loop, seq, DISK_CLAIM_LOCK);
	tally_check(c >= 0, "released, it can be claimed again");
	if (c >= 0)
		(void)close(c);
	oseq = disk_seq(NULL, other_loop);
	tally_check(oseq != 0 && oseq != seq &&
	    disk_claim(claim_loop, oseq, DISK_CLAIM_LOCK) == -1 &&
	    disk_claim(claim_loop, 0, DISK_CLAIM_LOCK) == -1,
	    "not the disk chosen (another's diskseq, or none): refused");
	if ((hold = open(claim_loop, O_RDONLY | O_EXCL)) < 0)
		err(1, "hold %s", claim_loop);
	tally_check(disk_claim(claim_loop, seq, DISK_CLAIM_LOCK) == -1,
	    "a disk the kernel holds (an exclusive claim) is refused");
	(void)close(hold);
	if ((hold = open(part, O_RDONLY | O_EXCL)) < 0)
		err(1, "hold %s", part);
	tally_check(disk_claim(claim_loop, seq, DISK_CLAIM_LOCK) == -1,
	    "a disk whose partition the kernel holds is refused");
	(void)close(hold);
	c2 = disk_claim(other_loop, oseq, DISK_CLAIM_LOCK);
	tally_check(c2 >= 0,
	    "the second loop device on the image is its own disk");
	if (c2 >= 0)
		(void)close(c2);
	/* Attached again, the same image is a new disk: a new diskseq. */
	(void)snprintf(cmd, sizeof(cmd), "losetup -d '%s'", claim_loop);
	if (system(cmd) != 0)
		errx(1, "losetup -d");
	loop_on(claim_loop, sizeof(claim_loop));
	tally_check(disk_seq(NULL, claim_loop) > oseq &&
	    disk_claim(claim_loop, seq, DISK_CLAIM_LOCK) == -1,
	    "a loop device attached again is not the disk that was chosen");
	claim_cleanup();
}

/*
 * A partition at sysroot-relative dir and its node dev: a LUKS header of
 * version v (1 or 2) and the uuid given, as cryptsetup luksFormat --uuid
 * writes it.
 */
static void
mkluks(const char *dir, const char *dev, const char *uuid, int v)
{
	unsigned char	 hdr[512];
	FILE		*f;

	mkpart(dir, NULL, dev, NULL);
	memset(hdr, 0, sizeof(hdr));
	memcpy(hdr, "LUKS\xba\xbe", 6);
	hdr[7] = (unsigned char)v;
	memcpy(hdr + 168, uuid, strlen(uuid));
	if ((f = fopen(dev, "w")) == NULL)
		err(1, "fopen %s", dev);
	if (fwrite(hdr, sizeof(hdr), 1, f) != 1 || fclose(f) != 0)
		err(1, "write %s", dev);
}

#define LU_ROOT		"0123abcd-0000-4000-8000-00000000beef"
#define LU_OTHER	"fedc4321-0000-4000-8000-00000000cafe"
#define LU_ONE		"11111111-0000-4000-8000-000000000001"

/*
 * byol's root on its ESP's disk sdv (disk_luks_part): the partition of
 * the uuid pinned, whatever its number, in either case; a LUKS
 * container of another uuid beside it never; another disk's (sdy, a
 * second byol's) never, of the same uuid too: sdv alone is read; a
 * LUKS1 header's uuid as a LUKS2's; two of the uuid on the one disk (a
 * copy) none.
 */
static void
luks_tests(const char *fx, const char *dv)
{
	char	disk[400], ydisk[400], p[600], q[600], want[600], dev[600];

	(void)snprintf(disk, sizeof(disk), "%s/devices/pci0/ata1/sdv", fx);
	(void)snprintf(p, sizeof(p), "%s/sdv3", disk);
	(void)snprintf(q, sizeof(q), "%s/sdv3", dv);
	mkluks(p, q, LU_OTHER, 2);
	(void)snprintf(p, sizeof(p), "%s/sdv4", disk);
	(void)snprintf(q, sizeof(q), "%s/sdv4", dv);
	mkluks(p, q, LU_ROOT, 2);
	(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata2/sdy/sdy2", fx);
	(void)snprintf(q, sizeof(q), "%s/sdy2", dv);
	mkluks(p, q, "aaaaaaaa-0000-4000-8000-000000000001", 2);

	(void)snprintf(want, sizeof(want), "%s/sdv4", dv);
	tally_check(disk_luks_part(disk, dv, LU_ROOT, dev, sizeof(dev)) ==
	    0 && strcmp(dev, want) == 0,
	    "byol's root: the partition of the uuid pinned, not the last");
	tally_check(disk_luks_part(disk, dv,
	    "0123ABCD-0000-4000-8000-00000000BEEF", dev, sizeof(dev)) == 0 &&
	    strcmp(dev, want) == 0, "byol's root: the uuid in capitals too");
	tally_check(disk_luks_part(disk, dv,
	    "aaaaaaaa-0000-4000-8000-000000000001", dev, sizeof(dev)) == -1 &&
	    disk_luks_part(disk, dv, LU_ROOT, dev, 8) == -1,
	    "byol's root: another disk's never; a name too long, none");
	(void)snprintf(ydisk, sizeof(ydisk), "%s/devices/pci0/ata2/sdy", fx);
	(void)snprintf(p, sizeof(p), "%s/sdy3", ydisk);
	(void)snprintf(q, sizeof(q), "%s/sdy3", dv);
	mkluks(p, q, LU_ROOT, 2);
	tally_check(disk_luks_part(disk, dv, LU_ROOT, dev, sizeof(dev)) ==
	    0 && strcmp(dev, want) == 0,
	    "byol's root: the same uuid on another disk, never read");
	(void)snprintf(p, sizeof(p), "%s/sdy4", ydisk);
	(void)snprintf(q, sizeof(q), "%s/sdy4", dv);
	mkluks(p, q, LU_ONE, 1);
	(void)snprintf(want, sizeof(want), "%s/sdy4", dv);
	tally_check(disk_luks_part(ydisk, dv, LU_ONE, dev, sizeof(dev)) ==
	    0 && strcmp(dev, want) == 0,
	    "byol's root: a LUKS1 header's uuid");
	(void)snprintf(p, sizeof(p), "%s/sdv5", disk);
	(void)snprintf(q, sizeof(q), "%s/sdv5", dv);
	mkluks(p, q, LU_ROOT, 2);
	tally_check(disk_luks_part(disk, dv, LU_ROOT, dev, sizeof(dev)) ==
	    -1, "byol's root: two of the uuid on its disk, none taken");
}

/* esp_pick's kind: sdv1 a dom0's, any other a byol's. */
static const char *
fake_kind(const char *part, void *arg)
{
	size_t	n = strlen(part);

	(void)arg;
	return (n >= 4 && strcmp(part + n - 4, "sdv1") == 0 ? "dom0" : "byol");
}

/* pick's answers, a line each, and where its questions go. */
static const char	*pick_in;
static FILE		*pick_out;

/*
 * esp_pick's ask, as ask_line asks: the question and its default on
 * pick_out, the next line of pick_in, Enter the default; NULL at its end.
 */
static char *
pick_ask(const char *prompt, const char *def)
{
	size_t	 n;
	char	*s;

	fprintf(pick_out, "%s [%s] ", prompt, def);
	if (*pick_in == '\0')
		return (NULL);
	n = strcspn(pick_in, "\n");
	if ((s = n == 0 ? strdup(def) : strndup(pick_in, n)) == NULL)
		err(1, "strdup");
	pick_in += n + (pick_in[n] == '\n');
	return (s);
}

/* esp_pick's disk, label and want, the tests' own: update's by default. */
static const char	*pick_disk, *pick_label = "Which install?", *pick_want;

/* <in>: esp_pick on fx with a second ESP; its rc, dev, out. */
static int
pick(const char *fx, const char *dv, const char *in, char *dev,
    size_t cap, char *out, size_t ocap)
{
	FILE	*fo;
	size_t	 n;
	int	 rc;

	if ((fo = tmpfile()) == NULL)
		err(1, "tmpfile");
	pick_in = in;
	pick_out = fo;
	dev[0] = '\0';
	rc = esp_pick(fx, dv, pick_disk, in != NULL ? pick_ask : NULL,
	    pick_label, fo, fake_kind, NULL, pick_want, dev, cap);
	rewind(fo);
	n = fread(out, 1, ocap - 1, fo);
	out[n] = '\0';
	(void)fclose(fo);
	return (rc);
}

/*
 * The ESP to update: one taken; a second disk's (sdy1, a byol's beside
 * sdv1, a dom0's): refused with no terminal; on one, listed with its
 * disk, size, bus, model and kind, and asked: a name not listed asked
 * again, /dev/ and a name taken, Enter the first, the end refused;
 * add's label and its default by kind; one disk's ESP alone.
 */
static void
esp_tests(const char *fx, const char *dv)
{
	char	p[400], q[600], want[600], dev[600], out[4096];
	int	rc;

	rc = pick(fx, dv, NULL, dev, sizeof(dev), out, sizeof(out));
	(void)snprintf(want, sizeof(want), "%s/sdv1", dv);
	tally_check(rc == 0 && strcmp(dev, want) == 0 && out[0] == '\0',
	    "one ESP: taken, nothing asked");
	(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata2/sdy", fx);
	(void)snprintf(q, sizeof(q), "mkdir -p '%s/device'", p);
	if (system(q) != 0)
		errx(1, "%s", q);
	(void)snprintf(q, sizeof(q), "%s/size", p);
	put(q, "200000000");
	(void)snprintf(q, sizeof(q), "%s/removable", p);
	put(q, "0");
	(void)snprintf(q, sizeof(q), "%s/device/model", p);
	put(q, "WD Blue\n");
	(void)snprintf(q, sizeof(q), "%s/sdy", fx);
	if (symlink("devices/pci0/ata2/sdy", q) != 0)
		err(1, "symlink");
	(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata2/sdy/sdy1", fx);
	(void)snprintf(q, sizeof(q), "%s/sdy1", dv);
	mkpart(p, "EFI System", q, "ESP");
	rc = pick(fx, dv, NULL, dev, sizeof(dev), out, sizeof(out));
	tally_check(rc == -2 && out[0] == '\0',
	    "two ESPs, no terminal: refused, nothing asked");
	rc = pick(fx, dv, "bogus\n/dev/sdy1\n", dev, sizeof(dev), out,
	    sizeof(out));
	(void)snprintf(want, sizeof(want), "%s/sdy1", dv);
	if (!tally_check(rc == 0 && strcmp(dev, want) == 0 &&
	    strstr(out, "sdv1       sdv") != NULL &&
	    strstr(out, "Samsung SSD 870") != NULL &&
	    strstr(out, " dom0\n") != NULL &&
	    strstr(out, "sdy1       sdy") != NULL &&
	    strstr(out, "WD Blue") != NULL && strstr(out, " byol\n") != NULL &&
	    strstr(out, "Which install? [sdv1] 'bogus' is not an answer. "
	    "Type sdv1 or sdy1.\n") != NULL,
	    "two ESPs on a terminal: listed, kind each; one not listed "
	    "asked again, /dev/sdy1 taken"))
		printf("%s", out);
	rc = pick(fx, dv, "\n", dev, sizeof(dev), out, sizeof(out));
	(void)snprintf(want, sizeof(want), "%s/sdv1", dv);
	tally_check(rc == 0 && strcmp(dev, want) == 0,
	    "two ESPs: Enter takes the first, by name");
	rc = pick(fx, dv, "", dev, sizeof(dev), out, sizeof(out));
	tally_check(rc == -2, "two ESPs: the end of input takes none");
	/* add's: its label, dom0's the default (here byol's, sdy1). */
	pick_label = "Which install to add to?";
	pick_want = "byol";
	rc = pick(fx, dv, "\n", dev, sizeof(dev), out, sizeof(out));
	(void)snprintf(want, sizeof(want), "%s/sdy1", dv);
	if (!tally_check(rc == 0 && strcmp(dev, want) == 0 &&
	    strstr(out, "Which install to add to? [sdy1] ") != NULL &&
	    strstr(out, "Which install?") == NULL,
	    "two ESPs, want byol: asked as add asks, Enter takes byol's"))
		printf("%s", out);
	/* swmdata open on sdy: its disk's ESP alone, nothing asked. */
	pick_disk = "sdy";
	rc = pick(fx, dv, "", dev, sizeof(dev), out, sizeof(out));
	tally_check(rc == 0 && strcmp(dev, want) == 0 && out[0] == '\0',
	    "two ESPs, one disk's: taken, nothing asked");
	pick_disk = "sdx";
	rc = pick(fx, dv, "", dev, sizeof(dev), out, sizeof(out));
	tally_check(rc == -1 && out[0] == '\0',
	    "two ESPs, a disk with none: none, nothing asked");
	pick_disk = pick_want = NULL;
	pick_label = "Which install?";
	/*
	 * A byol's ESP first by name (sda1, before dom0's sdv1): a dom0
	 * command's default dom0's, a byol command's byol's; taken out after.
	 */
	(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata3/sda", fx);
	(void)snprintf(q, sizeof(q), "mkdir -p '%s/device'", p);
	if (system(q) != 0)
		errx(1, "%s", q);
	(void)snprintf(q, sizeof(q), "%s/size", p);
	put(q, "200000000");
	(void)snprintf(q, sizeof(q), "%s/removable", p);
	put(q, "0");
	(void)snprintf(q, sizeof(q), "%s/sda", fx);
	if (symlink("devices/pci0/ata3/sda", q) != 0)
		err(1, "symlink");
	(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata3/sda/sda1", fx);
	(void)snprintf(q, sizeof(q), "%s/sda1", dv);
	mkpart(p, "EFI System", q, "ESP");
	pick_want = "dom0";
	rc = pick(fx, dv, "\n", dev, sizeof(dev), out, sizeof(out));
	(void)snprintf(want, sizeof(want), "%s/sdv1", dv);
	if (!tally_check(rc == 0 && strcmp(dev, want) == 0 &&
	    strstr(out, "Which install? [sdv1] ") != NULL,
	    "byol's ESP first by name: a dom0 command's Enter takes dom0's"))
		printf("%s", out);
	pick_want = "byol";
	rc = pick(fx, dv, "\n", dev, sizeof(dev), out, sizeof(out));
	(void)snprintf(want, sizeof(want), "%s/sda1", dv);
	tally_check(rc == 0 && strcmp(dev, want) == 0 &&
	    strstr(out, "Which install? [sda1] ") != NULL,
	    "byol's ESP first by name: a byol command's Enter takes byol's");
	pick_want = NULL;
	(void)snprintf(q, sizeof(q), "rm -rf '%s/devices/pci0/ata3' '%s/sda' "
	    "'%s/sda1'", fx, fx, dv);
	if (system(q) != 0)
		errx(1, "%s", q);
}


#define GPT_IMG		65536	/* a test image, 128 sectors */
#define GPT_LAST	127	/* its last LBA */

/*
 * A GPT_IMG disk image at path, a GPT header at hlba as given: its
 * entries at lba, n of them, each esz bytes; entry 1 the GUID 00..0f,
 * entry 0 empty.
 */
static void
gpt_image(const char *path, uint64_t hlba, uint64_t lba, uint32_t n,
    uint32_t esz)
{
	uint8_t	img[GPT_IMG], *h = img + hlba * 512;
	int	fd;
	size_t	i;

	memset(img, 0, sizeof(img));
	memcpy(h, "EFI PART", 8);
	le_put64(h + 24, hlba);
	le_put64(h + 72, lba);
	le_put32(h + 80, n);
	le_put32(h + 84, esz);
	for (i = 0; i < 16; i++)
		img[1024 + 128 + GPT_ENTRY_UNIQUE + i] = (uint8_t)i;
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0 ||
	    write(fd, img, sizeof(img)) != (ssize_t)sizeof(img) ||
	    close(fd) != 0)
		err(1, "%s", path);
}

static int	gpt_seen;	/* gpt_count's entries walked */

/* disk_gpt's walk: counts the entries; 1 at one whose GUID opens 00 01. */
static int
gpt_count(const uint8_t *ent, const void *arg)
{
	(void)arg;
	gpt_seen++;
	return (ent[GPT_ENTRY_UNIQUE] == 0 && ent[GPT_ENTRY_UNIQUE + 1] == 1);
}

/* disk_gpt's walk: 1 at the entry named swmdata whose GUID is arg's. */
static int
gpt_named(const uint8_t *ent, const void *arg)
{
	uint8_t	v[KEYS_CONFIG_PART_LEN];
	size_t	i;

	keys_guid_text(ent + GPT_ENTRY_UNIQUE, v);
	for (i = 0; i < sizeof("swmdata"); i++)
		if (ent[GPT_ENTRY_NAME + 2 * i] != (uint8_t)"swmdata"[i])
			return (0);
	return (memcmp(v, arg, sizeof(v) - 1) == 0);
}

/* disk_gpt's rc on the image at path, gpt_seen its entries walked. */
static int
gpt_on(const char *path)
{
	int	fd, rc;

	gpt_seen = 0;
	if ((fd = open(path, O_RDONLY)) < 0)
		err(1, "%s", path);
	rc = disk_gpt(fd, gpt_count, NULL);
	(void)close(fd);
	return (rc);
}

/* disk_gpt: what a disk's GPT header may say, and what it may not. */
static void
gpt_legs(void)
{
	static const char	 uuid[] = "0a1b2c3d-4e5f-4a6b-8c7d-0e1f2a3b4c5d";
	char			 dir[] = "/tmp/gpt.XXXXXX", p[PATH_MAX];
	char			 cmd[2 * PATH_MAX + 256];
	int			 fd, rc;

	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	(void)snprintf(p, sizeof(p), "%s/gpt.img", dir);
	gpt_image(p, 1, 2, 128, 128);
	tally_check(gpt_on(p) == 1 && gpt_seen == 2,
	    "gpt: the walk stops at the entry it looks for");
	gpt_image(p, 1, 2, 1, 128);
	tally_check(gpt_on(p) == 0 && gpt_seen == 1,
	    "gpt: the header's count is walked, no more");
	gpt_image(p, GPT_LAST, 2, 128, 128);
	tally_check(gpt_on(p) == 1 && gpt_seen == 2,
	    "gpt: no header at LBA 1, its copy at the last LBA walked");
	gpt_image(p, 1, 2, 129, 128);
	tally_check(gpt_on(p) == -1 && gpt_seen == 0,
	    "gpt: 129 entries refused");
	gpt_image(p, 1, 2, 128, 256);
	tally_check(gpt_on(p) == -1 && gpt_seen == 0,
	    "gpt: an entry that is not 128 bytes refused");
	gpt_image(p, 1, 1, 128, 128);
	tally_check(gpt_on(p) == -1 && gpt_seen == 0,
	    "gpt: entries over the header refused");
	gpt_image(p, 1, 100, 128, 128);
	tally_check(gpt_on(p) == -1 && gpt_seen == 0,
	    "gpt: entries past the disk's end refused");
	gpt_image(p, 1, (uint64_t)1 << 60, 128, 128);
	tally_check(gpt_on(p) == -1 && gpt_seen == 0,
	    "gpt: an entry LBA that overflows refused");
	gpt_image(p, 1, 2, 128, 128);
	if ((fd = open(p, O_WRONLY)) < 0 ||
	    pwrite(fd, "EFI PARX", 8, 512) != 8 || close(fd) != 0)
		err(1, "%s", p);
	tally_check(gpt_on(p) == -1 && gpt_seen == 0,
	    "gpt: no signature, no GPT");

	/* sfdisk's GPT: its GUID as the kernel spells PARTUUID, its name. */
	(void)unlink(p);
	(void)snprintf(cmd, sizeof(cmd), "truncate -s 8M '%s' && printf "
	    "'label: gpt\\nstart=2048, size=4096, uuid=%s, name=swmdata\\n' | "
	    "sfdisk -q '%s' >/dev/null 2>&1", p, uuid, p);
	if (system(cmd) != 0)
		tally_skip_note(1, "no sfdisk to make a GPT");
	else {
		if ((fd = open(p, O_RDONLY)) < 0)
			err(1, "%s", p);
		rc = disk_gpt(fd, gpt_named, uuid);
		(void)close(fd);
		tally_check(rc == 1, "gpt: sfdisk's partition found by its "
		    "PARTUUID text and its name");
	}
	(void)unlink(p);
	(void)rmdir(dir);
}

int
main(void)
{
	struct sigaction	sa;
	char			mpath[64];

	tally_plan(104);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	sa.sa_handler = watchdog;
	(void)sigaction(SIGALRM, &sa, NULL);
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

	/* --- a disk's size, read where disk_resolve read it --- */
	tally_check(disk_bytes(sysroot, "/dev/sda") == 2147483648ULL * 512,
	    "a disk's size comes from the sysfs the rule read (a fixture)");
	tally_check(disk_bytes(sysroot, "/dev/sdq") == 0 &&
	    disk_bytes(sysroot, "/dev/../sda") == 0 &&
	    disk_bytes(sysroot, "sda") == 0,
	    "no size for a disk not there, a path out of /dev, a bare name");

	/* --- block_scan lists the removable, flagged, and not the virtual --- */
	{
		struct blockdev	devs[16];
		int		n = block_scan(sysroot, NULL, devs, 16);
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
		tally_check(n == 3,
		    "scan sees the two disks and the USB, not the loop");
		tally_check(saw_usb,
		    "the USB stick is flagged removable, the rest not");
		tally_check(saw_nvme,
		    "the NVMe is tagged nvme with its byte size");
		tally_check(saw_sda, "the SATA disk is not tagged nvme");
		tally_check(!saw_bad, "the virtual device is absent");
	}

	/* --- the rules --- */
	tally_check(resolves_to("largest", 0, "/dev/sda"),
	    "'largest' picks the 1 TiB SATA disk");
	tally_check(resolves_to("largest-nvme", 0, "/dev/nvme0n1"),
	    "'largest-nvme' picks the NVMe even though it is smaller");
	tally_check(resolves_to("only", 0, NULL),
	    "'only' refuses when there is more than one disk");
	tally_check(resolves_to("/dev/sda", 0, "/dev/sda"),
	    "an explicit whole disk is taken");
	tally_check(resolves_to("/dev/whatever", 0, NULL) &&
	    resolves_to("/dev/disk/by-label/swmdata", 0, NULL) &&
	    resolves_to("/dev/sda1", 1, NULL) &&
	    resolves_to("/dev/mapper/swmdata", 1, NULL),
	    "a path that is no scanned whole disk (an alias, a partition, a "
	    "mapper) is refused, forced or not");
	tally_check(resolves_to("nonsense", 0, NULL),
	    "an unknown rule is refused");
	/* A by-id link: its target's last name, as udev writes it. */
	{
		char	lk[300], out[80];

		(void)snprintf(lk, sizeof(lk), "%s/nvme-x_SERIAL1", sysroot);
		tally_check(symlink("../../nvme0n1", lk) == 0 &&
		    disk_byid(lk, out, sizeof(out)) == 0 &&
		    strcmp(out, "/dev/nvme0n1") == 0,
		    "by-id: a link names /dev and its target's last name");
		(void)unlink(lk);
		(void)snprintf(lk, sizeof(lk), "%s/no-such-link", sysroot);
		tally_check(disk_byid(lk, out, sizeof(out)) == -1 &&
		    resolves_to("/dev/disk/by-id/swm-test-no-such-disk", 1,
		    NULL),
		    "by-id: a link not there is refused, forced or not");
	}

	/* A removable disk bigger than all: still no rule picks it. */
	mkdev("sdc", "8589934592", "1", NULL);	/* 4 TiB, removable */
	tally_check(resolves_to("largest", 0, "/dev/sda"),
	    "'largest' passes over a bigger removable disk");
	tally_check(resolves_to("/dev/sdc", 0, "/dev/sdc"),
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
		tally_check(resolves_to("only", 0, "/dev/nvme0n1"),
		    "'only' resolves to the single remaining disk");
	}

	/* --- blank check: partitions (vdb is now the largest) --- */
	mkdev("vdb", "3000000000", "0", "vdb1");	/* has a partition */
	tally_check(resolves_to("largest", 0, NULL),
	    "a disk with partitions is refused by a rule");
	tally_check(resolves_to("largest", 1, "/dev/vdb"),
	    "--force takes the disk with partitions anyway");

	/* --- blank check: mounted, and the explicit-path guard --- */
	{
		(void)snprintf(mpath, sizeof(mpath), "%s/mounts", sysroot);
		put(mpath, "/dev/nvme0n1p1 / xfs rw 0 0\n");
		tally_check(resolves_to("largest-nvme", 0, NULL),
		    "a disk with a mounted filesystem is refused by a rule");
		tally_check(resolves_to("largest-nvme", 1, NULL),
		    "--force does not take a mounted disk");
		/* An explicit path gets the same blank check now. */
		tally_check(resolves_to("/dev/nvme0n1", 0, NULL),
		    "an explicit mounted path is refused (blank check applies)");
		tally_check(resolves_to("/dev/nvme0n1", 1, NULL),
		    "--force does not take an explicit mounted path");
	}

	/* --- removable, held and empty devices named by path --- */
	{
		char	dir[512];

		mkdev("sde", "30000000", "1", "sde1");	/* a USB stick in use */
		tally_check(resolves_to("/dev/sde", 0, NULL) &&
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
		tally_check(resolves_to("/dev/sdf", 1, NULL),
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
		tally_check(resolves_to("/dev/sdg", 1, NULL),
		    "a disk with a partition in use is refused, even forced");
		mkdev("sdh", "0", "1", NULL);		/* an empty card slot */
		tally_check(resolves_to("/dev/sdh", 1, NULL),
		    "an empty card slot (size 0) is no disk");
	}

	/* --- mount prefix collision: nvme0n1 vs nvme0n10p1 --- */
	{
		/* A different disk's partition is mounted; ours is not. */
		put(mpath, "/dev/nvme0n10p1 / xfs rw 0 0\n");
		tally_check(resolves_to("/dev/nvme0n1", 0, "/dev/nvme0n1"),
		    "nvme0n1 is not seen as mounted by nvme0n10p1 (no collision)");
		/* sda vs sda1 boundary: a true partition still counts. */
		put(mpath, "/dev/nvme0n1p1 / xfs rw 0 0\n");
		tally_check(resolves_to("/dev/nvme0n1", 0, NULL),
		    "nvme0n1 IS seen as mounted by its own partition nvme0n1p1");
		put(mpath, "");			/* clear for later cases */
	}

	/* --- the loop-device guard predicate --- */
	tally_check(disk_is_loop("/dev/loop0"), "/dev/loop0 is a loop device");
	tally_check(disk_is_loop("/dev/loop12"),
	    "/dev/loop12 is a loop device");
	tally_check(!disk_is_loop("/dev/nvme1n1"), "a real NVMe is not a loop");
	tally_check(!disk_is_loop("/dev/sda"),
	    "a real SATA disk is not a loop");
	tally_check(!disk_is_loop("/dev/loopcontrol"),
	    "/dev/loop with no digit is not a loop device");

	/* --- the loop predicate is strict; the exemption is loops only --- */
	tally_check(!disk_is_loop("/dev/loop0p1"),
	    "a loop partition (/dev/loop0p1) is not a loop device");
	tally_check(!disk_is_loop("/dev/loop7junk"),
	    "/dev/loop7junk is not a loop device");
	tally_check(!disk_is_loop("/dev/loop"),
	    "/dev/loop alone is no loop device");
	tally_check(resolves_to("/dev/loop5", 0, "/dev/loop5"),
	    "a loop device named by path is taken (the tests' target)");
	tally_check(resolves_to("/dev/loop0p1", 1, NULL),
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

		got = disk_resolve("largest", 0, tb, em, NULL);
		tally_check(got != NULL && strcmp(got, "/dev/sdb") == 0,
		    "a size tie breaks to the smaller name (sdb < sdz)");
		free(got);

		/* An empty /sys/block resolves no disk for a rule. */
		if (mkdtemp(empty) == NULL)
			err(1, "mkdtemp");
		(void)snprintf(em, sizeof(em), "%s/mounts", empty);
		put(em, "");
		tally_check(disk_resolve("largest", 0, empty, em, NULL) == NULL,
		    "an empty /sys/block resolves no disk");

		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s' '%s'",
		    tb, empty, sysroot);
		(void)system(cmd);
	}

	/* --- a fresh fixture: USB by bus, the model, 'only' on its own --- */
	{
		char	 fx[] = "/tmp/fxblk.XXXXXX";
		char	 em[80], dv[80], p[256], q[512], cmd[400], *save;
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

		n = block_scan(fx, NULL, devs, 8);
		for (i = 0; i < n; i++) {
			if (strcmp(devs[i].name, "sdu") == 0)
				usb = i;
			if (strcmp(devs[i].name, "sdv") == 0)
				sata = i;
		}
		tally_check(n == 2 && usb >= 0 && sata >= 0 &&
		    devs[usb].removable &&
		    !devs[sata].removable,
		    "a disk on a USB bus is removable though its flag says 0");
		tally_check(sata >= 0 &&
		    strcmp(devs[sata].model, "Samsung SSD 870") == 0 &&
		    usb >= 0 && devs[usb].model[0] == '\0',
		    "the model is read and trimmed; none is \"\"");
		tally_check(disk_resolve("largest", 0, fx, em, NULL) != NULL &&
		    resolves_to("largest", 0, "/dev/sdv"),
		    "'largest' passes over a bigger USB disk to the SATA one");
		tally_check(resolves_to("only", 0, "/dev/sdv"),
		    "'only' counts the one fixed disk, not the USB one");
		mkdev("sdw", "100000000", "0", NULL);
		tally_check(resolves_to("only", 0, NULL),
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
		n = block_scan(fx, NULL, devs, 8);
		for (i = 0, usb = -1; i < n; i++)
			if (strcmp(devs[i].name, "mmcblk0") == 0)
				usb = i;
		tally_check(usb >= 0 && devs[usb].removable,
		    "an SD card (device/type SD) is removable");
		tally_check(usb >= 0 && strcmp(devs[usb].model,
		    "SD?[2Jcard") == 0,
		    "a model's control bytes are shown as '?'");
		tally_check(block_scan(fx, NULL, devs, 1) == 1,
		    "a scan stops at its cap (and says so)");

		/* An eMMC's boot area: a disk in /sys/block, read-only. */
		mkdev("mmcblk1boot0", "8192", "0", NULL);
		(void)snprintf(q, sizeof(q), "%s/mmcblk1boot0/ro", fx);
		put(q, "1\n");
		n = block_scan(fx, NULL, devs, 8);
		for (i = 0, usb = -1; i < n; i++)
			if (strcmp(devs[i].name, "mmcblk1boot0") == 0)
				usb = i;
		tally_check(n > 0 && usb < 0,
		    "a read-only device (an eMMC boot area) is no disk");

		/*
		 * What is on a disk, for the disk step: sdv an install (its
		 * ESP labelled ESP, a partition named swmdata), sdu the
		 * install media (labelled SWMINSTALL), each label read from
		 * the node under the fixture's dev.
		 */
		(void)snprintf(dv, sizeof(dv), "%s/dev", fx);
		if (mkdir(dv, 0755) != 0)
			err(1, "mkdir %s", dv);
		(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata1/sdv/sdv1",
		    fx);
		(void)snprintf(q, sizeof(q), "%s/dev/sdv1", fx);
		mkpart(p, "EFI System", q, "ESP");
		(void)snprintf(p, sizeof(p), "%s/devices/pci0/ata1/sdv/sdv2",
		    fx);
		mkpart(p, "swmdata", NULL, NULL);
		(void)snprintf(p, sizeof(p),
		    "%s/devices/pci0/usb2/2-1/sdu/sdu1", fx);
		(void)snprintf(q, sizeof(q), "%s/dev/sdu1", fx);
		mkpart(p, NULL, q, "SWMINSTALL");
		n = block_scan(fx, dv, devs, 8);
		for (i = 0, usb = -1, sata = -1; i < n; i++) {
			if (strcmp(devs[i].name, "sdu") == 0)
				usb = i;
			if (strcmp(devs[i].name, "sdv") == 0)
				sata = i;
		}
		tally_check(usb >= 0 && sata >= 0 &&
		    strcmp(devs[usb].bus, "usb") == 0 &&
		    strcmp(devs[sata].bus, "sata") == 0,
		    "a disk's bus, from its link: usb, sata");
		tally_check(usb >= 0 && devs[usb].media && !devs[usb].install &&
		    sata >= 0 && !devs[sata].media,
		    "the install media: a partition labelled SWMINSTALL");
		tally_check(sata >= 0 && devs[sata].install &&
		    strcmp(devs[sata].esp, "sdv1") == 0 && usb >= 0 &&
		    devs[usb].esp[0] == '\0',
		    "an install: a partition named swmdata, its ESP by label");
		esp_tests(fx, dv);
		luks_tests(fx, dv);
		n = block_scan(fx, NULL, devs, 8);
		for (i = 0, usb = -1; i < n; i++)
			if (strcmp(devs[i].name, "sdu") == 0)
				usb = i;
		tally_check(usb >= 0 && !devs[usb].media,
		    "no dev directory: no label read");

		/* A second stick from the same image: neither is the media. */
		(void)snprintf(p, sizeof(p), "%s/devices/pci0/usb2/2-2/sdt",
		    fx);
		(void)snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", p);
		if (system(cmd) != 0)
			errx(1, "%s", cmd);
		(void)snprintf(q, sizeof(q), "%s/size", p);
		put(q, "60000000");
		(void)snprintf(q, sizeof(q), "%s/removable", p);
		put(q, "1");
		(void)snprintf(q, sizeof(q), "%s/sdt", fx);
		if (symlink("devices/pci0/usb2/2-2/sdt", q) != 0)
			err(1, "symlink");
		(void)snprintf(p, sizeof(p),
		    "%s/devices/pci0/usb2/2-2/sdt/sdt1", fx);
		(void)snprintf(q, sizeof(q), "%s/dev/sdt1", fx);
		mkpart(p, NULL, q, "SWMINSTALL");
		n = block_scan(fx, dv, devs, 8);
		for (i = 0, usb = -1, sata = -1; i < n; i++) {
			if (strcmp(devs[i].name, "sdu") == 0)
				usb = i;
			if (strcmp(devs[i].name, "sdt") == 0)
				sata = i;
		}
		tally_check(usb >= 0 && sata >= 0 && !devs[usb].media &&
		    !devs[sata].media && devs[usb].removable &&
		    devs[sata].removable,
		    "two sticks labelled SWMINSTALL: neither is the media");

		(void)snprintf(sysroot, sizeof(sysroot), "%s", save);
		free(save);
		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", fx);
		(void)system(cmd);
	}

	gpt_legs();

	/* --- the kernel's word: an exclusive open (root, loop devices) --- */
	if (geteuid() != 0)
		tally_skip_note(21, "disk_claim needs root (loop devices)");
	else
		claim_legs();
	tally_check(disk_claim("/dev/swm-no-such-disk", 1, DISK_CLAIM_LOCK) == -1,
	    "a disk that is not there cannot be claimed");

	return (tally_done());
}
