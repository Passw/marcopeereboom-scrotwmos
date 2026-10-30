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
 * tt.c -- time travel (doc/design-libtt.md, doc/design-timemachine.md,
 * doc/design-timemachine-place.md): a home's points, one point child at a
 * time; their copies to its backup place, one copy child at a time; the
 * re-wrap of the place's header; F11's switch, status and make.  What
 * only the host has comes through tt_host.
 */

#define _GNU_SOURCE		/* dup3 */

#include "lib/libtt/tt.h"
#include "lib/libsession/backup_vm.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_tm.h"
#include "lib/libsession/session.h"
#include "lib/libkeys/keys.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"
#include "lib/libcompat/timingsafe.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * The homes the host mapped, by its slot: each one's session, label,
 * device, its directory in the store's tt/ (its name and its fd: every
 * file of the home's is opened beneath it), and its points' hour and
 * newest.
 */
#define TT_DIR_MAX	POINTS_DIR_MAX
_Static_assert(POINTS_DIR_MAX <= KEYS_DATA_ID_MAX &&
    POINTS_DIR_MAX == KEYS_TT_DIR_LEN,
    "a directory's name is keys_tt_dir's, and keys its record");
struct tt_home {
	int		active;
	char		session[SESSION_NAME_MAX];
	char		label[SESSION_PATH_MAX];
	char		dir[TT_DIR_MAX + 1];
	int		dfd;		/* -1: none */
	struct dmcrypt	dc;
	int		reach;
	time_t		pt_hour;
	time_t		pt_newest;	/* the newest point at the boot, 0 */
	int		pt_newest_known;
};

/* A home's backup place's job (monitor_place_start, below). */
#define MONITOR_PLACE_RETRY_MS	(15 * 60 * 1000)	/* after a failure */
#define MONITOR_PLACE_WAIT_MS	2000	/* the net VM not ready yet */
#define MONITOR_PLACE_DISKS	TM_PLACE_DISKS
struct monitor_place_disk {
	dev_t	dev;
	char	name[32];		/* /dev/<name>, a whole disk's */
};
struct tt_place {
	pid_t		child;		/* -1: none */
	pid_t		vmm;		/* -1: none, or reaped */
	int		ch;		/* the child's answer */
	int		child_done;
	uint64_t	done_ms;	/* the child's reap, its VM's grace */
	int		status;
	int		killed;
	int		mode;		/* PLACE_JOB_COPY, _SCRUB */
	dev_t		disk;		/* the disk the job has */
	uint32_t	was;		/* the record's unclean flag before */
	struct tm_round	r;		/* the round: poked at the boot */
	struct place_out last;		/* F6's */
	int		have_last;
	int		running;	/* F6: a job under way */
	int		pending;	/* F6: a header under an old password */
	uint32_t	kind;		/* F6: the record's KEYS_PLACE_*, 0 none */
	char		newest[16];	/* F6: the record's newest copy's hour */
	uint64_t	by_ms;		/* the job's end (tm_place_by) */
	int		late;		/* killed past by_ms */
	/*
	 * A copy's: the point file it read, held for the anchor's move after
	 * (a name could be another file by then; -1 none), and the anchor's
	 * name.
	 */
	int		point_fd;
	/* The job's home's directory, a dup, and its name: its until it ends. */
	int		dfd;
	char		dir[TT_DIR_MAX + 1];
	char		path[SESSION_NAME_MAX];	/* a make's, on the disk */
	int		moving;		/* child: the anchor's, o its copy's */
	struct place_out o;
	int		nonet;		/* F6: no network for the backup VM */
	/*
	 * An F11 make's key child (place_make_child): the password and the
	 * home key, no bus; its answer, the place's keys and header.
	 */
	pid_t		keys;
	int		keys_ch;
};

/*
 * The re-wrap child (doc/design-timemachine-place.md, "A password
 * change"): at an unlock whose password is not the one the place's
 * header was last wrapped under, a new place master and the new header
 * under that password, made in a child (bcrypt_pbkdf, never in the
 * loop), the password wiped here once it is forked.  Its answer: the new
 * master, the generation and the header, which the monitor puts in the
 * record, pending; the place's next job writes h1 then h0, and its end
 * clears the pending.
 */
struct monitor_rewrap_out {
	uint8_t		master[KEYS_PLACE_KEY_LEN];
	uint64_t	gen;
	uint8_t		hdr[KEYS_PLACE_HDR_LEN];
};
struct tt_rewrap {
	pid_t		pid;		/* -1: none */
	int		ch;
	int		done;
	uint64_t	from;		/* the gen it rekeyed */
	int		dfd;		/* its home's directory, a dup; -1 */
	char		dir[TT_DIR_MAX + 1];
};
static void	monitor_place_kill(struct tt *t, const char *why);

/*
 * A home's points (doc/design-timemachine.md): one point child at a
 * time, never waited for.  reap_sessions reaps it; the tick then resumes
 * the home's device (0 unless the child was killed in its suspend),
 * closes a home its session released meanwhile, unlinks a .part left,
 * gives the store its one time back and says what came of it.  No log
 * line names a home, a point or an hour: the log is on swmdata.
 */
#define MONITOR_POINT_MS	60000	/* five times the worst freeze */
#define MONITOR_POINT_ROOM_MS	60000	/* the 1% rule's check */
struct tt_point {
	pid_t		pid;		/* -1: none */
	int		status;
	int		reaped;
	int		killed;
	uint64_t	by_ms;
	int		slot;		/* its home's session; -1 */
	char		dm[128];	/* struct dmcrypt's name */
	char		name[POINTS_NAME_LEN + 1];
	struct dmcrypt	held;		/* released during the point */
	int		have_held;
	char		unresumed[128];	/* a home a resume left suspended */
	int		dfd;		/* its home's directory, a dup; -1 */
};

/*
 * F11's switch (doc/design-timemachine.md, "F11"): the record's TM flags,
 * read at the first pass before the points' first act, set by TM_SET.
 * Set, it wins; not set, dom0.conf's points line decides.
 */
struct tt_switch {
	int		read;
	uint32_t	tm;		/* KEYS_PLACE_TM_* */
	/* F11's status: what TM_STATUS sends, kept, not found each ask. */
	long		npoints;	/* the booted home's; -1 not found */
	int		homed;		/* listed with the home mapped */
	time_t		hours[POINTS_MAX];	/* newest first */
	uint64_t	frees[HELPER_TM_FREES];	/* an hour apart */
	uint32_t	nfree;
	time_t		free_hour;	/* the last reading's */
	uint32_t	last;		/* the last child's POINTS_* + 1 */
	uint32_t	make;		/* HELPER_TM_MAKE_*: F11's place */
	char		make_why[160];
	uint64_t	anchor_bytes;	/* the hour's look's: its own */
};

/* libtt's state, the caller's: its homes and the box's one job slot. */
struct tt {
	struct tt_host		host;
	int			points_conf;	/* dom0.conf's points line */
	struct tt_home		homes[TT_HOMES];
	struct tt_place		place;
	struct tt_rewrap	rewrap;
	struct tt_point		point;
	struct points_job	point_job;
	struct points_found	point_found[POINTS_MAX];
	uint64_t		point_room_ms;
	int			points_noreflink;
	int			points_dropped;
	int			points_thin_said; /* "thinning waits", once */
	/*
	 * A drop's why while more points may wait than one child's list
	 * holds (another session's, or past POINTS_MAX): monitor_points_finish
	 * drops the rest.  "" none.
	 */
	char			points_more[96];
	/* A drop's list's dir/first: the same again, its unlinks failed. */
	char			points_first[TT_DIR_MAX + POINTS_NAME_LEN + 2];
	time_t			anchor_hour;	/* the anchor's last look */
	struct tt_switch	tm;
};

_Static_assert(POINTS_MAX == HELPER_TM_POINTS, "F11's points are POINTS_MAX");

static uint64_t
tt_now_ms(const struct tt *t)
{
	return (t->host.now_ms(t->host.arg));
}

static int
tt_clock_synced(const struct tt *t)
{
	return (t->host.clock_synced(t->host.arg));
}

static int
tt_quitting(const struct tt *t)
{
	return (t->host.quitting(t->host.arg));
}

static time_t
tt_store_one(const struct tt *t)
{
	time_t	when = 0;

	(void)t->host.store_one(t->host.arg, &when);
	return (when);
}

static int
tt_store_timed(const struct tt *t)
{
	time_t	when;

	return (t->host.store_one(t->host.arg, &when) == 0);
}

static void
tt_store_put(const struct tt *t)
{
	t->host.store_put(t->host.arg);
}

static int
tt_keys_ready(const struct tt *t)
{
	return (t->host.keys_ready(t->host.arg));
}

/* The record of the session directory dir, open as sfd. */
static int
tt_record(const struct tt *t, const char *dir, int sfd,
    struct keys_place_rec *r)
{
	return (t->host.record(t->host.arg, sfd, dir, r));
}

static int
tt_record_put(const struct tt *t, const char *dir, int sfd,
    const struct keys_place_rec *r)
{
	return (t->host.record_put(t->host.arg, sfd, dir, r));
}

static int
tt_record_reseal(const struct tt *t, const char *dir, int sfd)
{
	return (t->host.record_reseal(t->host.arg, sfd, dir));
}

/* A dup of a directory's fd, the caller's to close; -1. */
static int
tt_fd_dup(int fd)
{
	return (fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 3));
}

/* A dup of h's directory's fd. */
static int
tt_home_fd(const struct tt_home *h)
{
	return (tt_fd_dup(h->dfd));
}

/*
 * The session directory dir in the store's tt/, made first when create
 * says so, opened beneath the store (no link, no ..): its fd, or -1.
 */
static int
tt_dir_open(const char *dir, int create)
{
	int	sfd, tfd = -1, dfd = -1;

	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (create && mkdirat(sfd, POINTS_STORE_DIR, 0700) != 0 &&
	    errno != EEXIST)
		goto out;
	if ((tfd = openat_beneath(sfd, POINTS_STORE_DIR, O_RDONLY | O_DIRECTORY,
	    0, 0)) < 0)
		goto out;
	if (create && mkdirat(tfd, dir, 0700) != 0 && errno != EEXIST)
		goto out;
	dfd = openat_beneath(tfd, dir, O_RDONLY | O_DIRECTORY, 0, 0);
out:
	if (tfd >= 0)
		(void)close(tfd);
	(void)close(sfd);
	return (dfd);
}

static struct keys_place_rec *
tt_record_scratch(const struct tt *t)
{
	return (t->host.record_scratch(t->host.arg));
}

static int
tt_home_key(const struct tt *t, uint8_t *out, size_t len)
{
	return (t->host.home_key(t->host.arg, out, len));
}

static int
tt_screen_hash(const struct tt *t, uint8_t *out, size_t len)
{
	return (t->host.screen_hash(t->host.arg, out, len));
}

/* Write exactly n bytes: a child's answer. */
static int
writen(int fd, const void *buf, size_t n)
{
	const uint8_t	*p = buf;
	ssize_t		 w;

	while (n > 0) {
		w = write(fd, p, n);
		if (w == -1 && errno == EINTR)
			continue;
		if (w <= 0)
			return (-1);
		p += w;
		n -= (size_t)w;
	}
	return (0);
}

/* The store's free bytes, one reading an hour, the last HELPER_TM_FREES. */
static void
monitor_tm_free(struct tt *t, uint64_t free)
{
	time_t	h = time(NULL) / 3600;

	if (t->tm.nfree > 0 && h == t->tm.free_hour)
		return;
	t->tm.free_hour = h;
	if (t->tm.nfree == HELPER_TM_FREES) {
		memmove(t->tm.frees, t->tm.frees + 1,
		    (HELPER_TM_FREES - 1) * sizeof(t->tm.frees[0]));
		t->tm.nfree--;
	}
	t->tm.frees[t->tm.nfree++] = free;
}

static int
monitor_points_on(struct tt *t)
{
	return ((t->tm.tm & KEYS_PLACE_TM_SET) ?
	    (t->tm.tm & KEYS_PLACE_TM_ON) != 0 : t->points_conf);
}

static struct tt_home *monitor_place_home(struct tt *t, const char **label);
struct place_out;
static void	monitor_place_made(struct tt *t, struct place_out *o);

/*
 * The booted home's points into t->tm, newest first: at the first
 * pass and after each point child, never each ask.
 */
static void
monitor_tm_list(struct tt *t)
{
	struct points_found	*f = t->point_found;
	struct tt_home		*h;
	const char		*label;
	long			 n, i;

	t->tm.npoints = -1;
	if ((h = monitor_place_home(t, &label)) == NULL)
		return;
	t->tm.homed = 1;
	n = points_list(h->dfd, points_top(time(NULL)), f, POINTS_MAX);
	for (i = 0; i < n; i++)
		t->tm.hours[i] = f[i].hour;
	t->tm.npoints = n;
}

/* The record's switch into t->tm; one that does not open, none. */
static void
monitor_tm_read(struct tt *t)
{
	struct keys_place_rec	 r;
	struct tt_home		*h;
	const char		*label;
	int			 sfd, rc;

	/* The switch is the home's: read once one is mapped. */
	if ((h = monitor_place_home(t, &label)) == NULL ||
	    (sfd = tt_home_fd(h)) < 0)
		return;
	t->tm.read = 1;
	t->tm.tm = 0;
	if ((rc = tt_record(t, h->dir, sfd, &r)) < 0)
		warnx("monitor: points: the record does not open: dom0.conf "
		    "decides");
	else
		t->tm.tm = r.flags & KEYS_PLACE_TM;
	if (t->tm.tm & KEYS_PLACE_TM_SET)
		warnx("monitor: points: %s, set in F11",
		    t->tm.tm & KEYS_PLACE_TM_ON ? "on" : "off");
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
}

/*
 * The point child: t->point_job, with the store at 3 and the image
 * at 4, nothing else of the monitor's past stdio: another image's flock
 * must not live on in it.
 */
#define POINT_FD_STORE	3
#define POINT_FD_IMG	4
#define POINT_FD_DEV	5	/* the home's device, synced before a compare */
static int
monitor_points_fork(struct tt *t)
{
	struct points_job	*j = &t->point_job;
	pid_t			 pid;
	int			 hs, hi = -1, hd = -1;

	if ((pid = fork()) != 0)
		return (pid < 0 ? -1 : (int)pid);
	if ((hs = fcntl(j->store_fd, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (j->img_fd >= 0 && (hi = fcntl(j->img_fd, F_DUPFD_CLOEXEC, 10)) <
	    0) || (j->dev_fd >= 0 && (hd = fcntl(j->dev_fd, F_DUPFD_CLOEXEC,
	    10)) < 0) || dup3(hs, POINT_FD_STORE, O_CLOEXEC) !=
	    POINT_FD_STORE || (hi >= 0 && dup3(hi, POINT_FD_IMG, O_CLOEXEC) !=
	    POINT_FD_IMG) || (hd >= 0 && dup3(hd, POINT_FD_DEV, O_CLOEXEC) !=
	    POINT_FD_DEV))
		_exit(POINTS_FAILED);
	closefrom(POINT_FD_DEV + 1);
	j->store_fd = POINT_FD_STORE;
	j->img_fd = hi >= 0 ? POINT_FD_IMG : -1;
	j->dev_fd = hd >= 0 ? POINT_FD_DEV : -1;
	_exit(points_run(j));
}

/* The child started on the job: its state, and the store fd closed. */
static void
monitor_points_start(struct tt *t, int slot, const char *dm, const char *name)
{
	int	pid = monitor_points_fork(t);

	if (t->point_job.dev_fd >= 0)
		(void)close(t->point_job.dev_fd);
	t->point_job.dev_fd = -1;
	if (pid < 0) {
		warn("monitor: points: fork");
		(void)close(t->point_job.store_fd);
		return;
	}
	t->point.dfd = t->point_job.store_fd;	/* its .part, after */
	t->point.pid = (pid_t)pid;
	t->point.reaped = t->point.killed = 0;
	t->point.by_ms = tt_now_ms(t) + MONITOR_POINT_MS;
	t->point.slot = slot;
	(void)strlcpy(t->point.dm, dm, sizeof(t->point.dm));
	(void)strlcpy(t->point.name, name, sizeof(t->point.name));
}

/*
 * The clock's gate (tm_clock) for ms's home: the newest hour is its
 * newest point as the boot found it, or copied, the record's last copy
 * (0 none), when that is newer: a store with no points still has the
 * place's history to lose.  Unknown until the home's first point tick.
 */
static void
monitor_clock(struct tt *t, const struct tt_home *ms, time_t copied,
    struct tm_clock *ck)
{
	tm_clock(time(NULL), tt_clock_synced(t), ms->pt_newest_known,
	    ms->pt_newest > copied ? ms->pt_newest : copied,
	    tt_store_one(t), ck);
}

/*
 * Session i's directory, when it has one, as j's store: its anchor and
 * its points into j's list, at most POINTS_MAX.  0 nothing to drop or
 * no directory, 1 a list, -1 past the last session.
 */
static int
monitor_points_drop_dir(struct tt *t, size_t i, struct points_job *j,
    char *dir)
{
	const char	*l, *session;
	long		 n, k;
	int		 dfd;

	if ((l = t->host.label(t->host.arg, i, &session)) == NULL)
		return (-1);
	if (l[0] == '\0' || t->host.dir(t->host.arg, session, dir) != 0 ||
	    (dfd = tt_dir_open(dir, 0)) < 0)
		return (0);
	/* No point or copy runs: what a killed one left goes first. */
	(void)tm_parts_sweep(dfd);
	j->nthin = 0;
	/* The anchor goes with the points: the next copy whole. */
	if (faccessat(dfd, POINTS_ANCHOR, F_OK, AT_SYMLINK_NOFOLLOW) == 0)
		(void)strlcpy(j->thin[j->nthin++], POINTS_ANCHOR,
		    sizeof(j->thin[0]));
	if ((n = points_list(dfd, points_top(time(NULL)), t->point_found,
	    POINTS_MAX - j->nthin)) > 0)
		for (k = 0; k < n; k++)
			memcpy(j->thin[j->nthin++], t->point_found[k].name,
			    POINTS_NAME_LEN + 1);
	if (j->nthin == 0) {
		(void)close(dfd);
		return (0);
	}
	j->store_fd = dfd;
	return (1);
}

/*
 * Every point of the world's sessions deleted, in point children, a list
 * of POINTS_MAX of one session's each; again, the rest after each list:
 * a list whose first name is the last one's means its unlinks failed,
 * and it stops.
 */
static void
monitor_points_drop(struct tt *t, const char *why, int again)
{
	struct points_job	*j = &t->point_job;
	char			 dir[TT_DIR_MAX + 1];
	char			 first[sizeof(t->points_first)];
	size_t			 i;
	int			 r = 0;

	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = j->store_fd = -1;
	for (i = 0; (r = monitor_points_drop_dir(t, i, j, dir)) == 0; i++)
		;
	if (r < 0)
		return;			/* none left */
	(void)snprintf(first, sizeof(first), "%s/%s", dir, j->thin[0]);
	if (again && strcmp(first, t->points_first) == 0) {
		(void)close(j->store_fd);
		return;
	}
	(void)strlcpy(t->points_first, first, sizeof(t->points_first));
	(void)strlcpy(t->points_more, why, sizeof(t->points_more));
	if (!again)
		warnx("monitor: points: %s: every point goes", why);
	monitor_points_start(t, -1, "", "");
}

/*
 * The clock's gate for ms's home, n points found: the newest
 * as the boot found it.  -1: the clock is behind it, no point.
 */
static int
monitor_points_gate(struct tt *t, struct tt_home *ms, long n, int take,
    struct tm_clock *ck)
{
	if (!ms->pt_newest_known) {
		ms->pt_newest = n > 0 ? t->point_found[0].hour : 0;
		ms->pt_newest_known = 1;
	}
	monitor_clock(t, ms, 0, ck);
	if (take && !ck->point) {
		warnx("monitor: points: the clock is behind the newest point: "
		    "no point");
		return (-1);
	}
	if (!ck->thin && !t->points_thin_said) {
		t->points_thin_said = 1;
		warnx("monitor: points: thinning waits: the clock is not "
		    "confirmed");
	}
	return (0);
}

/*
 * A point of ms's home for the hour: none when one is there, or the store
 * is under 5% free (its thinning still runs); else the child, with the
 * thinning's list.  take 0 (points off in F11): no point, the kept ones
 * thinned as the keep set says, the child only when one goes.
 */
static void
monitor_points_take(struct tt *t, struct tt_home *ms, time_t hour, int take)
{
	struct points_job	*j = &t->point_job;
	struct points_found	*f = t->point_found;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	char			 h[POINTS_HOUR_LEN + 1];
	int			 sfd, plan;
	long			 n;

	if (statvfs(SESSION_IMAGE_ROOT, &sv) != 0)
		return;
	if ((sfd = tt_home_fd(ms)) < 0)
		return;
	if ((n = points_list(sfd, points_top(time(NULL)), f,
	    POINTS_MAX)) < 0 || points_hour(hour, h) != 0) {
		warnx("monitor: points: the points not listed");
		(void)close(sfd);
		return;
	}
	if (monitor_points_gate(t, ms, n, take, &ck) != 0) {
		(void)close(sfd);
		return;
	}
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	plan = tm_points_plan(f, n, hour, time(NULL), take, points_room(
	    sv.f_bavail, sv.f_blocks), ck.thin, tm_points_newest(f, n,
	    time(NULL), tt_clock_synced(t)), j);
	if (plan == TM_PT_EXISTS)
		warnx("monitor: points: this hour's is there");
	if (plan == TM_PT_LOW)
		warnx("monitor: points: the store is under %d%% free: "
		    "no point", POINTS_LOW_PCT);
	if (plan == TM_PT_EXISTS || plan == TM_PT_NONE ||
	    (plan == TM_PT_LOW && j->nthin == 0)) {
		(void)close(sfd);
		return;
	}
	if (plan == TM_PT_THIN || plan == TM_PT_LOW) {
		monitor_points_start(t, -1, "", "");
		return;
	}
	j->img_fd = ms->dc.img_fd;
	/* Its file system synced before the compare (mon_points.h). */
	j->dev_fd = open(ms->dc.node, O_RDONLY | O_CLOEXEC);
	(void)strlcpy(j->dm, ms->dc.name, sizeof(j->dm));
	(void)strlcpy(j->name, h, sizeof(j->name));
	monitor_points_start(t, (int)(ms - t->homes), j->dm, j->name);
}

/*
 * The child reaped: its home's device resumed, and seen so (else kept,
 * and tried each pass after); a home its session released meanwhile
 * closed.
 */
static void
monitor_points_device(struct tt *t)
{
	if (t->point.dm[0] != '\0' && !tm_resumed(t->point.dm,
	    dmcrypt_resume, dmcrypt_suspended)) {
		warnx("monitor: points: the home did not resume: trying again");
		(void)strlcpy(t->point.unresumed, t->point.dm,
		    sizeof(t->point.unresumed));
	}
	if (t->point.have_held) {
		(void)dmcrypt_close(&t->point.held);
		t->point.have_held = 0;
	}
}

/*
 * The monitor's end: a point child killed and reaped, its home resumed
 * and what it held closed, before the sessions go (no tick runs after;
 * a .part is the next boot's sweep).
 */
static void
monitor_points_stop(struct tt *t)
{
	if (t->point.pid != -1) {
		(void)session_kill(t->point.pid, 0, 5000, NULL);
		t->point.pid = -1;
		monitor_points_device(t);
		t->point.dm[0] = '\0';
		(void)close(t->point.dfd);
		t->point.dfd = -1;
	}
	if (t->point.unresumed[0] != '\0' &&
	    !tm_resumed(t->point.unresumed, dmcrypt_resume,
	    dmcrypt_suspended))
		warnx("monitor: points: the home did not resume");
	t->point.unresumed[0] = '\0';
	t->points_more[0] = '\0';
}

/* The child reaped: the device resumed, what it held closed, said. */
static void
monitor_points_finish(struct tt *t)
{
	static const char *const	 what[] = { "a point taken",
					    "unchanged: no point",
					    "this hour's is there",
					    "the store has no reflink: no points",
					    "points thinned", "a point failed" };
	char				 part[POINTS_NAME_LEN + sizeof(".part")];
	char				 why[sizeof(t->points_more)];
	int				 code = -1, fd;

	monitor_points_device(t);
	if (t->point.name[0] != '\0') {
		(void)snprintf(part, sizeof(part), "%s.part",
		    t->point.name);
		(void)unlinkat(t->point.dfd, part, 0);
	}
	(void)close(t->point.dfd);
	t->point.dfd = -1;
	if (WIFEXITED(t->point.status))
		code = WEXITSTATUS(t->point.status);
	if (code == POINTS_NOREFLINK)
		t->points_noreflink = 1;
	if (t->point.killed)
		warnx("monitor: points: the point child, past %d s, killed",
		    MONITOR_POINT_MS / 1000);
	else if (code < POINTS_TAKEN || code > POINTS_FAILED)
		warnx("monitor: points: the point child died");
	else
		warnx("monitor: points: %s", what[code]);
	tt_store_put(t);
	/*
	 * The point's home's record sealed again at each point; a new
	 * point, its copy to the place.
	 */
	if (t->place.child == -1 && t->point.slot >= 0 &&
	    t->homes[t->point.slot].active &&
	    (fd = tt_home_fd(&t->homes[t->point.slot])) >= 0) {
		if (tt_record_reseal(t, t->homes[t->point.slot].dir, fd) < 0)
			warnx("monitor: place: the record is not sealed again");
		(void)close(fd);
		tt_store_put(t);
	}
	if (code == POINTS_TAKEN)
		tm_round_poke(&t->place.r);
	t->point.pid = -1;
	t->point.slot = -1;
	t->point.dm[0] = t->point.name[0] = '\0';
	t->tm.last = code >= POINTS_TAKEN && code <= POINTS_FAILED &&
	    !t->point.killed ? (uint32_t)code + 1 : POINTS_FAILED + 1;
	/* A drop with more than one list holds: the rest now. */
	(void)strlcpy(why, t->points_more, sizeof(why));
	t->points_more[0] = '\0';
	if (why[0] != '\0' && code == POINTS_THINNED && !t->point.killed)
		monitor_points_drop(t, why, 1);
	monitor_tm_list(t);
}

/* The anchor kept: what it alone holds, F11's. */
static void
monitor_anchor_kept(struct tt *t, int sfd)
{
	int64_t	own;
	int	afd;

	t->tm.anchor_bytes = 0;
	if ((afd = openat_beneath(sfd, POINTS_ANCHOR, O_RDONLY, 0, 0)) < 0)
		return;
	if ((own = points_unshared(afd)) > 0)
		t->tm.anchor_bytes = (uint64_t)own;
	(void)close(afd);
}

/*
 * Once an hour, before the hour's point: the booted world's anchor
 * dropped, in a point child, when tm_anchor_drop says why.
 * Points off kills a running copy first, as the 1% rule does; for the
 * rest a copy runs to its end, and the look is tried each pass after.  1
 * when the pass is the drop's.
 */
static int
monitor_anchor_check(struct tt *t, time_t hour)
{
	struct points_job	*j = &t->point_job;
	struct keys_place_rec	 r;
	struct tt_home		*ms;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	const char		*label, *why = NULL;
	time_t			 copied = 0;
	int			 sfd, rc;

	if ((ms = monitor_place_home(t, &label)) == NULL ||
	    statvfs(SESSION_IMAGE_ROOT, &sv) != 0 ||
	    (sfd = tt_home_fd(ms)) < 0) {
		t->tm.anchor_bytes = 0;
		t->anchor_hour = hour;
		return (0);
	}
	/* A record that does not open: nothing known, the anchor kept. */
	if (faccessat(sfd, POINTS_ANCHOR, F_OK, AT_SYMLINK_NOFOLLOW) == 0 &&
	    (rc = tt_record(t, ms->dir, sfd, &r)) >= 0) {
		if (rc == 0 && r.anchor.copy[0] != '\0' &&
		    points_hour_parse(r.anchor.hour, &copied) != 0)
			copied = 0;
		explicit_bzero(&r, sizeof(r));
		monitor_clock(t, ms, copied, &ck);
		why = tm_anchor_drop(monitor_points_on(t), points_room(
		    sv.f_bavail, sv.f_blocks), ck.thin, time(NULL), copied);
	}
	if (why == NULL) {
		monitor_anchor_kept(t, sfd);
		(void)close(sfd);
		t->anchor_hour = hour;
		return (0);
	}
	if (t->place.child != -1) {
		if (!monitor_points_on(t))
			monitor_place_kill(t, why);
		(void)close(sfd);
		return (0);
	}
	warnx("monitor: place: the anchor dropped: %s", why);
	t->tm.anchor_bytes = 0;
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	(void)strlcpy(j->thin[0], POINTS_ANCHOR, sizeof(j->thin[0]));
	j->nthin = 1;
	t->anchor_hour = hour;
	monitor_points_start(t, -1, "", "");
	return (1);
}

/*
 * The point child's turn: a home left suspended resumed, a child reaped
 * finished, one past its time killed.  1 while either holds the tick.
 */
static int
monitor_points_child(struct tt *t, uint64_t now)
{
	if (t->point.unresumed[0] != '\0') {
		if (tm_resumed(t->point.unresumed, dmcrypt_resume,
		    dmcrypt_suspended)) {
			warnx("monitor: points: the home resumed");
			t->point.unresumed[0] = '\0';
		}
		return (1);
	}
	if (t->point.pid == -1)
		return (0);
	if (t->point.reaped)
		monitor_points_finish(t);
	else if (!t->point.killed && now >= t->point.by_ms) {
		(void)kill(t->point.pid, SIGKILL);
		t->point.killed = 1;
	}
	return (1);
}

/*
 * The 1% rule, once a minute: the store's free bytes kept for F11, and
 * under 1% free a copy killed, else every point dropped.  1 it acted.
 */
static int
monitor_points_room(struct tt *t, uint64_t now)
{
	struct statvfs	sv;

	if (now < t->point_room_ms)
		return (0);
	t->point_room_ms = now + MONITOR_POINT_ROOM_MS;
	if (statvfs(SESSION_IMAGE_ROOT, &sv) != 0)
		return (0);
	monitor_tm_free(t, (uint64_t)sv.f_bavail * sv.f_frsize);
	if (sv.f_blocks == 0 ||
	    points_room(sv.f_bavail, sv.f_blocks) != POINTS_ROOM_FULL)
		return (0);
	/* A copy holds a point and the anchor: it goes first. */
	if (t->place.child != -1) {
		monitor_place_kill(t, "the store is under 1% free");
		t->point_room_ms = 0;
		return (1);
	}
	monitor_points_drop(t, "the store is under 1% free", 0);
	return (1);
}

/*
 * Each pass: a live child finished or, past its time, killed; each
 * minute the 1% rule; each hour the anchor's look; points = 0 drops the
 * points once; each hour, the first mapped home with no try this hour
 * gets its point.  One at a time.
 */
static void
monitor_points_tick(struct tt *t)
{
	struct tt_home	*ms;
	uint64_t	 now = tt_now_ms(t);
	time_t		 sec, hour;
	size_t		 i;

	if (monitor_points_child(t, now))
		return;
	if (!tt_store_timed(t) || tt_quitting(t))
		return;
	if (monitor_points_room(t, now))
		return;
	/* The master held first: a world's record is its. */
	if (!t->tm.read && tt_keys_ready(t)) {
		monitor_tm_read(t);
		monitor_tm_list(t);
	}
	/* The home mapped after that pass: F11's list once more, its. */
	if (t->tm.read && !t->tm.homed)
		monitor_tm_list(t);
	sec = time(NULL);
	hour = sec - sec % 3600;
	if (t->tm.read && t->anchor_hour != hour &&
	    monitor_anchor_check(t, hour))
		return;
	/*
	 * Off by dom0.conf, F11 not set: every point goes, once, and never
	 * under a running copy, which holds a point and moves the anchor.
	 */
	if (!monitor_points_on(t) && !(t->tm.tm & KEYS_PLACE_TM_SET)) {
		if (tm_points_drop_now(0, t->tm.tm,
		    t->points_dropped, t->place.child != -1)) {
			t->points_dropped = 1;
			monitor_points_drop(t, "points = 0", 0);
		}
		return;
	}
	if (t->points_noreflink)
		return;
	for (i = 0; i < TT_HOMES; i++) {
		ms = &t->homes[i];
		if (!tm_point_due(ms->active, ms->pt_hour, hour,
		    dmcrypt_mounted, ms->dc.node))
			continue;
		ms->pt_hour = hour;
		monitor_points_take(t, ms, hour, monitor_points_on(t));
		return;
	}
}

/*
 * A home's backup place (doc/design-timemachine-place.md, "Copying", "The
 * scrub", "The place gone"): one copy child at a time, never waited for,
 * never during a point; its VM the monitor's own (session_backup_config,
 * alone), launched here, its bus given to the child.  After each point, at
 * the boot's first pass and when a USB disk comes, the record is read: a
 * world whose record says none starts no VM.  The candidates are the USB
 * disks the box authorized, opened O_EXCL (the boot disk, swmdata's,
 * refuses that), the one the place was last found on first; one that
 * says absent, the next.  Both reaped, the child's result: only the
 * anchor's fields and the unclean flag merged into the record as it is
 * then, the store its one time back.  A copy is marked unclean in
 * the record before it starts, so a power cut leaves it so; a job that
 * wrote nothing puts the flag back.  No log line names a home or an hour.
 */

/*
 * The USB disks the box authorized: /sys/block's whole disks under a USB
 * device whose authorized is 1, the place's last first.  How many.
 */
static size_t
monitor_place_disks(struct tt *t, struct monitor_place_disk *d, size_t max)
{
	struct dirent	*de;
	struct stat	 st;
	char		 p[PATH_MAX + 32], real[PATH_MAX], *slash;
	size_t		 n = 0, i;
	DIR		*dir;
	int		 fd, ok;

	if ((dir = opendir("/sys/block")) == NULL)
		return (0);
	while (n < max && (de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "sd", 2) != 0 ||
		    strlen(de->d_name) >= sizeof(d[n].name))
			continue;
		(void)snprintf(p, sizeof(p), "/sys/block/%s/device",
		    de->d_name);
		if (realpath(p, real) == NULL || strstr(real, "/usb") == NULL)
			continue;
		/* Up to the USB device: the directory with authorized. */
		ok = 0;
		while ((slash = strrchr(real, '/')) != NULL && slash != real) {
			*slash = '\0';
			(void)snprintf(p, sizeof(p), "%s/idVendor", real);
			if (access(p, F_OK) != 0)
				continue;
			(void)snprintf(p, sizeof(p), "%s/authorized", real);
			if ((fd = open(p, O_RDONLY | O_CLOEXEC)) >= 0) {
				char	c = '0';

				ok = read(fd, &c, 1) == 1 && c == '1';
				(void)close(fd);
			}
			break;
		}
		(void)snprintf(p, sizeof(p), "/dev/%s", de->d_name);
		if (!ok || stat(p, &st) != 0 || !S_ISBLK(st.st_mode))
			continue;
		d[n].dev = st.st_rdev;
		(void)strlcpy(d[n].name, de->d_name, sizeof(d[n].name));
		n++;
	}
	(void)closedir(dir);
	for (i = 1; i < n; i++)
		if (d[i].dev == t->place.r.found) {
			struct monitor_place_disk	sw = d[0];

			d[0] = d[i];
			d[i] = sw;
			break;
		}
	return (n);
}

/* The first home's session: its label, or NULL. */
static struct tt_home *
monitor_place_home(struct tt *t, const char **label)
{
	size_t	i;

	for (i = 0; i < TT_HOMES; i++)
		if (t->homes[i].active) {
			*label = t->homes[i].label;
			return (&t->homes[i]);
		}
	return (NULL);
}

/*
 * The copy child: the job, its fds at 3 (the answer), 4 (the bus), 5 (the
 * point), 6 (the anchor), both read-only, and 7 (a make's key child),
 * nothing else of the monitor's past stdio, no store (the anchor moves
 * after, in a child of its own); the result written to 3.
 */
#define PLACE_FD_CH	3
#define PLACE_FD_BUS	4
#define PLACE_FD_POINT	5
#define PLACE_FD_ANCHOR	6
#define PLACE_FD_KEYS	7
#define PLACE_FDS	5
static pid_t
monitor_place_fork(struct place_job *j, int ch, int bus)
{
	struct backup_vm	vm;
	struct place_out	o;
	int			src[PLACE_FDS], h[PLACE_FDS], i;
	int			dst[PLACE_FDS] = { PLACE_FD_CH, PLACE_FD_BUS,
				    PLACE_FD_POINT, PLACE_FD_ANCHOR,
				    PLACE_FD_KEYS };
	pid_t			pid;

	if ((pid = fork()) != 0)
		return (pid);
	src[0] = ch;
	src[1] = bus;
	src[2] = j->point_fd;
	src[3] = j->anchor_fd;
	src[4] = j->keys_fd;
	/* Out of the way first, so no dup lands on another. */
	for (i = 0; i < PLACE_FDS; i++)
		if ((h[i] = src[i] < 0 ? -1 : fcntl(src[i], F_DUPFD_CLOEXEC,
		    10)) < 0 && src[i] >= 0)
			_exit(PLACE_FAILED);
	for (i = 0; i < PLACE_FDS; i++)
		if (h[i] >= 0 && dup3(h[i], dst[i], O_CLOEXEC) != dst[i])
			_exit(PLACE_FAILED);
	closefrom(PLACE_FD_KEYS + 1);
	for (i = 2; i < PLACE_FDS; i++)
		if (h[i] < 0)
			(void)close(dst[i]);
	j->point_fd = h[2] >= 0 ? PLACE_FD_POINT : -1;
	j->anchor_fd = h[3] >= 0 ? PLACE_FD_ANCHOR : -1;
	j->keys_fd = h[4] >= 0 ? PLACE_FD_KEYS : -1;
	if (place_cage() != 0 || backup_vm_attach(&vm, PLACE_FD_BUS) != 0)
		_exit(PLACE_FAILED);
	(void)place_run(&vm, j, &o);
	explicit_bzero(j, sizeof(*j));
	(void)writen(PLACE_FD_CH, &o, sizeof(o));
	_exit(o.code);
}

/*
 * Every point and the anchor kept; the place's job killed, its VM too,
 * or the VM alone when its child never started.
 */
static void
monitor_place_kill(struct tt *t, const char *why)
{
	if (t->place.killed || (t->place.child == -1 &&
	    t->place.vmm == -1))
		return;
	warnx("monitor: place: %s: the copy killed", why);
	if (t->place.child != -1)
		(void)kill(t->place.child, SIGKILL);
	if (t->place.vmm != -1)
		(void)kill(t->place.vmm, SIGKILL);
	t->place.killed = 1;
}

/*
 * The backup VM launched on dfd (the place's disk, -1 none; the VMM's
 * open is this one, so its O_EXCL holds) and j's point, and the child
 * forked on j: the job runs.  reach 0: no NIC; else an NFS or SMB place's
 * port on the switch (the host's, tt_host.vm_start).  0, or -1 said.  The
 * caller closes its fds.
 */
static int
monitor_place_launch(struct tt *t, struct place_job *j, int dfd, int reach)
{
	int	cv[2] = { -1, -1 }, rc = -1, bus;
	pid_t	pid;

	if ((pid = t->host.vm_start(t->host.arg, dfd, j->point_fd, reach,
	    &bus)) < 0)
		return (-1);
	t->place.vmm = pid;
	t->place.killed = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0) {
		monitor_place_kill(t, "no answer for its child");
		(void)close(bus);
		goto out;
	}
	pid = monitor_place_fork(j, cv[1], bus);
	(void)close(bus);	/* the child's now */
	if (pid < 0) {
		warn("monitor: place: fork");
		monitor_place_kill(t, "no child for it");
		goto out;
	}
	t->place.child = pid;
	t->place.ch = cv[0];
	cv[0] = -1;
	t->place.child_done = t->place.killed = 0;
	t->place.moving = 0;
	t->place.by_ms = j->by_ms;
	t->place.late = 0;
	t->place.mode = j->mode;
	t->place.running = 1;
	rc = 0;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	return (rc);
}

/* tm_place_begin's write and launch, for monitor_place_start. */
struct monitor_place_go {
	struct tt	*t;
	int		 sfd, dfd, reach;
	struct place_job *j;
};

static int
monitor_place_rec_put(void *arg, const struct keys_place_rec *r)
{
	const struct monitor_place_go	*bc = arg;
	int				 rc;

	rc = tt_record_put(bc->t, bc->t->place.dir, bc->sfd, r);
	tt_store_put(bc->t);
	return (rc);
}

static int
monitor_place_go(void *arg, const struct keys_place_rec *r)
{
	const struct monitor_place_go	*bc = arg;

	bc->j->rec = *r;
	return (monitor_place_launch(bc->t, bc->j, bc->dfd, bc->reach));
}

/*
 * A copy unclean until it ends, a power cut leaving it so: the record
 * marked, then the VM launched (tm_place_begin).  0 the job runs.
 */
static int
monitor_place_begin(struct monitor_place_go *bc, struct keys_place_rec *rec)
{
	struct tt	*t = bc->t;
	int		 r;

	if ((r = tm_place_begin(rec, &bc->j->rec, bc->j->mode, &t->place.was,
	    monitor_place_rec_put, monitor_place_go, bc)) == -1)
		warnx("monitor: place: the record is not written");
	return (r == 0 ? 0 : -1);
}

/*
 * A job on the place: the record read (none: nothing), something new
 * for a copy (tm_copy_new), a candidate disk not tried this round, a
 * copy's record marked unclean (a scrub's not: it writes no copy), the
 * VM launched, the child forked.  0 when one runs, -1 when none could,
 * 1 when it waits (a network place's port, the net VM or the uplink's
 * carrier not ready yet), 2 a network place with no network: again at
 * the retry.
 */
/*
 * The world's record, on the secrets' page, and F6's absent from it: the
 * place it names and its newest copy.  -1: none, or it does not open.
 */
static int
monitor_place_record(struct tt *t, int sfd, struct keys_place_rec *rec)
{
	int	r;

	if ((r = tt_record(t, t->place.dir, sfd, rec)) != 0) {
		if (r < 0)
			warnx("monitor: place: the record does not open");
		return (-1);
	}
	t->place.kind = rec->kind;
	memcpy(t->place.newest, rec->anchor.hour, sizeof(t->place.newest));
	t->place.newest[sizeof(t->place.newest) - 1] = '\0';
	t->place.pending = (rec->flags & KEYS_PLACE_PENDING) != 0;
	return (0);
}

/*
 * An NFS or SMB place: the backup VM's own port on the net
 * VM's switch, of the booted world's reach.  With no such path no job
 * runs, and F6 says so: never "absent", never dom0's tap.  A port the
 * net VM has not dropped yet waits for the next round.  0 and *net go;
 * else monitor_place_start's answer: -1 none, 1 waits, 2 the retry.
 */
static int
monitor_place_net(struct tt *t, const struct tt_home *ms, uint32_t kind,
    int *net)
{
	int	busy, wait;

	*net = t->host.vm_net(t->host.arg, kind, ms->reach, &busy, &wait);
	if (*net == TM_NET_NO) {
		if (!t->place.nonet)
			warnx("monitor: place: no network for the backup VM");
		t->place.nonet = 1;
		return (2);
	}
	t->place.nonet = 0;
	if (*net == TM_NET_SWITCH && busy)
		return (-1);
	/* The net VM routes the port once it is ready: the job waits. */
	if (*net == TM_NET_SWITCH && wait)
		return (1);
	return (0);
}

/* A copy's point: the newest, when the place has not got it; -1 none. */
static int
monitor_place_point(struct tt *t, int sfd, const struct keys_place_rec *rec,
    char hour[16])
{
	struct points_found	*f = t->point_found;
	long			 np, nw;

	if ((np = points_list(sfd, points_top(time(NULL)), f,
	    POINTS_MAX)) <= 0 ||
	    (nw = tm_points_newest(f, np, time(NULL),
	    tt_clock_synced(t))) < 0 ||
	    points_hour(f[nw].hour, hour) != 0 || !tm_copy_new(rec, hour))
		return (-1);
	return (openat_beneath(sfd, f[nw].name, O_RDONLY, 0, 0));
}

/* A USB place's disk, the round's pick, opened; -1 none to try, said. */
static int
monitor_place_disk(struct tt *t, int mode)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	dev_t				 devs[MONITOR_PLACE_DISKS];
	char				 dev[64];
	size_t				 n, i;
	long				 pick;
	int				 dfd = -1;

	n = monitor_place_disks(t, d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n; i++)
		devs[i] = d[i].dev;
	while (dfd < 0 && (pick = tm_round_pick(&t->place.r, mode, devs,
	    n)) >= 0) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", d[pick].name);
		if ((dfd = open(dev, O_RDWR | O_EXCL | O_CLOEXEC |
		    O_NOCTTY)) >= 0)
			t->place.disk = d[pick].dev;
		else if (mode == PLACE_JOB_SCRUB)
			break;		/* the place's own disk alone */
	}
	if (dfd < 0 && !t->place.have_last)
		warnx("monitor: place: %s not there, newest copy %s",
		    place_kind_name(t->place.kind), t->place.newest[0] !=
		    '\0' ? t->place.newest : "none");
	return (dfd);
}

/* The job's end and its thinning's gate, from the home and the record. */
static void
monitor_place_job(struct tt *t, const struct tt_home *ms,
    const struct keys_place_rec *rec, struct place_job *j)
{
	struct tm_clock	ck;
	struct stat	st;
	time_t		copied;

	j->now = time(NULL);
	/* Its end from the home's size, not from anything the child says. */
	j->by_ms = tm_place_by(tt_now_ms(t),
	    fstat(ms->dc.img_fd, &st) == 0 ? (uint64_t)st.st_blocks *
	    512 : 0);
	/* The place's thinning waits for the clock as the store's does. */
	if (rec->anchor.copy[0] == '\0' ||
	    points_hour_parse(rec->anchor.hour, &copied) != 0)
		copied = 0;
	monitor_clock(t, ms, copied, &ck);
	j->thin_wait = !ck.thin;
}

static int
monitor_place_start(struct tt *t, int mode)
{
	struct tt_home			*ms;
	struct place_job		 j;
	const char			*label;
	struct keys_place_rec		*rec;
	struct monitor_place_go		 bc;
	int				 sfd = -1, dfd = -1, rc = -1, net;

	memset(&j, 0, sizeof(j));
	j.point_fd = j.anchor_fd = j.keys_fd = -1;
	/* The record on the secrets' page: the copy child forks with it. */
	if ((ms = monitor_place_home(t, &label)) == NULL ||
	    (rec = tt_record_scratch(t)) == NULL)
		return (-1);
	if ((sfd = tt_home_fd(ms)) < 0)
		return (-1);
	(void)strlcpy(t->place.dir, ms->dir, sizeof(t->place.dir));
	if (monitor_place_record(t, sfd, rec) != 0)
		goto out;			/* none: no VM, ever */
	if ((rc = monitor_place_net(t, ms, rec->kind, &net)) != 0)
		goto out;
	rc = -1;
	if (mode == PLACE_JOB_COPY &&
	    (j.point_fd = monitor_place_point(t, sfd, rec, j.hour)) < 0)
		goto out;		/* nothing new to copy: no VM */
	if (net == TM_NET_NONE && (dfd = monitor_place_disk(t, mode)) < 0)
		goto out;		/* no disk to try: the round ends */
	if (net == TM_NET_SWITCH)
		t->place.disk = 0;	/* a network place has none */
	j.anchor_fd = openat_beneath(sfd, POINTS_ANCHOR, O_RDONLY, 0, 0);
	j.mode = mode;
	monitor_place_job(t, ms, rec, &j);
	bc.t = t;
	bc.sfd = sfd;
	bc.dfd = dfd;
	bc.reach = net == TM_NET_SWITCH ? ms->reach : 0;
	bc.j = &j;
	rc = monitor_place_begin(&bc, rec);
	/* The point the copy reads is the one the anchor moves to. */
	if (rc == 0 && j.point_fd >= 0) {
		t->place.point_fd = j.point_fd;
		j.point_fd = -1;
	}
	/* The home's, its merge's and anchor's, also if its session goes. */
	if (rc == 0) {
		t->place.dfd = sfd;
		sfd = -1;
	}
out:
	if (dfd >= 0)
		(void)close(dfd);	/* the VMM's open holds O_EXCL */
	if (j.point_fd >= 0)
		(void)close(j.point_fd);
	if (j.anchor_fd >= 0)
		(void)close(j.anchor_fd);
	if (sfd >= 0)
		(void)close(sfd);
	explicit_bzero(rec, sizeof(*rec));
	explicit_bzero(&j, sizeof(j));
	return (rc);
}

/*
 * The anchor child: the point file the copy read (pfd), cloned
 * over the anchor in the store (place_anchor_move), its fields from a,
 * written to 3.  Its fds at 3 (the answer), 4 (the store) and 5 (the
 * point); no bus, nothing of the VM's: the copy child that spoke to it is
 * gone.
 */
static pid_t
monitor_anchor_fork(struct tt *t, int ch, int sfd, int pfd,
    const struct keys_place_anchor *a)
{
	struct keys_place_anchor	na = *a;
	int				src[3], h[3], i;
	pid_t				pid;

	if ((pid = fork()) != 0)
		return (pid);
	src[0] = ch;
	src[1] = sfd;
	src[2] = pfd;
	for (i = 0; i < 3; i++)
		if ((h[i] = fcntl(src[i], F_DUPFD_CLOEXEC, 10)) < 0)
			_exit(1);
	for (i = 0; i < 3; i++)
		if (dup3(h[i], 3 + i, O_CLOEXEC) != 3 + i)
			_exit(1);
	closefrom(6);
	if (place_anchor_move(4, POINTS_ANCHOR, 5, &na) != 0)
		_exit(1);
	_exit(writen(3, &na, sizeof(na)) == 0 ? 0 : 1);
}

/* The copy's point file closed: its job's end. */
static void
monitor_place_point_close(struct tt *t)
{
	if (t->place.point_fd >= 0)
		(void)close(t->place.point_fd);
	t->place.point_fd = -1;
}

/*
 * A copy's published (t->place.o): its anchor moved next, in the
 * anchor child, to the point file the copy read, the job's slot its
 * until it is reaped.  0, or -1: no child, the anchor not moved.
 */
static int
monitor_place_move(struct tt *t)
{
	int	sfd, pfd, cv[2] = { -1, -1 }, rc = -1;
	pid_t	pid;

	pfd = t->place.point_fd;
	t->place.point_fd = -1;
	if (pfd < 0 || (sfd = tt_fd_dup(t->place.dfd)) < 0) {
		if (pfd >= 0)
			(void)close(pfd);
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0)
		goto out;
	if ((pid = monitor_anchor_fork(t, cv[1], sfd, pfd,
	    &t->place.o.anchor)) < 0) {
		warn("monitor: place: the anchor's fork");
		goto out;
	}
	t->place.child = pid;
	t->place.ch = cv[0];
	cv[0] = -1;
	t->place.child_done = 0;
	t->place.moving = 1;
	rc = 0;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	if (pfd >= 0)
		(void)close(pfd);
	(void)close(sfd);
	return (rc);
}

/* The anchor child's answer: the new anchor's fields, or nothing. */
static void
monitor_place_anchor_read(struct tt *t, struct place_out *o)
{
	struct keys_place_anchor	a;
	ssize_t				got;

	got = read(t->place.ch, &a, sizeof(a));
	(void)close(t->place.ch);
	t->place.ch = -1;
	t->place.moving = 0;
	t->place.child = -1;
	*o = t->place.o;
	explicit_bzero(&t->place.o, sizeof(t->place.o));
	if (got == (ssize_t)sizeof(a))
		o->anchor = a;
	place_anchor_end(o, got == (ssize_t)sizeof(a));
}

/* The copy child's answer; none, why its end says. */
static void
monitor_place_out_read(struct tt *t, struct place_out *o)
{
	ssize_t	got;

	got = read(t->place.ch, o, sizeof(*o));
	(void)close(t->place.ch);
	t->place.ch = -1;
	if (got == (ssize_t)sizeof(*o)) {
		place_out_take(o);
		return;
	}
	memset(o, 0, sizeof(*o));
	o->code = t->place.late ? PLACE_LATE :
	    t->place.killed ? PLACE_UNREACHABLE : PLACE_FAILED;
	(void)snprintf(o->why, sizeof(o->why), "%s",
	    t->place.late ? "took too long: killed past its end" :
	    t->place.killed ? "the copy killed" : "the copy child died");
}

/* The job's result: said, F6's, merged into the record, the round on. */
static void
monitor_place_merge(struct tt *t, const struct place_out *o)
{
	struct keys_place_rec	r;
	struct tm_merged	m;
	int			sfd, have;

	t->place.running = 0;
	t->place.last = *o;
	t->place.have_last = 1;
	/* A scrub's why: "no copy to scrub" is not a scrub of one. */
	warnx("monitor: place: %s%s%s%s%s", place_code_name(o->code),
	    o->code == PLACE_COPIED && o->whole ? ", whole" : "",
	    o->checked ? ", its base read back whole first (cut short last "
	    "time)" : "", t->place.mode == PLACE_JOB_SCRUB &&
	    o->why[0] != '\0' ? ": " : "", t->place.mode ==
	    PLACE_JOB_SCRUB ? o->why : "");
	/* The job's home's, also when its session went: the job ends. */
	sfd = t->place.dfd;
	t->place.dfd = -1;
	if (sfd < 0)
		return;
	/* The record as it is now: a password change may have moved it. */
	have = tt_record(t, t->place.dir, sfd, &r) == 0;
	if (!have)
		memset(&r, 0, sizeof(r));	/* the merge's verdicts alone */
	tm_place_merge(&r, o, t->place.mode, t->place.was,
	    t->place.killed, (int64_t)time(NULL), &m);
	if (have) {
		t->place.pending = (r.flags & KEYS_PLACE_PENDING) != 0;
		if (tt_record_put(t, t->place.dir, sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		tt_store_put(t);
	}
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	if (o->code == PLACE_DAMAGED || o->bad[0] != '\0')
		warnx("monitor: place: a copy is damaged: the next copy whole");
	if (m.due && o->code == PLACE_COPIED)
		warnx("monitor: place: a scrub is due");
	tm_round_end(&t->place.r, t->place.mode, o, &m, t->place.disk,
	    tt_now_ms(t), MONITOR_PLACE_RETRY_MS);
}

/*
 * The child and the VM reaped: a copy's anchor moved next (the anchor
 * child, monitor_place_move); then the result merged into the record.
 */
static void
monitor_place_finish(struct tt *t)
{
	struct place_out	o;
	int			published;

	memset(&o, 0, sizeof(o));
	if (t->place.moving) {
		monitor_place_anchor_read(t, &o);
		monitor_place_merge(t, &o);
		return;
	}
	monitor_place_out_read(t, &o);
	t->host.vm_end(t->host.arg);
	t->place.child = -1;
	published = o.code == PLACE_COPIED && t->place.mode == PLACE_JOB_COPY &&
	    !t->place.killed;
	if (!published)
		monitor_place_point_close(t);	/* no anchor to move */
	if (t->place.mode == PLACE_JOB_MAKE) {
		t->place.running = 0;
		monitor_place_made(t, &o);
		return;
	}
	/* Published: the anchor next, before the record. */
	if (published) {
		t->place.o = o;
		if (monitor_place_move(t) == 0)
			return;
		explicit_bzero(&t->place.o, sizeof(t->place.o));
		place_anchor_end(&o, 0);
	}
	monitor_place_merge(t, &o);
}

/*
 * The re-wrap child: the job's keys, home key, label and password, its
 * answer at 3, nothing else of the monitor's.
 */
static pid_t
monitor_rewrap_fork(struct keys_place *p, const char *pass, int ch)
{
	struct monitor_rewrap_out	o;
	pid_t				pid;
	int				h;

	if ((pid = fork()) != 0)
		return (pid);
	if ((h = fcntl(ch, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    dup3(h, PLACE_FD_CH, O_CLOEXEC) != PLACE_FD_CH)
		_exit(1);
	closefrom(PLACE_FD_CH + 1);
	memset(&o, 0, sizeof(o));
	if (keys_place_rekey(p) != 0 ||
	    keys_place_header(p, pass, o.hdr, sizeof(o.hdr)) != sizeof(o.hdr))
		_exit(1);
	memcpy(o.master, p->master, sizeof(o.master));
	o.gen = p->gen;
	explicit_bzero(p, sizeof(*p));
	(void)writen(PLACE_FD_CH, &o, sizeof(o));
	explicit_bzero(&o, sizeof(o));
	_exit(0);
}

/*
 * An unlock granted with pass: when the world's place's header was
 * wrapped under another password (the record's screen hash not the
 * boot's), or the record keeps none (made before it did: keys.h), the
 * re-wrap child.  One at a time; the next unlock tries again.
 */
static void
monitor_place_rewrap(struct tt *t, const char *pass)
{
	struct keys_place_rec	 r;
	struct keys_place	 p;
	struct tt_home	*ms;
	uint8_t			 sh[KEYS_SCREEN_HASH_LEN];
	const char		*label;
	int			 sfd, cv[2] = { -1, -1 };
	pid_t			 pid;

	if (t->rewrap.pid != -1 ||
	    (ms = monitor_place_home(t, &label)) == NULL ||
	    tt_screen_hash(t, sh, sizeof(sh)) != 0 ||
	    (sfd = tt_home_fd(ms)) < 0)
		return;
	memset(&p, 0, sizeof(p));
	if (tt_record(t, ms->dir, sfd, &r) != 0 ||
	    (timingsafe_bcmp(r.screen, sh, sizeof(sh)) == 0 &&
	    !keys_place_hdr_none(r.hdr)))
		goto out;		/* none, or kept under this one */
	p = r.place;
	(void)strlcpy(p.label, label, sizeof(p.label));
	if (tt_home_key(t, p.home, sizeof(p.home)) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0)
		goto out;
	if ((pid = monitor_rewrap_fork(&p, pass, cv[1])) < 0) {
		warn("monitor: place: the re-wrap's fork");
		goto out;
	}
	warnx("monitor: place: %s: the header re-wrapped",
	    keys_place_hdr_none(r.hdr) ? "the record keeps no header" :
	    "a new password");
	t->rewrap.pid = pid;
	t->rewrap.ch = cv[0];
	t->rewrap.done = 0;
	t->rewrap.from = r.place.gen;
	t->rewrap.dfd = sfd;		/* its finish's, its home's */
	(void)strlcpy(t->rewrap.dir, ms->dir, sizeof(t->rewrap.dir));
	sfd = -1;
	cv[0] = -1;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(sh, sizeof(sh));
	if (sfd >= 0)
		(void)close(sfd);
}

/*
 * The re-wrap child reaped: the record, if its generation is still the
 * one rekeyed, pending: the old master kept (the place's headers' until
 * the next job writes the new ones), the new master, generation and
 * header, the boot's screen hash.
 */
static void
monitor_rewrap_finish(struct tt *t)
{
	struct monitor_rewrap_out	o;
	struct keys_place_rec		r;
	ssize_t				got;
	int				sfd;

	got = read(t->rewrap.ch, &o, sizeof(o));
	(void)close(t->rewrap.ch);
	t->rewrap.ch = -1;
	t->rewrap.pid = -1;
	sfd = t->rewrap.dfd;
	t->rewrap.dfd = -1;
	if (got != (ssize_t)sizeof(o)) {
		warnx("monitor: place: the re-wrap child died");
		explicit_bzero(&o, sizeof(o));
		(void)close(sfd);
		return;
	}
	if (tt_record(t, t->rewrap.dir, sfd, &r) == 0 &&
	    r.place.gen == t->rewrap.from && o.gen == r.place.gen + 1 &&
	    tt_screen_hash(t, r.screen, sizeof(r.screen)) == 0) {
		if (!(r.flags & KEYS_PLACE_PENDING))
			memcpy(r.old, r.place.master, sizeof(r.old));
		memcpy(r.place.master, o.master, sizeof(o.master));
		r.place.gen = o.gen;
		memcpy(r.hdr, o.hdr, sizeof(r.hdr));
		r.flags |= KEYS_PLACE_PENDING;
		if (tt_record_put(t, t->rewrap.dir, sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		else {
			t->place.pending = 1;
			tm_round_poke(&t->place.r);	/* the headers */
		}
		tt_store_put(t);
	}
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&o, sizeof(o));
	(void)close(sfd);
}

/*
 * Each pass: a job's end merged once both are reaped; else, poked or a
 * scrub due, the next job.  Never during a point: the point's child
 * holds the store's device suspended.
 */
static void
monitor_place_tick(struct tt *t)
{
	int	mode, r;

	if (t->rewrap.pid != -1 && t->rewrap.done)
		monitor_rewrap_finish(t);
	if (t->place.child != -1) {
		switch (tm_place_tick(tt_now_ms(t),
		    t->place.by_ms, t->place.killed,
		    t->place.child_done, t->place.done_ms,
		    t->place.vmm != -1)) {
		case TM_TICK_END:
			monitor_place_finish(t);
			break;
		case TM_TICK_LATE:
			t->place.late = 1;
			monitor_place_kill(t, "past its time");
			break;
		case TM_TICK_VMM:
			(void)kill(t->place.vmm, SIGKILL);
			break;
		}
		return;
	}
	/* Points off: no copy, but a header the place still needs. */
	t->place.r.off = !monitor_points_on(t) && !t->place.pending;
	if (tt_quitting(t) || !tt_store_timed(t) || t->point.pid != -1 ||
	    t->place.vmm != -1 || (mode = tm_round_next(&t->place.r,
	    tt_now_ms(t))) < 0)
		return;
	if ((r = monitor_place_start(t, mode)) == 1 || r == 2)
		tm_round_wait(&t->place.r, mode,
		    tt_now_ms(t), r == 1 ?
		    MONITOR_PLACE_WAIT_MS : MONITOR_PLACE_RETRY_MS);
	else if (r != 0)
		tm_round_over(&t->place.r, mode);
}

/*
 * A block device's uevent: a USB whole disk's add starts a round (a job
 * runs only with something new, tm_copy_new); the place's disk's remove
 * said, and its job killed (the place unclean: its flag stays); its
 * medium changed, its job killed and the round anew.
 */
static void
monitor_place_uevent(struct tt *t, const char *buf, size_t n)
{
	switch (tm_uevent(buf, n, t->place.disk)) {
	case TM_UE_USB_ADD:
		tm_round_poke(&t->place.r);
		break;
	case TM_UE_PULLED:
		/*
		 * Said with no copy too: one may have failed on it first.
		 * The anchor's move needs no disk: the copy is published.
		 */
		if (t->place.child != -1 && !t->place.moving)
			monitor_place_kill(t, "the place's disk was pulled");
		else
			warnx("monitor: place: the place's disk was pulled");
		break;
	case TM_UE_CHANGED:
		/* Its writes else the other card's: the job dies now. */
		if (t->place.child != -1 && !t->place.moving)
			monitor_place_kill(t, "the place's medium changed");
		else
			warnx("monitor: place: the place's medium changed");
		tm_round_poke(&t->place.r);	/* found anew */
		break;
	}
}

/* The place, for F6 and F11: running, or the last job's end; a header
 * pending; a record's place no job reached, its newest copy. */
void
tt_place_status(struct tt *t, struct helper_disk_place *p)
{
	memset(p, 0, sizeof(*p));
	if (t == NULL)
		return;
	if (t->place.pending)
		p->flags |= HELPER_PLACE_F_OLDHDR;
	if (t->place.r.nlate >= TM_PLACE_LATE_ALERT)
		p->flags |= HELPER_PLACE_F_LATE;
	if (t->place.nonet)
		p->flags |= HELPER_PLACE_F_NONET;
	p->kind = t->place.kind;
	if (t->place.running)
		p->state = HELPER_PLACE_RUNNING;
	else if (!t->place.have_last && t->place.kind != 0) {
		p->state = HELPER_PLACE_ABSENT;
		memcpy(p->last, t->place.newest, sizeof(p->last));
	} else if (t->place.have_last) {
		p->state = HELPER_PLACE_DONE;
		p->code = (uint32_t)t->place.last.code;
		p->free = t->place.last.free;
		p->flags |= t->place.last.noreflink ?
		    HELPER_PLACE_F_NOREFLINK : 0;
		memcpy(p->last, t->place.last.last, sizeof(p->last));
	}
	p->last[sizeof(p->last) - 1] = '\0';
}

/* The USB disks the box admitted, each its device, size and name. */
static void
monitor_tm_disks(struct tt *t, struct helper_tm_status *out)
{
	struct monitor_place_disk	d[MONITOR_PLACE_DISKS];
	char				p[64], b[32];
	size_t				n, i;
	ssize_t				k;
	int				fd;

	_Static_assert(MONITOR_PLACE_DISKS == HELPER_TM_DISKS,
	    "F11's disks are the place's candidates");
	n = monitor_place_disks(t, d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n; i++) {
		out->disks[i].dev = (uint64_t)d[i].dev;
		(void)strlcpy(out->disks[i].name, d[i].name,
		    sizeof(out->disks[i].name));
		(void)snprintf(p, sizeof(p), "/sys/block/%s/size", d[i].name);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) >= 0) {
			k = read(fd, b, sizeof(b) - 1);
			(void)close(fd);
			b[k > 0 ? k : 0] = '\0';
			out->disks[i].bytes = strtoull(b, NULL, 10) * 512;
		}
	}
	out->ndisks = (uint32_t)n;
}

/*
 * TM_STATUS (doc/design-timemachine.md, "F11"): the switch, the store's
 * room, the home's size, the hourly free readings, the last point's end,
 * the place, the keep set's week and the points as last found.
 */
void
tt_status(struct tt *t, struct helper_tm_status *o)
{
	time_t				 wk[7 * 24];
	int				 keep[7 * 24];
	struct tt_home			*ms;
	struct statvfs			 sv;
	struct stat			 st;
	const char			*label;
	time_t				 now = time(NULL);
	long				 i;

	memset(o, 0, sizeof(*o));
	if (t != NULL && (ms = monitor_place_home(t, &label)) != NULL) {
		o->home = 1;
		o->on = (uint32_t)monitor_points_on(t);
		o->src = t->tm.tm & KEYS_PLACE_TM_SET ?
		    HELPER_TM_SRC_F11 : HELPER_TM_SRC_CONF;
		if (statvfs(SESSION_IMAGE_ROOT, &sv) == 0) {
			o->store_size = (uint64_t)sv.f_blocks * sv.f_frsize;
			o->store_free = (uint64_t)sv.f_bavail * sv.f_frsize;
			o->room = (uint32_t)points_room(sv.f_bavail,
			    sv.f_blocks);
		}
		if (fstat(ms->dc.img_fd, &st) == 0)
			o->home_bytes = (uint64_t)st.st_blocks * 512;
		o->nfree = t->tm.nfree;
		memcpy(o->frees, t->tm.frees, sizeof(o->frees));
		o->last = t->tm.last;
		tt_place_status(t, &o->place);
		/* The worst case's K: a point an hour for a week, kept. */
		for (i = 0; i < 7 * 24; i++)
			wk[i] = now - now % 3600 - (time_t)i * 3600;
		o->keep_week = (uint32_t)points_keep(wk, 7 * 24, now, keep);
		for (i = 0; i < t->tm.npoints; i++)
			o->hours[i] = (int64_t)t->tm.hours[i];
		o->npoints = t->tm.npoints > 0 ?
		    (uint32_t)t->tm.npoints : 0;
		o->make = t->tm.make;
		o->anchor_bytes = t->tm.anchor_bytes;
		memcpy(o->make_why, t->tm.make_why,
		    sizeof(o->make_why));
		/* No place: the disks F11 offers. */
		if (t->place.kind == 0)
			monitor_tm_disks(t, o);
	}
}

/* The record's switch set to tm (KEYS_PLACE_TM_*), sealed.  0, -1. */
static int
monitor_tm_write(struct tt *t, uint32_t tm)
{
	struct keys_place_rec	 r;
	struct tt_home		*h;
	const char		*label;
	int			 sfd, rc = -1;

	if ((h = monitor_place_home(t, &label)) == NULL ||
	    (sfd = tt_home_fd(h)) < 0)
		return (-1);
	/* One that does not open is none: the store keeps it aside. */
	(void)tt_record(t, h->dir, sfd, &r);
	r.flags = (r.flags & ~KEYS_PLACE_TM) | tm;
	rc = tt_record_put(t, h->dir, sfd, &r);
	tt_store_put(t);
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	return (rc);
}

/*
 * The make's key child (place_make_child): the password, the home key
 * and label, the bus child's socket at 4, its answer to the monitor at
 * 3, nothing else of the monitor's; no bus, no VM.
 */
static pid_t
monitor_place_keys_fork(const char *pass, const uint8_t *home,
    const char *label, int kfd, int ch)
{
	struct place_made	m;
	pid_t			pid;
	int			h[2];

	if ((pid = fork()) != 0)
		return (pid);
	if ((h[0] = fcntl(ch, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (h[1] = fcntl(kfd, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    dup3(h[0], PLACE_FD_CH, O_CLOEXEC) != PLACE_FD_CH ||
	    dup3(h[1], PLACE_FD_BUS, O_CLOEXEC) != PLACE_FD_BUS)
		_exit(1);
	closefrom(PLACE_FD_BUS + 1);
	(void)place_make_child(PLACE_FD_BUS, PLACE_FD_CH, pass, home, label,
	    &m);
	explicit_bzero(&m, sizeof(m));
	_exit(0);
}

/* F11's disk for a new place: one the box admitted, opened as itself. */
static int
monitor_place_make_disk(struct tt *t, dev_t dev, const char **why)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	struct stat			 st;
	char				 path[64];
	size_t				 n, i;
	int				 dfd;

	n = monitor_place_disks(t, d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n && d[i].dev != dev; i++)
		;
	if (i == n) {
		*why = "not a USB disk the box admitted: accept it in F7";
		return (-1);
	}
	(void)snprintf(path, sizeof(path), "/dev/%s", d[i].name);
	if ((dfd = open(path, O_RDWR | O_EXCL | O_CLOEXEC | O_NOCTTY)) < 0) {
		*why = errno == EBUSY ? "this disk is in use: the boot disk, "
		    "or mounted" : "the disk does not open";
		return (-1);
	}
	if (fstat(dfd, &st) != 0 || !S_ISBLK(st.st_mode) || st.st_rdev !=
	    dev) {
		*why = "the disk changed: look again";
		(void)close(dfd);
		return (-1);
	}
	return (dfd);
}

/*
 * The make's key child started with the password and the home key, both
 * wiped here after: the bus child's end of its socket, or -1 and why.
 */
static int
monitor_place_keys_start(struct tt *t, char *pass, const char *label,
    const char **why)
{
	uint8_t	home[KEYS_HOME_KEY_LEN];
	int	kv[2] = { -1, -1 }, cm[2] = { -1, -1 }, kfd = -1, i;
	pid_t	pid = -1;

	if (tt_home_key(t, home, sizeof(home)) != 0) {
		*why = "the home's key is not held";
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, kv) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cm) != 0 ||
	    fcntl(cm[0], F_SETFL, O_NONBLOCK) != 0 ||
	    (pid = monitor_place_keys_fork(pass, home, label, kv[1],
	    cm[1])) < 0)
		*why = "no key child for it";
	explicit_bzero(home, sizeof(home));
	if (pid >= 0) {
		explicit_bzero(pass, strlen(pass));
		t->place.keys = pid;
		t->place.keys_ch = cm[0];
		cm[0] = -1;
		kfd = kv[0];	/* the job's; kv[1] the child's alone: EOF */
		kv[0] = -1;
	}
	for (i = 0; i < 2; i++) {
		if (kv[i] >= 0)
			(void)close(kv[i]);
		if (cm[i] >= 0)
			(void)close(cm[i]);
	}
	return (kfd);
}

/*
 * F11's make (doc/design-timemachine.md, "A USB disk made the place at
 * run time"): dev one of the USB disks the box admitted, opened O_EXCL
 * (the boot disk and a mounted one refuse it) and checked to be dev, that
 * open the backup VM's; the job a make.  The password and the home key
 * go to the key child alone, and pass is wiped here before the bus child
 * forks: the child that parses the disk's replies never holds them.  0
 * started, or -1 with the reason in *why.
 */
static int
monitor_place_make(struct tt *t, dev_t dev, char *pass, const char **why)
{
	struct place_job	 j;
	struct tt_home		*h;
	const char		*label;
	int			 dfd, kfd, rc;

	memset(&j, 0, sizeof(j));
	j.point_fd = j.anchor_fd = j.keys_fd = -1;
	*why = "the backup VM did not start";
	if ((h = monitor_place_home(t, &label)) == NULL) {
		*why = "this world has no home image";
		return (-1);
	}
	if ((dfd = monitor_place_make_disk(t, dev, why)) < 0)
		return (-1);
	if ((kfd = monitor_place_keys_start(t, pass, label, why)) < 0) {
		(void)close(dfd);
		return (-1);
	}
	j.mode = PLACE_JOB_MAKE;
	j.keys_fd = kfd;
	if (place_sess_path("", h->session, j.path, sizeof(j.path)) != 0) {
		*why = "the session's name makes no directory";
		(void)close(kfd);
		(void)close(dfd);
		return (-1);
	}
	j.now = time(NULL);
	j.by_ms = tt_now_ms(t) + TM_PLACE_MAKE_MS;
	if ((rc = monitor_place_launch(t, &j, dfd, 0)) == 0) {
		*why = NULL;
		/* The made record's: its home's, until the make ends. */
		(void)strlcpy(t->place.dir, h->dir, sizeof(t->place.dir));
		(void)strlcpy(t->place.path, j.path, sizeof(t->place.path));
		t->place.dfd = tt_home_fd(h);
		t->place.disk = dev;
		t->tm.make = HELPER_TM_MAKE_RUNNING;
		t->tm.make_why[0] = '\0';
		warnx("monitor: place: F11 makes one");
	} else {
		(void)kill(t->place.keys, SIGKILL);	/* the reap's */
		(void)close(t->place.keys_ch);
		t->place.keys_ch = -1;
	}
	(void)close(kfd);
	(void)close(dfd);	/* the VMM's open holds O_EXCL */
	return (rc);
}

/*
 * The make's key child's answer, once the bus child is reaped (it wrote
 * the monitor's first, then the bus child's): m, or a refusal.  The key
 * child killed if it is still there.
 */
static void
monitor_place_keys_take(struct tt *t, struct place_made *m)
{
	if (t->place.keys_ch == -1 || read(t->place.keys_ch, m,
	    sizeof(*m)) != (ssize_t)sizeof(*m)) {
		memset(m, 0, sizeof(*m));
		m->verdict = -1;
	}
	m->why[sizeof(m->why) - 1] = '\0';
	if (t->place.keys_ch != -1)
		(void)close(t->place.keys_ch);
	t->place.keys_ch = -1;
	if (t->place.keys != -1)
		(void)kill(t->place.keys, SIGKILL);	/* the reap's */
}

/*
 * F11's make reaped: a place made or adopted, as the bus child put it
 * and the key child judged it, written into the record (the world's must
 * still have none): the key child's keys and header, its address the
 * disk's file system by UUID, its screen hash the one the password
 * matched; the next copy poked.  Its words for TM_STATUS.
 */
static void
monitor_place_made(struct tt *t, struct place_out *o)
{
	struct keys_place_rec	r;
	struct place_made	m;
	uint32_t		tm;
	int			sfd = -1, ok = 0;

	monitor_place_keys_take(t, &m);
	t->tm.make = HELPER_TM_MAKE_REFUSED;
	(void)snprintf(t->tm.make_why, sizeof(t->tm.make_why),
	    "%s", o->why[0] != '\0' ? o->why : place_code_name(o->code));
	if ((o->code == PLACE_MADE && m.verdict != 0) ||
	    (o->code == PLACE_ADOPTED && m.verdict != 1))
		(void)snprintf(t->tm.make_why,
		    sizeof(t->tm.make_why), "the key child's verdict is "
		    "not the make's");
	else if ((o->code == PLACE_MADE || o->code == PLACE_ADOPTED) &&
	    (sfd = tt_fd_dup(t->place.dfd)) >= 0) {
		if (tt_record(t, t->place.dir, sfd, &r) == 0)
			(void)snprintf(t->tm.make_why,
			    sizeof(t->tm.make_why), "this session has a "
			    "place already");
		else {
			tm = r.flags & KEYS_PLACE_TM;
			memset(&r, 0, sizeof(r));
			r.kind = KEYS_PLACE_USB;
			r.flags = tm;
			r.place = m.place;
			memcpy(r.hdr, m.hdr, sizeof(r.hdr));
			ok = snprintf(r.addr, sizeof(r.addr), "usb:%s/%s",
			    o->uuid, t->place.path) < (int)sizeof(r.addr) &&
			    tt_screen_hash(t, r.screen,
			    sizeof(r.screen)) == 0 &&
			    tt_record_put(t, t->place.dir, sfd, &r) == 0;
			tt_store_put(t);
			if (!ok)
				(void)snprintf(t->tm.make_why,
				    sizeof(t->tm.make_why), "the session's "
				    "record of it is not written");
		}
		explicit_bzero(&r, sizeof(r));
		(void)close(sfd);
	}
	explicit_bzero(&m, sizeof(m));
	if (t->place.dfd >= 0)		/* the make's end */
		(void)close(t->place.dfd);
	t->place.dfd = -1;
	if (ok) {
		t->tm.make = HELPER_TM_MAKE_DONE;
		(void)snprintf(t->tm.make_why,
		    sizeof(t->tm.make_why), "%s",
		    o->code == PLACE_MADE ? "the place is made" :
		    "the place is adopted, its copies kept");
		t->place.kind = KEYS_PLACE_USB;
		t->place.newest[0] = '\0';
		t->place.r.found = t->place.disk;
		tm_round_poke(&t->place.r);
	}
	warnx("monitor: place: F11: %s", t->tm.make_why);
}

/*
 * F11's new place on dev: the session has none yet, the password is
 * the screen's, and the make started.  NULL it runs, or why not.
 */
static const char *
monitor_tm_place(struct tt *t, dev_t dev, char *pass)
{
	struct keys_place_rec	 r;
	struct tt_home		*h;
	const char		*why = NULL, *label;
	int			 sfd = -1, throttled;

	if ((h = monitor_place_home(t, &label)) == NULL ||
	    (sfd = tt_home_fd(h)) < 0 || tt_record(t, h->dir, sfd, &r) == 0)
		why = "this session has a place already";
	explicit_bzero(&r, sizeof(r));
	if (sfd >= 0)
		(void)close(sfd);
	if (why == NULL && !t->host.screen_check(t->host.arg, pass,
	    &throttled))
		why = throttled ? "the password was wrong: wait, then try "
		    "again" : "the password is wrong";
	if (why == NULL && monitor_place_make(t, dev, pass, &why) != 0 &&
	    why == NULL)
		why = "the backup VM did not start";
	return (why);
}

/*
 * TM_SET: points on, off, every point deleted, or a USB disk made the
 * place, the body checked whole by the host first; then each checked: a
 * home, no point child, copy or re-wrap running, a delete's count still
 * the count; a place's: none yet, the password the screen hash's under
 * the lock screen's backoff, the disk as monitor_place_make takes it.
 * The switch is written to the record before the answer: its rename the
 * commit.  pass is wiped.  0, or -1 with the reason in *why.
 */
int
tt_set(struct tt *t, uint32_t mode, uint32_t count, uint64_t dev, char *pass,
    const char **why)
{
	const char	*label;
	char		 msg[96];

	*why = NULL;
	if (t == NULL)
		*why = "time travel is off: the monitor had no memory for it";
	else if (monitor_place_home(t, &label) == NULL)
		*why = "this world has no home image: no points";
	else if (t->point.pid != -1 || t->place.child != -1 ||
	    t->rewrap.pid != -1 || !t->tm.read)
		*why = "busy: a point or a copy is running; try again in a "
		    "minute";
	else if (mode == HELPER_TM_DELETE) {
		monitor_tm_list(t);
		if (t->tm.npoints <= 0)
			*why = "no points to delete";
		else if ((uint32_t)t->tm.npoints != count)
			*why = "the points changed: look again";
	} else if (mode == HELPER_TM_PLACE)
		*why = monitor_tm_place(t, (dev_t)dev, pass);
	explicit_bzero(pass, strlen(pass));
	if (*why == NULL && (mode == HELPER_TM_ON || mode == HELPER_TM_OFF) &&
	    monitor_tm_write(t, KEYS_PLACE_TM_SET | (mode == HELPER_TM_ON ?
	    KEYS_PLACE_TM_ON : 0)) != 0)
		*why = "the switch is not written";
	if (*why != NULL) {
		warnx("monitor: points: F11 refused: %s", *why);
		return (-1);
	}
	if (mode == HELPER_TM_DELETE) {
		(void)snprintf(msg, sizeof(msg), "points: %u deleted in F11",
		    count);
		monitor_points_drop(t, msg, 0);
	} else if (mode != HELPER_TM_PLACE) {
		t->tm.tm = KEYS_PLACE_TM_SET | (mode == HELPER_TM_ON ?
		    KEYS_PLACE_TM_ON : 0);
		if (mode == HELPER_TM_ON)
			warnx("monitor: points: on, set in F11");
		else
			warnx("monitor: points: off, set in F11, %ld kept",
			    t->tm.npoints > 0 ? t->tm.npoints : 0);
	}
	return (0);
}

struct tt *
tt_new(const struct tt_host *host, int points)
{
	struct tt	*t;
	size_t		 i;

	if ((t = calloc(1, sizeof(*t))) == NULL)
		return (NULL);
	t->host = *host;
	t->points_conf = points;
	t->place.child = t->place.vmm = t->place.ch = -1;
	t->place.r.poke = 1;
	t->place.point_fd = t->place.keys = t->place.keys_ch = -1;
	t->place.dfd = -1;
	t->rewrap.pid = t->rewrap.ch = t->rewrap.dfd = -1;
	t->point.pid = t->point.slot = -1;
	t->point.held.img_fd = t->point.held.loop_fd = -1;
	t->point.held.loop_nr = -1;
	t->tm.npoints = -1;
	t->point.dfd = -1;
	for (i = 0; i < TT_HOMES; i++)
		t->homes[i].dfd = -1;
	return (t);
}

void
tt_free(struct tt *t)
{
	size_t	i;

	if (t == NULL)
		return;
	for (i = 0; i < TT_HOMES; i++)
		if (t->homes[i].dfd >= 0)
			(void)close(t->homes[i].dfd);
	free(t);
}

/* A home mapped in the host's slot: its points from the next hour. */
int
tt_home_add(struct tt *t, const struct tt_dev *d)
{
	struct tt_home	*h;

	if (t == NULL || d->slot < 0 || d->slot >= TT_HOMES)
		return (-1);
	h = &t->homes[d->slot];
	if (h->dfd >= 0)
		(void)close(h->dfd);
	memset(h, 0, sizeof(*h));
	h->dfd = -1;
	if (strlcpy(h->session, d->session, sizeof(h->session)) >=
	    sizeof(h->session) || strlcpy(h->label, d->label,
	    sizeof(h->label)) >= sizeof(h->label) ||
	    t->host.dir(t->host.arg, h->session, h->dir) != 0 ||
	    (h->dfd = tt_dir_open(h->dir, 1)) < 0)
		return (-1);
	if (t->host.adopt(t->host.arg, h->dfd, h->dir, h->label) != 0)
		warnx("monitor: points: a home's old points not all moved");
	/* Its directory made, its old points moved: the one time back. */
	tt_store_put(t);
	h->dc = *d->dc;
	h->reach = d->reach;
	h->active = 1;
	return (0);
}

/*
 * The session of slot ends and its home closes.  Its point child may hold
 * the device suspended: then the home is closed after the child's reap
 * and the resume (monitor_points_tick), never while suspended, and 1 says
 * libtt holds it; else 0, the host closes it.
 */
int
tt_home_gone(struct tt *t, int slot)
{
	struct tt_home	*h;

	if (t == NULL || slot < 0 || slot >= TT_HOMES ||
	    !t->homes[slot].active)
		return (0);
	h = &t->homes[slot];
	h->active = 0;
	(void)close(h->dfd);	/* its point child has its own */
	h->dfd = -1;
	if (t->point.pid == -1 || t->point.slot != slot)
		return (0);
	t->point.held = h->dc;
	t->point.have_held = 1;
	if (!t->point.killed) {
		(void)kill(t->point.pid, SIGKILL);
		t->point.killed = 1;
	}
	return (1);
}

/* Each pass of the host's loop. */
void
tt_tick(struct tt *t)
{
	if (t == NULL)
		return;
	monitor_points_tick(t);	/* a home's points */
	monitor_place_tick(t);	/* their copies to its place */
}

/* A child reaped: 1 libtt's (its tick finishes it), 0 not. */
int
tt_reaped(struct tt *t, pid_t pid, int status)
{
	if (t == NULL)
		return (0);
	if (pid == t->point.pid) {
		t->point.status = status;
		t->point.reaped = 1;
		return (1);
	}
	/* The copy child and its VM: the tick merges the result. */
	if (pid == t->place.child) {
		t->place.status = status;
		t->place.child_done = 1;
		t->place.done_ms = tt_now_ms(t);
		return (1);
	}
	if (pid == t->place.vmm) {
		t->place.vmm = -1;
		/* A VM whose child never ran: its end is here. */
		t->host.vm_reaped(t->host.arg, t->place.child != -1);
		return (1);
	}
	if (pid == t->rewrap.pid) {
		t->rewrap.done = 1;
		return (1);
	}
	if (pid == t->place.keys) {	/* its answer is read */
		t->place.keys = -1;
		return (1);
	}
	return (0);
}

void
tt_uevent(struct tt *t, const char *buf, size_t len)
{
	if (t != NULL)
		monitor_place_uevent(t, buf, len);
}

/* An unlock granted with pass: the place's header re-wrapped if due. */
void
tt_unlock(struct tt *t, const char *pass)
{
	if (t != NULL)
		monitor_place_rewrap(t, pass);
}

/*
 * The host's end: a re-wrap, a make's key child, a copy with its VM and
 * a point killed and reaped; the record stays as it was, the place
 * unclean; a point's home resumed before the sessions go.
 */
void
tt_stop(struct tt *t)
{
	if (t == NULL)
		return;
	if (t->rewrap.pid != -1) {
		(void)session_kill(t->rewrap.pid, 0, 5000, NULL);
		(void)close(t->rewrap.ch);
		t->rewrap.ch = -1;
		t->rewrap.pid = -1;
	}
	if (t->place.keys != -1) {
		(void)session_kill(t->place.keys, 0, 5000, NULL);
		t->place.keys = -1;
	}
	if (t->place.keys_ch != -1) {
		(void)close(t->place.keys_ch);
		t->place.keys_ch = -1;
	}
	if (t->place.child != -1 || t->place.vmm != -1) {
		monitor_place_kill(t, "the monitor ends");
		(void)session_kill(t->place.child, 0, 5000, NULL);
		(void)session_kill(t->place.vmm, 0, 5000, NULL);
		t->place.child = t->place.vmm = -1;
		t->host.vm_end(t->host.arg);
	}
	monitor_place_point_close(t);
	monitor_points_stop(t);
	if (t->rewrap.dfd >= 0)
		(void)close(t->rewrap.dfd);
	if (t->place.dfd >= 0)
		(void)close(t->place.dfd);
	t->rewrap.dfd = t->place.dfd = -1;
}
