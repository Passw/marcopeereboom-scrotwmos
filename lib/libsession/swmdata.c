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
 * swmdata.c -- swmdata over its disks (swmdata.h).
 * Nothing on a disk is believed before its tag opens; the one thing read
 * through the mapping before the mount is XFS's own size.
 */

#include "lib/libsession/swmdata.h"
#include "lib/libsession/sysfs.h"

#include <sys/ioctl.h>
#include <sys/statfs.h>

#include <dirent.h>
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/fs.h>		/* BLKGETSIZE64 */

/*
 * XFS's grow, fs/xfs/libxfs/xfs_fs.h: the kernel's, no header of it in
 * the tree (no xfsprogs on the dom0).
 */
struct xfs_growfs_data {
	uint64_t	newblocks;
	uint32_t	imaxpct;
};
#define XFS_IOC_FSGROWFSDATA	_IOW('X', 110, struct xfs_growfs_data)

/* A disk of the join past the partition: its tag, then its data. */
#define MEMBER_OFF	(KEYS_MEMBER_TAG_LEN / 512)
_Static_assert(KEYS_MEMBERS_MAX == DMCRYPT_JOIN_MAX,
    "a join holds each disk a tag can name");

void
swmdata_init(struct swmdata *sd)
{
	int	i;

	memset(sd, 0, sizeof(*sd));
	sd->join.img_fd = sd->join.loop_fd = sd->join.loop_nr = -1;
	sd->crypt.img_fd = sd->crypt.loop_fd = sd->crypt.loop_nr = -1;
	for (i = 0; i < KEYS_MEMBERS_MAX; i++)
		sd->fd[i] = -1;
}

size_t
swmdata_disks(const char *part, char out[][NAME_MAX + 1], size_t max)
{
	struct dirent	*de;
	DIR		*d;
	const char	*base;
	char		 own[PATH_MAX], p[PATH_MAX], rp[PATH_MAX];
	size_t		 n = 0;

	base = (base = strrchr(part, '/')) != NULL ? base + 1 : part;
	if (sys_disk_of("/sys/class/block", base, own) != 0)
		own[0] = '\0';
	if ((d = opendir("/sys/block")) == NULL) {
		warn("swmdata: /sys/block");
		return (0);
	}
	while (n < max && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || sys_not_disk(de->d_name))
			continue;
		(void)snprintf(p, sizeof(p), "/sys/block/%s", de->d_name);
		if (realpath(p, rp) == NULL || strcmp(rp, own) == 0)
			continue;
		(void)snprintf(out[n++], NAME_MAX + 1, "%s", de->d_name);
	}
	(void)closedir(d);
	return (n);
}

/*
 * The tags on disks: each one that opens under key, its fd in sd->fd at
 * its place and its tag in tag[] there, *list the one naming the longest
 * join.  0; -3 two disks in one place, or tags that disagree on a disk
 * before them, said in why.
 */
static int
swmdata_tags(char disks[][NAME_MAX + 1], size_t ndisks, const uint8_t *key,
    struct swmdata *sd, struct keys_member tag[KEYS_MEMBERS_MAX],
    const struct keys_member **list, char *why, size_t whylen)
{
	struct keys_member	 m;
	uint8_t			 buf[KEYS_MEMBER_TAG_LEN];
	char			 dev[sizeof("/dev/") + NAME_MAX];
	size_t			 i;
	int			 f, j, k, rc = 0;

	*list = NULL;
	for (i = 0; i < ndisks && rc == 0; i++) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", disks[i]);
		if ((f = open(dev, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
			continue;
		if (pread(f, buf, sizeof(buf), 0) != (ssize_t)sizeof(buf) ||
		    keys_member_open(key, buf, &m) != 0) {
			(void)close(f);
			continue;
		}
		if (sd->fd[m.index] >= 0) {
			(void)close(f);
			(void)snprintf(why, whylen, "two disks hold place %d "
			    "of swmdata, %s one of them", m.index, disks[i]);
			rc = -3;
			break;
		}
		warnx("swmdata: %s is its disk %d of %d", disks[i], m.index,
		    m.count);
		sd->fd[m.index] = f;
		tag[m.index] = m;
		if (*list == NULL || m.count > (*list)->count)
			*list = &tag[m.index];
	}
	/* Every tag names the disks before it as the longest one does. */
	for (j = 1; rc == 0 && *list != NULL && j < KEYS_MEMBERS_MAX; j++)
		for (k = 0; sd->fd[j] >= 0 && k < tag[j].count; k++)
			if (memcmp(&tag[j].d[k], &(*list)->d[k],
			    sizeof(tag[j].d[k])) != 0) {
				(void)snprintf(why, whylen, "the disks of "
				    "swmdata disagree on its disk %d", k);
				rc = -3;
				break;
			}
	explicit_bzero(&m, sizeof(m));
	explicit_bzero(buf, sizeof(buf));
	return (rc);
}

int
swmdata_open(int pfd, char disks[][NAME_MAX + 1], size_t ndisks,
    const uint8_t *key, size_t keylen, const char *node, const char *prefix,
    struct swmdata *sd, char *why, size_t whylen)
{
	struct keys_member		 tag[KEYS_MEMBERS_MAX];
	struct dmcrypt_seg		 seg[KEYS_MEMBERS_MAX];
	char				 jnode[DMCRYPT_NODE_MAX];
	const struct keys_member	*list = NULL;
	int				 jfd, n, rc = -1;

	swmdata_init(sd);
	why[0] = '\0';
	sd->fd[0] = pfd;
	memset(tag, 0, sizeof(tag));
	if (keylen != KEYS_DISK_KEY_LEN || snprintf(jnode, sizeof(jnode),
	    "%s-join", node) >= (int)sizeof(jnode)) {
		warnx("swmdata: a key not the disk key's, or a long node");
		goto out;
	}
	if ((rc = swmdata_tags(disks, ndisks, key, sd, tag, &list, why,
	    whylen)) != 0)
		goto out;
	rc = -1;
	/* The partition, then each disk at its place up to the first gap. */
	seg[0].fd = pfd;
	seg[0].off = DMCRYPT_LUKS2_OFFSET_SECTORS;
	seg[0].len = list != NULL ? list->d[0].sectors : 0;
	seg[0].luks = 1;
	for (n = 1; list != NULL && n < list->count && sd->fd[n] >= 0; n++) {
		seg[n].fd = sd->fd[n];
		seg[n].off = MEMBER_OFF;
		seg[n].len = list->d[n].sectors;
		seg[n].luks = 0;
	}
	if (dmcrypt_join(seg, (size_t)n, jnode, prefix, &sd->join) != 0)
		goto out;
	if ((jfd = open(jnode, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0) {
		warn("swmdata: %s", jnode);
		goto out;
	}
	/* dmcrypt_open_trim owns jfd (closes it on failure too). */
	if (dmcrypt_open_trim(jfd, key, keylen, node, prefix,
	    &sd->crypt) != 0)
		goto out;
	sd->ndisks = n;
	if ((jfd = open(node, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("swmdata: %s", node);
		goto out;
	}
	rc = ioctl(jfd, BLKGETSIZE64, &sd->sectors) == 0 &&
	    dom0_xfs_size(jfd, &sd->fs) >= 0 ? 0 : -1;
	(void)close(jfd);
	if (rc != 0) {
		warnx("swmdata: %s: no size, or a bad XFS superblock", node);
		goto out;
	}
	sd->sectors /= 512;
	if (sd->fs.bytes > sd->sectors * 512) {
		if (list != NULL && n < list->count)
			(void)snprintf(why, whylen, "disk %s %s of %llu GiB "
			    "is missing", list->d[n].model, list->d[n].serial,
			    (unsigned long long)(list->d[n].sectors >> 21));
		else
			(void)snprintf(why, whylen, "a disk of swmdata is "
			    "missing");
		rc = -2;
	}
out:
	explicit_bzero(tag, sizeof(tag));
	if (rc != 0) {
		if (why[0] != '\0')
			warnx("swmdata: %s", why);
		(void)swmdata_close(sd);
	}
	return (rc);
}

/* XFS at mnt grown to the whole mapping, when it is smaller. */
static void
swmdata_grow(const char *mnt, const struct swmdata *sd)
{
	struct xfs_growfs_data	g;
	struct statfs		before, after;
	int			fd;

	if (sd->fs.block == 0 || sd->fs.bytes >= sd->sectors * 512)
		return;
	memset(&g, 0, sizeof(g));
	g.newblocks = sd->sectors * 512 / sd->fs.block;
	g.imaxpct = sd->fs.imaxpct;
	if ((fd = open(mnt, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("swmdata: %s", mnt);
		return;
	}
	/*
	 * Too little past the last AG for one of its own, the kernel grows
	 * nothing and says 0: said as that, every boot.
	 */
	if (fstatfs(fd, &before) != 0 ||
	    ioctl(fd, XFS_IOC_FSGROWFSDATA, &g) != 0 ||
	    fstatfs(fd, &after) != 0)
		warn("swmdata: grow %s to %llu blocks", mnt,
		    (unsigned long long)g.newblocks);
	else if (after.f_blocks > before.f_blocks)
		warnx("swmdata: %s grown to %llu MiB", mnt,
		    (unsigned long long)(sd->sectors >> 11));
	else
		warnx("swmdata: %s: the space past it too small to grow into",
		    mnt);
	(void)close(fd);
}

int
swmdata_mount(const struct dom0_fstab_ent *e, struct swmdata *sd,
    const char *who)
{
	if (dom0_fstab_mount_one(e, sd->crypt.node, "discard", who) != 0) {
		(void)swmdata_close(sd);
		return (-1);
	}
	swmdata_grow(e->mnt, sd);
	return (0);
}

int
swmdata_close(struct swmdata *sd)
{
	int	i, rc = 0;

	if (dmcrypt_close(&sd->crypt) != 0)
		rc = -1;
	if (dmcrypt_close(&sd->join) != 0)
		rc = -1;
	for (i = 0; i < KEYS_MEMBERS_MAX; i++)
		if (sd->fd[i] >= 0) {
			(void)close(sd->fd[i]);
			sd->fd[i] = -1;
		}
	return (rc);
}
