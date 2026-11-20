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
 * agent.c -- a place mounted for serve.c, whoever hosts it (agent.h): the
 * ttvm's /init or byol's place child.  A USB place is the file system
 * whose UUID MOUNT names on the host's place disk or one of its
 * partitions, mounted at the host's mnt nosuid, nodev, noexec; the place
 * is the directory below it MOUNT names, reached with no symlink and not
 * above the mount.  NFS and SMB places are the kernel's own mount; a
 * directory place, byol's, the host's dir (the user's own mount).
 */

#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>	/* NFS_SUPER_MAGIC, CIFS_, SMB2_ */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "agent.h"
#include "place.h"
#include "serve.h"

#define UUID_TEXT	37		/* 36 and its NUL */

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

/* The place's directory below the mount (place_open), made with make. */
static unsigned
place_dir(const struct agent_host *h, const char *path, int make,
    int *dfd)
{
	int	mnt;

	if ((mnt = open(h->mnt, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (BACKUP_IO);
	*dfd = place_open(mnt, path, make);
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
mount_net(const struct agent_host *h, const struct backup_mount *m,
    unsigned long mf)
{
	char		 opts[640], src[300];
	const char	*type;
	unsigned	 code;
	int		 e;

	if ((code = net_args(m, src, sizeof(src), &type, opts,
	    sizeof(opts))) != BACKUP_OK)
		return (code);
	if ((mkdir(h->mnt, 0700) != 0 && errno != EEXIST) ||
	    mount(src, h->mnt, type, mf, opts) != 0) {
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
mount_usb(const struct agent_host *h, const struct backup_mount *m,
    unsigned long mf, char got[UUID_TEXT])
{
	struct dirent	*de;
	const char	*type, *ft = NULL;
	char		 disk[32], dev[PATH_MAX], p[PATH_MAX], fdev[PATH_MAX];
	char		 uuid[UUID_TEXT];
	DIR		*d = NULL;
	int		 n = 0, first = 1;

	if (h->disk == NULL)
		return (BACKUP_BAD);	/* a host with no disk place */
	if (h->disk(disk, sizeof(disk)) != 0)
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
	if ((mkdir(h->mnt, 0700) != 0 && errno != EEXIST) ||
	    mount(fdev, h->mnt, ft, mf, NULL) != 0) {
		warn("mount %s", fdev);
		return (BACKUP_IO);
	}
	return (BACKUP_OK);
}

unsigned
agent_mount(const struct agent_host *h, const struct backup_mount *m,
    char uuid[BACKUP_UUID_TEXT], int *dfd, int *net, uint32_t *why)
{
	struct statfs	sf;
	struct stat	st;
	unsigned long	mf = MS_NOSUID | MS_NODEV | MS_NOEXEC;
	unsigned	code;

	/* Read-only: the journal's replay is the kernel's, nothing else. */
	if (m->flags & BACKUP_MOUNT_RO)
		mf |= MS_RDONLY;
	*net = 0;
	if (m->kind == BACKUP_DIR)
		code = h->dir != NULL ? h->dir(h, m, mf, why) : BACKUP_BAD;
	else
		code = m->kind == BACKUP_USB ? mount_usb(h, m, mf, uuid) :
		    mount_net(h, m, mf);
	if (code == BACKUP_OK)
		code = place_dir(h, m->path, place_make_mode(m->flags), dfd);
	/* The mount's own file system says how a copy is published. */
	if (code == BACKUP_OK) {
		if (fstatfs(*dfd, &sf) != 0)
			code = BACKUP_IO;
		else
			*net = sf.f_type == NFS_SUPER_MAGIC ||
			    sf.f_type == CIFS_SUPER_MAGIC ||
			    sf.f_type == SMB2_SUPER_MAGIC;
	}
	/*
	 * byol's directory, written: its session's directory root's alone
	 * as made (0700), or the box's users read the header and copies.
	 * A file system that shows its mount's modes (cifs's dir_mode)
	 * fails it; an NFS export that squashes root makes it another
	 * user's (nobody's), whose processes would read it.
	 */
	if (code == BACKUP_OK && m->kind == BACKUP_DIR &&
	    (m->flags & BACKUP_MOUNT_RO) == 0) {
		if (fstat(*dfd, &st) != 0)
			code = BACKUP_IO;
		else if (st.st_uid != 0) {
			*why = BACKUP_U_SQUASH;
			code = BACKUP_UNFIT;
		} else if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
			*why = BACKUP_U_OPEN;
			code = BACKUP_UNFIT;
		}
		if (code != BACKUP_OK) {
			(void)close(*dfd);
			*dfd = -1;
		}
	}
	return (code);
}

void
agent_unmount(const struct agent_host *h)
{
	(void)umount2(h->mnt, 0);
}
