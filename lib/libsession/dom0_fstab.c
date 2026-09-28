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

#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/session.h"	/* SESSION_SWMDATA_ROOT */

#include <sys/mount.h>
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* XFS superblock: magic "XFSB" at 0, sb_fname[12] at 108. */
#define XFS_LABEL_OFF	108
#define XFS_LABEL_LEN	12
/*
 * LUKS2 binary header: magic "LUKS\xba\xbe" at 0, its version (big-endian,
 * 16 bits) at 6, label[48] at 24.  LUKS1 has the same magic, version 1, and
 * no label: its cipher name is at 8, 32 bytes, over the label's offset.
 */
#define LUKS_VERSION_OFF	6
#define LUKS_VERSION_2		2
#define LUKS_LABEL_OFF		24
#define LUKS_LABEL_LEN		48
#define DEV_PATH_MAX		300	/* "/dev/" and a 255-byte name */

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
	char	line[640], opt[32], *p;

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
		if (strstr(opt, "ro") != NULL)
			e->flags |= MS_RDONLY;
		if (strstr(opt, "crypt") != NULL)
			e->crypt = 1;
		return (1);
	}
	return (0);
}

/*
 * Resolve LABEL=<name> to a block device by reading the superblock label
 * directly -- the appliance has no udev / no /dev/disk/by-label, and on real
 * hardware the disks are partitions with unpredictable names (never the qemu
 * /dev/vdN).  Scan /sys/class/block and open each /dev node (devtmpfs made
 * them).  A plain disk matches its XFS label; a crypt disk its LUKS2 label
 * (the XFS inside is ciphertext until the monitor opens it), a LUKS1 header
 * never.
 *
 * Every device present at the scan is read (one that appears after it is
 * the hotplug path's): with two or more carrying the label, the disk is
 * refused -- none is taken, each is named, and no wait mends it.  The box
 * still boots; a refused swmdata stays shut, and every image session is
 * refused.  Taking the first met, in an order no one controls, would open a
 * stale clone of this box's own disk (a silent rollback) as readily as the
 * disk itself.  0 and out, the one; -1 none; -2 more.  out is written only
 * on 0.
 */
static int
label_dev(const char *label, int crypt, char *out, size_t outlen)
{
	DIR		*d;
	struct dirent	*e;
	char		 first[DEV_PATH_MAX];
	int		 found = 0;

	if ((d = opendir("/sys/class/block")) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL) {
		char		dev[DEV_PATH_MAX];
		uint8_t		sb[512];
		char		fn[LUKS_LABEL_LEN + 1];
		int		fd;

		if (e->d_name[0] == '.')
			continue;
		(void)snprintf(dev, sizeof(dev), "/dev/%s", e->d_name);
		if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		if (read(fd, sb, sizeof(sb)) != (ssize_t)sizeof(sb)) {
			(void)close(fd);
			continue;
		}
		(void)close(fd);
		fn[0] = '\0';
		if (!crypt && memcmp(sb, "XFSB", 4) == 0) {
			memcpy(fn, sb + XFS_LABEL_OFF, XFS_LABEL_LEN);
			fn[XFS_LABEL_LEN] = '\0';
		} else if (crypt && memcmp(sb, "LUKS\xba\xbe", 6) == 0 &&
		    sb[LUKS_VERSION_OFF] == 0 &&
		    sb[LUKS_VERSION_OFF + 1] == LUKS_VERSION_2) {
			memcpy(fn, sb + LUKS_LABEL_OFF, LUKS_LABEL_LEN);
			fn[LUKS_LABEL_LEN] = '\0';
		}
		if (fn[0] == '\0' || strcmp(fn, label) != 0)
			continue;
		/* The second names the first too: each on a line of its own. */
		if (++found == 1) {
			(void)snprintf(first, sizeof(first), "%s", dev);
		} else {
			if (found == 2)
				warnx("dom0 init: labelled '%s': %s", label,
				    first);
			warnx("dom0 init: labelled '%s': %s", label, dev);
		}
	}
	(void)closedir(d);
	if (found > 1) {
		warnx("dom0 init: %d disks labelled '%s': none taken -- "
		    "remove all but one", found, label);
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
dom0_fstab_resolve(const struct dom0_fstab_ent *e, char *out, size_t outlen)
{
	const struct timespec	 step = { 0, DOM0_DISK_STEP_MS * 1000000L };
	int			 waited = 0, rc;

	if (strncmp(e->dev, "LABEL=", 6) != 0) {
		(void)snprintf(out, outlen, "%s", e->dev);
		return (0);
	}
	while ((rc = label_dev(e->dev + 6, e->crypt, out, outlen)) != 0) {
		if (rc == -2)
			return (-2);	/* two: named, and no wait mends it */
		if (waited >= DOM0_DISK_WAIT_MS) {
			warnx("dom0 init: no %s disk labelled '%s' for %s "
			    "after %dms", e->crypt ? "LUKS2" : "XFS",
			    e->dev + 6, e->mnt, waited);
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
dom0_fstab_mount_one(const struct dom0_fstab_ent *e, const char *src)
{
	char	mnt[sizeof(e->mnt)], *sl;

	/* mountpoints are 2-level (/srv/foo); make both. */
	(void)snprintf(mnt, sizeof(mnt), "%s", e->mnt);
	sl = strrchr(mnt, '/');
	if (sl != NULL && sl != mnt) {
		*sl = '\0';
		(void)mkdir(mnt, 0755);
		*sl = '/';
	}
	(void)mkdir(mnt, 0755);
	if (mount(src, mnt, e->fs, e->flags, NULL) != 0) {
		warn("dom0 init: mount %s (%s) at %s", e->dev, src, mnt);
		return (-1);
	}
	warnx("dom0 init: mounted %s (%s) at %s (%s%s%s,nosuid,nodev,noexec,"
	    "noatime)",
	    e->dev, src, mnt, e->fs, (e->flags & MS_RDONLY) ? ",ro" : "",
	    e->crypt ? ",crypt" : "");
	return (0);
}

void
dom0_fstab_mount_plain(void)
{
	struct dom0_fstab_ent	 e;
	FILE			*ff = fopen(DOM0_FSTAB_PATH, "r");
	char			 src[300];
	int			 rc;

	if (ff == NULL)
		return;
	/* A refused line is the monitor's to raise, after the fork. */
	while ((rc = dom0_fstab_next(ff, &e)) != 0) {
		if (rc < 0 || e.crypt)
			continue;	/* the monitor opens it with the key */
		if (dom0_fstab_resolve(&e, src, sizeof(src)) == 0)
			(void)dom0_fstab_mount_one(&e, src);
	}
	(void)fclose(ff);
}
