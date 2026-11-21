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
 * test_libtt_root -- two homes for real, through libtt's API with the
 * fake host (doc/design-libtt.md, decision 2): a store on a loop XFS with
 * reflink, in a mount namespace of the test's, sessions a and b each a
 * home image in it mapped by dmcrypt_open with an XFS mounted, and each a
 * mount namespace of its own with /points.  Each home gets its hour's
 * point, in its directory alone, its blocks the home's; a point mounts in
 * its own session and no other at /points/<hour>, both at once, each
 * read-only with its own files, the point's bytes as they were; six of
 * a session's mounted at once, no limit, each mapped; one mounted again
 * refused; a page (signals landing in its wait) and a look read the
 * session's own; an unmount takes that one and leaves the rest; a delete
 * takes one home's points and leaves the other's.  At
 * the end no mapping, mount or loop.
 * Root, mkfs.xfs and the dm-crypt target, or SKIP (FAIL_ON_SKIP=1 in
 * check-root).  As root it runs under e2e_watch.
 */

#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/session.h"	/* SESSION_POINTS_* */

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <linux/fs.h>
#include <linux/loop.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "e2e.h"
#include "libtt_host.h"
#include "lib/libsession/qz.h"
#include "tally.h"

#include <sys/socket.h>
#include <sys/xattr.h>

#define WATCHDOG_S	300
#define WAIT_MS		60000
#define MOUNT_MORE	8	/* a's older points: ten mounted at once */
#define RIG_UID		20000	/* the session's user */
#define RIG_SHARE_GID	20100	/* the share's group: a in it */
/* The asserts after the rig: what a skip of the rig stands for. */
#define RIG_ASSERTS	36
/* Where a VM's fake guest writes its marks, past its file system's data. */
#define QZ_FROZEN_OFF	(450LL << 20)
#define QZ_THAWED_OFF	(QZ_FROZEN_OFF + 4096)

/* One session: its home, mounted and mapped, and its namespace's holder. */
struct home {
	const char	*session;
	char		 mnt[3 * PATH_MAX], ns[3 * PATH_MAX];
	char		 img[3 * PATH_MAX], node[64];
	char		 dir[KEYS_TT_DIR_LEN + 1];
	struct dmcrypt	 dc;
	int		 mapped, mounted, added;
	pid_t		 holder;
	/* A VM's: its quiesce pair, its fake guest, the guest's hello. */
	int		 vm, hello, qz[2];
	int		 root;	/* a container's root, its label's points */
	pid_t		 guest;
};

static char		 dir[PATH_MAX], store[2 * PATH_MAX];
static char		 simg[2 * PATH_MAX];
static uint8_t		 key[KEYS_HOME_KEY_LEN];
/*
 * v and w VM sessions' disks: mapped, their file systems never mounted
 * here; v's guest says hello and quiesces, w's would but never says it.
 * r a container's root (doc/design-points-later.md, D): mounted
 * read-only, its points in its label's directory, "root:r".
 */
static struct home	 homes[6] = { { .session = "a", .holder = -1 },
			    { .session = "b", .holder = -1 },
			    { .session = TT_SHARE, .holder = -1 },
			    { .session = "v", .holder = -1, .vm = 1, .hello = 1,
			    .qz = { -1, -1 }, .guest = -1 },
			    { .session = "w", .holder = -1, .vm = 1,
			    .qz = { -1, -1 }, .guest = -1 },
			    { .session = "r", .holder = -1, .root = 1,
			    .qz = { -1, -1 }, .guest = -1 } };
/* Each one's slot in libtt: the share's past the sessions', a root's past. */
static const int	 slots[6] = { 0, 1, TT_SHARE_SLOT, 2, 3,
			    TT_ROOT_SLOT(0) };
#define NHOMES		(int)(sizeof(homes) / sizeof(homes[0]))

static int
host_key(void *arg, const char *image, uint8_t *out, size_t len)
{
	if (len != sizeof(key))
		return (-1);
	memcpy(out, key, len);
	return (0);
}

/* The session's namespace, as the monitor opens its child's. */
static int
host_ns(void *arg, const char *session)
{
	char	p[64];
	int	i;

	for (i = 0; i < 2; i++)
		if (strcmp(homes[i].session, session) == 0) {
			(void)snprintf(p, sizeof(p), "/proc/%d/ns/mnt",
			    (int)homes[i].holder);
			return (open(p, O_RDONLY | O_CLOEXEC));
		}
	return (-1);
}

/* 1: the box is going down (tt_host's quitting): a last point owed. */
static int	quitting;

static int
host_quitting(void *arg)
{
	return (quitting);
}

/* 1: the next open child dies at its first step in the session. */
static int	kill_open;

/* The open child's step: killed there when asked (kill_open). */
static void
host_open_step(void *arg, const char *step)
{
	if (kill_open)
		(void)raise(SIGKILL);
}

/* 1 when h's session's /points is read-only, as it is but in an open. */
static int
points_ro(const struct home *h)
{
	struct statvfs	sv;
	char		p[64];

	(void)snprintf(p, sizeof(p), "/proc/%d/root%s", (int)h->holder,
	    SESSION_POINTS_ROOT);
	return (statvfs(p, &sv) == 0 && (sv.f_flag & ST_RDONLY) != 0);
}

/* Run argv, its output away; its exit status, or -1. */
/* path to a free loop device; its fd (held), its name in dev. */
static int
loop_on(const char *path, char *dev, size_t len)
{
	int	ffd, nr, lfd = -1;

	/* libsession's, which takes again a loop another took (EBUSY). */
	if ((ffd = open(path, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if (dmcrypt_loop_attach(ffd, 0, &nr, &lfd) != 0)
		lfd = -1;
	(void)close(ffd);
	if (lfd >= 0)
		(void)snprintf(dev, len, "/dev/loop%d", nr);
	return (lfd);
}

/* name in h's home, text its bytes, on the disk.  0, or -1. */
static int
put(const struct home *h, const char *name, const char *text)
{
	char	p[4 * PATH_MAX];
	ssize_t	n = (ssize_t)strlen(text);
	int	fd, ok;

	(void)snprintf(p, sizeof(p), "%s/%s", h->mnt, name);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0)
		return (-1);
	ok = write(fd, text, (size_t)n) == n && fsync(fd) == 0;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/*
 * name in h's home owned by uid and gid, mode: a file holding text, or,
 * text NULL, a directory.  0, or -1.
 */
static int
put_group(const struct home *h, const char *name, const char *text,
    uid_t uid, gid_t gid, mode_t mode)
{
	char	p[4 * PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", h->mnt, name);
	if (text == NULL ? mkdir(p, mode) != 0 : put(h, name, text) != 0)
		return (-1);
	return (chown(p, uid, gid) == 0 && chmod(p, mode) == 0 ? 0 : -1);
}

static int
put_owned(const struct home *h, const char *name, const char *text,
    uid_t uid, mode_t mode)
{
	return (put_group(h, name, text, uid, uid, mode));
}

/* The session's own root: a tmpfs, /points a read-only tmpfs in it. */
static pid_t
holder(struct home *h)
{
	char	p[4 * PATH_MAX], o[64], c;
	pid_t	pid;
	int	cv[2];

	if (pipe(cv) != 0 || mkdir(h->ns, 0700) != 0)
		return (-1);
	if ((pid = fork()) != 0) {
		(void)close(cv[1]);
		if (pid > 0 && read(cv[0], &c, 1) != 1) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, NULL, 0);
			pid = -1;
		}
		(void)close(cv[0]);
		return (pid);
	}
	(void)close(cv[0]);
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", h->ns, "tmpfs", 0, "mode=0755") != 0)
		_exit(1);
	/* /points as mount_points makes it: a tmpfs of its own, ro. */
	(void)snprintf(o, sizeof(o), "mode=0755,size=16k,nr_inodes=%d",
	    SESSION_POINTS_INODES);
	(void)snprintf(p, sizeof(p), "%s%s", h->ns, SESSION_POINTS_ROOT);
	if (mkdir(p, 0755) != 0 || mount("tmpfs", p, "tmpfs", MS_NOSUID |
	    MS_NODEV | MS_NOEXEC, o) != 0)
		_exit(1);
	/* Read-only on the mount, as mount_setattr sets it, not the fs. */
	if (mount(NULL, p, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID |
	    MS_NODEV | MS_NOEXEC, NULL) != 0)
		_exit(1);
	(void)snprintf(p, sizeof(p), "%s/old", h->ns);
	if (mkdir(p, 0700) != 0 || syscall(SYS_pivot_root, h->ns, p) != 0 ||
	    chdir("/") != 0 || umount2("/old", MNT_DETACH) != 0 ||
	    write(cv[1], "x", 1) != 1)
		_exit(1);
	for (;;)
		(void)pause();
}

/* h's home made: an image in the store, mapped, an XFS on it, mounted. */
static int
home_up(struct home *h)
{
	const char	*mk[] = { "mkfs.xfs", "-q", "-f", "-m", "reflink=1",
			    h->node, NULL };
	int		fd;

	(void)snprintf(h->img, sizeof(h->img), "%s/home-%s", store,
	    h->session);
	(void)snprintf(h->mnt, sizeof(h->mnt), "%s/mnt-%s", dir, h->session);
	(void)snprintf(h->ns, sizeof(h->ns), "%s/ns-%s", dir, h->session);
	(void)snprintf(h->node, sizeof(h->node), "/dev/tttest-%s-%d",
	    h->session, (int)getpid());
	char	rn[32];

	(void)snprintf(rn, sizeof(rn), "root:home-%s", h->session);
	if (fh_dir(NULL, h->root ? rn : h->session, h->dir) != 0 ||
	    mkdir(h->mnt, 0700) != 0 ||
	    (fd = open(h->img, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	if (ftruncate(fd, 512LL << 20) != 0 ||
	    pwrite(fd, "LUKS\xba\xbe", 6, 0) != 6 ||
	    dmcrypt_open(fd, key, sizeof(key), DMCRYPT_LUKS2_OFFSET_SECTORS,
	    h->node, NULL, &h->dc) != 0)
		return (-1);
	h->mapped = 1;
	if (e2e_run(mk) != 0)
		return (-1);
	if (h->vm)
		return (0);	/* the VM's: its guest mounts it, not dom0 */
	/* A root is mounted read-only in its session, as here. */
	if (mount(h->node, h->mnt, "xfs", h->root ? MS_RDONLY : 0, NULL) != 0)
		return (-1);
	h->mounted = 1;
	if (h->root)
		return (0);	/* no session of its own here */
	if (h == &homes[2])
		return (0);	/* the share: no session of its own */
	return ((h->holder = holder(h)) > 0 ? 0 : -1);
}

static void	point_path(const struct home *, time_t, char *, size_t);

/* The fake guest's freeze and thaw: a mark through the disk's mapping. */
static int
guest_mark(void *arg, off_t off, const char *what)
{
	const struct home	*h = arg;
	int			 fd, rc;

	if ((fd = open(h->node, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	rc = pwrite(fd, what, 8, off) == 8 && fsync(fd) == 0 ? 0 : -1;
	(void)close(fd);
	return (rc);
}

static int
guest_freeze(void *arg)
{
	return (guest_mark(arg, QZ_FROZEN_OFF, "FROZEN!!"));
}

static int
guest_thaw(void *arg)
{
	return (guest_mark(arg, QZ_THAWED_OFF, "THAWED!!"));
}

/*
 * h's fake guest PID 1, on its quiesce pair's far end: hello when it
 * says one, then the guest's own rules (qz.h) on each message.
 */
static int
guest_up(struct home *h)
{
	struct qz_guest	g;
	struct qz_msg	in, out;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, h->qz) != 0 ||
	    (h->guest = fork()) < 0)
		return (-1);
	if (h->guest > 0) {
		(void)close(h->qz[1]);
		h->qz[1] = -1;
		return (0);
	}
	(void)close(h->qz[0]);
	memset(&g, 0, sizeof(g));
	g.freeze = guest_freeze;
	g.thaw = guest_thaw;
	g.arg = h;
	memset(&out, 0, sizeof(out));
	out.op = QZ_HELLO;
	if (h->hello && send(h->qz[1], &out, sizeof(out), 0) != sizeof(out))
		_exit(1);
	while (recv(h->qz[1], &in, sizeof(in), 0) == sizeof(in))
		if (qz_guest_take(&g, &in, 0, &out) &&
		    send(h->qz[1], &out, sizeof(out), 0) != sizeof(out))
			break;
	_exit(0);
}

/*
 * h's point of hour, decrypted: its mark at off is what (8 bytes).  1
 * when so.
 */
static int
point_has(const struct home *h, time_t hour, off_t off, const char *what)
{
	struct dmcrypt	dc;
	char		p[3 * PATH_MAX], node[64], got[8];
	int		fd, dfd, ok = 0;

	point_path(h, hour, p, sizeof(p));
	(void)snprintf(node, sizeof(node), "/dev/tttest-pt-%d", (int)getpid());
	if ((fd = open(p, O_RDWR | O_CLOEXEC)) < 0)
		return (0);
	if (dmcrypt_open(fd, key, sizeof(key), DMCRYPT_LUKS2_OFFSET_SECTORS,
	    node, NULL, &dc) != 0) {
		(void)close(fd);
		return (0);
	}
	if ((dfd = open(node, O_RDONLY | O_CLOEXEC)) >= 0) {
		ok = pread(dfd, got, sizeof(got), off) == sizeof(got) &&
		    memcmp(got, what, sizeof(got)) == 0;
		(void)close(dfd);
	}
	(void)dmcrypt_close(&dc);
	(void)unlink(node);
	return (ok);
}

/* h's point of hour's quiesce mark: "clean", "crash" or "" none. */
static void
point_mark(const struct home *h, time_t hour, char *out, size_t len)
{
	char	p[3 * PATH_MAX];
	ssize_t	n;

	point_path(h, hour, p, sizeof(p));
	n = getxattr(p, POINTS_QZ_XATTR, out, len - 1);
	out[n > 0 ? n : 0] = '\0';
}

/*
 * h in slot, as the monitor adds a home it mapped; share_gid the share's
 * group when the session is in it.
 */
static int
home_add(struct tt *t, struct home *h, int slot, gid_t share_gid)
{
	struct tt_dev	d;

	memset(&d, 0, sizeof(d));
	d.vm = h->vm;
	d.root = h->root;
	d.qz_fd = h->vm ? h->qz[0] : -1;
	d.slot = slot;
	d.session = h->session;
	d.label = strrchr(h->img, '/') + 1;	/* its file in the store */
	d.dc = &h->dc;
	d.reach = 0;
	d.uid = d.gid = RIG_UID;
	d.share_gid = share_gid;
	h->added = tt_home_add(t, &d) == 0;
	return (h->added ? 0 : -1);
}

/* h's point at the hour's path in the store, as out. */
static void
point_path(const struct home *h, time_t hour, char *out, size_t len)
{
	char	n[POINTS_HOUR_LEN + 1];

	(void)points_hour(hour, n);
	(void)snprintf(out, len, "%s/%s/%s/%s", store, POINTS_STORE_DIR,
	    h->dir, n);
}

static int
point_there(const struct home *h, time_t hour)
{
	char	p[3 * PATH_MAX];

	point_path(h, hour, p, sizeof(p));
	return (access(p, F_OK) == 0);
}

/*
 * An earlier hour's point of h, as the child leaves one: h's image
 * reflinked with its file system unmounted, so clean.  0, or -1.
 */
static int
point_seed(struct home *h, time_t hour)
{
	char	p[3 * PATH_MAX];
	int	in, out, ok;

	if (umount(h->mnt) != 0)
		return (-1);
	point_path(h, hour, p, sizeof(p));
	in = open(h->img, O_RDONLY | O_CLOEXEC);
	out = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ok = in >= 0 && out >= 0 && ioctl(out, FICLONE, in) == 0;
	if (in >= 0)
		(void)close(in);
	if (out >= 0)
		(void)close(out);
	if (mount(h->node, h->mnt, "xfs", 0, NULL) != 0)
		return (-1);
	return (ok ? 0 : -1);
}

/* path's bytes summed (FNV-1a), 0 when it does not read. */
static uint64_t
file_sum(const char *path)
{
	static uint8_t	b[1 << 20];
	uint64_t	s = 1469598103934665603ULL;
	ssize_t		n, i;
	int		fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	while ((n = read(fd, b, sizeof(b))) > 0)
		for (i = 0; i < n; i++) {
			s ^= b[i];
			s *= 1099511628211ULL;
		}
	(void)close(fd);
	return (n < 0 ? 0 : s);
}

/*
 * The path name of name in h's session's point of hour, the home's or
 * (share) the share's, mounted at /points/<hour>, in out.
 */
static void
in_session_at(const struct home *h, int share, time_t hour,
    const char *name, char *out, size_t len)
{
	char	hr[POINTS_HOUR_LEN + 1];

	(void)points_hour(hour, hr);
	(void)snprintf(out, len, "/proc/%d/root%s%s/%s/%s", (int)h->holder,
	    SESSION_POINTS_ROOT, share ? "/share" : "", hr, name);
}

/* 1 when name in h's session's point of hour reads as text. */
static int
reads_at(const struct home *h, int share, time_t hour, const char *name,
    const char *text)
{
	char	p[PATH_MAX], b[64];
	ssize_t	n;
	int	fd;

	in_session_at(h, share, hour, name, p, sizeof(p));
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	if (n < 0)
		return (0);
	b[n] = '\0';
	return (strcmp(b, text) == 0);
}

/* 1 when h's session has the point of hour mounted: its directory. */
static int
open_at(const struct home *h, int share, time_t hour)
{
	char	p[PATH_MAX];

	in_session_at(h, share, hour, "", p, sizeof(p));
	p[strlen(p) - 1] = '\0';
	return (access(p, F_OK) == 0);
}

/* 1 when name is in h's session's home point of hour. */
static int
here_at(const struct home *h, time_t hour, const char *name)
{
	char	p[PATH_MAX];

	in_session_at(h, 0, hour, name, p, sizeof(p));
	return (access(p, F_OK) == 0);
}

/* Ticks and reaps, as the monitor's loop, until done(arg) or the time. */
static int
drive(struct tt *t, int (*done)(struct tt *, const void *), const void *arg)
{
	pid_t	pid;
	int	i, status;

	for (i = 0; i < WAIT_MS / 10; i++) {
		while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
			(void)tt_reaped(t, pid, status);
		tt_tick(t);
		if (done(t, arg))
			return (0);
		(void)usleep(10000);
	}
	return (-1);
}

static int
both_points(struct tt *t, const void *arg)
{
	static struct helper_tm_status	s;
	const time_t			*hour = arg;
	int				i;

	for (i = 0; i < NHOMES; i++) {
		/* A root has no status of its own (F11 shows a home's). */
		if (homes[i].root) {
			if (!point_there(&homes[i], *hour))
				return (0);
			continue;
		}
		/* The share's end: in a's view of it. */
		tt_status(t, i != 2 ? homes[i].session : "a", i == 2, &s);
		if (!point_there(&homes[i], *hour) || s.last == 0)
			return (0);
	}
	return (1);
}

/* A request's session and image: the home's (share 0) or the share's. */
struct view {
	const char	*session;
	int		 share;
};

/* A mount or unmount of a session's ended, its word in TM_STATUS. */
static int
open_ended(struct tt *t, const void *arg)
{
	static struct helper_tm_status	s;

	tt_status(t, arg, 0, &s);
	return (s.open != HELPER_TM_OPEN_RUNNING);
}

static int
look_ended(struct tt *t, const void *arg)
{
	static struct helper_tm_status	s;
	const struct view		*v = arg;

	tt_status(t, v->session, v->share, &s);
	return (s.look != HELPER_TM_OPEN_RUNNING);
}

/*
 * Session's point of hour, of its home or (share) the share, mounted
 * (mode HELPER_TM_OPEN) or unmounted (HELPER_TM_CLOSE), and its end.  0,
 * or -1.
 */
/* No point, copy or mount running: a host's ask is not refused busy. */
static int
idle(struct tt *t, const void *arg)
{
	(void)arg;
	return (tt_idle(t));
}

static int
image_mount(struct tt *t, const char *session, int share, uint32_t mode,
    time_t hour)
{
	static struct helper_tm_status	s;
	const char			*why = NULL;
	char				 pass[8] = "";

	/* A point a step before still ending (its guard's end): its end. */
	if (drive(t, idle, NULL) != 0)
		printf("    %s: libtt never idle\n", session);
	if (tt_set(t, session, share, mode, 0, 0, hour, "", pass,
	    NULL, &why) != 0) {
		printf("    %s: %s\n", session, why != NULL ? why : "?");
		return (-1);
	}
	if (drive(t, open_ended, session) != 0)
		return (-1);
	tt_status(t, session, share, &s);
	if (s.open != HELPER_TM_OPEN_DONE)
		printf("    %s: %s\n", session, s.open_why);
	return (s.open == HELPER_TM_OPEN_DONE ? 0 : -1);
}

static int
point_mount(struct tt *t, const struct home *h, time_t hour)
{
	return (image_mount(t, h->session, 0, HELPER_TM_OPEN, hour));
}

static int
point_unmount(struct tt *t, const struct home *h, time_t hour)
{
	return (image_mount(t, h->session, 0, HELPER_TM_CLOSE, hour));
}

/* hour's point in session's status: mounted, and its bytes some. */
static int
status_mounted(struct tt *t, const char *session, int share, time_t hour)
{
	static struct helper_tm_status	s;
	uint32_t			i;

	tt_status(t, session, share, &s);
	for (i = 0; i < s.npoints; i++)
		if (s.hours[i] == (int64_t)hour)
			return (s.mounted[i] && s.bytes[i] > 0);
	return (0);
}

/* One pass of the loop. */
static int
once(struct tt *t, const void *arg)
{
	(void)t;
	(void)arg;
	return (1);
}

/*
 * A page of path in the session's point of hour, mounted, asked for each
 * pass of the loop until it is here (0) or refused (-1); *asked the first
 * ask's answer.
 */
static int
page_of(struct tt *t, const char *session, int share, time_t hour,
    const char *path, struct helper_tm_rows *r, int *asked, const char **why)
{
	int	i, rc = 1;

	*why = NULL;
	for (i = 0; i < WAIT_MS / 10 && rc == 1; i++) {
		rc = tt_list(t, session, share, hour, path, 0, r, why);
		if (i == 0)
			*asked = rc;
		if (rc == 1) {
			(void)drive(t, once, NULL);
			(void)usleep(10000);
		}
	}
	return (rc == 1 ? -1 : rc);
}

static int
page(struct tt *t, const char *session, int share, time_t hour,
    struct helper_tm_rows *r, int *asked)
{
	const char	*why;

	return (page_of(t, session, share, hour, "", r, asked, &why));
}

/* The top page of the session's point of hour, mounted, has name. */
static int
page_has(struct tt *t, const char *session, int share, time_t hour,
    const char *name)
{
	static struct helper_tm_rows	r;
	uint32_t			i;
	int				asked;

	if (page(t, session, share, hour, &r, &asked) != 0)
		return (0);
	for (i = 0; i < r.n; i++)
		if (strcmp(r.row[i].name, name) == 0)
			return (1);
	return (0);
}

/* The versions of path a look of session finds; -1 refused. */
static int
look(struct tt *t, const char *session, int share, const char *path)
{
	static struct helper_tm_status	s;
	struct view			 v = { session, share };
	const char			*why = NULL;
	char				 pass[8] = "";

	if (tt_set(t, session, share, HELPER_TM_LOOK, 0, 0, 0, path, pass, NULL,
	    &why) != 0 || drive(t, look_ended, &v) != 0)
		return (-1);
	tt_status(t, session, share, &s);
	return (s.look == HELPER_TM_OPEN_DONE ? (int)s.nversions : -1);
}

/* F11's n or c of a session ended, its end in TM_STATUS. */
static int
now_ended(struct tt *t, const void *arg)
{
	static struct helper_tm_status	s;

	tt_status(t, arg, 0, &s);
	return (s.now != HELPER_TM_MAKE_RUNNING);
}

static int
gone(struct tt *t, const void *arg)
{
	static struct helper_tm_status	s;

	tt_status(t, arg, 0, &s);
	return (s.npoints == 0);
}

static void
home_down(struct tt *t, struct home *h, int slot)
{
	if (h->added)
		(void)tt_home_gone(t, slot);
	if (h->holder > 0) {
		(void)kill(h->holder, SIGKILL);
		(void)waitpid(h->holder, NULL, 0);
	}
	if (h->mounted)
		(void)umount(h->mnt);
	if (h->mapped)
		(void)dmcrypt_close(&h->dc);
	(void)rmdir(h->ns);
	(void)rmdir(h->mnt);
	(void)unlink(h->node);
}

/* 1: dc's mapping is still there. */
static int
mapped(const struct dmcrypt *dc)
{
	char	sys[64];

	(void)snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u",
	    major(dc->dev), minor(dc->dev));
	return (access(sys, F_OK) == 0);
}

/*
 * A point mapping as a killed child leaves one: under the point prefix,
 * its fds gone with the child, the loop holding the image.  None: name
 * "".
 */
static void
stray_up(struct dmcrypt *dc)
{
	char	img[2 * PATH_MAX], node[2 * PATH_MAX];
	int	fd;

	memset(dc, 0, sizeof(*dc));
	(void)snprintf(img, sizeof(img), "%s/stray.img", dir);
	(void)snprintf(node, sizeof(node), "%s/stray.node", dir);
	if ((fd = open(img, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) < 0)
		return;
	if (ftruncate(fd, 4 << 20) != 0) {
		(void)close(fd);
		return;
	}
	if (dmcrypt_open(fd, key, sizeof(key), 0, node, DMCRYPT_POINT_PREFIX,
	    dc) != 0) {
		memset(dc, 0, sizeof(*dc));
		return;
	}
	(void)close(dc->img_fd);
	(void)close(dc->loop_fd);
	dc->img_fd = dc->loop_fd = dc->loop_nr = -1;
}

/* The stray's mapping, node and image gone, reaped or not. */
static void
stray_down(struct dmcrypt *dc)
{
	char	img[2 * PATH_MAX];

	if (dc->name[0] != '\0' && mapped(dc))
		(void)dmcrypt_close(dc);
	else if (dc->node[0] != '\0')
		(void)unlink(dc->node);
	(void)snprintf(img, sizeof(img), "%s/stray.img", dir);
	(void)unlink(img);
	memset(dc, 0, sizeof(*dc));
}

static int
suite(int argc, char **argv)
{
	static struct helper_tm_status	s;
	struct tt_host			host = fh;
	struct home			*a = &homes[0], *b = &homes[1];
	struct home			*sh = &homes[2], *v = &homes[3];
	struct home			*vw = &homes[4];
	char				 mark[16];
	struct tt			*t = NULL;
	struct stat			st;
	const char			*why = NULL, *step;
	const char			*mk[] = { "mkfs.xfs", "-q", "-f", "-m",
					    "reflink=1", simg, NULL };
	char				self[3 * PATH_MAX], ldev[64];
	char				p[3 * PATH_MAX], pass[8] = "";
	char				opened[128];
	struct dmcrypt			stray;
	time_t				now, hour, prev, day, n_at;
	uint64_t			sum;
	int64_t				un;
	int				lfd = -1, fd, store_on = 0, i, ok;

	(void)argc;
	memset(&stray, 0, sizeof(stray));
	printf("libtt's homes, for real:\n");
	tally_unplanned();
	if (geteuid() != 0 || access("/dev/mapper/control", F_OK) != 0 ||
	    e2e_run((const char *[]){ "mkfs.xfs", "-V", NULL }) != 0)
		tally_skip("needs root, device-mapper and mkfs.xfs");
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		perror("the test's namespace");
		return (1);
	}
	memset(key, 0xc3, sizeof(key));
	(void)snprintf(self, sizeof(self), "%s", argv[0]);
	(void)snprintf(dir, sizeof(dir), "%s/libtt-root.XXXXXX",
	    dirname(self));
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	e2e_state_rig(dir);
	(void)snprintf(simg, sizeof(simg), "%s/store.img", dir);
	(void)snprintf(store, sizeof(store), "%s/store", dir);
	if (mkdir(store, 0700) != 0 || (fd = open(simg, O_RDWR | O_CREAT,
	    0600)) < 0 || ftruncate(fd, 3LL << 30) != 0 || close(fd) != 0) {
		perror("the rig");
		return (1);
	}
	/* Each step's failure its own, the call's errno with it. */
	step = NULL;
	if (e2e_run(mk) != 0) {
		step = "mkfs.xfs -m reflink=1";
		why = "failed";
	} else if ((lfd = loop_on(simg, ldev, sizeof(ldev))) < 0) {
		step = "the store's loop";
		why = strerror(errno);
	} else if (mount(ldev, store, "xfs", 0, NULL) != 0) {
		step = "the store's mount";
		why = strerror(errno);
	}
	if (step != NULL) {
		tally_skip_note(RIG_ASSERTS, "no XFS with reflink on a loop "
		    "here: %s: %s", step, why);
		goto clean;
	}
	store_on = 1;
	if (home_up(a) != 0 || home_up(b) != 0 || home_up(sh) != 0 ||
	    home_up(v) != 0 || home_up(vw) != 0 || guest_up(v) != 0 ||
	    guest_up(vw) != 0 || home_up(&homes[5]) != 0) {
		tally_skip_note(RIG_ASSERTS, "no dm-crypt target");
		goto clean;
	}
	fh_store = store;
	host.home_key = host_key;
	host.image_key = host_key;	/* every image the rig's one key */
	host.session_ns = host_ns;
	host.open_step = host_open_step;
	host.quitting = host_quitting;
	if ((t = tt_new(&host, 1)) == NULL ||
	    home_add(t, a, 0, RIG_SHARE_GID) != 0 ||
	    home_add(t, b, 1, 0) != 0 ||
	    home_add(t, sh, TT_SHARE_SLOT, 0) != 0 ||
	    home_add(t, v, slots[3], 0) != 0 ||
	    home_add(t, vw, slots[4], 0) != 0 ||
	    home_add(t, &homes[5], slots[5], 0) != 0) {
		tally_check(0, "rig: the homes in libtt");
		goto clean;
	}

	now = time(NULL);
	hour = now - now % 3600;
	prev = hour - 3600;
	tally_check(put(a, "plan.txt", "old a") == 0 && put(b, "plan.txt",
	    "old b") ==
	    0 && point_seed(a, prev) == 0 && point_seed(b, prev) == 0,
	    "rig: each home's point of the hour before");
	/*
	 * The share: another user's files, one public, one the share's
	 * group's, one closed, one in a closed directory; a point before.
	 */
	tally_check(put_owned(sh, "pub.txt", "p", RIG_UID + 1, 0644) == 0 &&
	    put_group(sh, "team.txt", "t", RIG_UID + 1, RIG_SHARE_GID,
	    0640) == 0 &&
	    put_owned(sh, "closed.txt", "c", RIG_UID + 1, 0640) == 0 &&
	    put_owned(sh, "theirs", NULL, RIG_UID + 1, 0700) == 0 &&
	    put_owned(sh, "theirs/secret", "s", RIG_UID + 1, 0600) == 0 &&
	    point_seed(sh, prev) == 0,
	    "rig: the share's files, another user's; its point before");
	tally_check(put(a, "plan.txt", "new a") == 0 && put(a, "only-a",
	    "a") == 0 &&
	    put(b, "plan.txt", "new b") == 0 && put(b, "only-b", "b") == 0,
	    "rig: each home written since");
	/* a's user's own file, and another user's directory, closed. */
	tally_check(put_owned(a, "mine", "me", RIG_UID, 0600) == 0 &&
	    put_owned(a, "private", NULL, RIG_UID + 1, 0700) == 0 &&
	    put_owned(a, "private/secret", "s", RIG_UID + 1, 0600) == 0,
	    "rig: a's own file, another user's directory");

	tally_check(drive(t, both_points, &hour) == 0,
	    "each home took its hour's point, the share, a VM's disk and a "
	    "container's root, the root's in its label's directory");
	/* The VM's: taken mapped, unmounted; its mapping resumed after. */
	tt_status(t, "v", 0, &s);
	tally_check(s.vm == 1 && !v->mounted && dmcrypt_suspended(v->dc.name) ==
	    0 && tt_set(t, "v", 0, HELPER_TM_OPEN, 0, 0, hour, "", pass, NULL,
	    &why) == -1 && strcmp(why, "a VM session's point is not mounted "
	    "in dom0") == 0, "a VM's disk: its point taken unmounted, the "
	    "mapping resumed; F11 says a VM, its point not mounted in dom0");
	tally_check(tt_set(t, "v", 0, HELPER_TM_LOOK, 0, 0, 0, "plan.txt",
	    pass,
	    NULL, &why) == -1 && strcmp(why, "a VM session's point is not "
	    "mounted in dom0") == 0, "a VM's disk: no look for a file's "
	    "versions either");
	/*
	 * The quiesce (doc/design-points-later.md, A1): v's guest said
	 * hello, so its point was cloned frozen, after its freeze's mark
	 * and before its thaw's, and is marked clean; w's never did, so it
	 * was never asked and its point has no mark.
	 */
	point_mark(v, hour, mark, sizeof(mark));
	tally_check(point_has(v, hour, QZ_FROZEN_OFF, "FROZEN!!") &&
	    !point_has(v, hour, QZ_THAWED_OFF, "THAWED!!") &&
	    strcmp(mark, "clean") == 0, "a VM's guest that said hello: frozen "
	    "before the clone, thawed after it, the point marked clean");
	point_mark(vw, hour, mark, sizeof(mark));
	tally_check(point_there(vw, hour) && mark[0] == '\0' &&
	    !point_has(vw, hour, QZ_FROZEN_OFF, "FROZEN!!"),
	    "a VM's guest that never said hello: never asked, its point "
	    "crash-consistent, unmarked");
	point_path(a, hour, p, sizeof(p));
	tally_check((fd = open(p, O_RDONLY | O_CLOEXEC)) >= 0 &&
	    fstat(fd, &st) == 0 && (un = points_unshared(fd)) >= 0 &&
	    un < st.st_size / 2, "a's point: reflinked, the home's blocks");
	if (fd >= 0)
		(void)close(fd);
	tt_status(t, "a", 0, &s);
	tally_check(s.npoints == 2 && s.last != 0,
	    "a: two points, its end said");
	tt_status(t, "b", 0, &s);
	tally_check(s.npoints == 2 && s.last != 0,
	    "b: two points, its end said");

	/*
	 * A mount child killed with the session's /points writable: the
	 * mount refused, /points read-only again, no point left mapped.
	 */
	kill_open = 1;
	tally_check(points_ro(a) && point_mount(t, a, hour) == -1 &&
	    (tt_status(t, "a", 0, &s), strcmp(s.open_why, "the mount child "
	    "died") == 0) && points_ro(a) && !open_at(a, 0, hour),
	    "a mount child killed in /points' write: refused, /points "
	    "read-only again, nothing mounted");
	kill_open = 0;

	/* a's point, in a's session alone; its bytes as they were. */
	sum = file_sum(p);
	tally_check(sum != 0 && point_mount(t, a, hour) == 0 &&
	    status_mounted(t, "a", 0, hour) && (tt_status(t, "a", 0, &s),
	    strncmp(s.open_why, "Mounted at /points/", 19) == 0),
	    "a's point mounted, the status says so, its bytes and its path");
	tally_check(reads_at(a, 0, hour, "plan.txt", "new a") &&
	    here_at(a, hour, "only-a") && !here_at(a, hour, "only-b"),
	    "a's session reads a's point at /points/<hour>");
	tally_check(!here_at(b, hour, "plan.txt"),
	    "b's session has nothing of a's");
	in_session_at(a, 0, hour, "x", p, sizeof(p));
	tally_check(open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644) < 0 &&
	    errno == EROFS, "a write to the mounted point: refused");
	point_path(a, hour, p, sizeof(p));
	tally_check(file_sum(p) == sum,
	    "a's point: its log replayed on the clone, "
	    "its bytes as they were");
	tally_check(tt_set(t, "a", 0, HELPER_TM_OPEN, 0, 0, hour, "", pass,
	    NULL,
	    &why) == -1 && strcmp(why, "that point is mounted already") == 0,
	    "a's point mounted again: refused");

	/* b's beside it: each its own. */
	tally_check(point_mount(t, b, prev) == 0, "b's point of the hour "
	    "before mounted beside a's");
	tally_check(reads_at(b, 0, prev, "plan.txt", "old b") &&
	    !here_at(b, prev, "only-b") && !here_at(b, prev, "only-a"),
	    "b's session reads b's point");
	tally_check(reads_at(a, 0, hour, "plan.txt", "new a"),
	    "a's session still reads its own");
	tally_check(page_has(t, "a", 0, hour, "only-a") &&
	    !page_has(t, "a", 0, hour, "only-b") &&
	    page_has(t, "b", 0, prev, "plan.txt") &&
	    !page_has(t, "b", 0, prev, "only-a"),
	    "a page: each session's own, of the point named");
	{
		static struct helper_tm_rows	r;
		const char			*w = NULL;
		int				asked;

		tally_check(page_of(t, "a", 0, prev, "", &r, &asked, &w) ==
		    -1 && w != NULL && strcmp(w, "that point is not "
		    "mounted") == 0, "a page of a point not mounted there: "
		    "refused");
	}
	{
		static struct helper_tm_rows	r;
		int				asked = 0, rc;

		rc = page(t, "a", 0, hour, &r, &asked);
		tally_check(asked == 1 && rc == 0 && r.n > 0,
		    "a page: its ask answered at once, being read, the loop "
		    "on; the page a pass later");
	}

	/*
	 * The reads as the session's user: the other user's directory is
	 * named in the top page but does not page, and its file has no
	 * version; the user's own file does.
	 */
	{
		static struct helper_tm_rows	r;
		const char			*w = NULL;
		int				asked;

		tally_check(page_has(t, "a", 0, hour, "private") &&
		    page_of(t, "a", 0, hour, "private", &r, &asked, &w) == -1 &&
		    w != NULL &&
		    strcmp(w, "no such directory in the point") == 0,
		    "a page of another user's directory: refused as the user");
		tally_check(look(t, "a", 0, "private/secret") == 0 &&
		    look(t, "a", 0, "mine") == 1,
		    "a look at another user's file: "
		    "in no point; the user's own: its version");
	}
	/*
	 * The share (decision 32): its points the world's, mounted, paged
	 * and looked in through a, in its group, as a's user, beside a's
	 * own; b, not in the group, has none of it.
	 */
	tt_status(t, "a", 1, &s);
	tally_check(s.home == 1 && s.share_there && s.npoints == 2 &&
	    !s.mounted[0] && !s.mounted[1],
	    "a's view of the share: its two points, none mounted");
	tt_status(t, "b", 1, &s);
	tally_check(s.home == 0 && !s.share_there && image_mount(t, "b", 1,
	    HELPER_TM_OPEN, hour) != 0,
	    "b, not in the share's group: no view, no mount");
	tally_check(image_mount(t, "a", 1, HELPER_TM_OPEN, hour) == 0 &&
	    reads_at(a, 1, hour, "pub.txt", "p") &&
	    reads_at(a, 0, hour, "plan.txt", "new a") &&
	    !here_at(a, hour, "pub.txt"),
	    "the share's point mounted in a's session at "
	    "/points/share/<hour>; a's own kept at /points/<hour>");
	tally_check(status_mounted(t, "a", 0, hour) &&
	    status_mounted(t, "a", 1, hour) &&
	    !status_mounted(t, "a", 1, prev),
	    "each view says its own mounted point");
	{
		static struct helper_tm_rows	r;
		const char			*w = NULL;
		int				asked;

		tally_check(page_has(t, "a", 1, hour, "theirs") &&
		    page_has(t, "a", 1, hour, "team.txt") &&
		    !page_has(t, "a", 0, hour, "team.txt") &&
		    page_of(t, "a", 1, hour, "theirs", &r, &asked, &w) == -1,
		    "the share's page as a's user: another's closed "
		    "directory named, not paged; the home's page its own");
	}
	/*
	 * A look is a stat: a closed file in a directory the user may
	 * search has its size and times told, as ls -l tells them, its
	 * bytes not; a file in a closed directory is in no point.
	 */
	tally_check(look(t, "a", 1, "team.txt") == 1 &&
	    look(t, "a", 1, "pub.txt") == 1 &&
	    look(t, "a", 1, "closed.txt") == 1 &&
	    look(t, "a", 1, "theirs/secret") == 0,
	    "a look in the share as a's user: the group's file found "
	    "through the share's group, one in a closed directory in no "
	    "point");
	tally_check(tt_set(t, "a", 1, HELPER_TM_DELETE, 2, 0, 0, "", pass, NULL,
	    &why) == -1 && strstr(why, "the world's") != NULL &&
	    point_there(sh, hour) && point_there(sh, prev),
	    "the share's points: not deleted from a session");
	tally_check(image_mount(t, "a", 1, HELPER_TM_CLOSE, hour) == 0 &&
	    !open_at(a, 1, hour) && !reads_at(a, 1, hour, "pub.txt", "p") &&
	    reads_at(a, 0, hour, "plan.txt", "new a") &&
	    !status_mounted(t, "a", 1, hour),
	    "the share's point unmounted, its directory gone; a's own kept");

	/* A look, each home's points alone. */
	tally_check(look(t, "a", 0, "plan.txt") == 2,
	    "a's look: its two versions");
	/*
	 * A child killed between its map and its answer leaves its point
	 * mapped, named to no one: the opener's end takes it, the points
	 * mounted in a's and b's sessions kept.
	 */
	stray_up(&stray);
	tally_check(look(t, "b", 0, "only-b") == 1,
	    "b's look: one version, its own");
	tally_check(stray.name[0] != '\0' && !mapped(&stray) &&
	    reads_at(a, 0, hour, "plan.txt", "new a") &&
	    reads_at(b, 0, prev, "plan.txt", "old b"),
	    "a killed child's point mapping: gone as the opener ends, "
	    "the mounted points kept");
	stray_down(&stray);

	/*
	 * No limit (decision 26, changed): a's point of the hour before,
	 * then eight older ones, ten mounted at once (past the eight the
	 * monitor's list starts with), each at its own /points/<hour>, each
	 * mapped.
	 */
	ok = 1;
	for (i = 1; i <= MOUNT_MORE; i++)
		ok = ok && point_seed(a, prev - i * 3600) == 0;
	tally_check(ok, "rig: eight more of a's points, older");
	for (i = 0; i <= MOUNT_MORE; i++)
		ok = ok && point_mount(t, a, prev - i * 3600) == 0;
	for (i = -1; i <= MOUNT_MORE; i++) {
		(void)snprintf(opened, sizeof(opened), "%s.", a->node);
		(void)points_hour(prev - i * 3600, opened + strlen(opened));
		ok = ok && open_at(a, 0, prev - i * 3600) &&
		    access(opened, F_OK) == 0;
	}
	/* The status lists the points it found: hour's and prev's here. */
	ok = ok && status_mounted(t, "a", 0, hour) &&
	    status_mounted(t, "a", 0, prev);
	tally_check(ok && reads_at(a, 0, prev, "plan.txt", "old a") &&
	    !here_at(a, prev, "only-a") &&
	    reads_at(a, 0, prev - MOUNT_MORE * 3600, "plan.txt", "new a") &&
	    reads_at(a, 0, hour, "plan.txt", "new a"),
	    "ten of a's points mounted at once, each at its hour's path, "
	    "each mapped, each its own bytes");
	/* Mounted points are kept: no delete while one is. */
	(void)snprintf(pass, sizeof(pass), "%s", FH_PASS);
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, MOUNT_MORE + 2, 0, 0,
	    "", pass,
	    NULL, &why) == -1 && strcmp(why, "a point is mounted: unmount "
	    "it first") == 0 && point_there(a, prev),
	    "a delete while a point is mounted: refused, every point kept");

	/* u takes that one alone, its mapping too; then the rest. */
	(void)snprintf(opened, sizeof(opened), "%s.", a->node);
	(void)points_hour(prev - 2 * 3600, opened + strlen(opened));
	tally_check(point_unmount(t, a, prev - 2 * 3600) == 0 &&
	    !open_at(a, 0, prev - 2 * 3600) && access(opened, F_OK) != 0 &&
	    open_at(a, 0, prev - 3600) && open_at(a, 0, prev - 3 * 3600) &&
	    reads_at(a, 0, hour, "plan.txt", "new a"),
	    "one of a's unmounted, its mapping gone; the others kept");
	tally_check(point_unmount(t, a, prev - 2 * 3600) == -1,
	    "an unmount of a point not mounted: refused");
	ok = point_unmount(t, a, hour) == 0;
	for (i = 0; i <= MOUNT_MORE; i++)
		ok = ok && (i == 2 ||
		    point_unmount(t, a, prev - i * 3600) == 0);
	tally_check(ok && !open_at(a, 0, hour) && !open_at(a, 0, prev) &&
	    !here_at(a, hour, "plan.txt"), "a's points all unmounted");
	tally_check(reads_at(b, 0, prev, "plan.txt", "old b"), "b's kept");
	tally_check(point_unmount(t, b, prev) == 0 &&
	    !here_at(b, prev, "plan.txt"), "b's unmounted");

	/* A delete of a's points, b's kept. */
	(void)snprintf(pass, sizeof(pass), "%s", FH_PASS);
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, MOUNT_MORE + 2, 0, 0,
	    "", pass, NULL, &why) == 0 &&
	    drive(t, gone, "a") == 0 && !point_there(a, hour) &&
	    !point_there(a, prev), "a's points deleted");
	tally_check(point_there(b, hour) && point_there(b, prev) &&
	    point_there(sh, hour) && point_there(sh, prev),
	    "b's points kept, the share's too");
	tt_status(t, "a", 0, &s);
	tally_check(s.look == HELPER_TM_OPEN_NONE && s.nversions == 0,
	    "a's look, of points gone: ended, no versions");
	tt_status(t, "b", 0, &s);
	tally_check(s.look == HELPER_TM_OPEN_DONE && s.nversions == 1,
	    "b's look, its points kept: kept");

	/*
	 * F11's n on b: as its newest, no change since; written, this
	 * hour's point taken again, the new file in it.  F11's c: two
	 * points of one day three days back, the older thinned, but not
	 * while it is mounted.
	 */
	point_path(b, hour, p, sizeof(p));
	tally_check(stat(p, &st) == 0 && tt_set(t, "b", 0, HELPER_TM_TAKE, 0,
	    0, 0, "", pass, NULL, &why) == 0 && drive(t, now_ended, "b") == 0 &&
	    (tt_status(t, "b", 0, &s), s.now == HELPER_TM_MAKE_DONE &&
	    s.now_mode == HELPER_TM_TAKE && s.now_code ==
	    POINTS_UNCHANGED + 1 && s.now_time == (int64_t)st.st_mtime),
	    "b's n, unchanged: no point, no change since this hour's was "
	    "made");
	tally_check(point_mount(t, b, hour) == 0 && tt_set(t, "b", 0,
	    HELPER_TM_TAKE, 0, 0, 0, "", pass, NULL, &why) == -1 &&
	    strcmp(why, "this hour's point is mounted: unmount it first") ==
	    0 && point_unmount(t, b, hour) == 0, "b's n with this hour's "
	    "point mounted: refused, u first");
	n_at = time(NULL);
	tally_check(put(b, "after-n", "n") == 0 && tt_set(t, "b", 0,
	    HELPER_TM_TAKE, 0, 0, 0, "", pass, NULL, &why) == 0 &&
	    drive(t, now_ended, "b") == 0 && (tt_status(t, "b", 0, &s),
	    s.now_code == POINTS_TAKEN + 1 && s.now_time >= (int64_t)n_at &&
	    s.now_time <= (int64_t)time(NULL)) && point_mount(t, b, hour) ==
	    0 && reads_at(b, 0, hour, "after-n", "n") &&
	    point_unmount(t, b, hour) == 0,
	    "b's n, written: this hour's point taken again when asked, the "
	    "new file in it");
	day = hour - 3 * 86400 - (hour - 3 * 86400) % 86400;
	tally_check(point_seed(b, day + 3600) == 0 &&
	    point_seed(b, day + 2 * 3600) == 0 &&
	    point_mount(t, b, day + 3600) == 0 &&
	    tt_set(t, "b", 0, HELPER_TM_CONSOLIDATE, 0, 0, 0, "", pass, NULL,
	    &why) == 0 && (tt_status(t, "b", 0, &s),
	    s.now == HELPER_TM_MAKE_DONE && s.now_count == 0) &&
	    point_there(b, day + 3600), "b's c, the one to go mounted: "
	    "nothing deleted, it is kept");
	tally_check(point_unmount(t, b, day + 3600) == 0 && tt_set(t, "b", 0,
	    HELPER_TM_CONSOLIDATE, 0, 0, 0, "", pass, NULL, &why) == 0 &&
	    drive(t, now_ended, "b") == 0 && (tt_status(t, "b", 0, &s),
	    s.now_count == 1) && !point_there(b, day + 3600) &&
	    point_there(b, day + 2 * 3600) && point_there(b, hour) &&
	    point_there(b, prev), "b's c, unmounted: the older of that day "
	    "deleted, the rest kept");

	/*
	 * Power-down (doc/design-points-later.md, E): the box going down
	 * (the share by the host's quitting, SIGTERM; b by tt_ending, the
	 * compositor's END), b and the share written after their hour's
	 * point, then closed as a session's end and the share's close close
	 * them; the last points, at the next tick, while a's session runs on
	 * past the end's wait: each hour's point replaced by the image as it
	 * was closed, the late file in it; a's open image none.  (The
	 * unchanged case is test_mon_points's, on plain files.)
	 */
	{
		uint64_t	bs;
		int		late, sh_late;
		char		q[PATH_MAX];

		point_path(b, hour, p, sizeof(p));
		bs = file_sum(p);
		late = put(b, "late", "late") == 0;
		sh_late = put(sh, "late", "late") == 0;
		quitting = 1;	/* SIGTERM: the share closed */
		home_down(t, sh, TT_SHARE_SLOT);
		sh->added = sh->mounted = sh->mapped = 0;
		quitting = 0;
		tt_ending(t);	/* END: b closed */
		tally_check(tt_set(t, "a", 0, HELPER_TM_TAKE, 0, 0, 0, "", pass,
		    NULL, &why) == -1 &&
		    strcmp(why, "the box is going down") == 0,
		    "END: no new point, as on SIGTERM");
		tally_check(tt_set(t, "a", 0, HELPER_TM_PLACE, 0, 1, 0, "", pass,
		    NULL, &why) == -1 &&
		    strcmp(why, "the box is going down") == 0,
		    "END: no new place, so no new copy");
		home_down(t, b, slots[1]);
		b->added = b->mounted = b->mapped = 0;
		tt_tick(t);
		tally_check(late && bs != 0 && file_sum(p) != bs &&
		    file_sum(p) == file_sum(b->img),
		    "power-down: b, changed, its last point the image as "
		    "closed, a's session not down");
		tally_check(a->added && !point_there(a, hour),
		    "power-down: a, its session up past the end's wait, no "
		    "point of its open image");
		point_path(sh, hour, q, sizeof(q));
		tally_check(sh_late && file_sum(q) != 0 &&
		    file_sum(q) == file_sum(sh->img),
		    "power-down: the share, changed, its last point too");
	}

clean:
	if (t != NULL)
		tt_stop(t);
	for (i = 0; i < NHOMES; i++) {
		if (homes[i].guest > 0) {
			(void)kill(homes[i].guest, SIGKILL);
			(void)waitpid(homes[i].guest, NULL, 0);
		}
		if (homes[i].qz[0] >= 0)
			(void)close(homes[i].qz[0]);
		home_down(t, &homes[i], slots[i]);
	}
	if (t != NULL)
		tt_free(t);
	if (store_on) {
		(void)unlink(a->img);
		(void)unlink(b->img);
		(void)unlink(sh->img);
		(void)unlink(v->img);
		(void)unlink(vw->img);
		(void)unlink(homes[5].img);
		(void)umount(store);
	}
	if (lfd >= 0) {
		(void)ioctl(lfd, LOOP_CLR_FD, 0);
		(void)close(lfd);
	}
	(void)unlink(simg);
	(void)rmdir(store);
	(void)rmdir(dir);
	return (tally_done());
}

int
main(int argc, char **argv)
{
	return (e2e_watch("test_libtt_root", WATCHDOG_S, suite, argc, argv));
}
