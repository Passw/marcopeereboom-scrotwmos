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
 * test_guest_mesa -- PID 1's overlay of the guest's native-context Mesa
 * (bin/scrotwmd/guest_mesa.c, doc/design-vm-guest-gpu.md), on a fake
 * initramfs and fake roots in a temporary directory, each a tmpfs of a
 * user and mount namespace of the test's own, so the binds PID 1 makes
 * are real and go with the namespace.  The device's capset is played
 * here, as in test_guest_gpu.  No overlay: nothing taken, nothing said,
 * the device not asked.  A Venus capset, or no device: the overlay
 * ignored with a line, and the delete takes it; a real GPU said as one,
 * not as no device.  Native context: the overlay held, and the delete
 * leaves it, all else gone.  Then the bind, from that held overlay: a
 * soname of its list missing, a target missing, a link in place of a
 * target, a link on a target's path, a /run that is not its own mount
 * (the bind comes after /run is mounted), a NUL in its list: no bind,
 * one line each, the root's files as they were.  A good root: each of
 * the five read through the root's own names and links as the
 * overlay's, read-only, nosuid and nodev, /run/swm/mesa the overlay's
 * directory, read-only too; and no descriptor left.  Then the GSP
 * firmware, held, kept by the delete and bound over a root of Void's
 * layout (firmware()).
 */

#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/guest_gpu.h"
#include "bin/scrotwmd/guest_mesa.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <virtgpu_drm.h>

static int	failures, tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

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

/* --- the guest's DRM and PID 1's lines, faked --------------------------- */

static struct {
	uint32_t	mask;		/* the one capset's bit, or 0 */
	const char	*name;		/* the driver, NULL for virtio_gpu */
	int		asked;		/* drmGetVersion calls */
} drm;

static drmVersion	version;

drmVersionPtr
drmGetVersion(int fd)
{
	drm.asked++;
	memset(&version, 0, sizeof(version));
	version.name = (char *)(uintptr_t)(drm.name != NULL ? drm.name :
	    "virtio_gpu");
	version.name_len = (int)strlen(version.name);
	return (&version);
}

void
drmFreeVersion(drmVersionPtr v)
{
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	struct drm_virtgpu_getparam	*gp = arg;
	int				 val = (int)drm.mask;

	if (request != DRM_IOCTL_VIRTGPU_GETPARAM) {
		errno = EINVAL;
		return (-1);
	}
	memcpy((void *)(uintptr_t)gp->value, &val, sizeof(val));
	return (0);
}

/* ggpu_fb_card's probe, never reached here (test_guest_fb's). */
int	gkms_probe(int);

int
gkms_probe(int fd)
{
	(void)fd;
	errno = EINVAL;
	return (-1);
}

static char	said[4096];

void
guest_say(const char *s)
{
	size_t	n = strlen(said);

	(void)snprintf(said + n, sizeof(said) - n, "%s", s);
}

/* Lines said since said was emptied. */
static int
lines(void)
{
	const char	*p;
	int		 n = 0;

	for (p = said; (p = strchr(p, '\n')) != NULL; p++)
		n++;
	return (n);
}

/* --- the fake initramfs and roots --------------------------------------- */

static char	top[64];
static const char *const	five[] = {
	"libEGL_mesa.so.0.0.0", "libGLX_mesa.so.0.0.0", "libgbm.so.1.0.0",
	"gbm/dri_gbm.so", "dri/libdril_dri.so"
};

static void
put(const char *path, const char *text)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL) {
		printf("  FAIL: cannot write %s\n", path);
		exit(1);
	}
	(void)fputs(text, f);
	(void)fclose(f);
}

/* What path holds, or "" when it cannot be read. */
static const char *
got(const char *path)
{
	static char	buf[128];
	ssize_t		n;
	int		fd;

	buf[0] = '\0';
	if ((fd = open(path, O_RDONLY)) == -1)
		return (buf);
	n = read(fd, buf, sizeof(buf) - 1);
	buf[n > 0 ? n : 0] = '\0';
	(void)close(fd);
	return (buf);
}

/* A tmpfs of our own on the directory top/name, emptied first. */
static void
fresh(const char *name, char *path, size_t len)
{
	(void)snprintf(path, len, "%s/%s", top, name);
	while (umount2(path, MNT_DETACH) == 0)
		;
	if (mount("tmpfs", path, "tmpfs", 0, "mode=0755") != 0) {
		printf("  FAIL: tmpfs on %s: %s\n", path, strerror(errno));
		exit(1);
	}
}

/* The initramfs: init, a module, and the overlay when it is to have one. */
static int
initramfs(int overlay)
{
	char	d[128], p[192];
	size_t	i;

	fresh("old", d, sizeof(d));
	(void)snprintf(p, sizeof(p), "%s/init", d);
	put(p, "agent");
	(void)snprintf(p, sizeof(p), "%s/lib", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/lib/mod.ko", d);
	put(p, "module");
	if (overlay) {
		(void)snprintf(p, sizeof(p), "%s/nctx-mesa", d);
		(void)mkdir(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/nctx-mesa/lib", d);
		(void)mkdir(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/nctx-mesa/lib/gbm", d);
		(void)mkdir(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/nctx-mesa/lib/dri", d);
		(void)mkdir(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/nctx-mesa/needed", d);
		put(p, "libc.so.6\nlibX11.so.6\n");
		(void)snprintf(p, sizeof(p),
		    "%s/nctx-mesa/lib/libgallium-26.2.3-swm.so", d);
		put(p, "overlay libgallium");
		for (i = 0; i < 5; i++) {
			(void)snprintf(p, sizeof(p), "%s/nctx-mesa/lib/%s", d,
			    five[i]);
			put(p, "overlay");
		}
	}
	return (open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
}

#define ROOT_GOOD	0
#define ROOT_NO_SONAME	1
#define ROOT_NO_TARGET	2
#define ROOT_LINK	3	/* a link in place of a target */
#define ROOT_LINK_PATH	4	/* a link on a target's path */
#define ROOT_NO_RUN	5	/* /run not mounted */

/* A root of usr/lib, each of the five the root's own, and /run. */
static int
root(int how, char *d, size_t len)
{
	char	p[192], q[192];
	size_t	i;

	fresh("root", d, len);
	(void)snprintf(p, sizeof(p), "%s/usr", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/usr/lib", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/usr/lib/dri", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/usr/lib/libc.so.6", d);
	put(p, "libc");
	if (how != ROOT_NO_SONAME) {
		/* A soname is a link, often: found through it. */
		(void)snprintf(p, sizeof(p), "%s/usr/lib/libX11.so.6.4.0", d);
		put(p, "libX11");
		(void)snprintf(p, sizeof(p), "%s/usr/lib/libX11.so.6", d);
		(void)symlink("libX11.so.6.4.0", p);
	}
	if (how == ROOT_LINK_PATH) {
		(void)snprintf(p, sizeof(p), "%s/usr/lib/gbm.real", d);
		(void)mkdir(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/usr/lib/gbm", d);
		(void)symlink("gbm.real", p);
	} else {
		(void)snprintf(p, sizeof(p), "%s/usr/lib/gbm", d);
		(void)mkdir(p, 0755);
	}
	for (i = 0; i < 5; i++) {
		if (how == ROOT_NO_TARGET && i == 1)
			continue;
		(void)snprintf(p, sizeof(p), "%s/usr/lib/%s", d, five[i]);
		if (how == ROOT_LINK && i == 2) {
			(void)snprintf(q, sizeof(q), "%s/usr/lib/gbm.so.real",
			    d);
			put(q, "root");
			(void)symlink("gbm.so.real", p);
		} else
			put(p, "root");
	}
	(void)snprintf(p, sizeof(p), "%s/usr/lib/libEGL_mesa.so.0", d);
	(void)symlink("libEGL_mesa.so.0.0.0", p);
	(void)snprintf(p, sizeof(p), "%s/run", d);
	(void)mkdir(p, 0755);
	if (how != ROOT_NO_RUN &&
	    mount("tmpfs", p, "tmpfs", 0, "mode=0755") != 0) {
		printf("  FAIL: tmpfs on %s: %s\n", p, strerror(errno));
		exit(1);
	}
	return (open(d, O_PATH | O_DIRECTORY | O_CLOEXEC));
}

/* Each of the five of the root d reads as the root's own. */
static int
untouched(const char *d)
{
	char	p[192];
	size_t	i;

	for (i = 0; i < 5; i++) {
		(void)snprintf(p, sizeof(p), "%s/usr/lib/%s", d, five[i]);
		if (strcmp(got(p), "root") != 0 && got(p)[0] != '\0')
			return (0);
	}
	return (1);
}

/* path is read-only, nosuid and nodev. */
static int
sealed(const char *path)
{
	struct statvfs	sv;

	return (statvfs(path, &sv) == 0 && (sv.f_flag & ST_RDONLY) &&
	    (sv.f_flag & ST_NOSUID) && (sv.f_flag & ST_NODEV));
}

/* --- the cases ---------------------------------------------------------- */

static void
take(int dri)
{
	struct stat	st;
	char		p[192];
	int		old, fd;

	/* No overlay: nothing, and the device is not asked. */
	old = initramfs(0);
	said[0] = '\0';
	drm.asked = 0;
	drm.mask = 1U << VIRTGPU_DRM_CAPSET_DRM;
	fd = gmesa_take(old, dri);
	check(fd == -1 && said[0] == '\0' && drm.asked == 0,
	    "no nctx-mesa: nothing taken, nothing said, the device not asked");
	(void)close(old);

	/* Venus: ignored, said, and the delete takes it. */
	old = initramfs(1);
	said[0] = '\0';
	drm.mask = 1U << VIRTGPU_DRM_CAPSET_VENUS;
	fd = gmesa_take(old, dri);
	check(fd == -1 && lines() == 1 && strcmp(said,
	    "mesa: native context ignored: gpu: venus\n") == 0,
	    "a Venus capset: the overlay ignored, one line");
	said[0] = '\0';
	initramfs_delete(old, fd >= 0 ? GMESA_DIR : NULL);
	check(fstatat(old, "nctx-mesa", &st, AT_SYMLINK_NOFOLLOW) == -1 &&
	    errno == ENOENT && fstatat(old, "init", &st, 0) == -1 &&
	    strncmp(said, "initramfs deleted: ", 19) == 0,
	    "a Venus capset: the delete takes the overlay with the rest");
	(void)close(old);

	/* No device at all: ignored, said. */
	old = initramfs(1);
	said[0] = '\0';
	fd = gmesa_take(old, -1);
	check(fd == -1 && strcmp(said,
	    "mesa: native context ignored: no GPU device\n") == 0,
	    "no GPU device: the overlay ignored, one line");
	(void)close(old);

	/* A real GPU: ignored, said as one, not as no device. */
	old = initramfs(1);
	said[0] = '\0';
	drm.name = "i915";
	fd = gmesa_take(old, dri);
	drm.name = NULL;
	check(fd == -1 && strcmp(said,
	    "mesa: native context ignored: not virtio_gpu\n") == 0,
	    "a real GPU: the overlay ignored, one line, not virtio_gpu");
	(void)close(old);

	/* Native context: held, and the delete leaves it alone. */
	old = initramfs(1);
	said[0] = '\0';
	drm.mask = 1U << VIRTGPU_DRM_CAPSET_DRM;
	fd = gmesa_take(old, dri);
	check(fd >= 0 && said[0] == '\0',
	    "native context: the overlay taken, nothing said");
	initramfs_delete(old, fd >= 0 ? GMESA_DIR : NULL);
	(void)snprintf(p, sizeof(p), "%s/old/nctx-mesa/lib/libgbm.so.1.0.0",
	    top);
	check(strcmp(got(p), "overlay") == 0 &&
	    fstatat(old, "init", &st, 0) == -1 &&
	    fstatat(old, "lib", &st, 0) == -1 &&
	    strcmp(said, "initramfs deleted: 3 entries\n") == 0,
	    "native context: the delete leaves nctx-mesa, all else gone");
	(void)snprintf(p, sizeof(p), "%s/libgbm.so.1.0.0", GMESA_LIB);
	check(faccessat(fd, p, R_OK, 0) == 0,
	    "native context: the clone held shares the overlay's files");
	(void)close(fd);
	(void)close(old);
}

/* A bind that must not happen on the root how: one line, why. */
static void
refused(int dri, int how, const char *why, const char *what)
{
	char	d[128], p[192];
	int	old, fd, r, n, rv;

	old = initramfs(1);
	drm.mask = 1U << VIRTGPU_DRM_CAPSET_DRM;
	fd = gmesa_take(old, dri);
	r = root(how, d, sizeof(d));
	said[0] = '\0';
	n = nfds();
	rv = gmesa_bind(fd, r);
	(void)snprintf(p, sizeof(p), "%s/run/swm/mesa/needed", d);
	check(fd >= 0 && rv == -1 && lines() == 1 &&
	    strstr(said, why) != NULL && untouched(d) &&
	    access(p, F_OK) == -1 && nfds() == n - 1, what);
	if (rv != -1 || lines() != 1 || strstr(said, why) == NULL)
		printf("    said: %s", said);
	(void)close(r);
	(void)close(old);
}

static void
bind(int dri)
{
	char	d[128], p[192];
	size_t	i;
	int	old, fd, r, n, rv, ok;

	refused(dri, ROOT_NO_SONAME, "mesa: native context not bound: no "
	    "libX11.so.6 in /usr/lib: errno 2\n",
	    "a soname of the list missing: no bind, one line");
	refused(dri, ROOT_NO_TARGET, "mesa: native context not bound: "
	    "/usr/lib/libGLX_mesa.so.0.0.0 is not a file: errno 2\n",
	    "a target missing: no bind, one line");
	refused(dri, ROOT_LINK, "mesa: native context not bound: "
	    "/usr/lib/libgbm.so.1.0.0 is not a file: errno 40\n",
	    "a link in place of a target: no bind, one line");
	refused(dri, ROOT_LINK_PATH, "mesa: native context not bound: "
	    "/usr/lib/gbm/dri_gbm.so is not a file: errno 40\n",
	    "a link on a target's path: no bind, one line");
	refused(dri, ROOT_NO_RUN, "mesa: native context not bound: /run is "
	    "not our tmpfs\n",
	    "/run not yet mounted: no bind, one line");

	/* A NUL in the list before its newline: refused, never a crash. */
	old = initramfs(1);
	(void)snprintf(p, sizeof(p), "%s/old/nctx-mesa/needed", top);
	if ((fd = open(p, O_WRONLY | O_TRUNC)) == -1 ||
	    write(fd, "libc.so.6\0x\n", 12) != 12) {
		printf("  FAIL: cannot write %s\n", p);
		exit(1);
	}
	(void)close(fd);
	drm.mask = 1U << VIRTGPU_DRM_CAPSET_DRM;
	fd = gmesa_take(old, dri);
	r = root(ROOT_GOOD, d, sizeof(d));
	said[0] = '\0';
	n = nfds();
	rv = gmesa_bind(fd, r);
	check(fd >= 0 && rv == -1 && strcmp(said, "mesa: native context not "
	    "bound: its list of sonames is not whole\n") == 0 &&
	    untouched(d) && nfds() == n - 1,
	    "a NUL in the list of sonames: no bind, one line");
	(void)close(r);
	(void)close(old);

	old = initramfs(1);
	drm.mask = 1U << VIRTGPU_DRM_CAPSET_DRM;
	fd = gmesa_take(old, dri);
	r = root(ROOT_GOOD, d, sizeof(d));
	said[0] = '\0';
	n = nfds();
	rv = gmesa_bind(fd, r);
	check(fd >= 0 && rv == 0 &&
	    strcmp(said, "mesa: native context bound\n") == 0,
	    "a good root: bound, one line");
	ok = 1;
	for (i = 0; i < 5; i++) {
		(void)snprintf(p, sizeof(p), "%s/usr/lib/%s", d, five[i]);
		if (strcmp(got(p), "overlay") != 0 || !sealed(p) ||
		    open(p, O_WRONLY) != -1 || errno != EROFS)
			ok = 0;
	}
	check(ok, "a good root: each of the five the overlay's, read-only, "
	    "nosuid, nodev");
	(void)snprintf(p, sizeof(p), "%s/usr/lib/libEGL_mesa.so.0", d);
	check(strcmp(got(p), "overlay") == 0,
	    "a good root: the root's link leads to the overlay's file");
	(void)snprintf(p, sizeof(p),
	    "%s/run/swm/mesa/lib/libgallium-26.2.3-swm.so", d);
	check(strcmp(got(p), "overlay libgallium") == 0 && sealed(p),
	    "a good root: /run/swm/mesa the overlay's, read-only, nosuid, "
	    "nodev");
	check(nfds() == n - 1, "a good root: no descriptor left, the "
	    "overlay's taken");
	(void)close(r);
	(void)close(old);
}

/* The namespace of our own, as root of it; 0, or -1 when there is none. */
/*
 * The GSP firmware (gfw_take, gfw_bind): an initramfs with
 * lib/firmware/nvidia/<version>/ beside a module in lib/ and init; a root
 * of Void's layout, /lib a link to usr/lib, with a firmware file of its
 * own.  No nvidia/: nothing taken, nothing said.  Taken: the delete
 * leaves lib/firmware and lib, and takes init, the module and all else.
 * Bound: the root's /lib/firmware reads the archive's file, the root's
 * own hidden, read-only, nosuid, nodev and noexec.  A root with no
 * /lib/firmware: no bind, one line, the clone closed.
 */
static void
firmware(void)
{
	struct statvfs	vfs;
	struct stat	st;
	char		d[128], p[192];
	int		old, fw, r, n0 = nfds();

	old = initramfs(0);
	said[0] = '\0';
	check(gfw_take(old) == -1 && said[0] == '\0',
	    "firmware: no nvidia/: nothing taken, nothing said");
	(void)close(old);

	old = initramfs(0);
	(void)snprintf(p, sizeof(p), "%s/old/lib/firmware", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/old/lib/firmware/nvidia", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/old/lib/firmware/nvidia/595", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p),
	    "%s/old/lib/firmware/nvidia/595/gsp_ga10x.bin", top);
	put(p, "gsp");
	said[0] = '\0';
	fw = gfw_take(old);
	check(fw >= 0 && said[0] == '\0', "firmware: taken, nothing said");
	initramfs_delete(old, GFW_DIR);
	check(fstatat(old, "init", &st, 0) == -1 &&
	    fstatat(old, "lib/mod.ko", &st, 0) == -1 &&
	    strcmp(got(p), "gsp") == 0 &&
	    strcmp(said, "initramfs deleted: 2 entries\n") == 0,
	    "firmware: the delete leaves lib/firmware, takes init and the "
	    "module");
	(void)close(old);

	/* Void's root: /lib a link to usr/lib, a firmware file of its own. */
	r = root(ROOT_GOOD, d, sizeof(d));
	(void)snprintf(p, sizeof(p), "%s/usr/lib/firmware", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/usr/lib/firmware/root.bin", d);
	put(p, "root");
	(void)snprintf(p, sizeof(p), "%s/lib", d);
	(void)symlink("usr/lib", p);
	said[0] = '\0';
	check(gfw_bind(fw, r) == 0 &&
	    strcmp(said, "firmware: bound over /lib/firmware\n") == 0,
	    "firmware: bound, one line");
	(void)snprintf(p, sizeof(p),
	    "%s/lib/firmware/nvidia/595/gsp_ga10x.bin", d);
	check(strcmp(got(p), "gsp") == 0, "firmware: the root's /lib/firmware "
	    "reads the archive's file");
	(void)snprintf(p, sizeof(p), "%s/usr/lib/firmware/root.bin", d);
	check(got(p)[0] == '\0', "firmware: the root's own file hidden");
	(void)snprintf(p, sizeof(p), "%s/usr/lib/firmware", d);
	check(statvfs(p, &vfs) == 0 && (vfs.f_flag & ST_RDONLY) &&
	    (vfs.f_flag & ST_NOSUID) && (vfs.f_flag & ST_NODEV) &&
	    (vfs.f_flag & ST_NOEXEC),
	    "firmware: read-only, nosuid, nodev and noexec");
	(void)close(r);

	/* A root with no /lib/firmware: no bind, one line. */
	old = initramfs(0);
	(void)snprintf(p, sizeof(p), "%s/old/lib/firmware", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/old/lib/firmware/nvidia", top);
	(void)mkdir(p, 0755);
	fw = gfw_take(old);
	(void)close(old);
	r = root(ROOT_GOOD, d, sizeof(d));
	said[0] = '\0';
	check(fw >= 0 && gfw_bind(fw, r) == -1 && lines() == 1 &&
	    strncmp(said, "firmware: not bound: no /lib/firmware ", 38) == 0,
	    "firmware: a root with no /lib/firmware: no bind, one line");
	(void)close(r);
	check(nfds() == n0, "firmware: no descriptor left");
}

static int
ns(void)
{
	char	map[64];
	uid_t	uid = getuid();
	gid_t	gid = getgid();
	int	fd;

	/* Our ids before the unshare: after it, they are the overflow id. */
	if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
		return (-1);
	if ((fd = open("/proc/self/setgroups", O_WRONLY)) != -1) {
		(void)write(fd, "deny", 4);
		(void)close(fd);
	}
	(void)snprintf(map, sizeof(map), "0 %u 1", (unsigned)uid);
	if ((fd = open("/proc/self/uid_map", O_WRONLY)) == -1 ||
	    write(fd, map, strlen(map)) == -1)
		return (-1);
	(void)close(fd);
	(void)snprintf(map, sizeof(map), "0 %u 1", (unsigned)gid);
	if ((fd = open("/proc/self/gid_map", O_WRONLY)) == -1 ||
	    write(fd, map, strlen(map)) == -1)
		return (-1);
	(void)close(fd);
	return (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
}

int
main(void)
{
	char	p[128];
	pid_t	pid;
	int	st, dri;

	printf("=== test_guest_mesa ===\n");
	(void)snprintf(top, sizeof(top), "%s/swmmesa.XXXXXX",
	    getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
	if (mkdtemp(top) == NULL) {
		printf("  FAIL: no temporary directory\n");
		return (1);
	}
	(void)snprintf(p, sizeof(p), "%s/old", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/root", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/dri", top);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/dri/renderD128", top);
	put(p, "");

	/* The binds go with the child's namespace; the parent cleans up. */
	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		if (ns() != 0) {
			printf("  skip: no user and mount namespace (%s)\n",
			    strerror(errno));
			(void)fflush(stdout);
			_exit(0);
		}
		(void)snprintf(p, sizeof(p), "%s/dri", top);
		dri = open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		take(dri);
		bind(dri);
		firmware();
		printf("\n--- %d/%d passed, %d failed ---\n",
		    tests - failures, tests, failures);
		(void)fflush(stdout);
		_exit(failures > 0);
	}
	st = 1;
	if (pid == -1 || waitpid(pid, &st, 0) != pid)
		printf("  FAIL: no child\n");
	(void)snprintf(p, sizeof(p), "rm -rf '%s'", top);
	(void)system(p);
	return (!WIFEXITED(st) || WEXITSTATUS(st) != 0);
}
