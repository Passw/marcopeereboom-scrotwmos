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

#ifndef _SESSION_MON_DISK_H_
#define _SESSION_MON_DISK_H_

/*
 * mon_disk -- F6's disks for the monitor: what each
 * whole disk of the box is to swmdata, a disk added to it for good, and
 * the hot-plug disks: made, given to a VM session, ejected, pulled.
 * The add never blocks the loop: its long part (the discard of the whole
 * disk, then its tag) runs in a child (swmdata_add_tag); the child
 * reaped, the monitor joins the disk (swmdata_add_join), a moment.  One
 * add at a time.
 */

#include <sys/types.h>

#include <limits.h>

#include "lib/libsession/helper.h"
#include "lib/libsession/swmdata.h"
#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

/*
 * A disk F6 showed, for hot-plug: by
 * its name and diskseq, what it is to this world and, given, to whom.  A
 * free slot's name is "".
 */
struct mon_hot {
	char			name[HELPER_DEV_NAME];
	uint64_t		seq;
	uint32_t		state;	/* HELPER_HOT_OTHER .. HELPER_HOT_SAFE */
	int			ours;	/* its tag this world's: h holds it */
	int			made;	/* ours: its file system made */
	struct keys_hotplug	h;
	int			fd;	/* GIVEN, not ours: the disk; -1 */
	int			have_dc;
	struct dmcrypt		dc;	/* GIVEN, ours: the crypt past its tag */
	int			vmm;	/* GIVEN: the VMM's -H, the session's */
	char			who[SESSION_NAME_MAX];
};

/*
 * The backup places' disks F6 neither gives nor erases: each session's,
 * and the share's.
 */
#define MON_DISK_PLACES		(HELPER_DISK_SESSIONS + 1)

struct mon_disk {
	pid_t				pid;	/* the add's child, -1 none */
	int				fd;	/* its words' pipe, -1 */
	int				disk;	/* the disk, claimed and held, -1 */
	struct keys_hotplug		h;	/* a hot-plug add's tag */
	uint64_t			seq;	/* the add's disk's diskseq */
	int				hot_dir; /* the records; -1 none */
	char				node_dir[PATH_MAX]; /* crypt nodes */
	struct mon_hot			hot[HELPER_DEVS];
	char				place[MON_DISK_PLACES][16]; /* F11's */
	struct helper_disk_add_state	st;
};
void	mon_disk_init(struct mon_disk *md);

/*
 * DISK_STATUS's disks and add (helper.h) into s: swmdata's partition's
 * disk (part, a /dev path) first, then every other whole disk, each its
 * use (swmdata_may_add) and its hot-plug use: given or ejected as the
 * monitor gave it; a backup place's (s's places, F11's: never given or
 * erased); else this world's when its tag opens under the world
 * (keys_hotplug_open) and its count is its record's or one past, none
 * when it opens and is not; else another's, when nothing holds it.  A
 * tag is read once a disk.
 */
void	mon_disk_status(struct mon_disk *md, const struct swmdata *sd,
	    const char *part, struct helper_disk_status *s);

/*
 * The whole disk name, of diskseq seq (DISK_STATUS's), added: kind
 * HELPER_ADD_SPACE to sd, refused unless it may be added; HELPER_ADD_HOT
 * made a hot-plug disk of this world's, refused unless it is another's.
 * Refused too when an add runs, or it is not the disk of seq or is in use
 * (disk_claim); else claimed and held, its tag sealed here, and its child
 * started, which erases it (a hot-plug disk's discard tried, not needed)
 * and writes the tag holding nothing of the monitor's but the disk and a
 * pipe.  NULL, or why.
 */
const char	*mon_disk_add(struct mon_disk *md, const struct swmdata *sd,
		    const char *name, uint64_t seq, uint32_t kind);
/*
 * The reaper's: 1 when pid was the add's child, its end taken: tagged,
 * the disk joined to sd, mounted at mnt, and XFS grown, or its record
 * written (hot-plug); or refused, its words kept for DISK_STATUS.  0
 * another's.
 */
int	mon_disk_reaped(struct mon_disk *md, struct swmdata *sd,
	    const char *mnt, pid_t pid, int status);

/*
 * The disk name of diskseq seq given to the running VM session who, its
 * VMM's -H socket vmm and its quiesce socket qz (the monitor's ends):
 * the session's PID 1 asked first that its slot is free; then through
 * the crypt past its tag when this world's, its count up first, else
 * whole, held exclusive and written through (O_DSYNC); then PID 1 told
 * whose it is, which mounts it (QZ_TAKE).  NULL, or why; given with no
 * answer, it stays the session's until its eject or its end.
 */
const char	*mon_disk_give(struct mon_disk *md, const char *name,
		    uint64_t seq, const char *who, int vmm, int qz);
/*
 * The disk name of diskseq seq ejected: given (to who, F6's word), the
 * session's PID 1 asked to let go on its quiesce socket qz first, then
 * its VMM.  Then it is safe to remove.  NULL, or why (one in the guest
 * still holds it, or its last writes failed: out all the same).
 */
const char	*mon_disk_eject(struct mon_disk *md, const char *name,
		    uint64_t seq, const char *who, int qz);
/* The session who ended: every disk given to it let go, as an eject's. */
void	mon_disk_gone(struct mon_disk *md, const char *who);
/* 1 when a disk is given to the session who, else 0. */
int	mon_disk_given(const struct mon_disk *md, const char *who);
/*
 * A kernel uevent: a disk the monitor gave pulled: its VMM's slot
 * emptied, its crypt gone, no count up; 1 then, its name and the
 * session's into name and who (HELPER_DEV_NAME, SESSION_NAME_MAX), for
 * the alert.  Any disk gone is forgotten.  0 else.
 */
int	mon_disk_uevent(struct mon_disk *md, const char *buf, size_t n,
	    char *name, char *who);

#endif /* _SESSION_MON_DISK_H_ */
