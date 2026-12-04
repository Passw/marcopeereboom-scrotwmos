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
 * Dataplane test for lib/libsession/dmcrypt.c -- the bare-ioctl dm-crypt
 * opener (session images).  It does the real thing: a loop-backed scratch
 * image, dmcrypt_open, write a pattern through the mapper, and prove
 *   (1) the raw backing file is CIPHERTEXT (not the pattern),
 *   (2) reopening with the SAME key round-trips the pattern back,
 *   (3) reopening with a WRONG key yields garbage (not the pattern),
 *   (4) a data_offset>0 open of a non-LUKS image is refused,
 *   (5) the dm name is opaque ("swm-...") and unique per open,
 *   (6) a BLOCK DEVICE (the layer-1 swmdata shape) maps directly, with no
 *       loop of dmcrypt's own, and round-trips through its own key,
 *   (7) an O_RDONLY fd maps read-only: it reads, it is not written,
 *   (8) a suspend holds a write until the resume, and a resume of a device
 *       not suspended is 0 (a home's point);
 *       dmcrypt_suspended says which it is,
 *   (9) the monitor's mounted probe, run without pause, never fails the
 *       session's mount of the home, and says mounted, then not.
 * All of it needs root + the kernel dm-crypt target, so `make check` (no root)
 * SKIPs; `make check-root` runs it for real under FAIL_ON_SKIP=1.  No cryptsetup
 * anywhere -- same ioctl path the dom0 uses.
 */

#include "lib/libkeys/keys.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/swmdata.h"
#include "lib/libsession/blkdisk.h"
#include "lib/libsession/sysfs.h"
#include "tally.h"

#include <sys/file.h>		/* flock */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>	/* major, minor */
#include <sys/wait.h>

#include <linux/loop.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char	*tcase;		/* the case under test */

/*
 * The loop another process takes between LOOP_CTL_GET_FREE and
 * LOOP_CONFIGURE: while busy_loops, each LOOP_CONFIGURE is EBUSY, once.
 */
static int	busy_loops;

int
ioctl(int fd, unsigned long req, ...)
{
	va_list	ap;
	void	*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (req == LOOP_CONFIGURE && busy_loops > 0) {
		busy_loops--;
		errno = EBUSY;
		return (-1);
	}
	return ((int)syscall(SYS_ioctl, fd, req, arg));
}

#define TEST(name)	(tcase = (name))
#define PASS()		tally_pass("%s", tcase)
#define FAILM(m)	tally_fail("%s: %s", tcase, (m))
#define SKIPM(m)	tally_skip_note(1, "%s: %s", tcase, (m))

#define IMG_SECTORS	8192			/* 4 MiB scratch image */
#define IMG_BYTES	((size_t)IMG_SECTORS * 512)
#define PAT_LEN		4096
#define XFS_IMG_BYTES	(512LL << 20)		/* sparse, mkfs.xfs's floor */
#define MOUNT_ROUNDS	200

static char	dir[] = "/tmp/dmcrypt-test.XXXXXX";
static char	img[128], img2[128], img3[128], node[128];

/*
 * dmcrypt_open now takes an already-open, caller-validated O_RDWR fd (the
 * monitor opens the image confined; passing the fd, not the path, is what
 * makes the mapping TOCTOU-proof) and OWNS it thereafter.  Open one here.
 */
static int
open_img_fd(const char *path)
{
	int	fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);

	if (fd < 0)
		perror("open image");
	return (fd);
}

/* Two distinct 64-byte aes-xts keys. */
static uint8_t	key_a[64];
static uint8_t	key_b[64];

static int
make_image(void)
{
	int	fd;

	(void)snprintf(img, sizeof(img), "%s/img", dir);
	/*
	 * The dm block node must live on a dev-capable filesystem: a device
	 * node on a `nodev` mount (as /tmp usually is) is refused with EACCES.
	 * /dev is devtmpfs, so put it there -- the dom0 likewise mknods session
	 * nodes on /dev or /run, never on a nodev scratch dir.
	 */
	(void)snprintf(node, sizeof(node), "/dev/dmcrypt-test-%d", (int)getpid());
	(void)snprintf(img2, sizeof(img2), "%s/img2", dir);
	fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return (-1);
	if (ftruncate(fd, (off_t)IMG_BYTES) != 0) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	fd = open(img2, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return (-1);
	if (ftruncate(fd, (off_t)IMG_BYTES) != 0) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

/* Write PAT_LEN bytes of `val` at offset 0 through the mapper node. */
static int
write_pattern(unsigned char val)
{
	unsigned char	buf[PAT_LEN];
	int		fd;
	ssize_t		n;

	memset(buf, val, sizeof(buf));
	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("write_pattern: open node");
		return (-1);
	}
	n = pwrite(fd, buf, sizeof(buf), 0);
	if (n != (ssize_t)sizeof(buf))
		perror("write_pattern: pwrite");
	(void)fsync(fd);
	(void)close(fd);
	return (n == (ssize_t)sizeof(buf) ? 0 : -1);
}

/* Read PAT_LEN bytes at offset 0 from `path` into buf. */
static int
read_head(const char *path, unsigned char *buf)
{
	int	fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t	n;

	if (fd < 0)
		return (-1);
	n = pread(fd, buf, PAT_LEN, 0);
	(void)close(fd);
	return (n == (ssize_t)PAT_LEN ? 0 : -1);
}

/*
 * Attach path to a free loop device ourselves, standing in for a real disk
 * partition: dmcrypt must then map this block device directly.  The loop is
 * dmcrypt's own attach, its EBUSY pass with it.  Returns the open O_RDWR
 * loop fd (the caller detaches it) and its path in dev, or -1.
 */
static int
test_loop_attach(const char *path, char *dev, size_t devlen)
{
	int	ffd, nr, lfd = -1;

	if ((ffd = open(path, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if (dmcrypt_loop_attach(ffd, 0, &nr, &lfd) == 0)
		(void)snprintf(dev, devlen, "/dev/loop%d", nr);
	(void)close(ffd);
	return (lfd);
}

static int
mkfs_xfs(const char *dev)
{
	pid_t	pid;
	int	st, nul;

	if ((pid = fork()) == 0) {
		if ((nul = open("/dev/null", O_WRONLY)) >= 0) {
			(void)dup2(nul, 1);
			(void)dup2(nul, 2);
		}
		execlp("mkfs.xfs", "mkfs.xfs", "-q", "-f", dev, (char *)NULL);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		return (-1);
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * The session mounts its home while the monitor's tick probes it
 * (dmcrypt_mounted): a child probes without pause through
 * MOUNT_ROUNDS mounts and umounts, and each mount goes in at once.
 * 1 passed, 0 failed, -1 no mkfs.xfs or no XFS here.
 */
static int
mount_under_probe(void)
{
	struct dmcrypt	dc;
	char		mnt[] = "/var/tmp/dmcrypt-mnt.XXXXXX";
	pid_t		pid = -1;
	int		fd, i, ok = 0, st;

	(void)snprintf(img3, sizeof(img3), "%s/img3", dir);
	if ((fd = open(img3, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) < 0)
		return (0);
	if (ftruncate(fd, XFS_IMG_BYTES) != 0 || mkdtemp(mnt) == NULL) {
		(void)close(fd);
		(void)unlink(img3);
		return (0);
	}
	(void)close(fd);
	if (dmcrypt_open(open_img_fd(img3), key_a, sizeof(key_a), 0, node,
	    NULL, &dc) != 0)
		goto out;
	if (mkfs_xfs(node) != 0) {
		ok = -1;
		goto close;
	}
	ok = dmcrypt_mounted(node) == 0;
	if (ok && (pid = fork()) == 0)
		for (;;)
			(void)dmcrypt_mounted(node);
	for (i = 0; ok && pid > 0 && i < MOUNT_ROUNDS; i++) {
		if (mount(node, mnt, "xfs", 0, NULL) != 0) {
			ok = i == 0 && errno == ENODEV ? -1 : 0;
			if (ok == 0)
				printf("(round %d: %s) ", i, strerror(errno));
			break;
		}
		ok = dmcrypt_mounted(node) == 1;
		if (umount(mnt) != 0)
			ok = 0;
	}
	if (pid > 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &st, 0);
	}
	if (ok == 1)
		ok = dmcrypt_mounted(node) == 0 && dmcrypt_mounted("") == -1;
close:
	(void)umount(mnt);
	(void)dmcrypt_close(&dc);
out:
	(void)rmdir(mnt);
	(void)unlink(img3);
	return (ok);
}

static int
all_val(const unsigned char *buf, unsigned char val)
{
	int	i;

	for (i = 0; i < PAT_LEN; i++)
		if (buf[i] != val)
			return (0);
	return (1);
}

/*
 * swmdata over a join (swmdata.c).  A partition P
 * (LUKS magic at 0) with XFS made as every box made it, on a crypt
 * straight over it, a file in it; a disk D tagged as its place 1.  Each
 * step's answer into ok[]: [4] swmdata over P alone opens the old box
 * as it was, the file there;
 * [0] P and D open as one, XFS grows to the whole, the file reads back;
 * [1] without D, a disk is missing (-2); [2] a copy of D's tag beside it
 * is two disks in one place (-3); [3] D's tag under another key is not
 * swmdata's: missing again (-2); [5] a disk C added while it runs and is
 * written to (swmdata_add), then the three opened as one; [6] a disk E
 * joined before the mount, as a restore's unlock does, the mount growing
 * XFS into it, then the four opened as one.  -1 no mkfs.xfs or no XFS
 * here.
 */
#define JOIN_P_BYTES	(600LL << 20)
#define JOIN_D_BYTES	(1280LL << 20)	/* past swmdata_add's gigabyte */

static int
join_file(const char *path, long long bytes)
{
	int	fd;

	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	if (ftruncate(fd, bytes) != 0) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

/* The tag t (D's own, or under key) at the head of the loop dev. */
static int
join_tag(const char *dev, const uint8_t *key, const struct keys_member *m)
{
	uint8_t	tag[KEYS_MEMBER_TAG_LEN];
	int	fd, rc = -1;

	if (keys_member_seal(key, m, tag) != 0 ||
	    (fd = open(dev, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if (pwrite(fd, tag, sizeof(tag), 0) == (ssize_t)sizeof(tag) &&
	    fsync(fd) == 0)
		rc = 0;
	(void)close(fd);
	return (rc);
}


/*
 * A writer through an add: on, a child writes and fdatasyncs a file
 * beside path without pause, its longest wait in a page both share; off,
 * the child stopped and its longest wait, in ms, into *stall.
 */
#define JOIN_STALL_MS	2000

static void
join_writer(const char *path, int on, unsigned long long *stall)
{
	static pid_t			 pid = -1;
	static volatile uint64_t	*worst;
	struct timespec			 a, b;
	unsigned char			 buf[PAT_LEN];
	char				 w[256];
	uint64_t			 ms;
	int				 fd, st;

	if (!on) {
		if (pid > 0) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &st, 0);
		}
		pid = -1;
		*stall = worst != NULL ? *worst : ~0ULL;
		return;
	}
	if (worst == NULL && (worst = mmap(NULL, sizeof(*worst), PROT_READ |
	    PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0)) == MAP_FAILED)
		worst = NULL;
	if (worst == NULL)
		return;
	*worst = 0;
	(void)snprintf(w, sizeof(w), "%s.w", path);
	if ((pid = fork()) != 0)
		return;
	memset(buf, 0x77, sizeof(buf));
	if ((fd = open(w, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) < 0)
		_exit(1);
	for (;;) {
		(void)clock_gettime(CLOCK_MONOTONIC, &a);
		(void)pwrite(fd, buf, sizeof(buf), 0);
		(void)fdatasync(fd);
		(void)clock_gettime(CLOCK_MONOTONIC, &b);
		ms = (uint64_t)(b.tv_sec - a.tv_sec) * 1000 +
		    (uint64_t)((b.tv_nsec - a.tv_nsec) / 1000000);
		if (ms > *worst)
			*worst = ms;
	}
}
static int
join_open(const char *pdev, char cand[][NAME_MAX + 1], size_t n,
    const char *jn, struct swmdata *sd)
{
	char	why[128];
	int	fd;

	if ((fd = open(pdev, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	return (swmdata_open(fd, cand, n, key_a, sizeof(key_a), jn, NULL, sd,
	    why, sizeof(why)));
}

static int
swmdata_join(int ok[7])
{
	static const char	 luks[6] = {
	    'L', 'U', 'K', 'S', '\xba', '\xbe' };
	struct keys_member	 m;
	struct swmdata		 sd;
	struct dmcrypt		 old;
	struct dom0_fstab_ent	 e;
	struct statfs		 st;
	char			 p[160], d[160], c[160], x[160], jn[64];
	char			 pdev[32], ddev[32], cdev[32], xdev[32];
	char			 cand[3][NAME_MAX + 1];
	char			 mnt[] = "/var/tmp/swmdata-mnt.XXXXXX", f[200];
	unsigned char		 buf[PAT_LEN], back[PAT_LEN];
	unsigned long long	 before = 0;
	int			 lp = -1, ld = -1, lc = -1, lx = -1, fd, rc = 0;

	memset(ok, 0, 7 * sizeof(int));
	(void)snprintf(p, sizeof(p), "%s/join-p", dir);
	(void)snprintf(d, sizeof(d), "%s/join-d", dir);
	(void)snprintf(c, sizeof(c), "%s/join-c", dir);
	(void)snprintf(x, sizeof(x), "%s/join-e", dir);
	(void)snprintf(jn, sizeof(jn), "/dev/swmdata-test-%d", (int)getpid());
	if (join_file(p, JOIN_P_BYTES) != 0 || join_file(d, JOIN_D_BYTES) !=
	    0 || join_file(c, JOIN_D_BYTES) != 0 ||
	    join_file(x, JOIN_D_BYTES) != 0 || mkdtemp(mnt) == NULL)
		goto out;
	if ((fd = open(p, O_RDWR | O_CLOEXEC)) < 0)
		goto out;
	if (pwrite(fd, luks, sizeof(luks), 0) != (ssize_t)sizeof(luks)) {
		(void)close(fd);
		goto out;
	}
	(void)close(fd);
	if ((lp = test_loop_attach(p, pdev, sizeof(pdev))) < 0 ||
	    (ld = test_loop_attach(d, ddev, sizeof(ddev))) < 0 ||
	    (lc = test_loop_attach(c, cdev, sizeof(cdev))) < 0 ||
	    (lx = test_loop_attach(x, xdev, sizeof(xdev))) < 0)
		goto out;
	(void)snprintf(cand[0], sizeof(cand[0]), "%s", ddev + 5);
	(void)snprintf(cand[1], sizeof(cand[1]), "%s", cdev + 5);
	(void)snprintf(cand[2], sizeof(cand[2]), "%s", xdev + 5);
	(void)snprintf(f, sizeof(f), "%s/f", mnt);

	/*
	 * [4] A box as it was: XFS on a crypt straight over P, a file in it;
	 * swmdata over P alone opens it as it was, the file there.
	 */
	if ((fd = open(pdev, O_RDWR | O_CLOEXEC)) < 0 ||
	    dmcrypt_open(fd, key_a, sizeof(key_a),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, jn, NULL, &old) != 0)
		goto out;
	if (mkfs_xfs(old.node) != 0) {
		rc = -1;
		(void)dmcrypt_close(&old);
		goto out;
	}
	memset(buf, 0x3c, sizeof(buf));
	if (mount(old.node, mnt, "xfs", 0, NULL) != 0 ||
	    (fd = open(f, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) < 0) {
		(void)umount(mnt);
		(void)dmcrypt_close(&old);
		goto out;
	}
	if (pwrite(fd, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf) &&
	    statfs(mnt, &st) == 0)
		before = (unsigned long long)st.f_blocks * st.f_bsize;
	(void)close(fd);
	if (umount(mnt) != 0 || dmcrypt_close(&old) != 0 || before == 0)
		goto out;
	memset(&e, 0, sizeof(e));
	(void)snprintf(e.mnt, sizeof(e.mnt), "%s", mnt);
	(void)snprintf(e.fs, sizeof(e.fs), "xfs");
	if (join_open(pdev, NULL, 0, jn, &sd) != 0)
		goto out;
	memset(back, 0, sizeof(back));
	if (swmdata_mount(&e, &sd, "test") == 0) {
		ok[4] = sd.ndisks == 1 && sd.fs.bytes == sd.sectors * 512 &&
		    read_head(f, back) == 0 && all_val(back, 0x3c);
		(void)umount(mnt);
	}
	memset(&m, 0, sizeof(m));
	m.index = 1;
	m.count = 2;
	m.d[0].sectors = sd.sectors;
	m.d[1].sectors = (JOIN_D_BYTES - KEYS_MEMBER_TAG_LEN) / 512;
	(void)snprintf(m.d[1].model, sizeof(m.d[1].model), "TEST DISK");
	(void)snprintf(m.d[1].serial, sizeof(m.d[1].serial), "T1");
	if (swmdata_close(&sd) != 0 || join_tag(ddev, key_a, &m) != 0)
		goto out;

	/* [0] P and D as one: grown at the mount, the file there. */
	if (join_open(pdev, cand, 1, jn, &sd) == 0) {
		ok[0] = sd.ndisks == 2 && sd.sectors == m.d[0].sectors +
		    m.d[1].sectors && sd.fs.bytes < sd.sectors * 512;
		if (swmdata_mount(&e, &sd, "test") == 0) {
			ok[0] = ok[0] && statfs(mnt, &st) == 0 &&
			    (unsigned long long)st.f_blocks * st.f_bsize >
			    before + (JOIN_D_BYTES >> 1) &&
			    read_head(f, buf) == 0 && all_val(buf, 0x3c);
			(void)umount(mnt);
		} else
			ok[0] = 0;
		(void)swmdata_close(&sd);
	}
	/*
	 * [5] C added to P and D while mounted and written to, the monitor's
	 * three steps: claimed by its diskseq, its tag sealed, erased and
	 * tagged, joined; a writer runs through all of it, its longest
	 * fdatasync said and held under JOIN_STALL_MS; grown, every file
	 * there, one written after it; then opened again, the three as one.
	 */
	if (join_open(pdev, cand, 1, jn, &sd) == 0) {
		char			why[128], g[200], cdir[64];
		uint8_t			tag[KEYS_MEMBER_TAG_LEN];
		unsigned long long	stall = 0;
		int			cfd = -1, r = -1;

		(void)snprintf(g, sizeof(g), "%s/g", mnt);
		(void)snprintf(cdir, sizeof(cdir), "/sys/block/%s", cdev + 5);
		if (swmdata_mount(&e, &sd, "test") == 0) {
			ok[5] = statfs(mnt, &st) == 0;
			before = (unsigned long long)st.f_blocks * st.f_bsize;
			join_writer(g, 1, &stall);
			ok[5] = ok[5] && (cfd = disk_claim(cdev,
			    sys_num(cdir, "diskseq", 0), DISK_CLAIM_RW)) >= 0 &&
			    swmdata_add_seal(&sd, cfd, "TEST TWO", "T2", tag,
			    why, sizeof(why)) == 0 && swmdata_add_erase(cfd,
			    tag, 1, why, sizeof(why)) == 0 &&
			    (r = swmdata_add_join(&sd, mnt, cfd, why,
			    sizeof(why))) == 0;
			join_writer(g, 0, &stall);
			if (r < 0 && cfd >= 0)
				(void)close(cfd);
			ok[5] = ok[5] && sd.ndisks == 3 &&
			    stall < JOIN_STALL_MS && statfs(mnt, &st) == 0 &&
			    (unsigned long long)st.f_blocks * st.f_bsize >
			    before + (JOIN_D_BYTES >> 1) &&
			    read_head(f, buf) == 0 && all_val(buf, 0x3c) &&
			    (fd = open(g, O_RDWR | O_CREAT | O_CLOEXEC,
			    0600)) >= 0 && pwrite(fd, buf, sizeof(buf), 0) ==
			    (ssize_t)sizeof(buf) && close(fd) == 0;
			printf("    the add: %s; the writer's longest wait "
			    "%llu ms\n", why[0] != '\0' ? why : "done", stall);
			(void)umount(mnt);
		}
		explicit_bzero(tag, sizeof(tag));
		(void)swmdata_close(&sd);
		ok[5] = ok[5] && join_open(pdev, cand, 2, jn, &sd) == 0 &&
		    sd.ndisks == 3 && sd.fs.bytes <= sd.sectors * 512;
		if (ok[5] && swmdata_mount(&e, &sd, "test") == 0) {
			ok[5] = read_head(g, back) == 0 && all_val(back, 0x3c);
			(void)umount(mnt);
		} else
			ok[5] = 0;
		(void)swmdata_close(&sd);
	}
	/*
	 * [6] E joined to the three before the mount, the three steps with
	 * no mount point; the mount grows XFS into it, every file there;
	 * then opened again, the four as one.
	 */
	if (join_open(pdev, cand, 2, jn, &sd) == 0) {
		char		why[128], xdir[64];
		uint8_t		tag[KEYS_MEMBER_TAG_LEN];
		uint64_t	was = sd.sectors;
		int		xfd = -1, r = -1;

		(void)snprintf(xdir, sizeof(xdir), "/sys/block/%s", xdev + 5);
		ok[6] = (xfd = disk_claim(xdev, sys_num(xdir, "diskseq", 0),
		    DISK_CLAIM_RW)) >= 0 && swmdata_add_seal(&sd, xfd,
		    "TEST THREE", "T3", tag, why, sizeof(why)) == 0 &&
		    swmdata_add_erase(xfd, tag, 1, why, sizeof(why)) == 0 &&
		    (r = swmdata_add_join(&sd, NULL, xfd, why,
		    sizeof(why))) == 0 && sd.ndisks == 4 && sd.sectors > was &&
		    sd.fs.bytes < sd.sectors * 512;
		if (r < 0 && xfd >= 0)
			(void)close(xfd);
		explicit_bzero(tag, sizeof(tag));
		if (ok[6] && swmdata_mount(&e, &sd, "test") == 0) {
			ok[6] = statfs(mnt, &st) == 0 &&
			    (unsigned long long)st.f_blocks * st.f_bsize >
			    (unsigned long long)was * 512 &&
			    read_head(f, back) == 0 && all_val(back, 0x3c);
			(void)umount(mnt);
		} else
			ok[6] = 0;
		(void)swmdata_close(&sd);
		ok[6] = ok[6] && join_open(pdev, cand, 3, jn, &sd) == 0 &&
		    sd.ndisks == 4;
		if (ok[6])
			(void)swmdata_close(&sd);
	}
	/* [1] D gone: XFS is past P's end. */
	ok[1] = join_open(pdev, NULL, 0, jn, &sd) == -2;
	/* [2] D's tag on C too: two disks in place 1. */
	if ((fd = open(ddev, O_RDONLY | O_CLOEXEC)) >= 0) {
		uint8_t	tag[KEYS_MEMBER_TAG_LEN];
		int	cf;

		if (pread(fd, tag, sizeof(tag), 0) == (ssize_t)sizeof(tag) &&
		    (cf = open(cdev, O_RDWR | O_CLOEXEC)) >= 0) {
			ok[2] = pwrite(cf, tag, sizeof(tag), 0) ==
			    (ssize_t)sizeof(tag) && fsync(cf) == 0 &&
			    join_open(pdev, cand, 2, jn, &sd) == -3;
			(void)close(cf);
		}
		(void)close(fd);
	}
	/* [3] D's tag under another key: not swmdata's, so D is missing. */
	ok[3] = join_tag(ddev, key_b, &m) == 0 &&
	    join_open(pdev, cand, 1, jn, &sd) == -2;
	rc = 1;
out:
	if (lp >= 0)
		(void)ioctl(lp, LOOP_CLR_FD, 0), (void)close(lp);
	if (ld >= 0)
		(void)ioctl(ld, LOOP_CLR_FD, 0), (void)close(ld);
	if (lc >= 0)
		(void)ioctl(lc, LOOP_CLR_FD, 0), (void)close(lc);
	if (lx >= 0)
		(void)ioctl(lx, LOOP_CLR_FD, 0), (void)close(lx);
	(void)rmdir(mnt);
	(void)unlink(p);
	(void)unlink(d);
	(void)unlink(c);
	(void)unlink(x);
	return (rc);
}

int
main(void)
{
	struct dmcrypt	dc, dc2;
	unsigned char	back[PAT_LEN];

	tally_unplanned();
	memset(key_a, 0xa5, sizeof(key_a));
	memset(key_b, 0x5a, sizeof(key_b));

	printf("=== dmcrypt dataplane ===\n");

	if (geteuid() != 0) {
		TEST("dmcrypt dataplane");
		SKIPM("needs root (CAP_SYS_ADMIN + /dev/mapper/control)");
		goto done;
	}
	if (access("/dev/mapper/control", F_OK) != 0) {
		TEST("dmcrypt dataplane");
		SKIPM("no device-mapper on this kernel");
		goto done;
	}
	if (mkdtemp(dir) == NULL) {
		fprintf(stderr, "mkdtemp: %s\n", dir);
		return (1);
	}
	if (make_image() != 0) {
		fprintf(stderr, "cannot create scratch image\n");
		return (1);
	}

	/* Probe: a plain open must work if the dm-crypt target exists. */
	TEST("open a plain image (offset 0) with key A");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node, NULL,
	    &dc) != 0) {
		SKIPM("kernel has no dm-crypt target (CONFIG_DM_CRYPT)");
		goto cleanup;
	}
	PASS();

	(void)dmcrypt_close(&dc);
	TEST("a loop taken under the open (EBUSY twice): the next one");
	busy_loops = 2;
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node, NULL,
	    &dc) != 0 || busy_loops != 0) {
		busy_loops = 0;
		FAILM("the open failed on a loop another took");
		if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0,
		    node, NULL, &dc) != 0)
			goto cleanup;
	} else
		PASS();

	TEST("the mknod'd node exists and the name is opaque");
	if (access(node, F_OK) == 0 && strncmp(dc.name, "swm-", 4) == 0)
		PASS();
	else
		FAILM("missing node or non-opaque name");

	TEST("write a pattern through the mapper");
	if (write_pattern(0x11) == 0)
		PASS();
	else
		FAILM("write through /dev/mapper node failed");

	(void)dmcrypt_close(&dc);

	TEST("the raw backing file is ciphertext, not the pattern");
	if (read_head(img, back) == 0 && !all_val(back, 0x11))
		PASS();
	else
		FAILM("plaintext leaked to the backing image");

	TEST("reopen with the SAME key round-trips the pattern");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node, NULL,
	    &dc) != 0)
		FAILM("reopen with key A failed");
	else {
		int	ok = read_head(node, back) == 0 && all_val(back, 0x11);

		(void)dmcrypt_close(&dc);
		if (ok)
			PASS();
		else
			FAILM("pattern did not survive the round trip");
	}

	TEST("reopen with a WRONG key yields garbage, not the pattern");
	if (dmcrypt_open(open_img_fd(img), key_b, sizeof(key_b), 0, node, NULL,
	    &dc) != 0)
		FAILM("reopen with key B failed");
	else {
		int	garbage = read_head(node, back) == 0 &&
			    !all_val(back, 0x11);

		(void)dmcrypt_close(&dc);
		if (garbage)
			PASS();
		else
			FAILM("wrong key decrypted the pattern");
	}

	TEST("a LUKS-offset open of a non-LUKS image is refused");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, &dc) == -1)
		PASS();
	else {
		(void)dmcrypt_close(&dc);
		FAILM("mapped a non-LUKS image at a LUKS offset");
	}

	/*
	 * One writer per image: a second open of the SAME backing inode, while
	 * the first mapping is live, must be refused by the LOCK_EX flock -- two
	 * loop+crypt stacks over one file would corrupt it.
	 */
	TEST("a second open of a live image is refused (one-writer flock)");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node, NULL,
	    &dc) != 0)
		FAILM("first open for the lock test failed");
	else {
		char	node2[128];
		int	blocked;

		(void)snprintf(node2, sizeof(node2), "/dev/dmcrypt-test2-%d",
		    (int)getpid());
		/* Same image, different node: must fail on the flock. */
		blocked = dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0,
		    node2, NULL, &dc2) != 0;
		if (!blocked)
			(void)dmcrypt_close(&dc2);
		(void)dmcrypt_close(&dc);
		if (blocked)
			PASS();
		else
			FAILM("a second mapping of one image was allowed");
	}

	/*
	 * Distinct images get distinct opaque names -- the name is random, not
	 * derived from the path, so `dmsetup ls` leaks nothing about which world
	 * is mounted.
	 */
	TEST("two images get distinct opaque names (no collision)");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node, NULL,
	    &dc) == 0) {
		char	node2[128];
		int	ok2;

		(void)snprintf(node2, sizeof(node2), "/dev/dmcrypt-test2-%d",
		    (int)getpid());
		ok2 = dmcrypt_open(open_img_fd(img2), key_a, sizeof(key_a), 0,
		    node2, NULL, &dc2) == 0 && strcmp(dc.name, dc2.name) != 0;
		if (ok2)
			(void)dmcrypt_close(&dc2);
		(void)dmcrypt_close(&dc);
		if (ok2)
			PASS();
		else
			FAILM("names collided or second open failed");
	} else
		FAILM("first open for the name test failed");

	/*
	 * Layer 1: swmdata is a partition, not a file.  Map a block device
	 * (a loop we attach, standing in for the disk) and prove dmcrypt uses
	 * it as-is -- no loop of its own -- and that it round-trips.
	 */
	TEST("a block device maps directly (no dmcrypt loop)");
	{
		char	bdev[64], node2[128];
		int	lfd, bfd, ok = 0;

		(void)snprintf(node2, sizeof(node2), "/dev/dmcrypt-test2-%d",
		    (int)getpid());
		/* The test's own loop, taken under it once: the next. */
		busy_loops = 1;
		lfd = test_loop_attach(img2, bdev, sizeof(bdev));
		bfd = lfd >= 0 && busy_loops == 0 ? open(bdev, O_RDWR |
		    O_CLOEXEC) : -1;
		busy_loops = 0;
		if (bfd >= 0 && dmcrypt_open(bfd, key_b, sizeof(key_b), 0, node,
		    NULL, &dc) == 0) {
			ok = dc.loop_nr == -1 && dc.loop_fd == -1 &&
			    write_pattern(0x33) == 0;
			/*
			 * A second mapping of the live device still fails:
			 * the lock is retried for udev's short hold, not
			 * past a holder that keeps it.
			 */
			if (ok && dmcrypt_open(open(bdev, O_RDWR | O_CLOEXEC),
			    key_b, sizeof(key_b), 0, node2, NULL, &dc2) == 0) {
				(void)dmcrypt_close(&dc2);
				ok = 0;
			}
			(void)dmcrypt_close(&dc);
			if (ok && read_head(bdev, back) == 0 &&
			    !all_val(back, 0x33) &&
			    dmcrypt_open(open(bdev, O_RDWR | O_CLOEXEC),
			    key_b, sizeof(key_b), 0, node, NULL, &dc) == 0) {
				ok = read_head(node, back) == 0 &&
				    all_val(back, 0x33);
				(void)dmcrypt_close(&dc);
			} else
				ok = 0;
		}
		if (lfd >= 0) {
			(void)ioctl(lfd, LOOP_CLR_FD, 0);
			(void)close(lfd);
		}
		if (ok)
			PASS();
		else
			FAILM("block device open, ciphertext or round trip");
	}

	/*
	 * The monitor's reap as rescue ends (dmcrypt_reap): what swmtool open
	 * left mapped, under its prefix, removed, loop and flock with it; the
	 * monitor's own, "swm-", left be.
	 */
	TEST("the reap of swmtool open's prefix takes those mappings alone");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node,
	    DMCRYPT_OPEN_PREFIX, &dc) == 0) {
		char	node2[128], sys[300];
		int	ok2, lfd, i, locked = 0;

		memset(&dc2, 0, sizeof(dc2));
		(void)snprintf(node2, sizeof(node2), "/dev/dmcrypt-test2-%d",
		    (int)getpid());
		(void)snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u",
		    major(dc.dev), minor(dc.dev));
		ok2 = strncmp(dc.name, DMCRYPT_OPEN_PREFIX, 4) == 0 &&
		    strncmp(dc.name + 4, dmcrypt_tag(), DMCRYPT_TAG_LEN) == 0 &&
		    dmcrypt_open(open_img_fd(img2), key_a, sizeof(key_a), 0,
		    node2, NULL, &dc2) == 0;
		/* The fds go as swmtool's did: the loop keeps the flock. */
		(void)close(dc.img_fd);
		(void)close(dc.loop_fd);
		dc.img_fd = dc.loop_fd = -1;
		ok2 = ok2 && dmcrypt_reap(DMCRYPT_OPEN_PREFIX, NULL, NULL) == 0 &&
		    access(sys, F_OK) != 0;
		(void)snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u",
		    major(dc2.dev), minor(dc2.dev));
		ok2 = ok2 && access(sys, F_OK) == 0;
		/* The loop, and with it the flock, goes a moment after. */
		for (i = 0; ok2 && !locked && i < 50; i++) {
			if ((lfd = open(img, O_RDONLY | O_CLOEXEC)) < 0)
				break;
			locked = flock(lfd, LOCK_EX | LOCK_NB) == 0;
			(void)close(lfd);
			if (!locked)
				(void)usleep(100000);
		}
		ok2 = ok2 && locked;
		/* Not reaped (a failure): taken down here all the same. */
		(void)snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u",
		    major(dc.dev), minor(dc.dev));
		if (access(sys, F_OK) == 0)
			(void)dmcrypt_close(&dc);
		(void)unlink(node);
		if (dc2.name[0] != '\0')
			(void)dmcrypt_close(&dc2);
		if (ok2)
			PASS();
		else
			FAILM("taken the other, or left its own");
	} else
		FAILM("the open under the prefix failed");

	/*
	 * Another process tree's mapping, another monitor's or a test's on
	 * the same box: its prefix this one's, its tag another.  The reap
	 * leaves it be.  A zero target, as no key or loop is needed for it.
	 */
	TEST("the reap takes its own tag's mappings, never another tree's");
	{
		const char	*tag = dmcrypt_tag();
		char		 other[64], cmd[160], otag[DMCRYPT_TAG_LEN + 1];
		int		 ok3 = tag != NULL;

		if (ok3) {
			memcpy(otag, tag, sizeof(otag));
			otag[0] = otag[0] == 'f' ? '0' : 'f';
		}
		(void)snprintf(other, sizeof(other), "%s%s0123456789abcdef",
		    DMCRYPT_OPEN_PREFIX, ok3 ? otag : "");
		(void)snprintf(cmd, sizeof(cmd), "dmsetup create %s --table "
		    "'0 8 zero' >/dev/null 2>&1", other);
		ok3 = ok3 && system(cmd) == 0 &&
		    dmcrypt_reap(DMCRYPT_OPEN_PREFIX, NULL, NULL) == 0;
		(void)snprintf(cmd, sizeof(cmd), "dmsetup info %s >/dev/null "
		    "2>&1", other);
		ok3 = ok3 && system(cmd) == 0;
		(void)snprintf(cmd, sizeof(cmd), "dmsetup remove %s >/dev/null "
		    "2>&1", other);
		(void)system(cmd);
		if (ok3)
			PASS();
		else
			FAILM("another tag's mapping was taken");
	}

	/*
	 * A point is mapped from an O_RDONLY fd: it must read as the image
	 * does, and neither an open for write nor a write may reach the file.
	 */
	TEST("an O_RDONLY fd maps read-only and is not written");
	{
		unsigned char	raw[PAT_LEN], raw2[PAT_LEN];
		int		ok = 0, rfd, wfd;

		if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0,
		    node, NULL, &dc) == 0) {
			ok = write_pattern(0x22) == 0;
			(void)dmcrypt_close(&dc);
		}
		rfd = open(img, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		ok = ok && read_head(img, raw) == 0 && rfd >= 0;
		if (ok && dmcrypt_open(rfd, key_a, sizeof(key_a), 0, node,
		    NULL, &dc) == 0) {
			char	sys[300], ro[2] = "";
			int	sfd;

			ok = read_head(node, back) == 0 && all_val(back, 0x22);
			/* The kernel's own word: the device is read-only. */
			(void)snprintf(sys, sizeof(sys),
			    "/sys/dev/block/%u:%u/ro", major(dc.dev),
			    minor(dc.dev));
			if ((sfd = open(sys, O_RDONLY | O_CLOEXEC)) < 0 ||
			    read(sfd, ro, 1) != 1 || ro[0] != '1')
				ok = 0;
			if (sfd >= 0)
				(void)close(sfd);
			wfd = open(node, O_RDWR | O_CLOEXEC);
			if (wfd >= 0) {
				unsigned char	w[PAT_LEN];

				memset(w, 0x44, sizeof(w));
				if (pwrite(wfd, w, sizeof(w), 0) ==
				    (ssize_t)sizeof(w) && fsync(wfd) == 0)
					ok = 0;
				(void)close(wfd);
			}
			(void)dmcrypt_close(&dc);
			ok = ok && read_head(img, raw2) == 0 &&
			    memcmp(raw, raw2, sizeof(raw)) == 0;
		} else
			ok = 0;
		if (ok)
			PASS();
		else
			FAILM("a read-only mapping read wrong or was written");
	}

	/*
	 * The suspend a point takes: a write through the device (its fsync)
	 * does not finish while the device is suspended, and finishes after
	 * the resume.  A second resume, of a device not suspended, is 0.
	 */
	TEST("a suspend holds a write until the resume");
	if (dmcrypt_open(open_img_fd(img), key_a, sizeof(key_a), 0, node, NULL,
	    &dc) == 0) {
		int	ok, st = 0, i;
		pid_t	pid, w = 0;

		ok = dmcrypt_suspend(dc.name) == 0 &&
		    dmcrypt_suspended(dc.name) == 1;
		pid = ok ? fork() : -1;
		if (pid == 0)
			_exit(write_pattern(0x55) == 0 ? 0 : 1);
		ok = ok && pid > 0;
		(void)usleep(300000);
		/* Still held. */
		ok = ok && waitpid(pid, &st, WNOHANG) == 0;
		ok = dmcrypt_resume(dc.name) == 0 && ok;
		for (i = 0; pid > 0 && w == 0 && i < 50; i++) {
			if ((w = waitpid(pid, &st, WNOHANG)) == 0)
				(void)usleep(100000);
		}
		if (pid > 0 && w == 0) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &st, 0);
			ok = 0;
		}
		ok = ok && w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
		    read_head(node, back) == 0 && all_val(back, 0x55) &&
		    dmcrypt_resume(dc.name) == 0 &&
		    dmcrypt_suspended(dc.name) == 0;
		(void)dmcrypt_close(&dc);
		if (ok)
			PASS();
		else
			FAILM("a write passed the suspend, or not the resume");
	} else
		FAILM("open for the suspend test failed");

	TEST("the mounted probe never fails the home's mount");
	switch (mount_under_probe()) {
	case 1:
		PASS();
		break;
	case -1:
		SKIPM("no mkfs.xfs or no XFS on this kernel");
		break;
	default:
		FAILM("a mount failed under the probe, or the probe lied");
	}

	{
		static const char *const	 jname[7] = {
			"swmdata over a join: one, grown, its data kept",
			"swmdata over a join: a disk missing is refused",
			"swmdata over a join: two disks in one place refused",
			"swmdata over a join: another box's tag is no disk",
			"swmdata over its partition alone: an old box opens",
			"swmdata: a disk added while it runs, written to",
			"swmdata: a disk joined before the mount, which "
			    "grows XFS into it",
		};
		int				 j[7], k;

		switch (swmdata_join(j)) {
		case 1:
			for (k = 0; k < 7; k++) {
				TEST(jname[k]);
				j[k] ? PASS() : FAILM("not as it should be");
			}
			break;
		case -1:
			TEST("swmdata over a join");
			SKIPM("no mkfs.xfs or no XFS on this kernel");
			break;
		default:
			TEST("swmdata over a join");
			FAILM("could not be set up");
		}
	}

	TEST("a suspend or resume of no mapping is refused");
	if (dmcrypt_suspend("") == -1 && dmcrypt_resume("") == -1 &&
	    dmcrypt_resume("swm-0000000000000000") == -1 &&
	    dmcrypt_suspended("swm-0000000000000000") == -1)
		PASS();
	else
		FAILM("no mapping was taken as one");

cleanup:
	(void)unlink(img);
	(void)unlink(img2);
	(void)unlink(node);
	(void)rmdir(dir);
done:
	return (tally_done());
}
