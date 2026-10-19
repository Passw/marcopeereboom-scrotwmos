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

#ifndef _MON_HANG_H_
#define _MON_HANG_H_

/*
 * mon_hang -- GPU hang blame's parser and join (doc/design-gpu-blame.md,
 * "Where the records come from", "The forms", "One hang from several
 * records"): a /dev/kmsg record's bytes, the display GPU's address and
 * driver in, a hang record or none out; hang records joined into hangs.
 * Pure code: no I/O, no clock, no global state.  The monitor reads the
 * records and holds the join's state.
 */

#include <stddef.h>
#include <stdint.h>

/* A pid in a record: 1 to PID_MAX_LIMIT (include/linux/threads.h). */
#define MON_HANG_PID_MAX	4194304U

/*
 * The join window on the records' kernel time, in microseconds: 1 s
 * until the measure gives twice its largest N-to-H gap, rounded up to a
 * whole second, when that is more ("One hang from several records").
 */
#define MON_HANG_JOIN_US	1000000ULL

/* The most records that wait in the join ("Bounds"). */
#define MON_HANG_WAIT_MAX	8

/* The most hangs one call of the join gives: each waiting one, and one. */
#define MON_HANG_EV_MAX		(MON_HANG_WAIT_MAX + 1)

/* What a record is ("The forms"). */
enum mon_hang_kind {
	MON_HANG_NONE = 0,	/* not a hang record: skipped, no line */
	MON_HANG_H,		/* the error state's line; pid 0: none */
	MON_HANG_N,		/* the guilty notice of a live process */
	MON_HANG_N0,		/* the guilty notice of a process gone */
	MON_HANG_F,		/* a full reset */
	MON_HANG_W,		/* a wedge */
	MON_HANG_BAD		/* the display GPU's i915, not understood */
};

/* A hang record. */
struct mon_hang_rec {
	enum mon_hang_kind	kind;
	uint32_t		pid;	/* 0: the record names none */
	uint64_t		usec;	/* the kernel's time of the record */
};

/*
 * Whether a record as /dev/kmsg gives it can be the kernel's: its header
 * starts with a digit from 0 to 7 and then ',', a pri of facility 0.
 * Every other record is a user's, skipped before any parse.
 */
int	mon_hang_kernel(const char *buf, size_t len);

/*
 * The record's kind, also in r->kind, and r filled.  A hang record only
 * when the record is the kernel's (facility 0), its dictionary is
 * exactly "SUBSYSTEM=pci" and "DEVICE=+pci:<addr>", its text starts
 * "<drv> <addr>: [drm] " with drv "i915", and the rest is one of the
 * forms, whole.  Such a record that starts "GPU HANG:", or ends
 * " context reset due to GPU hang", and does not parse is
 * MON_HANG_BAD.  The comm is never kept.
 */
enum mon_hang_kind	mon_hang_parse(const char *buf, size_t len,
			    const char *addr, const char *drv,
			    struct mon_hang_rec *r);

/* A record that waits in the join. */
struct mon_hang_wait {
	uint64_t	usec;
	uint32_t	pid;		/* 0: none, its hang not yet counted */
	uint8_t		notice;		/* 1: N or N0; 0: H */
	uint8_t		kind;		/* enum mon_hang_kind */
};

/* The join's state, which the monitor holds: zeroed to start. */
struct mon_hang_join {
	struct mon_hang_wait	w[MON_HANG_WAIT_MAX];
	size_t			n;
};

/* What the join gives. */
enum mon_hang_what {
	MON_HANG_HANG = 1,	/* one hang */
	MON_HANG_WEDGE		/* the GPU is wedged */
};

/* One hang, or the wedge. */
struct mon_hang_ev {
	enum mon_hang_what	what;
	enum mon_hang_kind	kind;	/* the hang's first record's */
	uint32_t		pid;	/* its owner's pid; 0: no one */
	uint64_t		usec;	/* when: its first record's time */
};

/*
 * A hang record into the join, in the order read: the hangs it makes,
 * at most MON_HANG_EV_MAX into ev, their count returned.  First every
 * waiting record past the window at r's time (mon_hang_expire).  An H
 * and an N of one pid within the window are one hang, counted at the
 * first; a record with no pid joins the oldest waiting record of the
 * other kind within the window, any pid's; each record joins at most
 * one.  A record with a pid that joins nothing is a hang at once; one
 * with no pid waits, a hang of no one at the window's end.  An F is a
 * hang of no one at once, a W the wedge, a BAD a hang of no one at once.
 * A record past MON_HANG_WAIT_MAX waiting puts out the oldest, counted
 * as it stands.  MON_HANG_NONE gives nothing.
 */
size_t	mon_hang_join(struct mon_hang_join *j, const struct mon_hang_rec *r,
	    struct mon_hang_ev ev[MON_HANG_EV_MAX]);

/*
 * The waiting records past the window at now, the kernel's time: each
 * with no pid that joined nothing a hang of no one, into ev (at most
 * MON_HANG_WAIT_MAX), their count returned; the rest dropped.
 */
size_t	mon_hang_expire(struct mon_hang_join *j, uint64_t now,
	    struct mon_hang_ev ev[MON_HANG_WAIT_MAX]);

#endif /* _MON_HANG_H_ */
