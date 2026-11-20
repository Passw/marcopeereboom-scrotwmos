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
 * test_months -- time travel over months, end to end, on a clock of
 * its own (make check-months; doc/design-timemachine.md,
 * doc/design-timemachine-place.md).  A step is an hour: a home is worked
 * in (files made, changed, renamed and removed by a seeded generator, an
 * idle night now and then, the hour added to travel.log), then the point
 * child's work (points_run, in a child, the home's dm-crypt device
 * suspended), then, a point taken, the copy child's work (place_run, in a
 * child, over a backup VM booted from the tree's signed image) and the
 * scrub when one is due.  What to take, what to thin, how a job marks and
 * merges the record and when a scrub is due are the monitor's own code
 * (mon_tm.h); the clock alone is this test's.  The store and the place
 * are XFS images with reflink, loop-mounted beside this binary (never in
 * /tmp); the home is a LUKS image in the store, XFS inside, as a world's.
 *
 * Faults, on fixed days (TM_DAYS shorter: the ones past it not run):
 *   d1    a boot each day at 08Z: the monitor's state anew, .part swept
 *   d3    the place's disk pulled mid-copy (the VM killed): the next copy
 *         reads its base back first, a delta
 *   d10   the power cut mid-copy (the child and the VM killed, nothing
 *         merged): the same after the boot
 *   d15   a byte of the newest copy's first chunk changed on the place
 *   d20   the newest copy and its manifest removed from the place: the
 *         next copy whole
 *   d25   the clock 30 hours back for an hour: no point, nothing copied
 *         (behind, or the hour it falls on there already)
 *   d30   the place out for 15 days: points go on; past 14 days with no
 *         copy the anchor dropped, so the copy after is whole
 *   d47   a block under the newest copy rotted on the place's disk (every
 *         copy sharing it)
 *   d50   the place full for 10 hours: refused, nothing published
 *   d55   the store under 5% free for 6 hours: the anchor dropped, no
 *         point
 *   d60   points off in F11 for a day: the anchor dropped, thinned
 *         only, no copy
 *   d65   an hour 400 days ahead, unconfirmed: a point, nothing thinned
 *         in the store or on the place; then the clock right, points
 *         and copies go on, the copy named ahead blocking nothing
 *   d70   the password changed: the next job writes the new header
 *   d80   the power cut mid-point: the device resumed, .part swept
 *   d85   the disk pulled mid-scrub: a scrub writes no copy, so the next
 *         copy is a delta, its base not read back first
 *
 * Each step checks: a delta reads its base back first exactly when the
 * last job was cut short; a copy is whole exactly when it must be (no
 * anchor, the anchor's copy gone or damaged); a scrub runs once a day and
 * finds each damage; a full place and a clock behind write nothing.  At
 * the end: every point in the store is the bytes it was taken with, holds
 * its hour's travel.log, and the store keeps every point of the last 24
 * hours, at most one of each older day and week and at least one; every
 * copy on the place, restored by swmtool place open with the password
 * alone (the new one; the old refused), holds the files of the point it
 * was copied from as rescue shows them (mounted read-only, the log
 * replayed: a replay rewrites the log, never the same bytes twice), or
 * is refused as damaged when (and only when) its first block is a
 * damaged one; the place keeps every copy of its last 24 hours.
 *
 * TM_DAYS (92), TM_STEP_S (0: an hour as fast as it runs; else the least
 * wall-clock seconds a simulated hour takes) and TM_SEED (1) in the
 * environment.  Root, KVM, device-mapper and mkfs.xfs, or SKIP.  As root
 * it runs under e2e_watch: past WATCHDOG_S it is killed, its
 * device-mapper resumed and removed, its mounts and loops swept; "-s"
 * sweeps a run left so.
 *
 * usage: test_months tree (its swm-vmm, backup blob and swmtool)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/backup_vm.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_tm.h"
#include "regress/e2e.h"
#include "regress/tally.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/loop.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * Past it the supervisor kills the run and sweeps its rig (e2e.h): the
 * 92 days, unpaced, take some six hours (3.5 minutes a simulated day,
 * measured on a Core Ultra 7 165H); a paced run (TM_STEP_S) its steps more.
 */
#define WATCHDOG_S	(24 * 3600)
#define MIB		(1024 * 1024)
#define HOME_SIZE	(320LL * MIB)
#define STORE_SIZE	(8LL << 30)
#define PLACE_SIZE	(6LL << 30)
#define LABEL		"home-marco"
#define SESS		"marco"	/* the home's session: its directory's name */
#define USER		"marco"
#define PASS1		"pw one"
#define PASS2		"pw two"
#define T0		1792886400	/* 2026-10-25T00Z, a Sunday */
#define DAYS_MAX	400
#define HOURS_MAX	(2 * DAYS_MAX * 24)	/* a clock 400 days ahead too */
#define BAD_MAX		4
#define JOBS_MAX	4
#define HOME_FILES	64
#define HOME_DATA_MAX	(160LL * MIB)
#define VIOL_MAX	64

static const char	*tree;
static char		 dir[PATH_MAX], simg[2 * PATH_MAX], store[2 * PATH_MAX];
static char		 homemnt[2 * PATH_MAX], place[2 * PATH_MAX];
static char		 mnt[2 * PATH_MAX], vmlog[2 * PATH_MAX];
static char		 node[64], swmtool[2 * PATH_MAX], pwf[2 * PATH_MAX];
static char		 oldpwf[2 * PATH_MAX], rstore[2 * PATH_MAX];
static char		 out[2 * PATH_MAX];
static uint8_t		 master[KEYS_MASTER_LEN];
static uint8_t		 homekey[KEYS_HOME_KEY_LEN];
static struct dmcrypt	 dc;
static int		 sfd = -1, tfd = -1, home_on, store_on, slfd = -1;
static char		 tdir[POINTS_DIR_MAX + 1];	/* the session's directory */
static uint64_t		 rng;

/* The record as the store holds it, and the monitor's place state. */
static struct keys_place_rec	rec;
static struct tm_round	 rd = { .poke = 1 };
static int		 synced = 1;	/* network time taken this boot */
static time_t		 boot_newest;	/* the newest point at the boot */
static int		 boot_known;
static const dev_t	 disk = 0x0801;	/* the place's, the one there is */
static int		 place_in = 1;
static int		 points_on = 1, whole_due = 1;
static long long	 last_scrub = -1;	/* the step's sim seconds */

/* Per hour of the run (k): what was taken and copied, and from what. */
struct hour {
	int	taken;		/* a point of it in the store, its hash ph */
	uint8_t	ph[SHA256_LEN];
	int	njobs;		/* copy jobs of it: the points they read */
	uint8_t	jh[JOBS_MAX][SHA256_LEN];
	/*
	 * Each as rescue shows a restored copy: mounted read-only, its log
	 * replayed, its files (tree_hash).  A replay rewrites the log and
	 * the superblock, not the same bytes twice, so the files it is.
	 */
	uint8_t	jr[JOBS_MAX][SHA256_LEN];
	int	copied;		/* a job of it merged PLACE_COPIED */
	long long now;		/* that job's now */
};
static struct hour	 hrs[HOURS_MAX + 64];

/* Blocks of the place's disk made bad (their byte offsets in it). */
static uint64_t		 bad[BAD_MAX];
/*
 * Each bad block's 4 KiB, hashed as spoiled: a block freed with a thinned
 * copy and given to a later one holds that copy's bytes, not these, and
 * is no bad one of it (bad_still).  The test never sees which copies the
 * thinning frees; the block's own bytes say it.
 */
static uint8_t			 bad_hash[BAD_MAX][SHA256_LEN];
static int		 nbad;

static char		 viol[VIOL_MAX][200];
static int		 nviol, nviolall;

/* The run's tallies. */
static int		 n_points, n_copies, n_whole, n_checked, n_scrubs;
static int		 n_damaged, n_behind, n_full, n_lowstore, n_killed;
static int		 n_anchor;	/* the anchor's drops (Q8) */
/* By cause: the store low, points off, no copy for 14 days. */
static int		 n_anchor_low, n_anchor_off, n_anchor_age;
/*
 * A copy cut short (killed, or failed after it wrote): the next delta
 * must read its base back first.  Known from the job's end here, never
 * from the record under test.  n_checked_due: the deltas that had to.
 */
static int		 cut_due, n_checked_due;
static int		 n_full_due;	/* copy jobs, the place full */

/* A step's broken rule: kept for its leg's check, the first few said. */
static void
say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
say(const char *fmt, ...)
{
	va_list	ap;

	nviolall++;
	if (nviol == VIOL_MAX)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(viol[nviol], sizeof(viol[nviol]), fmt, ap);
	va_end(ap);
	printf("    %s\n", viol[nviol++]);
	fflush(stdout);
}

static uint64_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (rng);
}

static int
run(const char *const argv[], const char *log)
{
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if ((fd = open(log != NULL ? log : "/dev/null", O_WRONLY |
		    O_CREAT | O_TRUNC, 0600)) >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execvp(argv[0], (char *const *)(uintptr_t)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

static int
put(const char *path, const char *s)
{
	int	fd, ok;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0)
		return (-1);
	ok = write(fd, s, strlen(s)) == (ssize_t)strlen(s);
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* CLOCK_MONOTONIC in ms: a job's end (by_ms) is on it. */
static uint64_t
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/* The hour of step k, by the run's clock, as a point names it. */
static void
hour_of(long long t, char out16[16])
{
	memset(out16, 0, 16);
	(void)points_hour((time_t)t, out16);
}

/* A loop device on img: its fd, the node in dev. */
static int
loop_on(const char *img, int ro, char *dev, size_t len)
{
	struct loop_config	lc;
	int			cfd, nr, lfd, ffd;

	if ((cfd = open("/dev/loop-control", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	nr = ioctl(cfd, LOOP_CTL_GET_FREE);
	(void)close(cfd);
	(void)snprintf(dev, len, "/dev/loop%d", nr);
	if (nr < 0 || (lfd = open(dev, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if ((ffd = open(img, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC)) < 0) {
		(void)close(lfd);
		return (-1);
	}
	memset(&lc, 0, sizeof(lc));
	lc.fd = (unsigned int)ffd;
	if (ro)
		lc.info.lo_flags = LO_FLAGS_READ_ONLY;
	if (ioctl(lfd, LOOP_CONFIGURE, &lc) != 0) {
		(void)close(ffd);
		(void)close(lfd);
		return (-1);
	}
	(void)close(ffd);
	return (lfd);
}

static void
loop_off(int lfd)
{
	if (lfd >= 0) {
		(void)ioctl(lfd, LOOP_CLR_FD, 0);
		(void)close(lfd);
	}
}

/* An XFS with reflink at path, size bytes; proto: a directory backups. */
static int
make_fs(const char *path, long long size)
{
	int	fd;

	if ((fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, size) != 0 || close(fd) != 0)
		return (-1);
	return (run((const char *[]){ "mkfs.xfs", "-q", "-f", "-m",
	    "reflink=1", path, NULL }, NULL) == 0 ? 0 : -1);
}

/*
 * A file's bytes as this test hashes them: SHA-256 over each 64 KiB
 * block not all zeros, its offset before it, so a hole and zeros are
 * one.  0, or -1.
 */
static int
hash_fd(int fd, uint8_t outh[SHA256_LEN])
{
	static uint8_t		 b[64 * 1024];
	static const uint8_t	 z[64 * 1024];
	struct sha256_ctx	 c;
	uint64_t		 off = 0, le;
	ssize_t			 n;

	sha256_init(&c);
	while ((n = pread(fd, b, sizeof(b), (off_t)off)) > 0) {
		if (memcmp(b, z, (size_t)n) != 0) {
			le = htole64(off);
			sha256_update(&c, &le, sizeof(le));
			sha256_update(&c, b, (size_t)n);
		}
		off += (uint64_t)n;
	}
	sha256_final(&c, outh);
	return (n < 0 ? -1 : 0);
}

static int
hash_at(int dfd, const char *name, uint8_t outh[SHA256_LEN])
{
	int	fd, rc;

	if ((fd = openat(dfd, name, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	rc = hash_fd(fd, outh);
	(void)close(fd);
	return (rc);
}

/* The home's points in its session's directory, newest first. */
static long
points_now(long long now, struct points_found *f)
{
	return (points_list(tfd, points_top((time_t)now), f, POINTS_MAX));
}

/*
 * An hour's work in the home: travel.log gets the hour; then, unless
 * idle, a few files made, rewritten in part, renamed or removed, the
 * home kept under HOME_DATA_MAX.  syncfs after.
 */
static int
work(const char *h, int idle)
{
	static uint8_t	b[1 * MIB];
	char		p[3 * PATH_MAX], q[3 * PATH_MAX];
	struct stat	st;
	long long	total = 0;
	int		i, ops, fd, id, ok = 1;
	size_t		len, k;

	if (idle)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/travel.log", homemnt);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644)) < 0 ||
	    dprintf(fd, "%s\n", h) < 0 || close(fd) != 0)
		return (-1);
	for (i = 0; i < HOME_FILES; i++) {
		(void)snprintf(p, sizeof(p), "%s/f%02d", homemnt, i);
		if (stat(p, &st) == 0)
			total += st.st_size;
	}
	ops = (int)(rnd() % 4);
	for (i = 0; i < ops && ok; i++) {
		id = (int)(rnd() % HOME_FILES);
		(void)snprintf(p, sizeof(p), "%s/f%02d", homemnt, id);
		switch (rnd() % 5) {
		case 0:		/* removed */
			(void)unlink(p);
			break;
		case 1:		/* renamed onto another */
			(void)snprintf(q, sizeof(q), "%s/f%02d", homemnt,
			    (int)(rnd() % HOME_FILES));
			(void)rename(p, q);
			break;
		default:	/* made, or a part of it written over */
			len = (size_t)(4096 + rnd() % (2 * MIB));
			if (total + (long long)len > HOME_DATA_MAX) {
				(void)unlink(p);
				break;
			}
			for (k = 0; k < sizeof(b); k += 8)
				*(uint64_t *)(void *)(b + k) = rnd();
			if ((fd = open(p, O_WRONLY | O_CREAT, 0644)) < 0) {
				ok = 0;
				break;
			}
			for (k = 0; k < len && ok; k += sizeof(b))
				ok = pwrite(fd, b, len - k < sizeof(b) ?
				    len - k : sizeof(b), (off_t)(k + (rnd() %
				    4) * MIB)) > 0;
			ok = close(fd) == 0 && ok;
			total += (long long)len;
			break;
		}
	}
	if ((fd = open(homemnt, O_RDONLY | O_DIRECTORY)) < 0)
		return (-1);
	ok = syncfs(fd) == 0 && ok;
	(void)close(fd);
	return (ok ? 0 : -1);
}

/* A big change: a copy long enough to be cut mid-write. */
static int
big_write(void)
{
	static uint8_t	b[1 * MIB];
	char		p[3 * PATH_MAX];
	size_t		k;
	int		fd, i, ok = 1;

	(void)snprintf(p, sizeof(p), "%s/big", homemnt);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
		return (-1);
	for (i = 0; i < 64 && ok; i++) {
		for (k = 0; k < sizeof(b); k += 8)
			*(uint64_t *)(void *)(b + k) = rnd();
		ok = write(fd, b, sizeof(b)) == (ssize_t)sizeof(b);
	}
	ok = fsync(fd) == 0 && ok;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/*
 * The clock's gate as monitor_clock gives it: the newest point the boot
 * found, or the record's last copy (copied) when newer; unknown before
 * the boot's first point.
 */
static void
clock_at(long long now, time_t copied, struct tm_clock *ck)
{
	tm_clock((time_t)now, synced, boot_known, boot_newest > copied ?
	    boot_newest : copied, 0, ck);
}

/*
 * The hour's point, the monitor's way: the plan, then points_run in a
 * child, the device resumed and the .part gone after, as
 * monitor_points_finish does.  cut: the child killed after that many
 * microseconds (the power cut mid-point).  The child's code, or -1.
 */
static int
point(int k, long long t, long long now, int cut)
{
	static struct points_job	j;
	static struct points_found	f[POINTS_MAX];
	struct tm_clock			ck;
	struct statvfs			sv;
	char				h[16], part[POINTS_NAME_LEN + 8];
	long				n;
	long long			kk;
	pid_t				pid;
	int				plan, st, code = -1;

	hour_of(t, h);
	if (fstatvfs(sfd, &sv) != 0 || (n = points_now(now, f)) < 0)
		return (-1);
	memset(&j, 0, sizeof(j));
	j.img_fd = j.dev_fd = -1;
	j.store_fd = tfd;
	/* The clock's gate, the monitor's (mon_tm). */
	if (!boot_known) {
		boot_newest = n > 0 ? f[0].hour : 0;
		boot_known = 1;
	}
	clock_at(now, 0, &ck);
	if (points_on && !ck.point)
		return (-4);		/* behind the newest point */
	plan = tm_points_plan(f, n, (time_t)t, (time_t)now, points_on ?
	    TM_TAKE_HOUR : TM_TAKE_OFF, points_room(sv.f_bavail,
	    sv.f_blocks), ck.thin,
	    tm_points_newest(f, n, (time_t)now, synced), &j);
	if (!ck.thin && j.nthin > 0)
		say("the clock not confirmed, yet a point thinned");
	if (plan == TM_PT_LOW)
		n_lowstore++;		/* no point: the store low */
	if (plan == TM_PT_EXISTS || plan == TM_PT_NONE ||
	    (plan == TM_PT_LOW && j.nthin == 0))
		return (plan == TM_PT_EXISTS ? POINTS_EXISTS : plan ==
		    TM_PT_LOW ? -2 : POINTS_UNCHANGED);
	if (plan == TM_PT_TAKE) {
		j.img_fd = dc.img_fd;
		j.dev_fd = open(dc.node, O_RDONLY | O_CLOEXEC);
		(void)snprintf(j.dm, sizeof(j.dm), "%s", dc.name);
		(void)snprintf(j.name, sizeof(j.name), "%s", h);
	}
	if ((pid = fork()) == 0)
		_exit(points_run(&j));
	if (pid < 0)
		return (-1);
	if (cut > 0) {
		(void)usleep((useconds_t)cut);
		(void)kill(pid, SIGKILL);
	}
	if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
		code = WEXITSTATUS(st);
	if (j.dev_fd >= 0)
		(void)close(j.dev_fd);
	if (j.dm[0] != '\0')
		(void)dmcrypt_resume(j.dm);
	if (j.name[0] != '\0') {
		(void)snprintf(part, sizeof(part), "%s.part", j.name);
		(void)unlinkat(tfd, part, 0);
	}
	/* By the point's hour, as copy_hour and points_end look it up. */
	kk = (t - T0) / 3600;
	if (code == POINTS_TAKEN && kk >= 0 && kk < HOURS_MAX) {
		hrs[kk].taken = 1;
		if (hash_at(tfd, j.name, hrs[kk].ph) != 0)
			say("%s: the point taken does not read", h);
		n_points++;
	} else if (code == POINTS_TAKEN)
		say("%s: a point past the run's hours", h);
	return (code);
}

/* The VM up on the place (the point's fd, -1 none); 0, or -1. */
static int
vm_up(struct backup_vm *vm, int pfd)
{
	char	err[256];
	int	dfd, lfd, rc;

	if ((lfd = open(vmlog, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	if ((dfd = open(place, O_RDWR | O_CLOEXEC)) < 0) {
		(void)close(lfd);
		return (-1);
	}
	rc = backup_vm_start_tree_net(vm, tree, dfd, pfd, lfd, -1, NULL, err,
	    sizeof(err));
	(void)close(dfd);
	(void)close(lfd);
	if (rc != 0)
		say("the backup VM: %s", err);
	return (rc);
}

/*
 * A job, the monitor's way: the VM launched here, its bus to a child
 * that runs place_run and answers on a pipe; the record marked before,
 * the result merged after (unless the power is cut).  kill_ms: the VM
 * killed (the disk pulled); cut_ms: the child and the VM killed (the
 * power cut: nothing merged).  A copy's are killed once the place's disk
 * has taken COPY_IN bytes of it, so the fault is mid-write; a scrub's
 * that many ms in.  job_killed says whether one was.  The merged
 * verdicts in *m; the result in *o.  0, or -1 (the rig).
 */
#define COPY_IN		(8LL * MIB)
static int	job_killed;

/* The place's disk's allocated bytes: what the VM has written to it. */
static long long
place_used(void)
{
	struct stat	st;

	return (stat(place, &st) == 0 ? (long long)st.st_blocks * 512 : -1);
}

static int
job(int mode, int pfd, const char *h, long long now, int kill_ms,
    int cut_ms, struct place_out *o, struct tm_merged *m, uint32_t *wasp)
{
	struct backup_vm	vm;
	struct place_job	j;
	uint32_t		was;
	ssize_t			got;
	pid_t			pid;
	int			ch[2], afd, st, killed = 0, ms;

	memset(o, 0, sizeof(*o));
	memset(m, 0, sizeof(*m));
	if (vm_up(&vm, pfd) != 0)
		return (-1);
	memset(&j, 0, sizeof(j));
	j.mode = mode;
	j.by_ms = tm_place_by(mono_ms(), (uint64_t)HOME_SIZE);
	/* A copy's marked (written: the store's now); a scrub's, not. */
	was = mode == PLACE_JOB_COPY ? tm_place_mark(&rec) : rec.flags &
	    KEYS_PLACE_UNCLEAN;
	*wasp = was;
	j.rec = rec;
	tm_place_unmark(&j.rec, was);
	j.point_fd = pfd;
	if (h != NULL)
		memcpy(j.hour, h, sizeof(j.hour));
	afd = openat(tfd, POINTS_ANCHOR, O_RDONLY | O_CLOEXEC);
	j.anchor_fd = afd;
	j.now = (time_t)now;
	{
		struct tm_clock	ck;
		time_t		copied;

		if (rec.anchor.copy[0] == '\0' ||
		    points_hour_parse(rec.anchor.hour, &copied) != 0)
			copied = 0;
		clock_at(now, copied, &ck);
		j.thin_wait = !ck.thin;
	}
	if (pipe2(ch, O_CLOEXEC) != 0) {
		backup_vm_kill(&vm);
		return (-1);
	}
	if ((pid = fork()) == 0) {
		struct backup_vm	cv;
		struct place_out	co;

		(void)close(ch[0]);
		/* Caged as the monitor's copy child. */
		if (place_cage() != 0 || backup_vm_attach(&cv, vm.bus) != 0)
			_exit(1);
		(void)place_run(&cv, &j, &co);
		_exit(write(ch[1], &co, sizeof(co)) == (ssize_t)sizeof(co) ?
		    0 : 1);
	}
	(void)close(ch[1]);
	if (afd >= 0)
		(void)close(afd);
	ms = kill_ms > 0 ? kill_ms : cut_ms;
	job_killed = 0;
	if (ms > 0) {
		long long	u0 = place_used();
		int		w;

		if (mode == PLACE_JOB_COPY)
			for (w = 0; w < 120000 / 10 && place_used() - u0 <
			    COPY_IN && waitpid(pid, &st, WNOHANG) == 0; w++)
				(void)usleep(10000);
		else
			(void)usleep((useconds_t)ms * 1000);
		if (waitpid(pid, &st, WNOHANG) == 0) {
			(void)kill(vm.pid, SIGKILL);
			if (cut_ms > 0)
				(void)kill(pid, SIGKILL);
			killed = 1;
			job_killed = 1;
			n_killed++;
		}
	}
	got = read(ch[0], o, sizeof(*o));
	(void)close(ch[0]);
	if (waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGSYS)
		say("%s: the job's child killed by its filter (place_cage)",
		    h != NULL ? h : "a scrub");
	backup_vm_kill(&vm);
	if (got != (ssize_t)sizeof(*o)) {
		memset(o, 0, sizeof(*o));
		o->code = killed ? PLACE_UNREACHABLE : PLACE_FAILED;
	}
	if (cut_ms > 0 && killed)
		return (0);	/* the power cut: the record as marked */
	/* The anchor child's move, then the record (D21). */
	if (o->code == PLACE_COPIED && mode == PLACE_JOB_COPY && !killed)
		place_anchor_end(o, place_anchor_move(tfd, POINTS_ANCHOR, pfd,
		    &o->anchor) == 0);
	tm_place_merge(&rec, o, mode, was, killed, now, m);
	return (0);
}

/* The place mounted on this host at mnt (no VM running); its fd. */
static int	plfd = -1;

static int
place_mount(void)
{
	char	dev[64];
	int	fd, root;

	if ((plfd = loop_on(place, 0, dev, sizeof(dev))) < 0)
		return (-1);
	if (mount(dev, mnt, "xfs", 0, NULL) != 0) {
		loop_off(plfd);
		plfd = -1;
		return (-1);
	}
	/* The session's directory on it, as the copies' (place_sess_path). */
	if ((fd = open(mnt, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
		root = fd;
		fd = openat(root, USER, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		(void)close(root);
	}
	if (fd < 0) {
		(void)umount(mnt);
		loop_off(plfd);
		plfd = -1;
	}
	return (fd);
}

static void
place_umount(int fd)
{
	if (fd >= 0) {
		(void)syncfs(fd);
		(void)close(fd);
	}
	(void)umount(mnt);
	loop_off(plfd);
	plfd = -1;
}

/* The physical byte offset of name's block at off on the place, or 0. */
static uint64_t
phys_of(int dfd, const char *name, uint64_t off)
{
	struct {
		struct fiemap		fm;
		struct fiemap_extent	fe[1];
	} q;
	uint64_t	p = 0;
	int		fd;

	if ((fd = openat(dfd, name, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	memset(&q, 0, sizeof(q));
	q.fm.fm_start = off;
	q.fm.fm_length = 1;
	q.fm.fm_flags = FIEMAP_FLAG_SYNC;
	q.fm.fm_extent_count = 1;
	if (ioctl(fd, FS_IOC_FIEMAP, &q.fm) == 0 && q.fm.fm_mapped_extents ==
	    1 && q.fe[0].fe_logical <= off)
		p = q.fe[0].fe_physical + (off - q.fe[0].fe_logical);
	(void)close(fd);
	return (p & ~(uint64_t)4095);
}

/* The place disk's 4 KiB block at p, hashed into h.  0, or -1. */
static int
bad_block_hash(uint64_t p, uint8_t h[SHA256_LEN])
{
	uint8_t	b[4096];
	int	fd, rc = -1;

	if ((fd = open(place, O_RDONLY | O_CLOEXEC)) >= 0) {
		if (pread(fd, b, sizeof(b), (off_t)p) == (ssize_t)sizeof(b)) {
			sha256(b, sizeof(b), h);
			rc = 0;
		}
		(void)close(fd);
	}
	return (rc);
}

/* 1: bad block b still the one spoiled, all its bytes as they were left. */
static int
bad_still(int b)
{
	uint8_t	h[SHA256_LEN];

	return (bad_block_hash(bad[b], h) == 0 &&
	    memcmp(h, bad_hash[b], SHA256_LEN) == 0);
}

/* The newest copy's name on the place: the record's anchor's. */
static int
newest_copy(char name[KEYS_COPY_NAME_LEN + 1])
{
	if (rec.anchor.copy[0] == '\0')
		return (-1);
	memcpy(name, rec.anchor.copy, KEYS_COPY_NAME_LEN + 1);
	return (0);
}

/* d15: a byte of the newest copy's first chunk changed, on the place. */
static int
spoil_newest(void)
{
	char		name[KEYS_COPY_NAME_LEN + 1];
	uint8_t		c;
	int		dfd, fd, ok = 0;

	if (newest_copy(name) != 0 || (dfd = place_mount()) < 0)
		return (-1);
	if ((fd = openat(dfd, name, O_RDWR | O_CLOEXEC)) >= 0) {
		ok = pread(fd, &c, 1, 100) == 1 && (c ^= 0x5a, pwrite(fd, &c,
		    1, 100) == 1) && fsync(fd) == 0;
		(void)close(fd);
	}
	if (ok && nbad < BAD_MAX &&
	    (bad[nbad] = phys_of(dfd, name, 100)) != 0 &&
	    bad_block_hash(bad[nbad], bad_hash[nbad]) == 0)
		nbad++;
	place_umount(dfd);
	return (ok ? 0 : -1);
}

/* d47: the place disk's block under the newest copy's first, rotted. */
static int
rot_newest(void)
{
	char		name[KEYS_COPY_NAME_LEN + 1];
	uint64_t	p;
	uint8_t		c;
	int		dfd, fd, ok;

	if (newest_copy(name) != 0 || (dfd = place_mount()) < 0)
		return (-1);
	p = phys_of(dfd, name, 100);
	place_umount(dfd);
	if (p == 0 || (fd = open(place, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	ok = pread(fd, &c, 1, (off_t)(p + 100)) == 1 && (c ^= 0xa5,
	    pwrite(fd, &c, 1, (off_t)(p + 100)) == 1) && fsync(fd) == 0;
	(void)close(fd);
	if (ok && nbad < BAD_MAX && bad_block_hash(p, bad_hash[nbad]) == 0)
		bad[nbad++] = p;
	return (ok ? 0 : -1);
}

/* d20: the newest copy and its manifest gone from the place. */
static int
drop_newest(void)
{
	char	name[KEYS_COPY_NAME_LEN + 1], mn[KEYS_COPY_NAME_LEN + 3];
	int	dfd, ok;

	if (newest_copy(name) != 0 || (dfd = place_mount()) < 0)
		return (-1);
	(void)snprintf(mn, sizeof(mn), "%s.m", name);
	ok = unlinkat(dfd, mn, 0) == 0 && unlinkat(dfd, name, 0) == 0;
	place_umount(dfd);
	return (ok ? 0 : -1);
}

/* A filler file of the place or the store, leaving left bytes free. */
static int
fill_to(int dfd, uint64_t left)
{
	struct statvfs	sv;
	uint64_t	avail;
	int		fd, ok;

	if (fstatvfs(dfd, &sv) != 0)
		return (-1);
	avail = (uint64_t)sv.f_bavail * sv.f_frsize;
	if (avail <= left)
		return (0);
	if ((fd = openat(dfd, "filler", O_WRONLY | O_CREAT | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	ok = fallocate(fd, 0, 0, (off_t)(avail - left)) == 0;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* pct of the store's size, in bytes. */
static uint64_t
store_pct(unsigned pct)
{
	struct statvfs	sv;

	return (fstatvfs(sfd, &sv) == 0 ? (uint64_t)sv.f_blocks *
	    sv.f_frsize / 100 * pct : 0);
}

static int
place_fill(int on)
{
	int	dfd, ok;

	if ((dfd = place_mount()) < 0)
		return (-1);
	ok = on ? fill_to(dfd, 100ULL * MIB) == 0 : (unlinkat(dfd, "filler",
	    0) == 0);
	place_umount(dfd);
	return (ok ? 0 : -1);
}

/*
 * d70: a password change as the monitor's re-wrap leaves the record:
 * pending, the old master and the era before kept (its manifest and
 * names keys), a new place master, manifest and names key and
 * generation (D19 overturned), the new header made under the new
 * password, to go to the place next job, which pins the copies before
 * it.  The end restores every copy, of both eras, with the new password.
 */
/* The names key before d70's change: the old era's copies' names. */
static uint8_t	era_names[KEYS_PLACE_KEY_LEN];

static int
rekey(void)
{
	memcpy(era_names, rec.place.names, sizeof(era_names));
	memcpy(rec.old, rec.place.master, sizeof(rec.old));
	memcpy(rec.old_manifest, rec.place.manifest, sizeof(rec.old_manifest));
	memcpy(rec.old_names, rec.place.names, sizeof(rec.old_names));
	if (keys_place_rotate(&rec.place) != 0 ||
	    keys_place_header(&rec.place, PASS2, rec.hdr, sizeof(rec.hdr)) !=
	    sizeof(rec.hdr))
		return (-1);
	rec.flags |= KEYS_PLACE_PENDING;
	return (0);
}

/* The day and hour of step k's fault; and whether one is today. */
static int
at(int k, int day, int hr)
{
	return (k == day * 24 + hr);
}

/* A boot: the monitor's round anew (poked), the .part files swept. */
static void
boot(void)
{
	memset(&rd, 0, sizeof(rd));
	rd.poke = 1;
	boot_known = 0;		/* the boot finds its newest anew */
	(void)tm_parts_sweep(tfd);
}

/* The tree under dfd into c: each name, type and size, a file's bytes. */
static int
tree_walk(int dfd, struct sha256_ctx *c)
{
	struct dirent	**ents;
	struct stat	  st;
	uint8_t		  b[64 * 1024];
	ssize_t		  r;
	uint64_t	  le;
	int		  n, i, fd, rc = 0;

	if ((n = scandirat(dfd, ".", &ents, NULL, alphasort)) < 0)
		return (-1);
	for (i = 0; i < n; i++) {
		if (strcmp(ents[i]->d_name, ".") == 0 ||
		    strcmp(ents[i]->d_name, "..") == 0 || rc != 0)
			continue;
		if (fstatat(dfd, ents[i]->d_name, &st, AT_SYMLINK_NOFOLLOW) !=
		    0) {
			rc = -1;
			continue;
		}
		sha256_update(c, ents[i]->d_name, strlen(ents[i]->d_name) + 1);
		le = htole64((uint64_t)(st.st_mode & S_IFMT));
		sha256_update(c, &le, sizeof(le));
		le = htole64((uint64_t)st.st_size);
		sha256_update(c, &le, sizeof(le));
		if (S_ISDIR(st.st_mode)) {
			if ((fd = openat(dfd, ents[i]->d_name, O_RDONLY |
			    O_DIRECTORY | O_CLOEXEC)) < 0 || tree_walk(fd, c) !=
			    0)
				rc = -1;
			if (fd >= 0)
				(void)close(fd);
		} else if (S_ISREG(st.st_mode)) {
			if ((fd = openat(dfd, ents[i]->d_name, O_RDONLY |
			    O_CLOEXEC)) < 0) {
				rc = -1;
				continue;
			}
			while ((r = read(fd, b, sizeof(b))) > 0)
				sha256_update(c, b, (size_t)r);
			if (r < 0)
				rc = -1;
			(void)close(fd);
		}
	}
	for (i = 0; i < n; i++)
		free(ents[i]);
	free(ents);
	return (rc);
}

/* The files under the mount at path, as tree_walk sees them.  0, or -1. */
static int
tree_hash(const char *path, uint8_t sum[SHA256_LEN])
{
	struct sha256_ctx	c;
	int			dfd, rc;

	if ((dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	sha256_init(&c);
	rc = tree_walk(dfd, &c);
	sha256_final(&c, sum);
	(void)close(dfd);
	return (rc);
}

/*
 * The point at pfd as swmtool place open shows a restored copy of it: a
 * clone mapped under the home key and mounted read-only, its log
 * replayed; its files' tree_hash.  0, or -1.
 */
static int
replayed_hash(int pfd, uint8_t sum[SHA256_LEN])
{
	struct dmcrypt	pc;
	char		pt[2 * PATH_MAX], pnode[64];
	int		fd, rc = -1;

	(void)snprintf(pt, sizeof(pt), "%s/pt", dir);
	(void)mkdir(pt, 0700);
	(void)snprintf(pnode, sizeof(pnode), "/dev/tmon-rp-%d", (int)getpid());
	(void)unlinkat(sfd, "replay.img", 0);
	if ((fd = openat(sfd, "replay.img", O_RDWR | O_CREAT | O_EXCL |
	    O_CLOEXEC, 0600)) < 0)
		return (-1);
	if (ioctl(fd, FICLONE, pfd) != 0 || dmcrypt_open(fd, homekey,
	    sizeof(homekey), DMCRYPT_LUKS2_OFFSET_SECTORS, pnode, NULL,
	    &pc) != 0) {
		(void)close(fd);
		goto out;
	}
	if (mount(pnode, pt, "xfs", MS_RDONLY | MS_NOSUID | MS_NODEV,
	    "nouuid") == 0) {
		rc = tree_hash(pt, sum);
		(void)umount(pt);
	}
	(void)dmcrypt_close(&pc);
	(void)unlink(pnode);
out:
	(void)unlinkat(sfd, "replay.img", 0);
	return (rc);
}

/*
 * A copy job of the newest point, as monitor_place_start finds it, and
 * the rules its result must keep.  0, or -1: no point to copy.
 */
static int
copy_hour(int k, long long now, int kill_ms, int cut_ms,
    struct place_out *o, struct tm_merged *m)
{
	static struct points_found	f[POINTS_MAX];
	char				fh[16];
	long long			kk;
	uint32_t			was;
	long				n, nw;
	int				pfd;

	if ((n = points_now(now, f)) <= 0 ||
	    (nw = tm_points_newest(f, n, (time_t)now, synced)) < 0)
		return (-1);
	hour_of(f[nw].hour, fh);
	/* Nothing new (the record's last copy is of it): no job. */
	if (!tm_copy_new(&rec, fh) ||
	    (pfd = openat(tfd, f[nw].name, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	kk = ((long long)f[nw].hour - T0) / 3600;
	if (kk >= 0 && kk < HOURS_MAX && hrs[kk].njobs < JOBS_MAX &&
	    hash_fd(pfd, hrs[kk].jh[hrs[kk].njobs]) == 0) {
		if (replayed_hash(pfd, hrs[kk].jr[hrs[kk].njobs]) != 0)
			say("%s: the point not replayed as rescue does", fh);
		hrs[kk].njobs++;
	}
	if (job(PLACE_JOB_COPY, pfd, fh, now, kill_ms, cut_ms, o, m,
	    &was) != 0)
		say("%s: the copy's rig", fh);
	(void)close(pfd);
	if ((kill_ms > 0 || cut_ms > 0) && !job_killed)
		say("%s: the %s came after the copy ended: no fault mid-write",
		    fh, kill_ms > 0 ? "pull" : "power cut");
	if (job_killed || m->retry)
		cut_due = 1;
	if (k >= 50 * 24 + 10 && k < 50 * 24 + 20)
		n_full_due++;
	if (cut_ms > 0)
		return (0);
	if (o->code == PLACE_COPIED) {
		n_copies++;
		n_whole += o->whole;
		n_checked += o->checked;
		if (kk >= 0 && kk < HOURS_MAX) {
			hrs[kk].copied = 1;
			hrs[kk].now = now;
		}
		if (!o->whole)
			n_checked_due += cut_due;
		if (!o->whole && o->checked != cut_due)
			say("%s: the base read back first %s, the last copy %s",
			    fh, o->checked ? "yes" : "no", cut_due ?
			    "cut short" : "clean");
		cut_due = 0;
		if (o->whole != whole_due && o->bad[0] == '\0')
			say("%s: the copy %s, %s", fh, o->whole ? "whole" :
			    "a delta", whole_due ? "a whole one due" :
			    "a delta due");
		whole_due = 0;
	} else if (o->code == PLACE_BEHIND)
		n_behind++;
	else if (o->code == PLACE_FULL)
		n_full++;
	else if (o->code == PLACE_DAMAGED)
		n_damaged++;	/* its base's chunk found bad, read back */
	if (at(k, 65, 12) && o->thinned > 0)
		say("d65: the clock not confirmed, yet %u copies thinned",
		    o->thinned);
	if (k > 65 * 24 + 12 && k < 65 * 24 + 20 && o->code == PLACE_BEHIND)
		say("d65: the clock put right, the copy behind the one named "
		    "ahead");
	/*
	 * Nothing written: behind, or a point more than a day
	 * ahead of a synced clock is not the newest, so the copy is of an
	 * hour the place has.
	 */
	if (at(k, 25, 12) && o->code != PLACE_BEHIND &&
	    o->code != PLACE_EXISTS)
		say("d25: the clock behind, the copy %s",
		    place_code_name(o->code));
	if (k >= 50 * 24 + 10 && k < 50 * 24 + 20 && o->code != PLACE_FULL)
		say("d50: the place full, the copy %s",
		    place_code_name(o->code));
	if (k >= 70 * 24 + 9 && (rec.flags & KEYS_PLACE_PENDING) &&
	    o->code == PLACE_COPIED)
		say("d70: copied, the header still pending");
	if (o->code == PLACE_DAMAGED || o->bad[0] != '\0')
		whole_due = 1;
	return (0);
}

/* A scrub's result: once a day, and each damage found. */
static void
scrubbed(const char *h, long long now, const struct place_out *o)
{
	if (o->code == PLACE_SCRUBBED || o->code == PLACE_DAMAGED) {
		if (last_scrub >= 0 && now - last_scrub < TM_SCRUB_S &&
		    now > last_scrub)
			say("%s: a scrub %lld s after the last", h,
			    now - last_scrub);
		last_scrub = now;
		n_scrubs++;
	}
	if (o->code == PLACE_DAMAGED) {
		n_damaged++;
		whole_due = 1;
	}
	/* A clean scrub of the base clears the cut's mark (o->clean). */
	if (o->code == PLACE_SCRUBBED)
		cut_due = 0;
}

/*
 * The hour's look at the anchor, as monitor_anchor_check: it
 * goes when tm_anchor_drop says why, the next copy then whole.  Each drop
 * must have its cause in the faults (the store low on d55, points off on
 * d60, the place out past 14 days from d44); each such hour must find it
 * gone.
 */
static void
anchor_look(int k, long long now)
{
	struct statvfs	 sv;
	struct tm_clock	 ck;
	const char	*why = NULL;
	time_t		 copied = 0;
	char		 h[16];
	int		 have, low, off, gone, late;

	hour_of(T0 + (long long)k * 3600, h);
	have = faccessat(tfd, POINTS_ANCHOR, F_OK, AT_SYMLINK_NOFOLLOW) == 0;
	if (have && fstatvfs(sfd, &sv) == 0) {
		if (rec.anchor.copy[0] != '\0' &&
		    points_hour_parse(rec.anchor.hour, &copied) != 0)
			copied = 0;
		clock_at(now, copied, &ck);
		why = tm_anchor_drop(points_on, points_room(sv.f_bavail,
		    sv.f_blocks), ck.thin, (time_t)now, copied);
	}
	low = k >= 55 * 24 && k < 55 * 24 + 6;
	off = k >= 60 * 24 + 8 && k < 61 * 24 + 8;
	/* The last copy d30 05Z or so: due from d44 on, gone by 08Z. */
	gone = k >= 44 * 24 && k < 45 * 24 + 12;
	late = k >= 44 * 24 + 8 && k < 45 * 24 + 12;
	if (why != NULL) {
		if (!low && !off && !gone && copied != 0)
			say("%s: the anchor dropped with no cause: %s", h, why);
		if (unlinkat(tfd, POINTS_ANCHOR, 0) != 0)
			say("%s: the anchor not dropped", h);
		n_anchor++;
		n_anchor_low += low;
		n_anchor_off += off;
		n_anchor_age += gone && copied != 0;
		whole_due = 1;
		return;
	}
	if (have && (low || off || late))
		say("%s: the anchor kept: %s", h, low ? "the store under 5%" :
		    off ? "points off" : "no copy for over 14 days");
}

/*
 * One hour: the work, the point, the copy and a scrub due.  The rules
 * each step checks are said as they break.
 */
static void
step(int k, int days)
{
	struct place_out	o;
	struct tm_merged	m;
	char			h[16];
	long long		t, now;
	uint32_t		was;
	int			code, kill_ms = 0, cut_ms = 0, idle, mode, jobs;
	int			cut_pt = 0, hr = k % 24;
	static int		scrub_pulled;

	(void)days;
	t = T0 + (long long)k * 3600;
	if (at(k, 25, 12))
		t -= 30 * 3600;		/* the clock set back */
	/* d65: an hour 400 days ahead, no network time to confirm it. */
	synced = !at(k, 65, 12);
	if (at(k, 65, 12)) {
		t += 400LL * 86400;
		boot_known = 0;		/* a boot on the wrong clock */
	}
	now = t + 120;
	hour_of(t, h);

	/* A boot each morning: the monitor's state anew. */
	if (hr == 8)
		boot();
	if (at(k, 30, 6))
		place_in = 0;
	if (at(k, 45, 12)) {
		place_in = 1;
		tm_round_poke(&rd);	/* the disk's add */
	}
	if (at(k, 50, 10) && place_fill(1) != 0)
		say("d50: the place not filled");
	if (at(k, 50, 20)) {
		if (place_fill(0) != 0)
			say("d50: the place's filler not removed");
	}
	/* 2% free: under the 5% rule, over the 1% one (every point gone). */
	if (at(k, 55, 0) && fill_to(sfd, store_pct(2)) != 0)
		say("d55: the store not filled");
	if (at(k, 55, 6) && unlinkat(sfd, "filler", 0) != 0)
		say("d55: the store's filler not removed");
	if (at(k, 60, 8))
		points_on = 0;
	if (at(k, 61, 8))
		points_on = 1;
	if (at(k, 70, 9) && rekey() != 0)
		say("d70: the password change's record");
	if (at(k, 15, 11)) {
		if (spoil_newest() != 0)
			say("d15: the newest copy not spoiled");
	}
	if (at(k, 47, 9)) {
		if (rot_newest() != 0)
			say("d47: the place's block not rotted");
	}
	if (at(k, 20, 10)) {
		if (drop_newest() != 0)
			say("d20: the newest copy not removed");
		else
			whole_due = 1;
	}
	if (at(k, 3, 14))
		kill_ms = 2500;
	if (at(k, 10, 15))
		cut_ms = 2500;
	if (at(k, 80, 13))
		cut_pt = 1 + (int)(rnd() % 20000);

	/* The work: a quiet night now and then; nights mostly idle. */
	idle = (hr < 6 && rnd() % 10 < 7) || (rnd() % 20 == 0);
	/* The first hour works: its point, the first, holds its line. */
	if (kill_ms > 0 || cut_ms > 0 || k == 0)
		idle = 0;
	if (work(h, idle) != 0 || ((kill_ms > 0 || cut_ms > 0) &&
	    big_write() != 0))
		say("%s: the work failed", h);
	anchor_look(k, now);
	code = point(k, t, now, cut_pt);
	if (cut_pt)
		boot();		/* after the cut: the point whole, or none */
	if (code == POINTS_TAKEN) {
		tm_round_poke(&rd);	/* as monitor_points_finish */
	}
	/* The monitor's round: the jobs the tick runs this hour. */
	rd.off = !points_on && !(rec.flags & KEYS_PLACE_PENDING);
	for (jobs = 0; jobs < 4 && (mode = tm_round_next(&rd,
	    (uint64_t)now * 1000)) >= 0; jobs++) {
		if (tm_round_pick(&rd, mode, &disk, place_in ? 1 : 0) < 0) {
			tm_round_over(&rd, mode);
			break;
		}
		if (mode == PLACE_JOB_COPY) {
			if (copy_hour(k, now, kill_ms, cut_ms, &o, &m) != 0) {
				tm_round_over(&rd, mode);
				break;
			}
			kill_ms = 0;
			if (cut_ms > 0) {
				boot();	/* the power cut: the record as marked */
				break;
			}
		} else {
			if (job(PLACE_JOB_SCRUB, -1, NULL, now, at(k, 85, 14) &&
			    !scrub_pulled ? 2500 : 0, 0, &o, &m, &was) != 0)
				say("%s: the scrub's rig", h);
			if (at(k, 85, 14) && !scrub_pulled) {
				scrub_pulled = 1;
				if (!job_killed)
					say("%s: the pull came after the "
					    "scrub ended", h);
			}
			scrubbed(h, now, &o);
		}
		tm_round_end(&rd, mode, &o, &m, disk, (uint64_t)now * 1000,
		    15 * 60 * 1000);
	}
	return;
}



/* The copies the place lists, by swmtool place list: their hours. */
static int
place_hours(const char *pf, char hours[][16], int max)
{
	char	line[256];
	FILE	*fp;
	int	n = 0;

	if (run((const char *[]){ swmtool, "place", "list", "--tree", tree,
	    "--vmlog", vmlog, "--passwords", pf, place, "", USER, NULL },
	    out) != 0 || (fp = fopen(out, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL && n < max) {
		char	*p = line;

		while (*p == ' ')
			p++;
		if (strlen(p) >= 12 && p[8] == 'T' && p[11] == 'Z') {
			memcpy(hours[n], p, 12);
			hours[n++][12] = '\0';
		}
	}
	(void)fclose(fp);
	return (n);
}

/*
 * The end, in a mount namespace of its own (/mnt a tmpfs, as rescue has
 * it): every copy the place lists opened by swmtool with the new
 * password, compared or refused; the old password refused.  The rules
 * broken, said; their count is the exit.
 */
static int
restores(int last)
{
	static char	hours[512][16];
	uint8_t		got[SHA256_LEN];
	char		name[KEYS_COPY_NAME_LEN + 1], ofile[3 * PATH_MAX];
	uint64_t	p;
	long long	kk;
	time_t		ht;
	int		n, i, b, dfd, isbad, opened, any, recent, bads = 0;
	int		phys_bad[512];

	if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC |
	    MS_PRIVATE, NULL) != 0 || mount("tmpfs", "/mnt", "tmpfs",
	    MS_NOSUID, "mode=0755") != 0)
		return (1);
	if ((n = place_hours(last >= 70 * 24 + 9 ? pwf : oldpwf, hours,
	    512)) < 0) {
		say("the end: swmtool place list failed (see %s)", out);
		return (1);
	}
	printf("    the place lists %d copies\n", n);
	if (n == 0)
		say("the end: the place lists no copy");
	if ((dfd = place_mount()) < 0) {
		say("the end: the place not mounted");
		return (1);
	}
	for (i = 0; i < n; i++) {
		phys_bad[i] = 0;
		if (keys_copy_name(rec.place.names, hours[i], name) != 0)
			continue;
		/* A copy before d70's change: its era's name. */
		if ((p = phys_of(dfd, name, 100)) == 0 &&
		    keys_copy_name(era_names, hours[i], name) == 0)
			p = phys_of(dfd, name, 100);
		for (b = 0; b < nbad; b++)
			if (p != 0 && p == bad[b] && bad_still(b))
				phys_bad[i] = 1;
	}
	place_umount(dfd);
	for (i = 0; i < n; i++) {
		if (points_hour_parse(hours[i], &ht) != 0)
			continue;
		kk = ((long long)ht - T0) / 3600;
		isbad = phys_bad[i];
		(void)snprintf(ofile, sizeof(ofile), "%s.%d", out, i);
		opened = run((const char *[]){ swmtool, "place", "open",
		    "--tree", tree, "--vmlog", vmlog, "--passwords",
		    last >= 70 * 24 + 9 ? pwf : oldpwf,
		    "--store", rstore, hours[i], place, "", USER, NULL },
		    ofile) == 0;
		if (opened) {
			/* What rescue shows: the files, the log replayed. */
			if (tree_hash("/mnt/" USER "/place", got) != 0)
				say("%s: restored, not read", hours[i]);
			else {
				any = 0;
				for (b = 0; kk >= 0 && kk < HOURS_MAX &&
				    b < hrs[kk].njobs; b++)
					any |= memcmp(got, hrs[kk].jr[b],
					    SHA256_LEN) == 0;
				if (!any) {
					say("%s: restored WRONG BYTES (no "
					    "point it was copied from)",
					    hours[i]);
					bads++;
				}
			}
			if (isbad)
				say("%s: its first block is a bad one, yet "
				    "opened", hours[i]);
			(void)run((const char *[]){ swmtool, "close", USER,
			    NULL }, NULL);
		} else if (!isbad)
			say("%s: refused, its blocks good (see %s)", hours[i],
			    ofile);
	}
	/* Every copy of the last 24 hours the run copied is listed. */
	for (kk = 0; kk <= last; kk++) {
		char	hh[16];

		if (!hrs[kk].copied || hrs[kk].now <= T0 + (long long)last *
		    3600 - POINTS_HOURLY)
			continue;
		hour_of(T0 + kk * 3600, hh);
		recent = 0;
		for (i = 0; i < n; i++)
			recent |= strcmp(hours[i], hh) == 0;
		if (!recent)
			say("%s: copied within the last day, not on the place",
			    hh);
	}
	if (last >= 70 * 24 + 9 && place_hours(oldpwf, hours, 512) >= 0)
		say("the old password still opens the place");
	return (bads);
}

/*
 * The last line of travel.log in the home image name in the store, the
 * image mapped under the home key and mounted: recover 0, read-only with
 * norecovery (rescue's way); 1, a scratch clone of it mounted with its
 * log replayed.  Into lastl ("" none); 0, or -1 (not mapped or mounted).
 */
static int
last_line(const char *name, int recover, char *lastl, size_t len)
{
	struct dmcrypt	pc;
	char		pt[2 * PATH_MAX], p[3 * PATH_MAX], line[64];
	char		pnode[64];
	FILE		*fp;
	int		fd, rc = -1;

	lastl[0] = '\0';
	(void)snprintf(pt, sizeof(pt), "%s/pt", dir);
	(void)mkdir(pt, 0700);
	(void)snprintf(pnode, sizeof(pnode), "/dev/tmon-pt-%d", (int)getpid());
	if (recover) {
		int	src;

		(void)unlinkat(sfd, "scratch.img", 0);
		if ((src = openat(tfd, name, O_RDONLY | O_CLOEXEC)) < 0)
			return (-1);
		fd = openat(sfd, "scratch.img", O_RDWR | O_CREAT | O_EXCL |
		    O_CLOEXEC, 0600);
		if (fd >= 0 && ioctl(fd, FICLONE, src) != 0) {
			(void)close(fd);
			fd = -1;
		}
		(void)close(src);
	} else
		fd = openat(tfd, name, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || dmcrypt_open(fd, homekey, sizeof(homekey),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, pnode, NULL, &pc) != 0) {
		if (fd >= 0)
			(void)close(fd);
		goto out;
	}
	if (mount(pnode, pt, "xfs", recover ? 0 : MS_RDONLY, recover ?
	    "nouuid" : "norecovery,nouuid") == 0) {
		(void)snprintf(p, sizeof(p), "%s/travel.log", pt);
		if ((fp = fopen(p, "r")) != NULL) {
			while (fgets(line, sizeof(line), fp) != NULL)
				(void)snprintf(lastl, len, "%s", line);
			(void)fclose(fp);
		}
		(void)umount(pt);
		rc = 0;
	}
	(void)dmcrypt_close(&pc);
	(void)unlink(pnode);
	lastl[strcspn(lastl, "\n")] = '\0';
out:
	if (recover)
		(void)unlinkat(sfd, "scratch.img", 0);
	return (rc);
}

static int	n_norec_bad, n_rec_bad;

/*
 * The store at the end: each point the bytes it was taken with, holding
 * its hour last in travel.log, mapped and mounted read-only; the keep
 * rule's three promises at now.
 */
static void
points_end(long long now)
{
	static struct points_found	f[POINTS_MAX];
	uint8_t				got[SHA256_LEN];
	char				h[16], lastl[64], rl[64];
	long long			kk, dk[POINTS_MAX], wk[POINTS_MAX];
	long				n, i, j;

	if ((n = points_now(now, f)) < 0) {
		say("the end: the points not found");
		return;
	}
	printf("    the store keeps %ld points\n", n);
	for (i = 0; i < n; i++) {
		kk = ((long long)f[i].hour - T0) / 3600;
		hour_of(f[i].hour, h);
		if (kk < 0 || kk >= HOURS_MAX || !hrs[kk].taken) {
			say("%s: a point the run did not take", h);
			continue;
		}
		if (hash_at(tfd, f[i].name, got) != 0 ||
		    memcmp(got, hrs[kk].ph, SHA256_LEN) != 0) {
			say("%s: the point's bytes CHANGED since taken", h);
			continue;
		}
		if (last_line(f[i].name, 0, lastl, sizeof(lastl)) != 0) {
			say("%s: the point does not map or mount", h);
			continue;
		}
		if (strcmp(lastl, h) != 0) {
			n_norec_bad++;
			(void)last_line(f[i].name, 1, rl, sizeof(rl));
			if (strcmp(rl, h) != 0)
				n_rec_bad++;
			say("%s: the point's travel.log, read as rescue does "
			    "(norecovery), ends \"%s\"; its log replayed, \"%s\"",
			    h, lastl, rl);
		}
	}
	/* Every hour of the last day taken is kept. */
	for (kk = 0; kk < HOURS_MAX; kk++) {
		int	there = 0;

		if (!hrs[kk].taken || T0 + kk * 3600 <= now - POINTS_HOURLY ||
		    T0 + kk * 3600 > now)
			continue;
		for (i = 0; i < n; i++)
			there |= f[i].hour == T0 + kk * 3600;
		if (!there) {
			hour_of(T0 + kk * 3600, h);
			say("%s: taken within the last day, not kept", h);
		}
	}
	/* Older: at most one a UTC day (the last week), one a week. */
	for (i = 0; i < n; i++) {
		dk[i] = (long long)f[i].hour / 86400;
		wk[i] = ((long long)f[i].hour - 4 * 86400) / (7 * 86400);
	}
	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++) {
			int	ia = f[i].hour <= now - POINTS_HOURLY;
			int	ja = f[j].hour <= now - POINTS_HOURLY;
			int	iw = f[i].hour <= now - POINTS_DAILY;
			int	jw = f[j].hour <= now - POINTS_DAILY;

			if (!ia || !ja || iw != jw)
				continue;
			if ((!iw && dk[i] == dk[j]) || (iw && wk[i] == wk[j])) {
				hour_of(f[j].hour, h);
				say("%s: kept beside a newer point of its %s",
				    h, iw ? "week" : "day");
			}
		}
}

static int
suite(int argc, char **argv)
{
	char		 self[3 * PATH_MAX], sdev[64];
	struct place_out o;
	const char	*e;
	time_t		 w0;
	int		 days = 92, step_s = 0, k, fd, st, bads, nout;
	pid_t		 pid;

	printf("time travel over months, for real:\n");
	tally_unplanned();
	if (argc != 2) {
		fprintf(stderr, "usage: test_months tree\n");
		return (2);
	}
	tree = argv[1];
	if ((e = getenv("TM_DAYS")) != NULL)
		days = atoi(e);
	if ((e = getenv("TM_STEP_S")) != NULL)
		step_s = atoi(e);
	rng = (e = getenv("TM_SEED")) != NULL ? strtoull(e, NULL, 0) : 1;
	if (rng == 0)
		rng = 1;
	if (days < 1 || days > DAYS_MAX || step_s < 0) {
		fprintf(stderr, "test_months: TM_DAYS 1-%d, TM_STEP_S >= 0\n",
		    DAYS_MAX);
		return (2);
	}
	if (geteuid() != 0 || access("/dev/kvm", R_OK | W_OK) != 0 ||
	    access("/dev/mapper/control", F_OK) != 0 ||
	    run((const char *[]){ "mkfs.xfs", "-V", NULL }, NULL) != 0)
		tally_skip("needs root, /dev/kvm, device-mapper and mkfs.xfs");
	(void)snprintf(self, sizeof(self), "%s", argv[0]);
	(void)snprintf(dir, sizeof(dir), "%s/months.XXXXXX", dirname(self));
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	e2e_state_rig(dir);
	(void)snprintf(simg, sizeof(simg), "%s/store.img", dir);
	(void)snprintf(store, sizeof(store), "%s/store", dir);
	(void)snprintf(homemnt, sizeof(homemnt), "%s/home", dir);
	(void)snprintf(place, sizeof(place), "%s/place.img", dir);
	(void)snprintf(mnt, sizeof(mnt), "%s/mnt", dir);
	(void)snprintf(vmlog, sizeof(vmlog), "%s/vm.log", dir);
	(void)snprintf(pwf, sizeof(pwf), "%s/pw", dir);
	(void)snprintf(oldpwf, sizeof(oldpwf), "%s/oldpw", dir);
	(void)snprintf(rstore, sizeof(rstore), "%s/rstore", dir);
	(void)snprintf(out, sizeof(out), "%s/out", dir);
	/* swmtool built with the TEST key: its --tree and --vmlog. */
	(void)snprintf(swmtool, sizeof(swmtool),
	    "%s/build/regress/swmtool-test", tree);
	(void)snprintf(node, sizeof(node), "/dev/tmon-home-%d", (int)getpid());
	arc4random_buf(master, sizeof(master));
	arc4random_buf(homekey, sizeof(homekey));
	if (mkdir(store, 0700) != 0 || mkdir(homemnt, 0700) != 0 ||
	    mkdir(mnt, 0700) != 0 || mkdir(rstore, 0700) != 0 ||
	    put(pwf, USER " " PASS2 "\n") != 0 ||
	    put(oldpwf, USER " " PASS1 "\n") != 0 ||
	    make_fs(simg, STORE_SIZE) != 0 || make_fs(place, PLACE_SIZE) != 0 ||
	    (slfd = loop_on(simg, 0, sdev, sizeof(sdev))) < 0 ||
	    mount(sdev, store, "xfs", 0, NULL) != 0) {
		tally_check(0,
		    "rig: the store and the place, XFS with reflink");
		goto clean;
	}
	store_on = 1;
	sfd = open(store, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (sfd < 0 || keys_tt_dir(master, SESS, tdir) != 0 ||
	    mkdirat(sfd, POINTS_STORE_DIR, 0700) != 0 ||
	    (fd = openat(sfd, POINTS_STORE_DIR, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) < 0 || mkdirat(fd, tdir, 0700) != 0 ||
	    (tfd = openat(fd, tdir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    close(fd) != 0 || (fd = openat(sfd, "home", O_RDWR | O_CREAT |
	    O_EXCL | O_CLOEXEC, 0600)) < 0 || ftruncate(fd, HOME_SIZE) != 0 ||
	    pwrite(fd, "LUKS\xba\xbe", 6, 0) != 6 || fsync(fd) != 0 ||
	    dmcrypt_open(fd, homekey, sizeof(homekey),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, &dc) != 0) {
		tally_check(0, "rig: the home image, LUKS-framed, mapped");
		goto clean;
	}
	/* fd is dc.img_fd now: its flock held for the mapping's life. */
	if (run((const char *[]){ "mkfs.xfs", "-q", "-f", node, NULL },
	    NULL) != 0 || mount(node, homemnt, "xfs", 0, NULL) != 0) {
		tally_check(0, "rig: the home's XFS");
		goto clean;
	}
	home_on = 1;

	/* The place made, F11's way: a job of its own, the record after. */
	{
		struct backup_vm	vm;
		struct place_job	j;
		struct place_made	pm;
		int			kv[2], mo[2], ks;
		pid_t			kp;

		memset(&j, 0, sizeof(j));
		memset(&pm, 0, sizeof(pm));
		j.mode = PLACE_JOB_MAKE;
		j.by_ms = mono_ms() + TM_PLACE_MAKE_MS;
		/* The session's directory, as F11's make (place_sess_path). */
		(void)place_sess_path("", USER, j.path, sizeof(j.path));
		j.point_fd = j.anchor_fd = -1;
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
		    kv) != 0 || pipe(mo) != 0 || vm_up(&vm, -1) != 0) {
			tally_check(0, "rig: the backup VM");
			goto clean;
		}
		/* The key child, as the monitor's: the password its own. */
		if ((kp = fork()) == 0) {
			(void)close(kv[0]);
			(void)close(mo[0]);
			(void)place_make_child(kv[1], mo[1], PASS1, homekey,
			    LABEL, &pm);
			_exit(0);
		}
		(void)close(kv[1]);
		(void)close(mo[1]);
		j.keys_fd = kv[0];
		(void)place_run(&vm, &j, &o);
		backup_vm_kill(&vm);
		(void)close(kv[0]);
		if (read(mo[0], &pm, sizeof(pm)) != (ssize_t)sizeof(pm) ||
		    pm.verdict != 0)
			o.code = PLACE_FAILED;
		(void)close(mo[0]);
		(void)waitpid(kp, &ks, 0);
		explicit_bzero(&j, sizeof(j));
		memset(&rec, 0, sizeof(rec));
		rec.kind = KEYS_PLACE_USB;
		rec.place = pm.place;
		memcpy(rec.hdr, pm.hdr, sizeof(rec.hdr));
		explicit_bzero(&pm, sizeof(pm));
		(void)snprintf(rec.addr, sizeof(rec.addr), "usb:%s/%s", o.uuid,
		    USER);
		tally_check(o.code == PLACE_MADE,
		    "rig: the place made on a blank "
		    "XFS, its header under the password");
		if (o.code != PLACE_MADE)
			goto clean;
	}

	printf("  %d days, an hour a step%s (seed %llu):\n", days,
	    step_s > 0 ? ", paced" : "", (unsigned long long)rng);
	for (k = 0; k < days * 24; k++) {
		w0 = time(NULL);
		step(k, days);
		if (k % 24 == 23) {
			printf("    day %d: %d points, %d copies (%d whole, %d "
			    "base read first), %d scrubs (%d damaged), %d "
			    "behind, %d full, %d store low, %d killed, %d "
			    "anchor drops\n", k / 24, n_points, n_copies,
			    n_whole, n_checked, n_scrubs, n_damaged, n_behind,
			    n_full, n_lowstore, n_killed, n_anchor);
			fflush(stdout);
		}
		while (step_s > 0 && time(NULL) - w0 < step_s)
			(void)usleep(100000);
	}
	k = days * 24 - 1;
	/* Never a pass with nothing done: most hours worked are points. */
	tally_check(n_points >= days * 12 && n_copies >= days * 10,
	    "the hours worked taken as points and copied (not a run of "
	    "nothing)");
	tally_check(nviolall == 0,
	    "every hour's rules held: a base read first only "
	    "after a cut, a whole copy only when due, a scrub a day, a clock "
	    "behind and a full place writing nothing");
	/*
	 * Each damage found once, a day after it at the latest: by the
	 * scrub, or first by the next copy's read-back of the chunks it
	 * carries from its base.
	 */
	if (days > 16)
		tally_check(n_damaged == (days > 48 ? 2 : 1),
		    "the spoiled copy (and the rotted block) found by the "
		    "scrub or the next copy, once each");
	tally_check(n_checked == n_checked_due && (days <= 10 ||
	    n_checked_due >= 2), "a base read back first exactly after each "
	    "copy cut short (d3's pull, d10's power cut), never else");
	/* None while the place is out, d30 06Z to d45 12Z. */
	nout = days > 45 ? 15 : days > 30 ? days - 30 : 0;
	tally_check(n_scrubs >= days - 2 - nout && n_scrubs <= days + 4,
	    "a scrub a day the place is in");
	if (days > 61)
		tally_check(n_anchor_low == 1 && n_anchor_off == 1 &&
		    n_anchor_age == 1, "the anchor dropped once for each "
		    "cause: the store low, points off, 14 days with no copy");
	/* The faults fired: a store low and a place full that never were
	 * test nothing. */
	if (days > 56)
		tally_check(n_lowstore == 6,
		    "d55: the store under 5%% free, no point "
		    "those hours");
	if (days > 51)
		tally_check(n_full == n_full_due && n_full_due >= 1,
		    "d50: the place "
		    "full, every copy refused, none else");

	nviol = nviolall = 0;
	printf("  the end: the store\n");
	points_end(T0 + (long long)k * 3600 + 120);
	printf("    %d points read wrong as rescue reads them (norecovery), "
	    "%d wrong with their log replayed\n", n_norec_bad, n_rec_bad);
	tally_check(nviolall == 0,
	    "every point the bytes it was taken with, its "
	    "travel.log its hour's; the last day's all kept, one a day and a "
	    "week before");

	nviol = nviolall = 0;
	printf("  the end: the place, restored by swmtool place open\n");
	if (home_on && umount(homemnt) == 0)
		home_on = 0;
	fflush(stdout);
	if ((pid = fork()) == 0) {
		st = restores(k) != 0 || nviolall != 0 ? 1 : 0;
		fflush(stdout);
		_exit(st);
	}
	bads = pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ?
	    WEXITSTATUS(st) : 1;
	tally_check(bads == 0,
	    "every copy on the place restores to the point it "
	    "was copied from, or is refused when its block is a bad one; "
	    "the last day's copies all there; the old password refused");

clean:
	if (home_on)
		(void)umount(homemnt);
	if (dc.name[0] != '\0')
		(void)dmcrypt_close(&dc);
	(void)unlink(node);
	if (tfd >= 0)
		(void)close(tfd);
	if (sfd >= 0)
		(void)close(sfd);
	if (store_on)
		(void)umount(store);
	loop_off(slfd);
	if (tally_failed() == 0)
		(void)run((const char *[]){ "rm", "-rf", "--one-file-system",
		    dir, NULL }, NULL);
	else
		printf("  (the scratch kept: %s)\n", dir);
	return (tally_done());
}

int
main(int argc, char **argv)
{
	return (e2e_watch("test_months", WATCHDOG_S, suite, argc, argv));
}
