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
 * Plain/LUKS2 dm-crypt over a loop-backed image, via bare loop + device-mapper
 * ioctls -- the layer-2 session-image encryption for the swm-wl-only dom0 with
 * NO cryptsetup/libdevmapper.  The dm-crypt table is "crypt aes-xts-plain64
 * <keyhex> 0 <loopdev> <data_offset>"; the key (keys_data_key, 64 bytes =
 * 512-bit XTS) is hex-formatted into that line only transiently and wiped,
 * and the load/remove ioctls carry DM_SECURE_DATA_FLAG so the kernel scrubs
 * its own copy too.  For a LUKS2 image the data area is mapped past the
 * header with the VOLUME key, skipping the keyslot -- the keyslots
 * (cryptsetup-created at install/rescue, which do have tools) stay as the
 * maintenance unlock path.
 *
 * The same open maps a BLOCK DEVICE (the layer-1 swmdata partition): the table
 * then names the device itself (major:minor) and no loop is attached.
 */

#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/sysfs.h"	/* sys_block_name */

#include <sys/file.h>		/* flock */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>		/* getentropy */
#include <sys/stat.h>
#include <sys/sysmacros.h>	/* makedev */

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>		/* PATH_MAX */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>		/* nanosleep */
#include <unistd.h>

#include <linux/dm-ioctl.h>
#include <linux/fs.h>		/* BLKGETSIZE64 */
#include <linux/loop.h>

#define DMCRYPT_SECTOR		512
/*
 * The dm-crypt encryption sector size.  cryptsetup's LUKS2 default is 4096
 * bytes, and the dom0 opens LUKS2 images cryptsetup wrote, so the bare table
 * MUST carry "sector_size:4096" or the aes-xts tweak numbering disagrees and
 * the mapping decrypts to garbage.  Both sides are pinned to this.  A mapped
 * length must be a whole number of these sectors (DMCRYPT_SECTOR_RATIO 512s).
 */
#define DMCRYPT_ENC_SECTOR	4096
#define DMCRYPT_SECTOR_RATIO	(DMCRYPT_ENC_SECTOR / DMCRYPT_SECTOR)	/* 8 */
#define DMCRYPT_KEY_MAX		64	/* aes-256-xts: 512-bit		*/
#define DMCRYPT_LOOP_MAJOR	7
#define DMCRYPT_NAME_RND	8	/* random bytes in the dm name	*/
#define DMCRYPT_TAG_ENV		"SWM_DM_TAG"
#define DMCRYPT_DEVPATH_MAX	64	/* "/dev/loopN", "/dev/mapper/.."*/
/* Fixed text of the crypt table around the key: cipher, spaces, iv_offset,
 * the device (DMCRYPT_DEVPATH_MAX), a 20-digit device offset, and
 * " 2 sector_size:4096 allow_discards", with slack. */
#define DMCRYPT_TABLE_FIXED	192

/* The LUKS2/LUKS1 binary superblock magic at byte 0. */
static const unsigned char luks_magic[6] = { 'L', 'U', 'K', 'S', 0xba, 0xbe };

/* The kernel returns dm_ioctl.dev in new_encode_dev() form: minor low 8 bits,
 * major bits 8..19, minor high bits from 12.  Decode both back out. */
static unsigned int
kdev_major(uint64_t v)
{
	return ((unsigned int)(v & 0xfff00) >> 8);
}

static unsigned int
kdev_minor(uint64_t v)
{
	return ((unsigned int)(v & 0xff) | (unsigned int)((v >> 12) & 0xfff00));
}

/*
 * A bare dm_ioctl header into a caller-zeroed buffer.  The version is pinned to
 * {4,0,0}, not the build toolchain's DM_VERSION_MINOR: the kernel rejects only
 * a caller minor GREATER than its own, so minor 0 is accepted by every dm and
 * we never fail because the musl headers are newer than the appliance kernel.
 * flags carries DM_SECURE_DATA_FLAG for the key-bearing ioctls.
 */
static void
dm_hdr(struct dm_ioctl *di, uint32_t data_size, uint32_t flags,
    const char *name)
{
	di->version[0] = 4;
	di->version[1] = 0;
	di->version[2] = 0;
	di->data_size = data_size;
	di->data_start = (uint32_t)sizeof(struct dm_ioctl);
	di->flags = flags;
	(void)snprintf(di->name, sizeof(di->name), "%s", name);
}

static const char	dmcrypt_hex[] = "0123456789abcdef";

/* n random bytes as 2n hex digits at out, no NUL.  0, or -1 said. */
static int
dmcrypt_rnd_hex(char *out, size_t n)
{
	unsigned char	rnd[DMCRYPT_NAME_RND];
	size_t		i;

	if (n > sizeof(rnd) || getentropy(rnd, n) != 0) {
		warn("dmcrypt: getentropy");
		return (-1);
	}
	for (i = 0; i < n; i++) {
		out[2 * i] = dmcrypt_hex[rnd[i] >> 4];
		out[2 * i + 1] = dmcrypt_hex[rnd[i] & 0x0f];
	}
	return (0);
}

const char *
dmcrypt_tag(void)
{
	static char	tag[DMCRYPT_TAG_LEN + 1];
	const char	*e;

	if (tag[0] != '\0')
		return (tag);
	if ((e = getenv(DMCRYPT_TAG_ENV)) != NULL &&
	    strlen(e) == DMCRYPT_TAG_LEN &&
	    strspn(e, dmcrypt_hex) == DMCRYPT_TAG_LEN)
		memcpy(tag, e, DMCRYPT_TAG_LEN);
	else if (dmcrypt_rnd_hex(tag, DMCRYPT_TAG_LEN / 2) != 0)
		return (NULL);
	tag[DMCRYPT_TAG_LEN] = '\0';
	return (tag);
}

/* Fill dc->name with an OPAQUE random device name ("swm-<tag><hex>").  Random
 * so it never collides, and opaque so `dmsetup ls` (any root) learns nothing
 * about which world is mounted -- the same leak that sank multi-slot keys.wrap.
 * The tag is the process tree's (dmcrypt_tag): its reap takes its own. */
static int
dmcrypt_name(struct dmcrypt *dc, const char *prefix)
{
	const char	*tag;

	if ((tag = dmcrypt_tag()) == NULL)
		return (-1);
	memcpy(dc->name, prefix != NULL ? prefix : "swm-", 4);
	memcpy(dc->name + 4, tag, DMCRYPT_TAG_LEN);
	if (dmcrypt_rnd_hex(dc->name + 4 + DMCRYPT_TAG_LEN,
	    DMCRYPT_NAME_RND) != 0)
		return (-1);
	dc->name[4 + DMCRYPT_TAG_LEN + 2 * DMCRYPT_NAME_RND] = '\0';
	return (0);
}

/*
 * Another process may take the free loop between GET_FREE and CONFIGURE
 * (EBUSY): the next free one, DMCRYPT_LOOP_TRIES in all.
 */
#define DMCRYPT_LOOP_TRIES	8
static int	loop_attach_once(int, int, int *, int *);
static int	dm_resume(int, const char *);
static int	dm_remove(int, const char *, uint32_t);
static int	dm_suspend_flags(int, const char *, uint32_t);

int
dmcrypt_loop_attach(int ifd, int ro, int *nr_out, int *fd_out)
{
	int	i, rc = -1;

	for (i = 0; i < DMCRYPT_LOOP_TRIES; i++)
		if ((rc = loop_attach_once(ifd, ro, nr_out, fd_out)) != 1)
			break;
	return (rc == 0 ? 0 : -1);
}

/*
 * The device-mapper control node, opened once and held: a point suspends
 * the root of a byol, where ttd lives, and its resume must not walk a
 * path then.  A child forked inherits it (O_CLOEXEC: no program run);
 * one that closed it (a point child's closefrom), or whose number now
 * names another file, opens it again: its device checked by fstat, no
 * path walked.  The fd, or -1 said.
 */
static int
dmcrypt_control(void)
{
	static int	cfd = -1;
	static dev_t	rdev;
	struct stat	st;

	if (cfd >= 0 && fstat(cfd, &st) == 0 && S_ISCHR(st.st_mode) &&
	    st.st_rdev == rdev)
		return (cfd);
	if ((cfd = open("/dev/mapper/control", O_RDWR | O_CLOEXEC)) < 0 ||
	    fstat(cfd, &st) != 0) {
		warn("dmcrypt: open /dev/mapper/control");
		if (cfd >= 0)
			(void)close(cfd);
		return (cfd = -1);
	}
	rdev = st.st_rdev;
	return (cfd);
}

int
dmcrypt_control_fd(void)
{
	return (dmcrypt_control());
}

/* One try: 0, -1, or 1 the loop taken under it (EBUSY). */
static int
loop_attach_once(int ifd, int ro, int *nr_out, int *fd_out)
{
	struct loop_config	lc;
	char			path[DMCRYPT_DEVPATH_MAX];
	int			cfd, lfd, nr;

	cfd = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	if (cfd < 0) {
		warn("dmcrypt: open /dev/loop-control");
		return (-1);
	}
	nr = ioctl(cfd, LOOP_CTL_GET_FREE);
	(void)close(cfd);
	if (nr < 0) {
		warn("dmcrypt: LOOP_CTL_GET_FREE");
		return (-1);
	}

	(void)snprintf(path, sizeof(path), "/dev/loop%d", nr);
	lfd = open(path, O_RDWR | O_CLOEXEC);
	if (lfd < 0 && errno == ENOENT) {
		/* Daemonless dom0: devtmpfs usually made it; mknod if not. */
		if (mknod(path, S_IFBLK | 0600,
		    makedev(DMCRYPT_LOOP_MAJOR, (unsigned int)nr)) == 0)
			lfd = open(path, O_RDWR | O_CLOEXEC);
	}
	if (lfd < 0) {
		warn("dmcrypt: open %s", path);
		return (-1);
	}

	memset(&lc, 0, sizeof(lc));
	lc.fd = (uint32_t)ifd;
	/*
	 * AUTOCLEAR only reaps the loop, and only while nothing else holds it.
	 * Once the dm-crypt target below references the loop its holder count
	 * stays > 0, so this does NOT reap a live mapping -- that is the
	 * monitor's job via dmcrypt_close.  It is a backstop for the
	 * narrow window where the loop is attached but the dm map not yet made.
	 */
	lc.info.lo_flags = LO_FLAGS_AUTOCLEAR | (ro ? LO_FLAGS_READ_ONLY : 0);
	if (ioctl(lfd, LOOP_CONFIGURE, &lc) != 0) {
		if (errno == EBUSY) {
			(void)close(lfd);
			return (1);	/* taken under us: the next */
		}
		warn("dmcrypt: LOOP_CONFIGURE %s", path);
		(void)close(lfd);
		return (-1);
	}
	*nr_out = nr;
	*fd_out = lfd;
	return (0);
}

static int
dm_create(int cfd, const char *name, dev_t *dev_out)
{
	struct dm_ioctl	di;

	memset(&di, 0, sizeof(di));
	dm_hdr(&di, (uint32_t)sizeof(di), 0, name);
	if (ioctl(cfd, DM_DEV_CREATE, &di) != 0) {
		warn("dmcrypt: DM_DEV_CREATE %s", name);
		return (-1);
	}
	*dev_out = makedev(kdev_major(di.dev), kdev_minor(di.dev));
	return (0);
}

/*
 * One target of a table: len sectors from start, of type, its params
 * (a crypt's hold the key).
 */
struct dm_tgt {
	uint64_t	 start, len;
	const char	*type;
	const char	*params;
};

/* A target spec's bytes, its params' NUL in them, 8-aligned. */
#define DM_SPEC_LEN(p) \
	((sizeof(struct dm_target_spec) + strlen(p) + 1 + 7) & ~(size_t)7)

/*
 * name's inactive table, its n targets in order, loaded:
 * DM_SECURE_DATA_FLAG always, so the kernel scrubs its copy of a key, and
 * the buffer wiped here.  The table's mode is the load's: read-only opens
 * the device so.  0, or -1 said.
 */
static int
dm_table(int cfd, const char *name, const struct dm_tgt *t, size_t n, int ro)
{
	unsigned char		*buf;
	struct dm_ioctl		*di;
	struct dm_target_spec	*ts;
	size_t			 i, off, total;
	int			 rc = -1;

	total = sizeof(*di);
	for (i = 0; i < n; i++)
		total += DM_SPEC_LEN(t[i].params);
	if ((buf = calloc(1, total)) == NULL) {
		warn("dmcrypt: table %s", name);
		return (-1);
	}
	di = (struct dm_ioctl *)buf;
	dm_hdr(di, (uint32_t)total, DM_SECURE_DATA_FLAG |
	    (ro ? DM_READONLY_FLAG : 0), name);
	di->target_count = (uint32_t)n;
	/* Each spec's next: the bytes from it to the one after it. */
	for (i = 0, off = sizeof(*di); i < n; i++) {
		ts = (struct dm_target_spec *)(buf + off);
		ts->sector_start = t[i].start;
		ts->length = t[i].len;
		ts->next = (uint32_t)DM_SPEC_LEN(t[i].params);
		(void)snprintf(ts->target_type, sizeof(ts->target_type), "%s",
		    t[i].type);
		memcpy(ts + 1, t[i].params, strlen(t[i].params));
		off += ts->next;
	}
	if (ioctl(cfd, DM_TABLE_LOAD, buf) == 0)
		rc = 0;
	else
		warn("dmcrypt: DM_TABLE_LOAD %s", name);
	explicit_bzero(buf, total);			/* a key's copy */
	free(buf);
	return (rc);
}

/*
 * A mapping of n targets up: dc named (dmcrypt_name, prefix), made,
 * its table loaded and live, its node at node_path.  0; or -1 said,
 * nothing of it left, dc->name "".
 */
static int
dm_up(struct dmcrypt *dc, const char *prefix, const char *node_path,
    const struct dm_tgt *t, size_t n, int ro)
{
	int	cfd;

	if (dmcrypt_name(dc, prefix) != 0 || (cfd = dmcrypt_control()) < 0) {
		dc->name[0] = '\0';
		return (-1);
	}
	if (dm_create(cfd, dc->name, &dc->dev) != 0) {
		dc->name[0] = '\0';
		return (-1);
	}
	if (dm_table(cfd, dc->name, t, n, ro) != 0 ||
	    dm_resume(cfd, dc->name) != 0)
		goto fail;
	(void)unlink(node_path);		/* a stale node, if any */
	if (mknod(node_path, S_IFBLK | 0600, dc->dev) != 0) {
		warn("dmcrypt: mknod %s", node_path);
		goto fail;
	}
	(void)snprintf(dc->node, sizeof(dc->node), "%s", node_path);
	return (0);
fail:
	/* Nothing has opened the device yet; an immediate remove is safe. */
	(void)dm_remove(cfd, dc->name, 0);
	dc->name[0] = '\0';
	return (-1);
}

/*
 * name's table swapped for t[0..n) while what sits on it runs: loaded
 * inactive, then the device suspended with no filesystem freeze (every
 * sector it had maps as before, so the suspend only drains what is in
 * flight) and resumed on the new table.  Nothing between the two ioctls:
 * a write to a file on the device would wait on it.  The kernel refusing
 * the new table at the resume resumes on the old: so the device's size
 * after says which it took.  0; or -1 said: not suspended, the inactive
 * table cleared, so no later resume takes it; resumed on the old table;
 * not resumed at all (twice tried), every writer on it waiting; or
 * resumed, its size after not read.
 */
static int
dm_swap(const struct dmcrypt *dc, const struct dm_tgt *t, size_t n)
{
	struct dm_ioctl	di;
	char		dir[sizeof("/sys/dev/block/4294967295:4294967295")];
	uint64_t	want = 0, got;
	size_t		i;
	int		cfd;

	for (i = 0; i < n; i++)
		want += t[i].len;
	if ((cfd = dmcrypt_control()) < 0 ||
	    dm_table(cfd, dc->name, t, n, 0) != 0)
		return (-1);
	if (dm_suspend_flags(cfd, dc->name, DM_SUSPEND_FLAG |
	    DM_SKIP_LOCKFS_FLAG) != 0) {
		memset(&di, 0, sizeof(di));
		dm_hdr(&di, (uint32_t)sizeof(di), DM_SECURE_DATA_FLAG,
		    dc->name);
		(void)ioctl(cfd, DM_TABLE_CLEAR, &di);
		return (-1);
	}
	if (dm_resume(cfd, dc->name) != 0 && dm_resume(cfd, dc->name) != 0) {
		warnx("dmcrypt: %s left suspended: power off", dc->name);
		return (-1);
	}
	(void)snprintf(dir, sizeof(dir), "/sys/dev/block/%u:%u",
	    major(dc->dev), minor(dc->dev));
	if ((got = sys_num(dir, "size", UINT64_MAX)) == UINT64_MAX) {
		warnx("dmcrypt: %s: its size not read, so not known which "
		    "table it took", dc->name);
		return (-1);
	}
	if (got != want) {
		warnx("dmcrypt: %s: the new table not taken", dc->name);
		return (-1);
	}
	return (0);
}

/*
 * A crypt target of sectors of loopdev from dev_off up into t, its params
 * (the key in them, the caller wipes) in params (DMCRYPT_CRYPT_PARAMS).
 * 0, or -1.
 */
#define DMCRYPT_CRYPT_PARAMS	(DMCRYPT_TABLE_FIXED + 2 * DMCRYPT_KEY_MAX + 1)
static int
crypt_target(struct dm_tgt *t, char params[DMCRYPT_CRYPT_PARAMS],
    uint64_t sectors, uint64_t dev_off, const char *loopdev,
    const uint8_t *key, size_t keylen, int discard)
{
	char	keyhex[2 * DMCRYPT_KEY_MAX + 1];
	size_t	i, plen;

	if (key == NULL || keylen == 0 || keylen > DMCRYPT_KEY_MAX)
		return (-1);
	for (i = 0; i < keylen; i++)
		(void)snprintf(keyhex + 2 * i, 3, "%02x", key[i]);
	keyhex[2 * keylen] = '\0';
	/*
	 * crypt target: <cipher> <key> <iv_offset> <device> <start_sector>
	 * <opt_count> <opt...>.  iv_offset is 0 (LUKS numbers the IV from the
	 * data start); the device start sector is dev_off, past the LUKS2 header
	 * for a LUKS image (0 for a plain whole-device image).  The first
	 * optional arg pins the encryption sector to 4096 to match cryptsetup's
	 * LUKS2 default -- without it the aes-xts tweak is numbered per 512
	 * bytes and the mapping decrypts a cryptsetup-written image to garbage.
	 * allow_discards: the caller's (dmcrypt_open_trim).
	 */
	plen = (size_t)snprintf(params, DMCRYPT_CRYPT_PARAMS,
	    "aes-xts-plain64 %s 0 %s %llu %d sector_size:%d%s", keyhex, loopdev,
	    (unsigned long long)dev_off, discard ? 2 : 1, DMCRYPT_ENC_SECTOR,
	    discard ? " allow_discards" : "");
	explicit_bzero(keyhex, sizeof(keyhex));
	if (plen >= DMCRYPT_CRYPT_PARAMS) {
		explicit_bzero(params, DMCRYPT_CRYPT_PARAMS);
		return (-1);
	}
	t->start = 0;
	t->len = sectors;
	t->type = "crypt";
	t->params = params;
	return (0);
}

/* The crypt mapping of sectors of loopdev from dev_off up (dm_up). */
static int
crypt_up(struct dmcrypt *dc, const char *prefix, const char *node_path,
    uint64_t sectors, uint64_t dev_off, const char *loopdev,
    const uint8_t *key, size_t keylen, int ro, int discard)
{
	char		params[DMCRYPT_CRYPT_PARAMS];
	struct dm_tgt	t;
	int		rc = -1;

	if (crypt_target(&t, params, sectors, dev_off, loopdev, key, keylen,
	    discard) == 0)
		rc = dm_up(dc, prefix, node_path, &t, 1, ro);
	explicit_bzero(params, sizeof(params));		/* held the key */
	return (rc);
}

/*
 * DM_DEV_SUSPEND: flags 0 resumes (a device not suspended is left be,
 * and that is 0); DM_SUSPEND_FLAG suspends, and without
 * DM_SKIP_LOCKFS_FLAG it freezes the filesystem on the device first.
 */
static int
dm_suspend_flags(int cfd, const char *name, uint32_t flags)
{
	struct dm_ioctl	di;

	memset(&di, 0, sizeof(di));
	dm_hdr(&di, (uint32_t)sizeof(di), flags, name);
	if (ioctl(cfd, DM_DEV_SUSPEND, &di) != 0) {
		warn("dmcrypt: DM_DEV_SUSPEND(%s) %s", flags != 0 ? "suspend" :
		    "resume", name);
		return (-1);
	}
	return (0);
}

static int
dm_resume(int cfd, const char *name)
{
	return (dm_suspend_flags(cfd, name, 0));
}

static int
dm_remove(int cfd, const char *name, uint32_t extra_flags)
{
	struct dm_ioctl	di;

	memset(&di, 0, sizeof(di));
	dm_hdr(&di, (uint32_t)sizeof(di), DM_SECURE_DATA_FLAG | extra_flags,
	    name);
	if (ioctl(cfd, DM_DEV_REMOVE, &di) != 0) {
		warn("dmcrypt: DM_DEV_REMOVE %s", name);
		return (-1);
	}
	return (0);
}

/*
 * Open image (already opened as ifd, once) and, for a LUKS image (luks),
 * validate its magic, and its size against the data offset -- all off the
 * SAME fd, so a swapped path cannot make the magic check validate one file
 * while dm-crypt
 * maps another.  A regular file is sized by st_size; a block device (*blkdev
 * set to its st_rdev, else 0) by BLKGETSIZE64.  Returns the data-area length
 * in sectors, or 0 on error.
 */
static uint64_t
image_probe(int ifd, uint64_t data_offset, int luks, dev_t *blkdev)
{
	struct stat	st;
	uint64_t	sectors, bytes;

	*blkdev = 0;
	if (fstat(ifd, &st) != 0) {
		warn("dmcrypt: fstat image");
		return (0);
	}
	if (S_ISREG(st.st_mode))
		bytes = (uint64_t)st.st_size;
	else if (S_ISBLK(st.st_mode)) {
		if (ioctl(ifd, BLKGETSIZE64, &bytes) != 0) {
			warn("dmcrypt: BLKGETSIZE64");
			return (0);
		}
		*blkdev = st.st_rdev;
	} else {
		warnx("dmcrypt: image is not a regular file or block device");
		return (0);
	}
	sectors = bytes / DMCRYPT_SECTOR;
	if (data_offset >= sectors) {
		warnx("dmcrypt: image smaller than its data offset");
		return (0);
	}
	if (luks) {
		unsigned char	hdr[sizeof(luks_magic)];

		if (pread(ifd, hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr) ||
		    memcmp(hdr, luks_magic, sizeof(hdr)) != 0) {
			warnx("dmcrypt: image is not a LUKS image");
			return (0);
		}
	}
	sectors -= data_offset;				/* map only the data */
	/*
	 * The dm target length must be a whole number of 4096-byte encryption
	 * sectors (DMCRYPT_ENC_SECTOR), or DM_TABLE_LOAD rejects it.  Round the
	 * mapped area down; images are sized in MiB, so nothing is lost in
	 * practice, and both the plain (offset 0) and LUKS (offset 32768) paths
	 * stay aligned since data_offset is itself a multiple of the ratio.
	 */
	sectors -= sectors % DMCRYPT_SECTOR_RATIO;
	if (sectors == 0) {
		warnx("dmcrypt: image data area smaller than one 4096-byte sector");
		return (0);
	}
	return (sectors);
}

/*
 * The one-writer lock, taken for a bounded time: a block device is also
 * locked by udev, shared and for as long as it handles an event on it
 * (the kernel sends one on every close of a device written through, and
 * on each map), and udev's convention is that it backs off from an
 * exclusive holder and an exclusive taker rides out its hold; and a
 * file's lock from a mapping just closed lingers while the loop's
 * deferred fput of the backing file runs (dmcrypt_close), so a world
 * destroyed and made again at once finds it held a moment.  A real
 * second mapping holds its lock for the mapping's life and still fails
 * after the wait.
 */
#define DMCRYPT_LOCK_TRIES	100		/* 10ms each: one second */

static int
image_lock(int fd)
{
	const struct timespec	 step = { 0, 10 * 1000 * 1000 };
	int			 i;

	for (i = 0; ; i++) {
		if (flock(fd, LOCK_EX | LOCK_NB) == 0)
			return (0);
		if (errno != EWOULDBLOCK || i + 1 >= DMCRYPT_LOCK_TRIES)
			return (-1);
		(void)nanosleep(&step, NULL);
	}
}

static int
crypt_open(int ifd, const uint8_t *key, size_t keylen,
    uint64_t data_offset, const char *node_path, const char *prefix,
    int discard, struct dmcrypt *dc)
{
	char		loopdev[DMCRYPT_DEVPATH_MAX];
	uint64_t	sectors;
	dev_t		blkdev;
	int		fl, ro;

	memset(dc, 0, sizeof(*dc));
	dc->img_fd = -1;
	dc->loop_fd = -1;
	dc->loop_nr = -1;

	if (strlen(node_path) >= sizeof(dc->node)) {
		warnx("dmcrypt: node path too long");
		(void)close(ifd);
		return (-1);
	}
	/*
	 * One writer per image.  Take an exclusive flock on the caller's
	 * validated fd and hold it (dc->img_fd) for the mapping's whole life:
	 * a second dmcrypt_open of the same backing inode fails here rather
	 * than standing up a second loop+crypt over the same bytes.  The fd is
	 * also the loop's backing; we keep it open past dmcrypt_loop_attach
	 * so the flock lives -- the loop's own ref is separate.
	 */
	/* An fd opened read-only maps read-only: the loop and the table. */
	if ((fl = fcntl(ifd, F_GETFL)) < 0) {
		warn("dmcrypt: F_GETFL image");
		(void)close(ifd);
		return (-1);
	}
	ro = (fl & O_ACCMODE) == O_RDONLY;
	if (image_lock(ifd) != 0) {
		warn("dmcrypt: image is already mapped (flock)");
		(void)close(ifd);
		return (-1);
	}
	sectors = image_probe(ifd, data_offset,
	    data_offset == DMCRYPT_LUKS2_OFFSET_SECTORS, &blkdev);
	if (sectors == 0 || (discard && blkdev == 0)) {
		(void)close(ifd);
		return (-1);
	}
	if (blkdev != 0) {
		/* A block device is mapped directly: no loop. */
		(void)snprintf(loopdev, sizeof(loopdev), "%u:%u",
		    major(blkdev), minor(blkdev));
	} else {
		if (dmcrypt_loop_attach(ifd, ro, &dc->loop_nr,
		    &dc->loop_fd) != 0) {
			(void)close(ifd);
			return (-1);
		}
		(void)snprintf(loopdev, sizeof(loopdev), "/dev/loop%d",
		    dc->loop_nr);
	}
	dc->img_fd = ifd;			/* keep open: holds the flock */
	if (crypt_up(dc, prefix, node_path, sectors, data_offset, loopdev,
	    key, keylen, ro, discard) == 0)
		return (0);
	if (dc->loop_fd >= 0) {
		(void)ioctl(dc->loop_fd, LOOP_CLR_FD, 0);
		(void)close(dc->loop_fd);
	}
	if (dc->img_fd >= 0)		/* drops the flock */
		(void)close(dc->img_fd);
	memset(dc, 0, sizeof(*dc));
	dc->img_fd = -1;
	dc->loop_fd = -1;
	dc->loop_nr = -1;
	return (-1);
}

int
dmcrypt_open(int ifd, const uint8_t *key, size_t keylen,
    uint64_t data_offset, const char *node_path, const char *prefix,
    struct dmcrypt *dc)
{
	return (crypt_open(ifd, key, keylen, data_offset, node_path, prefix,
	    0, dc));
}

int
dmcrypt_open_trim(int ifd, const uint8_t *key, size_t keylen,
    const char *node_path, const char *prefix, struct dmcrypt *dc)
{
	return (crypt_open(ifd, key, keylen, 0, node_path, prefix, 1, dc));
}

/* A join's params, one segment each: "major:minor offset". */
#define JOIN_PARAM_LEN	(DMCRYPT_DEVPATH_MAX + 24)

/*
 * The join of seg[0..n) as targets into t, their params in params: each
 * segment a block device, its one-writer lock taken on the caller's fd
 * (held while the caller holds it, as dmcrypt_open's; taken again on the
 * same fd it is held already), sized and its magic checked off that fd.
 * Its sectors, or 0 said.
 */
static uint64_t
join_table(const struct dmcrypt_seg *seg, size_t n,
    char params[][JOIN_PARAM_LEN], struct dm_tgt *t)
{
	uint64_t	at = 0, len;
	dev_t		blkdev;
	size_t		i;

	if (n == 0 || n > DMCRYPT_JOIN_MAX) {
		warnx("dmcrypt: a join of %zu", n);
		return (0);
	}
	for (i = 0; i < n; i++) {
		if (image_lock(seg[i].fd) != 0) {
			warn("dmcrypt: join: segment %zu is mapped (flock)", i);
			return (0);
		}
		if ((len = image_probe(seg[i].fd, seg[i].off, seg[i].luks,
		    &blkdev)) == 0)
			return (0);
		if (blkdev == 0) {
			warnx("dmcrypt: join: segment %zu: not a block device",
			    i);
			return (0);
		}
		/* A length given is the device's own: no sector moves. */
		if (seg[i].len != 0 && seg[i].len != len) {
			warnx("dmcrypt: join: segment %zu: %llu sectors, the "
			    "device has %llu", i,
			    (unsigned long long)seg[i].len,
			    (unsigned long long)len);
			return (0);
		}
		(void)snprintf(params[i], JOIN_PARAM_LEN, "%u:%u %llu",
		    major(blkdev), minor(blkdev),
		    (unsigned long long)seg[i].off);
		t[i].start = at;
		t[i].len = len;
		t[i].type = "linear";
		t[i].params = params[i];
		at += len;
	}
	return (at);
}

int
dmcrypt_join(const struct dmcrypt_seg *seg, size_t n, const char *node_path,
    const char *prefix, struct dmcrypt *dc)
{
	char		params[DMCRYPT_JOIN_MAX][JOIN_PARAM_LEN];
	struct dm_tgt	t[DMCRYPT_JOIN_MAX];

	memset(dc, 0, sizeof(*dc));
	dc->img_fd = -1;
	dc->loop_fd = -1;
	dc->loop_nr = -1;
	if (strlen(node_path) >= sizeof(dc->node)) {
		warnx("dmcrypt: join: its node too long");
		return (-1);
	}
	if (join_table(seg, n, params, t) == 0)
		return (-1);
	return (dm_up(dc, prefix, node_path, t, n, 0));
}

int
dmcrypt_join_grow(struct dmcrypt *dc, const struct dmcrypt_seg *seg,
    size_t n)
{
	char		params[DMCRYPT_JOIN_MAX][JOIN_PARAM_LEN];
	struct dm_tgt	t[DMCRYPT_JOIN_MAX];

	if (join_table(seg, n, params, t) == 0)
		return (-1);
	return (dm_swap(dc, t, n));
}

int
dmcrypt_grow(struct dmcrypt *dc, dev_t under, uint64_t sectors,
    const uint8_t *key, size_t keylen)
{
	char		params[DMCRYPT_CRYPT_PARAMS];
	char		dev[DMCRYPT_DEVPATH_MAX];
	struct dm_tgt	t;
	int		rc = -1;

	(void)snprintf(dev, sizeof(dev), "%u:%u", major(under), minor(under));
	if (crypt_target(&t, params, sectors - sectors % DMCRYPT_SECTOR_RATIO,
	    0, dev, key, keylen, 1) == 0)
		rc = dm_swap(dc, &t, 1);
	explicit_bzero(params, sizeof(params));		/* held the key */
	return (rc);
}

int
dmcrypt_close(struct dmcrypt *dc)
{
	int	cfd, rc = 0;

	if (dc->node[0] != '\0') {
		if (unlink(dc->node) != 0 && errno != ENOENT) {
			warn("dmcrypt: unlink %s", dc->node);
			rc = -1;
		}
		dc->node[0] = '\0';
	}
	if (dc->name[0] != '\0') {
		if ((cfd = dmcrypt_control()) < 0) {
			rc = -1;
		} else {
			/*
			 * DM_DEFERRED_REMOVE_FLAG: if the mapping is still open
			 * (a container still tearing down its mount, a lingering
			 * opener), the kernel removes it the instant the last
			 * reference drops -- it CANNOT be stranded live for a
			 * later decoy/rescue boot to read.  With no opener it
			 * removes immediately, exactly as before.
			 */
			if (dm_remove(cfd, dc->name, DM_DEFERRED_REMOVE) != 0)
				rc = -1;
		}
		dc->name[0] = '\0';
	}
	if (dc->loop_fd >= 0) {
		if (ioctl(dc->loop_fd, LOOP_CLR_FD, 0) != 0 && errno != ENXIO)
			rc = -1;		/* AUTOCLEAR may have won the race */
		(void)close(dc->loop_fd);
		dc->loop_fd = -1;
		dc->loop_nr = -1;
	}
	/*
	 * The loop above took its own reference to the SAME open file
	 * description (LOOP_CONFIGURE fget's it), so the one-writer flock is not
	 * fully released until BOTH that ref (LOOP_CLR_FD, above) and img_fd are
	 * closed -- and the loop's fput can be deferred, so the flock may linger
	 * a moment past this close.  Order is right (loop first, then img_fd);
	 * image_lock rides the moment out for the next mapping of the inode.
	 */
	if (dc->img_fd >= 0) {
		(void)close(dc->img_fd);
		dc->img_fd = -1;
	}
	return (rc);
}

static int
dmcrypt_suspend_flags(const char *name, uint32_t flags)
{
	int	cfd;

	if (name[0] == '\0') {
		warnx("dmcrypt: no mapping to %s", flags != 0 ? "suspend" :
		    "resume");
		return (-1);
	}
	if ((cfd = dmcrypt_control()) < 0)
		return (-1);
	return (dm_suspend_flags(cfd, name, flags));
}

int
dmcrypt_suspend(const char *name)
{
	return (dmcrypt_suspend_flags(name, DM_SUSPEND_FLAG));
}

int
dmcrypt_resume(const char *name)
{
	return (dmcrypt_suspend_flags(name, 0));
}

#define DMCRYPT_XFS_SYS	"/sys/fs/xfs/"

int
dmcrypt_mounted(const char *node)
{
	struct stat	st;
	char		disk[NAME_MAX + 1];
	char		fs[sizeof(DMCRYPT_XFS_SYS) + NAME_MAX + 1];

	if (node[0] == '\0' || stat(node, &st) != 0 || !S_ISBLK(st.st_mode))
		return (-1);
	/*
	 * Nothing is opened: an O_EXCL open of the node, held even for a
	 * moment, fails the session's mount of it EBUSY.  XFS names each
	 * superblock it has in sysfs, /sys/fs/xfs/<disk>, from the mount's
	 * start to its last umount, in any mount namespace.
	 */
	if (sys_block_name(major(st.st_rdev), minor(st.st_rdev), disk,
	    sizeof(disk)) != 0)
		return (-1);
	(void)snprintf(fs, sizeof(fs), DMCRYPT_XFS_SYS "%s", disk);
	if (access(fs, F_OK) == 0)
		return (1);
	return (errno == ENOENT ? 0 : -1);
}

int
dmcrypt_suspended(const char *name)
{
	struct dm_ioctl	di;
	int		cfd, rc;

	if (name[0] == '\0' || (cfd = dmcrypt_control()) < 0)
		return (-1);
	memset(&di, 0, sizeof(di));
	dm_hdr(&di, (uint32_t)sizeof(di), 0, name);
	rc = ioctl(cfd, DM_DEV_STATUS, &di) != 0 ? -1 :
	    (di.flags & DM_SUSPEND_FLAG) != 0;
	return (rc);
}

int
dmcrypt_key_read(const char *name, uint8_t *key, size_t len)
{
	unsigned char		 buf[16384];
	struct dm_ioctl		*di = (struct dm_ioctl *)buf;
	struct dm_target_spec	*ts;
	const char		*p, *hex;
	size_t			 i;
	int			 cfd, rc = -1;

	if (name[0] == '\0' || len == 0 || (cfd = dmcrypt_control()) < 0)
		return (-1);
	memset(buf, 0, sizeof(buf));
	/*
	 * Locked, and left so: an munlock would unlock the stack of a caller
	 * under mlockall (ttd), which MCL_FUTURE does not lock again.
	 */
	(void)mlock(buf, sizeof(buf));
	/* The table, its key shown (no keyring), scrubbed by the kernel. */
	dm_hdr(di, (uint32_t)sizeof(buf), DM_STATUS_TABLE_FLAG |
	    DM_SECURE_DATA_FLAG, name);
	if (ioctl(cfd, DM_TABLE_STATUS, buf) != 0 || di->target_count != 1 ||
	    di->data_start + sizeof(*ts) >= sizeof(buf))
		goto out;
	ts = (struct dm_target_spec *)(buf + di->data_start);
	p = (const char *)(ts + 1);
	/* <cipher> <key hex> ...: the key len bytes, all of them. */
	if (strncmp(ts->target_type, "crypt", sizeof(ts->target_type)) != 0 ||
	    memchr(p, '\0', sizeof(buf) - di->data_start - sizeof(*ts)) ==
	    NULL || (hex = strchr(p, ' ')) == NULL ||
	    strspn(++hex, dmcrypt_hex) != 2 * len || (hex[2 * len] !=
	    ' ' && hex[2 * len] != '\0'))
		goto out;
	for (i = 0; i < len; i++)
		key[i] = (uint8_t)((strchr(dmcrypt_hex, hex[2 * i]) -
		    dmcrypt_hex) << 4 | (strchr(dmcrypt_hex, hex[2 * i + 1]) -
		    dmcrypt_hex));
	rc = 0;
out:
	explicit_bzero(buf, sizeof(buf));
	if (rc != 0)
		explicit_bzero(key, len);
	return (rc);
}

/* 1: name's removal waits on its last opener already. */
static int
dm_removing(int cfd, const char *name)
{
	struct dm_ioctl	di;

	memset(&di, 0, sizeof(di));
	dm_hdr(&di, (uint32_t)sizeof(di), 0, name);
	return (ioctl(cfd, DM_DEV_STATUS, &di) == 0 &&
	    (di.flags & DM_DEFERRED_REMOVE) != 0);
}

int
dmcrypt_reap(const char *prefix, int (*keep)(const char *, void *),
    void *arg)
{
	struct dirent	*de;
	DIR		*d;
	const char	*tag;
	char		 p[300], name[DM_NAME_LEN];
	ssize_t		 n;
	int		 fd, cfd;

	if ((tag = dmcrypt_tag()) == NULL)
		return (-1);
	if ((cfd = dmcrypt_control()) < 0)
		return (-1);
	if ((d = opendir("/sys/block")) == NULL) {
		warn("dmcrypt: reap %s", prefix);
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		(void)snprintf(p, sizeof(p), "/sys/block/%s/dm/name",
		    de->d_name);
		if (strncmp(de->d_name, "dm-", 3) != 0 ||
		    (fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		n = read(fd, name, sizeof(name) - 1);
		(void)close(fd);
		if (n > 0 && (name[n - 1] = '\0', strncmp(name, prefix, 4)) ==
		    0 && strncmp(name + 4, tag, DMCRYPT_TAG_LEN) == 0 &&
		    (keep == NULL || !keep(name, arg)) &&
		    !dm_removing(cfd, name) &&
		    dm_remove(cfd, name, DM_DEFERRED_REMOVE) == 0)
			warnx("dmcrypt: %s, left mapped, removed", name);
	}
	(void)closedir(d);
	return (0);
}
