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
 * The control socket: $XDG_RUNTIME_DIR/ctl, the compositor's, where a
 * program of its own uid in the host session -- scrotwmctl(1) -- lists
 * the sessions that take jobs (session_jobs), spawns a job in one and
 * stops it.  With no such session there is no socket.  A job is a
 * SPAWN_JOB (bus_msg.h) by the keyboard's route (session_spawn_bus), a
 * session that is down started again: its words, which the client sent
 * in CTL_ARGs, go to the session in SPAWN_ARGs; its stdin goes as
 * SPAWN_IN; its stdout and stderr come back as SPAWN_OUT and its end as
 * SPAWN_EXIT, each passed to the client that asked.  A client that goes
 * stops its jobs.
 *
 * A program of the same uid can pose as any client, so the uid lets a
 * client in and no more.  Its first request for the sessions or a job
 * is held, and nothing more of it read, until the user approves it from
 * a real keyboard: ctl_clients (MOD+Shift+u) lists the clients, each
 * its pid and uid as the kernel says (SO_PEERCRED), its program as
 * /proc/pid/exe named it at the connect -- a hint: a program of the uid
 * can change what it runs -- never as it says, and what it asks; the
 * list's Enter approves one that waits, its Delete refuses one or
 * revokes one approved (ctl_keyboard_decide), its jobs stopped and each
 * stop recorded as the revocation's.  On the appliance only a kept
 * keyboard decides (ctl_act_needs).  ctl_revoke (MOD+Shift+f)
 * revokes every approval at once (ctl_revoke_all).  No client
 * approves, its own connection or another: a program's keyboard does
 * neither.  A refusal or a revocation closes the client, its jobs
 * stopped.  The approval is that connection's alone, each new one waits
 * again.  scrotwmctl waiting lists the clients that wait (CTL_WAITS).
 * Every decision is logged and recorded.  While one waits the bar says
 * "jobs?"; while approved clients are connected, "jobs N, M in": the
 * jobs that run and the clients approved (ctl_bar_mark).
 *
 * Nothing here waits, and nothing is capped or dropped: each side holds
 * at most BUS_SPAWN_WINDOW of a job's stdin and of its output, and a
 * side that has not taken it holds the other back.  The socket and each
 * client are nonblocking; what a client is sent waits in its
 * connection's queue (bus_conn_queue).  A job's output is held here, one
 * window, and passed on as the client's queue has room; what is passed
 * goes back to the session as SPAWN_OUT_TAKEN, and only then does the
 * session send more: a client that does not read holds its own jobs and
 * no one else's.  A job's stdin is held here, one window, while the
 * client sends it; a client one of whose jobs holds a full window is not
 * read.  It goes to the session as its window has room (SPAWN_IN_TAKEN),
 * a chunk only while half of the session's queue is free
 * (bus_session_job_send), so the screen and the keys keep their room.
 * And a session's SPAWN_OUT, SPAWN_IN_TAKEN and SPAWN_EXIT are its own
 * word, untrusted: an id this compositor did not give that session, more
 * than its window, or a bad one, ends the session (ctl_session_msg).
 *
 * Everything is recorded (job_record.h): each client, approval, refusal
 * and drop; each job, who asked for it and in which session, its words,
 * every byte of its stdin, stdout and stderr, each stop and its end.  A
 * byte is recorded before it is passed on.  With no record there is no
 * socket; a record that cannot be written stops every job, and none
 * runs again.
 */

#include "bin/swm-wl/wl.h"
#include "bin/swm-wl/wl_relay.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_ctl.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/job_record.h"
#include "lib/libsession/session.h"	/* session_now_ms */

#include <sys/socket.h>

#include <err.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CTL_WAITING_MAX		8		/* clients not yet approved */
#define CTL_BURST		64		/* requests a wakeup */
#define CTL_KILL_MS		5000		/* TERM, then KILL, an orphan */
#define CTL_READ_BURST		256		/* record entries a wakeup */
/*
 * A shape's start's end: what it wrote, packed (bin/scrotwmd/guest.c),
 * sparse files as such (-S): what it holds is the start's memory's.
 */
#define CTL_PACK_ARGC		6
static const char		 ctl_pack_words[] =
    "tar\0-C\0/.writes\0-Scf\0-\0.";
_Static_assert(BUS_CTL_READ_KIND_MAX == JREC_KIND_MAX,
    "a CTL_READ's kind is a record's");
#define CTL_MARK_MAX		96	/* "jobs N, M in", or "save a > b" */
/* A pipe that moves no byte this long has stalled, and stops. */
#define CTL_STALL_MS		30000

struct ctl_client;

struct ctl_job {
	uint64_t		 id;
	struct bus_session	*bs;		/* NULL: its session gone */
	struct ctl_client	*cl;		/* NULL: its client gone */
	bool			 owns_bs;	/* bs was started for it */
	uint64_t		 files_of;	/* packs that job's start */

	/*
	 * Its words, argc of them, sent to the session from words_off on,
	 * after its SPAWN_JOB (started); freed once all are sent.
	 */
	char			*words;
	size_t			 words_off, words_len;
	uint64_t		 argc;
	bool			 started;

	struct relay		 in;		/* its stdin (wl_relay.h) */

	/*
	 * Its stdout and stderr held, out[0] and out[1], each
	 * buf[off..len); what the client was passed and the session not yet
	 * told (SPAWN_OUT_TAKEN).
	 */
	struct {
		uint8_t		*buf;
		size_t		 off, len;
	}			 out[2];
	uint64_t		 out_taken;

	int			 stops;		/* asked for */
	int			 stops_owed;	/* not yet on the bus */
	uint64_t		 term_ms;	/* its TERM went then */
	bool			 timed_out;	/* its shape's timeout */

	bool			 exited;
	struct bus_spawn_exit	 exit;
	struct wl_list		 link;		/* ctl_jobs */

	/*
	 * A job its session runs itself (SPAWN_OWN): what, 0 none, and its
	 * name.  A pipe of two (ctl_pipe): the source's output feeds the
	 * sink's stdin, at most cap bytes, fed so far; each moved then; verb
	 * what the keyboard asked.  Linked while both run.
	 */
	uint64_t		 own;
	char			 own_name[BUS_OWN_NAME_MAX];
	struct ctl_job		*feeds, *fed_by;
	uint64_t		 cap, fed, moved_ms;
	const char		*verb;
	/*
	 * What its partner's end owes it, done on the loop's next pass
	 * (ctl_settle), never while a caller holds either: its stdin's end,
	 * or a stop and why.
	 */
	bool			 end_owed;
	const char		*stop_owed;
};

struct ctl_client {
	struct bus_conn		 conn;
	int			 fd;
	uint64_t		 id;		/* CTL_WAIT's: never reused */
	pid_t			 pid;		/* SO_PEERCRED's */
	uid_t			 uid;		/* SO_PEERCRED's, as checked */
	char			 exe[BUS_CTL_EXE_MAX];	/* /proc/pid/exe */
	bool			 approved;
	bool			 waits;		/* held: not read */
	struct bus_msg		 held;		/* the request that waits */
	char			*words;		/* CTL_ARGs, for its SPAWN */
	size_t			 words_len;
	/* A CTL_READ of the record: at rd_off, rd_left of a match's data. */
	bool			 rd;
	uint64_t		 rd_job;
	char			 rd_kind[BUS_CTL_READ_KIND_MAX];
	off_t			 rd_off;
	size_t			 rd_left;
	struct wl_event_source	*source;
	uint32_t		 mask;
	struct wl_list		 link;		/* ctl_clients */
};

static struct wl_display	*ctl_dpy;
static int			 ctl_fd = -1;
static char			 ctl_path[BUS_CTL_PATH_MAX];
static struct wl_event_source	*ctl_source, *ctl_timer, *ctl_idle;
/* Empty, not zero, from the start: walked whether ctl_start ran or not. */
static struct wl_list		 ctl_clients = { &ctl_clients, &ctl_clients };
static struct wl_list		 ctl_jobs = { &ctl_jobs, &ctl_jobs };
static uint64_t			 ctl_next_id = 1;
static uint64_t			 ctl_next_client = 1;
/* What the bar last showed: a change redraws it. */
static char			 ctl_mark_was[CTL_MARK_MAX];
/* The job record; broken once a write of it failed. */
static struct jrec		 ctl_rec = { .fd = -1 };
static bool			 ctl_rec_broken;

static void	ctl_client_flush(struct ctl_client *);
static void	ctl_timer_arm(void);
static void	ctl_client_watch(struct ctl_client *);
static void	ctl_read_pump(struct ctl_client *);
static void	ctl_job_pack(struct ctl_job *);
static bool	ctl_job_timed(const struct ctl_job *);
static void	ctl_shown(void);
static int	ctl_timer_make(struct wl_event_loop *);
static void	ctl_settle_later(void);
static int	ctl_job_request(struct ctl_client *, const struct bus_msg *);

static struct ctl_job *
ctl_job_find(uint64_t id)
{
	struct ctl_job	*job;

	wl_list_for_each(job, &ctl_jobs, link)
		if (job->id == id)
			return (job);
	return (NULL);
}

int
ctl_record_open(const char *path)
{
	return (jrec_open(&ctl_rec, path, "swm-wl"));
}

/*
 * A write of the record's that failed (rv -1): it is broken, said once;
 * then every job is stopped from the timer (ctl_timer_fired) and none
 * runs.  rv back.
 */
static int
ctl_rec_done(int rv)
{
	if (rv != 0 && !ctl_rec_broken) {
		ctl_rec_broken = true;
		warnx("ctl: the job record cannot be written: every job "
		    "stopped, and none runs");
		ctl_timer_arm();
	}
	return (rv);
}

/* One entry of the record: 0, or -1 once it is broken. */
int
ctl_rec_put(uint64_t job, const char *kind, const void *data, size_t len)
{
	return (ctl_rec_done(ctl_rec_broken ? -1 :
	    jrec_put(&ctl_rec, job, kind, data, len)));
}

/* A line of the record (ctl_rec_put). */
int
ctl_rec_putf(uint64_t job, const char *kind, const char *fmt, ...)
{
	va_list	ap;
	int	rv = -1;

	va_start(ap, fmt);
	if (!ctl_rec_broken)
		rv = jrec_vputf(&ctl_rec, job, kind, fmt, ap);
	va_end(ap);
	return (ctl_rec_done(rv));
}

bool
ctl_record_ok(void)
{
	return (ctl_rec.fd >= 0 && !ctl_rec_broken);
}

uint64_t
ctl_record_id(void)
{
	return (ctl_next_id++);
}

/* The job's output held, stdout and stderr. */
static size_t
ctl_job_held(const struct ctl_job *job)
{
	return (job->out[0].len - job->out[0].off +
	    job->out[1].len - job->out[1].off);
}

/* The job's output let go: what it held, taken. */
static void
ctl_job_out_free(struct ctl_job *job)
{
	int	i;

	job->out_taken += ctl_job_held(job);
	for (i = 0; i < 2; i++) {
		free(job->out[i].buf);
		job->out[i].buf = NULL;
		job->out[i].off = job->out[i].len = 0;
	}
}

static void
ctl_job_free(struct ctl_job *job)
{
	wl_list_remove(&job->link);
	free(job->words);
	relay_free(&job->in);
	ctl_job_out_free(job);
	free(job);
}

static void	ctl_job_over(struct ctl_job *, const struct bus_spawn_exit *);

/*
 * The job ends without its session's word: refused if its session never
 * had it, else lost.  It may be freed.
 */
static void
ctl_job_end(struct ctl_job *job)
{
	struct bus_spawn_exit	e;

	memset(&e, 0, sizeof(e));
	e.id = job->id;
	e.flags = job->started ? BUS_SPAWN_LOST : BUS_SPAWN_REFUSED;
	ctl_job_over(job, &e);
}

/*
 * One message of the job to its session: 0 sent, 1 no room yet, -1 the
 * session takes no job, or broke; the job then ends (ctl_job_end).
 */
static int
ctl_job_send(struct ctl_job *job, const struct bus_msg *msg)
{
	int	rv;

	if ((rv = bus_session_job_send(job->bs, msg)) != -1)
		return (rv);
	ctl_job_end(job);
	return (-1);
}

/* Whether the job has stdin to send now: held, and room in its window. */
static bool
ctl_job_in_ready(const struct ctl_job *job)
{
	return (job->words == NULL && relay_ready(&job->in));
}

/*
 * What the job owes its session, while the bus has room: its SPAWN_JOB
 * and words, its stops, the output its client took, its stdin, its
 * stdin's end.  The rest when the bus drains (ctl_session_drain).  0, or
 * -1 when the job ended (and may be freed).
 */
static int
ctl_job_push(struct ctl_job *job)
{
	struct bus_msg	 msg;
	const uint8_t	*in;
	size_t		 n;
	int		 rv;

	if (job->bs == NULL || job->exited)
		return (0);
	if (!job->started) {
		memset(&msg, 0, sizeof(msg));
		if (job->own != 0) {
			msg.hdr.type = BUS_MSG_SPAWN_OWN;
			msg.hdr.len = sizeof(msg.u.spawn_own);
			msg.u.spawn_own.id = job->id;
			msg.u.spawn_own.what = job->own;
			memcpy(msg.u.spawn_own.name, job->own_name,
			    sizeof(msg.u.spawn_own.name));
		} else {
			msg.hdr.type = BUS_MSG_SPAWN_JOB;
			msg.hdr.len = sizeof(msg.u.spawn_job);
			msg.u.spawn_job.id = job->id;
			msg.u.spawn_job.argc = job->argc;
			msg.u.spawn_job.len = job->words_len;
		}
		if ((rv = ctl_job_send(job, &msg)) != 0)
			return (rv == -1 ? -1 : 0);
		job->started = true;
	}
	while (job->words != NULL) {
		n = job->words_len - job->words_off;
		if (n > BUS_SPAWN_CHUNK)
			n = BUS_SPAWN_CHUNK;
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN_ARG;
		msg.hdr.len = sizeof(msg.u.spawn_arg);
		msg.u.spawn_arg.id = job->id;
		msg.u.spawn_arg.n = n;
		memcpy(msg.u.spawn_arg.data, job->words + job->words_off, n);
		if ((rv = ctl_job_send(job, &msg)) != 0)
			return (rv == -1 ? -1 : 0);
		if ((job->words_off += n) == job->words_len) {
			free(job->words);
			job->words = NULL;
		}
	}
	while (job->stops_owed > 0) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN_STOP;
		msg.hdr.len = sizeof(msg.u.spawn_stop);
		msg.u.spawn_stop.id = job->id;
		if ((rv = ctl_job_send(job, &msg)) != 0)
			return (rv == -1 ? -1 : 0);
		job->stops_owed--;
	}
	if (job->out_taken > 0) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN_OUT_TAKEN;
		msg.hdr.len = sizeof(msg.u.spawn_out_taken);
		msg.u.spawn_out_taken.id = job->id;
		msg.u.spawn_out_taken.n = job->out_taken;
		if ((rv = ctl_job_send(job, &msg)) != 0)
			return (rv == -1 ? -1 : 0);
		job->out_taken = 0;
	}
	while (ctl_job_in_ready(job)) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN_IN;
		msg.hdr.len = sizeof(msg.u.spawn_in);
		msg.u.spawn_in.id = job->id;
		msg.u.spawn_in.n = n = relay_next(&job->in, &in);
		memcpy(msg.u.spawn_in.data, in, n);
		if ((rv = ctl_job_send(job, &msg)) != 0)
			return (rv == -1 ? -1 : 0);
		relay_sent(&job->in, n);
	}
	return (0);
}

/*
 * The job's group signalled: TERM, KILL the next time (scrotwmd), why
 * recorded.  A job its session was never sent ends here, refused.
 */
static void
ctl_job_stop(struct ctl_job *job, const char *why)
{
	if (job->exited || job->stops >= 2)
		return;
	(void)ctl_rec_putf(job->id, JREC_STOP, "%s", why);
	if (!job->started) {
		ctl_job_end(job);
		return;
	}
	if (job->stops++ == 0)
		job->term_ms = session_now_ms();
	job->stops_owed++;
	(void)ctl_job_push(job);
}

/*
 * The pack of job of's start, at its end: what the VM wrote (the
 * guest's /.writes, read-only) as a tar on stdout, a job of no client's
 * in the same start.  Its stdout is recorded as of's JREC_FILES; it owns
 * the start now, and ends it at its own end.  One that cannot be made
 * ends the start at once.
 */
static void
ctl_job_pack(struct ctl_job *of)
{
	struct ctl_job		*job;
	struct bus_session	*bs = of->bs;

	of->owns_bs = false;
	if ((job = calloc(1, sizeof(*job))) == NULL ||
	    (job->words = malloc(sizeof(ctl_pack_words))) == NULL) {
		free(job);
		session_bus_dispose_end(bs, "its job ended, no pack");
		return;
	}
	job->id = ctl_next_id++;
	if (ctl_rec_putf(job->id, JREC_JOB, "pack of job %llu as %s argc %d",
	    (unsigned long long)of->id, bus_session_name(bs),
	    CTL_PACK_ARGC) != 0 || ctl_rec_put(job->id, JREC_WORDS,
	    ctl_pack_words, sizeof(ctl_pack_words)) != 0) {
		free(job->words);
		free(job);
		session_bus_dispose_end(bs, "its job ended, no pack");
		return;
	}
	memcpy(job->words, ctl_pack_words, sizeof(ctl_pack_words));
	job->words_len = sizeof(ctl_pack_words);
	job->argc = CTL_PACK_ARGC;
	job->bs = bs;
	job->owns_bs = true;
	job->files_of = of->id;
	job->in.end = true;
	warnx("ctl: job %llu packs what job %llu's %s wrote",
	    (unsigned long long)job->id, (unsigned long long)of->id,
	    bus_session_name(bs));
	wl_list_insert(ctl_jobs.prev, &job->link);
	(void)ctl_job_push(job);
}

/*
 * The job is over: freed, or its client told once its output is sent,
 * when its socket is writable (ctl_client_flush).
 */
static void
ctl_job_over(struct ctl_job *job, const struct bus_spawn_exit *e)
{
	struct ctl_job	*o;
	bool		 fine = e->status == 0 && e->flags == 0;

	job->exited = true;
	job->exit = *e;
	if (job->timed_out)
		job->exit.flags |= BUS_SPAWN_TIMEOUT;
	/*
	 * A pipe's source over: its sink's stdin ends, or, failed, its sink
	 * stops.  Its sink over: the source, if it still runs, stops.
	 */
	if ((o = job->feeds) != NULL) {
		job->feeds = o->fed_by = NULL;
		if (fine)
			o->end_owed = true;
		else
			o->stop_owed = "its source failed";
		ctl_settle_later();
	} else if ((o = job->fed_by) != NULL) {
		job->fed_by = o->feeds = NULL;
		o->stop_owed = "its sink ended";
		ctl_settle_later();
	}
	if (job->verb != NULL && job->own >= BUS_OWN_FILE_IN && !fine)
		warnx("%s: failed", job->verb);
	else if (job->verb != NULL && job->own >= BUS_OWN_FILE_IN)
		warnx("%s: %llu bytes into %s%s", job->verb,
		    (unsigned long long)job->fed, job->own == BUS_OWN_FILE_IN ?
		    BUS_OWN_DIR "/" : "its selection", job->own_name);
	/*
	 * A disposable started for it ends with it, not with a get of it:
	 * once its writes are packed, when it ran; else now.
	 */
	if (job->owns_bs && job->bs != NULL) {
		if (job->files_of == 0 && !(job->exit.flags &
		    (BUS_SPAWN_REFUSED | BUS_SPAWN_LOST)))
			ctl_job_pack(job);
		else
			session_bus_dispose_end(job->bs, "its job ended");
	}
	(void)ctl_rec_putf(job->id, JREC_EXIT, "status 0x%llx flags "
	    "0x%llx%s%s%s", (unsigned long long)job->exit.status,
	    (unsigned long long)job->exit.flags,
	    job->exit.flags & BUS_SPAWN_REFUSED ? " refused" : "",
	    job->exit.flags & BUS_SPAWN_LOST ? " lost" : "",
	    job->exit.flags & BUS_SPAWN_TIMEOUT ? " timeout" : "");
	job->bs = NULL;
	if (job->cl == NULL)
		ctl_job_free(job);
	else
		ctl_client_watch(job->cl);
}

/*
 * What a pipe's ended partner owes each job, done here, on the loop's
 * idle pass: a stop, or its stdin's end.  Each may end and free its own
 * job, and none other: the pair is unlinked already.
 */
static void
ctl_settle(void *data)
{
	struct ctl_job	*job, *tmp;
	const char	*why;

	(void)data;
	ctl_idle = NULL;
	wl_list_for_each_safe(job, tmp, &ctl_jobs, link) {
		if ((why = job->stop_owed) != NULL) {
			job->stop_owed = NULL;
			job->end_owed = false;
			ctl_job_stop(job, why);
		} else if (job->end_owed) {
			job->end_owed = false;
			if (relay_put(&job->in, NULL, 0) == 0)
				(void)ctl_job_push(job);
			else
				ctl_job_stop(job, "its stdin cannot end");
		}
	}
	ctl_timer_arm();
}

static void
ctl_settle_later(void)
{
	if (ctl_idle == NULL)
		ctl_idle = wl_event_loop_add_idle(wl_display_get_event_loop(
		    wl_dpy), ctl_settle, NULL);
}

/* A job its client left: stopped, its output let go, freed at its end. */
static void
ctl_job_orphan(struct ctl_job *job)
{
	ctl_job_out_free(job);
	job->cl = NULL;
	if (job->exited) {
		ctl_job_free(job);
		return;
	}
	/* Its TERM now, or the one its client asked for stands. */
	if (job->stops == 0)
		ctl_job_stop(job, "its client left");
	else
		(void)ctl_job_push(job);
	ctl_timer_arm();
}

/*
 * Whether the timer times job's stop: an orphan (its client left), or a
 * pack, which has none, once stopped; any job once the record is
 * broken; one its shape's session_timeout ended.
 */
static bool
ctl_job_timed(const struct ctl_job *job)
{
	return ((job->cl == NULL && (job->files_of == 0 || job->stops > 0)) ||
	    ctl_rec_broken || job->timed_out);
}

/* When the timer next acts on job, now or later, by ctl_job_timed. */
static uint64_t
ctl_job_due(const struct ctl_job *job, uint64_t now)
{
	if (job->own != 0 && job->stops == 0 && !ctl_rec_broken)
		return (job->moved_ms + CTL_STALL_MS);
	return (job->stops == 0 ? now : job->term_ms + CTL_KILL_MS);
}

/*
 * The timer at the soonest orphan's KILL: CTL_KILL_MS after its TERM.
 * Each orphan has its own; none is pushed back by another's.  Once the
 * record is broken, every job is timed so: its TERM now, its KILL after;
 * and so is a job its shape's session_timeout ended.
 */
static void
ctl_timer_arm(void)
{
	struct ctl_job	*job;
	uint64_t	 now = session_now_ms(), due = 0, at;

	if (ctl_timer == NULL)
		return;
	wl_list_for_each(job, &ctl_jobs, link) {
		if (!ctl_job_timed(job) || job->exited || job->stops >= 2)
			continue;
		at = ctl_job_due(job, now);
		if (due == 0 || at < due)
			due = at;
	}
	(void)wl_event_source_timer_update(ctl_timer, due == 0 ? 0 :
	    due <= now ? 1 : (int)(due - now));
}

/* An orphan its TERM did not end gets KILL. */
static int
ctl_timer_fired(void *data)
{
	struct ctl_job	*job, *tmp;
	uint64_t	 now = session_now_ms();

	(void)data;
	wl_list_for_each_safe(job, tmp, &ctl_jobs, link) {
		if (!ctl_job_timed(job) || job->exited ||
		    ctl_job_due(job, now) > now)
			continue;
		if (job->stops == 0)
			ctl_job_stop(job, job->own != 0 && !ctl_rec_broken ?
			    "it stalled" : "the job record cannot be written");
		else if (job->stops == 1 && now - job->term_ms >= CTL_KILL_MS)
			ctl_job_stop(job, "its TERM did not end it");
	}
	ctl_timer_arm();
	return (0);
}

/* The client closed, its jobs orphaned; said by the caller. */
static void
ctl_client_free(struct ctl_client *cl)
{
	struct ctl_job	*job, *tmp;

	wl_list_for_each_safe(job, tmp, &ctl_jobs, link)
		if (job->cl == cl)
			ctl_job_orphan(job);
	if (cl->source != NULL)
		wl_event_source_remove(cl->source);
	bus_conn_close(&cl->conn);
	close(cl->fd);
	wl_list_remove(&cl->link);
	free(cl->words);
	free(cl);
}

/* The client closed, said, recorded, and the bar told. */
static void
ctl_client_drop(struct ctl_client *cl, const char *why)
{
	warnx("ctl: client %llu, pid %d (%s), dropped: %s",
	    (unsigned long long)cl->id, (int)cl->pid, cl->exe, why);
	(void)ctl_rec_putf(0, JREC_DROP, "client %llu pid %d exe %s: %s",
	    (unsigned long long)cl->id, (int)cl->pid, cl->exe, why);
	ctl_client_free(cl);
	ctl_shown();
}

/* The jobs not over: what "jobs N" counts, orphans that still run too. */
static int
ctl_running(void)
{
	struct ctl_job	*job;
	int		 n = 0;

	wl_list_for_each(job, &ctl_jobs, link)
		if (!job->exited)
			n++;
	return (n);
}

const char *
ctl_bar_mark(void)
{
	static char		 mark[CTL_MARK_MAX];
	struct ctl_client	*cl;
	struct ctl_job		*job;
	int			 in = 0;

	wl_list_for_each(cl, &ctl_clients, link) {
		if (cl->waits)
			return ("jobs?");
		if (cl->approved)
			in++;
	}
	/* A pipe out of a disposable, while it runs: from where to where. */
	wl_list_for_each(job, &ctl_jobs, link)
		if (job->feeds != NULL && job->bs != NULL &&
		    job->feeds->bs != NULL) {
			(void)snprintf(mark, sizeof(mark), "%s %s > %s",
			    job->own == BUS_OWN_FILE_OUT ? "save" : "copy",
			    bus_session_name(job->bs),
			    bus_session_name(job->feeds->bs));
			return (mark);
		}
	if (in == 0)
		return ("");
	(void)snprintf(mark, sizeof(mark), "jobs %d, %d in", ctl_running(),
	    in);
	return (mark);
}

/*
 * The bar redrawn when what it shows of the clients changed: not on each
 * chunk of a job's output.  The keyboard's list of them, if open, too.
 */
static void
ctl_shown(void)
{
	const char	*mark = ctl_bar_mark();

	panel_ctl_changed();
	if (strcmp(mark, ctl_mark_was) == 0)
		return;
	(void)strlcpy(ctl_mark_was, mark, sizeof(ctl_mark_was));
	bar_update();
}

/* One message to the client: 0, or -1 when it would not fit (drop it). */
static int
ctl_send(struct ctl_client *cl, const struct bus_msg *msg)
{
	return (bus_conn_queue(&cl->conn, msg, -1) == 0 ? 0 : -1);
}

static int
ctl_done(struct ctl_client *cl, uint64_t code, const char *fmt, ...)
{
	struct bus_msg	msg;
	va_list		ap;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CTL_DONE;
	msg.hdr.len = sizeof(msg.u.ctl_done);
	msg.u.ctl_done.code = code;
	va_start(ap, fmt);
	(void)vsnprintf(msg.u.ctl_done.why, sizeof(msg.u.ctl_done.why), fmt,
	    ap);
	va_end(ap);
	return (ctl_send(cl, &msg));
}

/*
 * Whether a job of the client holds so much of its stdin that one more
 * chunk would pass its window: then the client is not read.
 */
static bool
ctl_client_full(const struct ctl_client *cl)
{
	const struct ctl_job	*job;

	wl_list_for_each(job, &ctl_jobs, link)
		if (job->cl == cl && relay_held(&job->in) +
		    BUS_SPAWN_CHUNK > BUS_SPAWN_WINDOW)
			return (true);
	return (false);
}

/*
 * The client's events: READABLE unless it waits, so a client that waits
 * is told nothing and asks nothing more, or a job of its holds a full
 * window of stdin; WRITABLE too while its queue or a job's output or end
 * waits.  HANGUP alone tells of one that goes while it waits.
 */
static void
ctl_client_watch(struct ctl_client *cl)
{
	struct ctl_job	*job;
	uint32_t	 mask = WL_EVENT_HANGUP | WL_EVENT_ERROR;

	if (!cl->waits && !ctl_client_full(cl))
		mask |= WL_EVENT_READABLE;
	if (cl->rd)
		mask |= WL_EVENT_WRITABLE;
	if (bus_conn_queued(&cl->conn) > 0)
		mask |= WL_EVENT_WRITABLE;
	wl_list_for_each(job, &ctl_jobs, link) {
		if (job->cl == cl && (ctl_job_held(job) > 0 || job->exited))
			mask |= WL_EVENT_WRITABLE;
	}
	if (mask != cl->mask && cl->source != NULL) {
		wl_event_source_fd_update(cl->source, mask);
		cl->mask = mask;
	}
}

/*
 * What waits for the client, while its queue has room: each job's
 * stdout and stderr, then its end.  What it was passed, the session is
 * told (ctl_job_push).  The rest when it is writable.
 */
static void
ctl_client_flush(struct ctl_client *cl)
{
	struct ctl_job	*job, *tmp;
	struct bus_msg	 msg;
	size_t		 n;
	int		 i;

	wl_list_for_each_safe(job, tmp, &ctl_jobs, link) {
		if (job->cl != cl)
			continue;
		for (i = 0; i < 2; i++)
			while ((n = job->out[i].len - job->out[i].off) > 0 &&
			    bus_conn_room(&cl->conn, sizeof(msg.u.ctl_out))) {
				if (n > BUS_SPAWN_CHUNK)
					n = BUS_SPAWN_CHUNK;
				memset(&msg, 0, sizeof(msg));
				msg.hdr.type = BUS_MSG_CTL_OUT;
				msg.hdr.len = sizeof(msg.u.ctl_out);
				msg.u.ctl_out.id = job->id;
				msg.u.ctl_out.fd = (uint64_t)i + 1;
				msg.u.ctl_out.n = n;
				memcpy(msg.u.ctl_out.data,
				    job->out[i].buf + job->out[i].off, n);
				if (ctl_send(cl, &msg) != 0)
					break;
				job->out[i].off += n;
				job->out_taken += n;
			}
		if (ctl_job_held(job) > 0) {
			(void)ctl_job_push(job);
			continue;
		}
		ctl_job_out_free(job);
		if (!job->exited) {
			(void)ctl_job_push(job);
			continue;
		}
		if (!bus_conn_room(&cl->conn, sizeof(msg.u.ctl_exit)))
			continue;
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_CTL_EXIT;
		msg.hdr.len = sizeof(msg.u.ctl_exit);
		msg.u.ctl_exit = job->exit;
		if (ctl_send(cl, &msg) == 0)
			ctl_job_free(job);
	}
	ctl_read_pump(cl);
	ctl_client_watch(cl);
}

/* A CTL_READ's end: its DONE, when there is room for it. */
static void
ctl_read_end(struct ctl_client *cl, uint64_t code, const char *why)
{
	if (!bus_conn_room(&cl->conn, sizeof(struct bus_ctl_done)))
		return;
	cl->rd = false;
	(void)ctl_done(cl, code, "%s", why);
}

/*
 * A CTL_READ's bytes, while the client's queue has room: the record at
 * the client's offset, an entry at a time, CTL_READ_BURST of them a call
 * so the loop stays the screen's; the job's entries of the kind sent as
 * CTL_OUTs, the rest skipped.  At the record's end, as far as it is
 * written now, DONE.
 */
static void
ctl_read_pump(struct ctl_client *cl)
{
	struct jrec_entry	 e;
	struct bus_msg		 msg;
	char			 head[JREC_LINE_MAX];
	ssize_t			 n, hl;
	int			 k;

	for (k = 0; cl->rd && k < CTL_READ_BURST; k++) {
		if (cl->rd_left > 0) {
			if (!bus_conn_room(&cl->conn, sizeof(msg.u.ctl_out)))
				return;
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_CTL_OUT;
			msg.hdr.len = sizeof(msg.u.ctl_out);
			msg.u.ctl_out.id = cl->rd_job;
			msg.u.ctl_out.fd = STDOUT_FILENO;
			n = pread(ctl_rec.fd, msg.u.ctl_out.data,
			    cl->rd_left < BUS_SPAWN_CHUNK ? cl->rd_left :
			    BUS_SPAWN_CHUNK, cl->rd_off);
			if (n <= 0) {
				ctl_read_end(cl, BUS_CTL_EREFUSED, "the record "
				    "would not read");
				return;
			}
			msg.u.ctl_out.n = (uint64_t)n;
			if (ctl_send(cl, &msg) != 0)
				return;
			cl->rd_off += n;
			if ((cl->rd_left -= (size_t)n) == 0)
				cl->rd_off++;	/* the entry's newline */
			continue;
		}
		if ((n = pread(ctl_rec.fd, head, sizeof(head),
		    cl->rd_off)) <= 0) {
			if (n == 0)
				ctl_read_end(cl, BUS_CTL_OK, "ok");
			else
				ctl_read_end(cl, BUS_CTL_EREFUSED, "the "
				    "record would not read");
			return;
		}
		if ((hl = jrec_head(head, (size_t)n, &e)) < 0) {
			ctl_read_end(cl, BUS_CTL_EREFUSED, "the record is "
			    "malformed");
			return;
		}
		cl->rd_off += hl;
		if (e.job == cl->rd_job && strcmp(e.kind, cl->rd_kind) == 0 &&
		    e.len > 0)
			cl->rd_left = e.len;
		else
			cl->rd_off += (off_t)e.len + 1;
	}
}

/*
 * CTL_READ: the bytes of a job's entries of a kind in this run's record,
 * read back (ctl_read_pump), the read recorded.
 */
static int
ctl_read(struct ctl_client *cl, const struct bus_ctl_read *cr)
{
	if (bus_msg_validate_ctl_read(cr) != 0 || !jrec_kind_bytes(cr->kind))
		return (ctl_done(cl, BUS_CTL_EBAD, "a read that cannot be"));
	if (cl->rd)
		return (ctl_done(cl, BUS_CTL_EREFUSED, "one read at a time"));
	if (ctl_rec_putf(0, JREC_READ, "client %llu pid %d exe %s job %llu "
	    "%s", (unsigned long long)cl->id, (int)cl->pid, cl->exe,
	    (unsigned long long)cr->job, cr->kind) != 0)
		return (ctl_done(cl, BUS_CTL_EREFUSED, "the job record cannot "
		    "be written"));
	cl->rd = true;
	cl->rd_job = cr->job;
	(void)strlcpy(cl->rd_kind, cr->kind, sizeof(cl->rd_kind));
	cl->rd_off = ctl_rec.run;
	cl->rd_left = 0;
	ctl_client_watch(cl);
	return (0);
}

/* Whether session ss takes jobs: one the config names, never the host. */
static bool
ctl_takes(const struct swm_session *ss)
{
	return (!ss->host && ss->defined && ss->jobs);
}

/* CTL_SESSIONS: each session that takes jobs, as F2 shows it, then DONE. */
static int
ctl_sessions(struct ctl_client *cl)
{
	struct swm_session	*ss;
	struct bus_msg		 msg;

	TAILQ_FOREACH(ss, &wscr.base.sessions, entry) {
		if (!ctl_takes(ss))
			continue;
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_CTL_SESSION;
		msg.hdr.len = sizeof(msg.u.ctl_session);
		strlcpy(msg.u.ctl_session.name, ss->name,
		    sizeof(msg.u.ctl_session.name));
		msg.u.ctl_session.kind =
		    ss->sclass == SWM_SESSION_CLASS_DISPOSABLE ?
		    BUS_CTL_KIND_SHAPE : ss->isolation == SWM_SESSION_VM ?
		    BUS_CTL_KIND_VM : ss->isolation == SWM_SESSION_CONTAINER ?
		    BUS_CTL_KIND_CONTAINER : BUS_CTL_KIND_NONE;
		msg.u.ctl_session.up = bus_session_for_name(ss->name) != NULL;
		if (ctl_send(cl, &msg) != 0)
			return (-1);
	}
	return (ctl_done(cl, BUS_CTL_OK, "ok"));
}

/*
 * CTL_ARG: n bytes of the words of the client's next CTL_SPAWN.  Past
 * BUS_SPAWN_ARGV_MAX is a client that lies: -1.
 */
static int
ctl_arg(struct ctl_client *cl, const struct bus_spawn_data *d)
{
	char	*w;

	if (bus_msg_validate_ctl_arg(d) != 0 ||
	    cl->words_len + d->n > BUS_SPAWN_ARGV_MAX ||
	    (w = realloc(cl->words, cl->words_len + d->n)) == NULL)
		return (-1);
	memcpy(w + cl->words_len, d->data, d->n);
	cl->words = w;
	cl->words_len += d->n;
	return (0);
}

/*
 * CTL_SPAWN: the job of the words its CTL_ARGs sent, by the keyboard's
 * route (session_spawn_bus); answered CTL_JOB, or DONE and why not.  A
 * session the config names alone, never the host: a job runs where its
 * output is the session's to send.  A shape (session_class disposable)
 * is started for the job alone, a disposable of its own with no window
 * and no owner (session_bus_dispose), and ends with it.  A spawn that
 * names a job runs in that job's session, a shape's start too, and
 * ends nothing but itself: scrotwmctl get and ls.  The job goes to
 * the session as its bus has room (ctl_job_push), once it is up.
 */
static int
ctl_spawn(struct ctl_client *cl, const struct bus_ctl_spawn *cs)
{
	struct swm_session	*ss = NULL;
	struct bus_session	*bs;
	struct ctl_job		*job, *on = NULL;
	struct bus_msg		 msg;
	char			 where[BUS_CTL_NAME_MAX + 16];
	char			*words = cl->words;
	size_t			 len = cl->words_len;

	/* The words are this spawn's, whatever its answer. */
	cl->words = NULL;
	cl->words_len = 0;
	if (bus_msg_validate_ctl_spawn(cs) != 0 || cs->len != len ||
	    bus_spawn_words(words, len, cs->argc) != 0) {
		free(words);
		return (ctl_done(cl, BUS_CTL_EBAD, "a spawn that cannot be"));
	}
	if (ctl_rec_broken) {
		free(words);
		return (ctl_done(cl, BUS_CTL_EREFUSED, "the job record cannot "
		    "be written"));
	}
	if (cs->job != 0) {
		/* In the session of a job that runs: a get or ls of it. */
		if ((on = ctl_job_find(cs->job)) == NULL || on->exited ||
		    on->bs == NULL) {
			free(words);
			return (ctl_done(cl, BUS_CTL_ENOJOB, "no job %llu runs",
			    (unsigned long long)cs->job));
		}
		(void)snprintf(where, sizeof(where), "job %llu",
		    (unsigned long long)cs->job);
	} else {
		ss = session_lookup(&wscr.base, cs->session);
		if (ss == NULL || !ctl_takes(ss)) {
			free(words);
			return (ctl_done(cl, BUS_CTL_ENOSESSION, "no session "
			    "%s", cs->session));
		}
		(void)snprintf(where, sizeof(where), "session %s", ss->name);
	}
	if ((job = calloc(1, sizeof(*job))) == NULL) {
		free(words);
		return (ctl_done(cl, BUS_CTL_EREFUSED, "no memory"));
	}
	if (on != NULL)
		bs = on->bs;
	else if (ss->sclass == SWM_SESSION_CLASS_DISPOSABLE) {
		bs = session_bus_dispose(ss, NULL);
		job->owns_bs = true;
	} else
		bs = session_spawn_bus(ss);
	if (bs == NULL) {
		free(job);
		free(words);
		return (ctl_done(cl, BUS_CTL_ENOSESSION, "%s has no daemon, or "
		    "did not start", where));
	}
	job->id = ctl_next_id++;
	if (ctl_rec_putf(job->id, JREC_JOB, "client %llu pid %d exe %s "
	    "%s as %s argc %llu", (unsigned long long)cl->id, (int)cl->pid,
	    cl->exe, where, bus_session_name(bs),
	    (unsigned long long)cs->argc) != 0 ||
	    ctl_rec_put(job->id, JREC_WORDS, words, len) != 0) {
		if (job->owns_bs)
			session_bus_dispose_end(bs, "its job was not "
			    "recorded");
		free(job);
		free(words);
		return (ctl_done(cl, BUS_CTL_EREFUSED, "the job record cannot "
		    "be written"));
	}
	job->bs = bs;
	job->cl = cl;
	job->words = words;
	job->words_len = len;
	job->argc = cs->argc;
	job->in.end = cs->in == 0;
	warnx("ctl: job %llu in session %s: %s, %llu words, %zu bytes",
	    (unsigned long long)job->id, bus_session_name(bs), words,
	    (unsigned long long)job->argc, len);
	wl_list_insert(ctl_jobs.prev, &job->link);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CTL_JOB;
	msg.hdr.len = sizeof(msg.u.ctl_job);
	msg.u.ctl_job.id = job->id;
	if (ctl_send(cl, &msg) != 0)
		return (-1);
	(void)ctl_job_push(job);
	return (0);
}

/*
 * CTL_IN: stdin for a job of this client's, or its end.  A job that is
 * over takes it and drops it; another client's job, or stdin past its
 * end or its window, is a client that lies.
 */
static int
ctl_in(struct ctl_client *cl, const struct bus_spawn_data *d)
{
	struct ctl_job	*job;

	if (bus_msg_validate_spawn_in(d) != 0)
		return (-1);
	if ((job = ctl_job_find(d->id)) == NULL)
		return (0);
	if (job->cl != cl || job->in.end ||
	    relay_held(&job->in) + d->n > BUS_SPAWN_WINDOW)
		return (-1);
	/* Recorded as it came, passed on only so. */
	if (ctl_rec_put(job->id, JREC_STDIN, d->data, d->n) != 0 ||
	    job->exited)
		return (0);
	if (relay_put(&job->in, d->data, (size_t)d->n) != 0)
		return (-1);
	(void)ctl_job_push(job);
	return (0);
}

/* CTL_STOP: any job of this uid's; DONE. */
static int
ctl_stop_job(struct ctl_client *cl, uint64_t id)
{
	struct ctl_job	*job;
	char		 why[BUS_CTL_EXE_MAX + 64];

	if ((job = ctl_job_find(id)) == NULL || job->exited)
		return (ctl_done(cl, BUS_CTL_ENOJOB, "no job %llu",
		    (unsigned long long)id));
	(void)snprintf(why, sizeof(why), "by client %llu pid %d exe %s",
	    (unsigned long long)cl->id, (int)cl->pid, cl->exe);
	ctl_job_stop(job, why);
	return (ctl_done(cl, BUS_CTL_OK, "job %llu stopped",
	    (unsigned long long)id));
}

/* CTL_WAITS: each client that waits, oldest first, then DONE. */
static int
ctl_waits(struct ctl_client *cl)
{
	struct ctl_client	*w;
	struct bus_msg		 msg;

	wl_list_for_each_reverse(w, &ctl_clients, link) {
		if (!w->waits)
			continue;
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_CTL_WAIT;
		msg.hdr.len = sizeof(msg.u.ctl_wait);
		msg.u.ctl_wait.id = w->id;
		msg.u.ctl_wait.pid = (uint64_t)w->pid;
		(void)strlcpy(msg.u.ctl_wait.exe, w->exe,
		    sizeof(msg.u.ctl_wait.exe));
		if (ctl_send(cl, &msg) != 0)
			return (-1);
	}
	return (ctl_done(cl, BUS_CTL_OK, "ok"));
}

/* A decision on a client: said and recorded, by the keyboard. */
static void
ctl_decided(const struct ctl_client *w, const char *kind, const char *what)
{
	warnx("ctl: client %llu, pid %d, uid %u (%s), %s by the keyboard",
	    (unsigned long long)w->id, (int)w->pid, (unsigned)w->uid, w->exe,
	    what);
	(void)ctl_rec_putf(0, kind, "client %llu pid %d uid %u exe %s %s by "
	    "the keyboard", (unsigned long long)w->id, (int)w->pid,
	    (unsigned)w->uid, w->exe, what);
}

/*
 * Client w's approval revoked: said and recorded, each job of it stopped
 * for that, each stop naming the client, then closed.
 */
static void
ctl_revoke(struct ctl_client *w)
{
	struct ctl_job	*job, *tmp;
	char		 why[64];

	ctl_decided(w, JREC_REVOKE, "revoked");
	(void)snprintf(why, sizeof(why), "client %llu revoked by the keyboard",
	    (unsigned long long)w->id);
	wl_list_for_each_safe(job, tmp, &ctl_jobs, link)
		if (job->cl == w)
			ctl_job_stop(job, why);
	ctl_client_free(w);
}

int
ctl_keyboard_decide(uint64_t id, bool yes)
{
	struct ctl_client	*w;
	const char		*what = "refused";
	bool			 in = false;

	wl_list_for_each(w, &ctl_clients, link)
		if (w->id == id)
			break;
	if (&w->link == &ctl_clients)
		return (-1);
	if (w->approved) {
		if (!yes)
			ctl_revoke(w);
		ctl_shown();
		return (0);
	}
	/* Only a request held waits for an approval: an idle one gets none. */
	if (yes && !w->waits) {
		warnx("ctl: client %llu, pid %d (%s), asks nothing: not approved",
		    (unsigned long long)w->id, (int)w->pid, w->exe);
		return (-1);
	}
	if (yes) {
		w->waits = false;
		w->approved = true;
		in = ctl_job_request(w, &w->held) == 0;
		what = in ? "approved" : "approved, then dropped: its "
		    "request refused, or no room for the answer";
	}
	ctl_decided(w, yes ? JREC_APPROVE : JREC_REFUSE, what);
	if (in)
		ctl_client_flush(w);
	else
		ctl_client_free(w);
	ctl_shown();
	return (0);
}

void
ctl_revoke_all(void)
{
	struct ctl_client	*w, *tmp;
	int			 n = 0;

	wl_list_for_each_safe(w, tmp, &ctl_clients, link)
		if (w->approved) {
			ctl_revoke(w);
			n++;
		}
	warnx("ctl: every approval revoked by the keyboard: %d", n);
	ctl_shown();
}

_Static_assert(sizeof(((struct ctl_row *)0)->exe) == BUS_CTL_EXE_MAX,
    "a row's program is a client's");

/* What a held request asks, for the list. */
static void
ctl_asks(const struct ctl_client *cl, char *buf, size_t len)
{
	const struct bus_msg	*m = &cl->held;

	if (!cl->waits) {
		(void)strlcpy(buf, cl->approved ? "approved" : "asks nothing "
		    "yet", len);
		return;
	}
	switch (m->hdr.type) {
	case BUS_MSG_CTL_SESSIONS:
		(void)strlcpy(buf, "the sessions", len);
		break;
	case BUS_MSG_CTL_SPAWN:
		if (m->u.ctl_spawn.job != 0)
			(void)snprintf(buf, len, "a job in job %llu's shape",
			    (unsigned long long)m->u.ctl_spawn.job);
		else
			(void)snprintf(buf, len, "a job in %.*s",
			    (int)strnlen(m->u.ctl_spawn.session,
			    sizeof(m->u.ctl_spawn.session)),
			    m->u.ctl_spawn.session);
		break;
	case BUS_MSG_CTL_READ:
		(void)strlcpy(buf, "the record", len);
		break;
	default:
		(void)strlcpy(buf, "a job's stop or stdin", len);
		break;
	}
}

int
ctl_rows(struct ctl_row *rows, int max)
{
	struct ctl_client	*cl;
	int			 n = 0, pass;

	/* Those that wait, those idle, the approved; oldest first. */
	for (pass = 0; pass < 3; pass++)
		wl_list_for_each_reverse(cl, &ctl_clients, link) {
			if ((cl->approved ? 2 : cl->waits ? 0 : 1) != pass ||
			    n >= max)
				continue;
			rows[n].id = cl->id;
			rows[n].pid = cl->pid;
			rows[n].uid = cl->uid;
			rows[n].approved = cl->approved;
			rows[n].waits = cl->waits;
			(void)strlcpy(rows[n].exe, cl->exe,
			    sizeof(rows[n].exe));
			ctl_asks(cl, rows[n].asks, sizeof(rows[n].asks));
			n++;
		}
	return (n);
}

/*
 * One request: 0, or -1 to drop the client.  The handshake, PING and
 * CTL_WAITS are any client's; the rest wait for the keyboard's approval.
 */
static int
ctl_request(struct ctl_client *cl, const struct bus_msg *msg)
{
	struct bus_msg	reply;

	if (!cl->conn.handshake_done)
		return (bus_conn_hello_answer(&cl->conn, msg, &reply) != 0 ?
		    -1 : ctl_send(cl, &reply));
	switch (msg->hdr.type) {
	case BUS_MSG_PING:
		memset(&reply, 0, sizeof(reply));
		reply.hdr.type = BUS_MSG_PONG;
		return (ctl_send(cl, &reply));
	case BUS_MSG_CTL_WAITS:
		return (ctl_waits(cl));
	}
	if (cl->approved)
		return (ctl_job_request(cl, msg));
	cl->held = *msg;
	cl->waits = true;
	warnx("ctl: client %llu, pid %d (%s), waits for the keyboard's "
	    "approval", (unsigned long long)cl->id, (int)cl->pid, cl->exe);
	return (0);
}

/* A request of an approved client: 0, or -1 to drop it. */
static int
ctl_job_request(struct ctl_client *cl, const struct bus_msg *msg)
{
	switch (msg->hdr.type) {
	case BUS_MSG_CTL_SESSIONS:
		return (ctl_sessions(cl));
	case BUS_MSG_CTL_SPAWN:
		return (ctl_spawn(cl, &msg->u.ctl_spawn));
	case BUS_MSG_CTL_ARG:
		return (ctl_arg(cl, &msg->u.ctl_arg));
	case BUS_MSG_CTL_READ:
		return (ctl_read(cl, &msg->u.ctl_read));
	case BUS_MSG_CTL_IN:
		return (ctl_in(cl, &msg->u.ctl_in));
	case BUS_MSG_CTL_STOP:
		if (bus_msg_validate_spawn_id(&msg->u.ctl_stop) != 0)
			return (-1);
		return (ctl_stop_job(cl, msg->u.ctl_stop.id));
	default:
		return (-1);
	}
}

/*
 * A client's events: what waits for it sent, then up to CTL_BURST of its
 * requests read; a client gone, broken or lying dropped.
 */
static int
ctl_client_ready(int fd, uint32_t mask, void *data)
{
	struct ctl_client	*cl = data;
	struct bus_msg		 msg;
	int			 i, rv = 1;

	(void)fd;
	if ((mask & WL_EVENT_WRITABLE) && bus_conn_flush(&cl->conn) == -1) {
		ctl_client_drop(cl, "its socket broke");
		return (0);
	}
	if (cl->waits) {
		if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
			ctl_client_drop(cl, "it went while it waited");
		else
			ctl_client_watch(cl);
		return (0);
	}
	/* Not read while a job of its holds a full window of stdin. */
	for (i = 0; i < CTL_BURST && !ctl_client_full(cl); i++) {
		if ((rv = bus_conn_recv_nb(&cl->conn, &msg)) == 1)
			break;
		if (rv == -1) {
			ctl_client_drop(cl, "it went, or broke its stream");
			return (0);
		}
		if (ctl_request(cl, &msg) != 0) {
			ctl_client_drop(cl, "a request refused, or no room "
			    "for the answer");
			return (0);
		}
		if (cl->waits)
			break;
	}
	if (rv == 1 && (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
		ctl_client_drop(cl, "it went");
		return (0);
	}
	ctl_client_flush(cl);
	ctl_shown();
	return (0);
}

/*
 * The oldest client not approved -- one that waits, or has asked for
 * nothing yet -- or NULL; how many there are in *n.
 */
static struct ctl_client *
ctl_oldest_unapproved(int *n)
{
	struct ctl_client	*cl, *oldest = NULL;

	*n = 0;
	wl_list_for_each_reverse(cl, &ctl_clients, link)
		if (!cl->approved && (*n)++ == 0)
			oldest = cl;
	return (oldest);
}

/*
 * A connection: let in when its peer runs as this compositor's uid
 * (SO_PEERCRED); any other closed, said.  Its requests for jobs wait for
 * the user (ctl_request).  Approved clients are as many as the user
 * lets in; at CTL_WAITING_MAX not approved, the oldest of them makes
 * room, so clients that wait, or never ask, are no flood and never shut
 * out the one that approves or refuses them.
 */
static int
ctl_accept(int fd, uint32_t mask, void *data)
{
	struct ctl_client	*cl;
	char			 proc[32];
	pid_t			 pid;
	ssize_t			 n;
	int			 c, waiting;

	(void)mask;
	(void)data;
	while ((c = accept4(fd, NULL, NULL, SOCK_NONBLOCK |
	    SOCK_CLOEXEC)) >= 0) {
		/* The peer's uid is ours, or it is refused here. */
		if (bus_ctl_peer(c, getuid(), &pid) != 0) {
			warnx("ctl: a peer not of uid %u refused",
			    (unsigned)getuid());
			close(c);
			continue;
		}
		if ((cl = ctl_oldest_unapproved(&waiting)) != NULL &&
		    waiting >= CTL_WAITING_MAX)
			ctl_client_drop(cl, "the oldest not approved, at the "
			    "most not approved");
		if ((cl = calloc(1, sizeof(*cl))) == NULL) {
			warnx("ctl: no memory for a client; refused");
			close(c);
			continue;
		}
		cl->fd = c;
		cl->id = ctl_next_client++;
		cl->pid = pid;
		cl->uid = getuid();
		(void)snprintf(proc, sizeof(proc), "/proc/%d/exe", (int)pid);
		if ((n = readlink(proc, cl->exe, sizeof(cl->exe) - 1)) < 0)
			(void)strlcpy(cl->exe, "unknown", sizeof(cl->exe));
		else
			cl->exe[n] = '\0';
		bus_conn_init(&cl->conn, c, BUS_ROLE_CTL_SERVER);
		cl->mask = WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR;
		if (bus_conn_set_nonblock(&cl->conn) != 0 ||
		    (cl->source = wl_event_loop_add_fd(
		    wl_display_get_event_loop(ctl_dpy), c, cl->mask,
		    ctl_client_ready, cl)) == NULL) {
			warnx("ctl: a client not watched; closed");
			close(c);
			free(cl);
			continue;
		}
		wl_list_insert(&ctl_clients, &cl->link);
		warnx("ctl: client %llu, pid %d (%s), connected",
		    (unsigned long long)cl->id, (int)cl->pid, cl->exe);
		(void)ctl_rec_putf(0, JREC_CLIENT, "client %llu pid %d exe %s",
		    (unsigned long long)cl->id, (int)cl->pid, cl->exe);
	}
	if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
		warn("ctl: accept");
	ctl_shown();
	return (0);
}

int
ctl_start(struct wl_display *dpy)
{
	struct wl_event_loop	*loop = wl_display_get_event_loop(dpy);
	struct swm_session	*ss;

	/* Opt-in: none at all unless a session takes jobs (session_jobs). */
	TAILQ_FOREACH(ss, &wscr.base.sessions, entry)
		if (ctl_takes(ss))
			break;
	if (ss == NULL)
		return (0);

	if (ctl_rec.fd < 0) {
		warnx("ctl: no job record (swm-wl -j); no control socket");
		return (-1);
	}
	ctl_dpy = dpy;
	if (bus_ctl_path(ctl_path, sizeof(ctl_path)) != 0) {
		warnx("ctl: no XDG_RUNTIME_DIR to put it in; no control "
		    "socket");
		return (-1);
	}
	if ((ctl_fd = bus_ctl_listen(ctl_path)) < 0) {
		warn("ctl: %s", ctl_path);
		return (-1);
	}
	if ((ctl_source = wl_event_loop_add_fd(loop, ctl_fd,
	    WL_EVENT_READABLE, ctl_accept, NULL)) == NULL ||
	    ctl_timer_make(loop) != 0) {
		warnx("ctl: %s not watched; closed", ctl_path);
		ctl_stop();
		return (-1);
	}
	warnx("ctl: listening on %s", ctl_path);
	return (0);
}

void
ctl_stop(void)
{
	struct ctl_client	*cl, *tmp;

	/* The timer and the idle pass are the jobs', socket or none. */
	if (ctl_timer != NULL)
		wl_event_source_remove(ctl_timer);
	if (ctl_idle != NULL)
		wl_event_source_remove(ctl_idle);
	ctl_timer = ctl_idle = NULL;
	if (ctl_fd < 0)
		return;
	wl_list_for_each_safe(cl, tmp, &ctl_clients, link)
		ctl_client_drop(cl, "the compositor ends");
	if (ctl_source != NULL)
		wl_event_source_remove(ctl_source);
	ctl_source = NULL;
	close(ctl_fd);
	ctl_fd = -1;
	(void)unlink(ctl_path);
}

/*
 * A pipe's source's output (SPAWN_OUT): recorded and fed to its sink,
 * within the sink's window; past cap the source stops.  A job of its own
 * has no stderr, and once its sink is gone its output is taken and let
 * go.  -1 when the session lied.
 */
static int
ctl_pipe_out(struct ctl_job *job, const struct bus_spawn_data *d)
{
	struct ctl_job	*o = job->feeds;

	if (d->fd != STDOUT_FILENO || job->own > BUS_OWN_CLIP_OUT ||
	    (o != NULL && relay_held(&o->in) + o->in.flight +
	    job->out_taken + d->n > BUS_SPAWN_WINDOW) ||
	    (o == NULL && job->out_taken + d->n > BUS_SPAWN_WINDOW)) {
		warnx("session %s: job %llu: output it may not send",
		    bus_session_name(job->bs), (unsigned long long)job->id);
		return (-1);
	}
	if (o == NULL || job->stops > 0) {
		job->out_taken += d->n;
		(void)ctl_job_push(job);
		return (0);
	}
	if (d->n > job->cap - o->fed) {
		ctl_job_stop(job, "past its size");
		job->out_taken += d->n;
		(void)ctl_job_push(job);
		return (0);
	}
	if (ctl_rec_put(job->id, JREC_STDOUT, d->data, d->n) != 0 ||
	    relay_put(&o->in, d->data, d->n) != 0) {
		ctl_job_stop(job, "its bytes cannot be kept");
		job->out_taken += d->n;
		(void)ctl_job_push(job);
		return (0);
	}
	o->fed += d->n;
	job->moved_ms = o->moved_ms = session_now_ms();
	(void)ctl_job_push(o);
	return (0);
}

/*
 * The jobs' timer, made once: by the socket's start, or by a pipe's on
 * the appliance's dom0, which has no socket.  0, or -1.
 */
static int
ctl_timer_make(struct wl_event_loop *loop)
{
	if (ctl_timer == NULL && (ctl_timer = wl_event_loop_add_timer(loop,
	    ctl_timer_fired, NULL)) == NULL)
		return (-1);
	return (0);
}

bool
ctl_pipe_stop(struct bus_session *from)
{
	struct ctl_job	*job;

	wl_list_for_each(job, &ctl_jobs, link)
		if (job->bs == from && job->feeds != NULL && !job->exited) {
			job->stop_owed = "its key again";
			ctl_settle_later();
			return (true);
		}
	return (false);
}

/* A job of a pipe's, its session's own (SPAWN_OWN); NULL no memory. */
static struct ctl_job *
ctl_pipe_job(struct bus_session *bs, uint64_t own, const char *name,
    const char *verb)
{
	struct ctl_job	*job;

	if ((job = calloc(1, sizeof(*job))) == NULL)
		return (NULL);
	job->id = ctl_next_id++;
	job->bs = bs;
	job->own = own;
	if (name != NULL)
		(void)strlcpy(job->own_name, name, sizeof(job->own_name));
	job->verb = verb;
	job->moved_ms = session_now_ms();
	return (job);
}

int
ctl_pipe(struct bus_session *from, uint64_t what, struct bus_session *to,
    const char *name, const char *verb)
{
	struct ctl_job	*src, *snk;

	if (!ctl_record_ok() ||
	    ctl_timer_make(wl_display_get_event_loop(wl_dpy)) != 0)
		return (-1);
	if ((src = ctl_pipe_job(from, what, NULL, verb)) == NULL ||
	    (snk = ctl_pipe_job(to, what == BUS_OWN_FILE_OUT ?
	    BUS_OWN_FILE_IN : BUS_OWN_CLIP_IN, what == BUS_OWN_FILE_OUT ?
	    name : NULL, verb)) == NULL) {
		free(src);
		return (-1);
	}
	src->cap = what == BUS_OWN_FILE_OUT ? BUS_OPEN_MAX : BUS_OWN_CLIP_MAX;
	src->feeds = snk;
	snk->fed_by = src;
	if (ctl_rec_putf(src->id, JREC_JOB, "%s from %s to %s%s%s job %llu",
	    verb, bus_session_name(from), bus_session_name(to),
	    name != NULL ? " name " : "", name != NULL ? name : "",
	    (unsigned long long)snk->id) != 0 || ctl_rec_putf(snk->id,
	    JREC_JOB, "%s into %s of job %llu", verb, bus_session_name(to),
	    (unsigned long long)src->id) != 0) {
		free(src);
		free(snk);
		return (-1);
	}
	wl_list_insert(ctl_jobs.prev, &snk->link);
	wl_list_insert(ctl_jobs.prev, &src->link);
	(void)ctl_job_push(snk);
	(void)ctl_job_push(src);
	ctl_timer_arm();
	ctl_shown();
	return (0);
}

/*
 * A session's SPAWN_OUT, SPAWN_IN_TAKEN or SPAWN_EXIT, untrusted: each
 * checked by its validator and its id against the jobs given that very
 * session and not over; anything else -- an id it was not given, one
 * over, output past its window, stdin taken that was not sent, a bad
 * length (bus_conn has refused that already), a chunk with bytes past
 * its n -- is -1, and the caller ends the session.  The output of a job
 * whose client left is taken at once, dropped.
 */
int
ctl_session_msg(struct bus_session *bs, const struct bus_msg *msg)
{
	const struct bus_spawn_data	*d = &msg->u.spawn_out;
	const struct bus_spawn_taken	*t = &msg->u.spawn_in_taken;
	struct ctl_job			*job;
	uint8_t				*out;
	uint64_t			 id;
	int				 bad, i;

	switch (msg->hdr.type) {
	case BUS_MSG_SPAWN_OUT:
		bad = bus_msg_validate_spawn_out(d);
		id = d->id;
		break;
	case BUS_MSG_SPAWN_IN_TAKEN:
		bad = bus_msg_validate_spawn_taken(t);
		id = t->id;
		break;
	default:
		bad = bus_msg_validate_spawn_exit(&msg->u.spawn_exit,
		    BUS_SPAWN_REFUSED);
		id = msg->u.spawn_exit.id;
		break;
	}
	if (bad != 0) {
		warnx("session %s: a bad %s", bus_session_name(bs),
		    bus_msg_type_name(msg->hdr.type));
		return (-1);
	}
	if ((job = ctl_job_find(id)) == NULL || job->bs != bs) {
		warnx("session %s: %s of job %llu, which it was not given",
		    bus_session_name(bs), bus_msg_type_name(msg->hdr.type),
		    (unsigned long long)id);
		return (-1);
	}
	if (msg->hdr.type == BUS_MSG_SPAWN_EXIT) {
		ctl_job_over(job, &msg->u.spawn_exit);
		ctl_shown();
		return (0);
	}
	if (msg->hdr.type == BUS_MSG_SPAWN_IN_TAKEN) {
		if (relay_taken(&job->in, t->n) != 0) {
			warnx("session %s: job %llu: %llu bytes of stdin "
			    "taken, %llu sent", bus_session_name(bs),
			    (unsigned long long)id, (unsigned long long)t->n,
			    (unsigned long long)job->in.flight);
			return (-1);
		}
		/* A pipe's sink took it: its source may send that much. */
		if (job->fed_by != NULL) {
			job->fed_by->out_taken += t->n;
			job->moved_ms = job->fed_by->moved_ms =
			    session_now_ms();
			(void)ctl_job_push(job->fed_by);
		}
		if (ctl_job_push(job) == 0 && job->cl != NULL)
			ctl_client_watch(job->cl);
		return (0);
	}
	if (job->own != 0)
		return (ctl_pipe_out(job, d));
	if (ctl_job_held(job) + job->out_taken + d->n > BUS_SPAWN_WINDOW) {
		warnx("session %s: job %llu: output past its window",
		    bus_session_name(bs), (unsigned long long)id);
		return (-1);
	}
	/*
	 * Recorded as it came, a pack's stdout as its job's files; what is
	 * not, or whose client left, or a pack's, dropped.
	 */
	if ((job->files_of != 0 && d->fd == STDOUT_FILENO ?
	    ctl_rec_put(job->files_of, JREC_FILES, d->data, d->n) :
	    ctl_rec_put(id, d->fd == STDOUT_FILENO ? JREC_STDOUT :
	    JREC_STDERR, d->data, d->n)) != 0 || job->cl == NULL) {
		job->out_taken += d->n;
		(void)ctl_job_push(job);
		return (0);
	}
	i = (int)d->fd - 1;
	if (job->out[i].off > 0) {
		memmove(job->out[i].buf, job->out[i].buf + job->out[i].off,
		    job->out[i].len - job->out[i].off);
		job->out[i].len -= job->out[i].off;
		job->out[i].off = 0;
	}
	if ((out = realloc(job->out[i].buf, job->out[i].len + d->n)) == NULL) {
		ctl_client_drop(job->cl, "no memory for its output");
		return (0);
	}
	job->out[i].buf = out;
	memcpy(out + job->out[i].len, d->data, d->n);
	job->out[i].len += d->n;
	ctl_client_flush(job->cl);
	return (0);
}

int
ctl_session_owed(const struct bus_session *bs)
{
	const struct ctl_job	*job;

	wl_list_for_each(job, &ctl_jobs, link)
		if (job->bs == bs && !job->exited && (!job->started ||
		    job->words != NULL || job->stops_owed > 0 ||
		    job->out_taken > 0 || ctl_job_in_ready(job)))
			return (1);
	return (0);
}

void
ctl_session_drain(struct bus_session *bs)
{
	struct ctl_job	*job, *tmp;

	wl_list_for_each_safe(job, tmp, &ctl_jobs, link)
		if (job->bs == bs)
			ctl_job_push(job);
}

int
ctl_session_timeout(struct bus_session *bs)
{
	struct ctl_job	*job, *tmp;
	int		 n = 0;

	wl_list_for_each_safe(job, tmp, &ctl_jobs, link)
		if (job->bs == bs && !job->exited) {
			job->timed_out = true;
			ctl_job_stop(job, "its shape's session_timeout");
		}
	/* A stop may end a job at once, never started: those not counted. */
	wl_list_for_each(job, &ctl_jobs, link)
		if (job->bs == bs && !job->exited)
			n++;
	ctl_timer_arm();
	return (n > 0 ? 2 * CTL_KILL_MS : 0);
}

/*
 * Each job of the session ends (ctl_job_end), its session let go first;
 * its client is told.
 */
void
ctl_session_gone(struct bus_session *bs)
{
	struct ctl_job	*job, *tmp;

	wl_list_for_each_safe(job, tmp, &ctl_jobs, link)
		if (job->bs == bs) {
			job->bs = NULL;
			ctl_job_end(job);
		}
	ctl_shown();
}
