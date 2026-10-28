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

static struct tt_host	H;
static int		tt_points_conf;	/* dom0.conf's points line */

static uint64_t
tt_now_ms(void)
{
	return (H.now_ms(H.arg));
}

static int
tt_clock_synced(void)
{
	return (H.clock_synced(H.arg));
}

static int
tt_quitting(void)
{
	return (H.quitting(H.arg));
}

static time_t
tt_store_one(void)
{
	time_t	t = 0;

	(void)H.store_one(H.arg, &t);
	return (t);
}

static int
tt_store_timed(void)
{
	time_t	t;

	return (H.store_one(H.arg, &t) == 0);
}

static void
tt_store_put(void)
{
	H.store_put(H.arg);
}

static int
tt_keys_ready(void)
{
	return (H.keys_ready(H.arg));
}

static int
tt_point_name(const char *label, const char *hour, char *out)
{
	return (H.point_name(H.arg, label, hour, out));
}

static int
tt_anchor_name(const char *label, char *out)
{
	return (H.anchor_name(H.arg, label, out));
}

static int
tt_record(int sfd, struct keys_place_rec *r)
{
	return (H.record(H.arg, sfd, r));
}

static int
tt_record_put(int sfd, const struct keys_place_rec *r)
{
	return (H.record_put(H.arg, sfd, r));
}

static int
tt_record_reseal(int sfd)
{
	return (H.record_reseal(H.arg, sfd));
}

static struct keys_place_rec *
tt_record_scratch(void)
{
	return (H.record_scratch(H.arg));
}

static int
tt_home_key(uint8_t *out, size_t len)
{
	return (H.home_key(H.arg, out, len));
}

static int
tt_screen_hash(uint8_t *out, size_t len)
{
	return (H.screen_hash(H.arg, out, len));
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

/*
 * The homes the host mapped, by its slot: each one's session, label,
 * device, and its points' hour and newest.
 */
struct tt_home {
	int		active;
	char		session[SESSION_NAME_MAX];
	char		label[SESSION_PATH_MAX];
	struct dmcrypt	dc;
	int		reach;
	time_t		pt_hour;
	time_t		pt_newest;	/* the newest point at the boot, 0 */
	int		pt_newest_known;
};
static struct tt_home	tt_homes[TT_HOMES];

/* A home's backup place's job (monitor_place_start, below). */
#define MONITOR_PLACE_RETRY_MS	(15 * 60 * 1000)	/* after a failure */
#define MONITOR_PLACE_WAIT_MS	2000	/* the net VM not ready yet */
#define MONITOR_PLACE_DISKS	TM_PLACE_DISKS
struct monitor_place_disk {
	dev_t	dev;
	char	name[32];		/* /dev/<name>, a whole disk's */
};
static struct {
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
	char		anchor[POINTS_NAME_LEN + 1];
	int		moving;		/* child: the anchor's, o its copy's */
	struct place_out o;
	int		nonet;		/* F6: no network for the backup VM */
	/*
	 * An F11 make's key child (place_make_child): the password and the
	 * home key, no bus; its answer, the place's keys and header.
	 */
	pid_t		keys;
	int		keys_ch;
} monitor_place = { .child = -1, .vmm = -1, .ch = -1, .r = { .poke = 1 },
    .point_fd = -1, .keys = -1, .keys_ch = -1 };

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
static struct {
	pid_t		pid;		/* -1: none */
	int		ch;
	int		done;
	uint64_t	from;		/* the gen it rekeyed */
} monitor_rewrap = { .pid = -1, .ch = -1 };
static void	monitor_place_kill(const char *why);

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
static struct {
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
} monitor_point = { .pid = -1, .slot = -1, .held = { .img_fd = -1,
    .loop_fd = -1, .loop_nr = -1 } };
static struct points_job	monitor_point_job;
static struct points_found	monitor_point_found[POINTS_MAX];
static uint64_t			monitor_point_room_ms;
static int			monitor_points_noreflink;
static int			monitor_points_dropped;
_Static_assert(POINTS_NAME_LEN == KEYS_POINT_NAME_LEN,
    "a point's name is keys_point_name's");

static int
monitor_points_name(const void *arg, const char *label, const char *hour,
    char out[POINTS_NAME_LEN + 1])
{
	return (tt_point_name(label, hour, out));
}

/*
 * F11's switch (doc/design-timemachine.md, "F11"): the record's TM flags,
 * read at the first pass before the points' first act, set by TM_SET.
 * Set, it wins; not set, dom0.conf's points line decides.
 */
static struct {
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
} monitor_tm = { .npoints = -1 };
_Static_assert(POINTS_MAX == HELPER_TM_POINTS, "F11's points are POINTS_MAX");

/* The store's free bytes, one reading an hour, the last HELPER_TM_FREES. */
static void
monitor_tm_free(uint64_t free)
{
	time_t	h = time(NULL) / 3600;

	if (monitor_tm.nfree > 0 && h == monitor_tm.free_hour)
		return;
	monitor_tm.free_hour = h;
	if (monitor_tm.nfree == HELPER_TM_FREES) {
		memmove(monitor_tm.frees, monitor_tm.frees + 1,
		    (HELPER_TM_FREES - 1) * sizeof(monitor_tm.frees[0]));
		monitor_tm.nfree--;
	}
	monitor_tm.frees[monitor_tm.nfree++] = free;
}

static int
monitor_points_on(void)
{
	return ((monitor_tm.tm & KEYS_PLACE_TM_SET) ?
	    (monitor_tm.tm & KEYS_PLACE_TM_ON) != 0 : tt_points_conf);
}

static struct tt_home *monitor_place_home(const char **label);
struct place_out;
static void	monitor_place_made(struct place_out *o);

/*
 * The booted home's points into monitor_tm, newest first: at the first
 * pass and after each point child, never each ask (points_find makes the
 * name of every hour back to the store's one time).
 */
static void
monitor_tm_list(void)
{
	struct points_found	*f = monitor_point_found;
	const char		*label;
	long			 n, i;
	int			 sfd;

	monitor_tm.npoints = -1;
	if (monitor_place_home(&label) == NULL)
		return;
	monitor_tm.homed = 1;
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	n = points_find(sfd, monitor_points_name, NULL, label,
	    tt_store_one(), points_top(time(NULL)), f, POINTS_MAX);
	(void)close(sfd);
	for (i = 0; i < n; i++)
		monitor_tm.hours[i] = f[i].hour;
	monitor_tm.npoints = n;
}

/* The record's switch into monitor_tm; one that does not open, none. */
static void
monitor_tm_read(void)
{
	struct keys_place_rec	r;
	int			sfd, rc;

	monitor_tm.read = 1;
	monitor_tm.tm = 0;
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if ((rc = tt_record(sfd, &r)) < 0)
		warnx("monitor: points: the record does not open: dom0.conf "
		    "decides");
	else
		monitor_tm.tm = r.flags & KEYS_PLACE_TM;
	if (monitor_tm.tm & KEYS_PLACE_TM_SET)
		warnx("monitor: points: %s, set in F11",
		    monitor_tm.tm & KEYS_PLACE_TM_ON ? "on" : "off");
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
}

/*
 * The point child: monitor_point_job, with the store at 3 and the image
 * at 4, nothing else of the monitor's past stdio: another image's flock
 * must not live on in it.
 */
#define POINT_FD_STORE	3
#define POINT_FD_IMG	4
#define POINT_FD_DEV	5	/* the home's device, synced before a compare */
static int
monitor_points_fork(void)
{
	struct points_job	*j = &monitor_point_job;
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
monitor_points_start(int slot, const char *dm, const char *name)
{
	int	pid = monitor_points_fork();

	(void)close(monitor_point_job.store_fd);
	if (monitor_point_job.dev_fd >= 0)
		(void)close(monitor_point_job.dev_fd);
	monitor_point_job.dev_fd = -1;
	if (pid < 0) {
		warn("monitor: points: fork");
		return;
	}
	monitor_point.pid = (pid_t)pid;
	monitor_point.reaped = monitor_point.killed = 0;
	monitor_point.by_ms = tt_now_ms() + MONITOR_POINT_MS;
	monitor_point.slot = slot;
	(void)strlcpy(monitor_point.dm, dm, sizeof(monitor_point.dm));
	(void)strlcpy(monitor_point.name, name, sizeof(monitor_point.name));
}

static int	monitor_points_thin_said;	/* "thinning waits", once */

/*
 * The clock's gate (tm_clock) for ms's home: the newest hour is its
 * newest point as the boot found it, or copied, the record's last copy
 * (0 none), when that is newer: a store with no points still has the
 * place's history to lose.  Unknown until the home's first point tick.
 */
static void
monitor_clock(const struct tt_home *ms, time_t copied,
    struct tm_clock *ck)
{
	tm_clock(time(NULL), tt_clock_synced(), ms->pt_newest_known,
	    ms->pt_newest > copied ? ms->pt_newest : copied,
	    tt_store_one(), ck);
}

/*
 * A drop's why while more points wait than one child's list holds
 * (POINTS_MAX): monitor_points_finish drops the rest.  "" none.
 */
static char	monitor_points_more[96];

/*
 * Every point of the world's homes deleted, in point children, a list
 * of POINTS_MAX each; again, the rest after a full one: a list whose
 * first name is the last one's means its unlinks failed, and it stops.
 */
static void
monitor_points_drop(const char *why, int again)
{
	struct points_job	*j = &monitor_point_job;
	static char		 first[POINTS_NAME_LEN + 1];
	size_t			 i, k;
	long			 n;
	time_t			 now = time(NULL);
	int			 sfd;

	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	/* No point or copy runs: what a killed one left goes first. */
	(void)tm_parts_sweep(sfd);
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	for (i = 0; j->nthin < POINTS_MAX; i++) {
		const char	*l = H.label(H.arg, i);

		if (l == NULL)
			break;
		if (l[0] == '\0')
			continue;
		/* The anchor goes with the points: the next copy whole. */
		if (j->nthin < POINTS_MAX &&
		    tt_anchor_name(l, j->thin[j->nthin]) == 0 &&
		    faccessat(sfd, j->thin[j->nthin], F_OK,
		    AT_SYMLINK_NOFOLLOW) == 0)
			j->nthin++;
		if ((n = points_find(sfd, monitor_points_name,
		    NULL, l, tt_store_one(), points_top(now),
		    monitor_point_found, POINTS_MAX - j->nthin)) <= 0)
			continue;
		for (k = 0; k < (size_t)n; k++)
			memcpy(j->thin[j->nthin++], monitor_point_found[k].name,
			    POINTS_NAME_LEN + 1);
	}
	if (j->nthin == 0 || (again && strcmp(j->thin[0], first) == 0)) {
		(void)close(sfd);
		return;
	}
	memcpy(first, j->thin[0], sizeof(first));
	if (j->nthin == POINTS_MAX)
		(void)strlcpy(monitor_points_more, why,
		    sizeof(monitor_points_more));
	if (!again)
		warnx("monitor: points: %s: every point goes", why);
	monitor_points_start(-1, "", "");
}

/*
 * A point of ms's home for the hour: none when one is there, or the store
 * is under 5% free (its thinning still runs); else the child, with the
 * thinning's list.  take 0 (points off in F11): no point, the kept ones
 * thinned as the keep set says, the child only when one goes.
 */
static void
monitor_points_take(struct tt_home *ms, time_t hour, int take)
{
	struct points_job	*j = &monitor_point_job;
	struct points_found	*f = monitor_point_found;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	char			 h[POINTS_HOUR_LEN + 1];
	int			 sfd, plan;
	const char		*label;
	long			 n;

	if ((label = ms->label)[0] == '\0')
		return;
	if (statvfs(SESSION_IMAGE_ROOT, &sv) != 0)
		return;
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if ((n = points_find(sfd, monitor_points_name, NULL, label,
	    tt_store_one(), points_top(time(NULL)), f,
	    POINTS_MAX)) < 0 || points_hour(hour, h) != 0) {
		warnx("monitor: points: the points' names");
		(void)close(sfd);
		return;
	}
	/* The clock's gate: the newest as the boot found it. */
	if (!ms->pt_newest_known) {
		ms->pt_newest = n > 0 ? f[0].hour : 0;
		ms->pt_newest_known = 1;
	}
	monitor_clock(ms, 0, &ck);
	if (take && !ck.point) {
		warnx("monitor: points: the clock is behind the newest point: "
		    "no point");
		(void)close(sfd);
		return;
	}
	if (!ck.thin && !monitor_points_thin_said) {
		monitor_points_thin_said = 1;
		warnx("monitor: points: thinning waits: the clock is not "
		    "confirmed");
	}
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	plan = tm_points_plan(f, n, hour, time(NULL), take, points_room(
	    sv.f_bavail, sv.f_blocks), ck.thin, tm_points_newest(f, n,
	    time(NULL), tt_clock_synced()), j);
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
		monitor_points_start(-1, "", "");
		return;
	}
	j->img_fd = ms->dc.img_fd;
	/* Its file system synced before the compare (mon_points.h). */
	j->dev_fd = open(ms->dc.node, O_RDONLY | O_CLOEXEC);
	(void)strlcpy(j->dm, ms->dc.name, sizeof(j->dm));
	if (monitor_points_name(NULL, label, h, j->name) != 0) {
		if (j->dev_fd >= 0)
			(void)close(j->dev_fd);
		(void)close(sfd);
		return;
	}
	monitor_points_start((int)(ms - tt_homes), j->dm, j->name);
}

/*
 * The child reaped: its home's device resumed, and seen so (else kept,
 * and tried each pass after); a home its session released meanwhile
 * closed.
 */
static void
monitor_points_device(void)
{
	if (monitor_point.dm[0] != '\0' && !tm_resumed(monitor_point.dm,
	    dmcrypt_resume, dmcrypt_suspended)) {
		warnx("monitor: points: the home did not resume: trying again");
		(void)strlcpy(monitor_point.unresumed, monitor_point.dm,
		    sizeof(monitor_point.unresumed));
	}
	if (monitor_point.have_held) {
		(void)dmcrypt_close(&monitor_point.held);
		monitor_point.have_held = 0;
	}
}

/*
 * The monitor's end: a point child killed and reaped, its home resumed
 * and what it held closed, before the sessions go (no tick runs after;
 * a .part is the next boot's sweep).
 */
static void
monitor_points_stop(void)
{
	if (monitor_point.pid != -1) {
		(void)session_kill(monitor_point.pid, 0, 5000, NULL);
		monitor_point.pid = -1;
		monitor_points_device();
		monitor_point.dm[0] = '\0';
	}
	if (monitor_point.unresumed[0] != '\0' &&
	    !tm_resumed(monitor_point.unresumed, dmcrypt_resume,
	    dmcrypt_suspended))
		warnx("monitor: points: the home did not resume");
	monitor_point.unresumed[0] = '\0';
	monitor_points_more[0] = '\0';
}

/* The child reaped: the device resumed, what it held closed, said. */
static void
monitor_points_finish(void)
{
	static const char *const	 what[] = { "a point taken",
					    "unchanged: no point",
					    "this hour's is there",
					    "the store has no reflink: no points",
					    "points thinned", "a point failed" };
	char				 part[POINTS_NAME_LEN + sizeof(".part")];
	char				 why[sizeof(monitor_points_more)];
	int				 code = -1, fd;

	monitor_points_device();
	if (monitor_point.name[0] != '\0' && (fd = open(SESSION_IMAGE_ROOT,
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		(void)snprintf(part, sizeof(part), "%s.part",
		    monitor_point.name);
		(void)unlinkat(fd, part, 0);
		(void)close(fd);
	}
	if (WIFEXITED(monitor_point.status))
		code = WEXITSTATUS(monitor_point.status);
	if (code == POINTS_NOREFLINK)
		monitor_points_noreflink = 1;
	if (monitor_point.killed)
		warnx("monitor: points: the point child, past %d s, killed",
		    MONITOR_POINT_MS / 1000);
	else if (code < POINTS_TAKEN || code > POINTS_FAILED)
		warnx("monitor: points: the point child died");
	else
		warnx("monitor: points: %s", what[code]);
	tt_store_put();
	/*
	 * Every world's place record sealed again at each point, the
	 * decoy's none too; a new point, its copy to the place.
	 */
	if (monitor_place.child == -1 &&
	    (fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		if (tt_record_reseal(fd) < 0)
			warnx("monitor: place: the record is not sealed again");
		(void)close(fd);
		tt_store_put();
	}
	if (code == POINTS_TAKEN)
		tm_round_poke(&monitor_place.r);
	monitor_point.pid = -1;
	monitor_point.slot = -1;
	monitor_point.dm[0] = monitor_point.name[0] = '\0';
	monitor_tm.last = code >= POINTS_TAKEN && code <= POINTS_FAILED &&
	    !monitor_point.killed ? (uint32_t)code + 1 : POINTS_FAILED + 1;
	/* A drop with more than one list holds: the rest now. */
	(void)strlcpy(why, monitor_points_more, sizeof(why));
	monitor_points_more[0] = '\0';
	if (why[0] != '\0' && code == POINTS_THINNED && !monitor_point.killed)
		monitor_points_drop(why, 1);
	monitor_tm_list();
}

static time_t	monitor_anchor_hour;	/* the anchor's last look */

/*
 * Once an hour, before the hour's point: the booted world's anchor
 * dropped, in a point child, when tm_anchor_drop says why.
 * Points off kills a running copy first, as the 1% rule does; for the
 * rest a copy runs to its end, and the look is tried each pass after.  1
 * when the pass is the drop's.
 */
static int
monitor_anchor_check(time_t hour)
{
	struct points_job	*j = &monitor_point_job;
	struct keys_place_rec	 r;
	struct tt_home	*ms;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	const char		*label, *why = NULL;
	char			 a[POINTS_NAME_LEN + 1];
	time_t			 copied = 0;
	int			 sfd, rc, afd;
	int64_t			 own;

	if ((ms = monitor_place_home(&label)) == NULL ||
	    tt_anchor_name(label, a) != 0 ||
	    statvfs(SESSION_IMAGE_ROOT, &sv) != 0 ||
	    (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		monitor_tm.anchor_bytes = 0;
		monitor_anchor_hour = hour;
		return (0);
	}
	/* A record that does not open: nothing known, the anchor kept. */
	if (faccessat(sfd, a, F_OK, AT_SYMLINK_NOFOLLOW) == 0 &&
	    (rc = tt_record(sfd, &r)) >= 0) {
		if (rc == 0 && r.anchor.copy[0] != '\0' &&
		    points_hour_parse(r.anchor.hour, &copied) != 0)
			copied = 0;
		explicit_bzero(&r, sizeof(r));
		monitor_clock(ms, copied, &ck);
		why = tm_anchor_drop(monitor_points_on(), points_room(
		    sv.f_bavail, sv.f_blocks), ck.thin, time(NULL), copied);
	}
	if (why == NULL) {
		/* Kept: what it alone holds, F11's. */
		monitor_tm.anchor_bytes = 0;
		if ((afd = openat(sfd, a, O_RDONLY | O_NOFOLLOW |
		    O_CLOEXEC)) >= 0) {
			if ((own = points_unshared(afd)) > 0)
				monitor_tm.anchor_bytes = (uint64_t)own;
			(void)close(afd);
		}
		(void)close(sfd);
		monitor_anchor_hour = hour;
		return (0);
	}
	if (monitor_place.child != -1) {
		if (!monitor_points_on())
			monitor_place_kill(why);
		(void)close(sfd);
		return (0);
	}
	warnx("monitor: place: the anchor dropped: %s", why);
	monitor_tm.anchor_bytes = 0;
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	memcpy(j->thin[0], a, sizeof(a));
	j->nthin = 1;
	monitor_anchor_hour = hour;
	monitor_points_start(-1, "", "");
	return (1);
}

/*
 * Each pass: a live child finished or, past its time, killed; each
 * minute the 1% rule; each hour the anchor's look; points = 0 drops the
 * points once; each hour, the first mapped home with no try this hour
 * gets its point.  One at a time.
 */
static void
monitor_points_tick(void)
{
	struct tt_home	*ms;
	struct statvfs		 sv;
	uint64_t		 now = tt_now_ms();
	time_t			 t, hour;
	size_t			 i;

	/* A home left suspended: resumed before anything else, no point. */
	if (monitor_point.unresumed[0] != '\0') {
		if (tm_resumed(monitor_point.unresumed, dmcrypt_resume,
		    dmcrypt_suspended)) {
			warnx("monitor: points: the home resumed");
			monitor_point.unresumed[0] = '\0';
		}
		return;
	}
	if (monitor_point.pid != -1) {
		if (monitor_point.reaped)
			monitor_points_finish();
		else if (!monitor_point.killed && now >= monitor_point.by_ms) {
			(void)kill(monitor_point.pid, SIGKILL);
			monitor_point.killed = 1;
		}
		return;
	}
	if (!tt_store_timed() || tt_quitting())
		return;
	if (now >= monitor_point_room_ms) {
		monitor_point_room_ms = now + MONITOR_POINT_ROOM_MS;
		if (statvfs(SESSION_IMAGE_ROOT, &sv) != 0)
			sv.f_blocks = 0;
		else
			monitor_tm_free((uint64_t)sv.f_bavail * sv.f_frsize);
		if (sv.f_blocks != 0 &&
		    points_room(sv.f_bavail, sv.f_blocks) == POINTS_ROOM_FULL) {
			/* A copy holds a point and the anchor: it goes first. */
			if (monitor_place.child != -1) {
				monitor_place_kill("the store is under 1% "
				    "free");
				monitor_point_room_ms = 0;
				return;
			}
			monitor_points_drop("the store is under 1% free", 0);
			return;
		}
	}
	/* The master held first: a world's record is its. */
	if (!monitor_tm.read && tt_keys_ready()) {
		monitor_tm_read();
		monitor_tm_list();
	}
	/* The home mapped after that pass: F11's list once more, its. */
	if (monitor_tm.read && !monitor_tm.homed)
		monitor_tm_list();
	t = time(NULL);
	hour = t - t % 3600;
	if (monitor_tm.read && monitor_anchor_hour != hour &&
	    monitor_anchor_check(hour))
		return;
	/*
	 * Off by dom0.conf, F11 not set: every point goes, once, and never
	 * under a running copy, which holds a point and moves the anchor.
	 */
	if (!monitor_points_on() && !(monitor_tm.tm & KEYS_PLACE_TM_SET)) {
		if (tm_points_drop_now(0, monitor_tm.tm,
		    monitor_points_dropped, monitor_place.child != -1)) {
			monitor_points_dropped = 1;
			monitor_points_drop("points = 0", 0);
		}
		return;
	}
	if (monitor_points_noreflink)
		return;
	for (i = 0; i < TT_HOMES; i++) {
		ms = &tt_homes[i];
		if (!tm_point_due(ms->active, ms->pt_hour, hour,
		    dmcrypt_mounted, ms->dc.node))
			continue;
		ms->pt_hour = hour;
		monitor_points_take(ms, hour, monitor_points_on());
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
monitor_place_disks(struct monitor_place_disk *d, size_t max)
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
		if (d[i].dev == monitor_place.r.found) {
			struct monitor_place_disk	t = d[0];

			d[0] = d[i];
			d[i] = t;
			break;
		}
	return (n);
}

/* The first home's session: its label, or NULL. */
static struct tt_home *
monitor_place_home(const char **label)
{
	size_t	i;

	for (i = 0; i < TT_HOMES; i++)
		if (tt_homes[i].active) {
			*label = tt_homes[i].label;
			return (&tt_homes[i]);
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
monitor_place_kill(const char *why)
{
	if (monitor_place.killed || (monitor_place.child == -1 &&
	    monitor_place.vmm == -1))
		return;
	warnx("monitor: place: %s: the copy killed", why);
	if (monitor_place.child != -1)
		(void)kill(monitor_place.child, SIGKILL);
	if (monitor_place.vmm != -1)
		(void)kill(monitor_place.vmm, SIGKILL);
	monitor_place.killed = 1;
}

/*
 * The backup VM launched on dfd (the place's disk, -1 none; the VMM's
 * open is this one, so its O_EXCL holds) and j's point, and the child
 * forked on j: the job runs.  reach 0: no NIC; else an NFS or SMB place's
 * port on the switch (the host's, tt_host.vm_start).  0, or -1 said.  The
 * caller closes its fds.
 */
static int
monitor_place_launch(struct place_job *j, int dfd, int reach)
{
	int	cv[2] = { -1, -1 }, rc = -1, bus;
	pid_t	pid;

	if ((pid = H.vm_start(H.arg, dfd, j->point_fd, reach, &bus)) < 0)
		return (-1);
	monitor_place.vmm = pid;
	monitor_place.killed = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0) {
		monitor_place_kill("no answer for its child");
		(void)close(bus);
		goto out;
	}
	pid = monitor_place_fork(j, cv[1], bus);
	(void)close(bus);	/* the child's now */
	if (pid < 0) {
		warn("monitor: place: fork");
		monitor_place_kill("no child for it");
		goto out;
	}
	monitor_place.child = pid;
	monitor_place.ch = cv[0];
	cv[0] = -1;
	monitor_place.child_done = monitor_place.killed = 0;
	monitor_place.moving = 0;
	monitor_place.by_ms = j->by_ms;
	monitor_place.late = 0;
	monitor_place.mode = j->mode;
	monitor_place.running = 1;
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
	int		 sfd, dfd, reach;
	struct place_job *j;
};

static int
monitor_place_rec_put(void *arg, const struct keys_place_rec *r)
{
	const struct monitor_place_go	*bc = arg;
	int				 rc;

	rc = tt_record_put(bc->sfd, r);
	tt_store_put();
	return (rc);
}

static int
monitor_place_go(void *arg, const struct keys_place_rec *r)
{
	const struct monitor_place_go	*bc = arg;

	bc->j->rec = *r;
	return (monitor_place_launch(bc->j, bc->dfd, bc->reach));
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
static int
monitor_place_start(int mode)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	struct tt_home		*ms;
	struct points_found		*f = monitor_point_found;
	struct place_job		 j;
	char				 dev[64];
	const char			*label;
	dev_t				 devs[MONITOR_PLACE_DISKS];
	struct tm_clock			 ck;
	struct keys_place_rec		*rec;
	time_t				 copied;
	struct monitor_place_go		 bc;
	struct stat			 st;
	size_t				 n, i;
	long				 np, pick, nw;
	int				 sfd = -1, dfd = -1, pfd = -1, afd = -1;
	int				 rc = -1, r, net, busy, wait;

	memset(&j, 0, sizeof(j));
	j.keys_fd = -1;
	/* The record on the secrets' page: the copy child forks with it. */
	if ((ms = monitor_place_home(&label)) == NULL ||
	    (rec = tt_record_scratch()) == NULL)
		return (-1);
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if ((r = tt_record(sfd, rec)) != 0) {
		if (r < 0)
			warnx("monitor: place: the record does not open");
		goto out;			/* none: no VM, ever */
	}
	/* F6's absent: the place the record names, and its newest copy. */
	monitor_place.kind = rec->kind;
	memcpy(monitor_place.newest, rec->anchor.hour,
	    sizeof(monitor_place.newest));
	monitor_place.newest[sizeof(monitor_place.newest) - 1] = '\0';
	monitor_place.pending = (rec->flags & KEYS_PLACE_PENDING) != 0;
	/*
	 * An NFS or SMB place: the backup VM's own port on the net
	 * VM's switch, of the booted world's reach.  With no such path no
	 * job runs, and F6 says so: never "absent", never dom0's tap.  A port
	 * the net VM has not dropped yet waits for the next round.
	 */
	net = H.vm_net(H.arg, rec->kind, ms->reach, &busy, &wait);
	if (net == TM_NET_NO) {
		if (!monitor_place.nonet)
			warnx("monitor: place: no network for the backup VM");
		monitor_place.nonet = 1;
		rc = 2;			/* again at the retry */
		goto out;
	}
	monitor_place.nonet = 0;
	if (net == TM_NET_SWITCH && busy)
		goto out;
	/* The net VM routes the port once it is ready: the job waits. */
	if (net == TM_NET_SWITCH && wait) {
		rc = 1;
		goto out;
	}
	if (mode == PLACE_JOB_COPY) {
		if ((np = points_find(sfd, monitor_points_name, NULL, label,
		    tt_store_one(), points_top(time(NULL)), f,
		    POINTS_MAX)) <= 0 || (nw = tm_points_newest(f, np,
		    time(NULL), tt_clock_synced())) < 0 ||
		    points_hour(f[nw].hour, j.hour) != 0 ||
		    !tm_copy_new(rec, j.hour) ||
		    (pfd = openat(sfd, f[nw].name, O_RDONLY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0)
			goto out;		/* nothing new to copy: no VM */
	}
	/* A USB place's disk; a network place has none. */
	n = net == TM_NET_NONE ? monitor_place_disks(d, MONITOR_PLACE_DISKS) :
	    0;
	for (i = 0; i < n; i++)
		devs[i] = d[i].dev;
	while (dfd < 0 && (pick = tm_round_pick(&monitor_place.r, mode, devs,
	    n)) >= 0) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", d[pick].name);
		if ((dfd = open(dev, O_RDWR | O_EXCL | O_CLOEXEC |
		    O_NOCTTY)) >= 0)
			monitor_place.disk = d[pick].dev;
		else if (mode == PLACE_JOB_SCRUB)
			break;		/* the place's own disk alone */
	}
	if (dfd < 0 && net == TM_NET_NONE)
		goto absent;			/* no disk to try: the round ends */
	if (net == TM_NET_SWITCH)
		monitor_place.disk = 0;
	if (tt_anchor_name(label, monitor_place.anchor) != 0)
		goto out;
	afd = openat(sfd, monitor_place.anchor, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC);
	j.mode = mode;
	j.point_fd = pfd;
	j.anchor_fd = afd;
	j.now = time(NULL);
	/* Its end from the home's size, not from anything the child says. */
	j.by_ms = tm_place_by(tt_now_ms(),
	    fstat(ms->dc.img_fd, &st) == 0 ? (uint64_t)st.st_blocks *
	    512 : 0);
	/* The place's thinning waits for the clock as the store's does. */
	if (rec->anchor.copy[0] == '\0' ||
	    points_hour_parse(rec->anchor.hour, &copied) != 0)
		copied = 0;
	monitor_clock(ms, copied, &ck);
	j.thin_wait = !ck.thin;
	/* A copy unclean until it ends, a power cut leaving it so (begin). */
	bc.sfd = sfd;
	bc.dfd = dfd;
	bc.reach = net == TM_NET_SWITCH ? ms->reach : 0;
	bc.j = &j;
	if ((r = tm_place_begin(rec, &j.rec, mode, &monitor_place.was,
	    monitor_place_rec_put, monitor_place_go, &bc)) == -1)
		warnx("monitor: place: the record is not written");
	rc = r == 0 ? 0 : -1;
	/* The point the copy reads is the one the anchor moves to. */
	if (rc == 0 && pfd >= 0) {
		monitor_place.point_fd = pfd;
		pfd = -1;
	}
	goto out;
absent:
	if (!monitor_place.have_last)
		warnx("monitor: place: %s not there, newest copy %s",
		    place_kind_name(rec->kind), monitor_place.newest[0] !=
		    '\0' ? monitor_place.newest : "none");
out:
	explicit_bzero(rec, sizeof(*rec));
	explicit_bzero(&j, sizeof(j));
	if (dfd >= 0)
		(void)close(dfd);	/* the VMM's open holds O_EXCL */
	if (pfd >= 0)
		(void)close(pfd);
	if (afd >= 0)
		(void)close(afd);
	if (sfd >= 0)
		(void)close(sfd);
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
monitor_anchor_fork(int ch, int sfd, int pfd,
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
	if (place_anchor_move(4, monitor_place.anchor, 5, &na) != 0)
		_exit(1);
	_exit(writen(3, &na, sizeof(na)) == 0 ? 0 : 1);
}

/* The copy's point file closed: its job's end. */
static void
monitor_place_point_close(void)
{
	if (monitor_place.point_fd >= 0)
		(void)close(monitor_place.point_fd);
	monitor_place.point_fd = -1;
}

/*
 * A copy's published (monitor_place.o): its anchor moved next, in the
 * anchor child, to the point file the copy read, the job's slot its
 * until it is reaped.  0, or -1: no child, the anchor not moved.
 */
static int
monitor_place_move(void)
{
	int	sfd, pfd, cv[2] = { -1, -1 }, rc = -1;
	pid_t	pid;

	pfd = monitor_place.point_fd;
	monitor_place.point_fd = -1;
	if (pfd < 0 || (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		if (pfd >= 0)
			(void)close(pfd);
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0)
		goto out;
	if ((pid = monitor_anchor_fork(cv[1], sfd, pfd,
	    &monitor_place.o.anchor)) < 0) {
		warn("monitor: place: the anchor's fork");
		goto out;
	}
	monitor_place.child = pid;
	monitor_place.ch = cv[0];
	cv[0] = -1;
	monitor_place.child_done = 0;
	monitor_place.moving = 1;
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

/*
 * The child and the VM reaped: a copy's anchor moved next (the anchor
 * child, monitor_place_move); then the result merged into the record.
 */
static void
monitor_place_finish(void)
{
	struct keys_place_rec		 r;
	struct keys_place_anchor	 a;
	struct place_out		 o;
	struct tm_merged		 m;
	ssize_t				 got;
	int				 sfd, have;

	memset(&o, 0, sizeof(o));
	if (monitor_place.moving) {
		/* The anchor child's: the new anchor's fields, or nothing. */
		got = read(monitor_place.ch, &a, sizeof(a));
		(void)close(monitor_place.ch);
		monitor_place.ch = -1;
		monitor_place.moving = 0;
		monitor_place.child = -1;
		o = monitor_place.o;
		explicit_bzero(&monitor_place.o, sizeof(monitor_place.o));
		if (got == (ssize_t)sizeof(a))
			o.anchor = a;
		place_anchor_end(&o, got == (ssize_t)sizeof(a));
		goto merge;
	}
	got = read(monitor_place.ch, &o, sizeof(o));
	(void)close(monitor_place.ch);
	monitor_place.ch = -1;
	if (got == (ssize_t)sizeof(o))
		place_out_take(&o);
	else {
		memset(&o, 0, sizeof(o));
		o.code = monitor_place.late ? PLACE_LATE :
		    monitor_place.killed ? PLACE_UNREACHABLE : PLACE_FAILED;
		(void)snprintf(o.why, sizeof(o.why), "%s",
		    monitor_place.late ? "took too long: killed past its end" :
		    monitor_place.killed ? "the copy killed" :
		    "the copy child died");
	}
	H.vm_end(H.arg);
	monitor_place.child = -1;
	if (!(o.code == PLACE_COPIED && monitor_place.mode == PLACE_JOB_COPY &&
	    !monitor_place.killed))
		monitor_place_point_close();	/* no anchor to move */
	if (monitor_place.mode == PLACE_JOB_MAKE) {
		monitor_place.running = 0;
		monitor_place_made(&o);
		return;
	}
	/* Published: the anchor next, before the record. */
	if (o.code == PLACE_COPIED && monitor_place.mode == PLACE_JOB_COPY &&
	    !monitor_place.killed) {
		monitor_place.o = o;
		if (monitor_place_move() == 0)
			return;
		explicit_bzero(&monitor_place.o, sizeof(monitor_place.o));
		place_anchor_end(&o, 0);
	}
merge:
	monitor_place.running = 0;
	monitor_place.last = o;
	monitor_place.have_last = 1;
	/* A scrub's why: "no copy to scrub" is not a scrub of one. */
	warnx("monitor: place: %s%s%s%s%s", place_code_name(o.code),
	    o.code == PLACE_COPIED && o.whole ? ", whole" : "",
	    o.checked ? ", its base read back whole first (cut short last "
	    "time)" : "", monitor_place.mode == PLACE_JOB_SCRUB &&
	    o.why[0] != '\0' ? ": " : "", monitor_place.mode ==
	    PLACE_JOB_SCRUB ? o.why : "");
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	/* The record as it is now: a password change may have moved it. */
	have = tt_record(sfd, &r) == 0;
	if (!have)
		memset(&r, 0, sizeof(r));	/* the merge's verdicts alone */
	tm_place_merge(&r, &o, monitor_place.mode, monitor_place.was,
	    monitor_place.killed, (int64_t)time(NULL), &m);
	if (have) {
		monitor_place.pending = (r.flags & KEYS_PLACE_PENDING) != 0;
		if (tt_record_put(sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		tt_store_put();
	}
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	if (o.code == PLACE_DAMAGED || o.bad[0] != '\0')
		warnx("monitor: place: a copy is damaged: the next copy whole");
	if (m.due && o.code == PLACE_COPIED)
		warnx("monitor: place: a scrub is due");
	tm_round_end(&monitor_place.r, monitor_place.mode, &o, &m,
	    monitor_place.disk, tt_now_ms(),
	    MONITOR_PLACE_RETRY_MS);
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
monitor_place_rewrap(const char *pass)
{
	struct keys_place_rec	 r;
	struct keys_place	 p;
	struct tt_home	*ms;
	uint8_t			 sh[KEYS_SCREEN_HASH_LEN];
	const char		*label;
	int			 sfd, cv[2] = { -1, -1 };
	pid_t			 pid;

	if (monitor_rewrap.pid != -1 ||
	    (ms = monitor_place_home(&label)) == NULL ||
	    tt_screen_hash(sh, sizeof(sh)) != 0 ||
	    (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	memset(&p, 0, sizeof(p));
	if (tt_record(sfd, &r) != 0 ||
	    (timingsafe_bcmp(r.screen, sh, sizeof(sh)) == 0 &&
	    !keys_place_hdr_none(r.hdr)))
		goto out;		/* none, or kept under this one */
	p = r.place;
	(void)strlcpy(p.label, label, sizeof(p.label));
	if (tt_home_key(p.home, sizeof(p.home)) != 0 ||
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
	monitor_rewrap.pid = pid;
	monitor_rewrap.ch = cv[0];
	monitor_rewrap.done = 0;
	monitor_rewrap.from = r.place.gen;
	cv[0] = -1;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(sh, sizeof(sh));
	(void)close(sfd);
}

/*
 * The re-wrap child reaped: the record, if its generation is still the
 * one rekeyed, pending: the old master kept (the place's headers' until
 * the next job writes the new ones), the new master, generation and
 * header, the boot's screen hash.
 */
static void
monitor_rewrap_finish(void)
{
	struct monitor_rewrap_out	o;
	struct keys_place_rec		r;
	ssize_t				got;
	int				sfd;

	got = read(monitor_rewrap.ch, &o, sizeof(o));
	(void)close(monitor_rewrap.ch);
	monitor_rewrap.ch = -1;
	monitor_rewrap.pid = -1;
	if (got != (ssize_t)sizeof(o)) {
		warnx("monitor: place: the re-wrap child died");
		explicit_bzero(&o, sizeof(o));
		return;
	}
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		explicit_bzero(&o, sizeof(o));
		return;
	}
	if (tt_record(sfd, &r) == 0 &&
	    r.place.gen == monitor_rewrap.from && o.gen == r.place.gen + 1 &&
	    tt_screen_hash(r.screen, sizeof(r.screen)) == 0) {
		if (!(r.flags & KEYS_PLACE_PENDING))
			memcpy(r.old, r.place.master, sizeof(r.old));
		memcpy(r.place.master, o.master, sizeof(o.master));
		r.place.gen = o.gen;
		memcpy(r.hdr, o.hdr, sizeof(r.hdr));
		r.flags |= KEYS_PLACE_PENDING;
		if (tt_record_put(sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		else {
			monitor_place.pending = 1;
			tm_round_poke(&monitor_place.r);	/* the headers */
		}
		tt_store_put();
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
monitor_place_tick(void)
{
	int	mode, r;

	if (monitor_rewrap.pid != -1 && monitor_rewrap.done)
		monitor_rewrap_finish();
	if (monitor_place.child != -1) {
		switch (tm_place_tick(tt_now_ms(),
		    monitor_place.by_ms, monitor_place.killed,
		    monitor_place.child_done, monitor_place.done_ms,
		    monitor_place.vmm != -1)) {
		case TM_TICK_END:
			monitor_place_finish();
			break;
		case TM_TICK_LATE:
			monitor_place.late = 1;
			monitor_place_kill("past its time");
			break;
		case TM_TICK_VMM:
			(void)kill(monitor_place.vmm, SIGKILL);
			break;
		}
		return;
	}
	/* Points off: no copy, but a header the place still needs. */
	monitor_place.r.off = !monitor_points_on() && !monitor_place.pending;
	if (tt_quitting() || !tt_store_timed() || monitor_point.pid != -1 ||
	    monitor_place.vmm != -1 || (mode = tm_round_next(&monitor_place.r,
	    tt_now_ms())) < 0)
		return;
	if ((r = monitor_place_start(mode)) == 1 || r == 2)
		tm_round_wait(&monitor_place.r, mode,
		    tt_now_ms(), r == 1 ?
		    MONITOR_PLACE_WAIT_MS : MONITOR_PLACE_RETRY_MS);
	else if (r != 0)
		tm_round_over(&monitor_place.r, mode);
}

/*
 * A block device's uevent: a USB whole disk's add starts a round (a job
 * runs only with something new, tm_copy_new); the place's disk's remove
 * said, and its job killed (the place unclean: its flag stays); its
 * medium changed, its job killed and the round anew.
 */
static void
monitor_place_uevent(const char *buf, size_t n)
{
	switch (tm_uevent(buf, n, monitor_place.disk)) {
	case TM_UE_USB_ADD:
		tm_round_poke(&monitor_place.r);
		break;
	case TM_UE_PULLED:
		/*
		 * Said with no copy too: one may have failed on it first.
		 * The anchor's move needs no disk: the copy is published.
		 */
		if (monitor_place.child != -1 && !monitor_place.moving)
			monitor_place_kill("the place's disk was pulled");
		else
			warnx("monitor: place: the place's disk was pulled");
		break;
	case TM_UE_CHANGED:
		/* Its writes else the other card's: the job dies now. */
		if (monitor_place.child != -1 && !monitor_place.moving)
			monitor_place_kill("the place's medium changed");
		else
			warnx("monitor: place: the place's medium changed");
		tm_round_poke(&monitor_place.r);	/* found anew */
		break;
	}
}

/* The place, for F6 and F11: running, or the last job's end; a header
 * pending; a record's place no job reached, its newest copy. */
void
tt_place_status(struct helper_disk_place *p)
{
	memset(p, 0, sizeof(*p));
	if (monitor_place.pending)
		p->flags |= HELPER_PLACE_F_OLDHDR;
	if (monitor_place.r.nlate >= TM_PLACE_LATE_ALERT)
		p->flags |= HELPER_PLACE_F_LATE;
	if (monitor_place.nonet)
		p->flags |= HELPER_PLACE_F_NONET;
	p->kind = monitor_place.kind;
	if (monitor_place.running)
		p->state = HELPER_PLACE_RUNNING;
	else if (!monitor_place.have_last && monitor_place.kind != 0) {
		p->state = HELPER_PLACE_ABSENT;
		memcpy(p->last, monitor_place.newest, sizeof(p->last));
	} else if (monitor_place.have_last) {
		p->state = HELPER_PLACE_DONE;
		p->code = (uint32_t)monitor_place.last.code;
		p->free = monitor_place.last.free;
		p->flags |= monitor_place.last.noreflink ?
		    HELPER_PLACE_F_NOREFLINK : 0;
		memcpy(p->last, monitor_place.last.last, sizeof(p->last));
	}
	p->last[sizeof(p->last) - 1] = '\0';
}

/* The USB disks the box admitted, each its device, size and name. */
static void
monitor_tm_disks(struct helper_tm_status *out)
{
	struct monitor_place_disk	d[MONITOR_PLACE_DISKS];
	char				p[64], b[32];
	size_t				n, i;
	ssize_t				k;
	int				fd;

	_Static_assert(MONITOR_PLACE_DISKS == HELPER_TM_DISKS,
	    "F11's disks are the place's candidates");
	n = monitor_place_disks(d, MONITOR_PLACE_DISKS);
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
tt_status(struct helper_tm_status *o)
{
	static time_t			 wk[7 * 24];
	static int			 keep[7 * 24];
	struct tt_home			*ms;
	struct statvfs			 sv;
	struct stat			 st;
	const char			*label;
	time_t				 now = time(NULL);
	long				 i;

	memset(o, 0, sizeof(*o));
	if ((ms = monitor_place_home(&label)) != NULL) {
		o->home = 1;
		o->on = (uint32_t)monitor_points_on();
		o->src = monitor_tm.tm & KEYS_PLACE_TM_SET ?
		    HELPER_TM_SRC_F11 : HELPER_TM_SRC_CONF;
		if (statvfs(SESSION_IMAGE_ROOT, &sv) == 0) {
			o->store_size = (uint64_t)sv.f_blocks * sv.f_frsize;
			o->store_free = (uint64_t)sv.f_bavail * sv.f_frsize;
			o->room = (uint32_t)points_room(sv.f_bavail,
			    sv.f_blocks);
		}
		if (fstat(ms->dc.img_fd, &st) == 0)
			o->home_bytes = (uint64_t)st.st_blocks * 512;
		o->nfree = monitor_tm.nfree;
		memcpy(o->frees, monitor_tm.frees, sizeof(o->frees));
		o->last = monitor_tm.last;
		tt_place_status(&o->place);
		/* The worst case's K: a point an hour for a week, kept. */
		for (i = 0; i < 7 * 24; i++)
			wk[i] = now - now % 3600 - (time_t)i * 3600;
		o->keep_week = (uint32_t)points_keep(wk, 7 * 24, now, keep);
		for (i = 0; i < monitor_tm.npoints; i++)
			o->hours[i] = (int64_t)monitor_tm.hours[i];
		o->npoints = monitor_tm.npoints > 0 ?
		    (uint32_t)monitor_tm.npoints : 0;
		o->make = monitor_tm.make;
		o->anchor_bytes = monitor_tm.anchor_bytes;
		memcpy(o->make_why, monitor_tm.make_why,
		    sizeof(o->make_why));
		/* No place: the disks F11 offers. */
		if (monitor_place.kind == 0)
			monitor_tm_disks(o);
	}
}

/* The record's switch set to tm (KEYS_PLACE_TM_*), sealed.  0, -1. */
static int
monitor_tm_write(uint32_t tm)
{
	struct keys_place_rec	r;
	int			sfd, rc = -1;

	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (tt_record(sfd, &r) >= 0) {
		r.flags = (r.flags & ~KEYS_PLACE_TM) | tm;
		rc = tt_record_put(sfd, &r);
		tt_store_put();
	}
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
monitor_place_make(dev_t dev, char *pass, const char **why)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	struct place_job		 j;
	struct stat			 st;
	uint8_t				 home[KEYS_HOME_KEY_LEN];
	char				 path[64];
	const char			*label;
	size_t				 n, i;
	int				 kv[2] = { -1, -1 }, cm[2] = { -1, -1 };
	int				 dfd = -1, rc = -1;
	pid_t				 pid;

	memset(&j, 0, sizeof(j));
	j.point_fd = j.anchor_fd = j.keys_fd = -1;
	*why = "the backup VM did not start";
	if (monitor_place_home(&label) == NULL) {
		*why = "this world has no home image";
		return (-1);
	}
	n = monitor_place_disks(d, MONITOR_PLACE_DISKS);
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
		goto out;
	}
	if (tt_home_key(home, sizeof(home)) != 0) {
		*why = "the home's key is not held";
		goto out;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, kv) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cm) != 0 ||
	    fcntl(cm[0], F_SETFL, O_NONBLOCK) != 0 ||
	    (pid = monitor_place_keys_fork(pass, home, label, kv[1],
	    cm[1])) < 0) {
		*why = "no key child for it";
		goto out;
	}
	explicit_bzero(pass, strlen(pass));
	explicit_bzero(home, sizeof(home));
	monitor_place.keys = pid;
	monitor_place.keys_ch = cm[0];
	cm[0] = -1;
	(void)close(kv[1]);	/* the bus child's end its alone: EOF ends it */
	kv[1] = -1;
	j.mode = PLACE_JOB_MAKE;
	j.keys_fd = kv[0];
	j.now = time(NULL);
	j.by_ms = tt_now_ms() + TM_PLACE_MAKE_MS;
	if ((rc = monitor_place_launch(&j, dfd, 0)) == 0) {
		*why = NULL;
		monitor_place.disk = dev;
		monitor_tm.make = HELPER_TM_MAKE_RUNNING;
		monitor_tm.make_why[0] = '\0';
		warnx("monitor: place: F11 makes one");
	} else {
		(void)kill(monitor_place.keys, SIGKILL);	/* the reap's */
		(void)close(monitor_place.keys_ch);
		monitor_place.keys_ch = -1;
	}
out:
	explicit_bzero(home, sizeof(home));
	for (i = 0; i < 2; i++) {
		if (kv[i] >= 0)
			(void)close(kv[i]);
		if (cm[i] >= 0)
			(void)close(cm[i]);
	}
	(void)close(dfd);	/* the VMM's open holds O_EXCL */
	return (rc);
}

/*
 * The make's key child's answer, once the bus child is reaped (it wrote
 * the monitor's first, then the bus child's): m, or a refusal.  The key
 * child killed if it is still there.
 */
static void
monitor_place_keys_take(struct place_made *m)
{
	if (monitor_place.keys_ch == -1 || read(monitor_place.keys_ch, m,
	    sizeof(*m)) != (ssize_t)sizeof(*m)) {
		memset(m, 0, sizeof(*m));
		m->verdict = -1;
	}
	m->why[sizeof(m->why) - 1] = '\0';
	if (monitor_place.keys_ch != -1)
		(void)close(monitor_place.keys_ch);
	monitor_place.keys_ch = -1;
	if (monitor_place.keys != -1)
		(void)kill(monitor_place.keys, SIGKILL);	/* the reap's */
}

/*
 * F11's make reaped: a place made or adopted, as the bus child put it
 * and the key child judged it, written into the record (the world's must
 * still have none): the key child's keys and header, its address the
 * disk's file system by UUID, its screen hash the one the password
 * matched; the next copy poked.  Its words for TM_STATUS.
 */
static void
monitor_place_made(struct place_out *o)
{
	struct keys_place_rec	r;
	struct place_made	m;
	uint32_t		tm;
	int			sfd = -1, ok = 0;

	monitor_place_keys_take(&m);
	monitor_tm.make = HELPER_TM_MAKE_REFUSED;
	(void)snprintf(monitor_tm.make_why, sizeof(monitor_tm.make_why),
	    "%s", o->why[0] != '\0' ? o->why : place_code_name(o->code));
	if ((o->code == PLACE_MADE && m.verdict != 0) ||
	    (o->code == PLACE_ADOPTED && m.verdict != 1))
		(void)snprintf(monitor_tm.make_why,
		    sizeof(monitor_tm.make_why), "the key child's verdict is "
		    "not the make's");
	else if ((o->code == PLACE_MADE || o->code == PLACE_ADOPTED) &&
	    (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		if (tt_record(sfd, &r) != 1)
			(void)snprintf(monitor_tm.make_why,
			    sizeof(monitor_tm.make_why), "the world has a "
			    "place already");
		else {
			tm = r.flags & KEYS_PLACE_TM;
			memset(&r, 0, sizeof(r));
			r.kind = KEYS_PLACE_USB;
			r.flags = tm;
			r.place = m.place;
			memcpy(r.hdr, m.hdr, sizeof(r.hdr));
			ok = snprintf(r.addr, sizeof(r.addr), "usb:%s/",
			    o->uuid) < (int)sizeof(r.addr) &&
			    tt_screen_hash(r.screen,
			    sizeof(r.screen)) == 0 &&
			    tt_record_put(sfd, &r) == 0;
			tt_store_put();
			if (!ok)
				(void)snprintf(monitor_tm.make_why,
				    sizeof(monitor_tm.make_why), "the world's "
				    "record of it is not written");
		}
		explicit_bzero(&r, sizeof(r));
		(void)close(sfd);
	}
	explicit_bzero(&m, sizeof(m));
	if (ok) {
		monitor_tm.make = HELPER_TM_MAKE_DONE;
		(void)snprintf(monitor_tm.make_why,
		    sizeof(monitor_tm.make_why), "%s",
		    o->code == PLACE_MADE ? "the place is made" :
		    "the place is adopted, its copies kept");
		monitor_place.kind = KEYS_PLACE_USB;
		monitor_place.newest[0] = '\0';
		monitor_place.r.found = monitor_place.disk;
		tm_round_poke(&monitor_place.r);
	}
	warnx("monitor: place: F11: %s", monitor_tm.make_why);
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
tt_set(uint32_t mode, uint32_t count, uint64_t dev, char *pass,
    const char **why)
{
	struct keys_place_rec	 r;
	const char		*label;
	char			 msg[96];
	int			 sfd, throttled;

	*why = NULL;
	if (monitor_place_home(&label) == NULL)
		*why = "this world has no home image: no points";
	else if (monitor_point.pid != -1 || monitor_place.child != -1 ||
	    monitor_rewrap.pid != -1 || !monitor_tm.read)
		*why = "busy: a point or a copy is running; try again in a "
		    "minute";
	else if (mode == HELPER_TM_DELETE) {
		monitor_tm_list();
		if (monitor_tm.npoints <= 0)
			*why = "no points to delete";
		else if ((uint32_t)monitor_tm.npoints != count)
			*why = "the points changed: look again";
	} else if (mode == HELPER_TM_PLACE) {
		if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC)) < 0 ||
		    tt_record(sfd, &r) != 1)
			*why = "the world has a place already";
		explicit_bzero(&r, sizeof(r));
		if (sfd >= 0)
			(void)close(sfd);
		if (*why == NULL && !H.screen_check(H.arg, pass, &throttled))
			*why = throttled ? "the password was wrong: wait, then "
			    "try again" : "the password is wrong";
		if (*why == NULL && monitor_place_make((dev_t)dev, pass,
		    why) != 0 && *why == NULL)
			*why = "the backup VM did not start";
	}
	explicit_bzero(pass, strlen(pass));
	if (*why == NULL && (mode == HELPER_TM_ON || mode == HELPER_TM_OFF) &&
	    monitor_tm_write(KEYS_PLACE_TM_SET | (mode == HELPER_TM_ON ?
	    KEYS_PLACE_TM_ON : 0)) != 0)
		*why = "the switch is not written";
	if (*why != NULL) {
		warnx("monitor: points: F11 refused: %s", *why);
		return (-1);
	}
	if (mode == HELPER_TM_DELETE) {
		(void)snprintf(msg, sizeof(msg), "points: %u deleted in F11",
		    count);
		monitor_points_drop(msg, 0);
	} else if (mode != HELPER_TM_PLACE) {
		monitor_tm.tm = KEYS_PLACE_TM_SET | (mode == HELPER_TM_ON ?
		    KEYS_PLACE_TM_ON : 0);
		if (mode == HELPER_TM_ON)
			warnx("monitor: points: on, set in F11");
		else
			warnx("monitor: points: off, set in F11, %ld kept",
			    monitor_tm.npoints > 0 ? monitor_tm.npoints : 0);
	}
	return (0);
}

void
tt_init(const struct tt_host *host, int points)
{
	H = *host;
	tt_points_conf = points;
}

/* A home mapped in the host's slot: its points from the next hour. */
int
tt_home_add(const struct tt_dev *d)
{
	struct tt_home	*h;

	if (d->slot < 0 || d->slot >= TT_HOMES)
		return (-1);
	h = &tt_homes[d->slot];
	memset(h, 0, sizeof(*h));
	if (strlcpy(h->session, d->session, sizeof(h->session)) >=
	    sizeof(h->session) || strlcpy(h->label, d->label,
	    sizeof(h->label)) >= sizeof(h->label))
		return (-1);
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
tt_home_gone(int slot)
{
	struct tt_home	*h;

	if (slot < 0 || slot >= TT_HOMES || !tt_homes[slot].active)
		return (0);
	h = &tt_homes[slot];
	h->active = 0;
	if (monitor_point.pid == -1 || monitor_point.slot != slot)
		return (0);
	monitor_point.held = h->dc;
	monitor_point.have_held = 1;
	if (!monitor_point.killed) {
		(void)kill(monitor_point.pid, SIGKILL);
		monitor_point.killed = 1;
	}
	return (1);
}

/* Each pass of the host's loop. */
void
tt_tick(void)
{
	monitor_points_tick();	/* a home's points */
	monitor_place_tick();	/* their copies to its place */
}

/* A child reaped: 1 libtt's (its tick finishes it), 0 not. */
int
tt_reaped(pid_t pid, int status)
{
	if (pid == monitor_point.pid) {
		monitor_point.status = status;
		monitor_point.reaped = 1;
		return (1);
	}
	/* The copy child and its VM: the tick merges the result. */
	if (pid == monitor_place.child) {
		monitor_place.status = status;
		monitor_place.child_done = 1;
		monitor_place.done_ms = tt_now_ms();
		return (1);
	}
	if (pid == monitor_place.vmm) {
		monitor_place.vmm = -1;
		/* A VM whose child never ran: its end is here. */
		H.vm_reaped(H.arg, monitor_place.child != -1);
		return (1);
	}
	if (pid == monitor_rewrap.pid) {
		monitor_rewrap.done = 1;
		return (1);
	}
	if (pid == monitor_place.keys) {	/* its answer is read */
		monitor_place.keys = -1;
		return (1);
	}
	return (0);
}

void
tt_uevent(const char *buf, size_t len)
{
	monitor_place_uevent(buf, len);
}

/* An unlock granted with pass: the place's header re-wrapped if due. */
void
tt_unlock(const char *pass)
{
	monitor_place_rewrap(pass);
}

/*
 * The host's end: a re-wrap, a make's key child, a copy with its VM and
 * a point killed and reaped; the record stays as it was, the place
 * unclean; a point's home resumed before the sessions go.
 */
void
tt_stop(void)
{
	if (monitor_rewrap.pid != -1) {
		(void)session_kill(monitor_rewrap.pid, 0, 5000, NULL);
		(void)close(monitor_rewrap.ch);
		monitor_rewrap.ch = -1;
		monitor_rewrap.pid = -1;
	}
	if (monitor_place.keys != -1) {
		(void)session_kill(monitor_place.keys, 0, 5000, NULL);
		monitor_place.keys = -1;
	}
	if (monitor_place.keys_ch != -1) {
		(void)close(monitor_place.keys_ch);
		monitor_place.keys_ch = -1;
	}
	if (monitor_place.child != -1 || monitor_place.vmm != -1) {
		monitor_place_kill("the monitor ends");
		(void)session_kill(monitor_place.child, 0, 5000, NULL);
		(void)session_kill(monitor_place.vmm, 0, 5000, NULL);
		monitor_place.child = monitor_place.vmm = -1;
		H.vm_end(H.arg);
	}
	monitor_place_point_close();
	monitor_points_stop();
}
