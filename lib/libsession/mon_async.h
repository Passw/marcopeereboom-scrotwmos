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

#ifndef _MON_ASYNC_H_
#define _MON_ASYNC_H_

/*
 * mon_async -- the monitor's async channel to the compositor
 * (doc/open-questions.html #open-chan): droppable.  What the monitor
 * says unprompted whose loss leaves nothing in a wrong state, because
 * the monitor has already acted: the alerts (alert.h), but the dead
 * ends, which go on the sync channel (mon_sync.h).  A one-way pair: the
 * monitor shuts its own end for reading, and Linux mirrors that to the
 * peer, so any send from the compositor's end is EPIPE; neither end
 * takes a descriptor.  The monitor never waits on it: a record that
 * meets a full socket is dropped and counted, logged by its code, and
 * the count goes as one ALERT_LOST when there is room.  Fixed records,
 * one release, no version, over the switch's record transport
 * (net_rec_send, net_rec_recv in net_switch.h).
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

/* The name of an alert about no session: no session's name has a dot. */
#define MON_ASYNC_NAME_NONE	"."

/* The most records the compositor reads in one wakeup. */
#define MON_ASYNC_BURST		32

/* Room for the reason a record is refused, and its fields. */
#define MON_ASYNC_WHY		128

/*
 * One alert.  No field's "none" is zero: code
 * is never 0, object is ALERT_OBJ_NONE for none, count is at least 1,
 * and name is MON_ASYNC_NAME_NONE for none.  name is NUL-terminated and
 * NUL-padded to its end.  object has three meanings: a session's slot +
 * 1 (1..MONITOR_MAX_SESSIONS) or ALERT_OBJ_NONE; for ALERT_LOST, the
 * most severe code lost (alert_rank), never none; for ALERT_S_GPU, the
 * GPU (alert_gpu_obj), never none.  ALERT_LOST's count
 * saturates: UINT32_MAX is that many or more.
 */
struct mon_async_rec {
	uint32_t	code;	/* alert.h; never a dead end */
	uint32_t	object;	/* slot + 1; the worst lost; a GPU */
	uint32_t	count;	/* 1; ALERT_LOST: the losses, or UINT32_MAX+ */
	char		name[SESSION_NAME_MAX];	/* or MON_ASYNC_NAME_NONE */
};
_Static_assert(sizeof(struct mon_async_rec) == 12 + SESSION_NAME_MAX &&
    offsetof(struct mon_async_rec, code) == 0 &&
    offsetof(struct mon_async_rec, object) == 4 &&
    offsetof(struct mon_async_rec, count) == 8 &&
    offsetof(struct mon_async_rec, name) == 12,
    "the async channel's record, both ends");

/*
 * One end of the pair: the monitor's, and what it has dropped, or the
 * compositor's, and what it has refused.  Either says what it counts at
 * most one line a second.
 */
struct mon_async {
	int		fd;		/* -1 once the other end is gone */
	uint32_t	lost;		/* the monitor's: dropped, not told */
	uint32_t	worst;		/* the monitor's, while lost: worst */
	uint32_t	unsaid;		/* counted since the last log line */
	uint64_t	said_ms;	/* when that line went out */
};

/*
 * The pair, made once, at the monitor's start: SOCK_SEQPACKET,
 * close-on-exec, no descriptor either way; sv[0] the monitor's, shut
 * for reading, sv[1] the compositor's.  The monitor's end polls
 * readable for ever once shut: never put it in a poll set.  0, or -1
 * with errno and nothing open.
 */
int	mon_async_pair(int sv[2]);

/*
 * Fill r, zeroed first: code, object, count, and name (NULL for none).
 * 0, or -1 with the reason in why when the result would not pass
 * mon_async_check, or the name is too long; then r is no record to
 * send.
 */
int	mon_async_pack(struct mon_async_rec *r, uint32_t code,
	    uint32_t object, uint32_t count, const char *name, char *why,
	    size_t whylen);

/*
 * Whether r, as read off the wire, is a record the compositor takes:
 * a code the table has, not a dead end; object a slot + 1
 * (1..MONITOR_MAX_SESSIONS) or ALERT_OBJ_NONE, but for ALERT_LOST a
 * code the table has, not a dead end, and for ALERT_S_GPU a GPU's
 * (alert_gpu_obj_ok); count 1, or at least 1 for
 * ALERT_LOST; name MON_ASYNC_NAME_NONE or a session's name,
 * NUL-terminated and NUL-padded.  0, or -1 with the failed check named
 * in why -- never the name's bytes.
 */
int	mon_async_check(const struct mon_async_rec *r, char *why,
	    size_t whylen);

/* An end of the pair, fd, nothing counted. */
void	mon_async_init(struct mon_async *m, int fd);

/*
 * Send one alert, never waiting: code, object, name (NULL for none), at
 * now, the caller's CLOCK_MONOTONIC in milliseconds.  Any send that
 * fails, a full socket (EAGAIN, ENOBUFS) among them, or a channel
 * already closed, drops the alert and counts it, logged by its code at
 * most once a second.  The compositor gone (EPIPE, ECONNRESET, ENOTCONN)
 * also closes the end, logged once.  An alert that cannot be packed is
 * refused and logged with the reason: a bug.
 */
void	mon_async_raise(struct mon_async *m, uint32_t code, uint32_t object,
	    const char *name, uint64_t now);

/*
 * Each pass of the monitor's loop: while alerts are lost, try one
 * ALERT_LOST, its count the losses and its object the most severe code
 * lost; sent, the count is 0.  One that would not pack (a bug) is said
 * once, its count in the reason, and the count cleared.  And say the
 * drops not yet logged, once a second.
 */
void	mon_async_pass(struct mon_async *m, uint64_t now);

/*
 * The compositor's read, from its end m, at now: up to max records into
 * out, each that passes mon_async_check and carries no descriptor.  One
 * that does not is refused: its descriptor closed, counted, and said with
 * its reason, never its bytes, at most one line a second.  EAGAIN ends
 * the burst.  Any other failed read but EPROTO is the monitor's end gone,
 * as the monitor takes its own (#open-chan): the refusals not yet said
 * are, the end is closed (m->fd -1), and *ended is 1; else 0.  The number
 * taken.  The compositor's end has no pass: a refusal held is said with
 * the next one a second on, or when the end goes.
 */
size_t	mon_async_read(struct mon_async *m, struct mon_async_rec *out,
	    size_t max, uint64_t now, int *ended);

#endif
