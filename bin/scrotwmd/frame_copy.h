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

#ifndef _FRAME_COPY_H_
#define _FRAME_COPY_H_

/*
 * frame_copy -- copy mode's read that never waits (doc/design-vfio-copyout.md,
 * "The frame's way out", "Never waiting", "Damage", "Two readbacks out"):
 * the damage kept across frames as full-width bands, a ring of two
 * readback slots each holding a sync file or a GL sync object, the copy
 * into the window when a slot's fence has signaled, and the copy line.
 * No GL and no wlroots here: the GL glue is main.c's, called through
 * struct fc_ops, so a test drives this with fakes.
 */

#include <stddef.h>
#include <stdint.h>

#define FC_SLOTS	2		/* readbacks out at once (decision 6) */
#define FC_BANDS	16		/* lib/libbus BUS_BUF_DAMAGE */
#define FC_POLL_MS	2		/* a GL sync object's poll */
#define FC_LATE_US	1000000ULL	/* a read this late is said */
#define FC_LINE_EVERY	600		/* copies a copy line */
#define FC_BPP		4		/* XRGB8888, a row w * 4 bytes */

/* Rows y to y + h - 1, full width. */
struct fc_band {
	uint32_t	y, h;
};

/* A damage rectangle, as the built state gives it. */
struct fc_rect {
	int32_t		x, y, w, h;
};

/* One readback out. */
struct fc_slot {
	uint32_t	w, h;
	struct fc_band	b[FC_BANDS];
	size_t		nb;
	int		fd;		/* a sync file; -1: a GL sync object */
	void		*sync;		/* the GL sync object, or NULL */
	uint64_t	built_us;	/* the frame's build */
	uint64_t	issued_us;	/* the fence's creation */
	int		late_said;
};

/*
 * The GL glue, main.c's.  Each touch of GL ends with the pack buffer 0,
 * the read framebuffer 0 and the old context current (rule 9), except
 * between begin and end, and between map and unmap.
 */
struct fc_ops {
	/* The frame's FBO bound to read, slot's PBO w x h ready.  0, -1. */
	int	(*begin)(void *arg, int slot, uint32_t w, uint32_t h);
	/* One band read into slot's PBO at its rows' offset. */
	void	(*read)(void *arg, int slot, uint32_t w,
		    const struct fc_band *b);
	/* The fence: a sync file into *fd, else a GL sync object.  0, -1. */
	int	(*fence)(void *arg, int *fd, void **sync);
	/* glFlush, after a GL sync object's creation. */
	void	(*flush)(void *arg);
	/* The state put back. */
	void	(*end)(void *arg);
	/* 1 signaled, its end good and no reset; 0 not yet; -1 lost. */
	int	(*ready)(void *arg, const struct fc_slot *s);
	/* slot's PBO bytes off to off + len mapped to read, or NULL. */
	const void *(*map)(void *arg, int slot, size_t off, size_t len);
	void	(*unmap)(void *arg, int slot);
	/* A slot's fence closed or deleted. */
	void	(*release)(void *arg, struct fc_slot *s);
	/*
	 * Where a w x h frame is written, its bytes into *len, or NULL
	 * (said by the glue).  Room for two frames: they alternate.
	 */
	void	*(*target)(void *arg, uint32_t w, uint32_t h, uint64_t *len);
	/* FRAME_DAMAGE of the whole frame, at off in the target. */
	void	(*send)(void *arg, uint32_t w, uint32_t h, uint64_t off);
	/* A line in the log. */
	void	(*say)(void *arg, const char *line);
	/* CLOCK_MONOTONIC, in microseconds. */
	uint64_t (*now)(void *arg);
};

/* The copy line's samples: the last FC_LINE_EVERY of each. */
struct fc_stats {
	uint32_t	issue[FC_LINE_EVERY];	/* us */
	uint32_t	copy[FC_LINE_EVERY];
	uint32_t	lag[FC_LINE_EVERY];
	uint32_t	age[FC_LINE_EVERY];
	uint32_t	turn[FC_LINE_EVERY];
	size_t		nissue, ncopy, nturn;
	uint64_t	bytes;
	uint64_t	copy_us;
	uint64_t	not_read;
};

struct frame_copy {
	const struct fc_ops	*ops;
	void			*arg;
	struct fc_slot		 slot[FC_SLOTS];
	unsigned		 head, n;	/* the ring: oldest, count */
	struct fc_band		 kept[FC_BANDS];	/* the damage kept */
	size_t			 nkept;
	int			 whole;		/* the next read is whole */
	uint32_t		 w, h;		/* the slots' frame size */
	/*
	 * Two frames in the target (doc/design-vfio-copyout.md, decision
	 * 16): the half the next copy writes, and the rows the other half
	 * holds newer than it, the last copy's bands, or all of them.
	 */
	unsigned		 half;
	struct fc_band		 prev[FC_BANDS];
	size_t			 nprev;
	int			 prev_whole;
	int			 native;	/* the last fence a sync file */
	struct fc_stats		 st;
};

void	fc_init(struct frame_copy *fc, const struct fc_ops *ops, void *arg);
/*
 * A built frame's damage, fh rows tall, before its commit: each rect's
 * rows, x ignored, clipped to the frame; whole, or n 0 (a state with no
 * damage), the next read whole.  Every frame built, read or not (rule
 * 10).
 */
void	fc_damage(struct frame_copy *fc, const struct fc_rect *r, size_t n,
	    int whole, uint32_t fh);
/* The next read whole: a BUF_FORMATS. */
void	fc_whole(struct frame_copy *fc);
/*
 * Every slot dropped, its fence released, nothing copied, the next read
 * whole: an OUTPUT_SIZE, a lost renderer.
 */
void	fc_drop(struct frame_copy *fc);
/*
 * The frame just committed, w x h, built at built_us: the kept damage
 * read into a free slot and fenced, and cleared.  0 issued; 1 not read
 * (both slots out, or larger than window bytes), its damage kept.
 */
int	fc_issue(struct frame_copy *fc, uint32_t w, uint32_t h,
	    uint64_t built_us, uint64_t window);
/*
 * The slots whose fences have signaled, oldest first, each copied into
 * the window and sent; one lost drops them all.  At each frame event, at
 * the watch and at the timer.  The copies made.  A window with room for
 * two frames takes them at alternate offsets, so the frame last sent is
 * never the one written: a copy into the older half brings first the
 * rows the newer half changed since, then its own.
 */
int	fc_poll(struct frame_copy *fc);
/* The oldest slot's sync file to watch, or -1. */
int	fc_watch_fd(const struct frame_copy *fc);
/* Whether the oldest slot is a GL sync object: the 2 ms timer armed. */
int	fc_wants_timer(const struct frame_copy *fc);

/*
 * The kept damage as bands into out, fh rows: each band merged with the
 * ones it touches, more than FC_BANDS one band, their extents; whole, one
 * band of fh.  Its count; the damage cleared.  For the tests too.
 */
size_t	fc_take(struct frame_copy *fc, uint32_t fh,
	    struct fc_band out[FC_BANDS]);

#endif /* _FRAME_COPY_H_ */
