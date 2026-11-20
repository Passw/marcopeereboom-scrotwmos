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
 * The place child (doc/design-byol-timetravel.md, "The tools"): the
 * place's half of a job on the box, serve.c on the same wire as ttvm's
 * console, for the bare tt.  Forked before the host reads any key, so
 * none is in its memory; each waits for one job, then serves it in a
 * mount namespace of its own, memory locked, not dumpable.  The kernel
 * that holds the key parses the place: its cost (tt(8)).  A run has
 * TT_CHILD_JOBS of them: tt place's make and its first copy.
 */

#ifndef LIBTT_CHILD_H
#define LIBTT_CHILD_H

#include <sys/types.h>

#define TT_CHILD_JOBS	2

struct tt_child {
	pid_t	pid[TT_CHILD_JOBS];	/* -1: none, or its job given */
	int	ctl[TT_CHILD_JOBS];	/* the job's way in, the host's end */
};

/*
 * A place's half readied before any job: memory locked, not dumpable,
 * dead with its caller.  0, or -1 said.
 */
int	tt_place_harden(void);
/*
 * The job served on bus in a mount namespace of its own: the place disk
 * disk ("" a network place's), the point point (-1 none), then the
 * place unmounted.  No return.
 */
void	tt_place_serve(int bus, const char *disk, int point)
	    __attribute__((__noreturn__));

/* The children forked, each waiting for its job.  0, or -1 said. */
int	tt_child_fork(struct tt_child *);
/*
 * A job for the next child (tt_host vm_start): the place's disk dfd
 * (-1: a network place), the point pfd (-1 none); its bus in *bus.  The
 * child's pid, or -1 said: none left, or one that did not take it.
 */
pid_t	tt_child_job(struct tt_child *, int dfd, int pfd, int *bus);
/* The children given no job: told to end, and reaped. */
void	tt_child_end(struct tt_child *);

#endif /* LIBTT_CHILD_H */
