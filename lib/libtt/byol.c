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
 * byol.c -- byol's host of libtt (byol.h, doc/design-byol-timetravel.md):
 * its one image byol's root in the store, taken as a dom0 takes a home's
 * points.  What time travel does is libtt's; this holds what only a host
 * has: the clock, the store, the end.  The record and a session's
 * directory are libtt's for a host with no world's master (tt_plain_*);
 * off holds no points (tt_off_none).
 *
 * Its memory is locked: the host lives on the root it suspends for a
 * point, and a page of it read from there under the suspend would wait
 * for the resume that it is to do.  The store is opened once, for the
 * same reason: no path is walked from the root while it is held.
 */

#include "lib/libtt/byol.h"
#include "lib/libsession/mon_points.h"	/* points_hour, _parse */
#include "lib/libsession/mon_place.h"	/* place_kind_name, _code_name */
#include "lib/libsession/mon_tm.h"	/* tm_place_net */
#include "lib/libsession/session.h"	/* SESSION_IMAGE_ROOT, _STORE_* */
#include "lib/libsession/dom0_fstab.h"	/* dom0_mount_of */
#include "lib/libcompat/closefrom.h"

#include <linux/fs.h>		/* FITRIM */
#include <linux/magic.h>	/* TMPFS_MAGIC */

#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/timex.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The one image, libtt's. */
#define BYOL_SESSION	SESSION_STORE_SESSION
#define BYOL_END_MS	10000	/* a running point's time to end, at its end */
static const struct tt_byol	*front;
static int			 store_fd = -1;
/* The root's mount, FITRIM's; the FITRIM's child, -1 none. */
static int			 root_fd = -1;
static pid_t			 trim_pid = -1;
static time_t			 trim_hour = -1;	/* the last one's */
/* tt_byol_close's: a stop no longer ends the wait. */
static int			 closing;

/*
 * The root image's key, the disk key, read from its live
 * mapping at the open (dmcrypt_key_read) into a page of its own: locked,
 * in no core (MADV_DONTDUMP), and zeros in every child forked after
 * (MADV_WIPEONFORK), as dom0's monitor keys are (monitor_keys.c).
 * libtt reads it in the host alone.  No key, no time travel.
 */
static uint8_t			*root_key;
#define ROOT_KEY_LEN		KEYS_HOME_KEY_LEN
static struct dmcrypt		 root_dc;

uint64_t
tt_byol_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static uint64_t
byol_now_ms(void *arg)
{
	return (tt_byol_now_ms());
}

/* The kernel's clock synced (openntpd's adjtime): an hour named is true. */
static int
byol_clock_synced(void *arg)
{
	struct timex	tx;

	memset(&tx, 0, sizeof(tx));
	return (adjtimex(&tx) != -1 && (tx.status & STA_UNSYNC) == 0);
}

/* A child's end: tt_byol_wait's ppoll woken, nothing more. */
static void
byol_child(int sig)
{
}

static int
byol_quitting(void *arg)
{
	return (*front->quit != 0);
}

/* The store, opened at the start: a copy of its fd, the caller's. */
static int
byol_store_open(void *arg)
{
	return (fcntl(store_fd, F_DUPFD_CLOEXEC, 0));
}

/*
 * The store's one time (doc/design-timemachine.md): a dom0's is its
 * directory's, given back to every image so none tells which world was
 * used.  byol's has one world: its directory's time, nothing stamped.
 */
static int
byol_store_one(void *arg, time_t *t)
{
	struct stat	st;

	if (fstat(store_fd, &st) != 0)
		return (-1);
	*t = st.st_mtime;
	return (0);
}

static void
byol_none(void *arg)
{
}

static int
byol_yes(void *arg)
{
	return (1);
}

/* The record is under no key that changes: nothing to seal again. */
static int
byol_reseal(void *arg, int dfd, const char *dir)
{
	return (0);
}

static int
byol_adopt(void *arg, int dfd, const char *dir, const char *label)
{
	return (0);
}

/* No image keyed apart: the root, the one image, is keyed as a home. */
static int
byol_key_none(void *arg, const char *image, uint8_t *out, size_t len)
{
	return (-1);
}

/* The root's key, its home key: the one image there is. */
static int
byol_home_key(void *arg, const char *image, uint8_t *out, size_t len)
{
	if (len != ROOT_KEY_LEN)
		return (-1);
	memcpy(out, root_key, len);
	return (0);
}

static size_t
byol_world(void *arg, const struct keys_place_rec *rec, const uint8_t *key,
    uint64_t gen, uint8_t *out, size_t cap)
{
	return (0);
}

/*
 * A record's screen hash: dom0's re-wraps a place's header when its
 * screen password changes (at an unlock).  byol has no screen password
 * and no unlock, so the place's password stands alone: zeros, one hash.
 */
static int
byol_screen_hash(void *arg, uint8_t *out, size_t len)
{
	memset(out, 0, len);
	return (0);
}

/* The fronts are root's alone (ttd's socket, tt's own check): no password. */
static int
byol_screen_check(void *arg, const char *pass, int *throttled)
{
	*throttled = 0;
	return (1);
}

/* A point mounts in the box's own namespace, at /points/<hour>. */
static int
byol_session_ns(void *arg, const char *session)
{
	return (open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC));
}

static const char *
byol_label(void *arg, size_t i, const char **session)
{
	if (i > 0) {
		*session = NULL;
		return (NULL);
	}
	*session = BYOL_SESSION;
	return (SESSION_STORE_ROOT_IMG);
}

/*
 * A network place's way: the front's (net_up), none busy; with none, no
 * job runs and libtt says so once.
 */
static int
byol_vm_net(void *arg, uint32_t kind, int reach, int *busy, int *wait)
{
	*busy = *wait = 0;
	return (tm_place_net(kind, front->net_up == NULL || front->net_up(),
	    SESSION_REACH_FULL));
}

static pid_t
byol_vm_start(void *arg, int dfd, int pfd, int reach, uint32_t kind,
    uint32_t place, int *bus)
{
	*bus = -1;
	if (front->no_copy != NULL) {
		warnx("place: %s: no copy", front->no_copy);
		return (-1);
	}
	return (front->place_start(dfd, pfd, reach, kind, place, bus));
}

static void
byol_vm_end(void *arg)
{
	front->place_end();
}

/* The place's half reaped: one whose job's child never ran ends here. */
static void
byol_vm_reaped(void *arg, int child)
{
	if (!child)
		byol_vm_end(arg);
}

/*
 * The store under 1% free: the root before a rollback goes, as every
 * point then does.  A staged one stays: the ESP has its kernels.
 */
static int
byol_store_full(void *arg)
{
	if (unlinkat(store_fd, SESSION_STORE_ROOT_PREV, 0) != 0)
		return (0);
	/* syncfs: XFS frees its blocks (inodegc) before the room is read. */
	(void)syncfs(store_fd);
	warnx("the store under 1%% free: the root before the rollback "
	    "deleted");
	return (1);
}

/* The FITRIM's time: no point or mount starts under it. */
static int
byol_holds(void *arg)
{
	return (trim_pid != -1);
}

static struct tt_host	byol_host = {
	.locked = 1,
	.now_ms = byol_now_ms,
	.clock_synced = byol_clock_synced,
	.quitting = byol_quitting,
	.store_open = byol_store_open,
	.store_one = byol_store_one,
	.store_put = byol_none,
	.keys_ready = byol_yes,
	.record = tt_plain_record,
	.record_put = tt_plain_record_put,
	.record_reseal = byol_reseal,
	.record_scratch = tt_plain_scratch,
	.dir = tt_plain_dir,
	.adopt = byol_adopt,
	.image_key = byol_key_none,
	.home_key = byol_home_key,
	.world = byol_world,
	.screen_hash = byol_screen_hash,
	.screen_check = byol_screen_check,
	.session_ns = byol_session_ns,
	.store_full = byol_store_full,
	.label = byol_label,
	.vm_net = byol_vm_net,
	.vm_start = byol_vm_start,
	.vm_reaped = byol_vm_reaped,
	.vm_end = byol_vm_end,
	.hold = byol_holds,
};

void *
tt_byol_secret(size_t len)
{
	void	*p;

	if ((p = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) == MAP_FAILED) {
		warn("a secret's page");
		return (NULL);
	}
	if (mlock(p, len) != 0 || madvise(p, len, MADV_DONTDUMP) != 0 ||
	    madvise(p, len, MADV_WIPEONFORK) != 0) {
		warn("a secret's page");
		(void)munmap(p, len);
		return (NULL);
	}
	return (p);
}

/*
 * The directory the root (dev) is mounted at, opened: a byol's /, a
 * test's own.  -1 (said) when none is.
 */
static int
byol_root_dir(dev_t dev)
{
	char	dir[PATH_MAX];
	int	fd = -1;

	if (dom0_mount_of(dev, dir, sizeof(dir)) == 0)
		fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		warnx("the root is not mounted: no FITRIM");
	return (fd);
}

/*
 * The store, and the root as libtt's one home: its dm-crypt's name (a
 * point's suspend, dom0's), its image's fd (the clone's source), node
 * and key (root_key).  0, or -1 said.
 */
static int
byol_root(struct dmcrypt *dc, struct tt_dev *d)
{
	struct stat	st;

	memset(dc, 0, sizeof(*dc));
	dc->img_fd = dc->loop_fd = dc->loop_nr = -1;
	(void)strlcpy(dc->name, SESSION_STORE_NAME SESSION_STORE_ROOT_SUFFIX,
	    sizeof(dc->name));
	(void)strlcpy(dc->node, SESSION_STORE_ROOTDEV, sizeof(dc->node));
	if ((store_fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || (dc->img_fd = openat(store_fd,
	    SESSION_STORE_ROOT_IMG, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    stat(SESSION_STORE_ROOTDEV, &st) != 0 || !S_ISBLK(st.st_mode)) {
		warn("the store, the root's image or its device");
		return (-1);
	}
	dc->dev = st.st_rdev;
	if ((root_key = tt_byol_secret(ROOT_KEY_LEN)) == NULL)
		return (-1);
	if (dmcrypt_key_read(dc->name, root_key, ROOT_KEY_LEN) != 0) {
		warnx("the root's key is not in its mapping");
		return (-1);
	}
	root_fd = byol_root_dir(st.st_rdev);
	memset(d, 0, sizeof(*d));
	d->slot = 0;
	d->session = BYOL_SESSION;
	d->label = SESSION_STORE_ROOT_IMG;
	d->dc = dc;
	d->qz_fd = -1;
	return (0);
}

struct tt *
tt_byol_open(const struct tt_byol *b)
{
	struct sigaction	 sa;
	struct tt_dev		 d;
	struct tt		*t;

	front = b;
	byol_host.on_demand = b->on_demand;
	/* The disk key and place passwords: in no page out and no core. */
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
		warn("mlockall");
		return (NULL);
	}
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
		warn("not dumpable");
		return (NULL);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = byol_child;
	sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
	(void)sigemptyset(&sa.sa_mask);
	if (sigaction(SIGCHLD, &sa, NULL) != 0) {
		warn("sigaction SIGCHLD");
		return (NULL);
	}
	/* Off until the record's switch says on (tt on); off holds none. */
	if ((t = tt_new(&byol_host, 0)) == NULL) {
		warnx("no memory for time travel");
		return (NULL);
	}
	tt_off_none(t);
	if (byol_root(&root_dc, &d) != 0 || tt_home_add(t, &d) != 0) {
		if (root_key != NULL)
			explicit_bzero(root_key, ROOT_KEY_LEN);
		warnx("the root is not a store's image: no time travel");
		return (NULL);
	}
	return (t);
}

/*
 * The FITRIM's child: the root's mount at 3, nothing else of the host's.
 * It says its end.  No return.
 */
static void __attribute__((__noreturn__))
byol_trim_run(void)
{
	struct fstrim_range	r;
	time_t			a = time(NULL);

	if ((root_fd != 3 && dup2(root_fd, 3) != 3) ||
	    prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
		warn("FITRIM: child");
		_exit(1);
	}
	closefrom(4);
	memset(&r, 0, sizeof(r));
	r.len = UINT64_MAX;
	if (ioctl(3, FITRIM, &r) != 0) {
		warn("the root's FITRIM");
		_exit(1);
	}
	warnx("the root's FITRIM: %llu MiB of free space trimmed in %lld s",
	    (unsigned long long)(r.len >> 20), (long long)(time(NULL) - a));
	_exit(0);
}

/*
 * The root's FITRIM due (the front's, trim): once an hour, after the
 * hour's point (tt_idle), when no mount runs and the host is not ending.
 * 1, or 0.
 */
static int
byol_trim_due(const struct tt *t)
{
	return (front->trim && trim_pid == -1 && root_fd >= 0 &&
	    time(NULL) / 3600 != trim_hour && !*front->quit && tt_idle(t));
}

/*
 * The root's FITRIM (decision 12): what the root deleted goes back to
 * the store, unless a point holds it.  It runs in a child, reaped by
 * byol_reap, the space check at its end; while it runs libtt holds its
 * images (byol_holds).
 */
static void
byol_trim(void)
{
	trim_hour = time(NULL) / 3600;
	if ((trim_pid = fork()) == 0)
		byol_trim_run();
	if (trim_pid == -1)
		warn("the root's FITRIM: fork");
}

/* A point of the status mounted: 1, or 0. */
static int
byol_mounted(const struct helper_tm_status *st)
{
	uint32_t	i;

	for (i = 0; i < st->npoints && i < HELPER_TM_POINTS; i++)
		if (st->mounted[i])
			return (1);
	return (0);
}

/*
 * The newest copy's age, hour its name ("" none): a place that stopped
 * taking copies says so, whatever its last job said.
 */
static void
byol_say_age(FILE *f, const char *hour)
{
	time_t		t;
	long long	h;

	if (hour[0] == '\0' || points_hour_parse(hour, &t) != 0)
		return;
	h = ((long long)time(NULL) - (long long)t) / 3600;
	if (h < 0)
		h = 0;
	if (h < 48)
		fprintf(f, "  newest copy %lld hour%s old\n", h, h == 1 ? "" :
		    "s");
	else
		fprintf(f, "  newest copy %lld days old\n", h / 24);
}

/*
 * The place, as dom0's F11 words it (place_kind_name, place_state_word,
 * place_code_name): its kind and where, its newest copy, its state and
 * its last job's end; with none, the disks the box admitted, one of
 * which tt place takes.
 */
static void
byol_say_place(FILE *f, const struct helper_tm_status *st)
{
	const struct helper_disk_place	*p = &st->place;
	uint32_t			 i;

	if (p->kind == 0) {
		fprintf(f, "place: none\n");
		for (i = 0; i < st->ndisks && i < HELPER_TM_DISKS; i++)
			fprintf(f, "  disk %s  %llu GiB\n", st->disks[i].name,
			    (unsigned long long)(st->disks[i].bytes >> 30));
		return;
	}
	fprintf(f, "place: %s %s, newest copy %s\n", place_kind_name(p->kind),
	    p->dev[0] != '\0' ? p->dev : p->addr,
	    p->last[0] != '\0' ? p->last : "none");
	if (front->no_copy != NULL)
		fprintf(f, "  no copies: %s\n", front->no_copy);
	byol_say_age(f, p->last);
	fprintf(f, "  %s\n", place_state_word(p));
	if (p->state == HELPER_PLACE_DONE)
		fprintf(f, "  last job: %s\n", place_code_name((int)p->code));
	if (p->free != 0)
		fprintf(f, "  %llu GiB free\n",
		    (unsigned long long)(p->free >> 30));
}

/* The points, a line each: the hour, its bytes, mounted or not. */
static void
byol_say_status(FILE *f, const struct helper_tm_status *st)
{
	char		hour[POINTS_HOUR_LEN + 1];
	uint32_t	i;

	fprintf(f, "time travel: %s\n", st->on ? "on" : "off");
	fprintf(f, "store: %llu MiB, %llu MiB free\n",
	    (unsigned long long)(st->store_size >> 20),
	    (unsigned long long)(st->store_free >> 20));
	fprintf(f, "points: %u\n", st->npoints);
	for (i = 0; i < st->npoints && i < HELPER_TM_POINTS; i++) {
		if (points_hour((time_t)st->hours[i], hour) != 0)
			(void)strlcpy(hour, "?", sizeof(hour));
		fprintf(f, "  %s  %llu MiB%s\n", hour,
		    (unsigned long long)(st->bytes[i] >> 20),
		    st->mounted[i] ? "  mounted" : "");
	}
	byol_say_place(f, st);
	if (st->make_why[0] != '\0')
		fprintf(f, "%s\n", st->make_why);
}

/*
 * A command's answer: "ok" or "refused: why" last.  count a delete's, hour
 * a mount's or an unmount's.  0, or -1.
 */
static int
byol_set(FILE *f, struct tt *t, uint32_t mode, uint32_t count, time_t hour)
{
	char		 none[1] = "";
	const char	*why = NULL;

	if (tt_set(t, BYOL_SESSION, 0, mode, count, 0, hour, "", none, NULL,
	    &why) != 0) {
		fprintf(f, "refused: %s\n", why != NULL ? why : "?");
		return (-1);
	}
	return (0);
}

/*
 * tt back: hour's point staged as the next boot's root, or with hour 0
 * the root before a rollback (tt back undo), both through libtt's
 * tt_stage, which marks it for swm-exchange.  0, or -1 said.
 */
static int
byol_back(FILE *f, struct tt *t, time_t hour)
{
	const char	*why;
	int		 rc;

	if (hour != 0)
		rc = tt_point_stage(t, BYOL_SESSION, hour, store_fd,
		    SESSION_STORE_ROOT_NEXT, SESSION_STORE_BACK_XATTR, &why);
	else if ((rc = tt_stage(store_fd, SESSION_STORE_ROOT_PREV, store_fd,
	    SESSION_STORE_ROOT_NEXT, SESSION_STORE_BACK_XATTR, &why)) != 0 &&
	    faccessat(store_fd, SESSION_STORE_ROOT_PREV, F_OK,
	    AT_SYMLINK_NOFOLLOW) != 0)
		why = "no root before a rollback to go back to";
	if (rc != 0)
		fprintf(f, "refused: %s\n", why);
	return (rc);
}

/*
 * arg a disk, its name (sdX) or a path to its node (/dev/sdX,
 * /dev/disk/by-id/...), its device number into *dev: libtt's make takes
 * it only when it is one the box admitted (a USB disk, its own O_EXCL
 * open).  0, or -1 said.
 */
static int
byol_disk(FILE *f, const char *arg, dev_t *dev)
{
	struct stat	 st;
	char		 p[PATH_MAX];

	if (strchr(arg, '/') != NULL ? realpath(arg, p) == NULL ||
	    strncmp(p, "/dev/", 5) != 0 : arg[0] == '\0' ||
	    strchr(arg, '.') != NULL || (size_t)snprintf(p, sizeof(p),
	    "/dev/%s", arg) >= sizeof(p)) {
		fprintf(f, "refused: %s: not a disk\n", arg);
		return (-1);
	}
	if (stat(p, &st) != 0 || !S_ISBLK(st.st_mode)) {
		fprintf(f, "refused: %s: not a disk\n", arg);
		return (-1);
	}
	*dev = st.st_rdev;
	return (0);
}

/*
 * tt place: a USB disk, or a network place (place_net_parse: nfs:...,
 * smb://...), made the place by libtt's make, pass its password, cred an
 * SMB account's (both wiped by tt_set).  0, or -1 said.
 */
static int
byol_place(FILE *f, struct tt *t, const char *where, char *pass, char *cred)
{
	const char	*why = NULL, *path = "";
	char		 addr[KEYS_PLACE_ADDR_MAX], user[KEYS_PLACE_USER_MAX];
	uint32_t	 kind;
	dev_t		 dev = 0;
	int		 r;

	if (pass == NULL || pass[0] == '\0') {
		fprintf(f, "refused: no password\n");
		return (-1);
	}
	/* Its kind alone: a disk is the host's to check, an address libtt's. */
	r = place_net_parse(where, "", &kind, addr, sizeof(addr), user,
	    sizeof(user), &why);
	if (r < 0) {
		fprintf(f, "refused: %s: %s\n", where, why);
		return (-1);
	}
	if (r == 0)
		path = where;
	else if (byol_disk(f, where, &dev) != 0)
		return (-1);
	if (tt_set(t, BYOL_SESSION, 0, HELPER_TM_PLACE, 0, (uint64_t)dev, 0,
	    path, pass, cred, &why) != 0) {
		fprintf(f, "refused: %s\n", why != NULL ? why : "?");
		return (-1);
	}
	return (0);
}

/*
 * tt umount: a point this libtt mounted closed by it (HELPER_TM_CLOSE);
 * one an earlier host mounted (the bare tt's last run, its map's removal
 * deferred) evicted (tt_point_evict).  0, or -1 said.
 */
static int
byol_umount(FILE *f, struct tt *t, const struct helper_tm_status *st,
    const char *arg, time_t hour)
{
	struct stat	sb;
	char		p[PATH_MAX];
	uint32_t	i;

	for (i = 0; i < st->npoints && i < HELPER_TM_POINTS; i++)
		if ((time_t)st->hours[i] == hour && st->mounted[i]) {
			if (byol_set(f, t, HELPER_TM_CLOSE, 0, hour) != 0)
				return (-1);
			fprintf(f, "ok: unmounting " SESSION_POINTS_ROOT
			    "/%s\n", arg);
			return (0);
		}
	(void)snprintf(p, sizeof(p), SESSION_POINTS_ROOT "/%s", arg);
	if (stat(p, &sb) != 0) {
		fprintf(f, "refused: %s: not mounted\n", p);
		return (-1);
	}
	if (tt_point_evict(t, BYOL_SESSION, hour) != 0 || stat(p, &sb) == 0) {
		fprintf(f, "refused: %s: not unmounted\n", p);
		return (-1);
	}
	fprintf(f, "ok: %s unmounted\n", p);
	return (0);
}

/* arg an hour (YYYYMMDDTHHZ) into *hour: 0, or -1 said. */
static int
byol_hour(FILE *f, const char *arg, time_t *hour)
{
	if (points_hour_parse(arg, hour) == 0)
		return (0);
	fprintf(f, "refused: %s: not an hour (YYYYMMDDTHHZ)\n", arg);
	return (-1);
}

int
tt_byol_do(struct tt *t, FILE *f, char *cmd, char *pass, char *cred)
{
	static struct helper_tm_status	st;
	char				*arg;
	time_t				 hour;
	int				 rc = -1;

	if ((arg = strchr(cmd, ' ')) != NULL)
		*arg++ = '\0';
	memset(&st, 0, sizeof(st));
	tt_status(t, BYOL_SESSION, 0, &st);
	if (arg == NULL && strcmp(cmd, "status") == 0) {
		byol_say_status(f, &st);
		rc = 0;
	} else if (arg == NULL && strcmp(cmd, "on") == 0) {
		if ((rc = byol_set(f, t, HELPER_TM_ON, 0, 0)) == 0)
			fprintf(f, "ok: time travel on\n");
	} else if (arg == NULL && strcmp(cmd, "off") == 0) {
		/* The switch; its points go at a tick (tt_off_none). */
		if ((rc = byol_set(f, t, HELPER_TM_OFF, 0, 0)) == 0)
			fprintf(f, "ok: time travel off, its %u points "
			    "deleted %s\n", st.npoints, byol_mounted(&st) ?
			    "once its point is unmounted" : !tt_idle(t) ?
			    "once the point or copy running ends" : "now");
	} else if (arg != NULL && strcmp(cmd, "mount") == 0) {
		if ((rc = byol_hour(f, arg, &hour)) == 0 &&
		    (rc = byol_set(f, t, HELPER_TM_OPEN, 0, hour)) == 0)
			fprintf(f, "ok: mounting it at " SESSION_POINTS_ROOT
			    "/%s\n", arg);
	} else if (arg != NULL && strcmp(cmd, "umount") == 0) {
		if ((rc = byol_hour(f, arg, &hour)) == 0)
			rc = byol_umount(f, t, &st, arg, hour);
	} else if (arg != NULL && strcmp(cmd, "back") == 0 &&
	    strcmp(arg, "undo") == 0) {
		if ((rc = byol_back(f, t, 0)) == 0)
			fprintf(f, "ok: the next boot boots the root as it was "
			    "before the rollback\n");
	} else if (arg != NULL && strcmp(cmd, "back") == 0) {
		if ((rc = byol_hour(f, arg, &hour)) == 0 &&
		    (rc = byol_back(f, t, hour)) == 0)
			fprintf(f, "ok: the next boot boots the point %s; the "
			    "root now kept as the one before (tt back undo)\n",
			    arg);
	} else if (arg != NULL && strcmp(cmd, "place") == 0) {
		if ((rc = byol_place(f, t, arg, pass, cred)) == 0)
			fprintf(f, "ok: making the place at %s; tt status says "
			    "when it is made\n", arg);
	} else if (arg == NULL && strcmp(cmd, "take") == 0) {
		if ((rc = byol_set(f, t, HELPER_TM_TAKE, 0, 0)) == 0)
			fprintf(f, "ok: a point is being taken\n");
	} else if (arg == NULL && strcmp(cmd, "delete") == 0) {
		if (st.npoints == 0)
			fprintf(f, "refused: no points to delete\n");
		else if ((rc = byol_set(f, t, HELPER_TM_DELETE, st.npoints,
		    0)) == 0)
			fprintf(f, "ok: %u points deleted\n", st.npoints);
	} else
		fprintf(f, "refused: %s%s%s?\n", cmd, arg != NULL ? " " : "",
		    arg != NULL ? arg : "");
	return (rc);
}

int
tt_byol_lock(void)
{
	int	fd;

	/*
	 * Never closed: the lock is the process's until it ends, and every
	 * job child's (tt_host lock_fd) until it ends too.
	 */
	if ((fd = open(TT_LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) < 0 ||
	    flock(fd, LOCK_EX | LOCK_NB) != 0) {
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	byol_host.lock_fd = fd;
	return (0);
}

void
tt_byol_points(int fresh)
{
	struct statfs	sf;

	/* An earlier host's: libtt knows none, and reaps their maps. */
	while (fresh && umount2(SESSION_POINTS_ROOT, MNT_DETACH) == 0)
		warnx("an earlier " SESSION_POINTS_ROOT " detached");
	if (fresh && errno != EINVAL && errno != ENOENT)
		warn(SESSION_POINTS_ROOT " left as it was");
	if (!fresh && statfs(SESSION_POINTS_ROOT, &sf) == 0 &&
	    sf.f_type == TMPFS_MAGIC)
		return;
	if (session_points_mount() != 0)
		warn(SESSION_POINTS_ROOT ": no point mounts");
}

int
tt_byol_place_ok(struct tt *t)
{
	struct helper_disk_place	p;

	memset(&p, 0, sizeof(p));
	tt_place_status(t, BYOL_SESSION, 0, &p);
	if (p.kind == 0 || p.state != HELPER_PLACE_DONE)
		return (0);
	switch (p.code) {
	case PLACE_COPIED:
	case PLACE_SCRUBBED:
	case PLACE_SKIPPED:
	case PLACE_EXISTS:
	case PLACE_MADE:
	case PLACE_ADOPTED:
		return (0);
	}
	return (-1);
}

int
tt_byol_hour_taken(struct tt *t)
{
	static struct helper_tm_status	st;
	time_t				now = time(NULL);

	memset(&st, 0, sizeof(st));
	tt_status(t, BYOL_SESSION, 0, &st);
	return (st.npoints > 0 && (time_t)st.hours[0] == now - now % 3600);
}

/*
 * Each child ended reaped: libtt's, or the FITRIM's.  How many, 0 none.
 */
static int
byol_reap(struct tt *t)
{
	pid_t	pid;
	int	status, n = 0;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		n++;
		if (pid != trim_pid) {
			(void)tt_reaped(t, pid, status);
			continue;
		}
		trim_pid = -1;
		/* What it gave back counted before the 1% rule's next. */
		tt_room_due(t);
		if (WIFSIGNALED(status))
			warnx("the root's FITRIM: signal %d",
			    WTERMSIG(status));
	}
	return (n);
}

int
tt_byol_wait(struct tt *t, struct pollfd *fds, nfds_t nfds, uint64_t by_ms)
{
	struct timespec	 ts, *tsp = NULL;
	sigset_t	 stop, open;
	uint64_t	 now = tt_byol_now_ms(), next = tt_next_ms(t);
	int		 n = 0;

	if (by_ms != 0 && by_ms < next)
		next = by_ms;
	if (byol_trim_due(t))
		next = now;
	if (next != UINT64_MAX) {
		next = next > now ? next - now : 0;
		ts.tv_sec = (time_t)(next / 1000);
		ts.tv_nsec = (long)(next % 1000) * 1000000;
		tsp = &ts;
	}
	nfds += (nfds_t)tt_fds(t, fds + nfds, TT_FDS);
	/*
	 * Blocked from the reap to ppoll: a child's end or a stop between
	 * them is not missed.  Open again for the tick, so its children
	 * start with the mask they always had (a mask outlives execve).
	 */
	(void)sigemptyset(&stop);
	(void)sigaddset(&stop, SIGCHLD);
	(void)sigaddset(&stop, SIGTERM);
	(void)sigaddset(&stop, SIGINT);
	(void)sigprocmask(SIG_BLOCK, &stop, &open);
	if (byol_reap(t) == 0 && (closing || !*front->quit) &&
	    (n = ppoll(fds, nfds, tsp, &open)) < 0 && errno != EINTR)
		warn("ppoll");
	(void)sigprocmask(SIG_SETMASK, &open, NULL);
	tt_tick(t);
	if (byol_trim_due(t))
		byol_trim();
	return (n);
}

void
tt_byol_close(struct tt *t)
{
	struct pollfd	pfd[TT_FDS];
	uint64_t	by = tt_byol_now_ms() + BYOL_END_MS;

	closing = 1;
	tt_ending(t);
	/* Its pid is ours until reaped: the kill reaches the FITRIM. */
	if (trim_pid != -1)
		(void)kill(trim_pid, SIGKILL);
	while ((!tt_idle(t) || trim_pid != -1) && tt_byol_now_ms() < by)
		(void)tt_byol_wait(t, pfd, 0, by);
	tt_stop(t);
	if (root_key != NULL)
		explicit_bzero(root_key, ROOT_KEY_LEN);
}
