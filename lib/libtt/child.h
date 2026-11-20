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
 * place's half of a job on byol, serve.c on the same wire as ttvm's
 * console, for ttd, tt and the restore.  tt and the restore fork theirs
 * before they read a key; ttd forks one at each job, holding what ttd
 * holds then.  Each waits for one job, then serves it in a mount
 * namespace of its own, memory locked, not dumpable.  It is root on the
 * box: a child the place took over could read its parent's memory and
 * the store's mapping, so it guards no secret from the place.  The
 * kernel that holds the key parses the place: its cost (tt(8)).  A tt
 * run has TT_CHILD_JOBS of them: tt place's make and its first copy.
 */

#ifndef LIBTT_CHILD_H
#define LIBTT_CHILD_H

#include <sys/types.h>

#define TT_CHILD_JOBS	2

struct tt_child {
	pid_t	pid[TT_CHILD_JOBS];	/* -1: none, or its job given */
	int	ctl[TT_CHILD_JOBS];	/* its job's way in, the host's */
	/*
	 * Its pidfd, the end's: reaped by it, never by a pid another wait
	 * (the host's waitpid(-1)) may have taken and the kernel given again.
	 */
	int	pfd[TT_CHILD_JOBS];
};

/*
 * n children (TT_CHILD_JOBS at most) forked, each waiting for its job: a
 * host with a key in plain memory forks them before it reads it (tt's,
 * a restore's); ttd, whose secrets are in WIPEONFORK pages, one a job.
 * 0, or -1 said.
 */
int	tt_child_fork(struct tt_child *, size_t n);
/*
 * A job for the next child (tt_host vm_start): sfd on the store the job
 * keeps (its disks the place may not be on), the point pfd (-1 none);
 * its bus in *bus.  The child's pid, or -1 said: none left, or one that
 * did not take it.
 */
pid_t	tt_child_job(struct tt_child *, int sfd, int pfd, int *bus);
/* The children given no job: told to end, and reaped. */
void	tt_child_end(struct tt_child *);

#endif /* LIBTT_CHILD_H */
