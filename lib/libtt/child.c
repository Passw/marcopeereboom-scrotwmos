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
 * child.c -- the place child (child.h).  Its job comes on ctl, one
 * message: the place disk's name under /sys/block ("" a network place's)
 * and its rights, the bus and the point (none: no source).  An end of
 * ctl with no job ends it.
 */

#include "lib/libtt/child.h"
#include "lib/libtt/agent.h"
#include "lib/libtt/serve.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/mount_api.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/sysfs.h"	/* sys_fd_disks */

#include <linux/magic.h>	/* the file systems a place may be on */

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <sched.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHILD_MNT	"/run/swm-place"
#define CHILD_DEPTH	64		/* a place path's directories, most */

static int	child_point = -1;
static int	child_store = -1;	/* the store the job keeps, its disks */

/* The job's point, a copy's source, once; none: OK, no source. */
static unsigned
child_point_fd(int *src)
{
	*src = child_point;
	child_point = -1;
	return (BACKUP_OK);
}

/*
 * fd's mount id, or 0.
 */
static uint64_t
child_mnt_id(int fd)
{
	struct statx	sx;

	if (statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &sx) != 0 ||
	    (sx.stx_mask & STATX_MNT_ID) == 0)
		return (0);
	return (sx.stx_mnt_id);
}

/*
 * Is fd a mount's root: the directory the user mounted?  1, 0: a kernel
 * before 5.8 (no STATX_ATTR_MOUNT_ROOT) says not, so not mounted; the
 * pinned one has it.
 */
static int
child_mount_root(int fd)
{
	struct statx	sx;

	return (statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &sx) == 0 &&
	    (sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0 &&
	    (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0);
}

/*
 * path, the directory the user mounted, walked from "/" a name at a
 * time, no symlink taken, into *fd (O_PATH): every directory on the way
 * root's and writable by root alone, so no user can put a mount or
 * another directory at path later (a FUSE mount of theirs would take
 * root's copies).  path itself a mount's root, not the root's own: else
 * the user's mount is not there.  A BACKUP_* code; an unfit one's
 * (BACKUP_UNFIT) why in *why.
 */
static unsigned
child_walk(const char *path, int *fd, uint32_t *why)
{
	struct stat	 sb[CHILD_DEPTH], lb;
	char		 p[PATH_MAX], *c, *next;
	uint64_t	 root, mnt;
	size_t		 n = 0, i;
	int		 d, e;

	if (strlcpy(p, path, sizeof(p)) >= sizeof(p) || p[0] != '/' ||
	    (d = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (BACKUP_BAD);
	root = child_mnt_id(d);
	for (c = p + 1; c != NULL && *c != '\0'; c = next) {
		if ((next = strchr(c, '/')) != NULL)
			*next++ = '\0';
		if (n == CHILD_DEPTH) {
			(void)close(d);
			return (BACKUP_BAD);
		}
		if (fstat(d, &sb[n]) != 0) {
			(void)close(d);
			return (BACKUP_IO);
		}
		n++;
		if (strcmp(c, "..") == 0 || strcmp(c, ".") == 0) {
			(void)close(d);
			return (BACKUP_BAD);
		}
		/* Gone: a mount not there; a link or a file: unfit. */
		if (fstatat(d, c, &lb, AT_SYMLINK_NOFOLLOW) != 0) {
			e = errno;
			(void)close(d);
			if (e == ENOENT) {
				warnx("place: %s: not mounted", path);
				return (BACKUP_ABSENT);
			}
			errno = e;
			warn("place: %s: %s", path, c);
			return (BACKUP_IO);
		}
		if (!S_ISDIR(lb.st_mode)) {
			(void)close(d);
			*why = S_ISLNK(lb.st_mode) ? BACKUP_U_LINK :
			    BACKUP_U_NOTDIR;
			return (BACKUP_UNFIT);
		}
		if ((e = openat(d, c, O_PATH | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0) {
			e = errno;
			(void)close(d);
			/* Gone since the look: unmounted, as above. */
			if (e == ENOENT) {
				warnx("place: %s: not mounted", path);
				return (BACKUP_ABSENT);
			}
			errno = e;
			warn("place: %s: %s", path, c);
			return (BACKUP_IO);
		}
		(void)close(d);
		d = e;
	}
	if (root == 0 || (mnt = child_mnt_id(d)) == 0 || mnt == root ||
	    !child_mount_root(d)) {
		(void)close(d);
		warnx("place: %s: not mounted", path);
		return (BACKUP_ABSENT);
	}
	for (i = 0; i < n; i++)
		if (sb[i].st_uid != 0 ||
		    (sb[i].st_mode & (S_IWGRP | S_IWOTH)) != 0) {
			(void)close(d);
			*why = BACKUP_U_OWNER;
			return (BACKUP_UNFIT);
		}
	*fd = d;
	return (BACKUP_OK);
}

/*
 * Is the place's file system one a copy may go to: a disk's or a
 * network's, never RAM's, the kernel's or a user's FUSE; a disk's none
 * of the store's (child_store, the job's: the box's own, or a restore's
 * new one on its target), which hold the ESP too.  A BACKUP_* code; an
 * unfit one's (BACKUP_UNFIT) why in *why.
 */
static unsigned
child_fs_ok(int fd, uint32_t *why)
{
	char		 dd[SYS_DEV_DISKS][PATH_MAX];
	char		 rd[SYS_DEV_DISKS][PATH_MAX];
	struct statfs	 sf;
	size_t		 nd, nr, i, j;

	if (fstatfs(fd, &sf) != 0)
		return (BACKUP_IO);
	switch (sf.f_type) {
	case NFS_SUPER_MAGIC:
	case CIFS_SUPER_MAGIC:
	case SMB2_SUPER_MAGIC:
		return (BACKUP_OK);
	case XFS_SUPER_MAGIC:
	case EXT4_SUPER_MAGIC:
	case BTRFS_SUPER_MAGIC:
	case MSDOS_SUPER_MAGIC:
	case EXFAT_SUPER_MAGIC:
		break;
	default:
		*why = BACKUP_U_FS;
		return (BACKUP_UNFIT);
	}
	/* A disk's: found, each of a btrfs's too, and none the store's. */
	if (sys_fd_disks(fd, dd, SYS_DEV_DISKS, &nd) != 0 ||
	    sys_fd_disks(child_store, rd, SYS_DEV_DISKS, &nr) != 0 ||
	    nd == 0 || nr == 0) {
		*why = BACKUP_U_NODISK;
		return (BACKUP_UNFIT);
	}
	for (i = 0; i < nd; i++)
		for (j = 0; j < nr; j++)
			if (strcmp(dd[i], rd[j]) == 0) {
				*why = BACKUP_U_DISK;
				return (BACKUP_UNFIT);
			}
	return (BACKUP_OK);
}

/*
 * A directory place (BACKUP_DIR): the directory m->addr names (the one
 * the user mounted, or its session's below it), walked to (child_walk),
 * on a file system a copy may go to (child_fs_ok), cloned by that fd and
 * put at h->mnt with mf's flags: no path walked twice.  A BACKUP_* code.
 */
static unsigned
child_dir(const struct agent_host *h, const struct backup_mount *m,
    unsigned long mf, uint32_t *why)
{
	struct mount_attr	attr;
	unsigned		code;
	int			fd, tfd;

	if ((code = child_walk(m->addr, &fd, why)) != BACKUP_OK)
		return (code);
	if ((code = child_fs_ok(fd, why)) != BACKUP_OK) {
		(void)close(fd);
		return (code);
	}
	tfd = open_tree(fd, "", OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC |
	    AT_EMPTY_PATH);
	(void)close(fd);
	if (tfd < 0)
		return (BACKUP_IO);
	memset(&attr, 0, sizeof(attr));
	attr.attr_set = MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
	    MOUNT_ATTR_NOEXEC | ((mf & MS_RDONLY) ? MOUNT_ATTR_RDONLY : 0);
	if (mount_setattr(tfd, "", AT_EMPTY_PATH, &attr, sizeof(attr)) != 0 ||
	    (mkdir(h->mnt, 0700) != 0 && errno != EEXIST) ||
	    move_mount(tfd, "", AT_FDCWD, h->mnt, MOVE_MOUNT_F_EMPTY_PATH) !=
	    0) {
		warn("place: %s", m->addr);
		(void)close(tfd);
		return (BACKUP_IO);
	}
	(void)close(tfd);
	return (BACKUP_OK);
}

static const struct agent_host	child_host = {
	.mnt = CHILD_MNT,
	.dir = child_dir,
	.point = child_point_fd,
};

/* The job off ctl: the bus, the store, the point.  The bus, or -1. */
static int
child_take(int ctl)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(3 * sizeof(int))];
	}		 c;
	struct msghdr	 m;
	struct iovec	 v;
	struct cmsghdr	*h;
	char		 b;
	int		 fds[3] = { -1, -1, -1 };
	ssize_t		 n;
	size_t		 nfd;

	memset(&m, 0, sizeof(m));
	memset(&c, 0, sizeof(c));
	v.iov_base = &b;
	v.iov_len = 1;
	m.msg_iov = &v;
	m.msg_iovlen = 1;
	m.msg_control = c.b;
	m.msg_controllen = sizeof(c.b);
	while ((n = recvmsg(ctl, &m, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR)
		;
	if (n <= 0 || (m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
	    (h = CMSG_FIRSTHDR(&m)) == NULL || h->cmsg_level != SOL_SOCKET ||
	    h->cmsg_type != SCM_RIGHTS || h->cmsg_len < CMSG_LEN(sizeof(int)))
		return (-1);
	nfd = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
	memcpy(fds, CMSG_DATA(h), (nfd > 3 ? 3 : nfd) * sizeof(int));
	child_store = fds[1];
	child_point = fds[2];
	if (fds[1] < 0) {
		if (fds[0] >= 0)
			(void)close(fds[0]);
		return (-1);
	}
	return (fds[0]);
}

/*
 * A place's half readied before any job: memory locked, not dumpable,
 * dead with its caller.  0, or -1 said.
 */
static int
child_harden(void)
{
	(void)signal(SIGTERM, SIG_DFL);
	(void)signal(SIGINT, SIG_DFL);
	(void)signal(SIGPIPE, SIG_DFL);
	/*
	 * No swap, no core of what it reads.  Its caller's end is its own
	 * (PDEATHSIG): no place held mounted after.  It stays root,
	 * CAP_SYS_ADMIN its mounts' and so all of root's: a bug in its parse
	 * reaches the box, the key too (tt(8)'s cost).
	 */
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0 ||
	    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0 ||
	    prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
		warn("place child: its memory");
		return (-1);
	}
	return (0);
}

/* The job on bus, its point child_point, served: no return. */
static void __attribute__((__noreturn__))
child_serve(int bus)
{
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		warn("place child: a mount namespace");
		_exit(1);
	}
	serve(bus, &child_host);
	/* The unmount writes the place's file system out. */
	agent_unmount(&child_host);
	_exit(0);
}

/* The child's body: no return. */
static void
child_run(int ctl)
{
	int	bus, nul;

	/* Nothing of the host's but its job's way in, at 3. */
	if (ctl != 3 && dup2(ctl, 3) != 3)
		_exit(1);
	ctl = 3;
	closefrom(4);
	/* No caller's stdin (a restore's: its place's password's pipe). */
	if ((nul = open("/dev/null", O_RDWR | O_CLOEXEC)) < 0 ||
	    dup2(nul, STDIN_FILENO) != STDIN_FILENO)
		_exit(1);
	(void)close(nul);
	if (child_harden() != 0)
		_exit(1);
	if ((bus = child_take(ctl)) < 0)
		_exit(0);
	(void)close(ctl);
	child_serve(bus);
}

int
tt_child_fork(struct tt_child *c, size_t n)
{
	int	sv[2];
	size_t	i;

	for (i = 0; i < TT_CHILD_JOBS; i++) {
		c->pid[i] = -1;
		c->ctl[i] = -1;
		c->pfd[i] = -1;
	}
	for (i = 0; i < n && i < TT_CHILD_JOBS; i++) {
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
		    sv) != 0) {
			warn("place child: socketpair");
			goto fail;
		}
		if ((c->pid[i] = fork()) == 0) {
			(void)close(sv[0]);
			child_run(sv[1]);
		}
		(void)close(sv[1]);
		if (c->pid[i] == -1) {
			warn("place child: fork");
			(void)close(sv[0]);
			goto fail;
		}
		c->ctl[i] = sv[0];
		c->pfd[i] = (int)syscall(SYS_pidfd_open, c->pid[i], 0);
		if (c->pfd[i] < 0) {
			/* Not reaped yet: its pid is still its own. */
			warn("place child: pidfd");
			(void)close(c->ctl[i]);
			c->ctl[i] = -1;
			(void)waitpid(c->pid[i], NULL, 0);
			c->pid[i] = -1;
			goto fail;
		}
	}
	return (0);
fail:
	tt_child_end(c);
	return (-1);
}

pid_t
tt_child_job(struct tt_child *c, int sfd, int pfd, int *bus)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(3 * sizeof(int))];
	}		 cm;
	struct msghdr	 m;
	struct iovec	 v;
	struct cmsghdr	*h;
	char		 nl[] = "\n";
	int		 sv[2], fds[3], nfd;
	pid_t		 pid;
	ssize_t		 n;
	size_t		 i;

	*bus = -1;
	for (i = 0; i < TT_CHILD_JOBS && c->ctl[i] < 0; i++)
		;
	if (i == TT_CHILD_JOBS) {
		warnx("place child: no child left for a job: run tt again");
		return (-1);
	}
	if (sfd < 0) {
		warnx("place child: no store for its job");
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("place child: its bus");
		return (-1);
	}
	fds[0] = sv[1];
	fds[1] = sfd;
	fds[2] = pfd;
	nfd = pfd >= 0 ? 3 : 2;
	memset(&m, 0, sizeof(m));
	memset(&cm, 0, sizeof(cm));
	/* One byte: a job is not an EOF. */
	v.iov_base = nl;
	v.iov_len = 1;
	m.msg_iov = &v;
	m.msg_iovlen = 1;
	m.msg_control = cm.b;
	m.msg_controllen = CMSG_SPACE(nfd * sizeof(int));
	h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET;
	h->cmsg_type = SCM_RIGHTS;
	h->cmsg_len = CMSG_LEN(nfd * sizeof(int));
	memcpy(CMSG_DATA(h), fds, nfd * sizeof(int));
	while ((n = sendmsg(c->ctl[i], &m, MSG_NOSIGNAL)) < 0 &&
	    errno == EINTR)
		;
	(void)close(sv[1]);
	(void)close(c->ctl[i]);
	c->ctl[i] = -1;
	pid = c->pid[i];
	c->pid[i] = -1;
	/* Its job's: the host reaps it (libtt's waitpid). */
	(void)close(c->pfd[i]);
	c->pfd[i] = -1;
	/*
	 * Not taken: the child is gone (EPIPE), or ends at the close; either
	 * way byol.c's waitpid reaps it, so no kill of a pid reaped.
	 */
	if (n < 0) {
		warn("place child: its job");
		(void)close(sv[0]);
		return (-1);
	}
	*bus = sv[0];
	return (pid);
}

void
tt_child_end(struct tt_child *c)
{
	siginfo_t	si;
	size_t		i;

	for (i = 0; i < TT_CHILD_JOBS; i++) {
		if (c->ctl[i] >= 0)
			(void)close(c->ctl[i]);
		c->ctl[i] = -1;
		/* Given no job: its ctl's end ends it; reaped by its pidfd. */
		if (c->pfd[i] >= 0) {
			(void)waitid((idtype_t)P_PIDFD, (id_t)c->pfd[i], &si,
			    WEXITED);
			(void)close(c->pfd[i]);
		}
		c->pfd[i] = -1;
		c->pid[i] = -1;
	}
}
