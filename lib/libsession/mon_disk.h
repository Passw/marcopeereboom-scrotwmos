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
 * whole disk of the box is to swmdata, and a disk added to it for good.
 * The add never blocks the loop: its long part (the discard of the whole
 * disk, then its tag) runs in a child (swmdata_add_tag); the child
 * reaped, the monitor joins the disk (swmdata_add_join), a moment.  One
 * add at a time.
 */

#include <sys/types.h>

#include "lib/libsession/helper.h"
#include "lib/libsession/swmdata.h"

struct mon_disk {
	pid_t				pid;	/* the add's child, -1 none */
	int				fd;	/* its words' pipe, -1 */
	int				disk;	/* the disk, claimed and held, -1 */
	struct helper_disk_add_state	st;
};
void	mon_disk_init(struct mon_disk *md);

/*
 * DISK_STATUS's disks and add (helper.h) into s: swmdata's partition's
 * disk (part, a /dev path) first, then every other whole disk, each its
 * use (swmdata_may_add).
 */
void	mon_disk_status(const struct mon_disk *md, const struct swmdata *sd,
	    const char *part, struct helper_disk_status *s);

/*
 * The whole disk name, of diskseq seq (DISK_STATUS's), added to sd:
 * refused when an add runs, name is not a disk that may be added, or it
 * is not the disk of seq or is in use (disk_claim); else claimed and held,
 * its tag sealed here, and its child started, which erases it and writes
 * the tag holding nothing of the monitor's but the disk and a pipe.  NULL,
 * or why.
 */
const char	*mon_disk_add(struct mon_disk *md, const struct swmdata *sd,
		    const char *name, uint64_t seq);

/*
 * The reaper's: 1 when pid was the add's child, its end taken: tagged,
 * the disk joined to sd, mounted at mnt, and XFS grown; or refused, its
 * words kept for DISK_STATUS.  0 another's.
 */
int	mon_disk_reaped(struct mon_disk *md, struct swmdata *sd,
	    const char *mnt, pid_t pid, int status);

#endif /* _SESSION_MON_DISK_H_ */
