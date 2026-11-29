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

#ifndef _LIBSESSION_DOM0_FSTAB_H_
#define _LIBSESSION_DOM0_FSTAB_H_

#include <sys/types.h>

#include <stdint.h>
#include <stdio.h>

/*
 * The dom0 world disks, from /etc/scrotwmos/dom0.fstab (the world's sealed
 * config, served by the stub).  One line per disk: <device> <mountpoint>
 * <fstype> [opts], opts a comma word from {ro, noexec, crypt}.  <device> is
 * a path or LABEL=<name> (an XFS or a LUKS2 label; the dom0 has no udev).
 *
 * Two passes, one parser:
 *   - PID 1, before the privsep fork, mounts the plain lines
 *     (dom0_fstab_mount_plain) and skips the crypt lines;
 *   - the root monitor, after it has read the boot handoff, opens each crypt
 *     line (the layer-1 swmdata FDE) with the disk key and mounts the mapping.
 * MS_NOSUID|MS_NODEV|MS_NOEXEC are forced on every mount: the dom0 runs
 * nothing from a world's disk ("noexec" in opts is taken, and changes
 * nothing).
 */
#define DOM0_FSTAB_PATH		"/etc/scrotwmos/dom0.fstab"

struct dom0_fstab_ent {
	char		dev[256];	/* path or LABEL=<name> */
	char		mnt[256];
	char		fs[64];
	unsigned long	flags;		/* MS_* */
	int		crypt;		/* opts had "crypt" */
};

/*
 * Next line of f into *e, skipping comments and blank lines.  1 read; -1
 * a line refused, warned (fewer than three fields, or a mount point not
 * /swmdata or /srv/<name>), which the caller counts and reads on past;
 * 0 at end.
 */
int	dom0_fstab_next(FILE *f, struct dom0_fstab_ent *e);

/*
 * The partition the boot stub was loaded from, as it names it in the
 * initrd it serves (lib/libkeys/keys.h KEYS_CONFIG_PART_FILE): the GPT
 * unique GUID of the ESP, as the kernel's uevent spells PARTUUID=.  Into
 * out (DOM0_BOOT_PART_LEN): 0; -1 none -- an old stub, an ESP on an MBR
 * disk, a boot not through the stub (byol, a test's init) -- or a file that
 * is not that text (said).
 */
#define DOM0_BOOT_PART_PATH	"/etc/scrotwmos/boot-partuuid"
#define DOM0_BOOT_PART_LEN	37	/* 8-4-4-4-12 hex and a NUL */
int	dom0_boot_part(char *out, size_t outlen);

/*
 * Resolve e->dev (path or LABEL=) to a device path in out.  0; -1 no such
 * disk in time; -2 more than one with the label (each named, at once).
 * out is written only on 0.  boot (dom0_boot_part, or NULL) is the boot
 * partition: the /swmdata line's disk is then the one on the boot disk,
 * waited for as a missing label is; every other line's, or with boot
 * NULL, the one disk with its label anywhere.
 */
int	dom0_fstab_resolve(const struct dom0_fstab_ent *e, const char *boot,
	    char *out, size_t outlen);

/*
 * The one block device whose superblock carries label, of kind: an XFS
 * label (a plain line), a LUKS2 label (a crypt line: the XFS inside is
 * ciphertext until the monitor opens it; a LUKS1 header never), or a FAT32
 * volume label (the installer's ESP, less its padding).  /sys/class/block
 * is scanned and each /dev node opened (devtmpfs made them).  Every device
 * present at the scan is read (one that appears after it is the hotplug
 * path's): with two or more carrying the label, none is taken, each is
 * named on a line of its own that who begins (the dom0's "dom0 init", as
 * its alert's log hint says), and no wait mends it (the dom0 still boots;
 * a refused swmdata stays shut, and every image session is refused).
 * Taking the first met, in an order no one controls, would open a stale
 * clone of this box's own disk (a silent rollback) as readily as the disk
 * itself.
 * With boot (a PARTUUID, dom0_boot_part) only a device on the disk of
 * the partition boot names counts: another disk's with the label is not
 * this machine's -- a second install's, whose key does not open it -- and
 * is named on one line, not taken, when the answer is 0 or -2, or with
 * last (the caller's last look: on -1 it asks again).  -1 too while no
 * partition is boot (the disk not there yet); -2 when two are, seen in
 * one scan (a byte copy of the boot disk), each named.  A copy there
 * before the boot disk is, alone in its scan, is taken for it: the
 * stick booted beside its twin in the box opens the twin's swmdata.
 * 0 and out, the one; -1 none; -2 more.  out is written only on 0.
 */
#define DOM0_LABEL_XFS		0
#define DOM0_LABEL_LUKS2	1
#define DOM0_LABEL_VFAT		2
#define DOM0_LABEL_LUKS_UUID	3	/* LUKS1 or 2: the header's uuid */
#define DOM0_LABEL_MAX		49	/* LUKS2: 48 bytes and a NUL */
int	dom0_label_dev(const char *who, const char *label, int kind,
	    const char *boot, int last, char *out, size_t outlen);

/*
 * The label of kind on the device at dev, its superblock read, into fn;
 * "" when it carries none of kind.  0, or -1 (not read).
 */
int	dom0_label_of(const char *dev, int kind, char fn[DOM0_LABEL_MAX]);

/*
 * The XFS on fd, its superblocks read: its size in bytes (the larger of
 * the primary's and the second AG's, which a grow writes at once while
 * the primary waits on the log), its block size and its imaxpct.  0;
 * 1 not XFS; -1 not read, or a superblock out of bounds.
 */
struct dom0_xfs {
	uint64_t	bytes;
	uint32_t	block;
	uint8_t		imaxpct;
};
int	dom0_xfs_size(int fd, struct dom0_xfs *x);

/*
 * Make e->mnt and mount src there with e's flags and data (NULL none).
 * 0, or -1 said as who.
 */
int	dom0_fstab_mount_one(const struct dom0_fstab_ent *e, const char *src,
	    const char *data, const char *who);
/* dom0 init's line for e mounted from src: its device, place and flags. */
void	dom0_fstab_mounted(const struct dom0_fstab_ent *e, const char *src);

/*
 * 1 if path is the root of a mount, as the kernel says (statx's
 * STATX_ATTR_MOUNT_ROOT, Linux 5.8): not a device number against its
 * parent's, which a btrfs subvolume or a bind mount would fool, and not
 * through a symlink.
 */
int	dom0_mounted(const char *path);
/*
 * The directory the file system on dev is mounted at whole (its root, not
 * a bind of a directory in it), in this namespace (/proc/self/mountinfo,
 * no stat of any mount: a dead NFS one hangs none), into out: 0, or -1
 * (none, a name with an escape, or it does not fit).
 */
int	dom0_mount_of(dev_t dev, char *out, size_t cap);

/* PID 1: mount every plain line; crypt lines are the monitor's. */
void	dom0_fstab_mount_plain(void);

#endif /* _LIBSESSION_DOM0_FSTAB_H_ */
