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

#ifndef LIBSESSION_DMCRYPT_H
#define LIBSESSION_DMCRYPT_H

#include <sys/types.h>		/* dev_t */
#include <stddef.h>
#include <stdint.h>

/*
 * A live plain-dm-crypt mapping over a loop-backed image file -- the layer-2
 * encryption for a session image on the FDE swmdata.  Set up with bare loop +
 * device-mapper ioctls, so the swm-wl-only dom0 gains NO userland dependency
 * (no cryptsetup, no libcryptsetup, no libdevmapper).  Cipher is
 * aes-xts-plain64 with the caller's raw key (keys_data_key -> 64 bytes =
 * 512-bit XTS).
 */
#define DMCRYPT_NAME_MAX	128	/* DM_NAME_LEN */
#define DMCRYPT_NODE_MAX	1024
struct dmcrypt {
	char	name[DMCRYPT_NAME_MAX];	/* DM device name		*/
	int	img_fd;		/* the backing image, held for the	*/
				/* one-writer LOCK_EX flock's life; -1	*/
	int	loop_fd;	/* held open for the mapping's life; -1	*/
	int	loop_nr;	/* /dev/loop<nr>, -1 if none		*/
	dev_t	dev;		/* the dm block device			*/
	char	node[DMCRYPT_NODE_MAX];	/* the block node dmcrypt_open mknod'd	*/
};

/*
 * The pinned LUKS2 data offset (cryptsetup luksFormat --offset), in 512-byte
 * sectors: 16 MiB.  The installer/rescue format each session image with this
 * fixed offset and the volume key = keys_data_key; the dom0 then opens it
 * ioctl-only, mapping the DATA area with that same volume key at this offset --
 * skipping the LUKS2 keyslot entirely, so no cryptsetup is needed in the dom0.
 * Keyslot 0 carries a random passphrase the installer threw away: it opens
 * nothing after install, and no one unlocks by it.
 */
#define DMCRYPT_LUKS2_OFFSET_SECTORS	(16 * 1024 * 1024 / 512)	/* 32768 */

/*
 * Map the already-open image `ifd` as a dm-crypt device, and mknod its block
 * node at `node_path` (the daemonless dom0 has no udev to create
 * /dev/mapper/<name>).  `ifd` is the caller's O_RDWR (or O_RDONLY, below)
 * descriptor for the backing file: passing the fd (not a path) is what makes
 * this TOCTOU-proof -- the very inode the monitor validated (S_ISREG,
 * root-owned, no-symlink openat2) is the one mapped; nothing re-resolves a
 * path a swap could redirect.  dmcrypt_open
 * TAKES OWNERSHIP of ifd on both success and failure: on success it is stored
 * in dc->img_fd and closed by dmcrypt_close; on failure it is closed before
 * return.  The dm device name is generated here -- random and opaque
 * (dc->name), never caller-supplied -- so it cannot collide and `dmsetup ls`
 * leaks nothing about which world is mounted.
 *
 * A LOCK_EX|LOCK_NB flock is taken on ifd and held (via dc->img_fd) for the
 * mapping's whole life: this is the one-writer-per-image guard.  A second
 * dmcrypt_open of the same backing inode -- two sessions naming one image --
 * fails here instead of standing up a second loop+crypt over the same bytes and
 * corrupting them.
 *
 * An `ifd` opened O_RDONLY maps read-only: the loop with LO_FLAGS_READ_ONLY,
 * the table loaded with DM_READONLY_FLAG, so no write reaches the file (a
 * home's point).
 *
 * `key` is `keylen` raw bytes (64 for aes-256-xts); for a LUKS2 image it is the
 * VOLUME key.  `data_offset` is the device start sector of the plaintext data:
 * 0 maps the whole device (a plain image, e.g. tests); DMCRYPT_LUKS2_OFFSET_-
 * SECTORS maps a LUKS2 image's data area past its header (whose LUKS magic is
 * checked).  The key is hex-formatted into the DM table only transiently and
 * wiped, and the load/remove ioctls set DM_SECURE_DATA_FLAG so the kernel
 * scrubs its own copy.  Fills *dc.  Returns 0, or -1 with everything it set up
 * already torn back down.
 *
 * CALLER CONTRACTS (root only: CAP_SYS_ADMIN + /dev/loop-control +
 * /dev/mapper/control):
 *   - `ifd` must already be validated: a regular file (S_ISREG), root-owned,
 *     opened with no symlink in its resolution (openat2 RESOLVE_NO_SYMLINKS);
 *     or a block device (S_ISBLK, the layer-1 swmdata partition), which is
 *     mapped directly with no loop.  dmcrypt_open re-fstats it for size but
 *     trusts the caller's policy checks.
 *   - The MONITOR must own this: a mapping is host-global kernel state that
 *     outlives the session's namespaced children, so dmcrypt_close MUST run in
 *     a process that outlives the session (the privsep monitor, unconditionally
 *     on session exit) -- otherwise a crashed world strands a LIVE decrypted
 *     mapping a later decoy/rescue boot could read.  Do NOT call this from the
 *     container grandchild.
 *   - `key` is the caller's; wipe it (explicit_bzero) at last use.
 *   - `node_path` must live in a root-only directory.
 */
int	dmcrypt_open(int ifd, const uint8_t *key, size_t keylen,
	    uint64_t data_offset, const char *node_path, const char *prefix,
	    struct dmcrypt *dc);
/*
 * dmcrypt_open at offset 0 of a block device, its table with
 * allow_discards: the discards of what sits on it reach the disk (TRIM).
 * swmdata's alone: the holder of the disk then
 * sees which blocks are free, not what wrote them.
 */
int	dmcrypt_open_trim(int ifd, const uint8_t *key, size_t keylen,
	    const char *node_path, const char *prefix, struct dmcrypt *dc);
/*
 * prefix: the name's 4 bytes before its tag and hex, NULL the monitor's
 * "swm-".  swmtool open's, in rescue, the monitor reaps as rescue ends:
 * every mapping named so with this process tree's tag removed, deferred,
 * said, but one keep (non-NULL) answers 1 for, given its name and arg.
 * Another tree's (another monitor's, a test's on the same box) is never
 * touched.  0, or -1 said.
 */
#define DMCRYPT_OPEN_PREFIX	"swo-"
/*
 * A point F11 mounted in its session, or a look's (lib/libtt): the
 * monitor's to remove, a killed child's too.
 */
#define DMCRYPT_POINT_PREFIX	"swp-"
/*
 * A linear join of block devices, in order, each seg[i].fd's data from
 * sector off on, len sectors (0: to its end, in whole 4096-byte sectors),
 * its LUKS magic at byte 0 checked when luks: swmdata over more than one
 * disk.  A crypt mapping then opens the join's node
 * at offset 0 (dmcrypt_open), so its IV sectors run on across the disks.
 * The caller keeps the fds, each one-writer locked (as dmcrypt_open's)
 * while it holds it; a length given must be the device's own, so no
 * sector moves.  Named, prefixed and noded as dmcrypt_open's;
 * dmcrypt_close removes it.  0, or -1 said with nothing left set up.
 */
#define DMCRYPT_JOIN_MAX	8
struct dmcrypt_seg {
	int		fd;
	uint64_t	off, len;
	int		luks;
};
int	dmcrypt_join(const struct dmcrypt_seg *seg, size_t n,
	    const char *node_path, const char *prefix, struct dmcrypt *dc);
/*
 * A disk added to a live join and the crypt on it:
 * dmcrypt_join_grow swaps the join dc's table
 * for seg[0..n) as dmcrypt_join builds it; dmcrypt_grow then the crypt
 * dc's for one of sectors over under (the join) under key (its own,
 * keylen bytes: the caller read it, dmcrypt_key_read, and wipes it),
 * discards passed; each swap checked by the device's size after it.
 * Every sector each had maps as before: each is suspended with no
 * filesystem freeze, a moment, and resumed.  The caller does nothing on
 * the devices between.  0, or -1 said: as it was, or (said so) left
 * suspended.
 */
int	dmcrypt_join_grow(struct dmcrypt *dc, const struct dmcrypt_seg *seg,
	    size_t n);
int	dmcrypt_grow(struct dmcrypt *dc, dev_t under, uint64_t sectors,
	    const uint8_t *key, size_t keylen);
/*
 * The process tree's tag, DMCRYPT_TAG_LEN hex digits in every name it
 * maps, the one its reap takes: from SWM_DM_TAG when it holds one (the
 * monitor gives rescue its own, for swmtool open), else random, made at
 * the first call and kept, so a child forked after has it.  NULL said.
 */
#define DMCRYPT_TAG_LEN		8
const char	*dmcrypt_tag(void);
int	dmcrypt_reap(const char *prefix, int (*keep)(const char *, void *),
	    void *arg);

/*
 * Suspend the mapping named `name` (dc->name) with lockfs: the filesystem
 * on it is frozen, in every mount namespace, and its writes wait until the
 * resume.  The call returns once the freeze has written everything back.
 * Resume a device not suspended and it is left be: 0.  By name, not the
 * handle, so a process that forked off the handle's owner (or the owner
 * after that process died) resumes it.  0, or -1 said.
 */
int	dmcrypt_suspend(const char *name);
/*
 * The device-mapper control this process uses, open (opened now if it
 * is not): a child that must reach dm with no path walked keeps it.
 * The fd, or -1 said.
 */
int	dmcrypt_control_fd(void);
int	dmcrypt_resume(const char *name);
/*
 * Attach the open file `ifd` to a free loop device, read-only if `ro`, with
 * LO_FLAGS_AUTOCLEAR: the loop goes at its last close.  The caller keeps
 * ifd.  A loop another process takes between LOOP_CTL_GET_FREE and
 * LOOP_CONFIGURE (EBUSY) is passed for the next free one.  Fills *nr
 * (/dev/loop<nr>) and *fd, the loop's O_RDWR descriptor.  0, or -1 said.
 */
int	dmcrypt_loop_attach(int ifd, int ro, int *nr, int *fd);
/*
 * The mapping's node carries a mounted XFS (in any mount namespace, by
 * /sys/fs/xfs/<disk>; the node is not opened): 1; not: 0; -1.
 */
int	dmcrypt_mounted(const char *node);
/* The mapping still suspended: 1; resumed: 0; no such mapping: -1. */
int	dmcrypt_suspended(const char *name);
/*
 * The key of name, a crypt mapping whose key is in its table (one
 * dmcrypt_open or cryptsetup --disable-keyring made), len bytes, into
 * key: its live root's, the one place byol keeps it while it runs.
 * The ioctl's buffer wiped, key too on a failure; the caller wipes it
 * at last use.  0, or -1.
 */
int	dmcrypt_key_read(const char *name, uint8_t *key, size_t len);

/*
 * Tear a mapping down: remove the dm device, detach + close the loop, unlink
 * the node.  Idempotent-ish (skips fields already cleared).  Returns 0 if
 * everything came down, -1 if any step failed (the rest are still attempted).
 */
int	dmcrypt_close(struct dmcrypt *dc);

#endif /* LIBSESSION_DMCRYPT_H */
