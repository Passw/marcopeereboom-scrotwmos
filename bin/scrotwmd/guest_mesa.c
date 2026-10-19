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
 * guest_mesa -- PID 1's overlay of the guest's native-context Mesa, and
 * the initramfs's delete that spares it (guest_mesa.h).
 *
 * The root's own Mesa has no native-context backend, so on a device
 * that offers native context alone its programs would draw on the CPU.
 * The overlay is the tree's own Mesa for them, signed with the kernel:
 * five files bound over the root's real ones (the root's links then
 * lead to them), and its libgallium beside them on /run, where each of
 * its libraries looks first.  The root is the guest's to write, so
 * nothing of it is read to decide: each name is looked up under the
 * root's own root, the five by no link at all, and what is bound is
 * bound through the descriptors of the files looked at, never a path
 * looked up twice.  Nothing of the root's has run yet, and the binds
 * are read-only, nosuid and nodev before they are placed.
 */

#include "bin/scrotwmd/guest_mesa.h"
#include "bin/scrotwmd/guest_gpu.h"
#include "bin/scrotwmd/guest.h"

#include <sys/stat.h>
#include <sys/syscall.h>

#include <linux/mount.h>
#include <linux/openat2.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef AT_RECURSIVE
#define AT_RECURSIVE	0x8000		/* include/uapi/linux/fcntl.h */
#endif

#define GMESA_ATTR		(MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | \
				    MOUNT_ATTR_NODEV)

/* The files bound over the root's: its real files, not their links. */
static const char *const	gmesa_bound[] = {
	"libEGL_mesa.so.0.0.0",
	"libGLX_mesa.so.0.0.0",
	"libgbm.so.1.0.0",
	"gbm/dri_gbm.so",
	"dri/libdril_dri.so"
};
#define GMESA_NBOUND	(sizeof(gmesa_bound) / sizeof(gmesa_bound[0]))

static void
gmesa_say(const char *what, const char *why, int e)
{
	char	line[GMESA_LINE];

	if (e != 0)
		(void)snprintf(line, sizeof(line), "mesa: %s: %s: errno %d\n",
		    what, why, e);
	else
		(void)snprintf(line, sizeof(line), "mesa: %s: %s\n", what, why);
	guest_say(line);
}

int
gmesa_take(int oldroot, int dri)
{
	struct stat	st;
	char		gpu[GGPU_LINE];
	int		fd, path;

	if (fstatat(oldroot, GMESA_DIR, &st, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno != ENOENT)
			gmesa_say("native context ignored", "no " GMESA_DIR,
			    errno);
		return (-1);
	}
	/* The device of the first render node; a real GPU says nothing. */
	if ((fd = ggpu_render(dri)) == -1) {
		gmesa_say("native context ignored", "no GPU device", 0);
		return (-1);
	}
	path = ggpu_path(fd, gpu, sizeof(gpu));
	(void)close(fd);
	if (path != GGPU_NCTX) {
		gmesa_say("native context ignored", gpu[0] != '\0' ? gpu :
		    "not virtio_gpu", 0);
		return (-1);
	}
	if (!S_ISDIR(st.st_mode)) {
		gmesa_say("native context ignored", GMESA_DIR " is not a "
		    "directory", 0);
		return (-1);
	}
	/* A bind from the old root after the switch needs a descriptor. */
	fd = (int)syscall(SYS_open_tree, oldroot, GMESA_DIR, OPEN_TREE_CLONE |
	    OPEN_TREE_CLOEXEC | AT_SYMLINK_NOFOLLOW);
	if (fd == -1)
		gmesa_say("native context ignored", "no clone of " GMESA_DIR,
		    errno);
	return (fd);
}

/*
 * The initramfs, deleted through the descriptor we kept on its root
 * before the switch, the way switch_root does: every entry unlinked,
 * directories after their contents, never crossing to another device
 * — after the moves there is none under it, but the rule costs
 * nothing.  What this buys is hygiene, not memory: the old root is
 * unreachable to the unprivileged compositor and the files unpacked
 * into it — the modules above all — are freed, while our own text
 * stays resident for the life of the guest, as any running program's
 * does (the archive itself the kernel freed after unpacking it).  The
 * one entry it keeps, keep at the top, is the overlay PID 1 holds: its
 * files stay in the guest's memory for the VM's life.  Counts what it
 * unlinked; returns 0 when every unlink succeeded.
 */
static int
delete_tree(int dfd, dev_t dev, const char *keep, unsigned long *gone)
{
	DIR		*d;
	struct dirent	*e;
	struct stat	 st;
	int		 sub, rv = 0;

	d = fdopendir(dfd);
	if (d == NULL) {
		(void)close(dfd);
		return (-1);
	}
	while ((e = readdir(d)) != NULL) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		if (keep != NULL && strcmp(e->d_name, keep) == 0)
			continue;
		if (fstatat(dirfd(d), e->d_name, &st,
		    AT_SYMLINK_NOFOLLOW) != 0) {
			rv = -1;
			continue;
		}
		if (st.st_dev != dev)
			continue;
		if (S_ISDIR(st.st_mode)) {
			sub = openat(dirfd(d), e->d_name,
			    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (sub < 0 || delete_tree(sub, dev, NULL, gone) != 0)
				rv = -1;
			if (unlinkat(dirfd(d), e->d_name, AT_REMOVEDIR) != 0)
				rv = -1;
			else
				(*gone)++;
		} else if (unlinkat(dirfd(d), e->d_name, 0) != 0)
			rv = -1;
		else
			(*gone)++;
	}
	(void)closedir(d);
	return (rv);
}

void
initramfs_delete(int oldroot, int mesa)
{
	struct stat	st;
	char		line[80];
	unsigned long	gone = 0;
	int		fd;

	if (fstat(oldroot, &st) != 0) {
		(void)snprintf(line, sizeof(line), "initramfs: cannot stat "
		    "the old root errno=%d\n", errno);
		guest_say(line);
		return;
	}
	fd = openat(oldroot, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		(void)snprintf(line, sizeof(line), "initramfs: cannot reopen "
		    "the old root errno=%d\n", errno);
		guest_say(line);
		return;
	}
	if (delete_tree(fd, st.st_dev, mesa >= 0 ? GMESA_DIR : NULL,
	    &gone) == 0)
		(void)snprintf(line, sizeof(line),
		    "initramfs deleted: %lu entries\n", gone);
	else
		(void)snprintf(line, sizeof(line),
		    "initramfs not wholly deleted: %lu entries\n",
		    gone);
	guest_say(line);
}

/* name under dir, looked up as if root were /, with resolve's rules. */
static int
gmesa_lookup(int root, const char *dir, const char *name, uint64_t resolve,
    uint64_t flags)
{
	struct open_how	how;
	char		path[GMESA_LINE];

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >=
	    (int)sizeof(path)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	memset(&how, 0, sizeof(how));
	how.flags = flags | O_CLOEXEC;
	how.resolve = resolve | RESOLVE_IN_ROOT;
	return ((int)syscall(SYS_openat2, root, path, &how, sizeof(how)));
}

/* fd, a file and not another kind; closed when it is not. */
static int
gmesa_file(int fd)
{
	struct stat	st;

	if (fd == -1)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		errno = EINVAL;
		return (-1);
	}
	return (fd);
}

/*
 * Each soname of the overlay's list, a file under the root's usr/lib,
 * found as the loader finds it: through the root's links, never out of
 * the root.  The list is the overlay's own, signed with it.  0, or -1
 * with why said.
 */
static int
gmesa_needed(int mesa, int root)
{
	char	 list[GMESA_NEEDED_MAX + 1], why[GMESA_LINE], *s, *nl;
	ssize_t	 n;
	int	 fd;

	fd = openat(mesa, GMESA_NEEDED, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd == -1) {
		gmesa_say("native context not bound", "no list of sonames",
		    errno);
		return (-1);
	}
	n = read(fd, list, sizeof(list));
	(void)close(fd);
	/* Whole: each line ended, and no NUL for a string to stop at. */
	if (n <= 0 || n > GMESA_NEEDED_MAX || list[n - 1] != '\n' ||
	    memchr(list, '\0', n) != NULL) {
		gmesa_say("native context not bound", "its list of sonames "
		    "is not whole", 0);
		return (-1);
	}
	list[n] = '\0';
	for (s = list; *s != '\0'; s = nl + 1) {
		nl = strchr(s, '\n');
		*nl = '\0';
		if (*s == '\0' || strchr(s, '/') != NULL ||
		    strcmp(s, ".") == 0 || strcmp(s, "..") == 0) {
			gmesa_say("native context not bound", "a soname of "
			    "its list is not a name", 0);
			return (-1);
		}
		fd = gmesa_file(gmesa_lookup(root, GMESA_ROOTLIB, s,
		    RESOLVE_NO_MAGICLINKS, O_PATH));
		if (fd == -1) {
			(void)snprintf(why, sizeof(why), "no %.64s in /"
			    GMESA_ROOTLIB, s);
			gmesa_say("native context not bound", why, errno);
			return (-1);
		}
		(void)close(fd);
	}
	return (0);
}

/* run/swm/mesa under root, on the tmpfs PID 1 mounted on /run. */
static int
gmesa_rundir(int root)
{
	struct stat	st, rst;
	int		fd, sub;

	fd = gmesa_lookup(root, ".", "run", RESOLVE_NO_SYMLINKS,
	    O_RDONLY | O_DIRECTORY);
	if (fd == -1 || fstat(fd, &st) != 0 || fstat(root, &rst) != 0 ||
	    st.st_dev == rst.st_dev) {
		gmesa_say("native context not bound", "/run is not our tmpfs",
		    fd == -1 ? errno : 0);
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	if ((mkdirat(fd, "swm", 0755) != 0 && errno != EEXIST) ||
	    (sub = openat(fd, "swm", O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1) {
		gmesa_say("native context not bound", "no /run/swm", errno);
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	fd = -1;
	if ((mkdirat(sub, "mesa", 0755) != 0 && errno != EEXIST) ||
	    (fd = openat(sub, "mesa", O_PATH | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1)
		gmesa_say("native context not bound", "no /" GMESA_RUN,
		    errno);
	(void)close(sub);
	return (fd);
}

/* fd, a mount not yet placed, made read-only, nosuid and nodev. */
static int
gmesa_seal(int fd, unsigned int flags)
{
	struct mount_attr	attr;

	memset(&attr, 0, sizeof(attr));
	attr.attr_set = GMESA_ATTR;
	return ((int)syscall(SYS_mount_setattr, fd, "", AT_EMPTY_PATH | flags,
	    &attr, sizeof(attr)));
}

/* The mount from placed over the file or directory to. */
static int
gmesa_place(int from, int to)
{
	return ((int)syscall(SYS_move_mount, from, "", to, "",
	    MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH));
}

int
gmesa_bind(int mesa, int root)
{
	char		path[GMESA_LINE];
	int		to[GMESA_NBOUND], from[GMESA_NBOUND];
	int		run = -1, rv = -1, fd;
	size_t		i;

	for (i = 0; i < GMESA_NBOUND; i++)
		to[i] = from[i] = -1;
	if (gmesa_needed(mesa, root) != 0)
		goto out;
	/* Each target the root's file, by no link on its way. */
	for (i = 0; i < GMESA_NBOUND; i++) {
		to[i] = gmesa_file(gmesa_lookup(root, GMESA_ROOTLIB,
		    gmesa_bound[i], RESOLVE_NO_SYMLINKS, O_PATH));
		if (to[i] == -1) {
			(void)snprintf(path, sizeof(path), "/%s/%s is not a "
			    "file", GMESA_ROOTLIB, gmesa_bound[i]);
			gmesa_say("native context not bound", path, errno);
			goto out;
		}
		(void)snprintf(path, sizeof(path), "%s/%s", GMESA_LIB,
		    gmesa_bound[i]);
		fd = gmesa_file(openat(mesa, path, O_PATH | O_NOFOLLOW |
		    O_CLOEXEC));
		if (fd == -1) {
			gmesa_say("native context not bound", "the overlay has "
			    "no file of the five", errno);
			goto out;
		}
		(void)close(fd);
	}
	if ((run = gmesa_rundir(root)) == -1)
		goto out;
	if (gmesa_seal(mesa, AT_RECURSIVE) != 0 ||
	    gmesa_place(mesa, run) != 0) {
		gmesa_say("native context not bound", "not placed on /"
		    GMESA_RUN, errno);
		goto out;
	}
	/* Each file cloned and sealed, all before the first is placed. */
	for (i = 0; i < GMESA_NBOUND; i++) {
		(void)snprintf(path, sizeof(path), "%s/%s", GMESA_LIB,
		    gmesa_bound[i]);
		from[i] = (int)syscall(SYS_open_tree, mesa, path,
		    OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_SYMLINK_NOFOLLOW);
		if (from[i] == -1 || gmesa_seal(from[i], 0) != 0) {
			gmesa_say("native context not bound", "no clone of a "
			    "file of the five", errno);
			goto out;
		}
	}
	for (i = 0; i < GMESA_NBOUND; i++)
		if (gmesa_place(from[i], to[i]) != 0) {
			(void)snprintf(path, sizeof(path), "/%s/%s not bound, "
			    "nor any after it", GMESA_ROOTLIB, gmesa_bound[i]);
			gmesa_say("native context half bound", path, errno);
			goto out;
		}
	guest_say("mesa: native context bound\n");
	rv = 0;
out:
	for (i = 0; i < GMESA_NBOUND; i++) {
		if (to[i] != -1)
			(void)close(to[i]);
		if (from[i] != -1)
			(void)close(from[i]);
	}
	if (run != -1)
		(void)close(run);
	(void)close(mesa);
	return (rv);
}
