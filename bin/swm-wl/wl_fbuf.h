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
 * wl_fbuf -- a session's frame buffers as dom0 holds them
 * (doc/design-containers-gpu.md): the checks a BUF_ADD passes before
 * dom0 imports its dma-buf, the rate a session may add buffers at, and
 * the state of each serial dom0 holds, with the damage of the frames
 * since the last one shown.  No wlroots here: what is locked, freed,
 * watched or shown is the caller's, through fbuf_ops, so a test can
 * count it.
 */

#ifndef WL_FBUF_H
#define WL_FBUF_H

#include <stdint.h>
#include <stddef.h>

#include "lib/libbus/bus_msg.h"

/* dom0's own layout for a modifier (fbuf_layout_of): check 5's. */
struct fbuf_layout {
	uint64_t	modifier;
	uint64_t	planes;
	uint64_t	offset[BUS_BUF_PLANES];
	uint64_t	stride[BUS_BUF_PLANES];
	uint64_t	size;		/* the least the object holds */
};

/* What dom0's last BUF_FORMATS said to a session, and its layouts. */
struct fbuf_epoch {
	uint64_t		epoch;
	uint64_t		width, height;
	uint64_t		n;		/* modifiers offered; 0: copy */
	struct fbuf_layout	l[BUS_BUF_MODIFIERS];	/* by offer */
};

/* Check 0's bucket: FBUF_RATE BUF_ADDs a second, a burst of as many. */
#define FBUF_RATE	8
struct fbuf_bucket {
	uint64_t	ms;		/* when tokens was last filled */
	uint64_t	tokens;		/* in thousandths of a BUF_ADD */
	int		primed;		/* 0: full at the first call */
};

/*
 * dom0's own layout of an XRGB8888 buffer w by h for modifier m into l
 * (decision 16): the stride, the width's bytes rounded up to the tile
 * width; the size, the stride times the height rounded up to the tile
 * height, then to the page.  The same as iris's: LINEAR 256 bytes by a
 * row, X 512 by 8, Y and Tile4 128 by 32.  0, or -1: a modifier this
 * does not know, or a size of 0 or past FBUF_SIDE.
 */
#define FBUF_SIDE	16384	/* the widest and tallest buffer */
int	fbuf_layout_of(uint64_t w, uint64_t h, uint64_t m,
	    struct fbuf_layout *l);

/*
 * A new GEM object of l's size on fd, an i915 DRM file, exported as a
 * dma-buf (PRIME) and its handle closed: the dma-buf's fd, or -1.  It
 * runs no GPU work; the object reads all zero.
 */
int	fbuf_make(int fd, const struct fbuf_layout *l);

/*
 * Checks 1 to 5 on a BUF_ADD that passed bus_msg_validate_buf_add, and
 * whose epoch is ep's.  fd is the descriptor that came with it, -1 for
 * none; driver is the exporter of the display GPU ("i915"); fdinfo is
 * the directory of fd's info ("/proc/self/fdinfo").  0 for a buffer dom0
 * may hand the screen VM, else -1 and *why the failed check, in words.
 * A layout with no size refuses every buffer.
 */
int	fbuf_check(int fd, const struct bus_buf_add *ba,
	    const struct fbuf_epoch *ep, const char *driver,
	    const char *fdinfo, const char **why);

/*
 * Check 0's rate: 1 when one more BUF_ADD may be taken at now_ms (and
 * the token is spent), 0 when it is past the rate.  A zeroed bucket is
 * full at its first call; a clock that goes back credits nothing.
 */
int	fbuf_rate(struct fbuf_bucket *b, uint64_t now_ms);
/* CLOCK_MONOTONIC in ms: the bucket's clock, and the frames' timers'. */
uint64_t fbuf_now_ms(void);

/* A serial's state in dom0. */
#define FBUF_ADDED	1
#define FBUF_PENDING	2
#define FBUF_SHOWN	3

/* Serials dom0 holds of a session: 4 live, an old shown one, a spare. */
#define FBUF_SLOTS	(BUS_BUF_LIVE + 2)

struct fbuf_slot {
	uint64_t	serial;		/* 0: free */
	uint64_t	epoch;
	uint64_t	width, height;
	int		state;
	int		removed;	/* the session took it back */
	void		*h;		/* the caller's buffer */
};

/*
 * What a transition does to the caller's buffers.  lock and unlock: one
 * lock a state, taken on entering pending or shown, dropped on leaving
 * them.  watch and unwatch: the poll on a pending buffer.  show: set the
 * buffer on the session's windows with the damage (n 0: whole).  freed:
 * the buffer goes, its fd closed; it holds no lock then.  busy: the
 * buffer is still held by anything of the caller's (a plane the display
 * reads till its next flip, doc/design-dom0-scanout.md): its release
 * stays owed till it is not.
 */
struct fbuf_ops {
	void	(*lock)(void *h);
	void	(*unlock)(void *h);
	void	(*watch)(void *h);
	void	(*unwatch)(void *h);
	void	(*show)(void *h, const struct bus_buf_rect *r, size_t n);
	void	(*freed)(void *h);
	int	(*busy)(void *h);
};

/*
 * The buffers dom0 gave a session and has not forgotten (minor 7,
 * doc/design-dom0-buffers.md, bound 3): at most two epochs' worth.
 */
#define FBUF_GIVEN	(2 * BUS_BUF_LIVE)

/* One session's serials, the releases it is owed, the damage since. */
struct fbuf_sess {
	const struct fbuf_ops	*ops;
	struct fbuf_slot	 s[FBUF_SLOTS];
	uint64_t		 last;		/* the highest serial sent */
	uint64_t		 admitted;	/* fbuf_admit took it */
	uint64_t		 epoch;		/* the current epoch */
	uint64_t		 owed[BUS_BUF_LIVE];
	size_t			 nowed;
	struct bus_buf_rect	 dmg[BUS_BUF_DAMAGE];
	size_t			 ndmg;		/* 0 with whole: the frame */
	int			 whole;
	struct {
		uint64_t	 serial;
		int		 fd;	/* dom0's own */
	}			 given[FBUF_GIVEN];	/* fbuf_give */
	size_t			 ngiven;
};

/* An empty session at epoch, its ops ops. */
void	fbuf_init(struct fbuf_sess *fs, const struct fbuf_ops *ops,
	    uint64_t epoch);

/*
 * Check 0's bounds on a BUF_ADD, before any other check: its serial
 * above every one the session sent before, and fewer than BUS_BUF_LIVE
 * live.  The serial is spent either way: it is never taken again.  0,
 * or -1 for a BUF_ADD that is closed and does not count as a refusal.
 */
int	fbuf_admit(struct fbuf_sess *fs, uint64_t serial);

/*
 * A BUF_ADD that fbuf_admit took and that passed every check: h held as
 * serial of the current epoch, added.  -1, h not taken, if fbuf_admit
 * was not asked first: the caller frees h.
 */
int	fbuf_add(struct fbuf_sess *fs, uint64_t serial, uint64_t width,
	    uint64_t height, void *h);

/*
 * BUF_FRAME of serial, its damage r[n] (n 0: whole), validated by
 * bus_msg_validate_buf_frame against the epoch's size, so n is at most
 * BUS_BUF_DAMAGE and every rect inside it; ready: its dma-buf polled
 * readable at once.  0, or -1 for a serial dom0 does not hold
 * (dropped, not refused).
 */
int	fbuf_frame(struct fbuf_sess *fs, uint64_t serial,
	    const struct bus_buf_rect *r, size_t n, int ready);

/* The pending buffer's dma-buf became readable: shown. */
void	fbuf_ready(struct fbuf_sess *fs, void *h);

/* BUF_REMOVE of serial.  0, or -1 for a serial dom0 does not hold. */
int	fbuf_remove(struct fbuf_sess *fs, uint64_t serial);

/*
 * A new BUF_FORMATS: epoch, n modifiers (n 0: copy, every buffer
 * freed).  For n > 0 the shown buffer stays until the new epoch's first
 * frame is shown.
 */
void	fbuf_epoch(struct fbuf_sess *fs, uint64_t epoch, uint64_t n);

/*
 * A copied frame (FRAME_DAMAGE) was shown in its place: the pending and
 * the shown buffer leave as if replaced, their releases owed, and the
 * next frame from a buffer is shown whole.
 */
void	fbuf_copied(struct fbuf_sess *fs);

/* The buffer of serial, held in the current epoch and not removed; NULL. */
void	*fbuf_get(struct fbuf_sess *fs, uint64_t serial);

/* The session is gone: every buffer freed, nothing owed. */
void	fbuf_gone(struct fbuf_sess *fs);

/*
 * The dma-buf's file count from fd's info in the directory fdinfo: every
 * fd of it and every import of it, in any process; -1, none read.
 */
int	fbuf_count(int fd, const char *fdinfo);

/*
 * dom0 gave the session serial, and keeps fd, its own descriptor of the
 * buffer, to see whether the session still holds it.  0, or -1: full,
 * fd not taken.
 */
int	fbuf_give(struct fbuf_sess *fs, uint64_t serial, int fd);

/*
 * The buffers dom0 gave the session that are live: one dom0 still holds
 * as a serial, or one whose count says another holder than dom0's fd (a
 * count not read counts as live).  The rest are closed and forgotten.
 * The session's buffers are gone too in fbuf_gone.
 */
size_t	fbuf_live(struct fbuf_sess *fs, const char *fdinfo);

/*
 * The owed releases whose buffers are not busy into rl, then forgotten;
 * a busy one stays owed: 0 when none is taken (no BUF_RELEASE to send),
 * else 1.  fbuf_owed_ready: how many it would take.
 */
int	fbuf_take_owed(struct fbuf_sess *fs, struct bus_buf_release *rl);
/* The BUF_RELEASE of them into m: fbuf_take_owed's result. */
int	fbuf_release_msg(struct fbuf_sess *fs, struct bus_msg *m);
size_t	fbuf_owed_ready(struct fbuf_sess *fs);

#endif /* WL_FBUF_H */
