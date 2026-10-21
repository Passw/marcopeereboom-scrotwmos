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
 * vm_d0.h -- the stand-in for dom0 in the measure
 * (doc/design-vfio-copyout.md, "The measure", decision 11): vm_wire_test's
 * hold mode, built with vm_d0.c as vm_d0, shows the pixel window at its
 * own 60 Hz output frames on the host's Intel GPU, as swm-wl does there,
 * and reads the test page's frame counters from the window.
 */

#ifndef VM_D0_H
#define VM_D0_H

#include <stddef.h>
#include <stdint.h>

/* The GL context on the host's Intel GPU; the 60 Hz timer's fd. */
int	d0_open(void);

/* A FRAME_DAMAGE came: the next output frame uploads the window. */
void	d0_frame(void);

/*
 * The timer fired: an output frame.  The window's frame, w x h at
 * stride, its counters read, uploaded if a FRAME_DAMAGE came since the
 * last, drawn, and timed with glFinish.
 */
void	d0_tick(const uint8_t *, size_t, uint64_t, uint64_t, uint64_t);

/*
 * A line from the harness: "mark" starts the record again, "count
 * name c0 c1 span_ms" says the frames shown whose counter is c0 to c1.
 * 1 when the line was the stand-in's, else 0.
 */
int	d0_line(const char *);

/* The strip reading and the record (vm_d0_strip.c), with no GL. */
#define D0_REC_MAX	(1U << 20)	/* uploads: 4.8 hours at 60 Hz */

struct d0_rec {
	int32_t		top;		/* the counters, -1 unread */
	int32_t		bot;
	uint32_t	up_us;		/* the upload, draw and glFinish */
	uint32_t	missed;		/* timer periods missed before it */
};

struct d0_sum {
	size_t		shown;		/* distinct top counters */
	size_t		uploads;
	size_t		torn;		/* the two counters differ */
	size_t		unread;		/* the bottom counter not read */
	size_t		missed;
	double		fps;		/* (shown - 1) over the span */
	double		up_mean;	/* ms */
	double		up_p99;
};

/*
 * The counter in the page's strip nearest the top (top 1) or the bottom
 * of the frame w x h at stride: at *row, the row of the last, or searched
 * for from that edge, *row then the strip's.  -1 when there is none.
 */
int32_t	d0_strip(const uint8_t *, uint64_t, uint64_t, uint64_t, int, int *);

/* The record emptied; an upload added to it, 0, or -1 when full. */
void	d0_rec_reset(void);
int	d0_rec_add(const struct d0_rec *);

/*
 * The uploads whose top counter is c0 to c1, summed over span ms: 0, or
 * -1 out of memory.
 */
int	d0_rec_sum(long, long, long, struct d0_sum *);

#endif /* VM_D0_H */
