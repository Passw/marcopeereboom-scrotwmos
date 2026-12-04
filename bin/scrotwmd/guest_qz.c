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
 * The guest's quiesce (lib/libsession/qz.h): PID 1 opens port 2 of the
 * console before it forks, the one port that is the monitor's, and a
 * thread of its own serves it: hello, then each freeze (syncfs, then
 * FIFREEZE of the root) and thaw, each disk the hot-plug slot is given
 * (mounted) and each ask to let it go.  While the root is frozen the
 * thread touches only memory, the port and the clock: a write to the
 * root would wait for the thaw that only it makes.  A let-go reads sysfs
 * and /dev, neither the root's; a take is refused while frozen
 * (qz_guest_take).  In a disk VM what a take mounted is served to dom0
 * on the bus, the port /dev/fuse is relayed to, by the share's FUSE
 * server as the user, until the let-go.
 */

#include "bin/scrotwmd/guest.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/qz.h"
#include "lib/libbus/bus_port.h"
#include "lib/libsession/sysfs.h"
#include "vmm/fuse_srv.h"
#include "vmm/hot_wire.h"

#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <linux/fuse.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define QZ_PORT		"/dev/vport0p2"
#define QZ_DISK		"/run/disk"	/* PID 1's tmpfs: no name the user's */
#define QZ_MNT_MAX	16		/* the disk, or its partitions */
#define QZ_MKFS_FD	3		/* mkfs.xfs, in its child */
#define QZ_SRV_FDS	16		/* the server's own: the port, stdio */

#ifndef FS_IOC_SHUTDOWN		/* XFS's and ext4's, one number */
#define FS_IOC_SHUTDOWN	_IOR('X', 125, uint32_t)
#endif
#define QZ_SHUTDOWN_NOLOG	2	/* FS_SHUTDOWN_FLAGS_NOLOGFLUSH */

static int	qz_fd = -1;
static int	qz_root = -1;
static int	qz_mkfs = -1;
static const struct guest_user	*qz_user;
static int	qz_serve;		/* a disk VM: the take is served */
static pid_t	qz_srv = -1;		/* its server */
static uint8_t	qz_req[VFS_MSG_MAX], qz_rep[VFS_MSG_MAX];

static int	qz_unmount(int);
/* What a take mounted, the let-go's to unmount, the last first. */
static char	qz_mnt[QZ_MNT_MAX][sizeof(QZ_DISK) + 8];
static int	qz_nmnt;

static int64_t
qz_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int
qz_freeze(void *arg)
{
	(void)arg;
	/* The slow flush first, writers running; the freeze then quick. */
	(void)syncfs(qz_root);
	return (ioctl(qz_root, FIFREEZE, 0) == 0 ? 0 : -1);
}

static int
qz_thaw(void *arg)
{
	(void)arg;
	return (ioctl(qz_root, FITHAW, 0) == 0 ? 0 : -1);
}

/*
 * The hot-plug slot's disk: the vd disk whose id is HOT_SLOT_ID, its
 * name into name (cap NAME_MAX + 1).  0, or -1: no slot.
 */
static int
qz_slot(char *name)
{
	char		 dir[sizeof("/sys/block/") + NAME_MAX];
	char		 id[sizeof(HOT_SLOT_ID) + 1];
	struct dirent	*de;
	DIR		*d;
	int		 found = 0;

	if ((d = opendir("/sys/block")) == NULL)
		return (-1);
	while (!found && (de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "vd", 2) != 0)
			continue;
		(void)snprintf(dir, sizeof(dir), "/sys/block/%s", de->d_name);
		if (sys_line(dir, "serial", id, sizeof(id)) == 0 &&
		    strcmp(id, HOT_SLOT_ID) == 0) {
			(void)strlcpy(name, de->d_name, NAME_MAX + 1);
			found = 1;
		}
	}
	(void)closedir(d);
	return (found ? 0 : -1);
}

/* The slot's partitions: each's name, and its number as sysfs says. */
struct qz_part {
	char	name[NAME_MAX + 1];
	char	num[12];
};

/* name's partitions into part (at most max); how many. */
static int
qz_parts(const char *name, struct qz_part *part, int max)
{
	char		 dir[sizeof("/sys/block/") + 2 * NAME_MAX + 2];
	struct dirent	*de;
	DIR		*d;
	size_t		 n = strlen(name);
	int		 k = 0;

	(void)snprintf(dir, sizeof(dir), "/sys/block/%s", name);
	if ((d = opendir(dir)) == NULL)
		return (0);
	while (k < max && (de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, name, n) != 0)
			continue;
		(void)snprintf(dir, sizeof(dir), "/sys/block/%s/%s", name,
		    de->d_name);
		if (sys_line(dir, "partition", part[k].num,
		    sizeof(part[k].num)) == 0) {
			(void)strlcpy(part[k].name, de->d_name,
			    sizeof(part[k].name));
			k++;
		}
	}
	(void)closedir(d);
	return (k);
}

/*
 * The slot's nodes, the disk's and each partition's, given to uid: the
 * user's for a raw disk, root's again at each let-go.
 */
static void
qz_nodes(const char *name, uid_t uid, gid_t gid)
{
	struct qz_part	part[QZ_MNT_MAX];
	char		dev[sizeof("/dev/") + NAME_MAX];
	int		i, n = qz_parts(name, part, QZ_MNT_MAX);

	for (i = -1; i < n; i++) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", i < 0 ? name :
		    part[i].name);
		(void)chown(dev, uid, gid);
		(void)chmod(dev, 0600);
	}
}

/*
 * 1 when anyone holds the slot: a mount, a mapper or a superblock a
 * pulled disk left (the exclusive open refused), or a process with its
 * node or a partition's open (a chown revokes no descriptor, and the
 * slot is one device for every disk given it: a raw fd kept writes to
 * the next).  The kernel says no opener, so each process's fds are
 * looked at by the device they name.
 */
static int
qz_held(const char *name)
{
	struct qz_part	 part[QZ_MNT_MAX];
	char		 dev[sizeof("/dev/") + NAME_MAX];
	char		 fdd[sizeof("/proc//fd") + NAME_MAX];
	dev_t		 rdev[QZ_MNT_MAX + 1];
	struct dirent	*pe, *fe;
	struct stat	 st;
	DIR		*pd, *fdir;
	int		 fd, i, k, n, held = 0;

	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = open(dev, O_RDONLY | O_EXCL | O_CLOEXEC)) < 0)
		return (errno == EBUSY);
	(void)close(fd);
	n = qz_parts(name, part, QZ_MNT_MAX);
	for (i = -1, k = 0; i < n; i++) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", i < 0 ? name :
		    part[i].name);
		if (stat(dev, &st) == 0 && S_ISBLK(st.st_mode))
			rdev[k++] = st.st_rdev;
	}
	if ((pd = opendir("/proc")) == NULL)
		return (1);
	while (!held && (pe = readdir(pd)) != NULL) {
		if (pe->d_name[0] < '1' || pe->d_name[0] > '9')
			continue;
		(void)snprintf(fdd, sizeof(fdd), "/proc/%s/fd", pe->d_name);
		if ((fdir = opendir(fdd)) == NULL)
			continue;	/* gone since */
		while (!held && (fe = readdir(fdir)) != NULL)
			if (fstatat(dirfd(fdir), fe->d_name, &st, 0) == 0 &&
			    S_ISBLK(st.st_mode))
				for (i = 0; i < k; i++)
					held |= st.st_rdev == rdev[i];
		(void)closedir(fdir);
	}
	(void)closedir(pd);
	return (held);
}

/* 1 when dev's first sector says XFS: never made over again. */
static int
qz_has_xfs(const char *dev)
{
	char	magic[4];
	int	fd, has;

	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (1);	/* unread: as if there */
	has = pread(fd, magic, sizeof(magic), 0) != (ssize_t)sizeof(magic) ||
	    memcmp(magic, "XFSB", sizeof(magic)) == 0;
	(void)close(fd);
	return (has);
}

/* The initramfs's mkfs.xfs over dev, made new (-f): 0, or -1. */
static int
qz_mkfs_run(const char *dev)
{
	static char	 prog[] = GUEST_MKFS, q[] = "-q", f[] = "-f", k[] = "-K";
	char		 path[sizeof("/dev/") + NAME_MAX];
	char		*argv[] = { prog, q, f, k, path, NULL };
	char		*envp[] = { NULL };
	pid_t		 pid;
	int		 st;

	(void)strlcpy(path, dev, sizeof(path));
	if (qz_mkfs < 0 || (pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		if (dup2(qz_mkfs, QZ_MKFS_FD) != QZ_MKFS_FD)
			_exit(127);
		closefrom(QZ_MKFS_FD + 1);
		(void)fexecve(QZ_MKFS_FD, argv, envp);
		_exit(127);
	}
	return (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * dev mounted at where, by the first of the kinds the guest kernel
 * takes it as: ours XFS alone, a foreign disk XFS, ext4, vfat or exFAT,
 * noexec, vfat and exFAT owned by the user.  Kept for the let-go.  Not
 * guest_mount_one: each kind tried in turn, a refusal not said.  0, or
 * -1 with the last mount's errno.
 */
static int
qz_mount(const char *dev, const char *where, int ours)
{
	static const char *const	 kinds[] = { "xfs", "ext4", "vfat",
					    "exfat" };
	unsigned long			 fl = MS_NOSUID | MS_NODEV;
	char				 own[64];
	size_t				 i, n = ours ? 1 : 4;
	int				 e = 0;

	if (qz_nmnt >= QZ_MNT_MAX)
		return (-1);
	if (!ours)
		fl |= MS_NOEXEC;
	(void)snprintf(own, sizeof(own), "uid=%u,gid=%u,umask=077",
	    (unsigned)qz_user->uid, (unsigned)qz_user->gid);
	if (mkdir(where, 0755) != 0 && errno != EEXIST)
		return (-1);
	for (i = 0; i < n; i++) {
		if (mount(dev, where, kinds[i], fl, i < 2 ? NULL : own) == 0) {
			(void)strlcpy(qz_mnt[qz_nmnt++], where,
			    sizeof(qz_mnt[0]));
			return (0);
		}
		e = errno;
	}
	(void)rmdir(where);
	errno = e;
	return (-1);
}

/* A size the guest's kernel has read: the config change is its work's. */
#define QZ_SIZE_MS	2000
static int
qz_sized(const char *name)
{
	char	dir[sizeof("/sys/block/") + NAME_MAX], size[32];
	int	t;

	(void)snprintf(dir, sizeof(dir), "/sys/block/%s", name);
	for (t = 0; t < QZ_SIZE_MS; t += 50) {
		if (sys_line(dir, "size", size, sizeof(size)) == 0 &&
		    strcmp(size, "0") != 0)
			return (1);
		(void)usleep(50 * 1000);
	}
	return (0);
}

/*
 * Ours, mounted whole, XFS, at QZ_DISK.  Fresh (its record says its file
 * system is due): made only when XFS refused it as not XFS and its
 * first sector says so too, so a disk with a file system is never made
 * over (one made whose record was not written mounts); then its top
 * the user's, synced before the answer, the record's commit after it.
 */
static int
qz_take_ours(const char *dev, int fresh)
{
	int	fd, ok;

	if (qz_mount(dev, QZ_DISK, 1) != 0 && fresh && errno == EINVAL &&
	    !qz_has_xfs(dev) && qz_mkfs_run(dev) == 0)
		(void)qz_mount(dev, QZ_DISK, 1);
	if (qz_nmnt == 0)
		return (QZ_TOOK_NONE);
	if (!fresh)
		return (QZ_TOOK_MOUNTED);
	if ((fd = open(QZ_DISK, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (QZ_TOOK_NONE);
	ok = fchown(fd, (uid_t)qz_user->uid, (gid_t)qz_user->gid) == 0 &&
	    fchmod(fd, 0700) == 0 &&
	    syncfs(fd) == 0;
	(void)close(fd);
	if (!ok)
		guest_say("disk: its top not the user's\n");
	return (ok ? QZ_TOOK_MOUNTED : QZ_TOOK_NONE);
}

/*
 * The disk VM's server, in its child: QZ_DISK as the take left it, as
 * the user, each FUSE request off the bus to the share's server and its
 * reply back whole.  dom0's kernel sends them; a length that lies ends
 * it, and so does the bus's end.
 */
static void
qz_serve_child(void)
{
	struct vfs_server	*srv;
	size_t			 have = 0, len, off;
	uint32_t		 rl;
	ssize_t			 n;
	int			 root, port, rv;

	/* The disk at 3, the bus at 4, nothing else of PID 1's. */
	if ((root = open(QZ_DISK, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    (port = bus_port_open("/dev", 1, 0)) < 0 ||
	    (root = fcntl(root, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (port = fcntl(port, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    dup3(root, 3, O_CLOEXEC) != 3 || dup3(port, 4, O_CLOEXEC) != 4) {
		guest_say("disk: nothing to serve\n");
		_exit(1);
	}
	closefrom(5);
	if ((srv = vfs_server_new(3)) == NULL)
		_exit(1);
	vfs_server_fit_limits(srv, QZ_SRV_FDS);
	if (guest_user_become(qz_user) != 0)
		_exit(1);
	for (;;) {
		if ((n = read(4, qz_req + have, sizeof(qz_req) - have)) <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			_exit(0);
		}
		have += (size_t)n;
		while ((rv = vfs_msg_whole(qz_req, have,
		    sizeof(struct fuse_in_header), sizeof(qz_req), &rl)) == 1) {
			len = 0;
			if (vfs_serve(srv, qz_req, rl, qz_rep, sizeof(qz_rep),
			    &len) != 0)
				len = 0;
			for (off = 0; off < len; off += (size_t)n)
				while ((n = write(4, qz_rep + off,
				    len - off)) <= 0)
					if (n == 0 || errno != EINTR)
						_exit(1);
			have -= rl;
			memmove(qz_req, qz_req + rl, have);
		}
		if (rv < 0)
			_exit(1);
	}
}

/*
 * A disk VM's take served, once: its server forked.  0, or -1: none,
 * and the take unmounted, nothing of it for dom0.
 */
static int
qz_serve_start(void)
{
	if (!qz_serve || qz_srv != -1)
		return (0);
	if ((qz_srv = fork()) == 0)
		qz_serve_child();
	if (qz_srv < 0) {
		guest_say("disk: no server\n");
		qz_srv = -1;
		(void)qz_unmount(0);
		return (-1);
	}
	guest_say("disk: served\n");
	return (0);
}

/* Its server ended, before the let-go unmounts what it holds open. */
static void
qz_serve_stop(void)
{
	if (qz_srv == -1)
		return;
	(void)kill(qz_srv, SIGKILL);
	(void)waitpid(qz_srv, NULL, 0);
	qz_srv = -1;
}

/*
 * A disk in the hot-plug slot (QZ_TAKE), kind QZ_DISK_*, the let-go
 * asked before it (the monitor's order), so nothing of the last disk is
 * mounted and the nodes are root's.  Its size read, its old blocks
 * dropped from the cache and its partitions read again; refused while
 * anyone holds it.  Ours: qz_take_ours.  Foreign: mounted whole at
 * QZ_DISK, or each partition at QZ_DISK/<its number>, its owners its
 * own (vfat's and exFAT's the user's); nothing mounted, its nodes the
 * user's, a raw disk.  Our disk is never the user's raw: blocks written
 * under its mount would be the guest kernel's to parse.  QZ_TOOK_*.
 */
static int
qz_take(void *arg, int kind)
{
	struct qz_part	part[QZ_MNT_MAX];
	char		name[NAME_MAX + 1], dev[sizeof("/dev/") + NAME_MAX];
	char		where[sizeof(qz_mnt[0])];
	int		fd, i, n, took;

	(void)arg;
	if (qz_nmnt != 0 || qz_slot(name) != 0 || !qz_sized(name))
		return (QZ_TOOK_NONE);
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) >= 0) {
		(void)ioctl(fd, BLKFLSBUF, 0);
		(void)ioctl(fd, BLKRRPART, 0);
		(void)close(fd);
	}
	if (qz_held(name))
		return (QZ_TOOK_NONE);
	if (kind != QZ_DISK_FOREIGN) {
		took = qz_take_ours(dev, kind == QZ_DISK_FRESH);
		return (took == QZ_TOOK_MOUNTED && qz_serve_start() != 0 ?
		    QZ_TOOK_NONE : took);
	}
	if ((n = qz_parts(name, part, QZ_MNT_MAX)) == 0)
		(void)qz_mount(dev, QZ_DISK, 0);
	else if (mkdir(QZ_DISK, 0755) == 0 || errno == EEXIST)
		for (i = 0; i < n; i++) {
			(void)snprintf(where, sizeof(where), "%s/%s", QZ_DISK,
			    part[i].num);
			(void)snprintf(dev, sizeof(dev), "/dev/%s",
			    part[i].name);
			(void)qz_mount(dev, where, 0);
		}
	if (qz_nmnt > 0)
		return (qz_serve_start() != 0 ? QZ_TOOK_NONE : QZ_TOOK_MOUNTED);
	/* A disk VM has nothing to serve of a raw disk. */
	if (qz_serve)
		return (QZ_TOOK_NONE);
	qz_nodes(name, (uid_t)qz_user->uid, (gid_t)qz_user->gid);
	return (QZ_TOOK_RAW);
}

/*
 * What a take mounted, unmounted, the last first: never lazily while
 * its disk is in (a detached mount would write after it is out); a
 * mount still in use refuses, -1.  gone, the slot empty (a disk pulled,
 * or the session's end): nothing to write to, so each is shut down and
 * detached.
 */
static int
qz_unmount(int gone)
{
	uint32_t	how = QZ_SHUTDOWN_NOLOG;
	int		fd;

	for (; qz_nmnt > 0; qz_nmnt--) {
		if (gone) {
			if ((fd = open(qz_mnt[qz_nmnt - 1], O_RDONLY |
			    O_DIRECTORY | O_CLOEXEC)) >= 0) {
				(void)ioctl(fd, FS_IOC_SHUTDOWN, &how);
				(void)close(fd);
			}
			(void)umount2(qz_mnt[qz_nmnt - 1], MNT_DETACH);
		} else if (umount2(qz_mnt[qz_nmnt - 1], 0) != 0)
			return (-1);
		(void)rmdir(qz_mnt[qz_nmnt - 1]);
	}
	(void)rmdir(QZ_DISK);	/* a partitioned disk's, made for them */
	return (0);
}

/*
 * The hot-plug slot's disk let go (QZ_LETGO), before each give and at
 * each eject: unmounted (qz_unmount; an empty slot's shut down), its
 * nodes root's, then refused while anyone holds it (qz_held: a
 * superblock a pulled vfat disk left, which has no shutdown, holds it
 * until its files close).  Then, a disk in, what the guest's cache
 * holds of it is written (BLKFLSBUF syncs it first).  0, or -1.  No
 * slot: nothing to let go, 0.
 */
static int
qz_letgo(void *arg)
{
	char	name[NAME_MAX + 1], dir[sizeof("/sys/block/") + NAME_MAX];
	char	dev[sizeof("/dev/") + NAME_MAX], size[32];
	int	fd, ok, gone;

	(void)arg;
	qz_serve_stop();
	if (qz_slot(name) != 0)
		return (0);
	(void)snprintf(dir, sizeof(dir), "/sys/block/%s", name);
	gone = sys_line(dir, "size", size, sizeof(size)) == 0 &&
	    strcmp(size, "0") == 0;
	if (qz_unmount(gone) != 0)
		return (-1);
	qz_nodes(name, 0, 0);
	if (qz_held(name))
		return (-1);
	if (gone)
		return (0);
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = open(dev, O_RDONLY | O_EXCL | O_CLOEXEC)) < 0)
		return (-1);
	ok = fsync(fd) == 0 && ioctl(fd, BLKFLSBUF, 0) == 0;
	(void)close(fd);
	return (ok ? 0 : -1);
}

void
guest_qz_end(void)
{
	qz_serve_stop();
	/* The users swept: unmounted whole, or shut down if one stays. */
	if (qz_unmount(0) != 0)
		(void)qz_unmount(1);
}

static int
qz_send(const struct qz_msg *m)
{
	return (write(qz_fd, m, sizeof(*m)) == (ssize_t)sizeof(*m) ? 0 : -1);
}

static void *
qz_thread(void *arg)
{
	struct qz_guest	g;
	struct qz_msg	in, out;
	struct pollfd	pfd;
	uint8_t		buf[QZ_MSG_LEN];
	size_t		have = 0;
	ssize_t		n;
	int		to;

	(void)arg;
	memset(&g, 0, sizeof(g));
	g.freeze = qz_freeze;
	g.thaw = qz_thaw;
	g.letgo = qz_letgo;
	g.take = qz_take;
	memset(&out, 0, sizeof(out));
	out.op = QZ_HELLO;
	if (qz_send(&out) != 0)
		return (NULL);
	for (;;) {
		to = qz_guest_tick(&g, qz_now_ms());
		pfd.fd = qz_fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, to) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd.revents == 0)
			continue;	/* the hold's end: the tick thaws */
		if ((n = read(qz_fd, buf + have, sizeof(buf) - have)) <= 0) {
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			break;		/* the monitor is gone */
		}
		if ((have += (size_t)n) < sizeof(buf))
			continue;
		have = 0;
		memcpy(&in, buf, sizeof(in));
		if (qz_guest_take(&g, &in, qz_now_ms(), &out) &&
		    qz_send(&out) != 0)
			break;
	}
	qz_guest_gone(&g);
	return (NULL);
}

/*
 * The port, and what its thread takes: mkfs, the uid and gid a disk is
 * mounted for.  mkfs is ours from here: with no port nothing runs it,
 * and it is closed, so PID 1 holds only what it uses.
 */
int
guest_qz_open(int mkfs, const struct guest_user *u, int serve)
{
	qz_user = u;
	qz_serve = serve;
	/* Only a VMM given -Q has the port: none, no quiesce, said. */
	if ((qz_fd = open(QZ_PORT, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0)
		goto fail;
	/* The slot is found, and its size read, in sysfs. */
	if (guest_sysfs() != 0 ||
	    (qz_root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		(void)close(qz_fd);
		qz_fd = -1;
		goto fail;
	}
	qz_mkfs = mkfs;
	return (0);
fail:
	if (mkfs >= 0)
		(void)close(mkfs);
	return (-1);
}

void
guest_qz_start(void)
{
	pthread_t	t;

	if (qz_fd >= 0 && pthread_create(&t, NULL, qz_thread, NULL) == 0)
		(void)pthread_detach(t);
}
