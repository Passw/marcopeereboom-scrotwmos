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
 * main.c -- swm-backup as PID 1 of the backup VM
 * (doc/design-timemachine-place.md, "The backup VM"): devtmpfs and sysfs
 * mounted, the bus opened, dom0's commands (vmm/backup_wire.h) served
 * one at a time (serve.c), the power off at DONE or when the bus is
 * gone.  Here: the disks and the mount, serve.c's agent_* calls.  The bus
 * is the lowest-numbered virtio console port (lib/libbus/bus_port.h).
 *
 * The disks are swm-vmm's: the place's (-b) read-write, a USB disk; the
 * point (-r) read-only, told apart by sysfs's ro.  A USB place is the
 * filesystem whose UUID MOUNT names, on the disk or one of its
 * partitions, mounted at PLACE_MNT nosuid, nodev, noexec; the place is
 * the directory below it MOUNT names, reached with no symlink and not
 * above the mount.  NFS and SMB places are mounted through the VM's
 * NIC.
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/openat2.h>

#include "lib/libbus/bus_port.h"

#include "place.h"
#include "serve.h"

#define PACE_MS		100
#define DISK_TRIES	50
#define PLACE_MNT	"/place"
#define UUID_TEXT	37		/* 36 and its NUL */

/* sysfs's one-line file, its first byte, or -1. */
static int
sys_byte(const char *path)
{
	char	c;
	int	fd, n;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = (int)read(fd, &c, 1);
	(void)close(fd);
	return (n == 1 ? c : -1);
}

/*
 * A virtio disk vdX: its name into out, the read-only one when ro, tried
 * tries times PACE_MS apart.
 */
static int
disk_find(int ro, int tries, char *out, size_t len)
{
	struct dirent	*de;
	char		 p[PATH_MAX];
	DIR		*d;
	int		 t, found = 0;

	for (t = 0; !found && t < tries; t++) {
		if (t > 0)
			(void)poll(NULL, 0, PACE_MS);
		if ((d = opendir("/sys/block")) == NULL)
			continue;
		while (!found && (de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, "vd", 2) != 0)
				continue;
			(void)snprintf(p, sizeof(p), "/sys/block/%s/ro",
			    de->d_name);
			if (sys_byte(p) == (ro ? '1' : '0') &&
			    snprintf(out, len, "%s", de->d_name) < (int)len)
				found = 1;
		}
		(void)closedir(d);
	}
	return (found ? 0 : -1);
}

/* The 16 bytes of a UUID as text, lower case, 8-4-4-4-12. */
static void
uuid_text(const uint8_t *u, char out[UUID_TEXT])
{
	(void)snprintf(out, UUID_TEXT, "%02x%02x%02x%02x-%02x%02x-%02x%02x-"
	    "%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4],
	    u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14],
	    u[15]);
}

/*
 * The file system on dev, by its superblock: its type and UUID, or -1.
 * XFS, ext4 and btrfs, the ones that keep holes and a link.
 */
static int
fs_ident(const char *dev, const char **type, char uuid[UUID_TEXT])
{
	static uint8_t	sb[65536 + 4096];
	ssize_t		n;
	int		fd;

	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = pread(fd, sb, sizeof(sb), 0);
	(void)close(fd);
	if (n >= 512 && memcmp(sb, "XFSB", 4) == 0) {
		*type = "xfs";
		uuid_text(sb + 32, uuid);
		return (0);
	}
	if (n >= 1024 + 0x78 && sb[1024 + 0x38] == 0x53 &&
	    sb[1024 + 0x39] == 0xef) {
		*type = "ext4";
		uuid_text(sb + 1024 + 0x68, uuid);
		return (0);
	}
	if (n >= 65536 + 0x48 && memcmp(sb + 65536 + 0x40, "_BHRfS_M",
	    8) == 0) {
		*type = "btrfs";
		uuid_text(sb + 65536 + 0x20, uuid);
		return (0);
	}
	return (-1);
}

/* The place's directory below the mount, no symlink, no other mount. */
static unsigned
place_dir(const char *path, int *dfd)
{
	struct open_how	how;
	int		mnt;

	if ((mnt = open(PLACE_MNT, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (BACKUP_IO);
	memset(&how, 0, sizeof(how));
	how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
	*dfd = (int)syscall(SYS_openat2, mnt, path[0] != '\0' ? path : ".",
	    &how, sizeof(how));
	(void)close(mnt);
	return (*dfd >= 0 ? BACKUP_OK : BACKUP_ABSENT);
}

/*
 * An NFS or SMB target, as net_args builds it from MOUNT, the kernel's
 * own mount(2), nothing between: NFS 4.2 (holes, a punch, SEEK_DATA and
 * a clone are 4.2's), soft so a gone server is an error, not a hang; SMB
 * 3.1.1, the password wiped after.  ABSENT when the server does not
 * answer.
 */
static unsigned
mount_net(const struct backup_mount *m, unsigned long mf)
{
	char		 opts[640], src[300];
	const char	*type;
	unsigned	 code;
	int		 e;

	if ((code = net_args(m, src, sizeof(src), &type, opts,
	    sizeof(opts))) != BACKUP_OK)
		return (code);
	if ((mkdir(PLACE_MNT, 0700) != 0 && errno != EEXIST) ||
	    mount(src, PLACE_MNT, type, mf, opts) != 0) {
		e = errno;
		explicit_bzero(opts, sizeof(opts));
		warnx("mount %s: %s", type, strerror(e));
		return (e == ETIMEDOUT || e == EHOSTUNREACH ||
		    e == ECONNREFUSED || e == ENETUNREACH ||
		    e == ENOENT ? BACKUP_ABSENT : BACKUP_IO);
	}
	explicit_bzero(opts, sizeof(opts));
	return (BACKUP_OK);
}

/*
 * The USB place: its file system by UUID, or with uuid "" the one file
 * system the place disk holds (none or two: ABSENT), mounted; its
 * directory open; the UUID into got.
 */
static unsigned
mount_usb(const struct backup_mount *m, unsigned long mf,
    char got[UUID_TEXT])
{
	struct dirent	*de;
	const char	*type, *ft = NULL;
	char		 disk[32], dev[PATH_MAX], p[PATH_MAX], fdev[PATH_MAX];
	char		 uuid[UUID_TEXT];
	DIR		*d = NULL;
	int		 n = 0, first = 1;

	if (disk_find(0, DISK_TRIES, disk, sizeof(disk)) != 0)
		return (BACKUP_ABSENT);
	/* The whole disk first, then each partition sysfs lists under it. */
	(void)snprintf(p, sizeof(p), "/sys/block/%s", disk);
	for (;;) {
		if (first) {
			(void)snprintf(dev, sizeof(dev), "/dev/%s", disk);
			first = 0;
			d = opendir(p);
		} else {
			if (d == NULL || (de = readdir(d)) == NULL)
				break;
			if (strncmp(de->d_name, disk, strlen(disk)) != 0)
				continue;
			(void)snprintf(dev, sizeof(dev), "/dev/%s",
			    de->d_name);
		}
		if (fs_ident(dev, &type, uuid) != 0 || (m->uuid[0] != '\0' &&
		    strcmp(uuid, m->uuid) != 0))
			continue;
		if (n++ == 0) {
			(void)snprintf(fdev, sizeof(fdev), "%s", dev);
			(void)snprintf(got, UUID_TEXT, "%s", uuid);
			ft = type;
		}
	}
	if (d != NULL)
		(void)closedir(d);
	if (n != 1)
		return (BACKUP_ABSENT);
	if ((mkdir(PLACE_MNT, 0700) != 0 && errno != EEXIST) ||
	    mount(fdev, PLACE_MNT, ft, mf, NULL) != 0) {
		warn("mount %s", fdev);
		return (BACKUP_IO);
	}
	return (BACKUP_OK);
}

unsigned
agent_mount(const struct backup_mount *m, char uuid[BACKUP_UUID_TEXT],
    int *dfd, int *net)
{
	unsigned long	mf = MS_NOSUID | MS_NODEV | MS_NOEXEC;
	unsigned	code;

	/* Read-only: the journal's replay is the kernel's, nothing else. */
	if (m->flags & BACKUP_MOUNT_RO)
		mf |= MS_RDONLY;
	*net = m->kind != BACKUP_USB;
	code = m->kind == BACKUP_USB ? mount_usb(m, mf, uuid) :
	    mount_net(m, mf);
	if (code == BACKUP_OK)
		code = place_dir(m->path, dfd);
	return (code);
}

void
agent_unmount(void)
{
	(void)umount2(PLACE_MNT, 0);
}

/*
 * The point, when the VM has one: a copy's source.  The disks probed
 * before /init ran, so one look: none is a VM for init, list, restore or
 * the scrub, which booted none.
 */
unsigned
agent_point(int *src)
{
	char	disk[32], dev[PATH_MAX];

	*src = -1;
	if (disk_find(1, 1, disk, sizeof(disk)) != 0)
		return (BACKUP_OK);
	if (snprintf(dev, sizeof(dev), "/dev/%s", disk) >= (int)sizeof(dev) ||
	    (*src = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (BACKUP_IO);
	return (BACKUP_OK);
}

int
main(void)
{
	int	port;

	/*
	 * devtmpfs, for the port's and the disks' nodes, and sysfs, for
	 * which disk is which.  With either mount failed there is no port
	 * or no disk: said on the console, then the power off, which dom0
	 * reads as no reply.
	 */
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		warn("devtmpfs");
	else if ((mkdir("/sys", 0555) != 0 && errno != EEXIST) ||
	    mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		warn("sysfs");
	else if ((port = bus_port_open("/dev", BUS_PORT_TRIES,
	    BUS_PORT_PACE_MS)) >= 0) {
		serve(port);
		(void)fsync(port);
	}
	sync();
	(void)umount2(PLACE_MNT, 0);
	(void)reboot(RB_POWER_OFF);
	for (;;)
		(void)poll(NULL, 0, -1);
}
