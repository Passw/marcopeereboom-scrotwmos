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

/* blkdisk.c -- a whole disk before it is written whole: see blkdisk.h. */

#include "lib/libsession/blkdisk.h"

#include <sys/file.h>
#include <sys/ioctl.h>

#include <linux/fs.h>	/* BLKGETDISKSEQ */

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


/* Tries, DISK_LOCK_WAIT_NS apart, to lock a claimed disk (udev holds it). */
#define DISK_LOCK_WAIT_NS	100000000L
#define DISK_LOCK_TRIES		50

/* Does dir/holders name another device (dm, md, bcache) built on it? */
static int
held(const char *dir)
{
	char		 path[PATH_MAX];
	DIR		*d;
	struct dirent	*e;
	int		 found = 0;

	if (snprintf(path, sizeof(path), "%s/holders", dir) >=
	    (int)sizeof(path) || (d = opendir(path)) == NULL)
		return (0);
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.') {
			found = 1;
			break;
		}
	(void)closedir(d);
	return (found);
}

/*
 * A device has partitions if a child dir is named <dev> plus more.  With
 * heldp, the walk goes on and says whether a partition has another device
 * built on it.
 */
int
disk_parts(const char *devdir, const char *name, int *heldp)
{
	DIR		*d;
	struct dirent	*e;
	char		 pdir[PATH_MAX];
	size_t		 nlen = strlen(name);
	int		 found = 0;

	if (heldp != NULL)
		*heldp = 0;
	if ((d = opendir(devdir)) == NULL)
		return (0);
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, name, nlen) != 0)
			continue;
		if (e->d_name[nlen] == '\0')	/* the device itself */
			continue;
		/* A partition child, e.g. sda1 or nvme0n1p1. */
		found = 1;
		if (heldp == NULL)
			break;
		if (snprintf(pdir, sizeof(pdir), "%s/%s", devdir,
		    e->d_name) >= (int)sizeof(pdir) || held(pdir)) {
			*heldp = 1;
			break;
		}
	}
	(void)closedir(d);
	return (found);
}

/*
 * The bus a disk is on, from its sysfs entry: a link into the device tree,
 * through "usbN" on a USB bus (first: a USB enclosure holds any disk), an
 * NVMe controller, an MMC host, an ATA port or a virtio device; "" when
 * none of these.  The kernel's removable flag alone misses the USB SSDs
 * and disks that report 0.
 */
void
disk_bus(const char *devdir, char *bus, size_t cap)
{
	static const char *const tr[][2] = {
		{ "/usb", "usb" }, { "/nvme", "nvme" }, { "/mmc", "mmc" },
		{ "/ata", "sata" }, { "/virtio", "virtio" },
	};
	char	 link[PATH_MAX];
	ssize_t	 n;
	size_t	 i;

	bus[0] = '\0';
	if ((n = readlink(devdir, link, sizeof(link) - 1)) < 0)
		return;
	link[n] = '\0';
	for (i = 0; i < sizeof(tr) / sizeof(tr[0]); i++)
		if (strstr(link, tr[i][0]) != NULL) {
			(void)snprintf(bus, cap, "%s", tr[i][1]);
			return;
		}
}

/*
 * Does the device path dev name a whole disk `name' or one of its
 * partitions?  A partition carries a 'p' before its number only when the
 * disk name ends in a digit (nvme0n1p1, mmcblk0p1) and not otherwise
 * (sda1) -- the same rule part_name uses.  Getting this right is what
 * stops /dev/nvme0n10p1 from matching the different disk nvme0n1.
 */
static int
dev_belongs(const char *dev, const char *name)
{
	size_t	nl = strlen(name);
	int	digit_tail;

	if (strncmp(dev, "/dev/", 5) != 0)
		return (0);
	dev += 5;
	if (strncmp(dev, name, nl) != 0)
		return (0);
	dev += nl;
	if (*dev == '\0')
		return (1);			/* the whole disk */
	digit_tail = nl > 0 && name[nl - 1] >= '0' && name[nl - 1] <= '9';
	if (digit_tail) {
		if (*dev != 'p')
			return (0);
		dev++;
	}
	if (*dev == '\0')			/* trailing 'p' with no number */
		return (0);
	for (; *dev != '\0'; dev++)
		if (*dev < '0' || *dev > '9')
			return (0);
	return (1);
}

/* True if the whole disk or any of its partitions is in the mounts file. */
static int
disk_mounted(const char *name, const char *mounts)
{
	FILE	*f;
	char	 line[1024];
	int	 mounted = 0;

	if ((f = fopen(mounts, "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL) {
		char	*sp = strchr(line, ' ');

		if (sp != NULL)
			*sp = '\0';		/* first field is the device */
		if (dev_belongs(line, name)) {
			mounted = 1;
			break;
		}
	}
	(void)fclose(f);
	return (mounted);
}

enum disk_kind
disk_state(const char *name, const char *sysroot, const char *mounts,
    const char **why)
{
	char	devdir[PATH_MAX];
	int	parts, held_part;

	if (snprintf(devdir, sizeof(devdir), "%s/%s", sysroot, name) >=
	    (int)sizeof(devdir)) {
		*why = "name too long";
		return (DISK_BUSY);
	}
	if (disk_mounted(name, mounts)) {
		*why = "it has mounted filesystem";
		return (DISK_BUSY);
	}
	parts = disk_parts(devdir, name, &held_part);
	if (held(devdir) || held_part) {
		*why = "another device is built on it";
		return (DISK_BUSY);
	}
	if (parts) {
		*why = "it has partitions";
		return (DISK_DATA);
	}
	return (DISK_BLANK);
}

int
disk_claim(const char *path, unsigned long long seq, int flags)
{
	struct timespec	ts = { 0, DISK_LOCK_WAIT_NS };
	uint64_t	got;
	int		fd, i;

	/*
	 * The disk the gates passed, by its sequence number (diskseq): the
	 * kernel never gives one twice in a boot, so a disk swapped in under
	 * the same name, or a loop device attached again, is not it.
	 */
	if (seq == 0) {
		warnx("disk %s: no sequence number (kernel before 5.15?); "
		    "it is never overwritten", path);
		return (-1);
	}
	/*
	 * The kernel's own answer to "is it in use": an exclusive open fails
	 * with EBUSY while anything holds the disk or one of its partitions
	 * -- a mount by any name, swap, a mapper, a RAID or btrfs member, a
	 * loop device on it.  sysfs and the mounts file miss some of those.
	 */
	if ((fd = open(path, O_RDONLY | O_EXCL | O_CLOEXEC)) < 0) {
		if (errno == EBUSY)
			warnx("disk %s is in use (kernel holds it); it is "
			    "never overwritten", path);
		else
			warn("disk %s", path);
		return (-1);
	}
	if (ioctl(fd, BLKGETDISKSEQ, &got) != 0 || got != seq) {
		warnx("disk %s: not disk it was when it was chosen", path);
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	/*
	 * Then held to the end of the install, plain -- an exclusive hold
	 * would fail sfdisk's re-read of the table (BLKRRPART) -- so the disk
	 * cannot go and its name be given to another while it is laid down.
	 * With DISK_CLAIM_LOCK, locked too, so udev leaves its table alone: it
	 * skips the events of a disk someone holds locked, for good, so only
	 * an install that needs no udev link to what it makes asks for it.
	 */
	if ((fd = open(path, (flags & DISK_CLAIM_RW ? O_RDWR : O_RDONLY) |
	    O_CLOEXEC)) < 0 ||
	    ioctl(fd, BLKGETDISKSEQ, &got) != 0 || got != seq) {
		warnx("disk %s: not disk it was when it was chosen", path);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	for (i = 0; (flags & DISK_CLAIM_LOCK) &&
	    flock(fd, LOCK_EX | LOCK_NB) != 0; i++) {
		if (errno != EWOULDBLOCK || i == DISK_LOCK_TRIES) {
			warn("lock disk %s", path);
			(void)close(fd);
			return (-1);
		}
		(void)nanosleep(&ts, NULL);
	}
	return (fd);
}
