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

#ifndef LIBSESSION_SWMDATA_H
#define LIBSESSION_SWMDATA_H

#include <limits.h>		/* NAME_MAX */
#include <stddef.h>
#include <stdint.h>

#include "lib/libkeys/keys.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/dom0_fstab.h"

/*
 * swmdata, open: one crypt over a linear join of
 * its partition and the disks added to it, each found by its tag
 * (keys_member_open), never by its name; the join's fds held, each
 * one-writer locked, for its life.  The monitor's and swmtool unlock's,
 * the one way it opens.  swmdata_init readies one; swmdata_close of it
 * then, or of one any call here left, is safe.
 */
struct swmdata {
	struct dmcrypt	 join, crypt;
	int		 fd[KEYS_MEMBERS_MAX];
	int		 ndisks;	/* the join's, its partition one */
	uint64_t	 sectors;	/* the crypt mapping's */
	struct dom0_xfs	 fs;		/* XFS's own; 0 bytes not XFS */
	struct keys_member join_list;	/* its disks, count of them mapped */
};
void	swmdata_init(struct swmdata *sd);

/*
 * The disks a tag may be on, beside swmdata's partition part (a /dev
 * path): every whole disk of /sys/block but part's own and the kernel's
 * own nodes (sys_not_disk), its name into out, max at most.  The count.
 */
#define SWMDATA_SCAN_MAX	64
size_t	swmdata_disks(const char *part, char out[][NAME_MAX + 1], size_t max);

/*
 * Open swmdata: pfd its partition (O_RDWR; owned on either answer),
 * under key (the disk key, keylen bytes), the crypt's node at node and
 * the join's at node "-join", both named with prefix; the disks of /dev
 * that disks names (ndisks of them) read for tags.  The join is the
 * partition and, in order, each disk whose tag opens under key, at the
 * place its tag gives, up to the first place no disk holds; XFS's own
 * size is then read.  0; -1 not opened, said; -2 a disk missing (the
 * join short of XFS); -3 two disks in one place, or tags that disagree;
 * the words of -2 and -3 in why (whylen), said.  Nothing up on -1 to -3.
 */
int	swmdata_open(int pfd, char disks[][NAME_MAX + 1], size_t ndisks,
	    const uint8_t *key, size_t keylen, const char *node,
	    const char *prefix, struct swmdata *sd, char *why, size_t whylen);

/*
 * swmdata mounted as e says, its discards to the disks, and XFS grown to
 * the whole mapping when it is smaller (a disk added, its grow cut off).
 * 0 (mounted: a grow that fails is said), or -1 said as who, sd closed.
 */
int	swmdata_mount(const struct dom0_fstab_ent *e, struct swmdata *sd,
	    const char *who);

/*
 * Whether the whole disk name (of /sys/block) may be added to sd:
 * SWMDATA_DEV_SYSTEM, swmdata's own (its partition's disk, or added; why
 * says so);
 * SWMDATA_DEV_NEW, it may; SWMDATA_DEV_NOT, it may not, why says (not a
 * disk, swmdata full, on USB, in use (disk_state), another machine's
 * swmdata, spinning or not as swmdata's disk is, blocks over 4096 bytes,
 * no discard, smaller than a gigabyte).  The values are DISK_STATUS's
 * HELPER_DEV_* (helper.h).
 */
#define SWMDATA_DEV_SYSTEM	1
#define SWMDATA_DEV_NEW		2
#define SWMDATA_DEV_NOT		3
int	swmdata_may_add(const struct swmdata *sd, const char *name,
	    char *why, size_t whylen);

/*
 * A disk added to swmdata sd, mounted at mnt, while it runs, in three
 * steps; mnt NULL before its mount, which grows XFS; fd the
 * disk, claimed (disk_claim) by the caller and held through all three, so
 * no disk come in under its name since is taken.  swmdata_add_seal, in
 * sd's owner: its tag sealed into tag, its sectors, model and serial (the
 * disk's own words) in it; the key never leaves the owner.
 * swmdata_add_erase, the long step, in a child that holds no key: the
 * disk discarded whole (trim 0, a hot-plug disk's: tried, not
 * needed), the tag written, its partitions dropped by the kernel.  A
 * discard is no erase: an old disk's earlier data can stay readable by
 * whoever takes the disk; what swmdata writes on it is
 * encrypted.  swmdata_add_join, in the owner: the tag read back and
 * opened as sd's next place, the join and then the crypt swapped for ones
 * with the disk at the end, and XFS grown into it (the commit; the boot
 * grows it if cut off).  Each 0, or -1 said in why; swmdata_add_join 1
 * when the disk is in but XFS grows at the next start.  Any step but the
 * seal that fails wipes the tag (swmdata_add_undo, fd's), so no boot
 * takes a disk F6 says is not added.
 */
int	swmdata_add_seal(const struct swmdata *sd, int fd, const char *model,
	    const char *serial, uint8_t tag[KEYS_MEMBER_TAG_LEN], char *why,
	    size_t whylen);
int	swmdata_add_erase(int fd, const uint8_t tag[KEYS_MEMBER_TAG_LEN],
	    int trim, char *why, size_t whylen);
int	swmdata_add_join(struct swmdata *sd, const char *mnt, int fd,
	    char *why, size_t whylen);
void	swmdata_add_undo(int fd);
/* The disk name's model (else its name) and serial, as its tag holds. */
void	swmdata_add_names(const char *name,
	    char model[KEYS_MEMBER_MODEL_LEN],
	    char serial[KEYS_MEMBER_SERIAL_LEN]);
/*
 * An add's start for the disk name of diskseq seq: refused as
 * swmdata_may_add refuses it, else claimed and held (disk_claim), its
 * model into model, its tag sealed into tag.  The fd, or -1 said in why.
 */
int	swmdata_add_begin(const struct swmdata *sd, const char *name,
	    uint64_t seq, char model[KEYS_MEMBER_MODEL_LEN],
	    uint8_t tag[KEYS_MEMBER_TAG_LEN], char *why, size_t whylen);
/*
 * The disk name added to sd at once, the three steps in this process,
 * before sd is mounted (swmtool unlock, ahead of a restore's copy):
 * begun as it is now (swmdata_add_begin), discarded and tagged, and
 * joined; the mount grows XFS.  0, or -1 said in why.
 */
int	swmdata_add_now(struct swmdata *sd, const char *name, char *why,
	    size_t whylen);

/* The crypt, then the join, removed, the fds closed.  0, or -1. */
int	swmdata_close(struct swmdata *sd);

#endif /* LIBSESSION_SWMDATA_H */
