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
#include "lib/libbus/bus_conn.h"	/* BUS_HANDSHAKE_TIMEOUT_S */
#include "lib/libsession/backup_vm.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/qz.h"
#include "lib/libsession/mon_tm.h"
#include "lib/libsession/session.h"
#include "lib/libsession/sysfs.h"	/* sys_block_name */
#include "lib/libkeys/keys.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/mount_api.h"
#include "lib/libcompat/strl.h"
#include "lib/libcompat/timingsafe.h"

#include <sys/fsuid.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <linux/fs.h>	/* FICLONE */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/xattr.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/wait.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * A home's switch (doc/design-timemachine.md, "F11"): its record's TM
 * flags, read once the master is held, set by TM_SET.  Set, it wins; not
 * set, dom0.conf's points line decides.  Then what TM_STATUS sends of
 * it, kept, not found each ask.
 */
struct tt_switch {
	int		read;
	uint32_t	tm;		/* KEYS_PLACE_TM_* */
	int		dropped;	/* points = 0's drop, done */
	long		npoints;	/* -1 not found */
	time_t		hours[POINTS_MAX];	/* newest first */
	uint64_t	bytes[POINTS_MAX];	/* each one's on disk */
	uint32_t	last;		/* its last point child's POINTS_* + 1 */
	uint32_t	make;		/* HELPER_TM_MAKE_*: F11's place */
	char		make_why[160];
	uint64_t	anchor_bytes;	/* the hour's look's: its own */
	time_t		anchor_hour;	/* the anchor's last look */
	uint32_t	now;		/* HELPER_TM_MAKE_*: F11's n or c */
	uint32_t	now_mode;	/* HELPER_TM_TAKE, _CONSOLIDATE */
	uint32_t	now_code;	/* a take's POINTS_* + 1 */
	uint32_t	now_count;	/* a consolidate's, deleted */
	time_t		now_time;	/* taken, or the newest it matched */
};

/* An hour as a record and F6 keep it: "YYYYMMDDTHHZ", NUL, room. */
#define TT_HOUR_LEN	16
/* A number's digits in a string: a bound said as its define holds it. */
#define TT_STR1(x)	#x
#define TT_STR(x)	TT_STR1(x)
_Static_assert(TT_HOUR_LEN == sizeof(((struct helper_disk_place *)0)->last),
    "an hour is F6's");
_Static_assert(TT_HOUR_LEN ==
    sizeof(((struct keys_place_rec *)0)->anchor.hour),
    "an hour is the record's");

/*
 * A home's place, F6's and F11's: its round, and what its record and its
 * jobs said.
 */
struct tt_home_place {
	struct tm_round	r;		/* the round: poked at the add */
	struct place_out last;
	int		have_last;
	int		running;	/* a job of its under way */
	int		pending;	/* a header under an old password */
	uint32_t	kind;		/* the record's KEYS_PLACE_*, 0 none */
	char		newest[TT_HOUR_LEN]; /* its newest copy's hour */
	char		addr[KEYS_PLACE_ADDR_MAX];	/* the record's */
	int		nonet;		/* no network for ttvm */
	int		looked;		/* its record read this boot */
};

/*
 * A point mounted in its session (doc/design-timemachine.md, "F11:
 * disaster recovery", Mounting) at /points/<hour>, the share's at
 * /points/share/<hour>: its mapping's name and node, the monitor's to
 * remove (dmcrypt_close, deferred: a shell still in it keeps it until it
 * leaves).  A session's are h->open, in the order mounted, as many as it
 * mounts.
 */
struct tt_opened {
	time_t		hour;
	int		share;		/* the share's: /points/share */
	struct dmcrypt	dc;		/* its name and node alone */
};
_Static_assert(SESSION_POINTS_INODES >= 2 * POINTS_MAX + 2,
    "the session's /points holds a directory for every point");
#define TT_POINTS_SHARE	SESSION_POINTS_ROOT "/share"
#define TT_POINTS_BASE(share)	((share) ? TT_POINTS_SHARE : \
				    SESSION_POINTS_ROOT)

/* A home's look for a path's versions: its state, its words, its versions. */
struct tt_look {
	uint32_t	state;		/* HELPER_TM_OPEN_* */
	int		share;		/* in the share's points */
	char		why[96];
	struct tm_look	m;
};
/*
 * The homes the host mapped, by its slot: each one's session, label,
 * device, its directory in the store's tt/ (its name and its fd: every
 * file of the home's is opened beneath it), its points' hour and newest,
 * its switch and its place.
 */
#define TT_DIR_MAX	POINTS_DIR_MAX
_Static_assert(POINTS_DIR_MAX <= KEYS_DATA_ID_MAX &&
    POINTS_DIR_MAX == KEYS_TT_DIR_LEN,
    "a directory's name is keys_tt_dir's, and keys its record");
struct tt_home {
	int			active;
	int			off_said;	/* off_none's: a mount said */
	int			vm;		/* a VM session's disk (tt_dev) */
	int			root;		/* a container's root (tt_dev) */
	int			last;		/* a last point due (quitting) */
	int			qz_fd;		/* its quiesce socket: <= 0 none */
	int			qz_hello;	/* its guest's PID 1 said hello */
	int			gate;		/* its session held: 0 none */
	char			session[SESSION_NAME_MAX];
	char			label[SESSION_PATH_MAX];
	char			dir[TT_DIR_MAX + 1];
	int			dfd;		/* -1: none */
	struct dmcrypt		dc;
	int			reach;
	time_t			pt_hour;
	uint64_t		added_ms;	/* its add (tt_now_ms) */
	time_t			pt_newest;	/* the newest point at the boot */
	int			pt_newest_known;
	struct tt_switch	tm;
	struct tt_home_place	place;
	uid_t			uid;		/* the session's */
	gid_t			gid, share_gid;
	struct tt_opened	*open;		/* nopen of nalloc */
	int			nopen, nalloc;
	uint32_t		open_state;	/* the last ask's state */
	char			open_why[96];
	struct tt_look		look;
};

/*
 * A job's owner: its home's slot and session, so a home gone and its
 * slot taken by another session is never handed the job's end.
 */
struct tt_owner {
	int		slot;		/* -1: none, the box's */
	char		session[SESSION_NAME_MAX];
};

/* A home's backup place's job (monitor_place_start, below). */
#define MONITOR_PLACE_RETRY_MS	(15 * 60 * 1000)	/* after a failure */
#define MONITOR_PLACE_WAIT_MS	2000	/* the net VM not ready yet */
#define MONITOR_PLACE_DISKS	TM_PLACE_DISKS
struct monitor_place_disk {
	dev_t	dev;
	char	name[32];		/* /dev/<name>, a whole disk's */
};
/*
 * The box's one job on a place: its owner's, from its start to its end.
 */
struct tt_place {
	struct tt_owner	owner;
	pid_t		child;		/* -1: none */
	pid_t		vmm;		/* -1: none, or reaped */
	int		ch;		/* the child's answer */
	int		child_done;
	uint64_t	done_ms;	/* the child's reap, its VM's grace */
	int		status;
	int		killed;
	int		mode;		/* PLACE_JOB_COPY, _SCRUB */
	int		share;		/* the world's share's job */
	char		root[SESSION_NAME_MAX];	/* a root's job: its session */
	dev_t		disk;		/* the disk the job has */
	uint32_t	was;		/* the record's unclean flag before */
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
	/*
	 * An F11 make's key child (place_make_child): the password and the
	 * home key, no bus; its answer, the place's keys and header.
	 */
	pid_t		keys;
	int		keys_ch;
	/*
	 * A network make's place (kind 0: a disk's): its kind, address,
	 * and an SMB account's user and password, the record's once made;
	 * wiped at the make's end.
	 */
	struct keys_place_rec net;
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
	uint8_t		manifest[KEYS_PLACE_KEY_LEN];	/* rotated */
	uint8_t		names[KEYS_PLACE_KEY_LEN];
	uint64_t	gen;
	uint8_t		hdr[KEYS_PLACE_HDR_LEN];
};
struct tt_rewrap {
	struct tt_owner	owner;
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
	struct tt_owner	owner;		/* the box's: a drop of every point */
	pid_t		pid;		/* -1: none */
	int		status;
	int		reaped;
	int		killed;
	uint64_t	by_ms;
	int		slot;		/* the home it suspends; -1 none */
	char		dm[DMCRYPT_NAME_MAX];	/* struct dmcrypt's name */
	char		name[POINTS_NAME_LEN + 1];
	struct dmcrypt	held;		/* released during the point */
	int		have_held;
	char		unresumed[DMCRYPT_NAME_MAX]; /* a home a resume left suspended */
	int		dfd;		/* its home's directory, a dup; -1 */
	int		asked;		/* F11's n or d o: the home's end */
};

/*
 * The box's one open or close child (monitor_open_start), its owner's:
 * the point mapped and mounted, moved into the session's namespace, or
 * the one there unmounted.  Its answer, the mapping's name and node.
 */
#define MONITOR_OPEN_MS		60000
struct tt_opener {
	struct tt_owner	owner;
	pid_t		pid;		/* -1: none */
	int		ch;
	int		reaped;
	int		killed;
	uint64_t	by_ms;
	uint32_t	mode;		/* HELPER_TM_OPEN, _CLOSE, _LOOK */
	time_t		hour;
	int		share;	/* the share's, not the home's */
};
#define MONITOR_LOOK_MS		60000	/* a point's, in a look */
/*
 * The box's one list child (tt_list), its owner's: a page of the point
 * open in the session, read in a child the loop never waits on.  The
 * ask is answered "being read" until the page is here, or why not;
 * either is given once, to the ask it was for.
 */
#define LIST_MS		3000	/* a page's child, killed past it */
#define LIST_NONE	0
#define LIST_RUNNING	1
#define LIST_DONE	2
#define LIST_REFUSED	3
struct tt_lister {
	struct tt_owner		owner;
	pid_t			pid;		/* -1: none */
	int			ch;
	int			reaped;
	int			killed;
	uint64_t		by_ms;
	char			path[PATH_MAX];
	uint32_t		off;
	char			dir[32];	/* the point's, read in */
	int			state;		/* LIST_* */
	struct helper_tm_rows	rows;
	char			why[96];
};
struct tt_open_out {
	int		code;		/* 0 done */
	char		name[DMCRYPT_NAME_MAX];	/* mapped: "" none */
	char		node[DMCRYPT_NODE_MAX];
	char		why[96];
};

/* The store's free bytes, F11's: one reading an hour. */
struct tt_frees {
	uint64_t	frees[HELPER_TM_FREES];	/* an hour apart */
	uint32_t	nfree;
	time_t		free_hour;	/* the last reading's */
};

/*
 * A record's place as F6 and F11 say it (tt_rec_place): the place it
 * names, its newest copy, and a header under an old password.
 */
struct tt_rec_place {
	uint32_t	kind;		/* KEYS_PLACE_*, 0 none */
	char		newest[TT_HOUR_LEN];
	int		pending;
	char		addr[KEYS_PLACE_ADDR_MAX];
};

/*
 * A stopped session's image's record as tt_place_stopped read it: its
 * directory's name and its place.  Forgotten when a home of that
 * directory is added or goes, or its record is written (tt_seen_drop).
 */
#define TT_SEEN		(2 * TT_HOMES)	/* each session's home and root */
struct tt_seen {
	char			dir[TT_DIR_MAX + 1];	/* "": a free slot */
	struct tt_rec_place	place;
	int			bad;	/* it did not open: said once */
};

/*
 * libtt's state, the caller's: its homes, the box's one point child and
 * one place job, a re-wrap child for each home an unlock found due, and
 * the stopped sessions' records read (seen).
 */
struct tt {
	struct tt_host		host;
	int			points_conf;	/* dom0.conf's points line */
	int			off_none;	/* tt_off_none's rule */
	/* The share last. */
	struct tt_home		homes[TT_IMAGES];
	struct tt_seen		seen[TT_SEEN];
	size_t			seen_next;	/* the slot taken when full */
	struct tt_place		place;
	size_t			place_next;	/* the next home a round tries */
	struct tt_rewrap	rewrap[TT_IMAGES];
	struct tt_point		point;
	struct tt_opener	opener;
	struct tt_lister	lister;
	struct points_job	point_job;
	struct points_found	point_found[POINTS_MAX];
	uint64_t		point_room_ms;
	int			points_noreflink;
	int			points_thin_said; /* "thinning waits", once */
	/*
	 * A drop's why while more points may wait than one child's list
	 * holds (another session's, or past POINTS_MAX): monitor_points_finish
	 * drops the rest, of the child's owner's home, or of every session
	 * when it is the box's.  "" none.
	 */
	char			points_more[96];
	/* A drop's list's dir/first: the same again, its unlinks failed. */
	char			points_first[TT_DIR_MAX + POINTS_NAME_LEN + 2];
	struct tt_frees		frees;
	int			ending;	/* tt_ending: the box is going down */
	/*
	 * A command taken (tt_set): its work is the next tick's (an off's
	 * drop, an on's point of the hour), now: tt_next_ms says so.
	 */
	int			tick_due;
	/*
	 * The next hour on the wall clock (CLOCK_REALTIME, absolute): it
	 * fires at the hour, or at a step of the clock (ECANCELED).
	 */
	int			hour_fd;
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
	return (t->ending || t->host.quitting(t->host.arg));
}

/* The host holds the images (tt_host hold): no point or mount starts. */
static int
tt_host_holds(const struct tt *t)
{
	return (t->host.hold != NULL && t->host.hold(t->host.arg));
}

/* The hour now, a point's: the top of it. */
static time_t
tt_hour(void)
{
	time_t	now = time(NULL);

	return (now - now % 3600);
}

/*
 * hour_fd set to the next hour.  A clock stepped since cancels it
 * (TFD_TIMER_CANCEL_ON_SET): the hour named again.  0, or -1 said.
 */
static int
tt_hour_arm(struct tt *t)
{
	struct itimerspec	its;

	memset(&its, 0, sizeof(its));
	its.it_value.tv_sec = tt_hour() + 3600;
	if (timerfd_settime(t->hour_fd, TFD_TIMER_ABSTIME |
	    TFD_TIMER_CANCEL_ON_SET, &its, NULL) != 0) {
		warn("monitor: points: the hour's timer");
		return (-1);
	}
	return (0);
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

static void	tt_seen_drop(struct tt *, const char *dir);
static int	tt_open_latest(const struct tt_home *, int share);

/* dir's record written: a stopped session's read of it forgotten. */
static int
tt_record_put(struct tt *t, const char *dir, int sfd,
    const struct keys_place_rec *r)
{
	tt_seen_drop(t, dir);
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

/* The home of session, mapped: the one lookup of the API.  NULL none. */
static struct tt_home *
tt_home_find(struct tt *t, const char *session)
{
	size_t	i;

	for (i = 0; i < TT_HOMES; i++)
		if (t->homes[i].active &&
		    strcmp(t->homes[i].session, session) == 0)
			return (&t->homes[i]);
	return (NULL);
}

/* The world's share, when the host mapped it. */
static struct tt_home *
tt_share(struct tt *t)
{
	return (t->homes[TT_SHARE_SLOT].active ? &t->homes[TT_SHARE_SLOT] :
	    NULL);
}

/*
 * The image session h's request is of: its home, or, share, the world's
 * share (NULL: none, or h does not share).
 */
static struct tt_home *
tt_image(struct tt *t, struct tt_home *h, int share)
{
	return (!share ? h : h->share_gid != 0 ? tt_share(t) : NULL);
}

/* A job's owner made h, or the box's for NULL. */
static void
tt_owner_set(const struct tt *t, struct tt_owner *o, const struct tt_home *h)
{
	o->slot = h != NULL ? (int)(h - t->homes) : -1;
	(void)strlcpy(o->session, h != NULL ? h->session : "",
	    sizeof(o->session));
}

/*
 * A child's fds: src's n, each dup'd past the monitor's first, then at
 * 3 to 3 + n - 1 in src's order, every other fd closed.  0, or -1.
 */
/* The host's lock (tt_host lock_fd), each job child's: -1 none. */
static int	tt_lock_fd = -1;

/* A child's copy of the host's lock, out of the way of its dups: -1. */
static int
tt_lock_up(void)
{
	return (tt_lock_fd >= 0 ? fcntl(tt_lock_fd, F_DUPFD_CLOEXEC, 10) :
	    -1);
}

/*
 * A child's fds past low closed but the host's lock, which goes to low
 * (lk: tt_lock_up's, -1 none): an orphan of a killed host holds it.
 * 0, or -1: a host with a lock whose copy is not kept (the child ends).
 */
static int
tt_closefrom(int low, int lk)
{
	if (tt_lock_fd >= 0 && (lk < 0 || dup3(lk, low, O_CLOEXEC) != low))
		return (-1);
	closefrom(lk >= 0 ? low + 1 : low);
	return (0);
}

static int
tt_fds_place(const int *src, int n)
{
	int	h[8], i, lk = tt_lock_up();

	for (i = 0; i < n; i++)
		if ((h[i] = fcntl(src[i], F_DUPFD_CLOEXEC, 10)) < 0)
			return (-1);
	for (i = 0; i < n; i++)
		if (dup3(h[i], 3 + i, O_CLOEXEC) != 3 + i)
			return (-1);
	return (tt_closefrom(3 + n, lk));
}

/* A job's owner's home, while it is still that session's; NULL else. */
static struct tt_home *
tt_owner_home(struct tt *t, const struct tt_owner *o)
{
	struct tt_home	*h;

	if (o->slot < 0 || o->slot >= TT_IMAGES)
		return (NULL);
	h = &t->homes[o->slot];
	return (h->active && strcmp(h->session, o->session) == 0 ? h : NULL);
}

/*
 * The session directory dir in the store's tt/, made first when create
 * says so, opened beneath the store (no link, no ..): its fd, or -1.
 */
static int
tt_dir_open(const struct tt *t, const char *dir, int create)
{
	int	sfd, tfd = -1, dfd = -1;

	if ((sfd = t->host.store_open(t->host.arg)) < 0)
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
tt_home_key(const struct tt *t, const struct tt_home *h, uint8_t *out,
    size_t len)
{
	/* An image with a key of its own: its label's. */
	if (h != NULL && (h->vm || h->root))
		return (t->host.image_key(t->host.arg, h->label, out, len));
	return (t->host.home_key(t->host.arg, h != NULL ? h->session : "",
	    out, len));
}

static int
tt_screen_hash(const struct tt *t, uint8_t *out, size_t len)
{
	return (t->host.screen_hash(t->host.arg, out, len));
}

/* The store's free bytes, one reading an hour, the last HELPER_TM_FREES. */
static void
monitor_tm_free(struct tt *t, uint64_t free)
{
	struct tt_frees	*f = &t->frees;
	time_t		 h = time(NULL) / 3600;

	if (f->nfree > 0 && h == f->free_hour)
		return;
	f->free_hour = h;
	if (f->nfree == HELPER_TM_FREES) {
		memmove(f->frees, f->frees + 1,
		    (HELPER_TM_FREES - 1) * sizeof(f->frees[0]));
		f->nfree--;
	}
	f->frees[f->nfree++] = free;
}

/* h's points on: its switch when F11 set it, else dom0.conf's line. */
static int
monitor_points_on(const struct tt *t, const struct tt_home *h)
{
	return ((h->tm.tm & KEYS_PLACE_TM_SET) ?
	    (h->tm.tm & KEYS_PLACE_TM_ON) != 0 : t->points_conf);
}

struct place_out;
static void	monitor_place_made(struct tt *t, struct place_out *o);

/*
 * A look done stays while every point it looked in is there: one
 * thinned or deleted since, and its versions name points gone, their
 * hours past the oldest F11 is told of.  Then the look ends, to be
 * asked again.
 */
static void
monitor_look_held(struct tt *t, struct tt_home *h)
{
	struct tt_look	*lk = &h->look;
	struct tt_home	*img = tt_image(t, h, lk->share);
	uint32_t	 i;
	long		 k;

	if (lk->state != HELPER_TM_OPEN_DONE)
		return;
	for (i = 0; img != NULL && i < lk->m.of; i++) {
		for (k = 0; k < img->tm.npoints; k++)
			if (img->tm.hours[k] == lk->m.hours[i])
				break;
		if (k == img->tm.npoints) {
			memset(lk, 0, sizeof(*lk));
			lk->state = HELPER_TM_OPEN_NONE;
			return;
		}
	}
}

/*
 * h's points into its switch, newest first: at its record's read and
 * after each point child of its, never each ask.
 */
static void
monitor_tm_list(struct tt *t, struct tt_home *h)
{
	struct points_found	*f = t->point_found;
	long			 n, i;

	n = points_list(h->dfd, points_top(time(NULL)), f, POINTS_MAX);
	for (i = 0; i < n; i++) {
		h->tm.hours[i] = f[i].hour;
		h->tm.bytes[i] = f[i].bytes;
	}
	h->tm.npoints = n;
	monitor_look_held(t, h);
}

/*
 * h's record's switch into its switch, once the master is held; one that
 * does not open, none.  Its points listed then.
 */
static void
monitor_tm_read(struct tt *t, struct tt_home *h)
{
	struct keys_place_rec	 r;
	int			 sfd, rc;

	if ((sfd = tt_home_fd(h)) < 0)
		return;
	h->tm.read = 1;
	h->tm.tm = 0;
	if ((rc = tt_record(t, h->dir, sfd, &r)) < 0)
		warnx("monitor: points: the record does not open: dom0.conf "
		    "decides");
	else
		h->tm.tm = r.flags & KEYS_PLACE_TM;
	if (h->tm.tm & KEYS_PLACE_TM_SET)
		warnx("monitor: points: %s, set in F11",
		    h->tm.tm & KEYS_PLACE_TM_ON ? "on" : "off");
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	monitor_tm_list(t, h);
}

/*
 * The point child: t->point_job, with the store at 3 and the image
 * at 4, nothing else of the monitor's past stdio: another image's flock
 * must not live on in it.
 */
#define POINT_FD_STORE	3
#define POINT_FD_IMG	4
#define POINT_FD_DEV	5	/* the home's device, synced before a compare */
#define POINT_FD_QZ	6	/* a VM's quiesce socket */
static int
monitor_points_fork(struct tt *t)
{
	struct points_job	*j = &t->point_job;
	pid_t			 pid;
	int			 hs, hi = -1, hd = -1, hq = -1, lk;

	if ((pid = fork()) != 0)
		return (pid < 0 ? -1 : (int)pid);
	/* A locked host's child: it lives on the image it suspends too. */
	if (t->host.locked)
		(void)mlockall(MCL_CURRENT | MCL_FUTURE);
	lk = tt_lock_up();
	if ((hs = fcntl(j->store_fd, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (j->img_fd >= 0 && (hi = fcntl(j->img_fd, F_DUPFD_CLOEXEC, 10)) <
	    0) || (j->dev_fd >= 0 && (hd = fcntl(j->dev_fd, F_DUPFD_CLOEXEC,
	    10)) < 0) || dup3(hs, POINT_FD_STORE, O_CLOEXEC) !=
	    POINT_FD_STORE || (hi >= 0 && dup3(hi, POINT_FD_IMG, O_CLOEXEC) !=
	    POINT_FD_IMG) || (hd >= 0 && dup3(hd, POINT_FD_DEV, O_CLOEXEC) !=
	    POINT_FD_DEV) || (j->qz_fd > 0 && ((hq = fcntl(j->qz_fd,
	    F_DUPFD_CLOEXEC, 10)) < 0 || dup3(hq, POINT_FD_QZ, O_CLOEXEC) !=
	    POINT_FD_QZ)))
		_exit(POINTS_FAILED);
	if (tt_closefrom(POINT_FD_QZ + 1, lk) != 0)
		_exit(POINTS_FAILED);
	j->store_fd = POINT_FD_STORE;
	j->img_fd = hi >= 0 ? POINT_FD_IMG : -1;
	j->dev_fd = hd >= 0 ? POINT_FD_DEV : -1;
	j->qz_fd = hq >= 0 ? POINT_FD_QZ : -1;
	_exit(points_run(j));
}

/*
 * The child started on the job, owner h's (NULL: a drop of every point,
 * the box's), slot the home it suspends (-1 none): its state, and the
 * store fd closed.
 */
static void
monitor_points_start(struct tt *t, const struct tt_home *h, int slot,
    const char *dm, const char *name)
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
	tt_owner_set(t, &t->point.owner, h);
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

static void	tt_thin_mounted(struct tt *, const struct tt_home *,
		    struct points_job *);

/*
 * The session directory dfd as j's store: its anchor and its points into
 * j's list, at most POINTS_MAX.  0 nothing to drop (dfd closed), 1 a list.
 */
static int
monitor_points_drop_list(struct tt *t, const struct tt_home *img, int dfd,
    struct points_job *j)
{
	long	n, k;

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
	/* A mounted point's blocks its clone holds: it goes after u. */
	if (img != NULL)
		tt_thin_mounted(t, img, j);
	if (j->nthin == 0) {
		(void)close(dfd);
		return (0);
	}
	j->store_fd = dfd;
	return (1);
}

/*
 * Session i's directory, when it has one, its list (monitor_points_drop_
 * list), its name into dir.  0 nothing to drop or no directory, 1 a
 * list, -1 past the last session.
 */
static int
monitor_points_drop_dir(struct tt *t, size_t i, struct points_job *j,
    char *dir)
{
	const char	*l, *session;
	int		 dfd;

	if ((l = t->host.label(t->host.arg, i, &session)) == NULL)
		return (-1);
	if (l[0] == '\0' || t->host.dir(t->host.arg, session, dir) != 0 ||
	    (dfd = tt_dir_open(t, dir, 0)) < 0)
		return (0);
	return (monitor_points_drop_list(t, tt_home_find(t, session), dfd,
	    j));
}

/*
 * Every point of h's deleted, or with h NULL of every session of the
 * world's, in point children, a list of POINTS_MAX of one session's each;
 * again, the rest after each list: a list whose first name is the last
 * one's means its unlinks failed, and it stops.
 */
static void
monitor_points_drop(struct tt *t, struct tt_home *h, const char *why,
    int again)
{
	struct points_job	*j = &t->point_job;
	char			 dir[TT_DIR_MAX + 1];
	char			 first[sizeof(t->points_first)];
	size_t			 i;
	int			 r = 0, dfd;

	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = j->store_fd = -1;
	if (h != NULL) {
		(void)strlcpy(dir, h->dir, sizeof(dir));
		r = (dfd = tt_home_fd(h)) >= 0 &&
		    monitor_points_drop_list(t, h, dfd, j) == 1 ? 1 : -1;
	} else
		for (i = 0; (r = monitor_points_drop_dir(t, i, j, dir)) == 0;
		    i++)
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
	monitor_points_start(t, h, -1, "", "");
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
 * F11's n or c begun on ms, its job j planned: what TM_STATUS says
 * until its end.  A take's time is its newest point's, made (its
 * file's modify time), so an n with no change says when that was; a
 * consolidate's count, the points it deletes.  Done at once when no
 * child runs.
 */
static void
tt_now_begin(struct tt_home *ms, int sfd, int take, const struct points_job *j)
{
	struct stat	st;

	ms->tm.now_mode = take == TM_TAKE_NOW ? HELPER_TM_TAKE :
	    HELPER_TM_CONSOLIDATE;
	ms->tm.now_code = 0;
	ms->tm.now_count = (uint32_t)j->nthin;
	ms->tm.now_time = j->newest[0] != '\0' && fstatat(sfd, j->newest, &st,
	    AT_SYMLINK_NOFOLLOW) == 0 ? st.st_mtime : 0;
	ms->tm.now = HELPER_TM_MAKE_DONE;
}

/*
 * A point of ms's home for the hour (take TM_TAKE_HOUR): none when one is
 * there, or the store is under 5% free (the thinning still runs); else
 * the child, with the thinning's list.  TM_TAKE_NOW, F11's n: a point,
 * this hour's replaced, none under 5% free, nothing thinned.
 * TM_TAKE_OFF (points stopped in F11, or d's o): no point, the kept ones
 * thinned as the keep set says, the child only when one goes.  asked
 * (F11's n or d's o): its end the home's now for TM_STATUS (tt_now_begin),
 * a refusal its why, the clock's too.  NULL, or why not.
 */
static const char *
monitor_points_take(struct tt *t, struct tt_home *ms, time_t hour, int take,
    int asked)
{
	struct points_job	*j = &t->point_job;
	struct points_found	*f = t->point_found;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	char			 h[POINTS_HOUR_LEN + 1];
	int			 sfd, plan;
	long			 n;

	if (fstatvfs(ms->dfd, &sv) != 0)
		return ("the disk's free space is not read");
	if ((sfd = tt_home_fd(ms)) < 0)
		return ("the points' directory does not open");
	if ((n = points_list(sfd, points_top(time(NULL)), f,
	    POINTS_MAX)) < 0 || points_hour(hour, h) != 0) {
		warnx("monitor: points: the points not listed");
		(void)close(sfd);
		return ("the points are not listed");
	}
	if (monitor_points_gate(t, ms, n, take != TM_TAKE_OFF, &ck) != 0) {
		(void)close(sfd);
		return ("the clock is behind the newest point");
	}
	if (asked && !ck.thin && take == TM_TAKE_OFF) {
		(void)close(sfd);
		return ("the clock is not trusted: nothing deleted");
	}
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	plan = tm_points_plan(f, n, hour, time(NULL), take, points_room(
	    sv.f_bavail, sv.f_blocks), ck.thin, tm_points_newest(f, n,
	    time(NULL), tt_clock_synced(t)), j);
	tt_thin_mounted(t, ms, j);
	if (plan == TM_PT_EXISTS)
		warnx("monitor: points: this hour's is there");
	if (plan == TM_PT_LOW)
		warnx("monitor: points: the store is under %d%% free: "
		    "no point", POINTS_LOW_PCT);
	if (asked && plan == TM_PT_LOW && take == TM_TAKE_NOW) {
		(void)close(sfd);
		return ("the disk is nearly full: no point");
	}
	if (asked)
		tt_now_begin(ms, sfd, take, j);
	if (plan == TM_PT_EXISTS || plan == TM_PT_NONE || ((plan ==
	    TM_PT_LOW || plan == TM_PT_THIN) && j->nthin == 0)) {
		(void)close(sfd);
		return (NULL);
	}
	if (plan == TM_PT_THIN || plan == TM_PT_LOW) {
		monitor_points_start(t, ms, -1, "", "");
	} else {
		j->img_fd = ms->dc.img_fd;
		/* Its file system synced before the compare (mon_points.h). */
		j->dev_fd = open(ms->dc.node, O_RDONLY | O_CLOEXEC);
		/* A VM whose PID 1 said hello: quiesced around the clone. */
		j->qz_fd = ms->vm && ms->qz_hello ? ms->qz_fd : -1;
		(void)strlcpy(j->dm, ms->dc.name, sizeof(j->dm));
		(void)strlcpy(j->name, h, sizeof(j->name));
		monitor_points_start(t, ms, (int)(ms - t->homes), j->dm,
		    j->name);
	}
	t->point.asked = asked && t->point.pid != -1;
	if (!asked)
		return (NULL);
	ms->tm.now = t->point.pid != -1 ? HELPER_TM_MAKE_RUNNING :
	    HELPER_TM_MAKE_REFUSED;
	return (t->point.pid != -1 ? NULL : "the point did not start");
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
	static const char *const	 qzwhy[] = { "",
					    ", clean: the guest quiesced",
					    ", crash-consistent: the guest did not "
					    "freeze", ", crash-consistent: the guest "
					    "thawed before the clone's end" };
	char				 part[POINTS_NAME_LEN + sizeof(".part")];
	char				 why[sizeof(t->points_more)];
	struct tt_home			*h;
	size_t				 i;
	int				 code = -1, qz = 0, fd;

	monitor_points_device(t);
	if (t->point.name[0] != '\0') {
		(void)snprintf(part, sizeof(part), "%s.part",
		    t->point.name);
		(void)unlinkat(t->point.dfd, part, 0);
	}
	(void)close(t->point.dfd);
	t->point.dfd = -1;
	if (WIFEXITED(t->point.status)) {
		code = POINTS_CODE(WEXITSTATUS(t->point.status));
		qz = POINTS_QZ(WEXITSTATUS(t->point.status));
	}
	if (code == POINTS_NOREFLINK)
		t->points_noreflink = 1;
	/* Its home's session named: a world has more than one home. */
	h = tt_owner_home(t, &t->point.owner);
	if (t->point.killed)
		warnx("monitor: points: the point child, past %d s, killed",
		    MONITOR_POINT_MS / 1000);
	else if (code < POINTS_TAKEN || code > POINTS_FAILED)
		warnx("monitor: points: the point child died");
	else
		warnx("monitor: points: %s%s%s%s%s%s", what[code],
		    h != NULL ? " (" : "", h != NULL ? h->session : "",
		    h != NULL && h->root ? ", root" : "", h != NULL ? ")" : "",
		    code == POINTS_TAKEN ? qzwhy[qz] : "");
	tt_store_put(t);
	/*
	 * The point's home's record sealed again at each point; a new
	 * point, its copy to the place.
	 */
	if (h != NULL && t->place.child == -1 && t->point.slot >= 0 &&
	    (fd = tt_home_fd(h)) >= 0) {
		if (tt_record_reseal(t, h->dir, fd) < 0)
			warnx("monitor: place: the record is not sealed again");
		(void)close(fd);
		tt_store_put(t);
	}
	if (h != NULL && code == POINTS_TAKEN)
		tm_round_poke(&h->place.r);
	if (h != NULL)
		h->tm.last = code >= POINTS_TAKEN && code <= POINTS_FAILED &&
		    !t->point.killed ? (uint32_t)code + 1 : POINTS_FAILED + 1;
	/* F11's n or d's o: its end, a take's time. */
	if (h != NULL && t->point.asked) {
		h->tm.now = HELPER_TM_MAKE_DONE;
		h->tm.now_code = h->tm.last;
		if (code == POINTS_TAKEN && !t->point.killed)
			h->tm.now_time = time(NULL);
	}
	t->point.asked = 0;
	t->point.pid = -1;
	t->point.slot = -1;
	t->point.dm[0] = t->point.name[0] = '\0';
	/* A drop with more than one list holds: the rest now. */
	(void)strlcpy(why, t->points_more, sizeof(why));
	t->points_more[0] = '\0';
	if (why[0] != '\0' && code == POINTS_THINNED && !t->point.killed &&
	    (h != NULL || t->point.owner.slot < 0))
		monitor_points_drop(t, h, why, 1);
	/* Its home's list again; a drop of every session's, every list. */
	for (i = 0; i < TT_IMAGES; i++)
		if (t->homes[i].active && t->homes[i].tm.read &&
		    (t->point.owner.slot < 0 || h == &t->homes[i]))
			monitor_tm_list(t, &t->homes[i]);
}

/* h's anchor kept: what it alone holds, F11's. */
static void
monitor_anchor_kept(struct tt_home *h, int sfd)
{
	int64_t	own;
	int	afd;

	h->tm.anchor_bytes = 0;
	if ((afd = openat_beneath(sfd, POINTS_ANCHOR, O_RDONLY, 0, 0)) < 0)
		return;
	if ((own = points_unshared(afd)) > 0)
		h->tm.anchor_bytes = (uint64_t)own;
	(void)close(afd);
}

/*
 * Once an hour, before the hour's point: ms's anchor dropped, in a point
 * child, when tm_anchor_drop says why.  Points off kills its
 * running copy first, as the 1% rule does; for the rest a copy runs to
 * its end, and the look is tried each pass after.  1 when the pass is
 * the drop's.
 */
static int
monitor_anchor_check(struct tt *t, struct tt_home *ms, time_t hour)
{
	struct points_job	*j = &t->point_job;
	struct keys_place_rec	 r;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	const char		*why = NULL;
	time_t			 copied = 0;
	int			 sfd, rc;

	if (fstatvfs(ms->dfd, &sv) != 0 || (sfd = tt_home_fd(ms)) < 0) {
		ms->tm.anchor_bytes = 0;
		ms->tm.anchor_hour = hour;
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
		why = tm_anchor_drop(monitor_points_on(t, ms), points_room(
		    sv.f_bavail, sv.f_blocks), ck.thin, time(NULL), copied);
	}
	if (why == NULL) {
		monitor_anchor_kept(ms, sfd);
		(void)close(sfd);
		ms->tm.anchor_hour = hour;
		return (0);
	}
	/* A copy holds the anchor: its own home's killed when points stop. */
	if (t->place.child != -1) {
		if (!monitor_points_on(t, ms) &&
		    tt_owner_home(t, &t->place.owner) == ms)
			monitor_place_kill(t, why);
		(void)close(sfd);
		return (0);
	}
	warnx("monitor: place: the anchor dropped: %s", why);
	ms->tm.anchor_bytes = 0;
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	(void)strlcpy(j->thin[0], POINTS_ANCHOR, sizeof(j->thin[0]));
	j->nthin = 1;
	ms->tm.anchor_hour = hour;
	monitor_points_start(t, ms, -1, "", "");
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
 * under 1% free a copy killed, else the host's own freed (store_full)
 * and every point dropped.  1 it acted.
 */
static int
monitor_points_room(struct tt *t, uint64_t now)
{
	struct statvfs	sv;
	int		sfd, rc;

	if (now < t->point_room_ms)
		return (0);
	t->point_room_ms = now + MONITOR_POINT_ROOM_MS;
	if ((sfd = t->host.store_open(t->host.arg)) < 0)
		return (0);
	rc = fstatvfs(sfd, &sv);
	(void)close(sfd);
	if (rc != 0)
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
	if (t->host.store_full != NULL && t->host.store_full(t->host.arg)) {
		t->point_room_ms = 0;	/* read again at the next tick */
		return (1);
	}
	monitor_points_drop(t, NULL, "the store is under 1% free", 0);
	return (1);
}

/*
 * A home's turn, at most one child: its record's switch read once the
 * master is held (a world's record is its); each hour its anchor's look;
 * off by dom0.conf with F11's switch not set, its points dropped once,
 * never under its running copy, which holds a point and moves the
 * anchor; else each hour its point.  1 when a child started.
 */
/* A mapping's node there: a VM disk's point is due (tm_point_due). */
static int
tt_mapped(const char *node)
{
	return (access(node, F_OK) == 0);
}

/*
 * A point may be taken now (the tick's, F11's n and d's o): the store
 * at its one time, the box not going down, no mount child running.
 */
static int
tt_points_may(const struct tt *t)
{
	return (tt_store_timed(t) && !tt_quitting(t) && t->opener.pid == -1);
}

/*
 * ms's point due (tm_point_due): mapped, not tried at the hour tried, its
 * file system mounted (a VM's disk mapped alone).
 */
static int
tt_point_due(const struct tt_home *ms, time_t tried, time_t hour)
{
	return (tm_point_due(ms->active, tried, hour, ms->vm ? tt_mapped :
	    dmcrypt_mounted, ms->dc.node));
}

static int
monitor_points_home(struct tt *t, struct tt_home *ms, time_t hour)
{
	if (!ms->tm.read) {
		if (!tt_keys_ready(t))
			return (0);
		monitor_tm_read(t, ms);
	}
	if (ms->tm.anchor_hour != hour && monitor_anchor_check(t, ms, hour))
		return (1);
	if (!monitor_points_on(t, ms) && !(ms->tm.tm & KEYS_PLACE_TM_SET)) {
		if (!tm_points_drop_now(0, ms->tm.tm, ms->tm.dropped,
		    t->place.child != -1 &&
		    tt_owner_home(t, &t->place.owner) == ms))
			return (0);
		ms->tm.dropped = 1;
		monitor_points_drop(t, ms, "points = 0", 0);
		return (1);
	}
	/* A host whose points are asked (tt_host on_demand): none hourly. */
	if (t->host.on_demand)
		return (0);
	/* A VM's disk is mapped, never mounted in dom0: due while mapped. */
	if (t->points_noreflink || !tt_point_due(ms, ms->pt_hour, hour) ||
	    tt_host_holds(t))
		return (0);
	ms->pt_hour = hour;
	(void)monitor_points_take(t, ms, hour, monitor_points_on(t, ms) ?
	    TM_TAKE_HOUR : TM_TAKE_OFF, 0);
	return (t->point.pid != -1);
}

/*
 * Each VM's quiesce socket read, but the point child's while it holds
 * it: its guest's PID 1 says hello once it can freeze (qz.h).  A guest
 * that never says it is never asked, and its points never wait on it.
 * Anything else on it now is an answer too late, dropped.
 */
static void
tt_qz_hello(struct tt *t)
{
	struct qz_msg	m;
	size_t		i;

	for (i = 0; i < TT_IMAGES; i++) {
		if (!t->homes[i].active || t->homes[i].qz_fd <= 0 ||
		    (t->point.pid != -1 && t->point.slot == (int)i))
			continue;
		while (recv(t->homes[i].qz_fd, &m, sizeof(m), MSG_DONTWAIT) ==
		    (ssize_t)sizeof(m))
			if (m.op == QZ_HELLO && !t->homes[i].qz_hello) {
				t->homes[i].qz_hello = 1;
				/* Said where points are kept: not the decoy. */
				if (monitor_points_on(t, &t->homes[i]))
					warnx("monitor: points: %s: its guest "
					    "quiesces before each point",
					    t->homes[i].session);
			}
	}
}

/*
 * tt_off_none's rule: a home whose switch is off holds no points, each
 * deleted at the first tick no job of its holds the store (tt_set's busy
 * test); one mounted keeps them, said once, until its unmount.  1 a drop
 * started.
 */
static int
monitor_points_off_none(struct tt *t)
{
	struct tt_home	*h;
	size_t		 i;

	if (!t->off_none)
		return (0);
	for (i = 0; i < TT_IMAGES; i++) {
		h = &t->homes[i];
		if (!h->active || !h->tm.read || monitor_points_on(t, h))
			continue;
		monitor_tm_list(t, h);
		if (h->tm.npoints <= 0)
			continue;
		if (t->place.child != -1 || t->opener.pid != -1 ||
		    t->rewrap[i].pid != -1)
			return (0);
		if (tt_open_latest(h, 0) >= 0) {
			if (!h->off_said)
				warnx("monitor: points: off: a point is "
				    "mounted; the points go once it is "
				    "unmounted");
			h->off_said = 1;
			continue;
		}
		h->off_said = 0;
		monitor_points_drop(t, h, "off: it holds none", 0);
		return (1);
	}
	return (0);
}

/*
 * Each pass: a live child finished or, past its time, killed; each
 * minute the 1% rule; then each mapped home's turn (monitor_points_home)
 * until one starts a child.  One at a time.
 */
static void
monitor_points_tick(struct tt *t)
{
	uint64_t	now = tt_now_ms(t);
	time_t		hour;
	size_t		i;

	tt_qz_hello(t);
	if (monitor_points_child(t, now))
		return;
	if (!tt_points_may(t))
		return;
	if (monitor_points_room(t, now))
		return;
	if (monitor_points_off_none(t))
		return;
	hour = tt_hour();
	for (i = 0; i < TT_IMAGES; i++)
		if (t->homes[i].active &&
		    monitor_points_home(t, &t->homes[i], hour))
			return;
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
 * device whose authorized is 1, the disk h's place was last found on
 * first.  How many.
 */
static size_t
monitor_place_disks(const struct tt_home *h, struct monitor_place_disk *d,
    size_t max)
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
		if (d[i].dev == h->place.r.found) {
			struct monitor_place_disk	sw = d[0];

			d[0] = d[i];
			d[i] = sw;
			break;
		}
	return (n);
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
monitor_place_fork(struct place_job *j, int ch, int bus, int locked)
{
	struct backup_vm	vm;
	struct place_out	o;
	int			src[PLACE_FDS], h[PLACE_FDS], i, lk;
	int			dst[PLACE_FDS] = { PLACE_FD_CH, PLACE_FD_BUS,
				    PLACE_FD_POINT, PLACE_FD_ANCHOR,
				    PLACE_FD_KEYS };
	pid_t			pid;

	if ((pid = fork()) != 0)
		return (pid);
	o.code = PLACE_FAILED;
	lk = tt_lock_up();
	src[0] = ch;
	src[1] = bus;
	src[2] = j->point_fd;
	src[3] = j->anchor_fd;
	src[4] = j->keys_fd;
	/* Out of the way first, so no dup lands on another. */
	for (i = 0; i < PLACE_FDS; i++)
		if ((h[i] = src[i] < 0 ? -1 : fcntl(src[i], F_DUPFD_CLOEXEC,
		    10)) < 0 && src[i] >= 0)
			goto out;
	for (i = 0; i < PLACE_FDS; i++)
		if (h[i] >= 0 && dup3(h[i], dst[i], O_CLOEXEC) != dst[i])
			goto out;
	if (tt_closefrom(PLACE_FD_KEYS + 1, lk) != 0)
		goto out;
	for (i = 2; i < PLACE_FDS; i++)
		if (h[i] < 0)
			(void)close(dst[i]);
	j->point_fd = h[2] >= 0 ? PLACE_FD_POINT : -1;
	j->anchor_fd = h[3] >= 0 ? PLACE_FD_ANCHOR : -1;
	j->keys_fd = h[4] >= 0 ? PLACE_FD_KEYS : -1;
	/* Its record's secrets: no core; and, a locked host's, no swap. */
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0 ||
	    (locked && mlockall(MCL_CURRENT) != 0))
		goto out;
	if (place_cage() != 0 || backup_vm_attach(&vm, PLACE_FD_BUS) != 0)
		goto out;
	(void)place_run(&vm, j, &o);
	(void)write_exact(PLACE_FD_CH, &o, sizeof(o), NULL);
out:
	explicit_bzero(j, sizeof(*j));
	_exit(o.code);
}

/*
 * Every point and the anchor kept; the place's job killed, its VM too,
 * or the VM alone when its child never started.
 */
/* The job's word in its log lines: the share's said apart. */
static const char *
tt_place_word(const struct tt *t)
{
	static char	w[sizeof("place (, root)") + SESSION_NAME_MAX];

	if (t->place.root[0] == '\0')
		return (t->place.share ? "place (share)" : "place");
	(void)snprintf(w, sizeof(w), "place (%s, root)", t->place.root);
	return (w);
}

static void
monitor_place_kill(struct tt *t, const char *why)
{
	if (t->place.killed || (t->place.child == -1 &&
	    t->place.vmm == -1))
		return;
	warnx("monitor: %s: %s: the copy killed", tt_place_word(t), why);
	if (t->place.child != -1)
		(void)kill(t->place.child, SIGKILL);
	if (t->place.vmm != -1)
		(void)kill(t->place.vmm, SIGKILL);
	t->place.killed = 1;
}

/*
 * ttvm launched on *dfd (the place's disk, -1 none) and j's
 * point, and the child forked on j: the job runs.  The host's VMM or
 * agent holds its own open of the disk (its O_EXCL), so this one is
 * closed, set -1, before the job's child forks: no MOUNT finds it held
 * here (byol's agent mounts it on the box).  reach 0: no NIC; else an
 * NFS or SMB place's port on the switch (the host's, tt_host.vm_start).
 * 0, or -1 said.  The caller closes its other fds.
 */
static int
monitor_place_launch(struct tt *t, struct tt_home *h, struct place_job *j,
    int *dfd, int reach)
{
	uint32_t	place = 0;
	int		cv[2] = { -1, -1 }, rc = -1, bus;
	pid_t		pid;

	(void)place_net_host(&j->rec, &place);
	pid = t->host.vm_start(t->host.arg, *dfd, j->point_fd, reach,
	    j->rec.kind, place, &bus);
	if (*dfd >= 0) {
		(void)close(*dfd);
		*dfd = -1;
	}
	if (pid < 0)
		return (-1);
	t->place.vmm = pid;
	t->place.killed = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0) {
		monitor_place_kill(t, "no answer for its child");
		(void)close(bus);
		goto out;
	}
	pid = monitor_place_fork(j, cv[1], bus, t->host.locked);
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
	tt_owner_set(t, &t->place.owner, h);
	h->place.running = 1;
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
	struct tt_home	*h;
	int		 sfd, reach;
	int		*dfd;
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
	return (monitor_place_launch(bc->t, bc->h, bc->j, bc->dfd, bc->reach));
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
	else if (r == 0)
		warnx("monitor: %s: a %s begins, the record unclean until "
		    "it ends", tt_place_word(t), bc->j->mode ==
		    PLACE_JOB_SCRUB ? "scrub" : "copy");
	return (r == 0 ? 0 : -1);
}

/*
 * A record's place as F6 and F11 say it: kind, newest copy, pending,
 * address.
 */
static void
tt_rec_place(const struct keys_place_rec *r, struct tt_rec_place *rp)
{
	memset(rp, 0, sizeof(*rp));
	rp->kind = r->kind;
	memcpy(rp->newest, r->anchor.hour, sizeof(rp->newest));
	rp->newest[sizeof(rp->newest) - 1] = '\0';
	rp->pending = (r->flags & KEYS_PLACE_PENDING) != 0;
	(void)strlcpy(rp->addr, r->addr, sizeof(rp->addr));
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
 * h's record, on the secrets' page, and F6's absent from it: the place
 * it names and its newest copy.  -1: none, or it does not open.
 */
static int
monitor_place_record(struct tt *t, struct tt_home *h, int sfd,
    struct keys_place_rec *rec)
{
	struct tt_rec_place	rp;
	int			r;

	if ((r = tt_record(t, h->dir, sfd, rec)) != 0) {
		if (r < 0)
			warnx("monitor: place: the record does not open");
		return (-1);
	}
	tt_rec_place(rec, &rp);
	h->place.kind = rp.kind;
	memcpy(h->place.newest, rp.newest, sizeof(h->place.newest));
	h->place.pending = rp.pending;
	memcpy(h->place.addr, rp.addr, sizeof(h->place.addr));
	return (0);
}

/*
 * An NFS or SMB place: ttvm's own port on the net
 * VM's switch, of the booted world's reach.  With no such path no job
 * runs, and F6 says so: never "absent", never dom0's tap.  The job waits
 * while ttvm before it still holds its port (the net VM drops it
 * a moment after), or the net VM is not ready.  0 and *net go; else
 * monitor_place_start's answer: 1 waits, 2 the retry.
 */
static int
monitor_place_net(struct tt *t, struct tt_home *ms, uint32_t kind, int *net)
{
	int	busy, wait;

	*net = t->host.vm_net(t->host.arg, kind, ms->reach, &busy, &wait);
	if (*net == TM_NET_NO) {
		if (!ms->place.nonet)
			warnx("monitor: %s: no network for ttvm",
			    tt_place_word(t));
		ms->place.nonet = 1;
		return (2);
	}
	ms->place.nonet = 0;
	return (*net == TM_NET_SWITCH && (busy || wait) ? 1 : 0);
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

/* h's USB place's disk, its round's pick, opened; -1 none to try, said. */
static int
monitor_place_disk(struct tt *t, struct tt_home *h, int mode)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	dev_t				 devs[MONITOR_PLACE_DISKS];
	char				 dev[64];
	size_t				 n, i;
	long				 pick;
	int				 dfd = -1;

	n = monitor_place_disks(h, d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n; i++)
		devs[i] = d[i].dev;
	while (dfd < 0 && (pick = tm_round_pick(&h->place.r, mode, devs,
	    n)) >= 0) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", d[pick].name);
		if ((dfd = open(dev, O_RDWR | O_EXCL | O_CLOEXEC |
		    O_NOCTTY)) >= 0)
			t->place.disk = d[pick].dev;
		else if (mode == PLACE_JOB_SCRUB)
			break;		/* the place's own disk alone */
	}
	if (dfd < 0 && !h->place.have_last)
		warnx("monitor: %s: %s not there, newest copy %s",
		    tt_place_word(t), place_kind_name(h->place.kind),
		    h->place.newest[0] != '\0' ? h->place.newest : "none");
	return (dfd);
}

/* The job's end, its thinning's gate and the world's file, from its record. */
static void
monitor_place_job(struct tt *t, const struct tt_home *ms,
    const struct keys_place_rec *rec, struct place_job *j)
{
	struct tm_clock	ck;
	uint8_t		key[KEYS_HOME_KEY_LEN];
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
	/*
	 * The world's file under the key the place's header holds (a record
	 * keeps none), its generation the job's time.
	 */
	if (tt_home_key(t, ms, key, sizeof(key)) != 0 ||
	    t->host.world(t->host.arg, rec, key, (uint64_t)j->now, j->world,
	    sizeof(j->world)) != KEYS_WORLD_LEN)
		warnx("monitor: %s: the world's file not sealed: none put "
		    "this job", tt_place_word(t));
	explicit_bzero(key, sizeof(key));
}

/*
 * h's record into r when it names a place with a header, no password
 * change under way: one the share's can be made beside.  0, or -1.
 */
static int
tt_session_place(const struct tt *t, const struct tt_home *h,
    struct keys_place_rec *r)
{
	int	dfd, rc;

	if ((dfd = tt_home_fd(h)) < 0)
		return (-1);
	rc = tt_record(t, h->dir, dfd, r);
	(void)close(dfd);
	return (rc == 0 && r->kind != 0 && !keys_place_hdr_none(r->hdr) &&
	    (r->flags & KEYS_PLACE_PENDING) == 0 ? 0 : -1);
}

/*
 * The place of an image with none of its own, the world's share
 * (decision 33) or a session's root (doc/design-points-later.md, D):
 * its copies in a directory of session src's (PLACE_SHARE_DIR,
 * PLACE_ROOT_DIR), src NULL none.  Its record made from src's: the same
 * place and account, its own manifest and names keys, the image's key
 * and label, and a header beside the session's under the same master
 * (keys_place_header_beside), so the place's password opens it and no
 * password is asked.  Kept while src's place is the one it names, or
 * while there is no src; made anew when src moved to another (its copies
 * at the old one left there, its anchor gone, so the first at the new
 * one is whole).  A password change re-wraps it with the rest.  0 the
 * image has a place, or -1.
 */
static int
tt_beside_place(struct tt *t, struct tt_home *sh, const struct tt_home *src,
    int sfd, struct keys_place_rec *r)
{
	struct keys_place	 p;
	uint8_t			 key[KEYS_HOME_KEY_LEN];
	uint8_t			 hdr[KEYS_PLACE_HDR_LEN];
	char			 addr[KEYS_PLACE_ADDR_MAX];
	uint32_t		 kind;
	int			 rc = -1, had;

	memset(&p, 0, sizeof(p));
	/* Its own, if any: what it names. */
	had = tt_record(t, sh->dir, sfd, r) == 0 && r->kind != 0;
	kind = had ? r->kind : 0;
	(void)strlcpy(addr, had ? r->addr : "", sizeof(addr));
	explicit_bzero(r, sizeof(*r));
	if (src == NULL) {
		rc = had ? 0 : -1;
		goto out;
	}
	if (tt_session_place(t, src, r) != 0)
		goto out;
	if (had && r->kind == kind && strcmp(r->addr, addr) == 0) {
		rc = 0;			/* the place it names still */
		goto out;
	}
	if (tt_home_key(t, sh, key, sizeof(key)) != 0 ||
	    keys_place_new(&p, key, sh->label) != 0)
		goto out;
	memcpy(p.master, r->place.master, sizeof(p.master));
	memcpy(hdr, r->hdr, sizeof(hdr));
	if (keys_place_header_beside(hdr, &p, r->hdr, sizeof(r->hdr)) !=
	    KEYS_PLACE_HDR_LEN)
		goto out;
	r->place = p;
	r->flags = 0;
	r->scrubbed = 0;
	explicit_bzero(r->old, sizeof(r->old));
	explicit_bzero(r->old_manifest, sizeof(r->old_manifest));
	explicit_bzero(r->old_names, sizeof(r->old_names));
	memset(&r->anchor, 0, sizeof(r->anchor));
	/* A copy at the new place is whole: no anchor of the old one. */
	if ((had && unlinkat(sfd, POINTS_ANCHOR, 0) != 0 && errno !=
	    ENOENT) || tt_record_put(t, sh->dir, sfd, r) != 0)
		goto out;
	tt_store_put(t);
	warnx("monitor: %s: its copies in session %s's place, beside its "
	    "own%s", tt_place_word(t), src->session, had ? " (moved there)" :
	    "");
	rc = 0;
out:
	explicit_bzero(key, sizeof(key));
	explicit_bzero(&p, sizeof(p));
	return (rc);
}

/*
 * The share's: beside the first by name of the sessions in its group
 * with a place (decision 33).  r is scratch.  0, or -1.
 */
static int
tt_share_place(struct tt *t, struct tt_home *sh, int sfd,
    struct keys_place_rec *r)
{
	struct tt_home	*h, *src = NULL;
	size_t		 i;

	for (i = 0; i < TT_HOMES; i++) {
		h = &t->homes[i];
		if (!h->active || h->share_gid == 0 || (src != NULL &&
		    strcmp(h->session, src->session) >= 0) ||
		    tt_session_place(t, h, r) != 0)
			continue;
		src = h;
	}
	return (tt_beside_place(t, sh, src, sfd, r));
}

/* A root's session's home: the slot TT_ROOT_SLOT(i) is past. */
static struct tt_home *
tt_root_home(struct tt *t, const struct tt_home *rt)
{
	return (&t->homes[rt - &t->homes[TT_ROOT_SLOT(0)]]);
}

/*
 * A container session's root's (doc/design-points-later.md, D): beside
 * its session's own place, in PLACE_ROOT_DIR.  r is scratch.  0, or -1.
 */
static int
tt_root_place(struct tt *t, struct tt_home *rt, int sfd,
    struct keys_place_rec *r)
{
	struct tt_home	*h = tt_root_home(t, rt);

	return (tt_beside_place(t, rt, h != NULL && h->active &&
	    tt_session_place(t, h, r) == 0 ? h : NULL, sfd, r));
}

/*
 * A root's turn: once its session's own job ended this boot, or its
 * points are off, or it has no home with a place.  Its place is that
 * one's, its copy after.
 */
static int
tt_root_turn(struct tt *t, const struct tt_home *rt)
{
	const struct tt_home	*h = tt_root_home(t, rt);

	return (!h->active || h->place.have_last || h->place.r.off);
}

/*
 * A copy of h waits for h's point of this hour while h is new: a home is
 * added when its session maps it and its point is taken once the session
 * mounts it, seconds later; a copy started between would copy the hour
 * before's point, a power cut's cut-short hour among them.  Past
 * MONITOR_POINT_WAIT_MS of the add, the copy goes on whatever there is
 * (a home never mounted has no point of the hour to wait for).
 */
#define MONITOR_POINT_WAIT_MS	60000
static int
tt_point_awaited(const struct tt *t, const struct tt_home *h)
{
	return (monitor_points_on(t, h) && !t->points_noreflink &&
	    h->pt_hour != tt_hour() &&
	    tt_now_ms(t) - h->added_ms < MONITOR_POINT_WAIT_MS);
}

/* The image in slot: its point of the hour running or awaited. */
static int
tt_point_held(const struct tt *t, int slot)
{
	const struct tt_home	*h = &t->homes[slot];

	return (h->active && ((t->point.pid != -1 && t->point.slot == slot) ||
	    tt_point_awaited(t, h)));
}

/*
 * Each session held at its start (tt_dev's gate) let go once its home's
 * point of the hour is taken or not owed, and the share's too when it is
 * in the share: nothing it writes is in the hour's point.  Past TT_GATE_MS
 * of its add it goes, said: half the compositor's wait for its handshake,
 * the rest a guest kernel's boot.
 */
#define TT_GATE_MS	(BUS_HANDSHAKE_TIMEOUT_S * 1000 / 2)
static void
tt_gate_tick(struct tt *t)
{
	struct tt_home	*h;
	size_t		 i;
	char		 go = 1;

	for (i = 0; i < TT_IMAGES; i++) {
		h = &t->homes[i];
		if (!h->active || h->gate <= 0)
			continue;
		if (tt_point_held(t, (int)i) || (h->share_gid != 0 &&
		    tt_point_held(t, TT_SHARE_SLOT))) {
			if (tt_now_ms(t) - h->added_ms < TT_GATE_MS)
				continue;
			warnx("monitor: points: %s: starts before its point "
			    "of the hour", h->session);
		}
		(void)send(h->gate, &go, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
		(void)close(h->gate);
		h->gate = 0;
	}
}

/*
 * The share's turn: a session in its group is here, every one of them
 * has had its record read this boot (or has its points off), and the one
 * whose place the share's is (the first by name with a place) has had a
 * job end this boot or has its points off.  Its place is that one's: at
 * a boot, and with a disk come late, that one goes first, and never
 * waits behind the share's copy for its own; another session's place,
 * a disk not here, holds nothing up.  The share, mapped before any
 * session, waits for them.
 */
static int
tt_share_turn(const struct tt *t)
{
	const struct tt_home	*h, *src = NULL;
	size_t			 i;
	int			 any = 0;

	for (i = 0; i < TT_HOMES; i++) {
		h = &t->homes[i];
		if (!h->active || h->share_gid == 0)
			continue;
		any = 1;
		if (!h->place.r.off && !h->place.looked)
			return (0);
		if (h->place.kind != 0 && (src == NULL ||
		    strcmp(h->session, src->session) < 0))
			src = h;
	}
	return (any && (src == NULL || src->place.have_last ||
	    src->place.r.off));
}

/* The share's reach: a session's in its group (its network's). */
static int
tt_share_reach(const struct tt *t)
{
	size_t	i;

	for (i = 0; i < TT_HOMES; i++)
		if (t->homes[i].active && t->homes[i].share_gid != 0 &&
		    t->homes[i].reach != 0)
			return (t->homes[i].reach);
	return (0);
}

/* A job of ms's on its place: monitor_place_start's comment above. */
static int
monitor_place_start(struct tt *t, struct tt_home *ms, int mode)
{
	struct place_job		 j;
	struct keys_place_rec		*rec;
	struct monitor_place_go		 bc;
	int				 sfd = -1, dfd = -1, rc = -1, net;

	memset(&j, 0, sizeof(j));
	j.point_fd = j.anchor_fd = j.keys_fd = -1;
	/* The record on the secrets' page: the copy child forks with it. */
	if ((rec = tt_record_scratch(t)) == NULL)
		return (-1);
	if ((sfd = tt_home_fd(ms)) < 0)
		return (-1);
	(void)strlcpy(t->place.dir, ms->dir, sizeof(t->place.dir));
	t->place.share = j.share = ms == &t->homes[TT_SHARE_SLOT];
	(void)strlcpy(t->place.root, ms->root ? ms->session : "",
	    sizeof(t->place.root));
	(void)strlcpy(j.leaf, j.share ? PLACE_SHARE_DIR : ms->root ?
	    PLACE_ROOT_DIR : "", sizeof(j.leaf));
	ms->place.looked = 1;
	if (j.share)
		ms->reach = tt_share_reach(t);
	if (ms->root)
		ms->reach = tt_root_home(t, ms)->reach;
	/*
	 * The share's and a root's: made from a session's, again when that
	 * one moves.
	 */
	if ((j.share && tt_share_place(t, ms, sfd, rec) != 0) ||
	    (ms->root && tt_root_place(t, ms, sfd, rec) != 0) ||
	    monitor_place_record(t, ms, sfd, rec) != 0)
		goto out;			/* none: no VM, ever */
	if ((rc = monitor_place_net(t, ms, rec->kind, &net)) != 0)
		goto out;
	rc = -1;
	if (mode == PLACE_JOB_COPY &&
	    (j.point_fd = monitor_place_point(t, sfd, rec, j.hour)) < 0)
		goto out;		/* nothing new to copy: no VM */
	if (rec->kind == KEYS_PLACE_USB &&
	    (dfd = monitor_place_disk(t, ms, mode)) < 0)
		goto out;		/* no disk to try: the round ends */
	if (net == TM_NET_SWITCH)
		t->place.disk = 0;	/* a network place has none */
	j.anchor_fd = openat_beneath(sfd, POINTS_ANCHOR, O_RDONLY, 0, 0);
	j.mode = mode;
	monitor_place_job(t, ms, rec, &j);
	bc.t = t;
	bc.h = ms;
	bc.sfd = sfd;
	bc.dfd = &dfd;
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
		(void)close(dfd);	/* not launched: none holds it */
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
	int				src[3];
	pid_t				pid;

	if ((pid = fork()) != 0)
		return (pid);
	src[0] = ch;
	src[1] = sfd;
	src[2] = pfd;
	if (tt_fds_place(src, 3) != 0)
		_exit(1);
	if (place_anchor_move(4, POINTS_ANCHOR, 5, &na) != 0)
		_exit(1);
	_exit(write_exact(3, &na, sizeof(na), NULL) == 0 ? 0 : 1);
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

/*
 * The job's result: said, merged into its home's record, and, while that
 * home is still its session's, F6's and its round on.
 */
static void
monitor_place_merge(struct tt *t, const struct place_out *o)
{
	struct keys_place_rec	r;
	struct tm_merged	m;
	struct tt_home		*h = tt_owner_home(t, &t->place.owner);
	int			sfd, have;

	if (h != NULL) {
		h->place.running = 0;
		h->place.last = *o;
		h->place.have_last = 1;
	}
	/* A scrub's why: "no copy to scrub" is not a scrub of one. */
	warnx("monitor: %s: %s%s%s%s%s", tt_place_word(t),
	    place_code_name(o->code),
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
		if (h != NULL)
			h->place.pending = (r.flags & KEYS_PLACE_PENDING) != 0;
		if (tt_record_put(t, t->place.dir, sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		tt_store_put(t);
	}
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	if (o->code == PLACE_DAMAGED || o->bad[0] != '\0')
		warnx("monitor: %s: a copy is damaged: the next copy whole",
		    tt_place_word(t));
	if (m.due && o->code == PLACE_COPIED)
		warnx("monitor: %s: a scrub is due", tt_place_word(t));
	if (h != NULL)
		tm_round_end(&h->place.r, t->place.mode, o, &m, t->place.disk,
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

/* The re-wrap's copy holds any world password: the two bounds agree. */
_Static_assert(KEYS_WORLD_PASS_MAX <= KEYS_PLACE_PASS_MAX,
    "a world's password does not fit the re-wrap's copy");

/*
 * The re-wrap child: the job's keys, home key, label and password, its
 * answer at 3, nothing else of the monitor's.  Its one exit wipes them,
 * and the password and the screen hash sh: its copies of the monitor's.
 * A locked host's (locked) locks its own memory.
 */
static pid_t
monitor_rewrap_fork(struct keys_place *p, char *pass, uint8_t *sh, int ch,
    int locked)
{
	struct monitor_rewrap_out	o;
	char				pw[KEYS_PLACE_PASS_MAX + 1];
	pid_t				pid;
	int				rc = 1;

	/*
	 * The password on this stack, which the child has: pass may be on a
	 * secret's page (byol's ttd: WIPEONFORK), which it has zeroed.
	 */
	if (strlcpy(pw, pass, sizeof(pw)) >= sizeof(pw)) {
		explicit_bzero(pw, sizeof(pw));
		return (-1);			/* never a password cut short */
	}
	if ((pid = fork()) != 0) {
		explicit_bzero(pw, sizeof(pw));
		return (pid);
	}
	/* A fork holds no lock: a locked host's child locks its own. */
	if (locked)
		(void)mlockall(MCL_CURRENT | MCL_FUTURE);
	memset(&o, 0, sizeof(o));
	/* D19 overturned: the old password's manifests revoked. */
	if (tt_fds_place(&ch, 1) == 0 && keys_place_rotate(p) == 0 &&
	    keys_place_header(p, pw, o.hdr, sizeof(o.hdr)) == sizeof(o.hdr)) {
		memcpy(o.master, p->master, sizeof(o.master));
		memcpy(o.manifest, p->manifest, sizeof(o.manifest));
		memcpy(o.names, p->names, sizeof(o.names));
		o.gen = p->gen;
		rc = write_exact(PLACE_FD_CH, &o, sizeof(o), NULL) == 0 ? 0 : 1;
	}
	explicit_bzero(p, sizeof(*p));
	explicit_bzero(pass, strlen(pass));	/* its copy of the caller's */
	explicit_bzero(pw, sizeof(pw));
	explicit_bzero(sh, KEYS_SCREEN_HASH_LEN);
	explicit_bzero(&o, sizeof(o));
	_exit(rc);
}

/*
 * An unlock granted with pass, sh its screen hash: when ms's place's
 * header was wrapped under another password (the record's screen hash
 * not sh), or the record keeps none (made before it did: keys.h), its
 * re-wrap child in w.  One a home at a time; the next unlock tries again.
 */
static void
monitor_rewrap_home(struct tt *t, struct tt_home *ms, struct tt_rewrap *w,
    uint8_t *sh, char *pass)
{
	struct keys_place_rec	*r;
	struct keys_place	 p;
	int			 sfd, cv[2] = { -1, -1 };
	pid_t			 pid;

	/* The record on the secrets' page: the child, its p alone. */
	if (w->pid != -1 || (r = tt_record_scratch(t)) == NULL ||
	    (sfd = tt_home_fd(ms)) < 0)
		return;
	memset(&p, 0, sizeof(p));
	if (tt_record(t, ms->dir, sfd, r) != 0 ||
	    (timingsafe_bcmp(r->screen, sh, KEYS_SCREEN_HASH_LEN) == 0 &&
	    !keys_place_hdr_none(r->hdr)))
		goto out;		/* none, or kept under this one */
	p = r->place;
	(void)strlcpy(p.label, ms->label, sizeof(p.label));
	if (tt_home_key(t, ms, p.home, sizeof(p.home)) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0)
		goto out;
	if ((pid = monitor_rewrap_fork(&p, pass, sh, cv[1], t->host.locked)) < 0) {
		warn("monitor: place: the re-wrap's fork");
		goto out;
	}
	warnx("monitor: place: %s: the header re-wrapped",
	    keys_place_hdr_none(r->hdr) ? "the record keeps no header" :
	    "a new password");
	tt_owner_set(t, &w->owner, ms);
	w->pid = pid;
	w->ch = cv[0];
	w->done = 0;
	w->from = r->place.gen;
	w->dfd = sfd;		/* its finish's, its home's */
	(void)strlcpy(w->dir, ms->dir, sizeof(w->dir));
	sfd = -1;
	cv[0] = -1;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(r, sizeof(*r));
	if (sfd >= 0)
		(void)close(sfd);
}

/* An unlock granted with pass: each home's re-wrap, when its is due. */
static void
monitor_place_rewrap(struct tt *t, char *pass)
{
	uint8_t	sh[KEYS_SCREEN_HASH_LEN];
	size_t	i;

	if (tt_screen_hash(t, sh, sizeof(sh)) != 0)
		return;
	for (i = 0; i < TT_IMAGES; i++)
		if (t->homes[i].active)
			monitor_rewrap_home(t, &t->homes[i], &t->rewrap[i], sh,
			    pass);
	explicit_bzero(sh, sizeof(sh));
}

/*
 * w's re-wrap child reaped: its home's record, if its generation is
 * still the one rekeyed, pending: the old master kept (the place's
 * headers' until the next job writes the new ones), the new master,
 * generation and header, the boot's screen hash.
 */
static void
monitor_rewrap_finish(struct tt *t, struct tt_rewrap *w)
{
	struct monitor_rewrap_out	o;
	struct keys_place_rec		r;
	struct keys_place		np;
	struct tt_home			*h;
	ssize_t				got;
	int				sfd;

	got = read(w->ch, &o, sizeof(o));
	(void)close(w->ch);
	w->ch = -1;
	w->pid = -1;
	sfd = w->dfd;
	w->dfd = -1;
	if (got != (ssize_t)sizeof(o)) {
		warnx("monitor: place: the re-wrap child died");
		explicit_bzero(&o, sizeof(o));
		(void)close(sfd);
		return;
	}
	if (tt_record(t, w->dir, sfd, &r) == 0 &&
	    r.place.gen == w->from && o.gen == r.place.gen + 1 &&
	    tt_screen_hash(t, r.screen, sizeof(r.screen)) == 0) {
		np = r.place;
		memcpy(np.master, o.master, sizeof(np.master));
		memcpy(np.manifest, o.manifest, sizeof(np.manifest));
		memcpy(np.names, o.names, sizeof(np.names));
		np.gen = o.gen;
		tm_rec_rotate(&r, &np, o.hdr);
		explicit_bzero(&np, sizeof(np));
		if (tt_record_put(t, w->dir, sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		else if ((h = tt_owner_home(t, &w->owner)) != NULL) {
			h->place.pending = 1;
			tm_round_poke(&h->place.r);	/* the headers */
		}
		tt_store_put(t);
	}
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&o, sizeof(o));
	(void)close(sfd);
}

/*
 * No job on a place starts now: the box going down, the store not at its
 * one time, a point, a job's VM or a mount running, or the host's own
 * asking (on_demand).  Each ends at an event the host wakes on.
 */
static int
tt_place_waits(const struct tt *t)
{
	return (tt_quitting(t) || !tt_store_timed(t) || t->point.pid != -1 ||
	    t->place.vmm != -1 || t->opener.pid != -1 || t->host.on_demand);
}

/*
 * Image i's turn at its place: the share's once its sessions' are done
 * (tt_share_turn), a root's after its session's (tt_root_turn), and a
 * copy not before the hour's point (a scrub does not wait).
 */
static int
tt_place_turn(struct tt *t, size_t i, const struct tt_home *h)
{
	return (h->active && (i != TT_SHARE_SLOT || tt_share_turn(t)) &&
	    (!h->root || tt_root_turn(t, h)) &&
	    (h->place.r.scrub_due || !tt_point_awaited(t, h)));
}

/*
 * Each pass: a re-wrap reaped, finished; a job's end merged once both
 * are reaped; else the homes in turn, from the one after the last that
 * ran, the first poked or with a scrub due its next job.  Never during a
 * point: the point's child holds the store's device suspended.
 */
static void
monitor_place_tick(struct tt *t)
{
	struct tt_home	*h;
	size_t		 i, k;
	int		 mode, r;

	for (i = 0; i < TT_IMAGES; i++)
		if (t->rewrap[i].pid != -1 && t->rewrap[i].done)
			monitor_rewrap_finish(t, &t->rewrap[i]);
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
	if (tt_place_waits(t))
		return;
	/*
	 * The sessions' in turn, then the share's, only when none of theirs
	 * is due: its place is one of theirs, and its copy waits on theirs.
	 */
	for (k = 0; k < TT_IMAGES; k++) {
		/* The sessions', the share's, then the roots' (TT_ROOT_SLOT). */
		i = k < TT_HOMES ? (t->place_next + k) % TT_HOMES : k;
		h = &t->homes[i];
		/* Its turn first: the round's next takes a poke. */
		if (!tt_place_turn(t, i, h))
			continue;
		/* Points off: no copy, but a header the place still needs. */
		h->place.r.off = !monitor_points_on(t, h) && !h->place.pending;
		if ((mode = tm_round_next(&h->place.r, tt_now_ms(t))) < 0)
			continue;
		if (i < TT_HOMES)
			t->place_next = i + 1;
		if ((r = monitor_place_start(t, h, mode)) == 1 || r == 2)
			tm_round_wait(&h->place.r, mode, tt_now_ms(t), r == 1 ?
			    MONITOR_PLACE_WAIT_MS : MONITOR_PLACE_RETRY_MS);
		else if (r != 0)
			tm_round_over(&h->place.r, mode);
		return;
	}
}

/* Every home's round poked: a disk came, or the place's medium changed. */
static void
monitor_place_poke(struct tt *t)
{
	size_t	i;

	for (i = 0; i < TT_IMAGES; i++)
		if (t->homes[i].active)
			tm_round_poke(&t->homes[i].place.r);
}

/*
 * A block device's uevent: a USB whole disk's add starts a round (a job
 * runs only with something new, tm_copy_new); a place's disk's remove
 * marks it pulled (its name no more said), and the running job's is
 * said and the job killed (the place unclean: its flag stays); its
 * medium changed, its job killed and the round anew.
 */
static void
monitor_place_uevent(struct tt *t, const char *buf, size_t n)
{
	size_t	i;

	/*
	 * A place's disk pulled: its device's number may be another disk's
	 * next, so F11's Backup line names none until a job finds it again.
	 */
	for (i = 0; i < TT_IMAGES; i++)
		tm_round_pulled(&t->homes[i].place.r, buf, n);
	switch (tm_uevent(buf, n, t->place.disk)) {
	case TM_UE_USB_ADD:
		monitor_place_poke(t);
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
		monitor_place_poke(t);	/* found anew */
		break;
	}
}

/*
 * h's place, for F6 and F11: running, or the last job's end; a header
 * pending; a record's place no job reached, its newest copy; its address
 * and, a disk's, where it was last found while it is there.
 */
static void
monitor_place_status(const struct tt_home *h, struct helper_disk_place *p)
{
	const struct tt_home_place	*pl = &h->place;

	if (pl->pending)
		p->flags |= HELPER_PLACE_F_OLDHDR;
	if (pl->r.nlate >= TM_PLACE_LATE_ALERT)
		p->flags |= HELPER_PLACE_F_LATE;
	if (pl->nonet)
		p->flags |= HELPER_PLACE_F_NONET;
	p->kind = pl->kind;
	(void)strlcpy(p->addr, pl->addr, sizeof(p->addr));
	if (pl->kind == KEYS_PLACE_USB && pl->r.found != 0 && !pl->r.pulled)
		(void)sys_block_name(major(pl->r.found), minor(pl->r.found),
		    p->dev, sizeof(p->dev));
	if (pl->running) {
		p->state = HELPER_PLACE_RUNNING;
		memcpy(p->last, pl->have_last ? pl->last.last : pl->newest,
		    sizeof(p->last));
	}
	else if (!pl->have_last && pl->kind != 0) {
		p->state = HELPER_PLACE_ABSENT;
		memcpy(p->last, pl->newest, sizeof(p->last));
	} else if (pl->have_last) {
		p->state = HELPER_PLACE_DONE;
		p->code = (uint32_t)pl->last.code;
		p->free = pl->last.free;
		p->flags |= pl->last.noreflink ? HELPER_PLACE_F_NOREFLINK : 0;
		memcpy(p->last, pl->last.last, sizeof(p->last));
	}
	p->last[sizeof(p->last) - 1] = '\0';
}

/*
 * session's place, for F6, its home's (a VM's disk's) or with root its
 * root's; none when that is not mapped.
 */
void
tt_place_status(struct tt *t, const char *session, int root,
    struct helper_disk_place *p)
{
	const struct tt_home	*h;

	memset(p, 0, sizeof(*p));
	if (t == NULL || (h = tt_home_find(t, session)) == NULL)
		return;
	if (root)
		h = &t->homes[TT_ROOT_SLOT(h - t->homes)];
	if (h->active)
		monitor_place_status(h, p);
}

/*
 * The store's directory of session's image: its home's (a VM's disk's)
 * by its name, or a container's root, labelled root, as "root:<label>".
 * 0, or -1.
 */
static int
tt_image_dir(const struct tt *t, const char *session, const char *root,
    char *dir)
{
	char	rn[sizeof("root:") + SESSION_PATH_MAX];

	if (root == NULL)
		return (t->host.dir(t->host.arg, session, dir));
	if (snprintf(rn, sizeof(rn), "root:%s", root) >= (int)sizeof(rn))
		return (-1);
	return (t->host.dir(t->host.arg, rn, dir));
}

int
tt_share_status(struct tt *t, struct helper_disk_place *p)
{
	struct tt_home	*sh;

	memset(p, 0, sizeof(*p));
	if (t == NULL || (sh = tt_share(t)) == NULL)
		return (0);
	monitor_place_status(sh, p);
	return (1);
}

/* dir's record as tt_place_stopped read it forgotten: it may move. */
static void
tt_seen_drop(struct tt *t, const char *dir)
{
	size_t	i;

	for (i = 0; i < TT_SEEN; i++)
		if (strcmp(t->seen[i].dir, dir) == 0)
			t->seen[i].dir[0] = '\0';
}

void
tt_place_stopped(struct tt *t, const char *session, const char *root,
    struct helper_disk_place *p)
{
	struct keys_place_rec	 r;
	struct tt_seen		*s;
	char			 dir[TT_DIR_MAX + 1];
	size_t			 i;
	int			 dfd, rc = 1;

	memset(p, 0, sizeof(*p));
	if (t == NULL || !tt_keys_ready(t) || tt_image_dir(t, session, root,
	    dir) != 0)
		return;
	for (i = 0; i < TT_SEEN; i++)
		if (strcmp(t->seen[i].dir, dir) == 0)
			break;
	if (i == TT_SEEN) {
		/* Read once, kept: a free slot, else one in turn. */
		for (i = 0; i < TT_SEEN && t->seen[i].dir[0] != '\0'; i++)
			;
		if (i == TT_SEEN) {
			i = t->seen_next;
			t->seen_next = (t->seen_next + 1) % TT_SEEN;
		}
		s = &t->seen[i];
		memset(s, 0, sizeof(*s));
		(void)strlcpy(s->dir, dir, sizeof(s->dir));
		if ((dfd = tt_dir_open(t, dir, 0)) >= 0) {
			if ((rc = tt_record(t, dir, dfd, &r)) == 0)
				tt_rec_place(&r, &s->place);
			explicit_bzero(&r, sizeof(r));
			(void)close(dfd);
		} else if (errno != ENOENT) {
			rc = -1;
		}
		if ((s->bad = rc < 0))
			warnx("monitor: place: a stopped session's record "
			    "does not open");
	}
	s = &t->seen[i];
	if (s->bad) {
		p->state = HELPER_PLACE_DONE;
		p->code = PLACE_FAILED;
		return;
	}
	p->kind = s->place.kind;
	p->state = s->place.kind != 0 ? HELPER_PLACE_ABSENT :
	    HELPER_PLACE_NONE;
	p->flags = s->place.pending ? HELPER_PLACE_F_OLDHDR : 0;
	memcpy(p->last, s->place.newest, sizeof(p->last));
	(void)strlcpy(p->addr, s->place.addr, sizeof(p->addr));
}

/* The USB disks the box admitted, h's place's disk first. */
static void
monitor_tm_disks(const struct tt_home *h, struct helper_tm_status *out)
{
	struct monitor_place_disk	d[MONITOR_PLACE_DISKS];
	char				p[64], b[32];
	size_t				n, i;
	ssize_t				k;
	int				fd;

	_Static_assert(MONITOR_PLACE_DISKS == HELPER_TM_DISKS,
	    "F11's disks are the place's candidates");
	n = monitor_place_disks(h, d, MONITOR_PLACE_DISKS);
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
 * TM_STATUS (doc/design-timemachine.md, "F11"), session's: its switch,
 * the store's room, its home's size, the store's hourly free readings,
 * its last point's end, its place, the keep set's week and its points as
 * last found.  No home: home 0, nothing else.
 */
static int	tt_open_at(const struct tt_home *, int share, time_t hour);

void
tt_status(struct tt *t, const char *session, int share,
    struct helper_tm_status *o)
{
	time_t				 wk[7 * 24];
	int				 keep[7 * 24];
	char				 qn[POINTS_HOUR_LEN + 1];
	struct tt_home			*ms, *h;
	struct statvfs			 sv;
	struct stat			 st;
	time_t				 now = time(NULL);
	long				 i;

	memset(o, 0, sizeof(*o));
	if (t != NULL && (h = tt_home_find(t, session)) != NULL &&
	    (ms = tt_image(t, h, share)) != NULL) {
		o->home = 1;
		o->share_there = tt_image(t, h, 1) != NULL;
		o->vm = ms->vm;
		/* A VM's newest point: its quiesce's mark, F11's to say. */
		if (ms->vm && ms->tm.npoints > 0 && points_hour(
		    ms->tm.hours[0], qn) == 0)
			o->newest_qz = (uint32_t)points_qz_mark(ms->dfd, qn);
		o->on = (uint32_t)monitor_points_on(t, ms);
		o->src = ms->tm.tm & KEYS_PLACE_TM_SET ?
		    HELPER_TM_SRC_F11 : HELPER_TM_SRC_CONF;
		if (fstatvfs(ms->dfd, &sv) == 0) {
			o->store_size = (uint64_t)sv.f_blocks * sv.f_frsize;
			o->store_free = (uint64_t)sv.f_bavail * sv.f_frsize;
			o->room = (uint32_t)points_room(sv.f_bavail,
			    sv.f_blocks);
		}
		if (fstat(ms->dc.img_fd, &st) == 0)
			o->home_bytes = (uint64_t)st.st_blocks * 512;
		o->nfree = t->frees.nfree;
		memcpy(o->frees, t->frees.frees, sizeof(o->frees));
		o->last = ms->tm.last;
		monitor_place_status(ms, &o->place);
		/* The worst case's K: a point an hour for a week, kept. */
		for (i = 0; i < 7 * 24; i++)
			wk[i] = now - now % 3600 - (time_t)i * 3600;
		o->keep_week = (uint32_t)points_keep(wk, 7 * 24, now, keep);
		/* Each point: its bytes, and whether the session mounted it. */
		for (i = 0; i < ms->tm.npoints; i++) {
			o->hours[i] = (int64_t)ms->tm.hours[i];
			o->bytes[i] = ms->tm.bytes[i];
			o->mounted[i] = tt_open_at(h, share,
			    ms->tm.hours[i]) >= 0;
		}
		o->npoints = ms->tm.npoints > 0 ?
		    (uint32_t)ms->tm.npoints : 0;
		o->make = ms->tm.make;
		o->now = ms->tm.now;
		o->now_mode = ms->tm.now_mode;
		o->now_code = ms->tm.now_code;
		o->now_count = ms->tm.now_count;
		o->now_time = (int64_t)ms->tm.now_time;
		o->anchor_bytes = ms->tm.anchor_bytes;
		memcpy(o->make_why, ms->tm.make_why,
		    sizeof(o->make_why));
		/* No place: the disks F11 offers. */
		if (ms->place.kind == 0 && !share)
			monitor_tm_disks(ms, o);
		/* The last mount's or unmount's end; this image's look. */
		o->open = h->open_state;
		(void)strlcpy(o->open_why, h->open_why, sizeof(o->open_why));
		if (h->look.share == share) {
			o->look = h->look.state;
			o->look_done = h->look.m.done;
			o->look_of = h->look.m.of;
			(void)strlcpy(o->look_why, h->look.why,
			    sizeof(o->look_why));
			o->nversions = h->look.m.n;
			memcpy(o->versions, h->look.m.v, h->look.m.n *
			    sizeof(o->versions[0]));
		}
	}
}

/* A mapping known by its name and node alone, for dmcrypt_close. */
static void
tt_dc_named(struct dmcrypt *dc, const char *name, const char *node)
{
	memset(dc, 0, sizeof(*dc));
	dc->img_fd = dc->loop_fd = dc->loop_nr = -1;
	(void)strlcpy(dc->name, name, sizeof(dc->name));
	(void)strlcpy(dc->node, node, sizeof(dc->node));
}

/* h's mounted point of hour, of the kind: its index, or -1. */
static int
tt_open_at(const struct tt_home *h, int share, time_t hour)
{
	int	i;

	for (i = 0; i < h->nopen; i++)
		if (h->open[i].hour == hour && h->open[i].share == share)
			return (i);
	return (-1);
}

/* h's point of the kind mounted last: its index, or -1 none. */
static int
tt_open_latest(const struct tt_home *h, int share)
{
	int	i;

	for (i = h->nopen - 1; i >= 0; i--)
		if (h->open[i].share == share)
			return (i);
	return (-1);
}

/*
 * 1: img's point of hour is mounted in a session, so it is kept: a
 * home's in its own session, the share's in any of the world's.
 */
static int
tt_point_mounted(struct tt *t, const struct tt_home *img, time_t hour)
{
	size_t	i;

	if (img != tt_share(t))
		return (tt_open_at(img, 0, hour) >= 0);
	for (i = 0; i < TT_HOMES; i++)
		if (t->homes[i].active &&
		    tt_open_at(&t->homes[i], 1, hour) >= 0)
			return (1);
	return (0);
}

/* tm_thin_held's question, of img's points: a session mounted it. */
struct tt_held {
	struct tt		*t;
	const struct tt_home	*img;
};

static int
tt_held(void *arg, time_t hour)
{
	const struct tt_held	*hd = arg;

	return (tt_point_mounted(hd->t, hd->img, hour));
}

/* j's thinning less img's points a session has mounted: kept till u. */
static void
tt_thin_mounted(struct tt *t, const struct tt_home *img,
    struct points_job *j)
{
	struct tt_held	hd = { t, img };

	tm_thin_held(j, tt_held, &hd);
}

/*
 * Room in h->open for one more mount, kept for its end: a home added
 * again meanwhile has none (tt_open_drop freed it), so the end knows
 * the mount is not this home's.  0, or -1.
 */
static int
tt_open_room(struct tt_home *h)
{
	struct tt_opened	*o;
	int			 n;

	if (h->nopen < h->nalloc)
		return (0);
	n = h->nalloc > 0 ? h->nalloc * 2 : 8;
	if ((o = reallocarray(h->open, (size_t)n, sizeof(*o))) == NULL)
		return (-1);
	h->open = o;
	h->nalloc = n;
	return (0);
}

/* Hour's point of the kind, as named beneath /points: 0, or -1. */
static int
tt_open_name(int share, time_t hour, char *out, size_t len)
{
	char	h[POINTS_HOUR_LEN + 1];

	if (points_hour(hour, h) != 0 || snprintf(out, len, "%s%s", share ?
	    "share/" : "", h) >= (int)len)
		return (-1);
	return (0);
}

/* h's mounted point i's mapping removed, deferred; out of the list. */
static void
tt_open_drop_one(struct tt_home *h, int i)
{
	if (i < 0 || i >= h->nopen)
		return;
	(void)dmcrypt_close(&h->open[i].dc);
	memmove(&h->open[i], &h->open[i + 1], (size_t)(h->nopen - i - 1) *
	    sizeof(h->open[0]));
	h->nopen--;
}

/* Every mounted point of h's dropped, the list freed. */
static void
tt_open_drop(struct tt_home *h)
{
	while (h->nopen > 0)
		tt_open_drop_one(h, h->nopen - 1);
	free(h->open);
	h->open = NULL;
	h->nalloc = 0;
}

/* 1: name is a home's mounted point, kept. */
static int
tt_open_held(const char *name, void *arg)
{
	struct tt	*t = arg;
	size_t		 i;
	int		 k;

	for (i = 0; i < TT_IMAGES; i++)
		for (k = 0; k < t->homes[i].nopen; k++)
			if (strcmp(t->homes[i].open[k].dc.name, name) == 0)
				return (1);
	return (0);
}

/*
 * The opener's end: a point mapping no home holds open removed.  A
 * child killed, or dead, between its map and its answer named none, a
 * look's never names its own: no other child maps one.
 */
static void
tt_open_reap(struct tt *t)
{
	(void)dmcrypt_reap(DMCRYPT_POINT_PREFIX, tt_open_held, t);
}

/* The point on node mounted detached: read-only, nosuid, nodev.  -1. */
static int
tt_open_mount(const char *node)
{
	int	fsfd, mfd = -1;

	if ((fsfd = fsopen("xfs", FSOPEN_CLOEXEC)) == -1)
		return (-1);
	/* Its log replayed in the clone's blocks, never the point's. */
	if (fsconfig(fsfd, FSCONFIG_SET_STRING, "source", node, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_FLAG, "ro", NULL, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_FLAG, "nouuid", NULL, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == 0)
		mfd = fsmount(fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_RDONLY |
		    MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV);
	(void)close(fsfd);
	return (mfd);
}

/* The session's /points writable (rw 1) or read-only again.  0, or -1. */
static int
tt_points_rw(int rw)
{
	struct mount_attr	attr;

	memset(&attr, 0, sizeof(attr));
	if (rw)
		attr.attr_clr = MOUNT_ATTR_RDONLY;
	else
		attr.attr_set = MOUNT_ATTR_RDONLY;
	return (mount_setattr(AT_FDCWD, SESSION_POINTS_ROOT, 0, &attr,
	    sizeof(attr)));
}

static int	tt_open_place(const struct tt *, int, int, const char *,
		    const char *, const char *, const char **);

int
tt_point_evict(struct tt *t, const char *session, time_t hour)
{
	struct tt_home	*h;
	const char	*step;
	char		 name[POINTS_HOUR_LEN + 1];
	pid_t		 pid;
	int		 nsfd, st;

	if (t == NULL || (h = tt_home_find(t, session)) == NULL ||
	    points_hour(hour, name) != 0 ||
	    (nsfd = t->host.session_ns(t->host.arg, h->session)) < 0)
		return (-1);
	/* The namespace at 3, nothing else of the host's. */
	if ((pid = fork()) == 0)
		_exit(tt_fds_place(&nsfd, 1) == 0 && tt_open_place(t, 3, -1,
		    SESSION_POINTS_ROOT, "", name, &step) == 0 ? 0 : 1);
	(void)close(nsfd);
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * h's session's /points read-only again, in its namespace (a child: the
 * monitor never enters one), after a mount child died in its write.
 * 0, or -1.
 */
static int
tt_points_ro_in(const struct tt *t, const struct tt_home *h)
{
	pid_t	pid;
	int	nsfd, st;

	if ((nsfd = t->host.session_ns(t->host.arg, h->session)) < 0)
		return (-1);
	/* The namespace at 3, nothing else of the monitor's. */
	if ((pid = fork()) == 0)
		_exit(tt_fds_place(&nsfd, 1) == 0 && setns(3, CLONE_NEWNS) ==
		    0 && tt_points_rw(0) == 0 ? 0 : 1);
	(void)close(nsfd);
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * Into the session's mount namespace nsfd, its /points writable for
 * the while: mfd (-1: none) moved onto base/name, made; or evict ("":
 * none), beneath /points, unmounted (detached: a shell in it keeps it
 * until it leaves) and its directory gone.  0, or -1.
 */
static int
tt_open_place(const struct tt *t, int nsfd, int mfd, const char *base,
    const char *name, const char *evict, const char **step)
{
	char	p[sizeof(TT_POINTS_SHARE) + POINTS_HOUR_LEN + 2];
	int	rc = -1, e;

	*step = "namespace";
	if (setns(nsfd, CLONE_NEWNS) != 0 || chdir("/") != 0)
		return (-1);
	*step = SESSION_POINTS_ROOT " made writable";
	if (tt_points_rw(1) != 0)
		return (-1);
	if (t->host.open_step != NULL)
		t->host.open_step(t->host.arg, *step);
	*step = "the share's directory";
	if (strcmp(base, SESSION_POINTS_ROOT) != 0 && mkdir(base, 0755) != 0 &&
	    errno != EEXIST)
		goto out;
	*step = "point's directory";
	if (evict[0] != '\0') {
		(void)snprintf(p, sizeof(p), "%s/%s", SESSION_POINTS_ROOT,
		    evict);
		(void)umount2(p, MNT_DETACH | UMOUNT_NOFOLLOW);
		(void)rmdir(p);
	}
	if (mfd >= 0) {
		(void)snprintf(p, sizeof(p), "%s/%s", base, name);
		if (mkdir(p, 0755) != 0 && errno != EEXIST)
			goto out;
		if (move_mount(mfd, "", AT_FDCWD, p,
		    MOVE_MOUNT_F_EMPTY_PATH) != 0) {
			e = errno;
			(void)rmdir(p);
			errno = e;
			goto out;
		}
	}
	rc = 0;
out:
	(void)tt_points_rw(0);
	return (rc);
}

#define OPEN_FD_CH	3
#define OPEN_FD_DIR	4
#define OPEN_FD_NS	5
/*
 * The mount child: its answer at 3, its home's directory at 4, the
 * session's namespace at 5, nothing else of the monitor's.  name's
 * clone (points_clone) mapped under key at node, mounted, placed in the
 * session at base/name (tt_open_place); a mapping made is named in the
 * answer, done or not, so the monitor removes one that went no further.
 * name "": no point mapped, evict unmounted alone (an unmount).
 */
static pid_t
monitor_open_fork(const struct tt *t, int ch, int dfd, int nsfd,
    const char *base, const char *name, const char *evict, uint8_t *key,
    const char *node)
{
	struct tt_open_out	o;
	struct dmcrypt		dc;
	const char		*step = "";
	int			src[3] = { ch, dfd, nsfd }, fd, mfd;
	pid_t			pid;

	if ((pid = fork()) != 0)
		return (pid);
	if (tt_fds_place(src, 3) != 0) {
		explicit_bzero(key, KEYS_HOME_KEY_LEN);
		_exit(1);
	}
	memset(&o, 0, sizeof(o));
	o.code = 1;
	if (name[0] == '\0') {
		if (tt_open_place(t, OPEN_FD_NS, -1, base, "", evict,
		    &step) == 0)
			o.code = 0;
		else
			(void)snprintf(o.why, sizeof(o.why), "the session's "
			    "%s: %s", step, strerror(errno));
	} else if ((fd = points_clone(OPEN_FD_DIR, name)) < 0)
		(void)strlcpy(o.why, errno == ENOENT ? "that point is not "
		    "there any more" : "the point does not clone",
		    sizeof(o.why));
	else if (dmcrypt_open(fd, key, KEYS_HOME_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, DMCRYPT_POINT_PREFIX, &dc) != 0)
		(void)strlcpy(o.why, "the point does not map", sizeof(o.why));
	else {
		(void)strlcpy(o.name, dc.name, sizeof(o.name));
		(void)strlcpy(o.node, dc.node, sizeof(o.node));
		if ((mfd = tt_open_mount(dc.node)) < 0)
			(void)strlcpy(o.why, "the point does not mount",
			    sizeof(o.why));
		else if (tt_open_place(t, OPEN_FD_NS, mfd, base, name, "",
		    &step) != 0)
			(void)snprintf(o.why, sizeof(o.why), "the session's "
			    "%s: %s", step, strerror(errno));
		else
			o.code = 0;
	}
	explicit_bzero(key, KEYS_HOME_KEY_LEN);
	(void)write_exact(OPEN_FD_CH, &o, sizeof(o), NULL);
	_exit(0);
}

/*
 * The helper child pid, started for h on the socketpair cv, as the
 * monitor's one opener: its end ms from now, its mode and hour.  cv's
 * near end is the opener's from here.
 */
static void
tt_op_started(struct tt *t, struct tt_home *h, pid_t pid, int cv[2],
    uint64_t ms, uint32_t mode, time_t hour)
{
	struct tt_opener	*op = &t->opener;

	tt_owner_set(t, &op->owner, h);
	op->pid = pid;
	op->ch = cv[0];
	cv[0] = -1;
	op->reaped = op->killed = 0;
	op->by_ms = tt_now_ms(t) + ms;
	op->mode = mode;
	op->hour = hour;
}

/*
 * F11's m, h's point of hour mounted in its session, or its u, that one
 * unmounted (mode HELPER_TM_CLOSE): checked, then its child started with
 * the home key (wiped here after the fork), h's directory and the
 * session's mount namespace.  A mount keeps its place in h->open first,
 * so its end always has one.  NULL it runs, or why not.
 */
static const char *
monitor_open_start(struct tt *t, struct tt_home *h, struct tt_home *img,
    uint32_t mode, time_t hour)
{
	uint8_t			 key[KEYS_HOME_KEY_LEN];
	char			 name[POINTS_HOUR_LEN + 1], node[sizeof(h->dc.node)];
	char			 evict[POINTS_HOUR_LEN + 8];
	const char		*why = NULL;
	int			 dfd = -1, nsfd = -1, cv[2] = { -1, -1 };
	int			 share = img != h;
	pid_t			 pid;

	memset(key, 0, sizeof(key));
	name[0] = evict[0] = '\0';
	if (mode == HELPER_TM_CLOSE) {
		if (tt_open_at(h, share, hour) < 0)
			return ("that point is not mounted");
		if (tt_open_name(share, hour, evict, sizeof(evict)) != 0)
			return ("a point's hour makes no name");
	} else if (points_hour(hour, name) != 0 ||
	    faccessat(img->dfd, name, F_OK, AT_SYMLINK_NOFOLLOW) != 0)
		return ("that point is not there any more");
	else if (tt_open_at(h, share, hour) >= 0)
		return ("that point is mounted already");
	else if (tt_open_room(h) != 0)
		return ("no memory for one more mount");
	/* The share's point, mounted in two sessions: a node for each. */
	if (name[0] != '\0' && snprintf(node, sizeof(node), "%s.%s%s%s",
	    img->dc.node, share ? h->session : "", share ? "." : "", name) >=
	    (int)sizeof(node))
		return ("the point's node does not fit");
	if ((nsfd = t->host.session_ns(t->host.arg, h->session)) < 0)
		return ("the session's namespace does not open");
	if (name[0] != '\0' && tt_home_key(t, img, key, sizeof(key)) != 0)
		why = "the home's key is not held";
	else if ((dfd = tt_home_fd(img)) < 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0 ||
	    (pid = monitor_open_fork(t, cv[1], dfd, nsfd,
	    TT_POINTS_BASE(share), name, evict, key, node)) < 0)
		why = "no child for it";
	explicit_bzero(key, sizeof(key));
	if (why == NULL) {
		tt_op_started(t, h, pid, cv, MONITOR_OPEN_MS, mode, hour);
		t->opener.share = share;
		h->open_state = HELPER_TM_OPEN_RUNNING;
		h->open_why[0] = '\0';
	}
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	if (dfd >= 0)
		(void)close(dfd);
	(void)close(nsfd);
	return (why);
}

/*
 * The mount child reaped: its answer taken.  A mapping it made goes when
 * the mount failed or its home went meanwhile; done, an unmount's point
 * is dropped, a mount's kept in the place its start kept.  Said, no hour
 * named, and the home's words for TM_STATUS.
 */
static void
monitor_open_finish(struct tt *t)
{
	struct tt_opener	*op = &t->opener;
	struct tt_open_out	 o;
	struct tt_home		*h = tt_owner_home(t, &op->owner);
	struct tt_opened	*m;
	struct dmcrypt		 dc;
	char			 name[POINTS_HOUR_LEN + 8];

	if (read(op->ch, &o, sizeof(o)) != (ssize_t)sizeof(o)) {
		memset(&o, 0, sizeof(o));
		o.code = 1;
		(void)strlcpy(o.why, op->killed ? "it took too long: killed" :
		    "the mount child died", sizeof(o.why));
		/* It may have died with the session's /points writable. */
		if (h != NULL && tt_points_ro_in(t, h) != 0)
			warnx("monitor: points: the session's %s not made "
			    "read-only again", SESSION_POINTS_ROOT);
	}
	(void)close(op->ch);
	op->ch = -1;
	op->pid = -1;
	o.name[sizeof(o.name) - 1] = o.node[sizeof(o.node) - 1] = '\0';
	o.why[sizeof(o.why) - 1] = '\0';
	/* A mount's room kept at its start; its home gone or new, none. */
	if (o.name[0] != '\0' && (o.code != 0 || h == NULL ||
	    h->nopen == h->nalloc)) {
		tt_dc_named(&dc, o.name, o.node);
		(void)dmcrypt_close(&dc);
	} else if (o.name[0] != '\0') {
		m = &h->open[h->nopen++];
		m->hour = op->hour;
		m->share = op->share;
		tt_dc_named(&m->dc, o.name, o.node);
	}
	warnx("monitor: points: %s", o.code != 0 ? o.why :
	    op->mode == HELPER_TM_OPEN ? (op->share ? "a point of the share "
	    "mounted in its session" : "a point mounted in its session") :
	    op->share ? "a point of the share unmounted" :
	    "a point unmounted");
	if (h != NULL && o.code == 0 && op->mode == HELPER_TM_CLOSE)
		tt_open_drop_one(h, tt_open_at(h, op->share, op->hour));
	tt_open_reap(t);
	if (h == NULL)
		return;
	h->open_state = o.code == 0 ? HELPER_TM_OPEN_DONE :
	    HELPER_TM_OPEN_REFUSED;
	if (o.code != 0)
		(void)strlcpy(h->open_why, o.why, sizeof(h->open_why));
	else if (tt_open_name(op->share, op->hour, name, sizeof(name)) != 0)
		h->open_why[0] = '\0';
	else
		(void)snprintf(h->open_why, sizeof(h->open_why), "%s at %s/%s",
		    op->mode == HELPER_TM_OPEN ? "Mounted" : "Unmounted",
		    SESSION_POINTS_ROOT, name);
}


/*
 * A path beneath a mounted point as TM_LIST sends one: relative, no empty
 * part, no "." or "..", shorter than PATH_MAX; "" the top.  1 when so.
 */
static int
tt_path_ok(const char *p)
{
	return (p[0] == '\0' || (strlen(p) < PATH_MAX &&
	    session_path_parts_ok(p)));
}

/* Directories first, then by name. */
static int
tt_row_cmp(const void *a, const void *b)
{
	const struct helper_tm_row	*x = a, *y = b;
	int				 dx, dy;

	dx = x->kind == HELPER_TM_KIND_DIR;
	dy = y->kind == HELPER_TM_KIND_DIR;
	if (dx != dy)
		return (dy - dx);
	return (strcmp(x->name, y->name));
}

static struct tm_look_row	*tt_look_rows(DIR *, size_t *);

/*
 * The page from off of a directory's rows (tt_look_rows) into *o, the
 * rows directories first then by name, each its kind, size and modify
 * time in seconds.  0, or -1: no memory, or more rows than a count.
 */
static int
tt_rows_page(const struct tm_look_row *rows, size_t nr, uint32_t off,
    struct helper_tm_rows *o)
{
	struct helper_tm_row	*r;
	size_t			 i;

	if (nr > UINT32_MAX || (r = calloc(nr > 0 ? nr : 1,
	    sizeof(*r))) == NULL)
		return (-1);
	for (i = 0; i < nr; i++) {
		(void)strlcpy(r[i].name, rows[i].name, sizeof(r[i].name));
		r[i].kind = rows[i].kind;
		r[i].size = rows[i].size;
		r[i].mtime = rows[i].mtime / 1000000000;
	}
	qsort(r, nr, sizeof(*r), tt_row_cmp);
	o->count = (uint32_t)nr;
	for (i = off; i < nr && o->n < HELPER_TM_ROWS; i++)
		o->row[o->n++] = r[i];
	free(r);
	return (0);
}

/*
 * A child's reads of a point's files as the session's user (user 1):
 * its uid and gid for the file system's checks, the share's group its
 * one supplementary group; or as root again (0).  The capabilities
 * stay, so the mounts and the mappings are root's either way: the
 * kernel alone says what the user may read.  0, or -1.
 */
static int
tt_read_as(const struct tt_home *h, int user)
{
	gid_t	g = h->share_gid;

	if (setgroups(user && g != 0 ? 1 : 0, &g) != 0)
		return (-1);
	(void)setfsgid(user ? h->gid : 0);
	(void)setfsuid(user ? h->uid : 0);
	return ((gid_t)setfsgid(-1) == (user ? h->gid : 0) &&
	    (uid_t)setfsuid(-1) == (user ? h->uid : 0) ? 0 : -1);
}

#define LIST_FD_CH	3
#define LIST_FD_NS	4
/*
 * The list child: its answer at 3, the session's namespace at 4, nothing
 * else of the monitor's.  In the session, path beneath dir, the point
 * asked, /points/<hour> (openat_beneath: no link, no ..) read
 * whole and sorted, the page from off written: a code (0, or 1 and a
 * why), then the rows.
 */
static pid_t
monitor_list_fork(const struct tt_home *h, int ch, int nsfd, const char *dir,
    const char *path, uint32_t off)
{
	struct helper_tm_rows	 o;
	struct tm_look_row	*r;
	DIR			*d;
	char			 why[96];
	size_t			 nr;
	int			 src[2] = { ch, nsfd }, top, dfd, code = 1;
	pid_t			 pid;

	if ((pid = fork()) != 0)
		return (pid);
	if (tt_fds_place(src, 2) != 0)
		_exit(1);
	memset(&o, 0, sizeof(o));
	(void)strlcpy(why, "no such directory in the point", sizeof(why));
	if (setns(LIST_FD_NS, CLONE_NEWNS) != 0 || chdir("/") != 0 ||
	    tt_read_as(h, 1) != 0 || (top = open(dir, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		(void)strlcpy(why, "the session's point does not open",
		    sizeof(why));
	else if ((dfd = path[0] == '\0' ? top : openat_beneath(top, path,
	    O_RDONLY | O_DIRECTORY, 0, 0)) < 0)
		;
	else if ((d = fdopendir(dfd)) == NULL ||
	    (r = tt_look_rows(d, &nr)) == NULL ||
	    tt_rows_page(r, nr, off, &o) != 0)
		(void)strlcpy(why, "the directory does not read",
		    sizeof(why));
	else
		code = 0;
	(void)write_exact(LIST_FD_CH, &code, sizeof(code), NULL);
	(void)write_exact(LIST_FD_CH, code == 0 ? (void *)&o : (void *)why,
	    code == 0 ? sizeof(o) : sizeof(why), NULL);
	_exit(0);
}

/*
 * TM_LIST: a page of path beneath session's point of hour, mounted, from
 * row off.
 * The page asked for before and read: into *o, 0, or why not, -1, once;
 * being read still, 1; else its child started, the one list child, and
 * 1: F11 asks again each tick.  Another page's child running: 1 too,
 * this one's after it.  Refused before a child, -1 with *why.
 */
int
tt_list(struct tt *t, const char *session, int share, time_t hour,
    const char *path, uint32_t off, struct helper_tm_rows *o,
    const char **why)
{
	struct tt_lister	*l;
	struct tt_home		*h;
	char			 d[sizeof(TT_POINTS_SHARE) + POINTS_HOUR_LEN +
				    1];
	char			 hs[POINTS_HOUR_LEN + 1];
	int			 nsfd, cv[2] = { -1, -1 }, rc, i = -1;
	pid_t			 pid;

	memset(o, 0, sizeof(*o));
	*why = NULL;
	if (t == NULL || (h = tt_home_find(t, session)) == NULL)
		*why = "this session has no home image: no points";
	else if (!tt_path_ok(path))
		*why = "not a path F11 asks for";
	else if ((i = tt_open_at(h, share, hour)) < 0 ||
	    points_hour(h->open[i].hour, hs) != 0)
		*why = "that point is not mounted";
	if (*why != NULL)
		return (-1);
	(void)snprintf(d, sizeof(d), "%s/%s", TT_POINTS_BASE(share), hs);
	l = &t->lister;
	if (l->state != LIST_NONE && tt_owner_home(t, &l->owner) == h &&
	    strcmp(l->path, path) == 0 && l->off == off &&
	    strcmp(l->dir, d) == 0) {
		if (l->state == LIST_RUNNING)
			return (1);
		if (l->state == LIST_DONE)
			*o = l->rows;
		else
			*why = l->why;
		rc = l->state == LIST_DONE ? 0 : -1;
		l->state = LIST_NONE;
		return (rc);
	}
	if (l->state == LIST_RUNNING)
		return (1);
	l->state = LIST_NONE;
	if ((nsfd = t->host.session_ns(t->host.arg, h->session)) < 0) {
		*why = "the session's namespace does not open";
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    (pid = monitor_list_fork(h, cv[1], nsfd, d, path, off)) < 0) {
		if (cv[0] >= 0)
			(void)close(cv[0]);
		if (cv[1] >= 0)
			(void)close(cv[1]);
		(void)close(nsfd);
		*why = "no child for the page";
		return (-1);
	}
	(void)close(cv[1]);
	(void)close(nsfd);
	tt_owner_set(t, &l->owner, h);
	l->pid = pid;
	l->ch = cv[0];
	l->reaped = l->killed = 0;
	l->by_ms = tt_now_ms(t) + LIST_MS;
	(void)strlcpy(l->path, path, sizeof(l->path));
	(void)strlcpy(l->dir, d, sizeof(l->dir));
	l->off = off;
	l->state = LIST_RUNNING;
	return (1);
}

/*
 * The list child reaped: its page, or its why, kept for the ask it was
 * for; a child killed or dead said so.  Its home gone: nothing kept.
 */
static void
monitor_list_finish(struct tt *t)
{
	struct tt_lister	*l = &t->lister;
	int			 code = -1;

	l->state = LIST_REFUSED;
	(void)strlcpy(l->why, l->killed ? "the point's directory did not "
	    "answer" : "the page's child died", sizeof(l->why));
	if (read_exact(l->ch, &code, sizeof(code), NULL) == 0) {
		if (code == 0 && read_exact(l->ch, &l->rows, sizeof(l->rows),
		    NULL) == 0 && l->rows.n <= HELPER_TM_ROWS)
			l->state = LIST_DONE;
		else if (code != 0 && read_exact(l->ch, l->why, sizeof(l->why),
		    NULL) == 0)
			l->why[sizeof(l->why) - 1] = '\0';
	}
	(void)close(l->ch);
	l->ch = -1;
	l->pid = -1;
	if (tt_owner_home(t, &l->owner) == NULL)
		l->state = LIST_NONE;
}

/* The list child's turn: reaped, finished; past its time, killed. */
static void
monitor_list_tick(struct tt *t)
{
	struct tt_lister	*l = &t->lister;

	if (l->pid == -1)
		return;
	if (l->reaped)
		monitor_list_finish(t);
	else if (!l->killed && tt_now_ms(t) >= l->by_ms) {
		(void)kill(l->pid, SIGKILL);
		l->killed = 1;
	}
}

static uint32_t
tt_kind(mode_t m)
{
	return (S_ISDIR(m) ? HELPER_TM_KIND_DIR : S_ISREG(m) ?
	    HELPER_TM_KIND_FILE : S_ISLNK(m) ? HELPER_TM_KIND_LINK :
	    HELPER_TM_KIND_OTHER);
}

static int64_t
tt_ns(const struct timespec *ts)
{
	return ((int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec);
}

/*
 * The directory d's rows by name (lstat: a link is a link), a list the
 * caller frees, its count in *n; d is closed.  NULL on no memory.
 */
static struct tm_look_row *
tt_look_rows(DIR *d, size_t *n)
{
	struct tm_look_row	*r = NULL, *nr;
	struct dirent		*de;
	struct stat		 st;
	size_t			 cap = 0, k = 0;

	*n = 0;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0 ||
		    fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
			continue;
		if (k == cap) {
			cap = cap != 0 ? cap * 2 : 64;
			if ((nr = reallocarray(r, cap, sizeof(*r))) == NULL) {
				free(r);
				(void)closedir(d);
				return (NULL);
			}
			r = nr;
		}
		memset(&r[k], 0, sizeof(r[k]));
		(void)strlcpy(r[k].name, de->d_name, sizeof(r[k].name));
		r[k].kind = tt_kind(st.st_mode);
		r[k].size = (uint64_t)st.st_size;
		r[k].mtime = tt_ns(&st.st_mtim);
		r[k].ctime = tt_ns(&st.st_ctim);
		k++;
	}
	(void)closedir(d);
	if (k > 0)
		qsort(r, k, sizeof(*r), tm_look_row_cmp);
	*n = k;
	return (r != NULL ? r : calloc(1, sizeof(*r)));
}

#define LOOK_FD_CH	3
#define LOOK_FD_DIR	4
/*
 * The look child: its answer at 3 (SOCK_SEQPACKET: a record a point),
 * its home's directory at 4, nothing else of the monitor's.  For each of
 * the n points, newest first: its clone (points_clone) mapped under key
 * at node and mounted detached in this child alone, nothing in the
 * session; path beneath it (openat_beneath) stat'd, a directory's rows
 * read; the mount and the mapping gone before the next point, so it
 * holds one at a time.  A file's version is its size and its modify and
 * change times: every write moves the change time and no call sets it,
 * so no file is read.
 */
static pid_t
monitor_look_fork(const struct tt_home *h, int ch, int dfd, const char *path,
    uint8_t *key, const char *node, char (*names)[POINTS_HOUR_LEN + 1],
    uint32_t n)
{
	struct tm_look_rec	 rec;
	struct tm_look_row	*prev = NULL, *rows;
	struct dmcrypt		 dc;
	struct stat		 st;
	DIR			*d;
	size_t			 np = 0, nr;
	uint32_t		 i;
	int			 src[2] = { ch, dfd }, fd, mfd, pfd;
	pid_t			 pid;

	if ((pid = fork()) != 0)
		return (pid);
	if (tt_fds_place(src, 2) != 0) {
		explicit_bzero(key, KEYS_HOME_KEY_LEN);
		_exit(1);
	}
	for (i = 0; i < n; i++) {
		memset(&rec, 0, sizeof(rec));
		rec.idx = i;
		rec.code = 1;
		if ((fd = points_clone(LOOK_FD_DIR, names[i])) >= 0 &&
		    dmcrypt_open(fd, key, KEYS_HOME_KEY_LEN,
		    DMCRYPT_LUKS2_OFFSET_SECTORS, node, DMCRYPT_POINT_PREFIX,
		    &dc) == 0) {
			if ((mfd = tt_open_mount(dc.node)) >= 0) {
				rec.code = 0;
				/* The path as the user: its, or not there. */
				pfd = tt_read_as(h, 1) != 0 ? -1 :
				    openat_beneath(mfd, path, O_PATH |
				    O_NOFOLLOW, 0, 0);
				rows = NULL;
				nr = 0;
				if (pfd >= 0 && fstat(pfd, &st) == 0) {
					rec.kind = tt_kind(st.st_mode);
					rec.size = (uint64_t)st.st_size;
					rec.mtime = tt_ns(&st.st_mtim);
					rec.ctime = tt_ns(&st.st_ctim);
					if (rec.kind == HELPER_TM_KIND_DIR &&
					    (d = opendir_at(pfd)) != NULL &&
					    (rows = tt_look_rows(d, &nr)) !=
					    NULL)
						tm_look_dir(prev, np, rows, nr,
						    &rec);
				}
				if (pfd >= 0)
					(void)close(pfd);
				(void)tt_read_as(h, 0);
				(void)close(mfd);
				free(prev);
				prev = rows;
				np = nr;
			}
			(void)dmcrypt_close(&dc);
		}
		if (send(LOOK_FD_CH, &rec, sizeof(rec), 0) !=
		    (ssize_t)sizeof(rec)) {
			explicit_bzero(key, KEYS_HOME_KEY_LEN);
			_exit(1);
		}
	}
	explicit_bzero(key, KEYS_HOME_KEY_LEN);
	free(prev);
	_exit(0);
}

/*
 * F11's look for path's versions in every one of h's points: checked,
 * then its child started with the home key (wiped here after the fork)
 * and h's directory.  NULL it runs, or why not.
 */
static const char *
monitor_look_start(struct tt *t, struct tt_home *h, struct tt_home *img,
    const char *path)
{
	static char		 names[POINTS_MAX][POINTS_HOUR_LEN + 1];
	struct tt_look		*lk = &h->look;
	uint8_t			 key[KEYS_HOME_KEY_LEN];
	char			 node[sizeof(h->dc.node)];
	const char		*why = NULL;
	int			 dfd = -1, cv[2] = { -1, -1 };
	uint32_t		 i, n;
	pid_t			 pid;

	if (path[0] == '\0' || !tt_path_ok(path))
		return ("not a path F11 asks for");
	monitor_tm_list(t, img);
	if (img->tm.npoints <= 0)
		return ("no points to look in");
	n = (uint32_t)img->tm.npoints;
	for (i = 0; i < n; i++)
		if (points_hour(img->tm.hours[i], names[i]) != 0)
			return ("a point's hour makes no name");
	if (snprintf(node, sizeof(node), "%s.look", img->dc.node) >=
	    (int)sizeof(node))
		return ("the point's node does not fit");
	if (tt_home_key(t, img, key, sizeof(key)) != 0)
		why = "the home's key is not held";
	else if ((dfd = tt_home_fd(img)) < 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0 ||
	    (pid = monitor_look_fork(h, cv[1], dfd, path, key, node, names,
	    n)) < 0)
		why = "no child for it";
	explicit_bzero(key, sizeof(key));
	if (why == NULL) {
		tt_op_started(t, h, pid, cv, MONITOR_LOOK_MS, HELPER_TM_LOOK, 0);
		memset(lk, 0, sizeof(*lk));
		lk->state = HELPER_TM_OPEN_RUNNING;
		lk->share = img != h;
		lk->m.of = n;
		for (i = 0; i < n; i++)
			lk->m.hours[i] = img->tm.hours[i];
	}
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	if (dfd >= 0)
		(void)close(dfd);
	return (why);
}

/* The look child's records so far, into its home's look while it is its. */
static void
monitor_look_read(struct tt *t, struct tt_home *h)
{
	struct tm_look_rec	rec;

	while (recv(t->opener.ch, &rec, sizeof(rec), MSG_DONTWAIT) ==
	    (ssize_t)sizeof(rec)) {
		t->opener.by_ms = tt_now_ms(t) + MONITOR_LOOK_MS;
		if (h != NULL)
			tm_look_take(&h->look.m, &rec);
	}
}

/* The look child reaped: its last records, and its end said. */
static void
monitor_look_finish(struct tt *t)
{
	struct tt_opener	*op = &t->opener;
	struct tt_home		*h = tt_owner_home(t, &op->owner);

	monitor_look_read(t, h);
	(void)close(op->ch);
	op->ch = -1;
	op->pid = -1;
	tt_open_reap(t);
	if (h == NULL)
		return;
	if (h->look.m.done == h->look.m.of) {
		tm_look_end(&h->look.m);
		h->look.state = HELPER_TM_OPEN_DONE;
		warnx("monitor: points: a look done: %u version%s",
		    h->look.m.n, h->look.m.n == 1 ? "" : "s");
	} else {
		h->look.state = HELPER_TM_OPEN_REFUSED;
		(void)strlcpy(h->look.why, op->killed ? "a point took too "
		    "long: killed" : "the look's child died",
		    sizeof(h->look.why));
		warnx("monitor: points: the look: %s", h->look.why);
	}
}

/*
 * The mount child's turn, or a look's: its records read as they come;
 * reaped, finished; past its time, killed.  1 while it runs.
 */
static int
monitor_open_tick(struct tt *t)
{
	struct tt_opener	*op = &t->opener;

	if (op->pid == -1)
		return (0);
	if (op->mode == HELPER_TM_LOOK && !op->reaped)
		monitor_look_read(t, tt_owner_home(t, &op->owner));
	if (op->reaped && op->mode == HELPER_TM_LOOK)
		monitor_look_finish(t);
	else if (op->reaped)
		monitor_open_finish(t);
	else if (!op->killed && tt_now_ms(t) >= op->by_ms) {
		(void)kill(op->pid, SIGKILL);
		op->killed = 1;
	}
	return (op->pid != -1);
}

/* h's record's switch set to tm (KEYS_PLACE_TM_*), sealed.  0, -1. */
static int
monitor_tm_write(struct tt *t, struct tt_home *h, uint32_t tm)
{
	struct keys_place_rec	 r;
	int			 sfd, rc = -1;

	if ((sfd = tt_home_fd(h)) < 0)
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
 * 3, nothing else of the monitor's; no bus, no VM.  Its one exit wipes
 * the password and the home key, its copies of the monitor's.
 */
static pid_t
monitor_place_keys_fork(char *pass, uint8_t *home, const char *label,
    int kfd, int ch, int locked)
{
	struct place_made	m;
	char			pw[KEYS_PLACE_PASS_MAX + 1];
	pid_t			pid;
	int			src[2] = { ch, kfd }, rc = 1;

	/* The password on this stack, as the re-wrap's (WIPEONFORK). */
	if (strlcpy(pw, pass, sizeof(pw)) >= sizeof(pw)) {
		explicit_bzero(pw, sizeof(pw));
		return (-1);
	}
	if ((pid = fork()) != 0) {
		explicit_bzero(pw, sizeof(pw));
		return (pid);
	}
	if (locked)
		(void)mlockall(MCL_CURRENT | MCL_FUTURE);
	memset(&m, 0, sizeof(m));
	if (tt_fds_place(src, 2) == 0) {
		(void)place_make_child(PLACE_FD_BUS, PLACE_FD_CH, pw, home,
		    label, &m);
		rc = 0;
	}
	explicit_bzero(pass, strlen(pass));	/* its copy of the caller's */
	explicit_bzero(pw, sizeof(pw));
	explicit_bzero(home, KEYS_HOME_KEY_LEN);
	explicit_bzero(&m, sizeof(m));
	_exit(rc);
}

/* F11's disk for h's new place: one the box admitted, opened as itself. */
static int
monitor_place_make_disk(const struct tt_home *h, dev_t dev, const char **why)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	struct stat			 st;
	char				 path[64];
	size_t				 n, i;
	int				 dfd;

	n = monitor_place_disks(h, d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n && d[i].dev != dev; i++)
		;
	if (i == n) {
		*why = "USB disk not admitted";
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
 * The make's key child started with the password and h's key, the one
 * every job seals its world's file under (a VM's disk's, its own), both
 * wiped here after: the bus child's end of its socket, or -1 and why.
 */
static int
monitor_place_keys_start(struct tt *t, const struct tt_home *h, char *pass,
    const char **why)
{
	uint8_t	home[KEYS_HOME_KEY_LEN];
	int	kv[2] = { -1, -1 }, cm[2] = { -1, -1 }, kfd = -1, i;
	pid_t	pid = -1;

	if (tt_home_key(t, h, home, sizeof(home)) != 0) {
		*why = "the home's key is not held";
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, kv) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cm) != 0 ||
	    fcntl(cm[0], F_SETFL, O_NONBLOCK) != 0 ||
	    (pid = monitor_place_keys_fork(pass, home, h->label, kv[1],
	    cm[1], t->host.locked)) < 0)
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
 * A make's place by its address, addr, into rec: dom0's network one
 * ("nfs:<IP>:/<export>" or "smb://<account>@<IP>/<share>",
 * place_net_parse, swmtool place init's), its kind, address, an SMB
 * account's user and its password, cred, its network there
 * (monitor_place_net) the host's switch; or byol's directory
 * (dir_places, place_dir_parse), no network of its own.  0, or -1 with
 * the reason in *why.
 */
static int
monitor_place_make_net(struct tt *t, struct tt_home *h, const char *addr,
    const char *cred, struct keys_place_rec *rec, int *net, const char **why)
{
	const char	*bad;
	int		 r;

	if (t->host.dir_places) {
		rec->kind = KEYS_PLACE_DIR;
		*net = TM_NET_NONE;
		return (place_dir_parse(addr, "", rec->addr, sizeof(rec->addr),
		    why));
	}
	if ((r = place_net_parse(addr, "", &rec->kind, rec->addr,
	    sizeof(rec->addr), rec->user, sizeof(rec->user), &bad)) != 0) {
		*why = r > 0 ? "not a disk, nfs:<IP>:/<export> or "
		    "smb://<account>@<IP>/<share>" : bad;
		return (-1);
	}
	if (rec->kind == KEYS_PLACE_SMB && cred != NULL &&
	    strlcpy(rec->pass, cred, sizeof(rec->pass)) >= sizeof(rec->pass)) {
		*why = "the account's password is too long";
		return (-1);
	}
	if (monitor_place_net(t, h, rec->kind, net) != 0 ||
	    *net != TM_NET_SWITCH) {
		*why = "no network for the place now: try again";
		return (-1);
	}
	return (0);
}

/*
 * F11's make (doc/design-timemachine.md, "A USB disk made the place at
 * run time"): dev one of the USB disks the box admitted, opened O_EXCL
 * (the boot disk and a mounted one refuse it) and checked to be dev, that
 * open ttvm's; or with dev 0 a network place, addr, the SMB
 * account's password cred (monitor_place_make_net); the job a make.  The
 * password and the home key go to the key child alone, and pass is wiped
 * here before the bus child forks: the child that parses the disk's
 * replies never holds them (an SMB account's password it does: its
 * MOUNT carries it, as a copy's).  0 started, or -1 with the reason in *why.
 */
static int
monitor_place_make(struct tt *t, struct tt_home *h, dev_t dev,
    const char *addr, const char *cred, char *pass, const char **why)
{
	struct place_job	 j;
	int			 dfd = -1, kfd, rc = -1, net = TM_NET_NONE;

	memset(&j, 0, sizeof(j));
	j.point_fd = j.anchor_fd = j.keys_fd = -1;
	*why = "ttvm did not start";
	if (dev != 0 ? (dfd = monitor_place_make_disk(h, dev, why)) < 0 :
	    monitor_place_make_net(t, h, addr, cred, &j.rec, &net, why) != 0)
		goto out;
	if ((kfd = monitor_place_keys_start(t, h, pass, why)) < 0)
		goto out;
	j.mode = PLACE_JOB_MAKE;
	j.keys_fd = kfd;
	if (place_sess_path("", h->session, j.path, sizeof(j.path)) != 0) {
		*why = "the session's name makes no directory";
		(void)close(kfd);
		goto out;
	}
	j.now = time(NULL);
	j.by_ms = tt_now_ms(t) + TM_PLACE_MAKE_MS;
	if ((rc = monitor_place_launch(t, h, &j, &dfd, net == TM_NET_SWITCH ?
	    h->reach : 0)) == 0) {
		*why = NULL;
		/* The made record's: its home's, until the make ends. */
		(void)strlcpy(t->place.dir, h->dir, sizeof(t->place.dir));
		(void)strlcpy(t->place.path, j.path, sizeof(t->place.path));
		t->place.dfd = tt_home_fd(h);
		t->place.disk = dev;
		t->place.net = j.rec;
		h->tm.make = HELPER_TM_MAKE_RUNNING;
		h->tm.make_why[0] = '\0';
		warnx("monitor: place: F11 makes one");
	} else {
		(void)kill(t->place.keys, SIGKILL);	/* the reap's */
		(void)close(t->place.keys_ch);
		t->place.keys_ch = -1;
	}
	(void)close(kfd);
out:
	if (dfd >= 0)
		(void)close(dfd);	/* not launched: none holds it */
	explicit_bzero(&j, sizeof(j));	/* an SMB account's password */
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
 * The made record's kind and address, as dom0's swmtool place init writes
 * them: a disk's file system by its UUID, "usb:<UUID>/<path>"; a network
 * place's address and its session's path, with its SMB account (the
 * make's, t->place.net).  0, or -1 (too long).
 */
static int
monitor_place_addr(const struct tt *t, const struct place_out *o,
    struct keys_place_rec *r)
{
	const struct keys_place_rec	*n = &t->place.net;

	if (n->kind == 0) {
		r->kind = KEYS_PLACE_USB;
		return (place_rec_addr(r->addr, sizeof(r->addr), r->kind,
		    o->uuid, "", t->place.path));
	}
	r->kind = n->kind;
	(void)strlcpy(r->user, n->user, sizeof(r->user));
	(void)strlcpy(r->pass, n->pass, sizeof(r->pass));
	return (place_rec_addr(r->addr, sizeof(r->addr), r->kind, "", n->addr,
	    t->place.path));
}

/*
 * F11's make reaped: a place made or adopted, as the bus child put it
 * and the key child judged it, written into its home's record (the
 * session's must still have none): the key child's keys and header, its
 * address the disk's file system by UUID, its screen hash the one the
 * password matched.  While the home is still its session's, its words
 * for TM_STATUS and its next copy poked.
 */
static void
monitor_place_made(struct tt *t, struct place_out *o)
{
	struct keys_place_rec	 r;
	struct place_made	 m;
	struct tt_home		*h = tt_owner_home(t, &t->place.owner);
	/* The kind made, read before the make's network state is wiped. */
	uint32_t		 kind = t->place.net.kind != 0 ?
				    t->place.net.kind : KEYS_PLACE_USB;
	char			 why[sizeof(h->tm.make_why)];
	char			 addr[sizeof(r.addr)];
	uint32_t		 tm;
	int			 sfd = -1, ok = 0;

	addr[0] = '\0';
	monitor_place_keys_take(t, &m);
	(void)snprintf(why, sizeof(why), "%s", o->why[0] != '\0' ? o->why :
	    place_code_name(o->code));
	if ((o->code == PLACE_MADE && m.verdict != 0) ||
	    (o->code == PLACE_ADOPTED && m.verdict != 1))
		(void)snprintf(why, sizeof(why), "the key child's verdict is "
		    "not the make's");
	else if ((o->code == PLACE_MADE || o->code == PLACE_ADOPTED) &&
	    (sfd = tt_fd_dup(t->place.dfd)) >= 0) {
		if (tt_record(t, t->place.dir, sfd, &r) == 0)
			(void)snprintf(why, sizeof(why), "this session has a "
			    "place already");
		else {
			tm = r.flags & KEYS_PLACE_TM;
			memset(&r, 0, sizeof(r));
			r.flags = tm;
			r.place = m.place;
			memcpy(r.hdr, m.hdr, sizeof(r.hdr));
			ok = monitor_place_addr(t, o, &r) == 0 &&
			    tt_screen_hash(t, r.screen,
			    sizeof(r.screen)) == 0 &&
			    tt_record_put(t, t->place.dir, sfd, &r) == 0;
			(void)strlcpy(addr, r.addr, sizeof(addr));
			tt_store_put(t);
			if (!ok)
				(void)snprintf(why, sizeof(why), "the "
				    "session's record of it is not written");
		}
		explicit_bzero(&r, sizeof(r));
		(void)close(sfd);
	}
	explicit_bzero(&m, sizeof(m));
	if (t->place.dfd >= 0)		/* the make's end */
		(void)close(t->place.dfd);
	t->place.dfd = -1;
	explicit_bzero(&t->place.net, sizeof(t->place.net));
	if (ok)
		(void)snprintf(why, sizeof(why), "%s", o->code == PLACE_MADE ?
		    "the place is made" :
		    "the place is adopted, its copies kept");
	warnx("monitor: place: F11: %s", why);
	if (h == NULL)
		return;
	h->place.running = 0;
	h->tm.make = ok ? HELPER_TM_MAKE_DONE : HELPER_TM_MAKE_REFUSED;
	(void)strlcpy(h->tm.make_why, why, sizeof(h->tm.make_why));
	if (ok) {
		h->place.kind = kind;
		h->place.newest[0] = '\0';
		(void)strlcpy(h->place.addr, addr, sizeof(h->place.addr));
		if (t->place.disk != 0)
			tm_round_found(&h->place.r, t->place.disk);
		tm_round_poke(&h->place.r);
		/* The share's copies may go to this place now (decision 33). */
		tm_round_poke(&t->homes[TT_SHARE_SLOT].place.r);
	}
}

/*
 * pass the screen's, under the lock screen's backoff (F11's off, delete
 * and place): NULL, or why not.
 */
static const char *
tt_pass_why(struct tt *t, const char *pass)
{
	int	throttled;

	if (t->host.screen_check(t->host.arg, pass, &throttled))
		return (NULL);
	return (throttled ? "the password was wrong: wait, then try again" :
	    "the password is wrong");
}

/*
 * F11's new place on dev, or with dev 0 the network place addr (cred
 * its SMB account's password): the session has none yet, the password
 * is the screen's, and the make started.  NULL it runs, or why not.
 */
static const char *
monitor_tm_place(struct tt *t, struct tt_home *h, dev_t dev, const char *addr,
    const char *cred, char *pass)
{
	struct keys_place_rec	 r;
	const char		*why = NULL;
	int			 sfd = -1;

	if ((sfd = tt_home_fd(h)) < 0 || tt_record(t, h->dir, sfd, &r) == 0)
		why = "this session has a place already";
	explicit_bzero(&r, sizeof(r));
	if (sfd >= 0)
		(void)close(sfd);
	/* byol's place a directory the user mounted (dir_places), no disk. */
	if (why == NULL && t->host.dir_places && dev != 0)
		why = PLACE_DIR_ONLY;
	if (why == NULL)
		why = tt_pass_why(t, pass);
	if (why == NULL && monitor_place_make(t, h, dev, addr, cred, pass,
	    &why) != 0 &&
	    why == NULL)
		why = "ttvm did not start";
	return (why);
}

/*
 * Busy for mode on h's image img: a point, a mount, a re-wrap; a place
 * job of this image's (another's, the share's, is not this one's
 * records), or any for a place made (one ttvm).
 */
static int
tt_busy(struct tt *t, struct tt_home *h, struct tt_home *img, uint32_t mode)
{
	return (t->point.pid != -1 || (t->place.child != -1 &&
	    (mode == HELPER_TM_PLACE || tt_owner_home(t, &t->place.owner) ==
	    img)) || t->opener.pid != -1 ||
	    t->rewrap[h - t->homes].pid != -1 || !h->tm.read);
}

int
tt_idle(const struct tt *t)
{
	size_t	i;

	if (t->point.pid != -1 || t->place.child != -1 || t->opener.pid != -1)
		return (0);
	for (i = 0; i < TT_IMAGES; i++)
		if (t->rewrap[i].pid != -1)
			return (0);
	return (1);
}

/*
 * TM_SET for session: its points on, off, every one deleted, a USB disk
 * made its place, or its point of hour mounted in it or unmounted, the body
 * checked whole by the host first; then
 * each checked: its home, no point child, copy or re-wrap of its
 * running, a delete's count still the count; a place's: none yet; an
 * off's, a delete's and a place's password the screen hash's under the
 * lock screen's backoff (tt_pass_why); a place's disk as
 * monitor_place_make takes it.  The switch is written to its record
 * before the answer: its rename the commit.  pass is wiped.  0, or -1
 * with the reason in *why.
 */
int
tt_set(struct tt *t, const char *session, int share, uint32_t mode,
    uint32_t count, uint64_t dev, time_t hour, const char *path, char *pass,
    char *cred, const char **why)
{
	struct tt_home	*h = NULL, *img = NULL;
	char		 msg[96];

	*why = NULL;
	if (t == NULL)
		*why = "time travel is off: the monitor had no memory for it";
	else if ((h = tt_home_find(t, session)) == NULL)
		*why = "this session has no home image: no points";
	else if ((img = tt_image(t, h, share)) == NULL)
		*why = "this session has no share: no points of it";
	/* dom0 never mounts a file system a guest wrote (decision A2). */
	else if (img->vm && (mode == HELPER_TM_OPEN || mode == HELPER_TM_LOOK))
		*why = "a VM session's point is not mounted in dom0";
	else if (share && mode != HELPER_TM_OPEN && mode != HELPER_TM_CLOSE &&
	    mode != HELPER_TM_LOOK)
		*why = "the share's points are the world's: a session mounts "
		    "and looks in them, nothing more";
	else if (tt_busy(t, h, img, mode))
		*why = "busy: a point or a copy is running; try again in a "
		    "minute";
	else if ((mode == HELPER_TM_TAKE || mode == HELPER_TM_CONSOLIDATE ||
	    mode == HELPER_TM_OPEN || mode == HELPER_TM_LOOK) &&
	    tt_host_holds(t))
		*why = "busy: the host holds the image; try again in a minute";
	else if ((mode == HELPER_TM_TAKE || mode == HELPER_TM_CONSOLIDATE ||
	    mode == HELPER_TM_PLACE) && tt_quitting(t))
		*why = "the box is going down";	/* no new point or copy */
	/* The restore's console types it (a stub's, the media's). */
	else if (mode == HELPER_TM_PLACE && !keys_pass_typeable(pass,
	    KEYS_PLACE_PASS_MIN, KEYS_PLACE_PASS_MAX))
		*why = "the place's password: " TT_STR(KEYS_PLACE_PASS_MIN)
		    " to " TT_STR(KEYS_PLACE_PASS_MAX) " printable ASCII "
		    "characters, as a restore's console types them";
	else if (mode == HELPER_TM_DELETE) {
		monitor_tm_list(t, h);
		if (h->tm.npoints <= 0)
			*why = "no points to delete";
		else if (tt_open_latest(h, 0) >= 0)
			*why = "a point is mounted: unmount it first";
		else if ((uint32_t)h->tm.npoints != count)
			*why = "the points changed: look again";
		else
			*why = tt_pass_why(t, pass);
	} else if (mode == HELPER_TM_OFF)
		*why = tt_pass_why(t, pass);
	else if (mode == HELPER_TM_PLACE)
		*why = monitor_tm_place(t, h, (dev_t)dev, path, cred, pass);
	else if (mode == HELPER_TM_OPEN || mode == HELPER_TM_CLOSE)
		*why = monitor_open_start(t, h, img, mode, hour);
	else if ((mode == HELPER_TM_TAKE || mode == HELPER_TM_CONSOLIDATE) &&
	    !tt_points_may(t))
		*why = "busy: a point or a copy is running; try again in a "
		    "minute";
	else if (mode == HELPER_TM_TAKE && !monitor_points_on(t, h))
		*why = "points are stopped: start them first";
	else if (mode == HELPER_TM_TAKE && t->points_noreflink)
		*why = "points are not possible on this disk";
	/* The tick's rule: the home's log replayed, its file system up. */
	else if (mode == HELPER_TM_TAKE && !tt_point_due(h, 0, tt_hour()))
		*why = h->vm ? "the VM's disk is not up yet" :
		    "the home is not mounted yet";
	/* Replaced, it would no longer be the point the session reads. */
	else if (mode == HELPER_TM_TAKE && tt_open_at(h, 0, tt_hour()) >= 0)
		*why = "this hour's point is mounted: unmount it first";
	else if (mode == HELPER_TM_TAKE || mode == HELPER_TM_CONSOLIDATE)
		*why = monitor_points_take(t, h, tt_hour(),
		    mode == HELPER_TM_TAKE ? TM_TAKE_NOW : TM_TAKE_OFF, 1);
	else if (mode == HELPER_TM_LOOK)
		*why = monitor_look_start(t, h, img, path);
	explicit_bzero(pass, strlen(pass));
	if (cred != NULL)
		explicit_bzero(cred, strlen(cred));
	if (*why == NULL && (mode == HELPER_TM_ON || mode == HELPER_TM_OFF) &&
	    monitor_tm_write(t, h, KEYS_PLACE_TM_SET | (mode == HELPER_TM_ON ?
	    KEYS_PLACE_TM_ON : 0)) != 0)
		*why = "the switch is not written";
	if (*why != NULL) {
		warnx("monitor: points: F11 refused: %s", *why);
		return (-1);
	}
	if (mode == HELPER_TM_DELETE) {
		(void)snprintf(msg, sizeof(msg), "points: %u deleted in F11",
		    count);
		monitor_points_drop(t, h, msg, 0);
	} else if (mode == HELPER_TM_ON || mode == HELPER_TM_OFF) {
		h->tm.tm = KEYS_PLACE_TM_SET | (mode == HELPER_TM_ON ?
		    KEYS_PLACE_TM_ON : 0);
		if (mode == HELPER_TM_ON)
			warnx("monitor: points: on, set in F11");
		else
			warnx("monitor: points: off, set in F11, %ld kept",
			    h->tm.npoints > 0 ? h->tm.npoints : 0);
	}
	t->tick_due = 1;
	return (0);
}

struct tt *
tt_new(const struct tt_host *host, int points)
{
	struct tt	*t;
	size_t		 i;

	/* Its mappings' tag, before a child that maps one is forked. */
	if (dmcrypt_tag() == NULL ||
	    (t = calloc(1, sizeof(*t))) == NULL)
		return (NULL);
	if ((t->hour_fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK |
	    TFD_CLOEXEC)) < 0) {
		warn("monitor: points: the hour's timer");
		free(t);
		return (NULL);
	}
	if (tt_hour_arm(t) != 0) {
		(void)close(t->hour_fd);
		free(t);
		return (NULL);
	}
	t->host = *host;
	tt_lock_fd = host->lock_fd > 0 ? host->lock_fd : -1;
	t->points_conf = points;
	t->place.child = t->place.vmm = t->place.ch = -1;
	t->place.point_fd = t->place.keys = t->place.keys_ch = -1;
	t->place.dfd = -1;
	tt_owner_set(t, &t->place.owner, NULL);
	t->point.pid = t->point.slot = -1;
	t->point.held.img_fd = t->point.held.loop_fd = -1;
	t->point.held.loop_nr = -1;
	t->point.dfd = -1;
	tt_owner_set(t, &t->point.owner, NULL);
	t->opener.pid = t->opener.ch = -1;
	tt_owner_set(t, &t->opener.owner, NULL);
	t->lister.pid = t->lister.ch = -1;
	tt_owner_set(t, &t->lister.owner, NULL);
	for (i = 0; i < TT_IMAGES; i++) {
		t->homes[i].dfd = -1;
		t->rewrap[i].pid = t->rewrap[i].ch = t->rewrap[i].dfd = -1;
		tt_owner_set(t, &t->rewrap[i].owner, NULL);
	}
	return (t);
}

void
tt_free(struct tt *t)
{
	size_t	i;

	if (t == NULL)
		return;
	for (i = 0; i < TT_IMAGES; i++) {
		if (t->homes[i].gate > 0)
			(void)close(t->homes[i].gate);
		if (t->homes[i].dfd >= 0)
			(void)close(t->homes[i].dfd);
		free(t->homes[i].open);
	}
	(void)close(t->hour_fd);
	free(t);
}

/*
 * A home mapped in the host's slot: its points from its mount, its
 * session held at its start until the hour's (tt_gate_tick).  Its gate is
 * libtt's when it is added, the host's to close when not.
 */
int
tt_home_add(struct tt *t, const struct tt_dev *d)
{
	struct keys_place_rec	*r;
	struct tt_home		*h;
	int			 n;

	if (t == NULL || d->slot < 0 || d->slot >= TT_IMAGES)
		return (-1);
	h = &t->homes[d->slot];
	if (h->dfd >= 0)
		(void)close(h->dfd);
	tt_open_drop(h);	/* a slot not given back by tt_home_gone */
	if (h->gate > 0)
		(void)close(h->gate);
	memset(h, 0, sizeof(*h));
	h->dfd = -1;
	if (strlcpy(h->session, d->session, sizeof(h->session)) >=
	    sizeof(h->session) || strlcpy(h->label, d->label,
	    sizeof(h->label)) >= sizeof(h->label) || tt_image_dir(t,
	    h->session, d->root ? d->label : NULL, h->dir) != 0 ||
	    (h->dfd = tt_dir_open(t, h->dir, 1)) < 0)
		return (-1);
	/*
	 * What a job left that died with its host (no reap came:
	 * monitor_points_finish's unlink), a .part that would pin the
	 * home's blocks: gone, when no point or copy runs (a home gone and
	 * added again may still have its killed point unreaped).
	 */
	if (t->point.pid == -1 && t->place.child == -1 &&
	    (n = tm_parts_sweep(h->dfd)) > 0)
		warnx("monitor: points: %s: %d file%s a dead job left, removed",
		    h->session, n, n == 1 ? "" : "s");
	tt_seen_drop(t, h->dir);	/* running: its record moves */
	if (t->host.adopt(t->host.arg, h->dfd, h->dir, h->label) != 0)
		warnx("monitor: points: a home's old points not all moved");
	/*
	 * Its place from its record, for a status before any job: a host
	 * that runs one only when asked (on_demand) may never run one.
	 */
	if ((r = tt_record_scratch(t)) != NULL) {
		if (monitor_place_record(t, h, h->dfd, r) != 0)
			h->place.kind = 0;	/* none, or not opening */
		explicit_bzero(r, sizeof(*r));
	}
	/* Its directory made, its old points moved: the one time back. */
	tt_store_put(t);
	h->dc = *d->dc;
	h->reach = d->reach;
	h->uid = d->uid;
	h->gid = d->gid;
	h->share_gid = d->share_gid;
	h->vm = d->vm;
	h->root = d->root;
	h->qz_fd = d->vm ? d->qz_fd : -1;
	h->gate = d->gate > 0 ? d->gate : 0;	/* libtt's from here */
	h->tm.npoints = -1;
	h->place.r.poke = 1;
	h->added_ms = tt_now_ms(t);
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

	if (t == NULL || slot < 0 || slot >= TT_IMAGES ||
	    !t->homes[slot].active)
		return (0);
	h = &t->homes[slot];
	h->active = 0;
	tt_seen_drop(t, h->dir);	/* its record as it ran: read again */
	/* The box going down: a last point once it is closed (E). */
	h->last = tt_quitting(t) && monitor_points_on(t, h) &&
	    !t->points_noreflink;
	/* Its quiesce socket the host's, closed after this: forgotten. */
	h->qz_fd = -1;
	h->qz_hello = 0;
	if (h->gate > 0) {	/* its session gone: nothing waits */
		(void)close(h->gate);
		h->gate = 0;
	}
	tt_open_drop(h);	/* its namespace goes with it: the mount too */
	if (t->lister.owner.slot == slot) {	/* its page: no one asks */
		if (t->lister.pid != -1 && !t->lister.killed) {
			(void)kill(t->lister.pid, SIGKILL);
			t->lister.killed = 1;
		}
		t->lister.state = LIST_NONE;
	}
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

void
tt_ending(struct tt *t)
{
	if (t == NULL)
		return;
	t->ending = 1;
	/* The anchor's move needs no wait: the copy is published. */
	if (!t->place.moving)
		monitor_place_kill(t, "the box is going down");
}

/*
 * Power-down (doc/design-points-later.md, E): each image that went while
 * the box was quitting, closed by now, its last point: the image cloned
 * into this hour's, unless it is as its newest.  Nothing to suspend.  One
 * its point child holds is not closed yet: its turn comes after the reap.
 */
void
tt_last_points(struct tt *t)
{
	static const char *const	 said[] = { "a last point taken",
					    "unchanged: no last point" };
	struct tt_home			*h;
	size_t				 i;
	int				 sfd = -1, dfd, fd, rc;

	if (t == NULL)
		return;
	for (i = 0; i < TT_IMAGES; i++) {
		if (!(h = &t->homes[i])->last ||
		    (t->point.have_held && t->point.slot == (int)i))
			continue;
		if (sfd < 0 && (sfd = t->host.store_open(t->host.arg)) < 0)
			return;
		h->last = 0;
		if ((dfd = tt_dir_open(t, h->dir, 0)) < 0)
			continue;
		if ((fd = openat(sfd, h->label, O_RDONLY | O_NOFOLLOW |
		    O_CLOEXEC)) >= 0) {
			rc = points_last(dfd, fd, time(NULL));
			warnx("monitor: points: %s (%s%s)", rc ==
			    POINTS_TAKEN ? said[0] : rc == POINTS_UNCHANGED ?
			    said[1] : "a last point failed", h->session,
			    h->root ? ", root" : "");
			(void)close(fd);
		}
		(void)close(dfd);
	}
	if (sfd < 0)
		return;
	(void)close(sfd);
	tt_store_put(t);
}

void
tt_room_due(struct tt *t)
{
	if (t != NULL)
		t->point_room_ms = 0;
}

/* The hour come, or the clock stepped: the next one set. */
static void
tt_hour_tick(struct tt *t)
{
	uint64_t	n;

	if (read(t->hour_fd, &n, sizeof(n)) < 0 && errno == EAGAIN)
		return;
	(void)tt_hour_arm(t);
}

/* Each pass of the host's loop. */
void
tt_tick(struct tt *t)
{
	if (t == NULL)
		return;
	t->tick_due = 0;	/* a command's work, this tick's */
	tt_hour_tick(t);	/* the hour's wake, for tt_fds' host */
	(void)monitor_open_tick(t);	/* a point mounted in its session */
	monitor_list_tick(t);	/* a page of a mounted point */
	monitor_points_tick(t);	/* a home's points */
	tt_last_points(t);	/* each closed while the box goes down */
	tt_gate_tick(t);	/* the sessions held for them */
	monitor_place_tick(t);	/* their copies to its place */
}

/* A deadline at into the nearest *next; one passed is due now. */
static void
tt_nearest(uint64_t *next, uint64_t now, uint64_t at)
{
	if (at < now)
		at = now;
	if (at < *next)
		*next = at;
}

/*
 * The round's job of image i, when nothing holds it.  What does (a job
 * running, its turn not come) ends at a child's end, the host's wake.
 */
static void
tt_home_next(struct tt *t, size_t i, uint64_t now, uint64_t *next)
{
	struct tt_home	*h = &t->homes[i];
	uint64_t	 due = tm_round_due(&h->place.r);

	if (h->gate > 0)
		tt_nearest(next, now, h->added_ms + TT_GATE_MS);
	if (tt_point_awaited(t, h))
		tt_nearest(next, now, h->added_ms + MONITOR_POINT_WAIT_MS);
	if (due != TM_ROUND_NONE && t->place.child == -1 &&
	    !tt_place_waits(t) && tt_place_turn(t, i, h))
		tt_nearest(next, now, due);
}

/*
 * A home left suspended: its resume tried again each TT_RESUME_MS, as
 * nothing says when dm would take it.
 */
#define TT_RESUME_MS	1000

uint64_t
tt_next_ms(struct tt *t)
{
	const struct tt_place	*p;
	uint64_t		 now, next = UINT64_MAX;
	size_t			 i;

	if (t == NULL)
		return (next);
	p = &t->place;
	now = tt_now_ms(t);
	/* A command taken since the last tick: its work at once. */
	if (t->tick_due)
		return (now);
	/* The 1% rule's minute; a point running holds it to its end. */
	if (t->point.pid == -1 && t->point.unresumed[0] == '\0' &&
	    tt_points_may(t))
		tt_nearest(&next, now, t->point_room_ms);
	if (t->point.unresumed[0] != '\0')
		tt_nearest(&next, now, now + TT_RESUME_MS);
	/* Each child's kill: past it, killed, its end awaited. */
	if (t->point.pid != -1 && !t->point.killed)
		tt_nearest(&next, now, t->point.by_ms);
	if (t->opener.pid != -1 && !t->opener.killed)
		tt_nearest(&next, now, t->opener.by_ms);
	if (t->lister.pid != -1 && !t->lister.killed)
		tt_nearest(&next, now, t->lister.by_ms);
	if (p->child != -1 && !p->killed)
		tt_nearest(&next, now, p->by_ms + TM_PLACE_GRACE_MS);
	/* The VM's power-off: past it, killed (TM_TICK_VMM), its reap. */
	if (p->child != -1 && p->child_done && p->vmm != -1 &&
	    p->done_ms + TM_PLACE_DOWN_MS > now)
		tt_nearest(&next, now, p->done_ms + TM_PLACE_DOWN_MS);
	for (i = 0; i < TT_IMAGES; i++)
		if (t->homes[i].active)
			tt_home_next(t, i, now, &next);
	return (next);
}

int
tt_fds(const struct tt *t, struct pollfd *pfd, int n)
{
	const struct tt_opener	*op;
	int			 k = 0;

	if (t == NULL)
		return (0);
	op = &t->opener;
	/* The hour, the wall clock's (tt_hour_tick). */
	if (k < n) {
		pfd[k].fd = t->hour_fd;
		pfd[k].events = POLLIN;
		pfd[k++].revents = 0;
	}
	/* A look's records, read as they come (monitor_look_read). */
	if (k < n && op->pid != -1 && !op->reaped &&
	    op->mode == HELPER_TM_LOOK) {
		pfd[k].fd = op->ch;
		pfd[k].events = POLLIN;
		pfd[k++].revents = 0;
	}
	return (k);
}

/* A child reaped: 1 libtt's (its tick finishes it), 0 not. */
int
tt_reaped(struct tt *t, pid_t pid, int status)
{
	size_t	i;

	if (t == NULL)
		return (0);
	if (pid == t->point.pid) {
		t->point.status = status;
		t->point.reaped = 1;
		return (1);
	}
	if (pid == t->opener.pid) {
		t->opener.reaped = 1;
		return (1);
	}
	if (pid == t->lister.pid) {
		t->lister.reaped = 1;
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
	for (i = 0; i < TT_IMAGES; i++)
		if (pid == t->rewrap[i].pid) {
			t->rewrap[i].done = 1;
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

/*
 * An unlock granted with pass: the place's header re-wrapped if due.
 * pass stays the caller's to wipe; the re-wrap child wipes its copy.
 */
void
tt_unlock(struct tt *t, char *pass)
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
	struct tt_rewrap	*w;
	size_t			 i;

	if (t == NULL)
		return;
	for (i = 0; i < TT_IMAGES; i++) {
		w = &t->rewrap[i];
		if (w->pid != -1) {
			(void)session_kill(w->pid, 0, 5000, NULL);
			(void)close(w->ch);
			w->ch = -1;
			w->pid = -1;
		}
		if (w->dfd >= 0)
			(void)close(w->dfd);
		w->dfd = -1;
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
	if (t->opener.pid != -1) {
		(void)session_kill(t->opener.pid, 0, 5000, NULL);
		(void)close(t->opener.ch);
		t->opener.pid = t->opener.ch = -1;
	}
	if (t->lister.pid != -1) {
		(void)session_kill(t->lister.pid, 0, 5000, NULL);
		(void)close(t->lister.ch);
		t->lister.pid = t->lister.ch = -1;
	}
	t->lister.state = LIST_NONE;
	for (i = 0; i < TT_IMAGES; i++)
		tt_open_drop(&t->homes[i]);
	tt_open_reap(t);
	if (t->place.dfd >= 0)
		(void)close(t->place.dfd);
	t->place.dfd = -1;
}

/* A host with no world's master (tt.h): a master of zeros. */
static const uint8_t	tt_plain_master[KEYS_MASTER_LEN];

int
tt_plain_record(void *arg, int dfd, const char *dir, struct keys_place_rec *r)
{
	int	rc = place_rec_load(dfd, PLACE_REC, tt_plain_master, r);

	return (rc < -1 ? -1 : rc);
}

int
tt_plain_record_put(void *arg, int dfd, const char *dir,
    const struct keys_place_rec *r)
{
	return (place_rec_store(dfd, PLACE_REC, tt_plain_master, r));
}

struct keys_place_rec *
tt_plain_scratch(void *arg)
{
	static struct keys_place_rec	*s;
	void				*p;

	if (s != NULL)
		return (s);
	if ((p = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_PRIVATE |
	    MAP_ANONYMOUS, -1, 0)) == MAP_FAILED)
		return (NULL);
	if (madvise(p, sizeof(*s), MADV_WIPEONFORK) != 0) {
		(void)munmap(p, sizeof(*s));
		return (NULL);
	}
	return (s = p);
}

int
tt_plain_dir(void *arg, const char *session, char *out)
{
	return (keys_tt_dir(tt_plain_master, session, out));
}

void
tt_off_none(struct tt *t)
{
	if (t != NULL)
		t->off_none = 1;
}

int
tt_stage(int sdfd, const char *src, int dfd, const char *name,
    const char *mark, const char **why)
{
	char	part[NAME_MAX + 1];
	int	sfd, fd = -1, rc = -1;

	*why = NULL;
	if ((size_t)snprintf(part, sizeof(part), "%s.part", name) >=
	    sizeof(part)) {
		*why = "that name makes no file";
		return (-1);
	}
	if ((sfd = openat_beneath(sdfd, src, O_RDONLY, 0, 0)) < 0) {
		*why = "there is nothing of that name to stage";
		return (-1);
	}
	(void)unlinkat(dfd, part, 0);
	/* Marked before its rename: the rename is the stage's one commit. */
	if ((fd = openat(dfd, part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0 || ioctl(fd, FICLONE, sfd) != 0 ||
	    fsetxattr(fd, mark, "1", 1, 0) != 0 || fsync(fd) != 0)
		*why = "it does not clone";
	else if (renameat2(dfd, part, dfd, name, RENAME_NOREPLACE) != 0)
		*why = errno == EEXIST ? "a rollback is staged already: boot "
		    "it first" : "the clone is not named";
	else if (fsync(dfd) != 0) {
		/* Not known on disk: undone, so no boot takes it unasked. */
		(void)unlinkat(dfd, name, 0);
		(void)fsync(dfd);
		*why = "the stage is not synced: undone";
	}
	else
		rc = 0;
	if (fd >= 0) {
		(void)close(fd);
		if (rc != 0)	/* ours; after a rename, gone already */
			(void)unlinkat(dfd, part, 0);
	}
	(void)close(sfd);
	return (rc);
}

int
tt_point_stage(struct tt *t, const char *session, time_t hour, int dfd,
    const char *name, const char *mark, const char **why)
{
	struct tt_home	*h, *img;
	char		 pt[POINTS_HOUR_LEN + 1];
	int		 hd, rc;

	*why = NULL;
	if (t == NULL || (h = tt_home_find(t, session)) == NULL ||
	    (img = tt_image(t, h, 0)) == NULL)
		*why = "this session has no home image: no points";
	else if (tt_busy(t, h, img, HELPER_TM_OPEN))
		*why = "busy: a point or a copy is running; try again in a "
		    "minute";
	else if (tt_quitting(t))
		*why = "the box is going down";
	else if (points_hour(hour, pt) != 0)
		*why = "that hour makes no point's name";
	else if ((hd = tt_home_fd(h)) < 0)
		*why = "the points' directory does not open";
	if (*why != NULL)
		return (-1);
	rc = tt_stage(hd, pt, dfd, name, mark, why);
	(void)close(hd);
	return (rc);
}
