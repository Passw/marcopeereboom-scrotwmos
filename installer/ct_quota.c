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
 * A container's disk limit (doc/design-byol-containers.md, "Disk"): an
 * XFS project id per root, its range's start / CT_RANGE_IDS, laid with
 * FS_XFLAG_PROJINHERIT on the directory the copy goes into, before the
 * copy (FS_IOC_FSSETXATTR); its hard block and inode limits by
 * quotactl_fd on that directory, so the fd names the file system and no
 * block device is looked for.  With quota off the id is laid all the
 * same; not XFS, nothing.  The limit's record is the wrapper's CT_DISK
 * file, root's: a user's YAML is the user's.
 */

#include "installer/ct.h"

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>

#include <linux/dqblk_xfs.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/quota.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CT_BB		512	/* fs_disk_quota's blocks, XFS's basic block */
#define CT_DISK_FILE_MAX 32	/* the wrapper's CT_DISK, its bytes */

uint32_t
ct_prj_of(unsigned long start)
{
	if (start < CT_RANGE_FLOOR || start >= CT_RANGE_TOP ||
	    start % CT_RANGE_IDS != 0)
		return (0);
	return ((uint32_t)(start / CT_RANGE_IDS));
}

uint32_t
ct_prj_place(uid_t uid)
{
	if (uid == 0 || uid >= CT_RANGE_FLOOR)
		return (0);
	return (CT_PRJ_PLACE + (uint32_t)uid);
}

int64_t
ct_disk_sum(const int64_t *each, size_t n)
{
	int64_t	sum = 0;
	size_t	i;

	for (i = 0; i < n; i++) {
		if (each[i] <= 0)
			continue;
		if (each[i] > INT64_MAX - sum)
			return (INT64_MAX);
		sum += each[i];
	}
	return (sum);
}

static int
quotactl_at(int fd, int cmd, uint32_t id, void *addr)
{
	return ((int)syscall(SYS_quotactl_fd, fd, QCMD(cmd, PRJQUOTA), id,
	    addr));
}

enum ct_quota
ct_quota_state(int fd)
{
	struct statfs		sf;
	struct fs_quota_stat	qs;

	if (fstatfs(fd, &sf) != 0 || sf.f_type != XFS_SUPER_MAGIC)
		return (CT_QUOTA_NONE);
	memset(&qs, 0, sizeof(qs));
	qs.qs_version = FS_QSTAT_VERSION;
	if (quotactl_at(fd, Q_XGETQSTAT, 0, &qs) != 0)
		return (CT_QUOTA_OFF);
	return ((qs.qs_flags & FS_QUOTA_PDQ_ENFD) ? CT_QUOTA_ON :
	    CT_QUOTA_OFF);
}

void
ct_disk_say(const char *dir)
{
	int	fd;

	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return;
	switch (ct_quota_state(fd)) {
	case CT_QUOTA_NONE:
		printf("disk quota: none, not XFS\n");
		break;
	case CT_QUOTA_OFF:
		printf("disk quota: off until reboot\n");
		break;
	case CT_QUOTA_ON:
		break;
	}
	(void)close(fd);
}

/* fd's project id, and PROJINHERIT on or off: 0, or -1 with errno. */
static int
prj_put(int fd, uint32_t id, int inherit)
{
	struct fsxattr	fa;

	if (ioctl(fd, FS_IOC_FSGETXATTR, &fa) != 0)
		return (-1);
	fa.fsx_projid = id;
	if (inherit)
		fa.fsx_xflags |= FS_XFLAG_PROJINHERIT;
	else
		fa.fsx_xflags &= ~FS_XFLAG_PROJINHERIT;
	return (ioctl(fd, FS_IOC_FSSETXATTR, &fa));
}

/* id's hard limits: bytes, bytes / CT_DISK_INODE inodes; 0 none. */
static int
limit_put(int fd, uint32_t id, int64_t bytes)
{
	struct fs_disk_quota	d;

	memset(&d, 0, sizeof(d));
	d.d_version = FS_DQUOT_VERSION;
	d.d_flags = FS_PROJ_QUOTA;
	d.d_id = id;
	d.d_fieldmask = FS_DQ_BSOFT | FS_DQ_BHARD | FS_DQ_ISOFT | FS_DQ_IHARD;
	if (bytes > 0) {
		d.d_blk_hardlimit = ((uint64_t)bytes + CT_BB - 1) / CT_BB;
		d.d_ino_hardlimit = (uint64_t)bytes / CT_DISK_INODE;
	}
	return (quotactl_at(fd, Q_XSETQLIM, id, &d));
}

int
ct_disk_lay(int fd, const char *what, uint32_t id, int64_t bytes,
    int inherit)
{
	enum ct_quota	q;

	if (id == 0 || (q = ct_quota_state(fd)) == CT_QUOTA_NONE)
		return (0);
	if (prj_put(fd, id, inherit) != 0) {
		warn("%s: project id %lu", what, (unsigned long)id);
		return (-1);
	}
	if (q == CT_QUOTA_ON && limit_put(fd, id, bytes) != 0) {
		warn("%s: project %lu's limit", what, (unsigned long)id);
		return (-1);
	}
	return (0);
}

int
ct_disk_clear(int fd, const char *what, uint32_t id)
{
	if (id == 0 || ct_quota_state(fd) != CT_QUOTA_ON)
		return (0);
	if (limit_put(fd, id, 0) != 0) {
		warn("%s: project %lu's limit", what, (unsigned long)id);
		return (-1);
	}
	return (0);
}

int
ct_disk_used(int fd, uint32_t id, int64_t *used, int64_t *limit)
{
	struct fs_disk_quota	d;

	*used = *limit = 0;
	if (id == 0 || ct_quota_state(fd) != CT_QUOTA_ON)
		return (1);
	memset(&d, 0, sizeof(d));
	if (quotactl_at(fd, Q_XGETQUOTA, id, &d) != 0)
		return (errno == ENOENT ? 0 : -1);
	*used = (int64_t)(d.d_bcount * CT_BB);
	*limit = (int64_t)(d.d_blk_hardlimit * CT_BB);
	return (0);
}

int
ct_disk_put(int wfd, int64_t bytes)
{
	char	b[CT_DISK_FILE_MAX];
	int	fd, n, rc = -1;

	n = snprintf(b, sizeof(b), "%lld\n", (long long)bytes);
	(void)unlinkat(wfd, CT_DISK, 0);
	if ((fd = openat(wfd, CT_DISK, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0644)) >= 0) {
		if (fchmod(fd, 0644) == 0 && write(fd, b, (size_t)n) == n &&
		    fsync(fd) == 0)
			rc = 0;
		if (close(fd) != 0)
			rc = -1;
	}
	if (rc != 0)
		warn(CT_DISK);
	return (rc);
}

int
ct_disk_get(int wfd, int64_t *bytes)
{
	struct stat	sb;
	char		b[CT_DISK_FILE_MAX];
	ssize_t		n;
	int		fd;

	*bytes = 0;
	if ((fd = openat(wfd, CT_DISK, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 1 : -1);
	n = -1;
	if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == 0)
		n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	if (n <= 1 || b[n - 1] != '\n')
		return (-1);
	b[n - 1] = '\0';
	return (ct_size(b, bytes) != 0 ? -1 : 0);
}
