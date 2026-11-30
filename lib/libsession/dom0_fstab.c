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
 * dom0.fstab: the world's disks.  See dom0_fstab.h.  Moved out of swm-wl's
 * PID 1 so the root monitor can mount the crypt lines with the same parser.
 *
 * SECURITY: dom0.fstab MUST come only from the boot: the world's config, which
 * the stub opens from a blob sealed under the world master and serves as an
 * initrd (keys_config_cpio).  This parser mounts arbitrary devices as root;
 * reading it from any location writable without the master would be a
 * mount-attacker-device hole.
 * MS_NOSUID|MS_NODEV are FORCED on every mount: these disks carry a world's
 * data, and the root monitor + the _swm compositor share this mount namespace,
 * so a setuid bit or device node on a data disk must never be live here.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* statx */
#endif

#include "lib/libkeys/keys.h"		/* keys_guid_text */
#include "lib/libsession/beneath.h"
#include "lib/libsession/blkdisk.h"
#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/mon_points.h"	/* POINTS_STORE_DIR */
#include "lib/libsession/session.h"	/* SESSION_SWMDATA_ROOT */
#include "lib/libsession/sysfs.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/*
 * XFS superblock, big-endian: magic "XFSB" at 0, its block size at 4,
 * data blocks at 8, AG blocks at 84, sb_fname[12] at 108, imaxpct at 127.
 */
#define XFS_SB_READ		512
#define XFS_BLOCKSIZE_OFF	4
#define XFS_DBLOCKS_OFF		8
#define XFS_AGBLOCKS_OFF	84
#define XFS_IMAXPCT_OFF		127
#define XFS_LABEL_OFF	108
#define XFS_LABEL_LEN	12
/*
 * LUKS2 binary header: magic "LUKS\xba\xbe" at 0, its version (big-endian,
 * 16 bits) at 6, label[48] at 24, uuid[40] at 168.  LUKS1 has the same
 * magic, version 1, the uuid where LUKS2 has it, and no label: its cipher
 * name is at 8, 32 bytes, over the label's offset.
 */
#define LUKS_VERSION_OFF	6
#define LUKS_VERSION_2		2
#define LUKS_LABEL_OFF		24
#define LUKS_LABEL_LEN		48
#define LUKS_UUID_OFF		168
#define LUKS_UUID_LEN		40
/*
 * FAT32 boot sector: "FAT32   " at 82, the volume label at 71, eleven
 * bytes padded with spaces, 0x55 0xaa at 510.  The installer makes its ESP
 * FAT32 (mkfs.vfat -F 32).
 */
#define FAT32_TYPE_OFF		82
#define FAT32_LABEL_OFF		71
#define FAT32_LABEL_LEN		11
#define FAT_SIG_OFF		510
#define DEV_PATH_MAX		300	/* "/dev/" and a 255-byte name */
#define SYS_BLOCK		"/sys/class/block"

/*
 * Where a world's disk may be mounted: /swmdata, or one name under /srv
 * ([A-Za-z0-9._-], not "." or "..").  The fstab comes from the world's
 * sealed config, which the release signature no longer covers, so a line
 * that names anywhere else -- /etc, /usr, a directory the monitor trusts
 * -- is refused, never mounted.  1 if allowed.
 */
static int
mnt_ok(const char *mnt)
{
	const char	*n;

	if (strcmp(mnt, SESSION_SWMDATA_ROOT) == 0)
		return (1);
	if (strncmp(mnt, "/srv/", 5) != 0)
		return (0);
	n = mnt + 5;
	if (*n == '\0' || strcmp(n, ".") == 0 || strcmp(n, "..") == 0)
		return (0);
	for (; *n != '\0'; n++)
		if (!((*n >= 'a' && *n <= 'z') || (*n >= 'A' && *n <= 'Z') ||
		    (*n >= '0' && *n <= '9') || *n == '.' || *n == '_' ||
		    *n == '-'))
			return (0);
	return (1);
}

int
dom0_fstab_next(FILE *f, struct dom0_fstab_ent *e)
{
	char	line[640], opt[32], *p, *o, *last;

	while (fgets(line, sizeof(line), f) != NULL) {
		/* Blank, white or a comment, however indented: skipped. */
		p = line + strspn(line, " \t\r\n");
		if (*p == '#' || *p == '\0')
			continue;
		memset(e, 0, sizeof(*e));
		opt[0] = '\0';
		if (sscanf(p, "%255s %255s %63s %31s", e->dev, e->mnt,
		    e->fs, opt) < 3) {
			warnx("dom0 fstab: a line without a device, a mount "
			    "point and a type is not mounted");
			return (-1);
		}
		if (!mnt_ok(e->mnt)) {
			warnx("dom0 fstab: a disk may mount only at /swmdata "
			    "or /srv/<name>; that line is not mounted");
			return (-1);
		}
		/*
		 * noexec whatever the line says: the dom0 runs nothing from
		 * a world's disk.  A container that binds one remounts its
		 * bind with its own flags (session.c), and runs from it.
		 * noatime: a read moves no time the image store keeps one
		 * (session_store_stamp).
		 */
		e->flags = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME;
		for (o = strtok_r(opt, ",", &last); o != NULL;
		    o = strtok_r(NULL, ",", &last)) {
			if (strcmp(o, "ro") == 0)
				e->flags |= MS_RDONLY;
			else if (strcmp(o, "crypt") == 0)
				e->crypt = 1;
		}
		return (1);
	}
	return (0);
}

/* disk_gpt's walk: the entry's unique GUID is arg's text (a PARTUUID). */
static int
gpt_is(const uint8_t *ent, const void *arg)
{
	uint8_t	v[KEYS_CONFIG_PART_LEN];

	keys_guid_text(ent + GPT_ENTRY_UNIQUE, v);
	return (strncasecmp((const char *)v, arg, sizeof(v) - 1) == 0 &&
	    ((const char *)arg)[sizeof(v) - 1] == '\0');
}

/*
 * The disk whose GPT has an entry whose unique GUID is boot -- the ESP
 * the stub booted from -- into out (PATH_MAX), its sysfs directory, and
 * its partition table asked of the kernel, on the fd the GPT was read
 * from, when the kernel has not read it yet: the dom0's kernel reads no
 * other disk's.  0; -1 not
 * there (yet), or not asked; -2 two disks carry it: a byte copy of the
 * boot disk is beside it, so the GUID names no one disk, each is named,
 * at once, and neither is asked.  Only the disks of this scan are
 * counted: a copy there before the boot disk is (a disk in the box, its
 * twin booted from a stick a second late) is the one found, and taken.
 * The GUID tells the two apart no more than the key does.
 */
static int
boot_disk(const char *who, const char *boot, char *out)
{
	DIR		*d;
	struct dirent	*e;
	char		 dir[PATH_MAX], first[NAME_MAX + 1];
	int		 fd, keep = -1, found = 0, rc = 0;

	if ((d = opendir(SYS_BLOCK)) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL) {
		if (!sys_whole_disk(SYS_BLOCK, e->d_name) ||
		    disk_gpt_dev(e->d_name, gpt_is, boot, &fd) != 1)
			continue;
		if (++found == 1) {
			(void)snprintf(first, sizeof(first), "%s", e->d_name);
			keep = fd;
			continue;
		}
		(void)close(fd);
		if (found == 2)
			warnx("%s: the boot partition %s: /dev/%s", who, boot,
			    first);
		warnx("%s: the boot partition %s: /dev/%s", who, boot,
		    e->d_name);
	}
	(void)closedir(d);
	if (found > 1) {
		(void)close(keep);
		warnx("%s: %d disks carry the boot partition: none taken "
		    "-- remove all but one", who, found);
		return (-2);
	}
	if (found == 0)
		return (-1);
	(void)snprintf(dir, sizeof(dir), "%s/%s", SYS_BLOCK, first);
	/* partscan: 1 once asked, or on a kernel that reads every disk. */
	if (sys_num(dir, "partscan", 0) != 1) {
		if ((rc = ioctl(keep, BLKRRPART, 0)) != 0)
			warn("%s: the boot disk /dev/%s: its partitions", who,
			    first);
		else
			warnx("%s: the boot disk /dev/%s: its partitions "
			    "asked", who, first);
	}
	(void)close(keep);
	/* What sys_disk_of says of each of its partitions. */
	return (rc != 0 || realpath(dir, out) == NULL ? -1 : 0);
}

/* A device's label, its superblock read.  See dom0_fstab.h. */
int
dom0_label_of(const char *dev, int kind, char fn[DOM0_LABEL_MAX])
{
	uint8_t		sb[512];
	int		fd;

	fn[0] = '\0';
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	if (read(fd, sb, sizeof(sb)) != (ssize_t)sizeof(sb)) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	if (kind == DOM0_LABEL_XFS && memcmp(sb, "XFSB", 4) == 0) {
		memcpy(fn, sb + XFS_LABEL_OFF, XFS_LABEL_LEN);
		fn[XFS_LABEL_LEN] = '\0';
	} else if (kind == DOM0_LABEL_LUKS2 &&
	    memcmp(sb, "LUKS\xba\xbe", 6) == 0 &&
	    sb[LUKS_VERSION_OFF] == 0 &&
	    sb[LUKS_VERSION_OFF + 1] == LUKS_VERSION_2) {
		memcpy(fn, sb + LUKS_LABEL_OFF, LUKS_LABEL_LEN);
		fn[LUKS_LABEL_LEN] = '\0';
	} else if (kind == DOM0_LABEL_LUKS_UUID &&
	    memcmp(sb, "LUKS\xba\xbe", 6) == 0) {
		memcpy(fn, sb + LUKS_UUID_OFF, LUKS_UUID_LEN);
		fn[LUKS_UUID_LEN] = '\0';
	} else if (kind == DOM0_LABEL_VFAT &&
	    memcmp(sb + FAT32_TYPE_OFF, "FAT32   ", 8) == 0 &&
	    sb[FAT_SIG_OFF] == 0x55 && sb[FAT_SIG_OFF + 1] == 0xaa) {
		size_t	n = FAT32_LABEL_LEN;

		while (n > 0 && sb[FAT32_LABEL_OFF + n - 1] == ' ')
			n--;
		memcpy(fn, sb + FAT32_LABEL_OFF, n);
		fn[n] = '\0';
	}
	return (0);
}

/* A big-endian u32 or u64 of a superblock. */
static uint64_t
sb_be(const uint8_t *p, int n)
{
	uint64_t	v = 0;
	int		i;

	for (i = 0; i < n; i++)
		v = v << 8 | p[i];
	return (v);
}

/*
 * One XFS superblock at off: its data blocks, block size, AG blocks and
 * imaxpct.  0; 1 not XFS; -1 not read or out of bounds.
 */
static int
xfs_sb(int fd, off_t off, uint64_t *dblocks, uint32_t *block,
    uint32_t *agblocks, uint8_t *imaxpct)
{
	uint8_t	sb[XFS_SB_READ];

	if (pread(fd, sb, sizeof(sb), off) != (ssize_t)sizeof(sb))
		return (-1);
	if (memcmp(sb, "XFSB", 4) != 0)
		return (1);
	*block = (uint32_t)sb_be(sb + XFS_BLOCKSIZE_OFF, 4);
	*dblocks = sb_be(sb + XFS_DBLOCKS_OFF, 8);
	*agblocks = (uint32_t)sb_be(sb + XFS_AGBLOCKS_OFF, 4);
	*imaxpct = sb[XFS_IMAXPCT_OFF];
	/* A block of 512 to 64 KiB, a power of two; a size that fits. */
	if (*block < 512 || *block > 65536 || (*block & (*block - 1)) != 0 ||
	    *agblocks == 0 || *dblocks > UINT64_MAX / *block)
		return (-1);
	return (0);
}

int
dom0_xfs_size(int fd, struct dom0_xfs *x)
{
	uint64_t	d0, d1;
	uint32_t	b0, b1, ag0, ag1;
	uint8_t		i0, i1;
	int		rc;

	memset(x, 0, sizeof(*x));
	if ((rc = xfs_sb(fd, 0, &d0, &b0, &ag0, &i0)) != 0)
		return (rc);
	/* AG 1's, when there is one and it is of this XFS. */
	if (d0 > ag0 && xfs_sb(fd, (off_t)ag0 * b0, &d1, &b1, &ag1,
	    &i1) == 0 && b1 == b0 && ag1 == ag0 && d1 > d0)
		d0 = d1;
	x->bytes = d0 * b0;
	x->block = b0;
	x->imaxpct = i0;
	return (0);
}

/*
 * Resolve a label to a block device by reading the superblock label
 * directly -- the appliance has no udev / no /dev/disk/by-label, and on real
 * hardware the disks are partitions with unpredictable names (never the qemu
 * /dev/vdN).  See dom0_fstab.h.
 */
int
dom0_label_dev(const char *who, const char *label, int kind,
    const char *boot, int last, char *out, size_t outlen)
{
	DIR		*d;
	struct dirent	*e;
	char		 first[DEV_PATH_MAX], bdisk[PATH_MAX], disk[PATH_MAX];
	char		 others[256];
	size_t		 ol = 0;
	int		 found = 0, rc;

	if (boot != NULL && (rc = boot_disk(who, boot, bdisk)) != 0)
		return (rc);
	if ((d = opendir(SYS_BLOCK)) == NULL)
		return (-1);
	others[0] = '\0';
	while ((e = readdir(d)) != NULL) {
		char		dev[DEV_PATH_MAX], fn[DOM0_LABEL_MAX];

		if (e->d_name[0] == '.')
			continue;
		(void)snprintf(dev, sizeof(dev), "/dev/%s", e->d_name);
		if (dom0_label_of(dev, kind, fn) != 0)
			continue;
		if (fn[0] == '\0' || strcmp(fn, label) != 0)
			continue;
		/* The boot disk known, another disk's is not this machine's. */
		if (boot != NULL && (sys_disk_of(SYS_BLOCK, e->d_name,
		    disk) != 0 || strcmp(disk, bdisk) != 0)) {
			if (ol < sizeof(others))
				ol += (size_t)snprintf(others + ol,
				    sizeof(others) - ol, " %s", dev);
			continue;
		}
		/* The second names the first too: each on a line of its own. */
		if (++found == 1) {
			(void)snprintf(first, sizeof(first), "%s", dev);
		} else {
			if (found == 2)
				warnx("%s: labelled '%s': %s", who, label,
				    first);
			warnx("%s: labelled '%s': %s", who, label, dev);
		}
	}
	(void)closedir(d);
	/* Said once, with the answer: none found is asked again, but last. */
	if (others[0] != '\0' && (found > 0 || last))
		warnx("%s: labelled '%s', not on the boot disk:%s: not this "
		    "machine's, not taken", who, label, others);
	if (found > 1) {
		warnx("%s: %d disks labelled '%s': none taken -- "
		    "remove all but one", who, found, label);
		return (-2);
	}
	if (found == 0)
		return (-1);
	(void)snprintf(out, outlen, "%s", first);
	return (0);
}

/*
 * A disk may not be there yet when PID 1 and the monitor look: init
 * runs while USB is still enumerating, and usb-storage waits a second
 * before it scans a new disk (drivers/usb/storage delay_use).  A virtio
 * disk under qemu is there at once, so only metal showed it: the stick's
 * swmdata was never found, no session image opened and no workspace
 * could spawn.  So a label is looked for again until it appears, for a
 * bounded time -- the kernel's rootwait, with a cap, and the input
 * coldplug settle's step (bin/swm-wl/main.c).
 */
#define DOM0_DISK_STEP_MS	100
#define DOM0_DISK_WAIT_MS	15000

int
dom0_fstab_resolve(const struct dom0_fstab_ent *e, const char *boot,
    char *out, size_t outlen)
{
	const struct timespec	 step = { 0, DOM0_DISK_STEP_MS * 1000000L };
	const char		*ask = NULL;
	char			 bdisk[PATH_MAX];
	int			 waited = 0, rc;

	if (strncmp(e->dev, "LABEL=", 6) != 0) {
		(void)snprintf(out, outlen, "%s", e->dev);
		return (0);
	}
	/*
	 * swmdata is on the disk the stub booted from: the installer lays
	 * them together.  Another install's disk in the box carries a
	 * swmdata too, there before a USB stick is, and its own key, which
	 * this world's does not open: taken, it is mapped all the same (the
	 * mapping checks no key) and its garbage does not mount.  So with the
	 * boot disk known, swmdata is looked for on it alone, and waited for
	 * until it comes.  A /srv disk may be any disk: a whole disk, or a
	 * partition of the boot disk, the one table asked, at each look.  With
	 * no boot disk named, no table is asked: only a whole disk's file
	 * system is found.
	 */
	if (strcmp(e->mnt, SESSION_SWMDATA_ROOT) != 0) {
		ask = boot;
		boot = NULL;
	}
	for (;;) {
		if (ask != NULL)
			(void)boot_disk("dom0 init", ask, bdisk);
		if ((rc = dom0_label_dev("dom0 init", e->dev + 6, e->crypt ?
		    DOM0_LABEL_LUKS2 : DOM0_LABEL_XFS, boot,
		    waited >= DOM0_DISK_WAIT_MS, out, outlen)) == 0)
			break;
		if (rc == -2)
			return (-2);	/* two: named, and no wait mends it */
		if (waited >= DOM0_DISK_WAIT_MS) {
			warnx("dom0 init: no %s disk labelled '%s' for %s%s%s "
			    "after %dms", e->crypt ? "LUKS2" : "XFS",
			    e->dev + 6, e->mnt, boot != NULL ? " on the disk "
			    "of the boot partition " : "", boot != NULL ? boot :
			    "", waited);
			return (-1);
		}
		(void)nanosleep(&step, NULL);
		waited += DOM0_DISK_STEP_MS;
	}
	if (waited > 0)
		warnx("dom0 init: %s appeared after %dms", e->dev, waited);
	return (0);
}

int
dom0_fstab_mount_one(const struct dom0_fstab_ent *e, const char *src,
    const char *data, const char *who)
{
	if (mkdir_beneath(AT_FDCWD, e->mnt, 0755) != 0 ||
	    mount(src, e->mnt, e->fs, e->flags, data) != 0) {
		warn("%s: mount %s (%s) at %s", who, e->dev, src, e->mnt);
		return (-1);
	}
	return (0);
}

void
dom0_fstab_mounted(const struct dom0_fstab_ent *e, const char *src)
{
	const char	*ro = (e->flags & MS_RDONLY) ? ",ro" : "";
	const char	*crypt = e->crypt ? ",crypt" : "";

	warnx("dom0 init: mounted %s (%s) at %s (%s%s%s,nosuid,nodev,noexec,"
	    "noatime)", e->dev, src, e->mnt, e->fs, ro, crypt);
}

int
dom0_mount_of(dev_t dev, char *out, size_t cap)
{
	char		 line[4096], fsroot[PATH_MAX], at[PATH_MAX];
	unsigned int	 ma, mi;
	FILE		*f;
	int		 rc = -1;

	if ((f = fopen("/proc/self/mountinfo", "re")) == NULL)
		return (-1);
	/* id parent major:minor root mount-point ...: no stat of a mount. */
	while (rc != 0 && fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%*u %*u %u:%u %4095s %4095s", &ma, &mi,
		    fsroot, at) == 4 && makedev(ma, mi) == dev &&
		    strcmp(fsroot, "/") == 0 && strchr(at, '\\') == NULL &&
		    strlcpy(out, at, cap) < cap)
			rc = 0;
	(void)fclose(f);
	return (rc);
}

int
dom0_mounted(const char *path)
{
	struct statx	sx;

	return (statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, 0, &sx) == 0 &&
	    (sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0 &&
	    (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0);
}

void
dom0_fstab_mount_plain(void)
{
	struct dom0_fstab_ent	 e;
	FILE			*ff = fopen(DOM0_FSTAB_PATH, "r");
	char			 src[300], boot[DOM0_BOOT_PART_LEN];
	const char		*bp;
	int			 rc;

	if (ff == NULL)
		return;
	bp = dom0_boot_part(boot, sizeof(boot)) == 0 ? boot : NULL;
	/* A refused line is the monitor's to raise, after the fork. */
	while ((rc = dom0_fstab_next(ff, &e)) != 0) {
		if (rc < 0 || e.crypt)
			continue;	/* the monitor opens it with the key */
		if (dom0_fstab_resolve(&e, bp, src, sizeof(src)) == 0 &&
		    dom0_fstab_mount_one(&e, src, NULL, "dom0 init") == 0)
			dom0_fstab_mounted(&e, src);
	}
	(void)fclose(ff);
}

int
dom0_boot_part(char *out, size_t outlen)
{
	FILE	*f;
	char	 line[64];
	size_t	 i, n;
	int	 ok;

	if ((f = fopen(DOM0_BOOT_PART_PATH, "re")) == NULL)
		return (-1);
	ok = fgets(line, sizeof(line), f) != NULL;
	(void)fclose(f);
	if (ok) {
		line[strcspn(line, "\n")] = '\0';
		/* 8-4-4-4-12 hex digits, as the kernel spells PARTUUID=. */
		ok = (n = strlen(line)) == DOM0_BOOT_PART_LEN - 1;
		for (i = 0; ok && i < n; i++)
			ok = i == 8 || i == 13 || i == 18 || i == 23 ?
			    line[i] == '-' : isxdigit((unsigned char)line[i]);
	}
	if (!ok || outlen < DOM0_BOOT_PART_LEN) {
		warnx("dom0 init: %s is not a partition's GUID: swmdata is "
		    "looked for on every disk", DOM0_BOOT_PART_PATH);
		return (-1);
	}
	(void)snprintf(out, outlen, "%s", line);
	return (0);
}

/*
 * fd's regular files given ts, then each directory in it, depth levels
 * down, then fd itself; a link never followed.  0, or -1 when any was
 * not stamped.
 */
static int
store_stamp_dir(int fd, const struct timespec ts[2], int depth)
{
	struct stat	 st;
	struct dirent	*de;
	DIR		*d;
	int		 dup, sub, rv = 0;

	if ((dup = fcntl(fd, F_DUPFD_CLOEXEC, 3)) < 0)
		return (-1);
	if ((d = fdopendir(dup)) == NULL) {
		(void)close(dup);
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0 ||
		    fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
			continue;
		if (S_ISREG(st.st_mode)) {
			if (utimensat(fd, de->d_name, ts,
			    AT_SYMLINK_NOFOLLOW) != 0)
				rv = -1;
		} else if (S_ISDIR(st.st_mode) && depth > 0) {
			if ((sub = openat(fd, de->d_name, O_RDONLY |
			    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
			    store_stamp_dir(sub, ts, depth - 1) != 0)
				rv = -1;
			if (sub >= 0)
				(void)close(sub);
		}
	}
	(void)closedir(d);
	if (futimens(fd, ts) != 0)
		rv = -1;
	return (rv);
}

/*
 * The image store's one time (session.h): here, with the disks it lives
 * on, so swmtool, which links this file of libsession alone, gives an
 * update's store the time the monitor gives it back.
 */
int
session_store_stamp(int dirfd)
{
	struct stat	 st;
	struct timespec	 ts[2];
	struct dirent	*de;
	DIR		*d;
	int		 fd, rv = 0;

	/*
	 * The one time is the oldest of the store's and its files' (as at
	 * boot), never the store's own alone: a write just now (a rescue's
	 * rename in) moved that to now, and the points before it would leave
	 * every lister.
	 */
	if (points_oldest(dirfd, &ts[0]) != 0 ||
	    (d = opendir_at(dirfd)) == NULL)
		return (-1);
	ts[1] = ts[0];
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISREG(st.st_mode))
			continue;
		if (utimensat(dirfd, de->d_name, ts, AT_SYMLINK_NOFOLLOW) != 0)
			rv = -1;
	}
	(void)closedir(d);
	/*
	 * Time travel's directory, each session's in it and its points:
	 * the one time too, so none says when a world was last used.
	 */
	if ((fd = openat(dirfd, POINTS_STORE_DIR, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		if (store_stamp_dir(fd, ts, 1) != 0)
			rv = -1;
		(void)close(fd);
	} else if (errno != ENOENT)
		rv = -1;
	/* And the store's own access time: the one time is both. */
	if (futimens(dirfd, ts) != 0)
		rv = -1;
	return (rv);
}
