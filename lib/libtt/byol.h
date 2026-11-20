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
 * byol's host of libtt (doc/design-byol-timetravel.md, "The tools"): the
 * store, the root as its one home and the root's key, the commands and
 * their answers; one copy for ttd (bin/ttd) and the bare tt (bin/tt).
 * The front gives where a place's job runs: ttd's ttvm, tt's place child
 * (child.h).  One per process.
 */

#ifndef LIBTT_BYOL_H
#define LIBTT_BYOL_H

#include "lib/libtt/tt.h"

#include <signal.h>
#include <stdio.h>

/*
 * One writer at a time (doc/design-byol-timetravel.md, "The tools"):
 * ttd holds it while it runs, the bare tt for its run.
 */
#define TT_LOCK		"/run/tt.lock"

struct tt_byol {
	/* libtt's vm_start and vm_end (tt.h): the place's half started. */
	pid_t			(*place_start)(int dfd, int pfd, int reach,
				    uint32_t kind, uint32_t place, int *bus);
	void			(*place_end)(void);
	/*
	 * 1: a network place's way there is up (ttd's: vmnat0, its ttvm
	 * chains laid); NULL: always (the bare tt's own network).
	 */
	int			(*net_up)(void);
	/* NULL: copies run; else why none does, said in the status. */
	const char		*no_copy;
	/* 1: points and copies only when asked (tt_host on_demand). */
	int			on_demand;
	/* The front's, its SIGTERM's: no new point or copy. */
	volatile sig_atomic_t	*quit;
};

/*
 * Memory locked, not dumpable; the store opened, the root's key read
 * from its live mapping, the root added as libtt's one home.  b is kept.
 * The tt, or NULL said.
 */
struct tt	*tt_byol_open(const struct tt_byol *b);
/*
 * One command (bin/ttd/ttd.h): status, on, off, take, delete, mount
 * <hour>, umount <hour>, back <hour>, back undo, place <where> with pass
 * and cred (NULL none, both wiped).  Its answer on f, a refusal's last
 * line "refused: why".  0, or -1 refused.
 */
int		 tt_byol_do(struct tt *, FILE *f, char *cmd, char *pass,
		    char *cred);
/* TT_LOCK held, for the process's life.  0, or -1: another holds it. */
int		 tt_byol_lock(void);
/*
 * /points, the points' mounts, a tmpfs (session_points_mount): with
 * fresh one an earlier host left detached first, its points' mounts
 * with it (ttd's start); else mounted only when it is not (tt's run).
 */
void		 tt_byol_points(int fresh);
/*
 * The place's last job, when the run had one: 0 none or it ended well
 * (copied, scrubbed, made, adopted, this hour's or today's there), -1
 * it failed.
 */
int		 tt_byol_place_ok(struct tt *);
/* 1: the root's newest point is this hour's (tt take's, done). */
int		 tt_byol_hour_taken(struct tt *);
/* Each child that is libtt's reaped. */
void		 tt_byol_reap(struct tt *);
/* The root's FITRIM, once an hour, when libtt holds nothing. */
void		 tt_byol_trim(struct tt *);
/*
 * The end: no new point; one running given its time to end; what still
 * runs stopped, the root resumed, the key wiped.
 */
void		 tt_byol_close(struct tt *);

#endif /* LIBTT_BYOL_H */
