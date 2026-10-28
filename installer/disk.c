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
 * Disk selection: turn the answer's disk field into a real /dev path.  A
 * rule is resolved against the block devices the machine has -- scanned
 * from a /sys/block-shaped tree, so a fixture stands in for the real one
 * under test -- and never lands on a removable disk.  An explicit path
 * names one of the scanned whole disks (or a loop device, the tests'
 * target): an alias, a partition or a mapper path is refused, since the
 * checks below see only whole-disk names.  Either way disk_state decides:
 * a disk in use (mounted, or another device built on it) is never taken,
 * and one that holds data (partitions) only when forced.  sysfs and the
 * mounts file are what a dry run can see; the real install asks the
 * kernel as well (disk_claim).
 */

#include "installer/install.h"
#include "lib/libsession/dom0_fstab.h"	/* dom0_label_of */

#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <linux/fs.h>	/* BLKGETDISKSEQ */

#include <limits.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Tries, DISK_LOCK_WAIT_NS apart, to lock a claimed disk (udev holds it). */
#define DISK_LOCK_TRIES		50
#define DISK_LOCK_WAIT_NS	100000000L

static char *
xstrdup(const char *s)
{
	char	*p = strdup(s);

	if (p == NULL)
		err(1, "strdup");
	return (p);
}

/* Devices that are not real disks we would install onto. */
static int
is_virtual(const char *name)
{
	static const char *const pfx[] = {
		"loop", "ram", "zram", "dm-", "sr", "md", "fd", "nbd", "dm",
	};
	size_t	i;

	for (i = 0; i < sizeof(pfx) / sizeof(pfx[0]); i++)
		if (strncmp(name, pfx[i], strlen(pfx[i])) == 0)
			return (1);
	return (0);
}

/* Read a small sysfs file as an unsigned value; 0 if absent/unreadable. */
static unsigned long long
read_ull(const char *dir, const char *leaf)
{
	char			path[512];
	FILE			*f;
	unsigned long long	 v = 0;

	if (snprintf(path, sizeof(path), "%s/%s", dir, leaf) >=
	    (int)sizeof(path))
		return (0);
	if ((f = fopen(path, "r")) == NULL)
		return (0);
	if (fscanf(f, "%llu", &v) != 1)
		v = 0;
	(void)fclose(f);
	return (v);
}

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
static int
has_partitions(const char *devdir, const char *name, int *heldp)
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
 * A small sysfs text file, its trailing space trimmed and anything but
 * printable ASCII shown as '?'; "" if absent.
 */
static void
read_str(const char *dir, const char *leaf, char *out, size_t cap)
{
	char	 path[PATH_MAX];
	FILE	*f;
	size_t	 n;

	out[0] = '\0';
	if (snprintf(path, sizeof(path), "%s/%s", dir, leaf) >=
	    (int)sizeof(path) || (f = fopen(path, "r")) == NULL)
		return;
	if (fgets(out, (int)cap, f) == NULL)
		out[0] = '\0';
	(void)fclose(f);
	for (n = strlen(out); n > 0 && (out[n - 1] == '\n' ||
	    out[n - 1] == ' '); n--)
		out[n - 1] = '\0';
	/* A device names itself: no escape reaches the wizard's list. */
	for (n = 0; out[n] != '\0'; n++)
		if (out[n] < 0x20 || out[n] > 0x7e)
			out[n] = '?';
}

/*
 * The bus a disk is on, from its sysfs entry: a link into the device tree,
 * through "usbN" on a USB bus (first: a USB enclosure holds any disk), an
 * NVMe controller, an MMC host, an ATA port or a virtio device; "" when
 * none of these.  The kernel's removable flag alone misses the USB SSDs
 * and disks that report 0.
 */
static void
bus_of(const char *devdir, char *bus, size_t cap)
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
 * What a disk's partitions say it is, into b: the install media (a FAT32
 * partition labelled as make install-media labels it), a scrotwmos install
 * (a GPT partition named swmdata, as the installer names it) and its ESP
 * (the FAT32 partition labelled as the installer labels it).  A label is
 * read from devroot's node; with devroot NULL, from none.
 */
static void
parts_of(const char *devdir, const char *devroot, struct blockdev *b)
{
	DIR		*d;
	struct dirent	*e;
	size_t		 nlen = strlen(b->name);

	if ((d = opendir(devdir)) == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		char	 p[PATH_MAX], ev[PATH_MAX], fn[DOM0_LABEL_MAX], *s;
		FILE	*f;

		if (strncmp(e->d_name, b->name, nlen) != 0 ||
		    e->d_name[nlen] == '\0')
			continue;
		if (snprintf(p, sizeof(p), "%s/%s/uevent", devdir,
		    e->d_name) < (int)sizeof(p) && (f = fopen(p, "r")) != NULL) {
			while (fgets(ev, sizeof(ev), f) != NULL) {
				ev[strcspn(ev, "\n")] = '\0';
				if ((s = strchr(ev, '=')) != NULL &&
				    strncmp(ev, "PARTNAME=", 9) == 0 &&
				    strcmp(s + 1, INSTALL_LABEL_SWMDATA) == 0)
					b->install = 1;
			}
			(void)fclose(f);
		}
		if (devroot == NULL || snprintf(p, sizeof(p), "%s/%s",
		    devroot, e->d_name) >= (int)sizeof(p) ||
		    dom0_label_of(p, DOM0_LABEL_VFAT, fn) != 0)
			continue;
		if (strcmp(fn, INSTALL_LABEL_MEDIA) == 0)
			b->media = 1;
		else if (strcmp(fn, INSTALL_LABEL_ESP) == 0 &&
		    b->esp[0] == '\0' && strlen(e->d_name) < sizeof(b->esp))
			memcpy(b->esp, e->d_name, strlen(e->d_name) + 1);
	}
	(void)closedir(d);
}

int
block_scan(const char *sysroot, const char *devroot, struct blockdev *out,
    size_t max)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0, i, media = 0;

	if ((d = opendir(sysroot)) == NULL) {
		warn("open %s", sysroot);
		return (-1);
	}
	while ((e = readdir(d)) != NULL) {
		char			devdir[PATH_MAX];
		char			type[16];
		struct blockdev		*b;
		struct stat		 st;
		unsigned long long	 size;

		if (e->d_name[0] == '.')
			continue;
		if (is_virtual(e->d_name))
			continue;
		if (snprintf(devdir, sizeof(devdir), "%s/%s", sysroot,
		    e->d_name) >= (int)sizeof(devdir))
			continue;
		/* Real /sys/block entries are directories (device symlinks). */
		if (stat(devdir, &st) != 0 || !S_ISDIR(st.st_mode))
			continue;
		if ((size = read_ull(devdir, "size") * 512ULL) == 0 ||
		    strlen(e->d_name) >= sizeof(out[0].name))
			continue;	/* an empty card slot, an absurd name */
		/* Read-only: nothing is installed there (an eMMC boot area). */
		if (read_ull(devdir, "ro") != 0)
			continue;
		/* A disk: one past the cap is the one that says so. */
		if ((size_t)n == max) {
			warnx("%s: more than %zu disks; the rest are not "
			    "seen", sysroot, max);
			break;
		}
		b = &out[n++];
		memset(b, 0, sizeof(*b));
		memcpy(b->name, e->d_name, strlen(e->d_name) + 1);
		b->size = size;
		b->is_nvme = strncmp(e->d_name, "nvme", 4) == 0;
		b->has_parts = has_partitions(devdir, e->d_name, NULL);
		parts_of(devdir, devroot, b);
		read_str(devdir, "device/model", b->model, sizeof(b->model));
		read_str(devdir, "device/type", type, sizeof(type));
		bus_of(devdir, b->bus, sizeof(b->bus));
		if (b->bus[0] == '\0' && b->is_nvme)
			(void)snprintf(b->bus, sizeof(b->bus), "nvme");
		/* An SD card in a native slot reports removable 0 too. */
		b->removable = read_ull(devdir, "removable") == 1 ||
		    strcmp(b->bus, "usb") == 0 || strcmp(type, "SD") == 0;
		media += b->media;
	}
	(void)closedir(d);
	/*
	 * The label names the stick this runs from only when one disk
	 * carries it: sticks written from one image are alike byte for
	 * byte, and nothing reads the stick after boot (the installer runs
	 * from memory), so none of them is the media.  Being removable, a
	 * rule never picks one; the operator names it.
	 */
	if (media > 1)
		for (i = 0; i < n; i++)
			out[i].media = 0;
	return (n);
}

/*
 * A disk a rule may land on: never a removable one nor the install media
 * (a rule must not land on the stick this runs from), and an NVMe one
 * when the rule asks for that.
 */
static int
eligible(const struct blockdev *b, int nvme_only)
{
	return (!b->removable && !b->media && (!nvme_only || b->is_nvme));
}

/*
 * The largest eligible device.  Ties break on the name so the choice is
 * deterministic across a rescan.
 */
static struct blockdev *
pick_largest(struct blockdev *devs, int n, int nvme_only)
{
	struct blockdev	*best = NULL;
	int		 i;

	for (i = 0; i < n; i++) {
		if (!eligible(&devs[i], nvme_only))
			continue;
		if (best == NULL || devs[i].size > best->size ||
		    (devs[i].size == best->size &&
		    strcmp(devs[i].name, best->name) < 0))
			best = &devs[i];
	}
	return (best);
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

/*
 * What a disk is, as sysfs and the mounts file show it: DISK_BUSY when
 * something of it is mounted or another device (a mapper, a RAID) is built
 * on it or on a partition -- it may be what this runs from, and it is
 * never overwritten, forced or not; DISK_DATA when it has partitions --
 * taken only when forced; else DISK_BLANK.  On anything but blank it
 * names why.
 */
enum disk_kind { DISK_BLANK, DISK_DATA, DISK_BUSY };

static enum disk_kind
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
		*why = "it has a mounted filesystem";
		return (DISK_BUSY);
	}
	parts = has_partitions(devdir, name, &held_part);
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

/* Take the disk a rule or a path landed on, if disk_state lets it.  0: take. */
static int
disk_take(const char *path, const char *name, int force, const char *sysroot,
    const char *mounts)
{
	const char	*why = NULL;

	switch (disk_state(name, sysroot, mounts, &why)) {
	case DISK_BUSY:
		warnx("disk %s is in use (%s); it is never overwritten", path,
		    why);
		return (-1);
	case DISK_DATA:
		if (force)
			return (0);
		warnx("disk %s is not blank (%s); --force to use it", path,
		    why);
		return (-1);
	default:
		return (0);
	}
}

int
disk_is_block(const char *path)
{
	struct stat	st;

	return (stat(path, &st) == 0 && S_ISBLK(st.st_mode));
}

int
disk_claim(const char *path, unsigned long long seq, int lock)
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
		warnx("disk %s: no sequence number (a kernel before 5.15?); "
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
			warnx("disk %s is in use (the kernel holds it); it is "
			    "never overwritten", path);
		else
			warn("disk %s", path);
		return (-1);
	}
	if (ioctl(fd, BLKGETDISKSEQ, &got) != 0 || got != seq) {
		warnx("disk %s: not the disk it was when it was chosen", path);
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	/*
	 * Then held to the end of the install, plain -- an exclusive hold
	 * would fail sfdisk's re-read of the table (BLKRRPART) -- so the disk
	 * cannot go and its name be given to another while it is laid down.
	 * With lock, locked too, so udev leaves its table alone meanwhile: it
	 * skips the events of a disk someone holds locked, for good, so only
	 * an install that needs no udev link to what it makes asks for it.
	 */
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0 ||
	    ioctl(fd, BLKGETDISKSEQ, &got) != 0 || got != seq) {
		warnx("disk %s: not the disk it was when it was chosen", path);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	for (i = 0; lock && flock(fd, LOCK_EX | LOCK_NB) != 0; i++) {
		if (errno != EWOULDBLOCK || i == DISK_LOCK_TRIES) {
			warn("lock disk %s", path);
			(void)close(fd);
			return (-1);
		}
		(void)nanosleep(&ts, NULL);
	}
	return (fd);
}

/*
 * Is part partition n of the disk whose device number is disk, by the
 * kernel: a block device whose sysfs entry, put in dir, says it is
 * partition n and whose parent is disk?  A name is only a string
 * (nvme0n1p1, sda1, loop0p1), and a stale node would pass a name check.
 */
static int
part_sysfs(dev_t disk, const char *part, int n, char *dir, size_t cap)
{
	struct stat	p;
	char		parent[32], want[32];

	if (stat(part, &p) != 0 || !S_ISBLK(p.st_mode))
		return (0);
	(void)snprintf(dir, cap, "/sys/dev/block/%u:%u", major(p.st_rdev),
	    minor(p.st_rdev));
	if (read_ull(dir, "partition") != (unsigned long long)n)
		return (0);
	read_str(dir, "../dev", parent, sizeof(parent));
	(void)snprintf(want, sizeof(want), "%u:%u", major(disk), minor(disk));
	return (strcmp(parent, want) == 0);
}

int
disk_part_of(int diskfd, const char *part, int n, unsigned long long start,
    unsigned long long size)
{
	struct stat	d;
	char		dir[64];

	/*
	 * The disk held open as diskfd: the one the gates passed, which
	 * cannot have gone while it is held.  The extent too: a table the
	 * kernel did not re-read keeps the old partitions' numbers.
	 */
	if (fstat(diskfd, &d) != 0 || !S_ISBLK(d.st_mode) ||
	    !part_sysfs(d.st_rdev, part, n, dir, sizeof(dir)))
		return (0);
	return (read_ull(dir, "start") == start &&
	    (size == 0 || read_ull(dir, "size") == size));
}

int
disk_part_extent(int diskfd, const char *part, unsigned long long *start,
    unsigned long long *size)
{
	struct stat	d;
	char		dir[64];

	if (fstat(diskfd, &d) != 0 || !S_ISBLK(d.st_mode) ||
	    !part_sysfs(d.st_rdev, part, 1, dir, sizeof(dir)))
		return (-1);
	*start = read_ull(dir, "start");
	*size = read_ull(dir, "size");
	return (*size != 0 ? 0 : -1);
}

/* The sysfs directory of the disk /dev/<name> under sysroot into dir. */
static int
disk_dir(const char *sysroot, const char *path, char *dir, size_t cap)
{
	if (strncmp(path, "/dev/", 5) != 0 || strchr(path + 5, '/') != NULL ||
	    snprintf(dir, cap, "%s/%s", sysroot != NULL ? sysroot :
	    "/sys/block", path + 5) >= (int)cap)
		return (-1);
	return (0);
}

unsigned long long
disk_bytes(const char *sysroot, const char *path)
{
	char	dir[PATH_MAX];

	/* Where disk_resolve read it: /sys/block, or the fixture. */
	if (disk_dir(sysroot, path, dir, sizeof(dir)) != 0)
		return (0);
	return (read_ull(dir, "size") * 512);
}

unsigned long long
disk_seq(const char *sysroot, const char *path)
{
	char	dir[PATH_MAX];

	if (disk_dir(sysroot, path, dir, sizeof(dir)) != 0)
		return (0);
	return (read_ull(dir, "diskseq"));
}

int
disk_is_loop(const char *path)
{
	const char	*p = "/dev/loop";
	size_t		 n = strlen(p);

	if (strncmp(path, p, n) != 0 || path[n] == '\0')
		return (0);
	/* /dev/loop and digits to the end: loop0, loop12; not loop0p1. */
	for (path += n; *path != '\0'; path++)
		if (*path < '0' || *path > '9')
			return (0);
	return (1);
}

char *
disk_resolve(const char *rule, int force, const char *sysroot,
    const char *mounts)
{
	struct blockdev	 devs[INSTALL_DISKS_MAX];
	struct blockdev	*pick = NULL;
	const char	*name, *devroot = NULL;
	char		 path[80];
	int		 n, i, found;

	if (sysroot == NULL) {
		sysroot = "/sys/block";
		devroot = "/dev";	/* a fixture has no nodes */
	}
	if (mounts == NULL)
		mounts = "/proc/mounts";

	if ((n = block_scan(sysroot, devroot, devs, INSTALL_DISKS_MAX)) < 0)
		return (NULL);

	/*
	 * An explicit device is the operator's choice of *which* disk, but
	 * not a licence to reformat one in use or one that holds data: the
	 * checks a rule gets apply here too.  It must be a scanned whole disk
	 * (or a loop device): the checks read sysfs by that name, so an alias
	 * or a partition would pass them blind.
	 */
	if (strncmp(rule, "/dev/", 5) == 0) {
		name = rule + 5;
		for (i = 0; i < n; i++)
			if (strcmp(devs[i].name, name) == 0)
				break;
		if (i == n && !disk_is_loop(rule)) {
			warnx("%s is not a whole disk this machine has (name "
			    "the disk, e.g. /dev/sdb: not a partition, an "
			    "alias or a mapper path)", rule);
			return (NULL);
		}
		if (i < n && devs[i].media) {
			warnx("%s: the install media, the stick this runs "
			    "from: never a target", rule);
			return (NULL);
		}
		if (disk_take(rule, name, force, sysroot, mounts) != 0)
			return (NULL);
		return (xstrdup(rule));
	}

	if (strcmp(rule, "only") == 0) {
		for (i = 0, found = 0; i < n; i++)
			if (eligible(&devs[i], 0)) {
				pick = &devs[i];
				found++;
			}
		if (found != 1) {
			warnx("disk rule 'only': need exactly one eligible "
			    "disk, found %d", found);
			return (NULL);
		}
	} else if (strcmp(rule, "largest") == 0) {
		pick = pick_largest(devs, n, 0);
	} else if (strcmp(rule, "largest-nvme") == 0) {
		pick = pick_largest(devs, n, 1);
	} else {
		warnx("unknown disk rule: %s", rule);
		return (NULL);
	}

	if (pick == NULL) {
		warnx("disk rule '%s': no eligible disk", rule);
		return (NULL);
	}
	if (snprintf(path, sizeof(path), "/dev/%s", pick->name) >=
	    (int)sizeof(path))
		return (NULL);
	if (disk_take(path, pick->name, force, sysroot, mounts) != 0)
		return (NULL);
	return (xstrdup(path));
}
