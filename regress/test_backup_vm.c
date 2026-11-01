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
 * test_backup_vm -- the backup VM for real, and the corners that can
 * lose or corrupt a copy (make check-backup-vm;
 * doc/design-timemachine-place.md, "Tests"): swm-vmm booting the signed
 * backup image in its backup VM mode, a place on its disk (an XFS image
 * made here, with a file of the owner's on it), a point on its
 * read-only disk, and dom0's end of the bus driven as the copy child
 * will drive it.  Each copy is written, read back with nothing cached
 * and compared, and only then published.
 *
 *   copies     a whole copy and a delta, each its point byte for byte,
 *              the first as it was; the owner's file untouched
 *   writer     a copy that appeared while one was written: OTHER,
 *              nothing published
 *   orphans    a copy's data with no manifest, swept at the next mount
 *   killed     the VM killed while it writes: nothing published, the
 *              .part swept, every earlier copy whole
 *   rot        a block of a published copy changed on the place, a
 *              chunk of one made a hole: the read-back finds both
 *   ioerr      the place's disk failing writes in the middle of a copy:
 *              the copy ends, said, nothing published, the place opens
 *              after with every earlier copy
 *   full       a place too small for the copy: FULL, nothing written
 *   garbled    a place whose file system is garbled: the VM says so,
 *              answers, and powers off
 *
 * Root (the rot and ioerr legs mount the place and put it under
 * device-mapper), KVM and mkfs.xfs, or SKIP.  In a scratch directory
 * beside this binary; every mount there.  As root it runs under
 * e2e_watch: past WATCHDOG_S it is killed, its device-mapper resumed and
 * removed, its mounts and loops swept; "-s" sweeps a run left so.
 *
 * usage: test_backup_vm tree (its swm-vmm and signed backup blob)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* fallocate */
#endif

#include "lib/libsession/backup_vm.h"
#include "lib/libsession/mon_points.h"
#include "regress/e2e.h"
#include "regress/tally.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <linux/falloc.h>	/* FALLOC_FL_PUNCH_HOLE */
#include <linux/fs.h>		/* FICLONE */
#include <linux/loop.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Past it the supervisor kills the run and sweeps its rig (e2e.h). */
#define WATCHDOG_S	1800

/* The job's end, as the monitor gives one (backup_vm refuses none). */
#define VM_JOB_MS	(10ULL * 60 * 1000)

static void
vm_end(struct backup_vm *vm)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	vm->by_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec /
	    1000000 + VM_JOB_MS;
}

#define MIB		(1024 * 1024)
#define PT_SIZE		(16 * MIB)
#define BIG_SIZE	(768 * MIB)
#define PLACE_SIZE	(2048LL * MIB)
#define SMALL_SIZE	(320LL * MIB)	/* about mkfs.xfs's least */
#define REPLY_MS	120000
#define RMAX		64

#define C1	"c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1"
#define C2	"c2c2c2c2c2c2c2c2c2c2c2c2c2c2c2c2"
#define C3	"c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3"
#define C4	"c4c4c4c4c4c4c4c4c4c4c4c4c4c4c4c4"
#define C5	"c5c5c5c5c5c5c5c5c5c5c5c5c5c5c5c5"
#define C8	"c8c8c8c8c8c8c8c8c8c8c8c8c8c8c8c8"
#define C9	"c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9"

static const char	*tree;
static char	dir[PATH_MAX], place[2 * PATH_MAX], point[2 * PATH_MAX];
static char	big[2 * PATH_MAX], anchor[2 * PATH_MAX], vmlog[2 * PATH_MAX];
static char	small[2 * PATH_MAX], garbled[2 * PATH_MAX];
static char	mnt[2 * PATH_MAX];
static char	*buf;			/* a reply's payload */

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

static int
fill(int fd, off_t off, size_t len, int c)
{
	static char	b[MIB];
	size_t		n, k;

	memset(b, c, sizeof(b));
	for (n = 0; n < len; n += k) {
		k = len - n < sizeof(b) ? len - n : sizeof(b);
		if (pwrite(fd, b, k, off + (off_t)n) != (ssize_t)k)
			return (-1);
	}
	return (fdatasync(fd));
}

static struct backup_vm	vm;

static int
cmd(uint16_t type, const void *p1, size_t l1, const void *p2, size_t l2,
    struct backup_reply *r, size_t *extra, uint32_t max)
{
	return (backup_vm_cmd(&vm, type, p1, l1, p2, l2, r, extra, max));
}

static int
name_cmd(uint16_t type, const char *name, const void *p, size_t l,
    struct backup_reply *r, size_t *extra)
{
	char	n[BACKUP_NAME_MAX];

	memset(n, 0, sizeof(n));
	(void)snprintf(n, sizeof(n), "%s", name);
	return (cmd(type, n, sizeof(n), p, l, r, extra,
	    BACKUP_PAYLOAD_MAX - sizeof(*r)));
}

/* points_ranges' runs as the wire's. */
struct runs {
	size_t			n;
	struct backup_range	r[RMAX];
};

static int
runs_add(void *arg, uint64_t off, uint64_t len, int data)
{
	struct runs	*s = arg;

	if (s->n == RMAX)
		return (-1);
	memset(&s->r[s->n], 0, sizeof(s->r[s->n]));
	s->r[s->n].off = off;
	s->r[s->n].len = len;
	s->r[s->n++].data = (uint32_t)data;
	return (0);
}

static int
ranges_of(const char *a, const char *b, struct runs *ru)
{
	int	fa = -1, fb, rv;

	memset(ru, 0, sizeof(*ru));
	if ((a != NULL && (fa = open(a, O_RDONLY)) < 0) ||
	    (fb = open(b, O_RDONLY)) < 0)
		return (-1);
	rv = points_ranges(fa, fb, runs_add, ru);
	if (fa >= 0)
		(void)close(fa);
	(void)close(fb);
	return (rv);
}

/* COPY of name from base over the runs ru, its manifest man. */
static int
copy_write(const char *name, const char *base, const struct runs *ru,
    const char *man, uint64_t size, char part[BACKUP_PART_LEN],
    uint64_t *w)
{
	struct backup_copy	c;

	memset(&c, 0, sizeof(c));
	(void)snprintf(c.name, sizeof(c.name), "%s", name);
	(void)snprintf(c.base, sizeof(c.base), "%s", base);
	c.size = size;
	c.nranges = (uint32_t)ru->n;
	c.manlen = (uint32_t)strlen(man);
	return (backup_vm_copy(&vm, &c, ru->r, man, part, w));
}

/*
 * The place's file name read back with READ, O_DIRECT, len bytes in
 * 16 MiB reads, compared with the local file want.  1 when they match.
 */
static int
read_is(const char *name, const char *want, uint64_t len)
{
	static char	got[BACKUP_READ_MAX], w[BACKUP_READ_MAX];
	uint64_t	off;
	uint32_t	n, g;
	int		fd, ok = 1;

	if ((fd = open(want, O_RDONLY)) < 0)
		return (0);
	for (off = 0; ok && off < len; off += n) {
		n = len - off < BACKUP_READ_MAX ? (uint32_t)(len - off) :
		    BACKUP_READ_MAX;
		ok = backup_vm_read(&vm, name, off, n, got, &g) == BACKUP_OK &&
		    g == n && pread(fd, w, n, (off_t)off) == (ssize_t)n &&
		    memcmp(got, w, n) == 0;
	}
	(void)close(fd);
	return (ok);
}

/* LIST: 1 when a file of the place is name; 0 when not; -1 no list. */
static int
listed(const char *name)
{
	size_t	len, i, n;

	if (backup_vm_list(&vm, &len) != BACKUP_OK)
		return (-1);
	for (i = 0; i < len; i += n + 1) {
		n = strlen(vm.buf + i);
		if (strcmp(vm.buf + i, name) == 0)
			return (1);
	}
	return (0);
}

/* 1 when no file on the place ends in ".part". */
static int
no_part(void)
{
	size_t	len, i, n;

	if (backup_vm_list(&vm, &len) != BACKUP_OK)
		return (0);
	for (i = 0; i < len; i += n + 1) {
		n = strlen(vm.buf + i);
		if (n > 5 && strcmp(vm.buf + i + n - 5, ".part") == 0)
			return (0);
	}
	return (1);
}

/* The backup VM on the place disk pdisk and the point pt.  0, or -1. */
static int
boot(const char *pdisk, const char *pt)
{
	char	err[256];
	int	pfd, rfd, lfd, rv;

	if ((pfd = open(pdisk, O_RDWR | O_CLOEXEC)) < 0 ||
	    (rfd = open(pt, O_RDONLY | O_CLOEXEC)) < 0 ||
	    (lfd = open(vmlog, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	rv = backup_vm_start_tree(&vm, tree, pfd, rfd, lfd, err, sizeof(err));
	if (rv != 0)
		printf("    %s\n", err);
	else
		vm_end(&vm);
	/* The lease is the open file's: ours go, the VM's hold it. */
	(void)close(pfd);
	(void)close(rfd);
	(void)close(lfd);
	return (rv);
}

static int
done(void)
{
	return (backup_vm_done(&vm) == 0);
}

/* An XFS image's UUID, bytes 32 to 47 of its superblock, as text. */
static int
xfs_uuid(const char *img, char *out, size_t len)
{
	uint8_t	u[16];
	int	fd, ok;

	if ((fd = open(img, O_RDONLY)) < 0)
		return (-1);
	ok = pread(fd, u, sizeof(u), 32) == (ssize_t)sizeof(u);
	(void)close(fd);
	(void)snprintf(out, len, "%02x%02x%02x%02x-%02x%02x-%02x%02x-"
	    "%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4],
	    u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14],
	    u[15]);
	return (ok ? 0 : -1);
}

/* MOUNT the place whose image is img (its UUID read from there). */
static int
mount_place(const char *img, struct backup_reply *r)
{
	char	uuid[BACKUP_UUID_TEXT], got[BACKUP_UUID_TEXT];
	int	rc;

	if (xfs_uuid(img, uuid, sizeof(uuid)) != 0)
		return (-1);
	rc = backup_vm_mount_usb(&vm, uuid, "", r, got);
	return (rc == BACKUP_OK && strcmp(got, uuid) != 0 ? -1 : rc);
}

/* path to a free loop device: its fd (held), its name in dev. */
static int
loop_on(const char *path, char *dev, size_t len)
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
	if ((ffd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
		(void)close(lfd);
		return (-1);
	}
	memset(&lc, 0, sizeof(lc));
	lc.fd = (unsigned int)ffd;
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
	(void)ioctl(lfd, LOOP_CLR_FD, 0);
	(void)close(lfd);
}

/* An XFS image of size at path, with the owner's file ("mine\n"). */
static int
make_place(const char *path, long long size)
{
	char	own[3 * PATH_MAX], proto[3 * PATH_MAX], spec[4 * PATH_MAX];
	int	fd, ok;

	(void)snprintf(own, sizeof(own), "%s/owner", dir);
	(void)snprintf(proto, sizeof(proto), "%s/proto", dir);
	(void)snprintf(spec, sizeof(spec), "/\n0 0\nd--755 0 0\n"
	    "owner ---644 0 0 %s\n$\n$\n", own);
	ok = (fd = open(own, O_CREAT | O_TRUNC | O_WRONLY, 0644)) >= 0 &&
	    write(fd, "mine\n", 5) == 5 && close(fd) == 0 &&
	    (fd = open(proto, O_CREAT | O_TRUNC | O_WRONLY, 0644)) >= 0 &&
	    write(fd, spec, strlen(spec)) == (ssize_t)strlen(spec) &&
	    close(fd) == 0 && (fd = open(path, O_CREAT | O_TRUNC | O_RDWR,
	    0600)) >= 0 && ftruncate(fd, size) == 0 && close(fd) == 0 &&
	    run((const char *[]){ "mkfs.xfs", "-q", "-f", "-m", "reflink=1",
	    "-p", proto, path, NULL }) == 0;
	(void)unlink(own);
	(void)unlink(proto);
	return (ok ? 0 : -1);
}

/* A whole copy, then a delta; each read back before it is published. */
static void
leg_copies(void)
{
	struct backup_reply	r;
	struct runs		ru;
	char			part[BACKUP_PART_LEN], pn[BACKUP_NAME_MAX];
	size_t			extra;
	uint64_t		w;
	int			pt, an;

	tally_check(ranges_of(NULL, point, &ru) == 0 && ru.n == 2,
	    "copies: the point's data, two runs");
	if (boot(place, point) != 0) {
		tally_check(0, "copies: swm-vmm started");
		return;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK &&
	    (r.flags & BACKUP_P_NEED) == BACKUP_P_NEED &&
	    (r.flags & BACKUP_P_CLONE) != 0 && r.a > 0 && r.b > r.a,
	    "copies: the place mounted by UUID, the probe all, reflink");
	tally_check(copy_write(C1, "", &ru, "manifest1", PT_SIZE, part, &w) ==
	    BACKUP_OK && w == MIB + 4096 && listed(C1) == 0,
	    "copies: a whole copy written, not yet published");
	(void)snprintf(pn, sizeof(pn), "%s.%s.part", C1, part);
	tally_check(read_is(pn, point, PT_SIZE),
	    "copies: read back O_DIRECT, the point byte for byte");
	tally_check(backup_vm_publish(&vm, C1, part) == BACKUP_OK &&
	    listed(C1) == 1 &&
	    listed(C1 ".m") == 1 && no_part(),
	    "copies: published, the copy and its manifest, no .part left");
	tally_check(read_is(C1, point, PT_SIZE),
	    "copies: the published copy, the point byte for byte");
	tally_check(name_cmd(BACKUP_GET, "owner", NULL, 0, &r, &extra) ==
	    BACKUP_OK && extra == 5 && memcmp(vm.buf, "mine\n", 5) == 0,
	    "copies: the owner's file as it was");
	tally_check(done(), "copies: DONE, the VM off");

	/* The anchor: the point as C1 has it; then the point moves. */
	pt = open(point, O_RDWR);
	an = open(anchor, O_CREAT | O_TRUNC | O_RDWR, 0600);
	tally_check(pt >= 0 && an >= 0 && ioctl(an, FICLONE, pt) == 0 &&
	    fill(pt, 4 * MIB, 4096, 'z') == 0 && fallocate(pt,
	    FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 8 * MIB, 4096) == 0,
	    "copies: the point moved, a write and a punch since");
	(void)close(pt);
	(void)close(an);
	tally_check(ranges_of(anchor, point, &ru) == 0 && ru.n == 2,
	    "copies: the delta's runs, a write and a punch");
	if (boot(place, point) != 0) {
		tally_check(0, "copies: swm-vmm started again");
		return;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK,
	    "copies: the place again");
	tally_check(copy_write(C2, C1, &ru, "manifest2", PT_SIZE, part, &w) ==
	    BACKUP_OK && w == 4096 && backup_vm_publish(&vm, C2, part) == BACKUP_OK,
	    "copies: a delta from the first, 4 KiB written, published");
	tally_check(read_is(C2, point, PT_SIZE),
	    "copies: the delta, the point byte for byte");
	tally_check(read_is(C1, anchor, PT_SIZE),
	    "copies: the first copy as it was");
	tally_check(copy_write(C2, C1, &ru, "manifest2", PT_SIZE, part, &w) ==
	    BACKUP_OK && backup_vm_publish(&vm, C2, part) == BACKUP_EXISTS && no_part(),
	    "copies: a name taken, EXISTS, nothing left");
	tally_check(name_cmd(BACKUP_GET, "../" C1, NULL, 0, &r, &extra) ==
	    BACKUP_BAD, "copies: a name not the place's, BAD");

	/* Another writer: a copy appears while one is written. */
	tally_check(copy_write(C3, C2, &ru, "manifest3", PT_SIZE, part, &w) ==
	    BACKUP_OK && name_cmd(BACKUP_PUT, C8, "x", 1, &r, &extra) ==
	    BACKUP_OK && name_cmd(BACKUP_PUT, C8 ".m", "x", 1, &r,
	    &extra) == BACKUP_OK && backup_vm_publish(&vm, C3, part) == BACKUP_OTHER &&
	    listed(C3) == 0 && no_part(),
	    "writer: a copy appeared mid-copy: OTHER, nothing published");

	/* An orphan: a copy's data with no manifest, as a crash leaves. */
	tally_check(name_cmd(BACKUP_PUT, C9, "x", 1, &r, &extra) == BACKUP_OK,
	    "orphans: a copy's data alone on the place");
	tally_check(done(), "copies: DONE, the VM off");
	if (boot(place, point) != 0) {
		tally_check(0, "orphans: swm-vmm started");
		return;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK && listed(C9) == 0 &&
	    listed(C8) == 1 && listed(C1) == 1,
	    "orphans: swept at the mount, every copy kept");
	tally_check(name_cmd(BACKUP_UNLINK, C8, NULL, 0, &r, &extra) ==
	    BACKUP_OK && name_cmd(BACKUP_UNLINK, C8 ".m", NULL, 0, &r,
	    &extra) == BACKUP_OK, "orphans: the other writer's copy gone");
	tally_check(done(), "orphans: DONE, the VM off");
}

/* The VM killed while it writes a copy of the big point. */
static void
leg_killed(void)
{
	struct backup_reply	r;
	struct runs		ru;
	char			part[BACKUP_PART_LEN];
	int			rc;
	uint64_t		w;

	tally_check(ranges_of(NULL, big, &ru) == 0 && ru.n >= 1,
	    "killed: the big point's runs");
	if (boot(place, big) != 0) {
		tally_check(0, "killed: swm-vmm started");
		return;
	}
	/*
	 * Killed 300 ms into the copy, or, on a disk fast enough, with its
	 * .part files written and not published: either way before PUBLISH.
	 */
	tally_check(mount_place(place, &r) == BACKUP_OK &&
	    ((rc = (vm.ms = 300, copy_write(C4, "", &ru, "manifest4",
	    BIG_SIZE, part, &w))) == -1 || rc == BACKUP_OK),
	    "killed: a copy of 512 MiB under way, the VM killed");
	backup_vm_kill(&vm);
	if (boot(place, point) != 0) {
		tally_check(0, "killed: swm-vmm started again");
		return;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK && listed(C4) == 0 &&
	    no_part(), "killed: nothing published, the .part swept");
	tally_check(read_is(C1, anchor, PT_SIZE) && read_is(C2, point,
	    PT_SIZE), "killed: every earlier copy byte for byte");
	tally_check(done(), "killed: DONE, the VM off");
}

/*
 * The place mounted here (root), a block of C1 changed and the first
 * 4 KiB of C2 made a hole, as rot or someone with the place would.
 */
static int
spoil(void)
{
	char	p[3 * PATH_MAX], dev[64];
	int	lfd, fd, ok = 0;

	if ((lfd = loop_on(place, dev, sizeof(dev))) < 0)
		return (-1);
	if (mount(dev, mnt, "xfs", 0, NULL) == 0) {
		(void)snprintf(p, sizeof(p), "%s/%s", mnt, C1);
		ok = (fd = open(p, O_WRONLY)) >= 0 &&
		    pwrite(fd, "rot!", 4, 8192) == 4 && fsync(fd) == 0 &&
		    close(fd) == 0;
		(void)snprintf(p, sizeof(p), "%s/%s", mnt, C2);
		ok = ok && (fd = open(p, O_WRONLY)) >= 0 &&
		    fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		    0, 4096) == 0 && fsync(fd) == 0 && close(fd) == 0;
		(void)umount(mnt);
	}
	loop_off(lfd);
	return (ok ? 0 : -1);
}

static void
leg_rot(void)
{
	struct backup_reply	r;

	tally_check(spoil() == 0,
	    "rot: a block of one copy changed, a chunk of "
	    "another made a hole, on the place");
	if (boot(place, point) != 0) {
		tally_check(0, "rot: swm-vmm started");
		return;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK &&
	    !read_is(C1, anchor, PT_SIZE),
	    "rot: the changed block, read back, is not the copy's");
	tally_check(!read_is(C2, point, PT_SIZE),
	    "rot: the hole, read back as zeros, is not the copy's");
	tally_check(done(), "rot: DONE, the VM off");
}

/* dmsetup op name, table on its stdin when there is one; its status. */
static int
dm(const char *op, const char *name, const char *table)
{
	int	p[2], st, fd;
	pid_t	pid;

	if (pipe(p) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)dup2(p[0], 0);
		(void)close(p[1]);
		if ((fd = open("/dev/null", O_WRONLY)) >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execlp("dmsetup", "dmsetup", op, name, (char *)NULL);
		_exit(127);
	}
	(void)close(p[0]);
	if (table != NULL &&
	    write(p[1], table, strlen(table)) != (ssize_t)strlen(table))
		st = -1;
	(void)close(p[1]);
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* The place's disk failing every write in the middle of a copy. */
static void
leg_ioerr(void)
{
	struct backup_reply	r;
	struct runs		ru;
	char			dev[64], lin[128], err[64], node[64];
	char			part[BACKUP_PART_LEN], name[32];
	uint64_t		w;
	int			lfd, rc;

	(void)snprintf(name, sizeof(name), "ttbk-ioerr-%d", (int)getpid());
	(void)snprintf(node, sizeof(node), "/dev/mapper/%s", name);
	if ((lfd = loop_on(place, dev, sizeof(dev))) < 0) {
		tally_check(0, "ioerr: the place on a loop device");
		return;
	}
	(void)snprintf(lin, sizeof(lin), "0 %lld linear %s 0\n",
	    PLACE_SIZE / 512, dev);
	(void)snprintf(err, sizeof(err), "0 %lld error\n", PLACE_SIZE / 512);
	if (dm("create", name, lin) != 0) {
		tally_check(0, "ioerr: the place under device-mapper");
		loop_off(lfd);
		return;
	}
	(void)ranges_of(NULL, big, &ru);
	if (boot(node, big) != 0) {
		tally_check(0, "ioerr: swm-vmm started");
		goto out;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK,
	    "ioerr: the place mounted through device-mapper");
	/* Every write of the place's disk an error from here on. */
	tally_check(dm("suspend", name, NULL) == 0 && dm("load", name,
	    err) == 0 &&
	    dm("resume", name, NULL) == 0, "ioerr: the disk fails writes now");
	rc = copy_write(C5, "", &ru, "manifest5", BIG_SIZE, part, &w);
	tally_check(rc != BACKUP_OK && rc != -1,
	    "ioerr: the copy ends with an error, said");
	backup_vm_kill(&vm);
out:
	(void)dm("remove", name, NULL);
	loop_off(lfd);
	if (boot(place, point) != 0) {
		tally_check(0, "ioerr: swm-vmm started again");
		return;
	}
	tally_check(mount_place(place, &r) == BACKUP_OK && listed(C5) == 0 &&
	    no_part(), "ioerr: nothing published, the .part swept");
	tally_check(listed(C1) == 1 && listed(C2) == 1 &&
	    listed(C1 ".m") == 1 && listed(C2 ".m") == 1,
	    "ioerr: the place opens after, every earlier copy there");
	tally_check(done(), "ioerr: DONE, the VM off");
}

/* A place too small for the copy. */
static void
leg_full(void)
{
	struct backup_reply	r;
	struct runs		ru;
	char			part[BACKUP_PART_LEN];
	uint64_t		w;

	if (make_place(small, SMALL_SIZE) != 0) {
		tally_check(0, "full: a small place");
		return;
	}
	(void)ranges_of(NULL, big, &ru);
	if (boot(small, big) != 0) {
		tally_check(0, "full: swm-vmm started");
		return;
	}
	tally_check(mount_place(small, &r) == BACKUP_OK &&
	    copy_write(C1, "", &ru, "m", BIG_SIZE, part, &w) ==
	    BACKUP_FULL && listed(C1) == 0 && no_part(),
	    "full: FULL, nothing written");
	tally_check(done(), "full: DONE, the VM off");
}

/* A place whose file system is garbled past its superblock. */
static void
leg_garbled(void)
{
	struct backup_reply	r;
	static char		z[MIB];
	int			fd, rc;

	memset(z, 0x5a, sizeof(z));
	if (make_place(garbled, SMALL_SIZE) != 0 ||
	    (fd = open(garbled, O_WRONLY)) < 0 ||
	    pwrite(fd, z, sizeof(z) - 4096, 4096) !=
	    (ssize_t)sizeof(z) - 4096 || close(fd) != 0) {
		tally_check(0, "garbled: a place garbled");
		return;
	}
	if (boot(garbled, point) != 0) {
		tally_check(0, "garbled: swm-vmm started");
		return;
	}
	rc = mount_place(garbled, &r);
	tally_check(rc != BACKUP_OK && rc != -1,
	    "garbled: the mount refused, said, the VM answering");
	tally_check(done(), "garbled: DONE, the VM off");
}

static int
suite(int argc, char **argv)
{
	char		 self[PATH_MAX];
	int		 fd;

	printf("the backup VM, for real:\n");
	tally_unplanned();
	(void)signal(SIGPIPE, SIG_IGN);	/* a VM gone is a failed check */
	if (argc != 2) {
		fprintf(stderr, "usage: test_backup_vm tree\n");
		return (1);
	}
	tree = argv[1];
	if (geteuid() != 0 || access("/dev/kvm", R_OK | W_OK) != 0 ||
	    run((const char *[]){ "mkfs.xfs", "-V", NULL }) != 0 ||
	    access("/dev/mapper/control", F_OK) != 0)
		tally_skip("needs root, /dev/kvm, device-mapper and mkfs.xfs");
	if ((buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL)
		return (1);
	(void)snprintf(self, sizeof(self), "%s", argv[0]);
	(void)snprintf(dir, sizeof(dir), "%s/backup-vm.XXXXXX", dirname(self));
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	e2e_state_rig(dir);
	(void)snprintf(place, sizeof(place), "%s/place.img", dir);
	(void)snprintf(small, sizeof(small), "%s/small.img", dir);
	(void)snprintf(garbled, sizeof(garbled), "%s/garbled.img", dir);
	(void)snprintf(point, sizeof(point), "%s/point", dir);
	(void)snprintf(big, sizeof(big), "%s/big", dir);
	(void)snprintf(anchor, sizeof(anchor), "%s/anchor", dir);
	(void)snprintf(vmlog, sizeof(vmlog), "%s/vm.log", dir);
	(void)snprintf(mnt, sizeof(mnt), "%s/mnt", dir);
	if (mkdir(mnt, 0700) != 0 || make_place(place, PLACE_SIZE) != 0) {
		tally_check(0, "rig: the place's XFS, the owner's file on it");
		goto clean;
	}
	/* The points: data at 0 and 8 MiB; 512 MiB of data in 768. */
	if ((fd = open(point, O_CREAT | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, PT_SIZE) != 0 || fill(fd, 0, MIB, 'a') != 0 ||
	    fill(fd, 8 * MIB, 4096, 'b') != 0 || close(fd) != 0 ||
	    (fd = open(big, O_CREAT | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, BIG_SIZE) != 0 ||
	    fill(fd, 0, 512 * MIB, 'g') != 0 || close(fd) != 0) {
		tally_check(0, "rig: the points");
		goto clean;
	}
	leg_copies();
	leg_killed();
	leg_rot();
	leg_ioerr();
	leg_full();
	leg_garbled();
	if (tally_failed() > 0)
		printf("  (the VMs' log: %s)\n", vmlog);
clean:
	if (tally_failed() == 0) {
		(void)unlink(place);
		(void)unlink(small);
		(void)unlink(garbled);
		(void)unlink(point);
		(void)unlink(big);
		(void)unlink(anchor);
		(void)unlink(vmlog);
		(void)rmdir(mnt);
		(void)rmdir(dir);
	}
	return (tally_done());
}

int
main(int argc, char **argv)
{
	return (e2e_watch("test_backup_vm", WATCHDOG_S, suite, argc, argv));
}
