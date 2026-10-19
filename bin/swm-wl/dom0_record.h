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

#ifndef _DOM0_RECORD_H_
#define _DOM0_RECORD_H_

/*
 * dom0_record -- the TEST release's record of dom0's frames
 * (doc/design-dom0-priority.md, "The record"), one an output: the frames
 * due, each one's composite time (wlroots' scene timer: the CPU before
 * and in the render, then the GPU to its end), the vblanks missed while
 * a frame was due, and the timer's failures.  One line a round of
 * DOM0_REC_ROUND_NS: frames due, p50, p95, p99 and the largest, the
 * misses and the failures; a round with a failure is said and not
 * counted.  No clock (the caller gives the time), no I/O, no allocation.
 */

#include <stddef.h>
#include <stdint.h>

#define DOM0_REC_ROUND_NS	(60LL * 1000000000)
/* A round's samples: 60 s at 240 Hz fits; more are counted, not kept. */
#define DOM0_REC_SAMPLES	16384
/*
 * The frame events a timer read too early (the GPU not done) is tried
 * at before it counts as a failure: a frame up to eight frames long is
 * timed, not lost.  The frames due meanwhile are counted, not timed.
 */
#define DOM0_REC_TRIES		8

struct dom0_rec {
	int64_t		start;			/* the round's, ns */
	unsigned int	due;			/* frames due */
	unsigned int	n;			/* times kept */
	unsigned int	over;			/* times past the samples */
	unsigned int	fails;			/* a timer's -1 */
	unsigned int	misses;			/* vblanks missed */
	int64_t		largest;
	int64_t		ns[DOM0_REC_SAMPLES];
	unsigned int	last_seq;		/* the last present's */
	int		have_seq;
	int		due_since;		/* a frame due since it */
};

/* A new round from now. */
void		 dom0_rec_init(struct dom0_rec *, int64_t now);
/* A frame due: the output's frame event found the scene needs one. */
void		 dom0_rec_due(struct dom0_rec *);
/* That frame's composite time, read at the next frame event; -1 failed. */
void		 dom0_rec_time(struct dom0_rec *, int64_t ns);
/*
 * A present: seq the vblank count, 0 when the backend has none.  The
 * vblanks between two presents while a frame was due are misses.
 */
void		 dom0_rec_present(struct dom0_rec *, unsigned int seq);
/*
 * At a round's end (now - start >= DOM0_REC_ROUND_NS): the line for the
 * output named out into buf, a new round begun, and buf; else NULL.
 */
const char	*dom0_rec_line(struct dom0_rec *, const char *out, int64_t now,
		    char *buf, size_t len);

#endif /* _DOM0_RECORD_H_ */
