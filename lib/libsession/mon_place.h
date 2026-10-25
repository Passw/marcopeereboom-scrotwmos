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

#ifndef _MON_PLACE_H_
#define _MON_PLACE_H_

/*
 * mon_place -- the copy child's work (doc/design-timemachine-place.md,
 * "Copying", "The scrub"): one copy of a home's newest point to its
 * backup place, or one scrub of the place's newest copy, over a backup
 * VM's bus the caller started.  No master: the place's keys and the
 * anchor's fields come in the job, the new anchor's go back in the
 * result, which the monitor merges into the world's record after the
 * child is reaped (D21).  Every byte from the VM is untrusted: a copy
 * counts only when its manifest opens; a base only when its sealed
 * manifest is the one the record names.
 */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "lib/libkeys/keys.h"
#include "lib/libsession/backup_vm.h"

/* What a job came to: the child's exit code, and the result's code. */
#define PLACE_COPIED		0	/* a copy published, the anchor moved */
#define PLACE_SCRUBBED		1	/* the newest copy read back whole */
#define PLACE_SKIPPED		2	/* no reflink: today's copy is there */
#define PLACE_ABSENT		3	/* the place's file system not there */
#define PLACE_REFUSED		4	/* the probe failed */
#define PLACE_LOCKED		5	/* another box holds the lock */
#define PLACE_FULL		6	/* the fit rule, ENOSPC or EDQUOT */
#define PLACE_WRITER		7	/* a copy appeared mid-copy */
#define PLACE_BEHIND		8	/* the clock is behind the last copy */
#define PLACE_EXISTS		9	/* this hour's copy is there */
#define PLACE_DAMAGED		10	/* a chunk not its manifest's */
#define PLACE_UNREACHABLE	11	/* no reply, or one out of shape */
#define PLACE_FAILED		12	/* any other end */
#define PLACE_CODES		13

#define PLACE_JOB_COPY		0
#define PLACE_JOB_SCRUB		1

struct place_job {
	int			mode;	/* PLACE_JOB_COPY, _SCRUB */
	struct keys_place_rec	rec;	/* the place's keys, the anchor */
	/*
	 * A copy's: the newest point, read-only, and its hour; the anchor
	 * (-1: none) and its name in the store, open as store_fd, where
	 * the point is cloned to <anchor>.new and renamed over it.  A
	 * scrub's are -1.
	 */
	int			point_fd;
	char			hour[16];
	int			anchor_fd;
	int			store_fd;
	char			anchor[KEYS_POINT_NAME_LEN + 1];
	time_t			now;	/* the keep set's */
};

struct place_out {
	int			code;
	int			whole;		/* the copy written whole */
	int			noreflink;	/* the place cannot reflink */
	int			clean;		/* clear KEYS_PLACE_UNCLEAN */
	int			checked;	/* the base read back first */
	struct keys_place_anchor anchor;	/* PLACE_COPIED's: the new one */
	char			last[16];	/* the newest copy's hour, "" */
	char			bad[16];	/* PLACE_DAMAGED's copy's hour */
	uint64_t		free;		/* the place's free bytes */
	uint64_t		written;	/* bytes written to the place */
	unsigned		thinned;
	uint64_t		rewrapped;	/* the gen whose h1, h0 went */
	char			why[160];	/* a log line's words */
};

/*
 * One job, over vm (attached, its place's disk and the point its own):
 * MOUNT; a password change pending in the record, its header written as
 * h1 then h0, each read back; then the copy or the scrub; DONE.  Result in *o;
 * returns o->code.  The VM is the caller's to reap or kill after.
 */
int	place_run(struct backup_vm *vm, const struct place_job *j,
	    struct place_out *o);

/* A code's words for the log and F6: "copied", "full", ... */
const char	*place_code_name(int code);
/* A record's KEYS_PLACE_* as a word: usb, nfs, smb; "?" any other. */
const char	*place_kind_name(uint32_t kind);

#endif /* _MON_PLACE_H_ */
