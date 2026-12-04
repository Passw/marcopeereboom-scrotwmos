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
#include "lib/libsession/blkdisk.h"
#include "lib/libsession/session.h"
#include "lib/libcompat/strl.h"

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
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

/* 1 when two tags name their first k disks alike. */
static int
swmdata_agree(const struct keys_member *a, const struct keys_member *b,
    int k)
{
	int	i;

	for (i = 0; i < k; i++)
		if (memcmp(&a->d[i], &b->d[i], sizeof(a->d[i])) != 0)
			return (0);
	return (1);
}

/*
 * The join's segments into seg, each fds[i] at its place up to the
 * first fd missing: the partition past its header, each disk past its
 * tag, each as long as list says (list NULL: the partition alone, to its
 * end).  The segments made; fds[0], the partition's, is always there.
 */
static int
swmdata_segs(const int *fds, const struct keys_member *list,
    struct dmcrypt_seg *seg)
{
	int	i, n = list != NULL ? list->count : 1;

	for (i = 0; i < n && fds[i] >= 0; i++) {
		seg[i].fd = fds[i];
		seg[i].off = i == 0 ? DMCRYPT_LUKS2_OFFSET_SECTORS : MEMBER_OFF;
		seg[i].len = list != NULL ? list->d[i].sectors : 0;
		seg[i].luks = i == 0;
	}
	return (i);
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
	int			 f, j, rc = 0;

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
		if (sd->fd[j] >= 0 && !swmdata_agree(&tag[j], *list,
		    tag[j].count)) {
			(void)snprintf(why, whylen, "the disks of swmdata "
			    "disagree on its disks before %d", j);
			rc = -3;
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
	n = swmdata_segs(sd->fd, list, seg);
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
	/* The join's disks as mapped, for an add's tag. */
	if (list != NULL)
		sd->join_list = *list;
	else
		sd->join_list.d[0].sectors = sd->sectors;
	sd->join_list.count = (uint8_t)n;
	sd->join_list.index = 0;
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

/* XFS at mnt grown to the whole mapping, when it is smaller.  0, or -1. */
static int
swmdata_grow(const char *mnt, struct swmdata *sd)
{
	struct xfs_growfs_data	g;
	struct statfs		before, after;
	int			fd, rc = 0;

	if (sd->fs.block == 0 || sd->fs.bytes >= sd->sectors * 512)
		return (0);
	memset(&g, 0, sizeof(g));
	g.newblocks = sd->sectors * 512 / sd->fs.block;
	g.imaxpct = sd->fs.imaxpct;
	if ((fd = open(mnt, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("swmdata: %s", mnt);
		return (-1);
	}
	/*
	 * Too little past the last AG for one of its own, the kernel grows
	 * nothing and says 0: said as that, every boot.
	 */
	if (fstatfs(fd, &before) != 0 ||
	    ioctl(fd, XFS_IOC_FSGROWFSDATA, &g) != 0 ||
	    fstatfs(fd, &after) != 0) {
		warn("swmdata: grow %s to %llu blocks", mnt,
		    (unsigned long long)g.newblocks);
		rc = -1;
	} else if (after.f_blocks > before.f_blocks) {
		sd->fs.bytes = g.newblocks * sd->fs.block;
		warnx("swmdata: %s grown to %llu MiB", mnt,
		    (unsigned long long)(sd->sectors >> 11));
	} else
		warnx("swmdata: %s: the space past it too small to grow into",
		    mnt);
	(void)close(fd);
	return (rc);
}

int
swmdata_mount(const struct dom0_fstab_ent *e, struct swmdata *sd,
    const char *who)
{
	if (dom0_fstab_mount_one(e, sd->crypt.node, "discard", who) != 0) {
		(void)swmdata_close(sd);
		return (-1);
	}
	(void)swmdata_grow(e->mnt, sd);
	return (0);
}


/* The smallest disk added: a gigabyte past its tag. */
#define MEMBER_MIN	(1ULL << 21)

void
swmdata_add_undo(int fd)
{
	uint8_t	zero[KEYS_MEMBER_TAG_LEN];

	memset(zero, 0, sizeof(zero));
	if (pwrite(fd, zero, sizeof(zero), 0) != (ssize_t)sizeof(zero) ||
	    fsync(fd) != 0)
		warn("swmdata: the tag of a disk not added left on it");
}

/* fd's block device's name ("nvme0n1p2", "sdb") into out. */
static int
swmdata_fd_name(int fd, char out[NAME_MAX + 1])
{
	struct stat	st;

	return (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) &&
	    sys_block_name(major(st.st_rdev), minor(st.st_rdev), out,
	    NAME_MAX + 1) == 0 ? 0 : -1);
}

_Static_assert(sizeof(SESSION_SWMDATA_LABEL) <= GPT_NAME_UNITS,
    "the swmdata label fits a GPT name");

/*
 * disk_gpt's walk: 1 for an entry named as the installer names swmdata,
 * another install's disk.  Its entries are read, not the kernel's
 * partitions: the dom0 asks the boot disk's table alone.
 */
static int
swmdata_other(const uint8_t *ent, const void *arg)
{
	const char	*l = SESSION_SWMDATA_LABEL;
	size_t		 i;

	(void)arg;
	for (i = 0; i < sizeof(SESSION_SWMDATA_LABEL); i++)
		if (ent[GPT_ENTRY_NAME + 2 * i] != (uint8_t)l[i] ||
		    ent[GPT_ENTRY_NAME + 2 * i + 1] != 0)
			return (0);
	return (1);
}

int
swmdata_may_add(const struct swmdata *sd, const char *name, char *why,
    size_t whylen)
{
	char			 p[PATH_MAX + 8], dir[PATH_MAX], own[PATH_MAX];
	char			 q[PATH_MAX + 8], bn[PATH_MAX], bus[16];
	const char		*busy;
	int			 i;

	why[0] = '\0';
	own[0] = '\0';
	(void)snprintf(p, sizeof(p), "/sys/block/%s", name);
	if (sys_not_disk(name) || realpath(p, dir) == NULL) {
		(void)snprintf(why, whylen, "not a disk");
		return (SWMDATA_DEV_NOT);
	}
	/* swmdata's own: its partition's disk, or a disk added to it. */
	for (i = 0; i < KEYS_MEMBERS_MAX; i++) {
		if (sd->fd[i] < 0 || swmdata_fd_name(sd->fd[i], bn) != 0)
			continue;
		if ((i == 0 && sys_disk_of("/sys/class/block", bn, own) ==
		    0 && strcmp(own, dir) == 0) ||
		    (i > 0 && strcmp(bn, name) == 0)) {
			(void)snprintf(why, whylen, "this machine's own disk");
			return (SWMDATA_DEV_SYSTEM);
		}
	}
	(void)snprintf(q, sizeof(q), "%s/queue", dir);
	(void)snprintf(p, sizeof(p), "%s/queue", own);
	(void)snprintf(bn, sizeof(bn), "/sys/block/%s", name);
	disk_bus(bn, bus, sizeof(bus));
	if (sd->fd[0] < 0 || own[0] == '\0')
		(void)snprintf(why, whylen, "this machine's disk is not read");
	else if (sd->ndisks >= KEYS_MEMBERS_MAX)
		(void)snprintf(why, whylen, "this machine takes no more disks");
	/* A cable bumped would stop every world. */
	else if (strcmp(bus, "usb") == 0)
		(void)snprintf(why, whylen, "a USB disk: a pulled cable would "
		    "stop this machine");
	else if (disk_state(name, "/sys/block", "/proc/self/mounts",
	    &busy) == DISK_BUSY)
		(void)snprintf(why, whylen, "%s", busy);
	else if (disk_gpt_dev(name, swmdata_other, NULL, NULL) == 1)
		(void)snprintf(why, whylen, "another machine's disk");
	else if (sys_num(q, "rotational", 2) != sys_num(p, "rotational", 3))
		(void)snprintf(why, whylen, "%s, this machine's is %s",
		    sys_num(q, "rotational", 0) ? "a spinning disk" :
		    "a solid-state disk", sys_num(p, "rotational", 0) ?
		    "spinning" : "solid-state");
	else if (sys_num(q, "logical_block_size", 0) > 4096)
		(void)snprintf(why, whylen, "its blocks are over 4096 bytes");
	else if (sys_num(q, "discard_max_bytes", 0) == 0)
		(void)snprintf(why, whylen, "it cannot be trimmed");
	else if (sys_num(dir, "size", 0) < MEMBER_OFF + MEMBER_MIN)
		(void)snprintf(why, whylen, "smaller than a gigabyte");
	return (why[0] != '\0' ? SWMDATA_DEV_NOT : SWMDATA_DEV_NEW);
}

int
swmdata_add_seal(const struct swmdata *sd, int fd, const char *model,
    const char *serial, uint8_t tag[KEYS_MEMBER_TAG_LEN], char *why,
    size_t whylen)
{
	struct keys_member	m;
	uint8_t			key[KEYS_DISK_KEY_LEN];
	uint64_t		bytes, len;
	int			n = sd->ndisks, rc = -1;

	why[0] = '\0';
	if (n >= KEYS_MEMBERS_MAX) {
		(void)snprintf(why, whylen, "this machine takes no more disks");
		return (-1);
	}
	if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 ||
	    (len = bytes / 512) < MEMBER_OFF + MEMBER_MIN) {
		(void)snprintf(why, whylen, "smaller than a gigabyte");
		return (-1);
	}
	len -= MEMBER_OFF;
	len -= len % (KEYS_MEMBER_TAG_LEN / 512);
	m = sd->join_list;
	m.index = (uint8_t)n;
	m.count = (uint8_t)(n + 1);
	m.d[n].sectors = len;
	(void)strlcpy(m.d[n].model, model, sizeof(m.d[n].model));
	(void)strlcpy(m.d[n].serial, serial, sizeof(m.d[n].serial));
	if (dmcrypt_key_read(sd->crypt.name, key, sizeof(key)) != 0 ||
	    keys_member_seal(key, &m, tag) != 0)
		(void)snprintf(why, whylen, "it was not prepared");
	else
		rc = 0;
	explicit_bzero(key, sizeof(key));
	explicit_bzero(&m, sizeof(m));
	return (rc);
}

int
swmdata_add_erase(int fd, const uint8_t tag[KEYS_MEMBER_TAG_LEN], int trim,
    char *why, size_t whylen)
{
	uint64_t	range[2];
	int		trimmed;

	why[0] = '\0';
	range[0] = 0;
	trimmed = ioctl(fd, BLKGETSIZE64, &range[1]) == 0 &&
	    ioctl(fd, BLKDISCARD, range) == 0;
	if (trim && !trimmed) {
		(void)snprintf(why, whylen, "it was not trimmed");
		return (-1);
	}
	if (pwrite(fd, tag, KEYS_MEMBER_TAG_LEN, 0) !=
	    (ssize_t)KEYS_MEMBER_TAG_LEN || fsync(fd) != 0) {
		(void)snprintf(why, whylen, "it was not written");
		swmdata_add_undo(fd);
		return (-1);
	}
	return (0);
}

int
swmdata_add_join(struct swmdata *sd, const char *mnt, int fd, char *why,
    size_t whylen)
{
	struct dmcrypt_seg	seg[KEYS_MEMBERS_MAX];
	struct keys_member	m;
	uint8_t			key[KEYS_DISK_KEY_LEN];
	uint8_t			tag[KEYS_MEMBER_TAG_LEN];
	uint64_t		old;
	int			fds[KEYS_MEMBERS_MAX], i, n = sd->ndisks, ok;

	why[0] = '\0';
	if (dmcrypt_key_read(sd->crypt.name, key, sizeof(key)) != 0) {
		(void)snprintf(why, whylen, "this machine's key was not read");
		goto undo;
	}
	/* Its tag, read back: this swmdata's next place, the disks before. */
	ok = n < KEYS_MEMBERS_MAX &&
	    pread(fd, tag, sizeof(tag), 0) == (ssize_t)sizeof(tag) &&
	    keys_member_open(key, tag, &m) == 0 && m.index == n &&
	    m.count == n + 1 && swmdata_agree(&m, &sd->join_list, n);
	explicit_bzero(tag, sizeof(tag));
	if (!ok) {
		(void)snprintf(why, whylen, "not the disk the add began with");
		goto undo;
	}
	for (i = 0; i < n; i++)
		fds[i] = sd->fd[i];
	fds[n] = fd;
	(void)swmdata_segs(fds, &m, seg);
	old = sd->sectors;
	if (dmcrypt_join_grow(&sd->join, seg, (size_t)n + 1) != 0) {
		(void)snprintf(why, whylen, "this machine did not take it");
		goto undo;
	}
	if (dmcrypt_grow(&sd->crypt, sd->join.dev, old + m.d[n].sectors, key,
	    sizeof(key)) != 0) {
		(void)snprintf(why, whylen, "this machine did not take it");
		if (dmcrypt_join_grow(&sd->join, seg, (size_t)n) != 0)
			(void)snprintf(why, whylen, "this machine did not take "
			    "it; it stays held until a restart");
		goto undo;
	}
	explicit_bzero(key, sizeof(key));
	sd->fd[n] = fd;
	sd->ndisks = n + 1;
	sd->sectors = old + m.d[n].sectors;
	sd->join_list = m;
	sd->join_list.index = 0;
	explicit_bzero(&m, sizeof(m));
	/* The commit: XFS grown into it.  Cut off, the next mount grows. */
	if (mnt != NULL && swmdata_grow(mnt, sd) != 0) {
		(void)snprintf(why, whylen, "its space comes at the next "
		    "start");
		return (1);
	}
	return (0);
undo:
	explicit_bzero(key, sizeof(key));
	explicit_bzero(&m, sizeof(m));
	swmdata_add_undo(fd);
	return (-1);
}

void
swmdata_add_names(const char *name, char model[KEYS_MEMBER_MODEL_LEN],
    char serial[KEYS_MEMBER_SERIAL_LEN])
{
	char	dir[PATH_MAX];

	(void)snprintf(dir, sizeof(dir), "/sys/block/%s/device", name);
	if (sys_text(dir, "model", model, KEYS_MEMBER_MODEL_LEN) != 0 ||
	    model[0] == '\0')
		(void)strlcpy(model, name, KEYS_MEMBER_MODEL_LEN);
	serial[0] = '\0';
	(void)sys_text(dir, "serial", serial, KEYS_MEMBER_SERIAL_LEN);
}

int
swmdata_add_begin(const struct swmdata *sd, const char *name, uint64_t seq,
    char model[KEYS_MEMBER_MODEL_LEN], uint8_t tag[KEYS_MEMBER_TAG_LEN],
    char *why, size_t whylen)
{
	char	dev[sizeof("/dev/") + NAME_MAX];
	char	serial[KEYS_MEMBER_SERIAL_LEN];
	int	fd;

	if (swmdata_may_add(sd, name, why, whylen) != SWMDATA_DEV_NEW)
		return (-1);
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = disk_claim(dev, seq, DISK_CLAIM_RW)) < 0) {
		(void)snprintf(why, whylen, "it is in use, or not the disk "
		    "shown");
		return (-1);
	}
	swmdata_add_names(name, model, serial);
	if (swmdata_add_seal(sd, fd, model, serial, tag, why, whylen) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
swmdata_add_now(struct swmdata *sd, const char *name, char *why,
    size_t whylen)
{
	char		dev[sizeof("/dev/") + NAME_MAX];
	char		model[KEYS_MEMBER_MODEL_LEN];
	uint8_t		tag[KEYS_MEMBER_TAG_LEN];
	int		fd, rc = -1;

	/* The disk as it is now: none come in under its name since. */
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = swmdata_add_begin(sd, name, disk_seq(NULL, dev), model, tag,
	    why, whylen)) < 0)
		return (-1);
	if (swmdata_add_erase(fd, tag, 1, why, whylen) == 0 &&
	    swmdata_add_join(sd, NULL, fd, why, whylen) == 0)
		rc = 0;
	explicit_bzero(tag, sizeof(tag));
	/* Joined, sd holds it; else its tag wiped by the step that failed. */
	if (rc != 0)
		(void)close(fd);
	return (rc);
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
