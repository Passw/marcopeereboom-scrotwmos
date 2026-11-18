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

#ifndef _GURU_SET_H_
#define _GURU_SET_H_

/*
 * guru_set -- the alerts that wait to be shown, apart from their drawing (the
 * band).  At most GURU_SET_MAX, merged by (code, object, name) with a
 * count: a slot is reused, so another session's end is never merged into this
 * one's.  When full, the oldest of the lowest class goes (alert_rank: a
 * hostile end above the other ends), a dead end never; an alert below
 * every one waiting is the one that goes, and so is a dead end when all
 * that wait are dead ends.  What goes is counted into the lost line, as the
 * monitor's ALERT_LOST is: one line, its count the losses, its object the
 * most severe code lost.  Shown first: a dead end, then the lost line,
 * then the oldest.  No clock, no I/O, no allocation.
 */

#include <stdint.h>

#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

#define GURU_SET_MAX		16

struct guru_alert {
	uint32_t	code;
	uint32_t	object;		/* ALERT_OBJ_NONE for none */
	uint32_t	count;		/* 1 or more */
	char		name[SESSION_NAME_MAX];	/* "" for none */
	uint32_t	serial;		/* not 0; a merge keeps it */
};

struct guru_set {
	struct guru_alert	a[GURU_SET_MAX];	/* oldest first */
	int			n;
	uint32_t		lost;	/* the lost line's count; 0 none */
	uint32_t		worst;	/* the most severe code lost */
	uint32_t		serials;	/* the last serial given */
	uint32_t		lost_serial;	/* the lost line's */
};

/* What a raise did; *gone is the alert that went, for the last two. */
#define GURU_SET_RAISED		1	/* a new alert waits */
#define GURU_SET_MERGED		2	/* counted into one that waits */
#define GURU_SET_LOST		3	/* counted into the lost line */
#define GURU_SET_EVICTED	4	/* raised; *gone went to be lost */

/*
 * Raise code about object (ALERT_OBJ_NONE for none), name the session's
 * (NULL for none), count times, count 1 or more (the channel's check and
 * the compositor's own raises give no 0).  ALERT_LOST merges into the
 * lost line, its object the code it names.  Counts saturate.
 */
int	guru_set_raise(struct guru_set *s, uint32_t code, uint32_t object,
	    const char *name, uint32_t count, struct guru_alert *gone);

/* The alert shown into *out (the lost line as ALERT_LOST); 0 if none. */
int	guru_set_head(const struct guru_set *s, struct guru_alert *out);

/* The alert shown is dismissed; 0 if none waited. */
int	guru_set_dismiss(struct guru_set *s);

/* How many wait, the lost line counted as one. */
int	guru_set_waiting(const struct guru_set *s);

/*
 * a and b are one alert, waiting or dismissed, whatever merged into it
 * since: its serial.  The lost line has one from its first loss.
 */
int	guru_set_same(const struct guru_alert *a, const struct guru_alert *b);

#endif
