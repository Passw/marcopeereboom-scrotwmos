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
 * test_points_root -- a home's point for real (lib/libsession/mon_points.c,
 * doc/design-timemachine.md, "Tests"): a store on a loop XFS with reflink,
 * a home image in it mapped by dmcrypt_open with an XFS mounted, and the
 * point child's work run on it: a point taken; an unchanged hour skipped;
 * an hour that has its point kept as it was; the points mapped read-only
 * and mounted clean, each with the home as it was; the thinning; a child
 * killed in its suspend, the home resumed after by name; at the end no
 * mapping, mount or loop left.  Root, mkfs.xfs
 * and the dm-crypt target, or SKIP (FAIL_ON_SKIP=1 in check-root).  The
 * mounts are under this binary's directory, never /tmp.  As root it runs
 * under e2e_watch: past WATCHDOG_S it is killed, its device-mapper
 * resumed and removed, its mounts and loops swept.
 */

#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/mon_points.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <linux/loop.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "e2e.h"
#include "tally.h"

#define WATCHDOG_S	600
/* The asserts after the rig: what a skip of the rig stands for. */
#define RIG_ASSERTS	18

static char	dir[PATH_MAX], store[2 * PATH_MAX], home[2 * PATH_MAX];
static char	pt[2 * PATH_MAX];
static char	simg[2 * PATH_MAX], hnode[64], pnode[64];
static uint8_t	key[64];

/* Run argv, its output away; its exit status, or -1. */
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

/* path to a free loop device; its fd (held), its name in dev. */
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
	lc.info.lo_flags = LO_FLAGS_AUTOCLEAR;
	if (ioctl(lfd, LOOP_CONFIGURE, &lc) != 0) {
		(void)close(ffd);
		(void)close(lfd);
		return (-1);
	}
	(void)close(ffd);
	return (lfd);
}

/* 1 when /dev/loop<nr> has no file behind it (nr -1: none was made). */
static int
loop_gone(int nr)
{
	char		p[64];
	struct stat	st;

	(void)snprintf(p, sizeof(p), "/sys/block/loop%d/loop/backing_file",
	    nr);
	return (nr < 0 || stat(p, &st) != 0);
}

static int
put(const char *name, const char *text)
{
	char	p[3 * PATH_MAX];
	int	fd, ok;

	(void)snprintf(p, sizeof(p), "%s/%s", home, name);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
		return (-1);
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text) &&
	    fsync(fd) == 0;
	(void)close(fd);
	return (ok ? 0 : -1);
}

/* 1 when the file name is at dir d, 0 when not. */
static int
there(const char *d, const char *name)
{
	char		p[3 * PATH_MAX];
	struct stat	st;

	(void)snprintf(p, sizeof(p), "%s/%s", d, name);
	return (stat(p, &st) == 0);
}

/* The point name, mapped read-only and mounted at pt: a, b as said. */
static int
point_has(int sfd, const char *name, int a, int b)
{
	struct dmcrypt	dc;
	int		fd, ok;

	if ((fd = openat(sfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    dmcrypt_open(fd, key, sizeof(key), 0, pnode, NULL, &dc) != 0)
		return (0);
	ok = mount(pnode, pt, "xfs", MS_RDONLY | MS_NOSUID | MS_NODEV,
	    "norecovery,nouuid") == 0;
	if (ok) {
		ok = there(pt, "a") == a && there(pt, "b") == b;
		(void)umount(pt);
	}
	(void)dmcrypt_close(&dc);
	return (ok);
}

static int	devfd = -1;	/* the home's dm node, held */

static void
job(struct points_job *j, const struct dmcrypt *dc, int sfd,
    const char *name, const char *newest)
{
	memset(j, 0, sizeof(*j));
	j->img_fd = dc->img_fd;
	j->store_fd = sfd;
	/* The home's device, as the monitor gives it: synced first. */
	if (devfd < 0)
		devfd = open(dc->node, O_RDONLY | O_CLOEXEC);
	j->dev_fd = name[0] != '\0' ? devfd : -1;
	(void)snprintf(j->dm, sizeof(j->dm), "%s", dc->name);
	(void)snprintf(j->name, sizeof(j->name), "%s", name);
	(void)snprintf(j->newest, sizeof(j->newest), "%s", newest);
}

/* A write and its fsync in a child: 1 when done within ms, else 0. */
static int
write_within(int ms)
{
	pid_t	pid;
	int	st, i;

	if ((pid = fork()) == 0)
		_exit(put("c", "c") == 0 ? 0 : 1);
	for (i = 0; i < ms / 50; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			return (WIFEXITED(st) && WEXITSTATUS(st) == 0);
		(void)usleep(50000);
	}
	return (0);
}

static int
suite(int argc, char **argv)
{
	static struct points_job	j;
	struct dmcrypt			dc;
	char				ldev[64], self[3 * PATH_MAX];
	const char			*mk[8];
	pid_t				pid;
	int				lfd = -1, sfd = -1, fd, st, rc;
	int				lnr = -1, hloop = -1, store_on = 0;

	(void)argc;
	printf("a home's point, for real:\n");
	tally_unplanned();
	if (geteuid() != 0 || access("/dev/mapper/control", F_OK) != 0 ||
	    run((const char *[]){ "mkfs.xfs", "-V", NULL }) != 0)
		tally_skip("needs root, device-mapper and mkfs.xfs");
	memset(key, 0xc3, sizeof(key));
	(void)snprintf(self, sizeof(self), "%s", argv[0]);
	(void)snprintf(dir, sizeof(dir), "%s/points-root.XXXXXX",
	    dirname(self));
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	e2e_state_rig(dir);
	(void)snprintf(simg, sizeof(simg), "%s/store.img", dir);
	(void)snprintf(store, sizeof(store), "%s/store", dir);
	(void)snprintf(home, sizeof(home), "%s/home", dir);
	(void)snprintf(pt, sizeof(pt), "%s/pt", dir);
	(void)snprintf(hnode, sizeof(hnode), "/dev/ptest-home-%d",
	    (int)getpid());
	(void)snprintf(pnode, sizeof(pnode), "/dev/ptest-pt-%d", (int)getpid());
	if (mkdir(store, 0700) != 0 || mkdir(home, 0700) != 0 ||
	    mkdir(pt, 0700) != 0 || (fd = open(simg, O_RDWR | O_CREAT, 0600)) <
	    0 || ftruncate(fd, 2LL << 30) != 0 || close(fd) != 0) {
		perror("the rig");
		return (1);
	}
	mk[0] = "mkfs.xfs"; mk[1] = "-q"; mk[2] = "-f"; mk[3] = "-m";
	mk[4] = "reflink=1"; mk[5] = simg; mk[6] = NULL;
	if (run(mk) != 0 || (lfd = loop_on(simg, ldev, sizeof(ldev))) < 0 ||
	    sscanf(ldev, "/dev/loop%d", &lnr) != 1 ||
	    mount(ldev, store, "xfs", 0, NULL) != 0) {
		tally_skip_note(RIG_ASSERTS, "no XFS with reflink on a loop "
		    "here");
		goto clean;
	}
	store_on = 1;
	sfd = open(store, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (sfd < 0 || (fd = openat(sfd, "home", O_RDWR | O_CREAT | O_EXCL |
	    O_CLOEXEC, 0600)) < 0 || ftruncate(fd, 512LL << 20) != 0) {
		tally_check(0, "rig: the home image");
		goto clean;
	}
	if (dmcrypt_open(fd, key, sizeof(key), 0, hnode, NULL, &dc) != 0) {
		tally_skip_note(RIG_ASSERTS, "no dm-crypt target");
		goto clean;
	}
	mk[3] = "-m"; mk[4] = "reflink=1"; mk[5] = hnode;
	/* Mapped, not mounted: no point until the home mounts. */
	tally_check(run(mk) == 0 && dmcrypt_mounted(hnode) == 0,
	    "mounted: a home mapped and not mounted says so");
	if (mount(hnode, home, "xfs", 0, NULL) != 0) {
		tally_check(0, "rig: the home's XFS");
		(void)dmcrypt_close(&dc);
		goto clean;
	}

	tally_check(dmcrypt_mounted(hnode) == 1,
	    "mounted: the home mounted says "
	    "so, its log live, a freeze to take");
	tally_check(put("a", "a") == 0, "rig: a file in the home");
	job(&j, &dc, sfd, "p1", "");
	tally_check(points_run(&j) == POINTS_TAKEN && there(store, "p1") &&
	    !there(store, "p1.part"), "a point taken, no .part left");
	job(&j, &dc, sfd, "p2", "p1");
	tally_check(points_run(&j) == POINTS_UNCHANGED && !there(store, "p2"),
	    "an hour with no write: no point");
	tally_check(put("b", "b") == 0, "rig: a second file in the home");
	job(&j, &dc, sfd, "p3", "p1");
	tally_check(points_run(&j) == POINTS_TAKEN && there(store, "p3"),
	    "a write since: a point taken");
	tally_check(put("a", "changed") == 0 && unlink(
	    (snprintf(self, sizeof(self), "%s/b", home), self)) == 0 &&
	    fsync(sfd) == 0, "rig: a changed, b removed");
	job(&j, &dc, sfd, "p3", "p1");
	tally_check(points_run(&j) == POINTS_EXISTS && !there(store, "p3.part"),
	    "an hour that has its point (the clock set back): EXISTS");
	tally_check(point_has(sfd, "p1", 1, 0), "the first point: a, no b");
	tally_check(point_has(sfd, "p3", 1, 1),
	    "the second point kept as it was: a and b");
	job(&j, &dc, sfd, "", "");
	j.nthin = 2;
	(void)snprintf(j.thin[0], sizeof(j.thin[0]), "p2");
	(void)snprintf(j.thin[1], sizeof(j.thin[1]), "p3");
	tally_check(points_run(&j) == POINTS_THINNED && !there(store, "p3") &&
	    there(store, "p1"), "thinned: the one named, none other");

	/* The monitor's rule: a child killed in the suspend, resumed after. */
	if ((pid = fork()) == 0) {
		(void)dmcrypt_suspend(dc.name);
		pause();
		_exit(0);
	}
	(void)usleep(300000);
	rc = write_within(500);
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
	tally_check(rc == 0, "a write waits while the child holds the suspend");
	tally_check(dmcrypt_resume(dc.name) == 0,
	    "resumed by name after the reap");
	(void)usleep(200000);
	tally_check(there(home, "c") || write_within(3000),
	    "the write goes through after the resume");

	/*
	 * A write still in the home's page cache (no fsync): the image
	 * has not got it, and a compare with no freeze calls the hour
	 * unchanged.  BLKFLSBUF syncs it first.
	 */
	job(&j, &dc, sfd, "p8", "");
	rc = points_run(&j);
	{
		char	p[3 * PATH_MAX];
		int	dfd;

		(void)snprintf(p, sizeof(p), "%s/dirty", home);
		dfd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		tally_check(rc == POINTS_TAKEN && dfd >= 0 && write(dfd,
		    "dirty", 5) ==
		    5 && close(dfd) == 0, "rig: a point, then a write not "
		    "synced");
	}
	job(&j, &dc, sfd, "p9", "p8");
	tally_check(points_run(&j) == POINTS_TAKEN && there(store, "p9"),
	    "a write not yet on the image: synced first, a point taken");
	tally_check(umount(home) == 0 && dmcrypt_mounted(hnode) == 0,
	    "mounted: unmounted, not so again");
	/*
	 * The node closed before the mapping: one held defers the dm
	 * remove, the mapping holds the home's loop, and the loop holds
	 * store/home, so the store would not unmount.
	 */
	(void)close(devfd);
	devfd = -1;
	hloop = dc.loop_nr;
	(void)dmcrypt_close(&dc);
	(void)close(sfd);
	sfd = -1;
	tally_check(loop_gone(hloop), "the end: the home's loop gone");
	store_on = umount(store) != 0;
	tally_check(!store_on, "the end: the store unmounted");
clean:
	if (devfd >= 0)
		(void)close(devfd);
	if (sfd >= 0)
		(void)close(sfd);
	(void)umount(pt);
	(void)umount(home);
	if (store_on)
		(void)umount(store);
	if (lfd >= 0) {
		(void)ioctl(lfd, LOOP_CLR_FD, 0);
		(void)close(lfd);
		if (hloop >= 0 && !store_on)
			tally_check(loop_gone(lnr), "the end: the store's loop "
			    "gone");
	}
	(void)unlink(simg);
	(void)rmdir(pt);
	(void)rmdir(home);
	(void)rmdir(store);
	(void)rmdir(dir);
	(void)unlink(hnode);
	(void)unlink(pnode);
	return (tally_done());
}

int
main(int argc, char **argv)
{
	return (e2e_watch("test_points_root", WATCHDOG_S, suite, argc, argv));
}
