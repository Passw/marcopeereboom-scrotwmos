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
 * test_mon_place -- the copy child's work for real (make check-backup-vm;
 * doc/design-timemachine-place.md, "Copying", "The scrub", "Tests"):
 * mon_place's place_run over the backup VM booted from the tree's signed
 * image, a home image in a store beside this binary (XFS, reflink), its
 * points cloned off it hour by hour, a place on an XFS image (and one on
 * ext4, which cannot reflink).  Each copy is read back off the place,
 * whole, and compared with its point.
 *
 *   first      the first copy whole, the anchor its point's clone
 *   delta      the home changed: only what changed written, the copy
 *              its point byte for byte, the sequence one up
 *   behind     the clock behind the last copy: refused, nothing written
 *   exists     this hour's copy there: refused, nothing replaced
 *   anchor     the anchor not the record's: the next copy whole
 *   gone       the base's manifest garbled on the place: not a copy, no
 *              base, the next copy whole
 *   unclean    a copy cut short, the base rotted since: read back, found,
 *              the copy whole, the record clean after; the base whole:
 *              read back first, then a delta
 *   scrub      the newest copy read whole; a block of it rotted: damaged,
 *              its hour named
 *   pre-move   killed after the publish, before the anchor moved: the old
 *              pair still matches, the next copy a delta, its sequence
 *              past the one published
 *   post-move  killed after the anchor moved, before the record: the next
 *              copy whole
 *   renamed    the base and its manifest renamed to another hour's name:
 *              its manifest does not open there, no base, the copy whole
 *   thin       the keep set over the copies' hours: a month later, the
 *              old hours unlinked with their manifests
 *   progress   a reply limit (2.5 s) shorter than the copy (some 4 s):
 *              PROGRESS keeps it
 *   silent     the place under dm-delay, each flush 4 s, the limit 2.5 s:
 *              the agent's PROGRESS beats inside the fsync and the
 *              publish, copied; one sent only between writes
 *              left the limit to the fsync, unreachable
 *   suspend    the place under dm-linear, suspended mid-copy for 7.5 s,
 *              the limit 2.5 s, the VMM's disk thread blocked: 5 beats or
 *              more, the job alive, copied after the resume;
 *              a disk served on the vcpu froze the guest, unreachable.
 *              Suspended past the job's end: took too long, no hang
 *   rewrap     a password change pending: the next job writes h1 then
 *              h0; cut after h1, each opens with its own password
 *   noreflink  an ext4 place: whole copies, one a day
 *   full       a place at its fit margin: the job thins first, copies
 *   bighome    a 1.5 TiB home of 40 MiB of data: whole, then a delta
 *   unwritten  a home's range unwritten, read through the point (a hole
 *              in the clone): the copy scrubs whole
 *   ahead      a base 400 days ahead, the clock put right: behind until
 *              the clock is confirmed, then copied
 *   lying      a place disk that drops writes and acknowledges the
 *              flush (dm-flakey): the read-back reaches the medium,
 *              the copy failed, nothing published
 *   nfs, smb   a temporary NFS and Samba server VM on this test's own
 *              network (100.127.250.2; make -C regress netplace-vm): a first
 *              copy and the next hour's, a scrub; NFS too: two writers,
 *              the second locked out; the server killed mid-copy,
 *              nothing published, the newest copy whole after
 *
 * Root (the loop mounts that rot a copy), KVM, mkfs.xfs and mkfs.ext4,
 * reflink where this binary is, or SKIP.  As root it runs under
 * e2e_watch: past WATCHDOG_S it is killed, its device-mapper resumed and
 * removed, its mounts and loops swept; "-s" sweeps a run left so.
 *
 * usage: test_mon_place tree (its swm-vmm and signed backup blob)
 *   env: MON_PLACE_ONLY=lying, full, ahead, bighome, unwritten,
 *        progress, silent or suspend  that leg alone
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libsession/backup_vm.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_tm.h"
#include "regress/e2e.h"
#include "regress/netplace.h"
#include "regress/tally.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <linux/fs.h>		/* FICLONE */
#include <linux/loop.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MIB		(1024 * 1024)
#define HOME_SIZE	(64 * MIB)
#define BIG_SIZE	(1536LL * MIB)
#define PLACE_SIZE	(2048LL * MIB)
#define BIGPLACE_SIZE	(4096LL * MIB)
#define LABEL		"home-marco"
#define T0		1792900800	/* 2026-10-25T08Z, a whole hour */
/* Past it the supervisor kills the run and sweeps its rig (e2e.h). */
#define WATCHDOG_S	3600

static const char	*tree;
static char		 dir[PATH_MAX], place[2 * PATH_MAX], home[2 * PATH_MAX];
static char		 vmlog[2 * PATH_MAX], mnt[2 * PATH_MAX];
static char		 bigplace[2 * PATH_MAX], extplace[2 * PATH_MAX];
static char		 big[2 * PATH_MAX];
static char		 anchor[KEYS_POINT_NAME_LEN + 1];
static struct keys_place_rec	rec;
static size_t		 runs_cap;	/* a job's runs_max: 0, the payload's */
static int		 thin_wait;	/* a job's: the clock unconfirmed */
static int		 store = -1;
static uint8_t		*rbuf, *pbuf;

static int
run(const char *const argv[])
{
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if ((fd = open("/dev/null", O_WRONLY)) >= 0) {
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

/* len bytes of c at off in path. */
static int
fill(const char *path, off_t off, size_t len, int c)
{
	static char	b[MIB];
	size_t		n;
	int		fd, ok = 1;

	memset(b, c, sizeof(b));
	if ((fd = open(path, O_WRONLY)) < 0)
		return (-1);
	for (; len > 0 && ok; len -= n, off += (off_t)n) {
		n = len < sizeof(b) ? len : sizeof(b);
		ok = pwrite(fd, b, n, off) == (ssize_t)n;
	}
	ok = ok && fsync(fd) == 0;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* The hour k hours after T0, as a point names it. */
static void
hour(int k, char out[16])
{
	memset(out, 0, 16);
	(void)points_hour(T0 + (time_t)k * 3600, out);
}

/* The home cloned to the point for hour k: point.<k>, open read-only. */
static int
point_of(const char *img, int k)
{
	char	p[3 * PATH_MAX];
	int	src, dst, fd;

	(void)snprintf(p, sizeof(p), "%s/point.%d", dir, k);
	(void)unlink(p);
	if ((src = open(img, O_RDONLY)) < 0)
		return (-1);
	if ((dst = open(p, O_CREAT | O_EXCL | O_WRONLY, 0600)) < 0) {
		(void)close(src);
		return (-1);
	}
	fd = ioctl(dst, FICLONE, src) == 0 && fsync(dst) == 0 ? 0 : -1;
	(void)close(src);
	(void)close(dst);
	return (fd == 0 ? open(p, O_RDONLY | O_CLOEXEC) : -1);
}

/* An XFS (or ext4) image of size at path, empty. */
static int
make_fs(const char *path, long long size, int ext4)
{
	int	fd;

	if ((fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, size) != 0 || close(fd) != 0)
		return (-1);
	if (ext4)
		return (run((const char *[]){ "mkfs.ext4", "-q", "-F", path,
		    NULL }) == 0 ? 0 : -1);
	return (run((const char *[]){ "mkfs.xfs", "-q", "-f", "-m",
	    "reflink=1", path, NULL }) == 0 ? 0 : -1);
}

/* The file system UUID of img, by blkid. */
static int
fs_uuid(const char *img, char *out, size_t len)
{
	char	cmd[3 * PATH_MAX];
	FILE	*f;
	int	ok;

	(void)snprintf(cmd, sizeof(cmd), "blkid -o value -s UUID %s", img);
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	ok = fgets(out, (int)len, f) != NULL;
	(void)pclose(f);
	if (!ok)
		return (-1);
	out[strcspn(out, "\n")] = '\0';
	return (out[0] != '\0' ? 0 : -1);
}

/* The record for the place at img: a new place's keys, no anchor yet. */
static int
rec_for(struct keys_place_rec *r, const char *img)
{
	uint8_t	hk[KEYS_HOME_KEY_LEN];
	char	uuid[64];

	memset(r, 0, sizeof(*r));
	memset(hk, 0x42, sizeof(hk));
	r->kind = KEYS_PLACE_USB;
	if (fs_uuid(img, uuid, sizeof(uuid)) != 0 ||
	    keys_place_new(&r->place, hk, LABEL) != 0)
		return (-1);
	(void)snprintf(r->addr, sizeof(r->addr), "usb:%s/", uuid);
	return (0);
}

/* A VM's job given an end, as the monitor's (backup_vm refuses none). */
static void
vm_end(struct backup_vm *vm)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	vm->by_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec /
	    1000000 + TM_PLACE_BASE_MS;
}

/*
 * A network target's VM (img NULL): its NIC a tap on the test's bridge,
 * tap1 or tap (netplace.h); a USB place's: img its disk.  0, -1.
 */
static int
vm_up(struct backup_vm *vm, const char *img, int pfd, const char *tap)
{
	char	err[256];
	int	dfd = -1, lfd, nfd = -1, rc;

	if ((lfd = open(vmlog, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	if (img != NULL)
		dfd = open(img, O_RDWR | O_CLOEXEC);
	else
		nfd = netplace_tap(tap != NULL ? tap : NETPLACE_TAP1);
	if ((img != NULL && dfd < 0) || (img == NULL && nfd < 0)) {
		(void)close(lfd);
		return (-1);
	}
	rc = backup_vm_start_tree_net(vm, tree, dfd, pfd, lfd, nfd,
	    img == NULL ? (tap != NULL && strcmp(tap, NETPLACE_TAP2) == 0 ?
	    NETPLACE_IP2 : NETPLACE_IP1) : NULL, err, sizeof(err));
	if (dfd >= 0)
		(void)close(dfd);
	if (nfd >= 0)
		(void)close(nfd);
	(void)close(lfd);
	if (rc != 0)
		printf("    %s\n", err);
	else
		vm_end(vm);
	return (rc);
}

/* The place mounted: a USB one by its UUID, a network one by the record. */
static int
mount_any(struct backup_vm *vm, const char *img, struct backup_reply *r)
{
	char	uuid[64], got[BACKUP_UUID_TEXT];

	if (img == NULL)
		return (backup_vm_mount_net(vm, rec.kind == KEYS_PLACE_NFS ?
		    BACKUP_NFS : BACKUP_SMB, rec.addr + 4, rec.user, rec.pass,
		    r));
	if (fs_uuid(img, uuid, sizeof(uuid)) != 0)
		return (-1);
	return (backup_vm_mount_usb(vm, uuid, "", r, got));
}

/*
 * One job on the place at img: the VM booted with img and the point
 * (pfd, -1 for a scrub), place_run, the VM gone after; a copy's anchor
 * moved then, as the monitor's anchor child does.  ms 0: the limit as it
 * is.
 */
static int
job(const char *img, int mode, int pfd, int k, int ms,
    struct place_out *o)
{
	struct backup_vm	vm;
	struct place_job	j;
	int			afd, rc;

	memset(o, 0, sizeof(*o));
	if (vm_up(&vm, img, pfd, NULL) != 0)
		return (-1);
	if (ms > 0)
		vm.ms = ms;
	memset(&j, 0, sizeof(j));
	j.mode = mode;
	j.rec = rec;
	j.point_fd = pfd;
	hour(k, j.hour);
	afd = openat(store, anchor, O_RDONLY | O_CLOEXEC);
	j.anchor_fd = afd;
	j.now = T0 + (time_t)k * 3600 + 60;
	j.runs_max = runs_cap;
	j.thin_wait = thin_wait;
	rc = place_run(&vm, &j, o);
	if (afd >= 0)
		(void)close(afd);
	backup_vm_kill(&vm);
	if (rc == PLACE_COPIED && mode == PLACE_JOB_COPY) {
		place_anchor_end(o, place_anchor_move(store, anchor, pfd,
		    &o->anchor) == 0);
		rc = o->code;
	}
	return (rc);
}

/*
 * A job as the monitor runs one (mon_tm): the record marked unclean
 * before, the job given it as it was, the result merged after.
 */
static int
job_merged(const char *img, int mode, int pfd, int k, struct place_out *o)
{
	struct keys_place_rec	marked;
	struct tm_merged	m;
	uint32_t		was;
	int			rc;

	/* As tm_place_begin: a copy's marked, a scrub's not. */
	was = mode == PLACE_JOB_COPY ? tm_place_mark(&rec) : rec.flags &
	    KEYS_PLACE_UNCLEAN;
	marked = rec;
	tm_place_unmark(&rec, was);
	rc = job(img, mode, pfd, k, 0, o);
	rec = marked;
	tm_place_merge(&rec, o, mode, was, 0, T0 + (time_t)k * 3600 + 60, &m);
	return (rc);
}

/* A copy job for hour k, its point the home now; the record merged. */
static int
copy_at(const char *img, int k, struct place_out *o)
{
	int	pfd, rc;

	if ((pfd = point_of(home, k)) < 0)
		return (-1);
	rc = job_merged(img, PLACE_JOB_COPY, pfd, k, o);
	(void)close(pfd);
	return (rc);
}

/* points_ranges' callback: counted. */
static int
count_run(void *arg, uint64_t off, uint64_t len, int data)
{
	(void)off;
	(void)len;
	(void)data;
	(*(size_t *)arg)++;
	return (0);
}

/* The newest copy and its manifest removed from the place. */
static int
drop(int dfd, const char *name)
{
	char	mn[KEYS_COPY_NAME_LEN + 3];

	(void)snprintf(mn, sizeof(mn), "%s.m", name);
	return (unlinkat(dfd, mn, 0) == 0 && unlinkat(dfd, name, 0) == 0 ?
	    0 : -1);
}

/*
 * The copy of hour k at the place, read back whole off it, nothing
 * cached, is the point of hour k byte for byte.
 */
static int
copy_is(const char *img, int k)
{
	struct backup_vm	vm;
	struct backup_reply	r;
	char			h[16], name[KEYS_COPY_NAME_LEN + 1], p[3 *
				    PATH_MAX];
	uint32_t		g, n;
	off_t			off, size;
	int			pfd, ok;

	hour(k, h);
	(void)snprintf(p, sizeof(p), "%s/point.%d", dir, k);
	if (keys_copy_name(rec.place.names, h, name) != 0 ||
	    (pfd = open(p, O_RDONLY)) < 0)
		return (0);
	size = lseek(pfd, 0, SEEK_END);
	ok = vm_up(&vm, img, -1, NULL) == 0;
	ok = ok && mount_any(&vm, img, &r) == BACKUP_OK;
	for (off = 0; ok && off < size; off += n) {
		n = size - off < (off_t)BACKUP_READ_MAX ? (uint32_t)(size -
		    off) : BACKUP_READ_MAX;
		ok = backup_vm_read(&vm, name, (uint64_t)off, n, rbuf, &g) ==
		    BACKUP_OK && g == n && pread(pfd, pbuf, n, off) ==
		    (ssize_t)n && memcmp(rbuf, pbuf, n) == 0;
	}
	if (ok)
		(void)backup_vm_done(&vm);
	backup_vm_kill(&vm);
	(void)close(pfd);
	return (ok);
}

/* The place at img loop-mounted at mnt, fn on the copy of hour k. */
static int
on_place(const char *img, int k, int (*fn)(int, const char *))
{
	struct loop_config	lc;
	char			dev[64], h[16], name[KEYS_COPY_NAME_LEN + 1];
	int			cfd, nr, lfd, ffd, dfd, ok = 0;

	hour(k, h);
	if (keys_copy_name(rec.place.names, h, name) != 0 ||
	    (cfd = open("/dev/loop-control", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	nr = ioctl(cfd, LOOP_CTL_GET_FREE);
	(void)close(cfd);
	(void)snprintf(dev, sizeof(dev), "/dev/loop%d", nr);
	if (nr < 0 || (lfd = open(dev, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if ((ffd = open(img, O_RDWR | O_CLOEXEC)) < 0) {
		(void)close(lfd);
		return (-1);
	}
	memset(&lc, 0, sizeof(lc));
	lc.fd = (unsigned int)ffd;
	if (ioctl(lfd, LOOP_CONFIGURE, &lc) == 0) {
		if (mount(dev, mnt, "xfs", 0, NULL) == 0) {
			if ((dfd = open(mnt, O_RDONLY | O_DIRECTORY)) >= 0) {
				ok = fn(dfd, name) == 0 && syncfs(dfd) == 0;
				(void)close(dfd);
			}
			(void)umount(mnt);
		}
		(void)ioctl(lfd, LOOP_CLR_FD, 0);
	}
	(void)close(ffd);
	(void)close(lfd);
	return (ok ? 0 : -1);
}

/* A byte of the copy's data, in its first chunk, changed. */
static int
rot(int dfd, const char *name)
{
	int	fd, ok;

	if ((fd = openat(dfd, name, O_WRONLY)) < 0)
		return (-1);
	ok = pwrite(fd, "rot!", 4, 4096) == 4 && fsync(fd) == 0;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* The copy's manifest garbled: it no longer opens. */
static int
garble(int dfd, const char *name)
{
	char	mn[64];
	int	fd, ok;

	(void)snprintf(mn, sizeof(mn), "%s.m", name);
	if ((fd = openat(dfd, mn, O_WRONLY)) < 0)
		return (-1);
	ok = pwrite(fd, "x", 1, 100) == 1 && fsync(fd) == 0;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* The copy and its manifest renamed to hour 600's name. */
static int
rename_away(int dfd, const char *name)
{
	char	h[16], to[KEYS_COPY_NAME_LEN + 1], a[64], b[64];

	hour(600, h);
	if (keys_copy_name(rec.place.names, h, to) != 0)
		return (-1);
	(void)snprintf(a, sizeof(a), "%s.m", name);
	(void)snprintf(b, sizeof(b), "%s.m", to);
	return (renameat(dfd, name, dfd, to) == 0 &&
	    renameat(dfd, a, dfd, b) == 0 ? 0 : -1);
}

/* How many copies (manifests) the place at img holds. */
static int	ncopies;
static int
count(int dfd, const char *name)
{
	char	p[64];
	int	k;

	(void)name;
	ncopies = 0;
	for (k = -2; k < 24 * 40; k++) {
		char	h[16], n[KEYS_COPY_NAME_LEN + 1];

		hour(k, h);
		if (keys_copy_name(rec.place.names, h, n) != 0)
			return (-1);
		(void)snprintf(p, sizeof(p), "%s.m", n);
		if (faccessat(dfd, p, F_OK, 0) == 0)
			ncopies++;
	}
	return (0);
}

static void
legs_copies(void)
{
	struct place_out	o;
	struct keys_place_anchor a;
	char			keep[KEYS_POINT_NAME_LEN + 8];
	int			rc;

	rc = copy_at(place, 0, &o);
	tally_check(rc == PLACE_COPIED && o.whole && rec.anchor.seq == 1 &&
	    faccessat(store, anchor, F_OK, 0) == 0 && copy_is(place, 0),
	    "first: copied whole, the anchor set, the copy its point");

	/* Two chunks of the home changed, one of them past its data. */
	rc = fill(home, 3 * MIB + 100, 9000, 'q') == 0 &&
	    fill(home, 40 * MIB, MIB, 'r') == 0 ? copy_at(place, 1, &o) : -1;
	tally_check(rc == PLACE_COPIED && !o.whole && !o.checked &&
	    o.written > 0 &&
	    o.written <= 2 * MIB + 9000 && rec.anchor.seq == 2 &&
	    copy_is(place, 1) && copy_is(place, 0),
	    "delta: only what changed written, the copy its point, the "
	    "first as it was");

	rc = copy_at(place, -1, &o);
	tally_check(rc == PLACE_BEHIND && rec.anchor.seq == 2,
	    "behind: the clock behind the last copy, refused");
	/* The home changed since: a publish over the copy would show. */
	{
		char	p1[3 * PATH_MAX], old1[3 * PATH_MAX + 8];

		(void)snprintf(p1, sizeof(p1), "%s/point.1", dir);
		(void)snprintf(old1, sizeof(old1), "%s.old", p1);
		rc = rename(p1, old1) == 0 && fill(home, 2 * MIB, 4096, 'E') ==
		    0 ? copy_at(place, 1, &o) : -1;
		rc = rename(old1, p1) == 0 ? rc : -1;
		tally_check(rc == PLACE_EXISTS && copy_is(place, 1),
		    "exists: this hour's copy there, the home changed since: "
		    "refused, the copy as it was");
	}

	rec.anchor.ino ^= 1;
	rc = fill(home, 5 * MIB, 4096, 's') == 0 ? copy_at(place, 2, &o) :
	    -1;
	tally_check(rc == PLACE_COPIED && o.whole && strstr(o.why,
	    "the anchor is not the record's") != NULL && copy_is(place, 2),
	    "anchor: not the record's, the copy whole");

	rc = on_place(place, 2, garble) == 0 && fill(home, 6 * MIB, 4096,
	    't') == 0 ? copy_at(place, 3, &o) : -1;
	tally_check(rc == PLACE_COPIED && o.whole && strstr(o.why,
	    "the last copy is gone") != NULL && copy_is(place, 3),
	    "gone: the base's manifest garbled, no base, the copy whole");

	rec.flags |= KEYS_PLACE_UNCLEAN;
	rc = on_place(place, 3, rot) == 0 && fill(home, 7 * MIB, 4096,
	    'u') == 0 ? copy_at(place, 4, &o) : -1;
	{
		char	h3[16];

		hour(3, h3);
		tally_check(rc == PLACE_COPIED && o.whole &&
		    strcmp(o.bad, h3) == 0 &&
		    (rec.flags & KEYS_PLACE_UNCLEAN) == 0 &&
		    copy_is(place, 4),
		    "unclean: the rotted base found, the copy whole, the "
		    "record clean");
	}

	rc = job_merged(place, PLACE_JOB_SCRUB, -1, 4, &o);
	tally_check(rc == PLACE_SCRUBBED && o.clean && rec.scrubbed != 0,
	    "scrub: the newest copy read back whole, its time kept");
	rc = on_place(place, 4, rot) == 0 ?
	    job_merged(place, PLACE_JOB_SCRUB, -1, 4, &o) : -1;
	{
		char	h4[16];

		hour(4, h4);
		tally_check(rc == PLACE_DAMAGED && strcmp(o.bad, h4) == 0,
		    "scrub: a rotted block found, its copy's hour named");
	}
	/* The newest is damaged: the monitor's merge drops the anchor. */
	tally_check(rec.anchor.copy[0] == '\0', "scrub: damaged, the anchor "
	    "dropped by the monitor's merge");
	rc = fill(home, 8 * MIB, 4096, 'v') == 0 ? copy_at(place, 5, &o) :
	    -1;
	tally_check(rc == PLACE_COPIED && o.whole && copy_is(place, 5),
	    "scrub: the copy after a damaged one whole");

	/* Killed after the publish, before the anchor moved. */
	a = rec.anchor;
	(void)snprintf(keep, sizeof(keep), "%s.keep", anchor);
	rc = linkat(store, anchor, store, keep, 0) == 0 &&
	    fill(home, 9 * MIB, 4096, 'w') == 0 ? copy_at(place, 6, &o) : -1;
	rc = rc == PLACE_COPIED && renameat(store, keep, store, anchor) == 0;
	rec.anchor = a;
	{
		uint64_t	pub = o.anchor.seq;

		rc = rc && fill(home, 10 * MIB, 4096, 'x') == 0 ?
		    copy_at(place, 7, &o) : -1;
		tally_check(rc == PLACE_COPIED && !o.whole && !o.checked &&
		    rec.anchor.seq > pub &&
		    copy_is(place, 7) && copy_is(place, 6),
		    "pre-move: the old pair still matches, a delta, its "
		    "sequence past the one published");
	}

	/* Killed after the anchor moved, before the record was written. */
	a = rec.anchor;
	rc = fill(home, 11 * MIB, 4096, 'y') == 0 ? copy_at(place, 8, &o) :
	    -1;
	rec.anchor = a;
	rc = rc == PLACE_COPIED && fill(home, 12 * MIB, 4096, 'z') == 0 ?
	    copy_at(place, 9, &o) : -1;
	tally_check(rc == PLACE_COPIED && o.whole && copy_is(place, 9),
	    "post-move: the anchor not the record's, the next copy whole");

	/* The base renamed to another hour: no copy, no base. */
	rc = on_place(place, 9, rename_away) == 0 && fill(home, 14 * MIB,
	    4096, '2') == 0 ? copy_at(place, 10, &o) : -1;
	tally_check(rc == PLACE_COPIED && o.whole && strstr(o.why,
	    "the last copy is gone") != NULL && copy_is(place, 10),
	    "renamed: the base renamed to another hour, not a copy, the "
	    "copy whole");

	/* Cut short last time, the base whole: read back first, a delta. */
	rec.flags |= KEYS_PLACE_UNCLEAN;
	rc = fill(home, 15 * MIB, 4096, '3') == 0 ? copy_at(place, 11, &o) :
	    -1;
	tally_check(rc == PLACE_COPIED && !o.whole && o.checked &&
	    (rec.flags & KEYS_PLACE_UNCLEAN) == 0 && copy_is(place, 11),
	    "unclean: the base read back whole first, then a delta, the "
	    "record clean");

	/*
	 * More changes than a delta's runs hold: a whole copy, whose runs
	 * are the point's data alone, never a failure (the anchor stuck).
	 */
	{
		size_t	whole_runs = 0;
		int	hfd, i;

		if ((hfd = open(home, O_RDONLY)) >= 0) {
			(void)points_ranges(-1, hfd, count_run, &whole_runs);
			(void)close(hfd);
		}
		runs_cap = whole_runs + 2;
		for (i = 0, rc = 0; i < 64 && rc == 0; i++)
			rc = fill(home, 40 * MIB + (off_t)i * 16384, 512, 'R');
		rc = rc == 0 ? copy_at(place, 12, &o) : -1;
		runs_cap = 0;
		tally_check(rc == PLACE_COPIED && o.whole && strstr(o.why,
		    "too many changes") != NULL && copy_is(place, 12),
		    "runs: more changes than a delta holds, a whole copy, the "
		    "copy its point");
	}

	/*
	 * The record's copy gone from the place, an older good one there:
	 * the scrub is of the record's copy, never another the place lists.
	 */
	rc = on_place(place, 12, drop) == 0 ?
	    job_merged(place, PLACE_JOB_SCRUB, -1, 12, &o) : -1;
	tally_check(rc == PLACE_DAMAGED && rec.anchor.copy[0] == '\0',
	    "scrub: the record's copy gone, damaged, not a scrub of an "
	    "older one; the anchor dropped");

	/* A month on: the hourly copies of day one thinned. */
	rc = fill(home, 13 * MIB, 4096, '1') == 0 ?
	    copy_at(place, 24 * 30, &o) : -1;
	tally_check(rc == PLACE_COPIED && o.thinned >= 5 &&
	    on_place(place, 0, count) == 0 && ncopies >= 1 &&
	    ncopies <= 4 && copy_is(place, 24 * 30),
	    "thin: the keep set's, a month on, the old hours unlinked");
}

/*
 * A password change (D19): the record pending, the new header in it; the
 * next job writes h1 then h0, each the record's, the new password opens
 * both and the old one neither; a job cut after h1 leaves h0 the old,
 * each opening with its own password, and the next finishes it.
 */
static int
hdr_opens(const char *img, const char *name, const char *pass, uint64_t gen)
{
	struct backup_vm	vm;
	struct backup_reply	r;
	struct keys_place	p;
	uint8_t			h[KEYS_PLACE_HDR_LEN];
	char			uuid[64], got[BACKUP_UUID_TEXT], err[256];
	size_t			len;
	int			dfd, lfd, ok;

	if (fs_uuid(img, uuid, sizeof(uuid)) != 0 ||
	    (dfd = open(img, O_RDWR | O_CLOEXEC)) < 0 ||
	    (lfd = open(vmlog, O_WRONLY | O_APPEND | O_CLOEXEC)) < 0)
		return (0);
	ok = backup_vm_start_tree(&vm, tree, dfd, -1, lfd, err,
	    sizeof(err)) == 0;
	if (ok)
		vm_end(&vm);
	(void)close(dfd);
	(void)close(lfd);
	ok = ok && backup_vm_mount_usb(&vm, uuid, "", &r, got) == BACKUP_OK &&
	    backup_vm_get(&vm, name, h, sizeof(h), &len) == BACKUP_OK &&
	    len == sizeof(h) && keys_place_open(h, len, pass, NULL, &p) == 0 &&
	    p.gen == gen;
	if (ok)
		(void)backup_vm_done(&vm);
	backup_vm_kill(&vm);
	explicit_bzero(&p, sizeof(p));
	return (ok);
}

/* The header under pass for p, into the place as name (the job's PUT). */
static int
hdr_put(const char *img, const char *name, const uint8_t *h)
{
	struct backup_vm	vm;
	struct backup_reply	r;
	char			uuid[64], got[BACKUP_UUID_TEXT], err[256];
	int			dfd, lfd, ok;

	if (fs_uuid(img, uuid, sizeof(uuid)) != 0 ||
	    (dfd = open(img, O_RDWR | O_CLOEXEC)) < 0 ||
	    (lfd = open(vmlog, O_WRONLY | O_APPEND | O_CLOEXEC)) < 0)
		return (0);
	ok = backup_vm_start_tree(&vm, tree, dfd, -1, lfd, err,
	    sizeof(err)) == 0;
	if (ok)
		vm_end(&vm);
	(void)close(dfd);
	(void)close(lfd);
	ok = ok && backup_vm_mount_usb(&vm, uuid, "", &r, got) == BACKUP_OK &&
	    backup_vm_put(&vm, name, h, KEYS_PLACE_HDR_LEN) == BACKUP_OK;
	if (ok)
		(void)backup_vm_done(&vm);
	backup_vm_kill(&vm);
	return (ok);
}

static void
leg_rewrap(void)
{
	struct keys_place	p;
	struct place_out	o;
	uint8_t			h[KEYS_PLACE_HDR_LEN];
	uint64_t		g0, g1;
	int			rc, ok;

	/* The place's headers as place init left them: the old password. */
	p = rec.place;
	memset(p.home, 0x42, sizeof(p.home));
	(void)snprintf(p.label, sizeof(p.label), "%s", LABEL);
	g0 = p.gen;
	ok = keys_place_header(&p, "old-pass", h, sizeof(h)) == sizeof(h) &&
	    hdr_put(place, "h1", h) && hdr_put(place, "h0", h);
	/* The change: the record pending, the new header in it. */
	memcpy(rec.old, rec.place.master, sizeof(rec.old));
	ok = ok && keys_place_rekey(&p) == 0 &&
	    keys_place_header(&p, "new-pass", rec.hdr, sizeof(rec.hdr)) ==
	    sizeof(rec.hdr);
	g1 = p.gen;
	memcpy(rec.place.master, p.master, sizeof(p.master));
	rec.place.gen = g1;
	rec.flags |= KEYS_PLACE_PENDING;
	tally_check(ok && g1 == g0 + 1, "rewrap: the record pending, the new "
	    "header in it");

	/* Cut after h1: h1 the new, h0 the old, each its own password's. */
	ok = hdr_put(place, "h1", rec.hdr);
	tally_check(ok && hdr_opens(place, "h1", "new-pass", g1) &&
	    hdr_opens(place, "h0", "old-pass", g0) &&
	    !hdr_opens(place, "h0", "new-pass", g1),
	    "rewrap: cut after h1, each header opens with its own password");

	rc = job(place, PLACE_JOB_SCRUB, -1, 24 * 30, 0, &o);
	tally_check((rc == PLACE_SCRUBBED || rc == PLACE_DAMAGED) &&
	    o.rewrapped == g1 && hdr_opens(place, "h1", "new-pass", g1) &&
	    hdr_opens(place, "h0", "new-pass", g1) &&
	    !hdr_opens(place, "h0", "old-pass", g0),
	    "rewrap: the next job writes h1 and h0, the new password's");
	rec.flags &= ~KEYS_PLACE_PENDING;
	memset(rec.old, 0, sizeof(rec.old));
	memset(rec.hdr, 0, sizeof(rec.hdr));
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(h, sizeof(h));
}

/* The network targets: regress/netplace.h's server. */
static struct netplace	np = { .pid = -1 };

/* The record of a network target: NFS's directory n, or SMB's s. */
static int
rec_net(struct keys_place_rec *r, int kind)
{
	uint8_t	hk[KEYS_HOME_KEY_LEN];

	memset(r, 0, sizeof(*r));
	memset(hk, 0x42, sizeof(hk));
	r->kind = (uint32_t)kind;
	if (keys_place_new(&r->place, hk, LABEL) != 0)
		return (-1);
	if (kind == KEYS_PLACE_NFS)
		(void)snprintf(r->addr, sizeof(r->addr), "%s", NETPLACE_NFS);
	else {
		(void)snprintf(r->addr, sizeof(r->addr), "%s", NETPLACE_SMB);
		(void)snprintf(r->user, sizeof(r->user), "%s",
		    NETPLACE_SMB_USER);
		(void)snprintf(r->pass, sizeof(r->pass), "%s",
		    NETPLACE_SMB_PASS);
	}
	return (0);
}

/* The server gone 3 s into what pid does: killed hard, as a power cut. */
static pid_t
srv_kill_in(int secs)
{
	pid_t	k, s = np.pid;

	if ((k = fork()) == 0) {
		(void)sleep((unsigned)secs);
		(void)kill(s, SIGKILL);
		_exit(0);
	}
	return (k);
}

static void
legs_net(int kind)
{
	struct keys_place_rec	saved = rec;
	struct backup_vm	a, b;
	struct backup_reply	r;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	const char		*t = kind == KEYS_PLACE_NFS ? "nfs" : "smb";
	char			what[160];
	int			rc, rc2, pfd, st;
	pid_t			k;

	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s",
	    kind == KEYS_PLACE_NFS ? "0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f" :
	    "5b5b5b5b5b5b5b5b5b5b5b5b5b5b5b5b");
	if (rec_net(&rec, kind) != 0) {
		tally_check(0, "net: the record");
		goto out;
	}
	rc = copy_at(NULL, 100, &o);
	(void)snprintf(what, sizeof(what), "%s: the first copy whole over "
	    "the network, read back its point", t);
	tally_check(rc == PLACE_COPIED && o.whole && copy_is(NULL, 100),
	    "%s", what);
	if (rc != PLACE_COPIED)
		printf("    %d: %s\n", rc, o.why);

	/* The next hour: a delta where it clones, else none that day. */
	rc = fill(home, 15 * MIB, 4096, '3') == 0 ? copy_at(NULL, 101, &o) :
	    -1;
	(void)snprintf(what, sizeof(what), "%s: the next hour's, %s", t,
	    o.noreflink ? "no reflink there: none that day" :
	    "a delta, its point");
	tally_check(o.noreflink ? rc == PLACE_SKIPPED : rc == PLACE_COPIED &&
	    !o.whole && copy_is(NULL, 101), "%s", what);

	rc = job(NULL, PLACE_JOB_SCRUB, -1, 101, 0, &o);
	(void)snprintf(what, sizeof(what), "%s: the scrub reads the newest "
	    "copy whole", t);
	tally_check(rc == PLACE_SCRUBBED, "%s", what);

	if (kind != KEYS_PLACE_NFS)
		goto out;
	/* Two VMs on one place: the second locked out, nothing written. */
	rc = rc2 = -1;
	if (vm_up(&a, NULL, -1, NETPLACE_TAP1) == 0) {
		rc = mount_any(&a, NULL, &r);
		if (vm_up(&b, NULL, -1, NETPLACE_TAP2) == 0) {
			rc2 = mount_any(&b, NULL, &r);
			backup_vm_kill(&b);
		}
		backup_vm_kill(&a);
	}
	tally_check(rc == BACKUP_OK && rc2 == BACKUP_LOCKED,
	    "nfs: two writers on one place, the second locked out");

	/* The server gone mid-copy: nothing published, the rest whole. */
	rc = -1;
	if ((pfd = point_of(big, 102)) >= 0) {
		k = srv_kill_in(3);
		rc = job(NULL, PLACE_JOB_COPY, pfd, 102, 0, &o);
		(void)waitpid(k, &st, 0);
		(void)close(pfd);
		np.pid = -1;
		(void)waitpid(-1, &st, WNOHANG);
	}
	rc2 = netplace_start(&np) == 0 ? job(NULL, PLACE_JOB_SCRUB, -1, 102, 0, &o) :
	    -1;
	tally_check(rc != PLACE_COPIED && rc2 == PLACE_SCRUBBED &&
	    strcmp(o.last, (hour(101, what), what)) == 0,
	    "nfs: the server gone mid-copy: nothing published, the newest "
	    "copy whole after");
out:
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

static void
leg_progress(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	int			pfd, rc = -1;

	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "b1g0b1g0b1g0b1g0"
	    "b1g0b1g0b1g0b1g0");
	if (rec_for(&rec, bigplace) == 0 && (pfd = point_of(big, 0)) >= 0) {
		rc = job(bigplace, PLACE_JOB_COPY, pfd, 0, 2500, &o);
		(void)close(pfd);
	}
	tally_check(rc == PLACE_COPIED && o.whole && o.written >= BIG_SIZE / 2,
	    "progress: a copy longer than the reply limit, kept alive");
	if (rc != PLACE_COPIED)
		printf("    %d: %s\n", rc, o.why);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

static void
leg_noreflink(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	int			rc = -1, rc2 = -1;

	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "e4e4e4e4e4e4e4e4"
	    "e4e4e4e4e4e4e4e4");
	if (rec_for(&rec, extplace) == 0) {
		rc = copy_at(extplace, 0, &o);
		rc2 = rc == PLACE_COPIED && o.noreflink && o.whole ?
		    copy_at(extplace, 1, &o) : -1;
	}
	tally_check(rc == PLACE_COPIED && rc2 == PLACE_SKIPPED,
	    "noreflink: an ext4 place, a whole copy, the next that day "
	    "skipped");
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/* on_place's: a filler leaving the fit margin less 8 MiB free. */
static int
fill_near(int dfd, const char *name)
{
	struct statvfs	sv;
	uint64_t	avail, keep;
	int		fd, ok;

	(void)name;
	if (fstatvfs(dfd, &sv) != 0)
		return (-1);
	avail = (uint64_t)sv.f_bavail * sv.f_frsize;
	keep = (uint64_t)sv.f_blocks * sv.f_frsize / 100 * 5 + 8ULL * MIB;
	if (avail <= keep || (fd = openat(dfd, "filler", O_WRONLY | O_CREAT |
	    O_CLOEXEC, 0600)) < 0)
		return (-1);
	ok = fallocate(fd, 0, 0, (off_t)(avail - keep)) == 0;
	return (close(fd) == 0 && ok ? 0 : -1);
}

/*
 * A file's data as a sum: each 64 KiB block of its data extents that is
 * not all zeros, by offset, so a hole and zeros are one and a sparse
 * file of terabytes sums in the time of its data.
 */
static int
sparse_sum(int fd, uint64_t *sum)
{
	static uint8_t	b[64 * 1024];
	static const uint8_t z[64 * 1024];
	off_t		d, e, o;
	ssize_t		n;
	uint64_t	h = 1469598103934665603ULL;
	size_t		i;

	for (d = lseek(fd, 0, SEEK_DATA); d >= 0; d = lseek(fd, e,
	    SEEK_DATA)) {
		if ((e = lseek(fd, d, SEEK_HOLE)) < 0)
			return (-1);
		for (o = d - d % (off_t)sizeof(b); o < e; o += n) {
			if ((n = pread(fd, b, sizeof(b), o)) <= 0)
				return (n == 0 ? 0 : -1);
			if (memcmp(b, z, (size_t)n) == 0)
				continue;
			h ^= (uint64_t)o;
			h *= 1099511628211ULL;
			for (i = 0; i < (size_t)n; i++) {
				h ^= b[i];
				h *= 1099511628211ULL;
			}
		}
	}
	*sum = h;
	return (0);
}

static uint64_t	want_sum;

/* on_place's: the copy's sum is want_sum. */
static int
sum_is(int dfd, const char *name)
{
	uint64_t	got;
	int		fd, rc;

	if ((fd = openat(dfd, name, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	rc = sparse_sum(fd, &got);
	(void)close(fd);
	return (rc == 0 && got == want_sum ? 0 : -1);
}

/* The copy of hour k on the place at img is the point of hour k. */
static int
copy_is_sparse(const char *img, int k)
{
	char	p[3 * PATH_MAX];
	int	fd, rc;

	(void)snprintf(p, sizeof(p), "%s/point.%d", dir, k);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	rc = sparse_sum(fd, &want_sum);
	(void)close(fd);
	return (rc == 0 && on_place(img, k, sum_is) == 0);
}

/*
 * A home bigger than a 1 MiB chunk's manifest holds: 1.5 TiB
 * of image, some 40 MiB of data.  A whole copy, then a delta, each the
 * point's bytes.
 */
static void
leg_big_home(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX], h0[2 * PATH_MAX];
	int			fd, rc = -1, rc2 = -1;

	(void)snprintf(img, sizeof(img), "%s/bighome-place.img", dir);
	memcpy(h0, home, sizeof(h0));
	(void)snprintf(home, sizeof(home), "%s/bighome.img", dir);
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "f4f4f4f4f4f4f4f4"
	    "f4f4f4f4f4f4f4f4");
	if ((fd = open(home, O_CREAT | O_TRUNC | O_RDWR, 0600)) >= 0 &&
	    ftruncate(fd, 1536LL << 30) == 0 && close(fd) == 0 &&
	    fill(home, 0, 8 * MIB, 'L') == 0 &&
	    fill(home, 700LL << 30, 16 * MIB, 'M') == 0 &&
	    fill(home, (1536LL << 30) - 16 * MIB, 16 * MIB, 'N') == 0 &&
	    make_fs(img, PLACE_SIZE, 0) == 0 && rec_for(&rec, img) == 0) {
		rc = copy_at(img, 0, &o);
		printf("    bighome: %s%s%s\n", rc >= 0 ? place_code_name(rc) :
		    "the rig", o.why[0] != '\0' ? ": " : "", o.why);
		if (rc == PLACE_COPIED && fill(home, (700LL << 30) + 4 * MIB,
		    MIB, 'O') == 0)
			rc2 = copy_at(img, 1, &o);
	}
	tally_check(rc == PLACE_COPIED && copy_is_sparse(img, 0) &&
	    rc2 == PLACE_COPIED && !o.whole && copy_is_sparse(img, 1),
	    "bighome: a 1.5 TiB home, 40 MiB of data: copied whole, then a "
	    "delta, each its point's bytes");
	(void)unlink(home);
	memcpy(home, h0, sizeof(home));
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/*
 * An unwritten extent read into the page cache: SEEK_DATA
 * calls cached pages over one data, FIEMAP a hole, and a manifest built
 * from both could hold a run with a hole's hash.  A point is a reflink
 * clone, and XFS remaps an unwritten extent as a hole, so a point holds
 * none: a whole copy, the home's range then fallocated unwritten and
 * read through the point, a delta; the scrub finds it whole.  A guard,
 * should a point ever be made some other way.
 */
static void
leg_unwritten(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX];
	static char		b[2 * MIB];
	int			fd, pfd, rc = -1, rc2 = -1, rc3 = -1;

	(void)snprintf(img, sizeof(img), "%s/unwritten.img", dir);
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "f5f5f5f5f5f5f5f5"
	    "f5f5f5f5f5f5f5f5");
	if (make_fs(img, PLACE_SIZE, 0) == 0 && rec_for(&rec, img) == 0 &&
	    (fd = open(home, O_RDWR)) >= 0) {
		/* A hole there in the base. */
		(void)fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		    50 * MIB, 2 * MIB);
		(void)fsync(fd);
		rc = copy_at(img, 0, &o);
		rc2 = fallocate(fd, FALLOC_FL_KEEP_SIZE, 50 * MIB, 2 * MIB) ==
		    0 && fsync(fd) == 0 ? 0 : -1;
		(void)close(fd);
		if (rc == PLACE_COPIED && rc2 == 0 && fill(home, 30 * MIB, 4096,
		    'U') == 0 && (pfd = point_of(home, 1)) >= 0) {
			(void)pread(pfd, b, sizeof(b), 50 * MIB);
			rc2 = job_merged(img, PLACE_JOB_COPY, pfd, 1, &o);
			(void)close(pfd);
			rc3 = rc2 == PLACE_COPIED ? job_merged(img,
			    PLACE_JOB_SCRUB, -1, 1, &o) : -1;
			printf("    unwritten: %s, then %s%s%s\n",
			    place_code_name(rc2), rc3 >= 0 ?
			    place_code_name(rc3) : "no scrub", o.why[0] !=
			    '\0' ? ": " : "", o.why);
		}
	}
	tally_check(rc == PLACE_COPIED && rc2 == PLACE_COPIED &&
	    rc3 == PLACE_SCRUBBED, "unwritten: a home's range unwritten, "
	    "read through its point: the point holds a hole, the copy "
	    "scrubs whole");
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/*
 * A base named ahead of the clock: a copy taken 400 days
 * ahead, then the clock put right.  Unconfirmed, the next copy is behind
 * (the clock may be the wrong one); confirmed, the base ahead blocks
 * nothing: copied, its sequence past the base's, not behind for 400
 * days.
 */
static void
leg_ahead(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX];
	uint64_t		seq0 = 0;
	int			rc = -1, rc2 = -1;

	(void)snprintf(img, sizeof(img), "%s/ahead.img", dir);
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "f3f3f3f3f3f3f3f3"
	    "f3f3f3f3f3f3f3f3");
	if (make_fs(img, PLACE_SIZE, 0) == 0 && rec_for(&rec, img) == 0 &&
	    copy_at(img, 400 * 24, &o) == PLACE_COPIED) {
		seq0 = rec.anchor.seq;
		thin_wait = 1;
		rc2 = fill(home, 21 * MIB, 4096, 'A') == 0 ? copy_at(img, 1,
		    &o) : -1;
		thin_wait = 0;
		rc = copy_at(img, 2, &o);
		printf("    ahead: unconfirmed %s, confirmed %s%s%s\n", rc2 >= 0 ?
		    place_code_name(rc2) : "the rig", rc >= 0 ?
		    place_code_name(rc) : "the rig", o.why[0] != '\0' ? ": " :
		    "", o.why);
	}
	tally_check(rc2 == PLACE_BEHIND && rc == PLACE_COPIED &&
	    rec.anchor.seq > seq0 && copy_is(img, 2),
	    "ahead: a base 400 days ahead, the clock put right: behind while "
	    "unconfirmed, copied once confirmed, its sequence past the base's");
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/*
 * A full place recovers: thirty hourly copies, each 16 MiB of
 * its own, and a filler to the fit margin; two days on, the job thins
 * the hourlies the keep set no longer holds before its fit check, and
 * copies; it does not end full with every copy kept.
 */
static void
leg_full(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX];
	int			k, rc = -1, before = -1;

	(void)snprintf(img, sizeof(img), "%s/full.img", dir);
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "f2f2f2f2f2f2f2f2"
	    "f2f2f2f2f2f2f2f2");
	if (make_fs(img, 1024LL * MIB, 0) == 0 && rec_for(&rec, img) == 0) {
		for (k = 0, rc = PLACE_COPIED; k < 30 && rc == PLACE_COPIED;
		    k++)
			rc = fill(home, 20 * MIB, 16 * MIB, 'a' + k % 26) == 0 ?
			    copy_at(img, k, &o) : -1;
		if (rc == PLACE_COPIED && on_place(img, 0, count) == 0)
			before = ncopies;
		rc = before >= 20 && on_place(img, 0, fill_near) == 0 &&
		    fill(home, 20 * MIB, 16 * MIB, 'Z') == 0 ?
		    copy_at(img, 29 + 48, &o) : -1;
		printf("    full: %s%s%s, %u thinned\n", rc >= 0 ?
		    place_code_name(rc) : "the rig", o.why[0] != '\0' ? ": " :
		    "", o.why, o.thinned);
	}
	tally_check(before >= 20 && rc == PLACE_COPIED && on_place(img, 0,
	    count) ==
	    0 && ncopies < before && copy_is(img, 29 + 48),
	    "full: the place at its margin, the job thins what the keep set "
	    "no longer holds first, and copies");
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/*
 * A disk that lies: the place on a loop under dm-flakey, every write
 * dropped and every flush acknowledged.  The copy's read-back must reach
 * the medium (swm-vmm's place disk O_DIRECT: dom0 caches none of it) and
 * find the copy not there: failed, nothing published.  Read from dom0's
 * page cache, it would match what was written and publish.
 */
static void
leg_lying_disk(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX], loopdev[64], name[64];
	char			node[96], tbl[160];
	FILE			*f;
	long long		sectors = PLACE_SIZE / 512;
	int			rc = -1, have_dm = 0;

	(void)snprintf(img, sizeof(img), "%s/lying.img", dir);
	(void)snprintf(name, sizeof(name), "tmp-lying-%d", (int)getpid());
	(void)snprintf(node, sizeof(node), "/dev/mapper/%s", name);
	loopdev[0] = '\0';
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "f1f1f1f1f1f1f1f1"
	    "f1f1f1f1f1f1f1f1");
	if (make_fs(img, PLACE_SIZE, 0) == 0 && rec_for(&rec, img) == 0) {
		char	cmd[3 * PATH_MAX + 32];

		(void)snprintf(cmd, sizeof(cmd), "losetup -f --show %s", img);
		if ((f = popen(cmd, "r")) != NULL) {
			if (fgets(loopdev, sizeof(loopdev), f) == NULL)
				loopdev[0] = '\0';
			(void)pclose(f);
		}
		loopdev[strcspn(loopdev, "\n")] = '\0';
		(void)snprintf(tbl, sizeof(tbl), "0 %lld flakey %s 0 0 "
		    "1000000 1 drop_writes", sectors, loopdev);
		have_dm = loopdev[0] != '\0' && run((const char *[]){
		    "dmsetup", "create", name, "--table", tbl, NULL }) == 0;
		if (have_dm) {
			rc = copy_at(node, 0, &o);
			printf("    lying: %s%s%s\n", rc >= 0 ?
			    place_code_name(rc) : "the rig", o.why[0] != '\0' ?
			    ": " : "", o.why);
		}
	}
	if (!have_dm) {
		tally_skip_note(1, "lying: no dm-flakey target here");
	} else
		tally_check(rc == PLACE_DAMAGED && strstr(o.why,
		    "did not read back") !=
		    NULL, "lying: a disk that drops writes and acknowledges "
		    "the flush: the read-back reaches it, failed, nothing "
		    "published");
	if (have_dm)
		(void)run((const char *[]){ "dmsetup", "remove", name, NULL });
	if (loopdev[0] != '\0')
		(void)run((const char *[]){ "losetup", "-d", loopdev, NULL });
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/*
 * A place whose flushes take 4 s (dm-delay's third device, its flush
 * delay) and a reply limit of 2.5 s: the copy's last fsync, and the
 * publish's, are silences longer than the limit.  The agent's PROGRESS
 * beats from a thread through them: copied.
 */
static void
leg_silent(void)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX], loopdev[64], name[64];
	char			node[96], tbl[320];
	FILE			*f;
	long long		sectors = PLACE_SIZE / 512;
	int			rc = -1, have_dm = 0, pfd;

	memset(&o, 0, sizeof(o));
	(void)snprintf(img, sizeof(img), "%s/silent.img", dir);
	(void)snprintf(name, sizeof(name), "tmp-silent-%d", (int)getpid());
	(void)snprintf(node, sizeof(node), "/dev/mapper/%s", name);
	loopdev[0] = '\0';
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "5e5e5e5e5e5e5e5e"
	    "5e5e5e5e5e5e5e5e");
	if (make_fs(img, PLACE_SIZE, 0) == 0 && rec_for(&rec, img) == 0) {
		char	cmd[3 * PATH_MAX + 32];

		(void)snprintf(cmd, sizeof(cmd), "losetup -f --show %s", img);
		if ((f = popen(cmd, "r")) != NULL) {
			if (fgets(loopdev, sizeof(loopdev), f) == NULL)
				loopdev[0] = '\0';
			(void)pclose(f);
		}
		loopdev[strcspn(loopdev, "\n")] = '\0';
		(void)snprintf(tbl, sizeof(tbl), "0 %lld delay %s 0 0 %s 0 0 "
		    "%s 0 4000", sectors, loopdev, loopdev, loopdev);
		have_dm = loopdev[0] != '\0' && run((const char *[]){
		    "dmsetup", "create", name, "--table", tbl, NULL }) == 0;
		if (have_dm && (pfd = point_of(home, 0)) >= 0) {
			rc = job(node, PLACE_JOB_COPY, pfd, 0, 2500, &o);
			(void)close(pfd);
			printf("    silent: %s%s%s\n", rc >= 0 ?
			    place_code_name(rc) : "the rig", o.why[0] != '\0' ?
			    ": " : "", o.why);
		}
	}
	if (!have_dm) {
		tally_skip_note(1, "silent: no dm-delay flush delay here");
	} else
		tally_check(rc == PLACE_COPIED,
		    "silent: flushes of 4 s, a limit of "
		    "2.5 s: the PROGRESS beat through the fsync and the "
		    "publish, copied");
	if (have_dm)
		(void)run((const char *[]){ "dmsetup", "remove", name, NULL });
	if (loopdev[0] != '\0')
		(void)run((const char *[]){ "losetup", "-d", loopdev, NULL });
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

/* 1 when a thread of pid is in the kernel's uninterruptible sleep. */
static int
in_d(pid_t pid)
{
	struct dirent	*de;
	char		 p[384], b[512], *c;
	DIR		*d;
	int		 fd, n, hit = 0;

	(void)snprintf(p, sizeof(p), "/proc/%d/task", (int)pid);
	if ((d = opendir(p)) == NULL)
		return (0);
	while (!hit && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "/proc/%d/task/%s/stat", (int)pid,
		    de->d_name);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		n = (int)read(fd, b, sizeof(b) - 1);
		(void)close(fd);
		b[n > 0 ? n : 0] = '\0';
		if ((c = strrchr(b, ')')) != NULL && c[1] == ' ' && c[2] == 'D')
			hit = 1;
	}
	(void)closedir(d);
	return (hit);
}

/*
 * The place on dm-linear, suspended once the copy has written 64 MiB to
 * it: I/O held with no time limit, not a delay that may fit.  The job in
 * a child of its own: its VMM's pid, then its code and the beats heard,
 * written before the VM is killed (a VMM in D dies at the resume).  past
 * 0: held 7.5 s (3 limits), the VMM's disk thread seen in D, resumed:
 * copied, 5 beats or more.  past 1: the job's end 8 s in, held until the
 * child says: took too long, then resumed.
 */
static void
leg_suspend(int past)
{
	struct keys_place_rec	saved = rec;
	struct place_out	o;
	struct stat		st;
	char			keep[KEYS_POINT_NAME_LEN + 1];
	char			img[3 * PATH_MAX], loopdev[64], name[64];
	char			node[96], tbl[160];
	const char		*what = past ? "suspend-late" : "suspend";
	FILE			*f;
	long long		sectors = BIGPLACE_SIZE / 512, u0;
	uint32_t		res[3];
	pid_t			pid = -1, vmm = -1;
	int			rc = -1, have_dm = 0, held = 0, sawd = 0;
	int			pfd = -1, ch[2] = { -1, -1 }, i, st2;

	memset(&o, 0, sizeof(o));
	memset(res, 0, sizeof(res));
	(void)snprintf(img, sizeof(img), "%s/susp.img", dir);
	(void)snprintf(name, sizeof(name), "tmp-susp-%d", (int)getpid());
	(void)snprintf(node, sizeof(node), "/dev/mapper/%s", name);
	loopdev[0] = '\0';
	memcpy(keep, anchor, sizeof(keep));
	(void)snprintf(anchor, sizeof(anchor), "%s", "5a5a5a5a5a5a5a5a"
	    "5a5a5a5a5a5a5a5a");
	if (make_fs(img, BIGPLACE_SIZE, 0) == 0 && rec_for(&rec, img) == 0) {
		char	cmd[3 * PATH_MAX + 32];

		(void)snprintf(cmd, sizeof(cmd), "losetup -f --show %s", img);
		if ((f = popen(cmd, "r")) != NULL) {
			if (fgets(loopdev, sizeof(loopdev), f) == NULL)
				loopdev[0] = '\0';
			(void)pclose(f);
		}
		loopdev[strcspn(loopdev, "\n")] = '\0';
		(void)snprintf(tbl, sizeof(tbl), "0 %lld linear %s 0", sectors,
		    loopdev);
		have_dm = loopdev[0] != '\0' && run((const char *[]){
		    "dmsetup", "create", name, "--table", tbl, NULL }) == 0;
	}
	if (!have_dm || (pfd = point_of(big, 0)) < 0 || pipe(ch) != 0) {
		tally_check(0, "suspend: the rig (dm-linear, the big point)");
		goto out;
	}
	u0 = stat(img, &st) == 0 ? (long long)st.st_blocks * 512 : 0;
	if ((pid = fork()) == 0) {
		struct backup_vm	vm;
		struct place_job	j;
		struct timespec		ts;
		pid_t			vp;

		(void)close(ch[0]);
		if (vm_up(&vm, node, pfd, NULL) != 0)
			_exit(1);
		vp = vm.pid;
		(void)write(ch[1], &vp, sizeof(vp));
		vm.ms = 2500;
		memset(&j, 0, sizeof(j));
		j.mode = PLACE_JOB_COPY;
		j.rec = rec;
		j.point_fd = pfd;
		hour(0, j.hour);
		j.anchor_fd = -1;
		j.now = T0 + 60;
		(void)clock_gettime(CLOCK_MONOTONIC, &ts);
		if (past)
			j.by_ms = (uint64_t)ts.tv_sec * 1000 +
			    (uint64_t)ts.tv_nsec / 1000000 + 8000;
		res[0] = (uint32_t)place_run(&vm, &j, &o);
		res[1] = vm.beats;
		(void)write(ch[1], res, sizeof(res));
		backup_vm_kill(&vm);
		_exit(0);
	}
	(void)close(ch[1]);
	ch[1] = -1;
	if (pid < 0 || read(ch[0], &vmm, sizeof(vmm)) != (ssize_t)sizeof(vmm))
		goto out;
	/* Mid-copy: 64 MiB on the place, at most 60 s. */
	for (i = 0; i < 600 && stat(img, &st) == 0 && (long long)st.st_blocks *
	    512 - u0 < 64 * MIB; i++)
		(void)usleep(100000);
	held = i < 600 && run((const char *[]){ "dmsetup", "suspend", name,
	    NULL }) == 0;
	if (held && !past) {
		for (i = 0; i < 75; i++) {
			sawd |= in_d(vmm);
			(void)usleep(100000);
		}
		(void)run((const char *[]){ "dmsetup", "resume", name, NULL });
		held = 0;
	}
	if (read(ch[0], res, sizeof(res)) != (ssize_t)sizeof(res))
		res[0] = (uint32_t)-1;
	if (held)
		(void)run((const char *[]){ "dmsetup", "resume", name, NULL });
	held = 0;
	rc = (int)res[0];
	printf("    %s: %s, %u beats%s\n", what, rc >= 0 ? place_code_name(rc) :
	    "the rig", res[1], sawd ? ", the VMM's disk thread seen in D" :
	    "");
	if (past)
		tally_check(rc == PLACE_LATE,
		    "suspend-late: the place held past the "
		    "job's end: took too long, no hang");
	else
		tally_check(sawd && rc == PLACE_COPIED && res[1] >= 5,
		    "suspend: the "
		    "place held 7.5 s mid-copy, the limit 2.5 s: the beats "
		    "went on, copied after the resume");
out:
	if (held)
		(void)run((const char *[]){ "dmsetup", "resume", name, NULL });
	if (pid > 0)
		(void)waitpid(pid, &st2, 0);
	if (ch[0] >= 0)
		(void)close(ch[0]);
	if (pfd >= 0)
		(void)close(pfd);
	if (have_dm)
		(void)run((const char *[]){ "dmsetup", "remove", name, NULL });
	if (loopdev[0] != '\0')
		(void)run((const char *[]){ "losetup", "-d", loopdev, NULL });
	(void)unlink(img);
	(void)unlinkat(store, anchor, 0);
	memcpy(anchor, keep, sizeof(keep));
	rec = saved;
}

static int
suite(int argc, char **argv)
{
	char		 self[PATH_MAX];
	const char	*strict, *whole = NULL;
	int		 fd, k;

	printf("the copy child's work, for real:\n");
	tally_unplanned();
	(void)signal(SIGPIPE, SIG_IGN);
	if (argc != 2) {
		fprintf(stderr, "usage: test_mon_place tree\n");
		return (1);
	}
	tree = argv[1];
	(void)snprintf(self, sizeof(self), "%s", argv[0]);
	(void)snprintf(dir, sizeof(dir), "%s/mon-place.XXXXXX", dirname(self));
	if (geteuid() != 0 || access("/dev/kvm", R_OK | W_OK) != 0 ||
	    run((const char *[]){ "mkfs.xfs", "-V", NULL }) != 0 ||
	    run((const char *[]){ "mkfs.ext4", "-V", NULL }) != 0 ||
	    mkdtemp(dir) == NULL)
		tally_skip("needs root, /dev/kvm, mkfs.xfs and mkfs.ext4");
	e2e_state_rig(dir);
	(void)snprintf(place, sizeof(place), "%s/place.img", dir);
	(void)snprintf(bigplace, sizeof(bigplace), "%s/bigplace.img", dir);
	(void)snprintf(extplace, sizeof(extplace), "%s/ext4.img", dir);
	(void)snprintf(home, sizeof(home), "%s/home", dir);
	(void)snprintf(big, sizeof(big), "%s/big", dir);
	(void)snprintf(vmlog, sizeof(vmlog), "%s/vm.log", dir);
	(void)snprintf(mnt, sizeof(mnt), "%s/mnt", dir);
	(void)snprintf(anchor, sizeof(anchor), "%s",
	    "a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0");
	if ((rbuf = malloc(BACKUP_READ_MAX)) == NULL ||
	    (pbuf = malloc(BACKUP_READ_MAX)) == NULL)
		return (1);
	/* The store is this directory: a clone must work here. */
	if ((store = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    mkdir(mnt, 0700) != 0 ||
	    (fd = open(home, O_CREAT | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, HOME_SIZE) != 0 || close(fd) != 0 ||
	    fill(home, 0, 4 * MIB, 'a') == -1 ||
	    fill(home, 20 * MIB, 4096, 'b') == -1 ||
	    (fd = open(big, O_CREAT | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, BIG_SIZE) != 0 || close(fd) != 0 ||
	    fill(big, 0, BIG_SIZE, 'g') == -1 ||
	    (k = point_of(home, -99)) < 0) {
		whole = "no reflink where this binary is";
		goto clean;
	}
	(void)close(k);
	if (make_fs(place, PLACE_SIZE, 0) != 0 ||
	    make_fs(bigplace, BIGPLACE_SIZE, 0) != 0 ||
	    make_fs(extplace, PLACE_SIZE, 1) != 0 || rec_for(&rec, place) != 0) {
		tally_check(0, "rig: the places' file systems, the record");
		goto clean;
	}
	/* MON_PLACE_ONLY=lying: that leg alone, the rig as ever. */
	if ((strict = getenv("MON_PLACE_ONLY")) != NULL &&
	    strcmp(strict, "lying") == 0) {
		leg_lying_disk();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "full") == 0) {
		leg_full();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "ahead") == 0) {
		leg_ahead();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "bighome") == 0) {
		leg_big_home();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "unwritten") == 0) {
		leg_unwritten();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "progress") == 0) {
		leg_progress();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "silent") == 0) {
		leg_silent();
		goto clean;
	}
	if (strict != NULL && strcmp(strict, "suspend") == 0) {
		leg_suspend(0);
		leg_suspend(1);
		goto clean;
	}
	legs_copies();
	/* The network targets: the server VM made once (netplace-vm). */
	if ((k = netplace_up(&np, dir, tree)) > 0) {
		tally_skip_note(8, "no NFS and Samba server VM (make -C "
		    "regress netplace-vm)");
	} else if (k < 0)
		tally_check(0, "net: the test's network and its server up");
	else {
		legs_net(KEYS_PLACE_NFS);
		legs_net(KEYS_PLACE_SMB);
	}
	netplace_stop(&np, 0);
	leg_rewrap();
	leg_progress();
	leg_silent();
	leg_suspend(0);
	leg_suspend(1);
	leg_noreflink();
	leg_lying_disk();
	leg_full();
	leg_ahead();
	leg_big_home();
	leg_unwritten();
	if (tally_failed() > 0)
		printf("  (the VMs' log: %s)\n", vmlog);
clean:
	if (tally_failed() == 0) {
		char	cmd[3 * PATH_MAX];

		(void)snprintf(cmd, sizeof(cmd), "%s", dir);
		(void)run((const char *[]){ "rm", "-rf", "--one-file-system",
		    cmd, NULL });
	}
	explicit_bzero(&rec, sizeof(rec));
	if (whole != NULL)
		tally_skip("%s", whole);
	return (tally_done());
}

int
main(int argc, char **argv)
{
	return (e2e_watch("test_mon_place", WATCHDOG_S, suite, argc, argv));
}
