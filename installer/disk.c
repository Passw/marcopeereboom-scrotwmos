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
 * Disk selection: turn the answer's disk field into a real /dev path.
 * An explicit path is the operator's call and is taken as-is.  A rule is
 * resolved against the block devices the machine has -- scanned from a
 * /sys/block-shaped tree, so a fixture stands in for the real one under
 * test -- and a rule never lands on a disk that already holds data
 * unless it is forced.
 */

#include "installer/install.h"

#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* A device has partitions if a child dir is named <dev> plus more. */
static int
has_partitions(const char *devdir, const char *name)
{
	DIR		*d;
	struct dirent	*e;
	size_t		 nlen = strlen(name);
	int		 found = 0;

	if ((d = opendir(devdir)) == NULL)
		return (0);
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, name, nlen) != 0)
			continue;
		if (e->d_name[nlen] == '\0')	/* the device itself */
			continue;
		/* A partition child, e.g. sda1 or nvme0n1p1. */
		found = 1;
		break;
	}
	(void)closedir(d);
	return (found);
}

int
block_scan(const char *sysroot, struct blockdev *out, size_t max)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	if ((d = opendir(sysroot)) == NULL) {
		warn("open %s", sysroot);
		return (-1);
	}
	while ((e = readdir(d)) != NULL && (size_t)n < max) {
		char			devdir[512];
		struct blockdev		*b;
		struct stat		 st;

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
		if (read_ull(devdir, "removable") == 1)
			continue;

		b = &out[n++];
		memset(b, 0, sizeof(*b));
		if (snprintf(b->name, sizeof(b->name), "%s", e->d_name) >=
		    (int)sizeof(b->name)) {
			n--;			/* absurd name, skip it */
			continue;
		}
		b->size = read_ull(devdir, "size") * 512ULL;
		b->is_nvme = strncmp(e->d_name, "nvme", 4) == 0;
		b->has_parts = has_partitions(devdir, e->d_name);
	}
	(void)closedir(d);
	return (n);
}

/*
 * The largest device, optionally restricted to NVMe.  Ties break on the
 * name so the choice is deterministic across a rescan.
 */
static struct blockdev *
pick_largest(struct blockdev *devs, int n, int nvme_only)
{
	struct blockdev	*best = NULL;
	int		 i;

	for (i = 0; i < n; i++) {
		if (nvme_only && !devs[i].is_nvme)
			continue;
		if (best == NULL || devs[i].size > best->size ||
		    (devs[i].size == best->size &&
		    strcmp(devs[i].name, best->name) < 0))
			best = &devs[i];
	}
	return (best);
}

/* True if the whole disk or any of its partitions is in the mounts file. */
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
 * A disk is safe for a rule (or an explicit path) to select only if it
 * is blank -- no partition table children in sysfs and nothing of it
 * mounted.  On refusal it names why.  --force bypasses the caller.
 */
static int
disk_blank(const char *name, const char *sysroot, const char *mounts,
    const char **why)
{
	char	devdir[512];

	if (snprintf(devdir, sizeof(devdir), "%s/%s", sysroot, name) >=
	    (int)sizeof(devdir)) {
		*why = "name too long";
		return (0);
	}
	if (has_partitions(devdir, name)) {
		*why = "it has partitions";
		return (0);
	}
	if (disk_mounted(name, mounts)) {
		*why = "it has a mounted filesystem";
		return (0);
	}
	return (1);
}

int
disk_is_block(const char *path)
{
	struct stat	st;

	return (stat(path, &st) == 0 && S_ISBLK(st.st_mode));
}

int
disk_is_loop(const char *path)
{
	const char	*p = "/dev/loop";
	size_t		 n = strlen(p);

	if (strncmp(path, p, n) != 0)
		return (0);
	/* /dev/loop must be followed by a digit: loop0, loop12, ... */
	return (path[n] >= '0' && path[n] <= '9');
}

char *
disk_resolve(const char *rule, int force, const char *sysroot,
    const char *mounts)
{
	struct blockdev	 devs[64];
	struct blockdev	*pick = NULL;
	const char	*name, *why;
	char		 path[80];
	int		 n;

	if (sysroot == NULL)
		sysroot = "/sys/block";
	if (mounts == NULL)
		mounts = "/proc/mounts";

	/*
	 * An explicit device is the operator's choice of *which* disk, but
	 * not a licence to reformat a disk that holds data: the same blank
	 * check a rule gets applies here too, --force to override.
	 */
	if (strncmp(rule, "/dev/", 5) == 0) {
		name = rule + 5;
		if (!force && !disk_blank(name, sysroot, mounts, &why)) {
			warnx("disk %s is not blank (%s); --force to use it",
			    rule, why);
			return (NULL);
		}
		return (xstrdup(rule));
	}

	if ((n = block_scan(sysroot, devs, 64)) < 0)
		return (NULL);

	if (strcmp(rule, "only") == 0) {
		if (n != 1) {
			warnx("disk rule 'only': need exactly one eligible "
			    "disk, found %d", n);
			return (NULL);
		}
		pick = &devs[0];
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

	if (!force && !disk_blank(pick->name, sysroot, mounts, &why)) {
		warnx("disk /dev/%s is not blank (%s); --force to use it",
		    pick->name, why);
		return (NULL);
	}

	if (snprintf(path, sizeof(path), "/dev/%s", pick->name) >=
	    (int)sizeof(path))
		return (NULL);
	return (xstrdup(path));
}
