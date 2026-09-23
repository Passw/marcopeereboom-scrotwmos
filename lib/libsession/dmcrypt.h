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
 * encryption for a session image on the FDE swmdata (rule:
 * "no user space shit, ioctl only").  Set up with bare loop + device-mapper
 * ioctls, so the swm-wl-only dom0 gains NO userland dependency (no cryptsetup,
 * no libcryptsetup, no libdevmapper).  Cipher is aes-xts-plain64 with the
 * caller's raw key (keys_data_key -> 64 bytes = 512-bit XTS).
 */
struct dmcrypt {
	char	name[128];	/* DM device name (DM_NAME_LEN)		*/
	int	loop_fd;	/* held open for the mapping's life; -1	*/
	int	loop_nr;	/* /dev/loop<nr>, -1 if none		*/
	dev_t	dev;		/* the dm block device			*/
	char	node[1024];	/* the block node dmcrypt_open mknod'd	*/
};

/*
 * The pinned LUKS2 data offset (cryptsetup luksFormat --offset), in 512-byte
 * sectors: 16 MiB.  The installer/rescue format each session image with this
 * fixed offset and the volume key = keys_data_key; the dom0 then opens it
 * ioctl-only, mapping the DATA area with that same volume key at this offset --
 * skipping the LUKS2 keyslot entirely, so no cryptsetup is needed in the dom0.
 * The keyslots the header still carries are the install/rescue unlock path.
 */
#define DMCRYPT_LUKS2_OFFSET_SECTORS	(16 * 1024 * 1024 / 512)	/* 32768 */

/*
 * Open `image` (a regular file, opened once with O_NOFOLLOW -- no path is
 * re-resolved, so a swap cannot make the checks and the mapping disagree) as a
 * dm-crypt device, and mknod its block node at `node_path` (the daemonless dom0
 * has no udev to create /dev/mapper/<name>).  The dm device name is generated
 * here -- random and opaque (dc->name), never caller-supplied -- so it cannot
 * collide and `dmsetup ls` leaks nothing about which world is mounted.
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
 *   - The MONITOR must own this: a mapping is host-global kernel state that
 *     outlives the session's namespaced children, so dmcrypt_close MUST run in
 *     a process that outlives the session (the privsep monitor, unconditionally
 *     on session exit) -- otherwise a crashed world strands a LIVE decrypted
 *     mapping a later decoy/rescue boot could read.  Do NOT call this from the
 *     container grandchild.
 *   - `key` is the caller's; wipe it (explicit_bzero) at last use.
 *   - `image` and `node_path` must live in root-only directories.
 */
int	dmcrypt_open(const char *image, const uint8_t *key, size_t keylen,
	    uint64_t data_offset, const char *node_path, struct dmcrypt *dc);

/*
 * Tear a mapping down: remove the dm device, detach + close the loop, unlink
 * the node.  Idempotent-ish (skips fields already cleared).  Returns 0 if
 * everything came down, -1 if any step failed (the rest are still attempted).
 */
int	dmcrypt_close(struct dmcrypt *dc);

#endif /* LIBSESSION_DMCRYPT_H */
