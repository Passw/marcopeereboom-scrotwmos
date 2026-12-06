/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
 * A file a session opens in a disposable (bus_msg.h OPEN, FILE_IN;
 * scrotwmos.conf(5), viewer).  The session claims the file's type; the
 * viewer line of that type names the shape, which the session must list
 * (session_disposable), and a start of it is made for the session.  The
 * bytes pass through a relay (wl_relay.h): each OPEN_DATA goes on as a
 * FILE_IN, and each FILE_TAKEN comes back as an OPEN_TAKEN, so no more
 * than BUS_SPAWN_WINDOW is ever held here.  After the last, the shape's
 * program runs with -- and BUS_OPEN_PATH, and OPEN_DONE ends it.
 * Anything else is refused at once, OPEN_DONE BUS_SPAWN_REFUSED, and
 * holds nothing: what the session still sends of it is let go, by id.
 *
 * Each session's opens charge a bucket (bucket.h) by their bytes, and
 * each, refused ones too, at least OPEN_CHARGE_MIN, so a flood of opens
 * is slowed, never counted: a session starts as many disposables as it
 * opens files, at that pace.  Past it they are refused, said and
 * recorded once a burst, with how many (JREC_PACED).
 *
 * A session's user may give a type a handler of their own, before the
 * session's (OPEN_OWN): each such type a viewer line names is said, and
 * the bar shows the sessions that do (open_bar_mark).  The handler is
 * the session's default, not a fence.
 *
 * Everything is recorded in the job record (job_record.h), as a job's:
 * the open, its type, shape and length, every byte, and its end, refused
 * ones too.  With no record, or one broken, no open runs, as no job
 * runs (wl_ctl.c).
 */

#include "bin/swm-wl/wl.h"
#include "bin/swm-wl/wl_relay.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/bucket.h"
#include "lib/libsession/job_record.h"
#include "lib/libsession/session.h"	/* session_now_ms */

#include <err.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(SWM_VIEWER_TYPE_MAX == BUS_OPEN_TYPE_MAX,
    "a viewer line's type fits OPEN's");

/* A session's opens: bytes a second, the burst, the least an open costs. */
#define OPEN_RATE		(64ULL * 1024 * 1024)
#define OPEN_BURST		BUS_OPEN_MAX
#define OPEN_CHARGE_MIN		(16ULL * 1024 * 1024)
_Static_assert(OPEN_CHARGE_MIN <= OPEN_BURST, "an open can be paid");
#define OPEN_OWN_SAID		16

/*
 * A session that opens: its bucket, the newest id it gave (an id at or
 * below it with no open is one ended, its bytes let go), and its last
 * open, which the real keyboard may have it open itself (open_here).
 */
struct open_sess {
	struct wl_list		 link;
	struct bus_session	*bs;
	int64_t			 tokens;
	uint64_t		 stamp;		/* ns */
	uint64_t		 paced;		/* refused past it, not
						 * recorded yet */
	uint64_t		 last_id;
	uint64_t		 here_id;	/* 0 none */
	uint64_t		 here_job;	/* its record's */
	bool			 here_owed;
	int			 own;		/* its user's types, viewed */
	/*
	 * OPEN_DONEs its bus had no room for, in order: its open's, and one
	 * refusal; one more is a session that does not read its bus.
	 */
	struct {
		uint64_t	 id, flags;
	}			 owed[2];
	int			 nowed;
};

struct open_file {
	struct wl_list		 link;
	struct open_sess	*os;		/* its session's */
	struct bus_session	*to;		/* its disposable */
	struct swm_session	*shape;
	uint64_t		 id;		/* the session's */
	uint64_t		 job;		/* the record's */
	uint64_t		 len, got;
	uint64_t		 taken;		/* OPEN_TAKEN owed */
	struct relay		 in;
	bool			 ran;		/* its program was sent */
	int			 ws;		/* its workspace, -1 none */
};

static struct wl_list	open_sessions = { &open_sessions, &open_sessions };
static struct wl_list	open_files = { &open_files, &open_files };

static struct open_sess *
open_sess(struct bus_session *bs, bool make)
{
	struct open_sess	*os;

	wl_list_for_each(os, &open_sessions, link)
		if (os->bs == bs)
			return (os);
	if (!make)
		return (NULL);
	if ((os = calloc(1, sizeof(*os))) == NULL)
		err(1, "open_sess: calloc");
	os->bs = bs;
	os->tokens = (int64_t)OPEN_BURST;
	wl_list_insert(&open_sessions, &os->link);
	return (os);
}

static struct open_file *
open_of(const struct open_sess *os, const struct bus_session *to)
{
	struct open_file	*of;

	wl_list_for_each(of, &open_files, link)
		if ((os != NULL && of->os == os) ||
		    (to != NULL && of->to == to))
			return (of);
	return (NULL);
}

/* The OPEN_DONEs os owes, while its bus has room: 0, or -1 it broke. */
static int
open_answers(struct open_sess *os)
{
	struct bus_msg	msg;
	int		rv;

	while (os->nowed > 0) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_OPEN_DONE;
		msg.hdr.len = sizeof(msg.u.open_done);
		msg.u.open_done.id = os->owed[0].id;
		msg.u.open_done.flags = os->owed[0].flags;
		if ((rv = bus_session_job_send(os->bs, &msg)) == 1)
			return (0);
		if (rv != 0)
			return (-1);
		os->owed[0] = os->owed[1];
		os->nowed--;
	}
	return (0);
}

/*
 * OPEN_DONE of id to os, now or once its bus has room.  A session that
 * owes more than it can hold, or whose bus broke, does not read its bus:
 * it is dropped, here alone, for every caller.
 */
static void
open_answer(struct open_sess *os, uint64_t id, uint64_t flags)
{
	if (os->nowed < (int)(sizeof(os->owed) / sizeof(os->owed[0]))) {
		os->owed[os->nowed].id = id;
		os->owed[os->nowed].flags = flags;
		os->nowed++;
		if (open_answers(os) == 0)
			return;
	}
	bus_session_drop(os->bs, "it does not read its bus");
}

/* The record's end of job: as a job's (wl_ctl.c), why its stop. */
static void
open_record_end(uint64_t job, uint64_t flags, const char *why)
{
	if (why != NULL)
		(void)ctl_rec_putf(job, JREC_STOP, "%s", why);
	(void)ctl_rec_putf(job, JREC_EXIT, "status 0x0 flags 0x%llx%s%s",
	    (unsigned long long)flags, flags & BUS_SPAWN_REFUSED ?
	    " refused" : "", flags & BUS_OPEN_NO_VIEWER ? " no viewer" : "");
}

/*
 * The open ended, why the reason or NULL when its program runs: said,
 * recorded, its session told.  Its disposable, if its program never ran,
 * ends too.  The open is freed.
 */
static void
open_end(struct open_file *of, const char *why)
{
	struct open_sess	*os = of->os;
	uint64_t		 flags = why != NULL ? BUS_SPAWN_REFUSED : 0;

	if (why != NULL)
		warnx("open: %s in %s: %s", os != NULL ?
		    bus_session_name(os->bs) : "-", of->shape->name, why);
	open_record_end(of->job, flags, why);
	if (of->to != NULL && !of->ran)
		session_bus_dispose_end(of->to, "its file did not come");
	if (os != NULL) {
		os->here_id = of->id;
		os->here_job = of->job;
		open_answer(os, of->id, flags);
	}
	relay_free(&of->in);
	wl_list_remove(&of->link);
	free(of);
}

/* The workspace session cs opens a disposable on: the focused one. */
static struct swm_workspace *
open_ws(struct swm_session *cs)
{
	struct swm_region	*r = wscr.base.r_focus;
	struct swm_workspace	*ws;
	int			 i;

	if (r != NULL && r->ws != NULL && ws_spawn_session(r->ws) == cs)
		return (r->ws);
	for (i = 0; i < workspace_limit; i++)
		if ((ws = workspace_lookup(&wscr.base, i)) != NULL &&
		    ws_spawn_session(ws) == cs)
			return (ws);
	return (NULL);
}

/*
 * Whether os may have an open of len bytes now, or a refusal of one
 * (len 0): its bucket charged.  Past it, counted; the first said and
 * recorded with the count once it is paid again.
 */
static bool
open_paid(struct open_sess *os, uint64_t len)
{
	uint64_t	cost = len > OPEN_CHARGE_MIN ? len : OPEN_CHARGE_MIN;

	bucket_refill(&os->tokens, &os->stamp, OPEN_RATE, OPEN_BURST, 0,
	    session_now_ms() * (BUCKET_NS / 1000));
	if (os->tokens < (int64_t)cost) {
		if (os->paced++ == 0)
			warnx("open: %s opens past %llu bytes a second; "
			    "refused till it slows", bus_session_name(os->bs),
			    (unsigned long long)OPEN_RATE);
		return (false);
	}
	os->tokens -= (int64_t)cost;
	if (os->paced > 0) {
		(void)ctl_rec_putf(0, JREC_PACED, "session %s refused %llu",
		    bus_session_name(os->bs), (unsigned long long)os->paced);
		os->paced = 0;
	}
	return (true);
}

/*
 * OPEN: refused, or a start of its viewer's shape made for it.  A
 * refusal holds nothing and pays the least an open costs.  -1 when the
 * session lied.
 */
static int
open_start(struct bus_session *from, const struct bus_open *o)
{
	struct open_sess	*os;
	struct open_file	*of;
	struct swm_session	*cs, *shape = NULL;
	struct swm_workspace	*ws;
	const char		*name, *why = NULL;
	uint64_t		 job, flags = BUS_SPAWN_REFUSED;

	os = open_sess(from, true);
	/* An id in use is answered, and its open left as it is. */
	if ((of = open_of(os, NULL)) != NULL && of->id == o->id) {
		open_answer(os, o->id, BUS_SPAWN_REFUSED);
		return (0);
	}
	if (o->id > os->last_id)
		os->last_id = o->id;
	cs = session_lookup(&wscr.base, bus_session_name(from));
	name = viewer_pick(&wscr.base, o->type);
	if (!ctl_record_ok())
		why = "no job record";
	else if (bus_session_owner(from) != NULL || cs == NULL)
		why = "a disposable opens none";
	else if (of != NULL)
		why = "one open at a time";
	else if (name == NULL) {
		why = "no viewer line for its type";
		flags |= BUS_OPEN_NO_VIEWER;
	}
	if (!open_paid(os, why != NULL ? 0 : o->len)) {
		open_answer(os, o->id, BUS_SPAWN_REFUSED);
		return (0);
	}
	job = ctl_record_id();
	if (ctl_rec_putf(job, JREC_JOB, "open session %s type %s shape %s "
	    "len %llu", bus_session_name(from), o->type,
	    name != NULL ? name : "-", (unsigned long long)o->len) != 0 &&
	    why == NULL)
		why = "no job record";
	if (why != NULL) {
		warnx("open: %s, type %s: refused, %s",
		    bus_session_name(from), o->type, why);
		if (ctl_record_ok())
			open_record_end(job, flags, why);
		os->here_id = o->id;
		os->here_job = ctl_record_ok() ? job : 0;
		open_answer(os, o->id, flags);
		return (0);
	}
	ws = open_ws(cs);
	warnx("open: %s, type %s, %llu bytes, in %s", cs->name, o->type,
	    (unsigned long long)o->len, name);
	if ((of = calloc(1, sizeof(*of))) == NULL)
		err(1, "open_start: calloc");
	of->os = os;
	of->id = o->id;
	of->job = job;
	of->len = o->len;
	of->ws = ws != NULL ? ws->idx : -1;
	wl_list_insert(&open_files, &of->link);
	of->to = disposable_launch(&wscr.base, cs, name, &shape);
	/* A shape the session does not list, or a start that failed. */
	of->shape = shape != NULL ? shape : cs;
	if (of->to == NULL)
		open_end(of, "its disposable did not start");
	return (0);
}

/*
 * What waits goes: the bytes held to the disposable, as far as its bus
 * takes them, then the last and its program; OPEN_TAKEN to the session.
 * -1 when the session must be dropped.
 */
static int
open_push(struct open_file *of)
{
	struct bus_msg	 msg;
	const uint8_t	*data;
	size_t		 n;
	int		 rv;

	while (of->to != NULL && relay_ready(&of->in)) {
		if (bus_session_minor(of->to) != 0 &&
		    bus_session_minor(of->to) < BUS_MINOR_OPEN) {
			open_end(of, "its disposable takes no file");
			return (-1);
		}
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_FILE_IN;
		msg.hdr.len = sizeof(msg.u.file_in);
		msg.u.file_in.id = of->job;
		msg.u.file_in.n = n = relay_next(&of->in, &data);
		memcpy(msg.u.file_in.data, data, n);
		if ((rv = bus_session_job_send(of->to, &msg)) == 1)
			break;
		if (rv != 0) {
			open_end(of, "its disposable's bus failed");
			return (-1);
		}
		relay_sent(&of->in, n);
	}
	if (of->taken > 0 && of->os != NULL) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_OPEN_TAKEN;
		msg.hdr.len = sizeof(msg.u.open_taken);
		msg.u.open_taken.id = of->id;
		msg.u.open_taken.n = of->taken;
		if ((rv = bus_session_job_send(of->os->bs, &msg)) == 0)
			of->taken = 0;
		else if (rv < 0) {
			bus_session_drop(of->os->bs, "its bus broke");
			of->os = NULL;
		}
	}
	if (of->in.closed && of->in.flight == 0 && of->taken == 0) {
		if (disposable_run(of->to, of->shape, of->ws >= 0 ?
		    workspace_lookup(&wscr.base, of->ws) : NULL,
		    BUS_OPEN_PATH) != 0)
			open_end(of, "its program did not start");
		else {
			of->ran = true;
			open_end(of, NULL);
		}
		return (-1);
	}
	return (0);
}

/* OPEN_DATA: n bytes, or the last; -1 when the session lied. */
static int
open_data(struct bus_session *from, const struct bus_spawn_data *d)
{
	struct open_sess	*os = open_sess(from, false);
	struct open_file	*of = open_of(os, NULL);

	/* An open ended, refused or done: what still comes of it goes. */
	if (os != NULL && (of == NULL || of->id != d->id) &&
	    d->id <= os->last_id)
		return (0);
	if (of == NULL || of->id != d->id || d->n > of->len - of->got ||
	    of->in.flight + of->taken + relay_held(&of->in) + d->n >
	    BUS_SPAWN_WINDOW) {
		warnx("session %s: an OPEN_DATA it may not send",
		    bus_session_name(from));
		return (-1);
	}
	/* A file that changed under it, cut short: never opened. */
	if (d->n == 0 && of->got != of->len) {
		(void)ctl_rec_put(of->job, JREC_STDIN, NULL, 0);
		open_end(of, "its file came short");
		return (0);
	}
	if (ctl_rec_put(of->job, JREC_STDIN, d->data, (size_t)d->n) != 0) {
		open_end(of, "the job record cannot be written");
		return (0);
	}
	if (relay_put(&of->in, d->data, (size_t)d->n) != 0)
		return (-1);
	of->got += d->n;
	(void)open_push(of);
	return (0);
}

/* FILE_TAKEN: what the disposable wrote; -1 when it lied. */
static int
open_taken(struct bus_session *to, const struct bus_spawn_taken *t)
{
	struct open_file	*of = open_of(NULL, to);

	if (of == NULL || t->id != of->job ||
	    relay_taken(&of->in, t->n) != 0) {
		warnx("session %s: a FILE_TAKEN it was owed none of",
		    bus_session_name(to));
		return (-1);
	}
	of->taken += t->n;
	/* Its session's own bus, broken or full, is its own reader's. */
	(void)open_push(of);
	return (0);
}

/*
 * OPEN_OWN: a type the session's user opens with a handler of their own.
 * One a viewer line names is said, and counted for the bar.
 */
static void
open_own(struct bus_session *bs, const struct bus_open *o)
{
	struct open_sess	*os = open_sess(bs, true);
	const char		*name = viewer_pick(&wscr.base, o->type);

	if (name == NULL)
		return;
	/* Said up to OPEN_OWN_SAID times a session; the bar says the rest. */
	if (os->own < OPEN_OWN_SAID)
		warnx("open: %s's user opens %s with a handler of their own, "
		    "not in %s", bus_session_name(bs), o->type, name);
	if (os->own++ == 0)
		bar_update();
}

const char *
open_bar_mark(void)
{
	static char		 mark[32];
	const struct open_sess	*os;
	int			 n = 0;

	wl_list_for_each(os, &open_sessions, link)
		if (os->own > 0)
			n++;
	if (n == 0)
		return ("");
	(void)snprintf(mark, sizeof(mark), "own %d", n);
	return (mark);
}

int
open_session_msg(struct bus_session *bs, const struct bus_msg *msg)
{
	struct open_file	*of;

	switch (msg->hdr.type) {
	case BUS_MSG_OPEN:
		if (bus_msg_validate_open(&msg->u.open) != 0)
			break;
		return (open_start(bs, &msg->u.open));
	case BUS_MSG_OPEN_DATA:
		if (bus_msg_validate_spawn_in(&msg->u.open_data) != 0)
			break;
		return (open_data(bs, &msg->u.open_data));
	case BUS_MSG_FILE_FAILED:
		if (bus_msg_validate_spawn_id(&msg->u.file_failed) != 0)
			break;
		if ((of = open_of(NULL, bs)) == NULL ||
		    of->job != msg->u.file_failed.id)
			return (-1);
		open_end(of, "its disposable could not write it");
		return (0);
	case BUS_MSG_OPEN_OWN:
		if (bus_msg_validate_open_own(&msg->u.open_own) != 0)
			break;
		open_own(bs, &msg->u.open_own);
		return (0);
	default:
		if (bus_msg_validate_spawn_taken(&msg->u.file_taken) != 0)
			break;
		return (open_taken(bs, &msg->u.file_taken));
	}
	warnx("session %s: a bad %s", bus_session_name(bs),
	    bus_msg_type_name(msg->hdr.type));
	return (-1);
}

int
open_session_owed(const struct bus_session *bs)
{
	const struct open_file	*of;
	const struct open_sess	*os;

	wl_list_for_each(of, &open_files, link)
		if ((of->to == bs && relay_ready(&of->in)) ||
		    (of->os != NULL && of->os->bs == bs && of->taken > 0))
			return (1);
	wl_list_for_each(os, &open_sessions, link)
		if (os->bs == bs && (os->here_owed || os->nowed > 0))
			return (1);
	return (0);
}

/* OPEN_HERE to os, owed: 0, 1 no room yet, -1 its bus broke. */
static int
open_here_send(struct open_sess *os)
{
	struct bus_msg	msg;
	int		rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OPEN_HERE;
	msg.hdr.len = sizeof(msg.u.open_here);
	msg.u.open_here.id = os->here_id;
	if ((rv = bus_session_job_send(os->bs, &msg)) == 0)
		os->here_owed = false;
	return (rv);
}

void
open_session_drain(struct bus_session *bs)
{
	struct open_file	*of, *tmp;
	struct open_sess	*os;

	wl_list_for_each_safe(of, tmp, &open_files, link)
		if (of->to == bs || (of->os != NULL && of->os->bs == bs))
			(void)open_push(of);
	if ((os = open_sess(bs, false)) != NULL) {
		(void)open_answers(os);
		if (os->here_owed)
			(void)open_here_send(os);
	}
}

void
open_session_gone(struct bus_session *bs)
{
	struct open_file	*of, *tmp;
	struct open_sess	*os = open_sess(bs, false);

	wl_list_for_each_safe(of, tmp, &open_files, link) {
		if (os != NULL && of->os == os) {
			of->os = NULL;
			open_end(of, "its session went away");
		} else if (of->to == bs) {
			of->to = NULL;
			open_end(of, "its disposable went away");
		}
	}
	if (os != NULL) {
		wl_list_remove(&os->link);
		free(os);
		bar_update();
	}
}

/*
 * The real keyboard's open_here: the focused workspace's session opens
 * its last file itself, the one a disposable took or none would.  Only
 * the keyboard reaches this; no message of a session does.
 */
void
open_here(void)
{
	struct swm_region	*r = wscr.base.r_focus;
	struct swm_session	*cs;
	struct bus_session	*bs;
	struct open_sess	*os;

	if (r == NULL || r->ws == NULL || (cs = ws_spawn_session(r->ws)) ==
	    NULL || (bs = bus_session_for_name(cs->name)) == NULL ||
	    (os = open_sess(bs, false)) == NULL || os->here_id == 0) {
		warnx("open_here: this workspace's session has no file to "
		    "open");
		return;
	}
	warnx("open_here: %s opens its file itself", cs->name);
	if (os->here_job != 0)
		(void)ctl_rec_putf(os->here_job, JREC_HERE, "session %s",
		    cs->name);
	os->here_owed = true;
	(void)open_here_send(os);
}
