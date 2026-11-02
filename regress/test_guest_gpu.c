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
 * test_guest_gpu -- a VM's GPU device as its compositor and its PID 1
 * see it (bin/scrotwmd/guest_gpu.c, doc/design-vm-guest-gpu.md), on
 * fakes of the guest's DRM: libdrm's drmGetVersion and drmIoctl are
 * played here.  The driver's name first: on i915 no capset is asked;
 * on virtio_gpu the one capset says the path, native context or Venus,
 * and anything else, none, VIRGL2 alone, two, or a refused ioctl, is no
 * 3D, said; the 64-bit answer zeroed before the call, as the kernel
 * writes 32 bits; Mesa's loader told zink on Venus alone.  Then PID
 * 1's render node, on a fake /dev/dri in a temporary directory, through
 * the same descriptor code PID 1 runs: an unprivileged test cannot make
 * a device node, so fstat is played here too, and says a file of the
 * table is the character device the table names, and fchmodat2 and
 * fchownat are recorded, so the ids PID 1 gives need not be the
 * test's.  Each
 * renderD* of DRM's major and a render minor is made the user's, 0600,
 * the mode first, through its O_PATH descriptor, never by name, and
 * looked for in a fake /sys/class/drm; card0 is not touched; a link, a
 * regular file, a device of another major, one of a card minor and one
 * past the render minors in a render node's place are each left alone
 * and said; a refused fchownat gives nothing.
 */

#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/guest_gpu.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <virtgpu_drm.h>


/* The descriptors this process holds. */
static int
nfds(void)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	if ((d = opendir("/proc/self/fd")) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	(void)closedir(d);
	return (n);
}

/* --- the guest's DRM, faked ---------------------------------------------- */

#define FAKE_DRM	77

static struct {
	const char	*name;		/* the kernel's driver; NULL fails */
	int		 versions;	/* drmGetVersion calls */
	int		 frees;		/* drmFreeVersion calls */
	int		 getparams;	/* SUPPORTED_CAPSET_IDs asked */
	int		 fails;		/* GETPARAM refused */
	uint32_t	 mask;		/* its answer: 32 bits, as the kernel */
	int		 dirty;		/* the 64 bits not 0 at the call */
	int		 bad;		/* any other call */
} drm;

static drmVersion	version;

drmVersionPtr
drmGetVersion(int fd)
{
	drm.versions++;
	if (fd != FAKE_DRM)
		drm.bad++;
	if (drm.name == NULL) {
		errno = EINVAL;
		return (NULL);
	}
	memset(&version, 0, sizeof(version));
	version.name = (char *)(uintptr_t)drm.name;
	version.name_len = (int)strlen(drm.name);
	return (&version);
}

void
drmFreeVersion(drmVersionPtr v)
{
	if (v != &version)
		drm.bad++;
	drm.frees++;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	struct drm_virtgpu_getparam	*gp = arg;
	uint64_t			*v;
	int				 val;

	if (fd != FAKE_DRM || request != DRM_IOCTL_VIRTGPU_GETPARAM ||
	    gp->param != VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs) {
		drm.bad++;
		errno = EINVAL;
		return (-1);
	}
	drm.getparams++;
	if (drm.fails) {
		errno = EINVAL;
		return (-1);
	}
	v = (uint64_t *)(uintptr_t)gp->value;
	if (*v != 0)
		drm.dirty++;
	/* The kernel copies an int (virtgpu_ioctl.c:132). */
	val = (int)drm.mask;
	memcpy(v, &val, sizeof(val));
	return (0);
}

/* ggpu_fb_card's probe, never reached here (test_guest_fb's). */
int	gkms_probe(int);

int
gkms_probe(int fd)
{
	(void)fd;
	drm.bad++;
	return (-1);
}

/* --- PID 1's lines, the nodes' fstat and changes, faked ----------------- */

static char	said[4096];

void
guest_say(const char *s)
{
	size_t	n = strlen(said);

	(void)snprintf(said + n, sizeof(said) - n, "%s", s);
}

/* Files of the fake /dev/dri that fstat says are character devices. */
#define NODES	8

static struct {
	ino_t	ino;
	dev_t	rdev;
} nodes[NODES];
static int	nnodes, fstats;

int	__real_fstat(int, struct stat *);
int	__wrap_fstat(int, struct stat *);

int
__wrap_fstat(int fd, struct stat *st)
{
	int	i;

	fstats++;
	if (__real_fstat(fd, st) != 0)
		return (-1);
	if (!S_ISREG(st->st_mode))
		return (0);
	for (i = 0; i < nnodes; i++)
		if (nodes[i].ino == st->st_ino) {
			st->st_mode = S_IFCHR | (st->st_mode & 07777);
			st->st_rdev = nodes[i].rdev;
			break;
		}
	return (0);
}

/*
 * PID 1's changes to a node, recorded: fchmodat2 (a syscall, musl has
 * no wrapper) then done, fchownat answered and not done, as the ids it
 * is given are not this test's to give.
 */
static struct {
	int	calls;		/* either, in order */
	int	chmods, chmod_at;	/* fchmodat2s, the last one's call */
	int	chowns, chown_at;	/* fchownats, the last one's call */
	int	opath;		/* each on an O_PATH descriptor */
	int	empty;		/* each with "" and AT_EMPTY_PATH alone */
	ino_t	ino_mod, ino_own;	/* the file each changed */
	mode_t	mode;
	uid_t	uid;
	gid_t	gid;
	int	own_fails;	/* fchownat refused, EPERM */
	int	bad;		/* any other syscall */
} ch;

/* The file of fd, its O_PATH and its path and flags, recorded. */
static ino_t
ch_note(int fd, const char *path, int flags)
{
	struct stat	st;

	ch.calls++;
	if ((fcntl(fd, F_GETFL) & O_PATH) == 0)
		ch.opath = 0;
	if (path == NULL || path[0] != '\0' || flags != AT_EMPTY_PATH)
		ch.empty = 0;
	if (__real_fstat(fd, &st) != 0)
		return (0);
	return (st.st_ino);
}

long	__real_syscall(long, ...);
long	__wrap_syscall(long, ...);
int	__wrap_fchownat(int, const char *, uid_t, gid_t, int);

long
__wrap_syscall(long n, ...)
{
	const char	*path;
	va_list		 ap;
	mode_t		 mode;
	int		 fd, flags;

	if (n != SYS_fchmodat2) {
		ch.bad++;
		errno = ENOSYS;
		return (-1);
	}
	va_start(ap, n);
	fd = va_arg(ap, int);
	path = va_arg(ap, const char *);
	mode = va_arg(ap, int);
	flags = va_arg(ap, int);
	va_end(ap);
	ch.ino_mod = ch_note(fd, path, flags);
	ch.chmods++;
	ch.chmod_at = ch.calls;
	ch.mode = mode;
	return (__real_syscall(n, fd, path, mode, flags));
}

int
__wrap_fchownat(int fd, const char *path, uid_t uid, gid_t gid, int flags)
{
	ch.ino_own = ch_note(fd, path, flags);
	ch.chowns++;
	ch.chown_at = ch.calls;
	ch.uid = uid;
	ch.gid = gid;
	if (ch.own_fails) {
		errno = EPERM;
		return (-1);
	}
	return (0);
}

static void
ch_reset(void)
{
	memset(&ch, 0, sizeof(ch));
	ch.opath = ch.empty = 1;
}

/* --- the tests ----------------------------------------------------------- */

static void
fake(const char *name, uint32_t mask, int fails)
{
	memset(&drm, 0, sizeof(drm));
	drm.name = name;
	drm.mask = mask;
	drm.fails = fails;
}

static void
path(void)
{
	char	line[GGPU_LINE];
	int	p;

	printf("\n-- the path, from the device --\n");
	fake("i915", 1U << VIRTGPU_DRM_CAPSET_DRM, 0);
	swm_loader_driver = "stale";
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_GPU && drm.getparams == 0 && line[0] == '\0' &&
	    drm.frees == drm.versions && drm.bad == 0,
	    "i915: a real GPU, no capset asked, nothing said");
	tally_check(swm_loader_driver == NULL,
	    "i915: Mesa's loader names its own");
	fake("amdgpu", 0, 0);
	tally_check(ggpu_path(FAKE_DRM, line, sizeof(line)) == GGPU_GPU &&
	    drm.getparams == 0, "amdgpu: the same");
	fake(NULL, 0, 0);
	tally_check(ggpu_path(FAKE_DRM, line, sizeof(line)) == GGPU_GPU &&
	    drm.getparams == 0 && drm.frees == 0,
	    "no version: as a real GPU, as before, no capset asked");

	fake("virtio_gpu", 1U << VIRTGPU_DRM_CAPSET_DRM, 0);
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_NCTX && strcmp(line,
	    "gpu: native context") == 0 &&
	    drm.getparams == 1 && drm.bad == 0,
	    "virtio_gpu, the DRM capset (bit 6) alone: native context");
	tally_check(drm.dirty == 0, "the 64-bit answer zeroed before the call");
	tally_check(swm_loader_driver == NULL,
	    "native context: Mesa's loader names its own (iris)");

	fake("virtio_gpu", 1U << VIRTGPU_DRM_CAPSET_VENUS, 0);
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_VENUS && strcmp(line, "gpu: venus") == 0 &&
	    drm.dirty == 0, "the VENUS capset (bit 4) alone: Venus");
	tally_check(swm_loader_driver != NULL &&
	    strcmp(swm_loader_driver, "zink") == 0,
	    "Venus: Mesa's loader told zink");

	fake("virtio_gpu", 0, 0);
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_NO3D && strncmp(line, "gpu: no 3D", 10) == 0 &&
	    swm_loader_driver == NULL,
	    "no capset (-G none): no 3D, said; the loader's zink gone");
	fake("virtio_gpu", 1U << VIRTGPU_DRM_CAPSET_VENUS |
	    1U << VIRTGPU_DRM_CAPSET_DRM, 0);
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_NO3D && strcmp(line,
	    "gpu: no 3D (capsets 0x50)") ==
	    0 && swm_loader_driver == NULL,
	    "two capsets: no 3D, the mask said");
	fake("virtio_gpu", 1U << 2, 0);
	swm_loader_driver = "stale";
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_NO3D && strcmp(line,
	    "gpu: no 3D (capsets 0x4)") ==
	    0 && swm_loader_driver == NULL,
	    "VIRGL2 alone: no 3D, the mask said");
	fake("virtio_gpu", 0, 1);
	p = ggpu_path(FAKE_DRM, line, sizeof(line));
	tally_check(p == GGPU_NO3D && strncmp(line, "gpu: no 3D (capsets: ",
	    21) ==
	    0 && swm_loader_driver == NULL,
	    "the ioctl refused: no 3D, the errno said");
}

/* A file of the fake /dev/dri, mode m; a device of rdev when rdev != 0. */
static int
mknode(int dir, const char *name, mode_t m, dev_t rdev)
{
	struct stat	st;
	int		fd;

	if ((fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    m)) == -1)
		return (-1);
	if (fchmod(fd, m) != 0 || fstatat(fd, "", &st, AT_EMPTY_PATH) != 0) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	if (rdev != 0 && nnodes < NODES) {
		nodes[nnodes].ino = st.st_ino;
		nodes[nnodes].rdev = rdev;
		nnodes++;
	}
	return (0);
}

static mode_t
mode_of(int dir, const char *name)
{
	struct stat	st;

	if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return ((mode_t)-1);
	return (st.st_mode);
}

static void
owner(void)
{
	struct stat	 st;
	const char	*tmp;
	char		 dir[256], sysdir[256];
	ino_t		 ino;
	int		 d, sys, n, start, ok = 1;

	printf("\n-- PID 1's render node --\n");
	if ((tmp = getenv("TMPDIR")) == NULL || *tmp == '\0')
		tmp = "/tmp";
	(void)snprintf(dir, sizeof(dir), "%s/guestgpu.XXXXXX", tmp);
	(void)snprintf(sysdir, sizeof(sysdir), "%s/guestsys.XXXXXX", tmp);
	if (mkdtemp(dir) == NULL ||
	    (d = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1) {
		tally_check(0, "a temporary /dev/dri");
		return;
	}
	if (mkdtemp(sysdir) == NULL ||
	    (sys = open(sysdir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1) {
		tally_check(0, "a temporary /sys/class/drm");
		(void)close(d);
		(void)rmdir(dir);
		return;
	}
	ok &= mknode(d, "renderD128", 0666, makedev(226, 128)) == 0;
	ok &= mknode(d, "card0", 0666, makedev(226, 0)) == 0;
	ok &= mknode(d, "card1", 0666, makedev(226, 128)) == 0;
	ok &= mknode(d, "card2", 0666, makedev(226, 64)) == 0;
	ok &= mknode(d, "target", 0666, makedev(226, 129)) == 0;
	ok &= symlinkat("target", d, "renderD129") == 0;
	ok &= mknode(d, "renderD130", 0644, 0) == 0;
	ok &= mknode(d, "renderD131", 0666, makedev(1, 3)) == 0;
	ok &= mknode(d, "renderD132", 0666, makedev(226, 1)) == 0;
	ok &= mknode(d, "renderD133", 0666, makedev(226, 192)) == 0;
	ok &= mkdirat(sys, "renderD128", 0755) == 0;
	ok &= fstatat(d, "renderD128", &st, AT_SYMLINK_NOFOLLOW) == 0;
	ino = st.st_ino;
	tally_check(ok, "a fake /dev/dri: renderD128, card0, a link, a file, a "
	    "device of major 1, one of a card minor, one past the render "
	    "minors; renderD128 in a fake /sys/class/drm; card1 of a render "
	    "minor, card2 of minor 64");

	/* Ids not the test's own: only what PID 1 asks can name them. */
	said[0] = '\0';
	ch_reset();
	start = nfds();
	n = ggpu_nodes(d, sys, 4242, 4243);
	tally_check(n == 1, "one node given");
	tally_check(ch.chmods == 1 && ch.ino_mod == ino && ch.mode == 0600 &&
	    fstatat(d, "renderD128", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
	    (st.st_mode & 07777) == 0600, "renderD128: 0600, it alone");
	tally_check(ch.chowns == 1 && ch.ino_own == ino && ch.uid == 4242 &&
	    ch.gid == 4243, "renderD128: the user's ids, it alone");
	tally_check(ch.chmod_at == 1 && ch.chown_at == 2, "the mode first");
	tally_check(ch.opath && ch.empty && ch.bad == 0,
	    "each through the node's O_PATH descriptor, \"\", AT_EMPTY_PATH");
	tally_check(strstr(said, "gpu: renderD128 given to uid 4242, 0600\n") !=
	    NULL, "renderD128: said, its uid named");
	tally_check(strstr(said, "gpu: renderD128 in /sys/class/drm\n") != NULL,
	    "renderD128: found in sysfs, said");
	tally_check((mode_of(d, "card0") & 07777) == 0666, "card0: untouched");
	tally_check(S_ISLNK(mode_of(d, "renderD129")) &&
	    (mode_of(d, "target") & 07777) == 0666 &&
	    strstr(said, "gpu: renderD129 left alone: not a render node\n") !=
	    NULL, "a link in a node's place: not followed, left alone, said");
	tally_check((mode_of(d, "renderD130") & 07777) == 0644 &&
	    strstr(said, "gpu: renderD130 left alone: not a render node\n") !=
	    NULL, "a regular file: left alone, said");
	tally_check((mode_of(d, "renderD131") & 07777) == 0666 &&
	    strstr(said, "gpu: renderD131 left alone: not a render node\n") !=
	    NULL, "a device of another major: left alone, said");
	tally_check((mode_of(d, "renderD132") & 07777) == 0666 &&
	    strstr(said, "gpu: renderD132 left alone: not a render node\n") !=
	    NULL, "a device of a card minor: left alone, said");
	tally_check((mode_of(d, "renderD133") & 07777) == 0666 &&
	    strstr(said, "gpu: renderD133 left alone: not a render node\n") !=
	    NULL, "a device of minor 192, past the render ones: left alone");
	tally_check(strstr(said, "card0") == NULL && strstr(said, "target") ==
	    NULL, "nothing said of a name that is not renderD*");
	tally_check(fstats == 6,
	    "each renderD* looked at by its descriptor once");
	tally_check(nfds() == start, "every descriptor closed");

	/* No sysfs mounted: the node given all the same, the lack said. */
	said[0] = '\0';
	ch_reset();
	tally_check(ggpu_nodes(d, -1, 4242, 4243) == 1 && strstr(said,
	    "gpu: renderD128 not in /sys/class/drm: errno ") != NULL,
	    "no sysfs: the node given, not found there, said");

	/* The owner refused: not given, and nothing looked for in sysfs. */
	said[0] = '\0';
	ch_reset();
	ch.own_fails = 1;
	n = ggpu_nodes(d, sys, 4242, 4243);
	tally_check(n == 0 && ch.chowns == 1 &&
	    strstr(said, "gpu: renderD128 not given: errno ") != NULL &&
	    strstr(said, "given to uid") == NULL &&
	    strstr(said, "/sys/class/drm") == NULL,
	    "fchownat refused: nothing given, said");
	tally_check(nfds() == start, "every descriptor closed, refused too");

	/* NVIDIA's stack: the primary node too, card0 alone. */
	said[0] = '\0';
	ch_reset();
	n = ggpu_cards(d, sys, 4242, 4243);
	tally_check(n == 1 && (mode_of(d, "card0") & 07777) == 0600 &&
	    ch.chowns == 1 && ch.uid == 4242 && ch.gid == 4243 &&
	    strstr(said, "gpu: card0 given to uid 4242, 0600\n") != NULL,
	    "ggpu_cards: card0 the user's, 0600, said");
	tally_check((mode_of(d, "card1") & 07777) == 0666 &&
	    strstr(said, "gpu: card1 left alone: not a primary node\n") != NULL,
	    "ggpu_cards: a card of a render minor left alone, said");
	tally_check((mode_of(d, "card2") & 07777) == 0666 &&
	    strstr(said, "gpu: card2 left alone: not a primary node\n") != NULL,
	    "ggpu_cards: minor 64, past the primary ones, left alone");
	tally_check(strstr(said, "renderD") == NULL,
	    "ggpu_cards: nothing said of a renderD*");
	tally_check(nfds() == start, "ggpu_cards: every descriptor closed");

	(void)unlinkat(d, "renderD128", 0);
	(void)unlinkat(d, "card0", 0);
	(void)unlinkat(d, "card1", 0);
	(void)unlinkat(d, "card2", 0);
	(void)unlinkat(d, "target", 0);
	(void)unlinkat(d, "renderD129", 0);
	(void)unlinkat(d, "renderD130", 0);
	(void)unlinkat(d, "renderD131", 0);
	(void)unlinkat(d, "renderD132", 0);
	(void)unlinkat(d, "renderD133", 0);
	(void)close(d);
	(void)rmdir(dir);
	(void)unlinkat(sys, "renderD128", AT_REMOVEDIR);
	(void)close(sys);
	(void)rmdir(sysdir);

	said[0] = '\0';
	tally_check(ggpu_nodes(-1, -1, 0, 0) == 0 &&
	    strstr(said, "gpu: /dev/dri not read: errno ") != NULL,
	    "no directory: nothing given, said");
}

/* The root disk's read-ahead window written under a fake sysfs. */
static void
window(void)
{
	const char	*tmp;
	char		 sysdir[256], path[320], got[32];
	ssize_t		 n;
	int		 sys, fd;

	printf("\n-- the root disk's read-ahead --\n");
	if ((tmp = getenv("TMPDIR")) == NULL || *tmp == '\0')
		tmp = "/tmp";
	(void)snprintf(sysdir, sizeof(sysdir), "%s/guestra.XXXXXX", tmp);
	if (mkdtemp(sysdir) == NULL ||
	    (sys = open(sysdir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1) {
		tally_check(0, "a temporary /sys");
		return;
	}
	(void)snprintf(path, sizeof(path), "%s/block", sysdir);
	(void)mkdir(path, 0755);
	(void)snprintf(path, sizeof(path), "%s/block/vda", sysdir);
	(void)mkdir(path, 0755);
	(void)snprintf(path, sizeof(path), "%s/block/vda/queue", sysdir);
	(void)mkdir(path, 0755);
	said[0] = '\0';
	tally_check(ggpu_readahead(sys, "vda", 4096) == -1 &&
	    strstr(said, "disk: vda read-ahead not set: errno ") != NULL,
	    "no read_ahead_kb: -1, said");
	(void)snprintf(path, sizeof(path), "%s/block/vda/queue/read_ahead_kb",
	    sysdir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) != -1) {
		(void)write(fd, "128\n", 4);
		(void)close(fd);
	}
	said[0] = '\0';
	n = -1;
	if (ggpu_readahead(sys, "vda", 4096) == 0 &&
	    (fd = open(path, O_RDONLY)) != -1) {
		n = read(fd, got, sizeof(got) - 1);
		(void)close(fd);
	}
	tally_check(n == 5 && memcmp(got, "4096\n", 5) == 0 &&
	    strstr(said, "disk: vda read-ahead 4096 KiB\n") != NULL,
	    "read_ahead_kb written 4096, said");
	(void)unlink(path);
	(void)symlink("/dev/null", path);
	said[0] = '\0';
	tally_check(ggpu_readahead(sys, "vda", 4096) == -1 &&
	    strstr(said, "read-ahead not set") != NULL,
	    "a link in sysfs's place is not followed");
	(void)unlink(path);
	(void)close(sys);
	(void)snprintf(path, sizeof(path), "rm -rf '%s'", sysdir);
	(void)system(path);
}

int
main(void)
{
	tally_plan(42);
	printf("=== test_guest_gpu ===\n");
	path();
	owner();
	window();
	return (tally_done());
}
