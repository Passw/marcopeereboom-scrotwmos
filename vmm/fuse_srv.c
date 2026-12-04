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
 * The share's FUSE server.  See fuse_srv.h for the contract and the
 * threat model.  In short: the guest is not trusted; every path step is
 * one component through openat2(RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
 * RESOLVE_NO_MAGICLINKS) from a fd the server holds, every length is
 * bounded before use, and an unknown opcode is ENOSYS.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "vmm/fuse_srv.h"

#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/fuse.h>

/* open_how / RESOLVE_* live in linux/openat2.h; guard for older trees. */
#if defined(__has_include)
#  if __has_include(<linux/openat2.h>)
#    include <linux/openat2.h>
#  endif
#endif
#ifndef RESOLVE_BENEATH
#define RESOLVE_BENEATH		0x08
#endif
#ifndef RESOLVE_NO_SYMLINKS
#define RESOLVE_NO_SYMLINKS	0x04
#endif
#ifndef RESOLVE_NO_MAGICLINKS
#define RESOLVE_NO_MAGICLINKS	0x02
#endif
#ifndef __NR_openat2
#define __NR_openat2		437
#endif

/*
 * open_how may be absent on old headers; define our own with the same
 * layout (the kernel checks the size we pass).
 */
struct fuse_open_how {
	uint64_t	flags;
	uint64_t	mode;
	uint64_t	resolve;
};

#define FUSE_NAME_MAX		255
#define VFS_OFFSET_MAX		0x7fffffffffffffffLL	/* a lock to EOF */

/* The table ceilings (VFS_MAX_INODES / VFS_MAX_HANDLES) live in the header. */

/* One live inode: an O_PATH handle plus the identity the kernel refs. */
struct vino {
	int		fd;		/* O_PATH; -1 = free slot */
	uint64_t	nlookup;	/* kernel lookup count */
	dev_t		dev;
	ino_t		ino;
};

/* One open handle returned by OPEN/OPENDIR. */
struct vh {
	int		fd;		/* -1 = free slot */
	int		is_dir;
	DIR	       *dir;		/* for OPENDIR readdir state */
};

struct vfs_server {
	int		root_fd;
	struct vino	*ino;		/* nodeid n is ino[n-1] */
	size_t		nino;		/* slots initialised (the high water) */
	size_t		ino_cap;	/* slots allocated */
	struct vh	*fh;		/* handle h is fh[h-1] */
	size_t		nfh;		/* slots initialised */
	size_t		fh_cap;		/* slots allocated */
	size_t		max_ino;	/* live-inode ceiling */
	size_t		max_fh;		/* open-handle ceiling */
	uint32_t	share_gid;	/* the share's group; 0 = not told */
	uint32_t	own_gid;	/* the session's own, the VMM's egid */
	int		init_done;
	uint32_t	minor;
	/*
	 * The operator's denial log, rate-limited (vfs_deny_note).  A
	 * guest that cannot write the share retries in a tight loop, so
	 * one line per window carries a count of what it stood in for.
	 */
	double		deny_last;	/* monotonic seconds of the last line */
	unsigned	deny_folded;	/* denials folded since that line */
	int		deny_seen;	/* a line has been emitted at all */
};

static int
sys_openat2(int dfd, const char *path, struct fuse_open_how *how)
{
	return ((int)syscall(__NR_openat2, dfd, path, how, sizeof(*how)));
}

/* --- inode table -------------------------------------------------------- */

static struct vino *
ino_at(struct vfs_server *s, uint64_t nodeid)
{
	if (nodeid == 0 || nodeid > s->nino)
		return (NULL);
	if (s->ino[nodeid - 1].fd < 0)
		return (NULL);
	return (&s->ino[nodeid - 1]);
}

/*
 * Return the nodeid for (dev,ino), reusing a live one or interning a
 * new slot that takes ownership of fd (O_PATH).  On failure closes fd,
 * sets errno (ENFILE at the cap, ENOMEM on allocation failure), and
 * returns 0.
 */
static uint64_t
ino_intern(struct vfs_server *s, dev_t dev, ino_t ino, int fd)
{
	struct vino	*n;
	size_t		 i, slot = s->nino;

	for (i = 0; i < s->nino; i++) {
		if (s->ino[i].fd < 0) {
			if (slot == s->nino)
				slot = i;	/* remember a free slot */
			continue;
		}
		if (s->ino[i].dev == dev && s->ino[i].ino == ino) {
			s->ino[i].nlookup++;
			(void)close(fd);	/* already interned */
			return ((uint64_t)i + 1);
		}
	}
	if (slot == s->nino) {			/* need a fresh slot */
		if (s->nino >= s->max_ino) {
			(void)close(fd);
			errno = ENFILE;
			return (0);
		}
		if (s->nino == s->ino_cap) {	/* grow geometrically */
			size_t	ncap = s->ino_cap ? s->ino_cap * 2 : 8;

			if (ncap > s->max_ino)
				ncap = s->max_ino;
			n = realloc(s->ino, ncap * sizeof(*n));
			if (n == NULL) {
				(void)close(fd);
				errno = ENOMEM;
				return (0);
			}
			s->ino = n;
			s->ino_cap = ncap;
		}
		slot = s->nino++;
	}
	s->ino[slot].fd = fd;
	s->ino[slot].nlookup = 1;
	s->ino[slot].dev = dev;
	s->ino[slot].ino = ino;
	return ((uint64_t)slot + 1);
}

static void
ino_forget(struct vfs_server *s, uint64_t nodeid, uint64_t n)
{
	struct vino	*v = ino_at(s, nodeid);

	if (v == NULL || nodeid == 1)		/* never forget the root */
		return;
	if (n >= v->nlookup) {
		(void)close(v->fd);
		v->fd = -1;
	} else
		v->nlookup -= n;
}

/* --- handle table ------------------------------------------------------- */

/*
 * Allocate a handle owning fd.  On failure sets errno (EMFILE at the
 * cap, ENOMEM on allocation failure) and returns 0; the caller still
 * owns fd.
 */
static uint64_t
fh_alloc(struct vfs_server *s, int fd, int is_dir, DIR *dir)
{
	struct vh	*h;
	size_t		 i;

	for (i = 0; i < s->nfh; i++)
		if (s->fh[i].fd < 0)
			break;
	if (i == s->nfh) {			/* no free slot */
		if (s->nfh >= s->max_fh) {
			errno = EMFILE;
			return (0);
		}
		if (s->nfh == s->fh_cap) {	/* grow geometrically */
			size_t	ncap = s->fh_cap ? s->fh_cap * 2 : 8;

			if (ncap > s->max_fh)
				ncap = s->max_fh;
			h = realloc(s->fh, ncap * sizeof(*h));
			if (h == NULL) {
				errno = ENOMEM;
				return (0);
			}
			s->fh = h;
			s->fh_cap = ncap;
		}
		s->nfh++;
	}
	s->fh[i].fd = fd;
	s->fh[i].is_dir = is_dir;
	s->fh[i].dir = dir;
	return ((uint64_t)i + 1);
}

static struct vh *
fh_at(struct vfs_server *s, uint64_t fh)
{
	if (fh == 0 || fh > s->nfh || s->fh[fh - 1].fd < 0)
		return (NULL);
	return (&s->fh[fh - 1]);
}

static void
fh_free(struct vfs_server *s, uint64_t fh)
{
	struct vh	*h = fh_at(s, fh);

	if (h == NULL)
		return;
	if (h->dir != NULL)
		(void)closedir(h->dir);		/* closes h->fd too */
	else
		(void)close(h->fd);
	h->fd = -1;
	h->dir = NULL;
}

/* --- helpers ------------------------------------------------------------ */

struct vfs_server *
vfs_server_new(int root_fd)
{
	struct vfs_server	*s;
	struct stat		 st;
	int			 fd;

	if (fstat(root_fd, &st) != 0)
		return (NULL);
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return (NULL);
	s->root_fd = root_fd;
	/* A private O_PATH handle for the root, nodeid 1. */
	fd = openat(root_fd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		free(s);
		return (NULL);
	}
	s->ino = calloc(1, sizeof(*s->ino));
	if (s->ino == NULL) {
		(void)close(fd);
		free(s);
		return (NULL);
	}
	s->nino = 1;
	s->ino_cap = 1;
	s->max_ino = VFS_MAX_INODES;
	s->max_fh = VFS_MAX_HANDLES;
	s->ino[0].fd = fd;
	s->ino[0].nlookup = 1;
	s->ino[0].dev = st.st_dev;
	s->ino[0].ino = st.st_ino;
	return (s);
}

void
vfs_server_free(struct vfs_server *s)
{
	size_t	i;

	if (s == NULL)
		return;
	for (i = 0; i < s->nino; i++)
		if (s->ino[i].fd >= 0)
			(void)close(s->ino[i].fd);
	for (i = 0; i < s->nfh; i++)
		if (s->fh[i].fd >= 0) {
			if (s->fh[i].dir != NULL)
				(void)closedir(s->fh[i].dir);
			else
				(void)close(s->fh[i].fd);
		}
	free(s->ino);
	free(s->fh);
	free(s);
}

void
vfs_server_set_limits(struct vfs_server *s, size_t max_inodes,
    size_t max_handles)
{
	if (max_inodes != 0)
		s->max_ino = max_inodes < VFS_MAX_INODES ?
		    max_inodes : VFS_MAX_INODES;
	if (max_handles != 0)
		s->max_fh = max_handles < VFS_MAX_HANDLES ?
		    max_handles : VFS_MAX_HANDLES;
}

void
vfs_server_fit_limits(struct vfs_server *s, size_t reserve)
{
	struct rlimit	rl;
	rlim_t		want = VFS_MAX_INODES + VFS_MAX_HANDLES + reserve;
	size_t		mi = VFS_MAX_INODES, mh = VFS_MAX_HANDLES, budget;

	if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
		return;			/* set_limits keeps the built-in caps */
	if (rl.rlim_cur < want) {
		rl.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
		(void)setrlimit(RLIMIT_NOFILE, &rl);
		(void)getrlimit(RLIMIT_NOFILE, &rl);
	}
	if (rl.rlim_cur < want) {	/* still short: scale the caps down */
		budget = rl.rlim_cur > reserve ?
		    (size_t)rl.rlim_cur - reserve : 0;
		mi = budget * 2 / 3;
		mh = budget - mi;
		if (mi == 0)		/* 0 is set_limits' "keep default"; */
			mi = 1;		/* floor so the clamp is not defeated */
		if (mh == 0)
			mh = 1;
	}
	vfs_server_set_limits(s, mi, mh);
}

void
vfs_server_set_share_gid(struct vfs_server *s, uint32_t share_gid,
    uint32_t own_gid)
{
	s->share_gid = share_gid;
	s->own_gid = own_gid;
}

/*
 * A name from the guest must be exactly one path component: non-empty,
 * NUL-terminated at namelen-1, no embedded NUL, no '/', and not "." or
 * "..".  openat2 with RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS then cannot
 * leave the root even if this let something through.
 */
static int
name_ok(const char *name, size_t avail)
{
	size_t	len;

	if (avail == 0)
		return (0);
	len = strnlen(name, avail);
	if (len == 0 || len == avail)		/* empty, or not terminated */
		return (0);
	if (len > FUSE_NAME_MAX)
		return (0);
	if (strchr(name, '/') != NULL)
		return (0);
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return (0);
	return (1);
}

/* openat2 a single component under a parent O_PATH dir fd, confined. */
static int
child_open(int parent_fd, const char *name, uint64_t oflags, uint64_t mode)
{
	struct fuse_open_how	how;

	memset(&how, 0, sizeof(how));
	/*
	 * openat2 is strict: with O_PATH only CLOEXEC/DIRECTORY/NOFOLLOW
	 * are allowed, so no O_NOCTTY here.  RESOLVE_NO_SYMLINKS already
	 * refuses a symlink anywhere in the (single-component) resolve.
	 */
	how.flags = oflags | O_CLOEXEC;
	how.mode = mode;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS;
	return (sys_openat2(parent_fd, name, &how));
}

/* Fill a fuse_attr from a fd (AT_EMPTY_PATH stats the fd itself). */
static int
attr_from_fd(int fd, struct fuse_attr *a)
{
	struct stat	st;

	if (fstatat(fd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) != 0)
		return (-errno);
	memset(a, 0, sizeof(*a));
	a->ino = st.st_ino;
	a->size = (uint64_t)st.st_size;
	a->blocks = (uint64_t)st.st_blocks;
	a->atime = (uint64_t)st.st_atim.tv_sec;
	a->mtime = (uint64_t)st.st_mtim.tv_sec;
	a->ctime = (uint64_t)st.st_ctim.tv_sec;
	a->atimensec = (uint32_t)st.st_atim.tv_nsec;
	a->mtimensec = (uint32_t)st.st_mtim.tv_nsec;
	a->ctimensec = (uint32_t)st.st_ctim.tv_nsec;
	a->mode = st.st_mode;
	a->nlink = (uint32_t)st.st_nlink;
	a->uid = st.st_uid;
	a->gid = st.st_gid;
	a->rdev = (uint32_t)st.st_rdev;
	a->blksize = (uint32_t)st.st_blksize;
	return (0);
}

/*
 * Reopen the pinned inode for I/O through /proc/self/fd.  The O_PATH fd
 * names the exact inode openat2 validated, so this re-resolution reaches
 * that inode and no other; /proc/self/fd/<n> is itself a magic symlink,
 * so it must be followed (no O_NOFOLLOW).
 *
 * Only a regular file may be reopened.  RESOLVE_NO_SYMLINKS stops a
 * symlink but not a device, fifo or socket node -- such a node is not a
 * symlink, so LOOKUP interns it happily.  Reopening it O_RDWR would hand
 * the guest live host I/O on the backing device, an escape past the file
 * tree.  Refuse anything but S_ISREG with EACCES; directories go through
 * the OPENDIR path, never here.  Returns the new fd, or -errno.
 */
static int
reg_reopen(int path_fd, int flags)
{
	struct stat	st;
	int		fd;
	char		proc[64];

	if (fstatat(path_fd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) != 0)
		return (-errno);
	if (!S_ISREG(st.st_mode))
		return (-EACCES);
	(void)snprintf(proc, sizeof(proc), "/proc/self/fd/%d", path_fd);
	/*
	 * openat, said outright: the VMM's filter allows openat and not
	 * open.  glibc's open() is openat already; musl's is open.
	 */
	fd = openat(AT_FDCWD, proc, flags | O_CLOEXEC | O_NOCTTY);
	if (fd < 0)
		return (-errno);
	return (fd);
}

/* --- reply framing ------------------------------------------------------ */

struct reply {
	uint8_t	*buf;
	size_t	 cap;
	size_t	 len;		/* set on return */
	int	 err;		/* the errno just replied, 0 on success */
	int	 framed;	/* 1 = a reply fits, 0 = could not frame */
};

static void
reply_error(struct reply *r, uint64_t unique, int err)
{
	struct fuse_out_header	h;

	if (r->cap < sizeof(h)) {
		r->framed = 0;
		return;
	}
	memset(&h, 0, sizeof(h));
	h.len = (uint32_t)sizeof(h);
	h.error = -err;			/* FUSE wants the negative errno */
	h.unique = unique;
	memcpy(r->buf, &h, sizeof(h));
	r->len = sizeof(h);
	r->err = err;
	r->framed = 1;
}

static void
reply_ok(struct reply *r, uint64_t unique, const void *body, size_t blen)
{
	struct fuse_out_header	h;

	if (r->cap < sizeof(h) + blen) {
		reply_error(r, unique, EOVERFLOW);
		return;
	}
	memset(&h, 0, sizeof(h));
	h.len = (uint32_t)(sizeof(h) + blen);
	h.error = 0;
	h.unique = unique;
	memcpy(r->buf, &h, sizeof(h));
	if (blen > 0)
		memcpy(r->buf + sizeof(h), body, blen);
	r->len = sizeof(h) + blen;
	r->err = 0;
	r->framed = 1;
}

/* --- the operator's denial log ------------------------------------------ */

/* One operator line per this many seconds; the rest are folded into a count. */
#define VFS_DENY_WINDOW_S	2.0

/*
 * The errnos an operator can act on: a share whose group or mode is
 * wrong (EACCES), a read-only mount (EROFS), a full or over-quota
 * backing store (ENOSPC, EDQUOT), a rename that would cross the share
 * boundary (EXDEV), or a guest that has hit a server ceiling (ENFILE,
 * EMFILE).  EPERM is deliberately absent: its sources here are a guest
 * chown/chmod reaching past an owner it does not have, and the server's
 * own refusal of a chgrp off share_gid (op_setattr) -- guest overreach
 * either way, the DAC model and the share invariant working as designed,
 * not a misconfiguration -- so logging it would report routine
 * `cp -p`/`tar -p` as denials.  The ordinary
 * results a working share returns all day (ENOENT, EEXIST, ENOTEMPTY)
 * and the protocol errors a malformed request earns (EINVAL, EPROTO,
 * ENOSYS, EOVERFLOW) are not here either: logging any of them would
 * bury the one line that matters in noise.
 */
static int
deny_class(int err)
{
	switch (err) {
	case EACCES:
	case EROFS:
	case ENOSPC:
	case EDQUOT:
	case EXDEV:
	case ENFILE:	/* the live-inode ceiling */
	case EMFILE:	/* the open-handle ceiling */
		return (1);
	default:
		return (0);
	}
}

/*
 * The cause in words the operator reads, as a fixed literal per errno.
 * Never strerror(3): this runs after the VMM's seccomp filter is
 * installed, and strerror routes an unknown-locale message through
 * gettext, which mmap(2)s a catalog -- a syscall the filter does not
 * allow, so a single denial under a translated LANG would SIGKILL the
 * VMM.  A closed table has one syscall footprint (the warnx write) and
 * one wording on every operator's box.
 */
static const char *
deny_cause(int err)
{
	switch (err) {
	case EACCES:	return ("permission denied (check share_gid and the "
			    "setgid share dir)");
	case EROFS:	return ("the share is mounted read-only");
	case ENOSPC:	return ("the share's backing store is full");
	case EDQUOT:	return ("the share is over its disk quota");
	case EXDEV:	return ("a rename may not cross the share boundary");
	case ENFILE:	return ("the server's live-inode ceiling is reached");
	case EMFILE:	return ("the server's open-handle ceiling is reached");
	default:	return ("denied");
	}
}

/* The op an operator would recognise, not the wire constant. */
static const char *
op_name(uint32_t opcode)
{
	switch (opcode) {
	case FUSE_LOOKUP:	return ("lookup");
	case FUSE_GETATTR:	return ("getattr");
	case FUSE_SETATTR:	return ("setattr");
	case FUSE_READLINK:	return ("readlink");
	case FUSE_MKDIR:	return ("mkdir");
	case FUSE_UNLINK:	return ("unlink");
	case FUSE_RMDIR:	return ("rmdir");
	case FUSE_RENAME:	return ("rename");
	case FUSE_RENAME2:	return ("rename");
	case FUSE_OPEN:		return ("open");
	case FUSE_OPENDIR:	return ("opendir");
	case FUSE_CREATE:	return ("create");
	case FUSE_READ:		return ("read");
	case FUSE_WRITE:	return ("write");
	case FUSE_READDIR:	return ("readdir");
	case FUSE_FSYNC:	return ("fsync");
	case FUSE_FSYNCDIR:	return ("fsyncdir");
	case FUSE_FLUSH:	return ("flush");
	case FUSE_STATFS:	return ("statfs");
	case FUSE_GETLK:	return ("getlk");
	case FUSE_SETLK:	return ("setlk");
	case FUSE_SETLKW:	return ("setlk");
	default:		return ("op");
	}
}

int
vfs_deny_note(struct vfs_server *s, uint32_t opcode, uint32_t uid,
    uint32_t gid, int err, double now_s, char *line, size_t linelen)
{
	char	tail[24] = "";

	if (line == NULL || linelen == 0)
		return (0);
	line[0] = '\0';
	if (!deny_class(err))
		return (0);
	/*
	 * One line per window.  A denial inside it is folded into a count the
	 * next emitted line carries, so a retry storm cannot flood the
	 * operator's log yet none of it is lost to silence.  Fold only while
	 * the clock has advanced: a monotonic read that failed (now_s left
	 * 0.0) or somehow went backwards must not wedge the log shut, so a
	 * non-advancing clock emits rather than swallows.
	 */
	if (s->deny_seen && now_s >= s->deny_last &&
	    now_s - s->deny_last < VFS_DENY_WINDOW_S) {
		s->deny_folded++;
		return (0);
	}
	if (s->deny_folded > 0)
		(void)snprintf(tail, sizeof(tail), " (+%u more)", s->deny_folded);
	(void)snprintf(line, linelen,
	    "share: %s denied for guest uid=%u gid=%u: %s%s",
	    op_name(opcode), (unsigned)uid, (unsigned)gid, deny_cause(err),
	    tail);
	s->deny_folded = 0;
	s->deny_last = now_s;
	s->deny_seen = 1;
	return (1);
}

/* --- op handlers -------------------------------------------------------- */

/*
 * Each handler gets the server, the request header, the op body (bounded
 * to blen), and the reply.  It calls reply_ok/reply_error exactly once.
 */

static void
op_init(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_init_in	*in = body;
	struct fuse_init_out		 out;

	if (blen < sizeof(*in)) {
		reply_error(r, h->unique, EINVAL);
		return;
	}
	if (in->major < 7) {
		reply_error(r, h->unique, EPROTO);
		return;
	}
	s->minor = in->minor < FUSE_KERNEL_MINOR_VERSION ?
	    in->minor : FUSE_KERNEL_MINOR_VERSION;
	memset(&out, 0, sizeof(out));
	out.major = FUSE_KERNEL_VERSION;
	out.minor = s->minor;		/* the negotiated minimum, not ours */
	out.max_readahead = in->max_readahead;
	out.max_write = VFS_MAX_WRITE;
	out.time_gran = 1;
	out.max_background = 16;
	out.congestion_threshold = 12;
	s->init_done = 1;
	reply_ok(r, h->unique, &out, sizeof(out));
}

/*
 * The entry of fd (O_PATH, this takes it): interned, its nodeid and
 * attributes into out.  0, or -errno with nothing interned.
 */
static int
entry_of(struct vfs_server *s, int fd, struct fuse_entry_out *out)
{
	struct stat	st;
	uint64_t	nid;
	int		rc;

	if (fstatat(fd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) != 0) {
		rc = -errno;
		(void)close(fd);
		return (rc);
	}
	if ((nid = ino_intern(s, st.st_dev, st.st_ino, fd)) == 0)
		return (-errno);
	memset(out, 0, sizeof(*out));
	out->nodeid = nid;
	if ((rc = attr_from_fd(ino_at(s, nid)->fd, &out->attr)) != 0)
		ino_forget(s, nid, 1);
	return (rc);
}

/*
 * A request on a name under h->nodeid: its parent into *pp, and the
 * name after insize bytes of body, checked (name_ok).  NULL with the
 * error replied: ENOENT for no such parent, EINVAL for a bad name.
 */
static const char *
named_req(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, size_t insize, struct reply *r,
    struct vino **pp)
{
	const char	*name = (const char *)body + insize;

	if ((*pp = ino_at(s, h->nodeid)) == NULL) {
		reply_error(r, h->unique, ENOENT);
		return (NULL);
	}
	if (blen <= insize || !name_ok(name, blen - insize)) {
		reply_error(r, h->unique, EINVAL);
		return (NULL);
	}
	return (name);
}

/*
 * A request on an open handle, whose fh leads every such body (fuse.h):
 * the handle, after insize bytes of body.  NULL with the error replied:
 * EINVAL for a body too short, EBADF for no such handle.
 */
static struct vh *
handle_req(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, size_t insize, struct reply *r)
{
	struct vh	*hd;
	uint64_t	 fh;

	if (blen < insize) {
		reply_error(r, h->unique, EINVAL);
		return (NULL);
	}
	memcpy(&fh, body, sizeof(fh));
	if ((hd = fh_at(s, fh)) == NULL) {
		reply_error(r, h->unique, EBADF);
		return (NULL);
	}
	return (hd);
}

/* The attributes of fd replied. */
static void
reply_attr(const struct fuse_in_header *h, int fd, struct reply *r)
{
	struct fuse_attr_out	out;
	int			rc;

	memset(&out, 0, sizeof(out));
	if ((rc = attr_from_fd(fd, &out.attr)) != 0)
		reply_error(r, h->unique, -rc);
	else
		reply_ok(r, h->unique, &out, sizeof(out));
}

/*
 * The child name of p opened by path (O_PATH, and oflags) and its entry
 * replied, the node interned (entry_of).
 */
static void
reply_child(struct vfs_server *s, const struct fuse_in_header *h,
    struct vino *p, const char *name, uint64_t oflags, struct reply *r)
{
	struct fuse_entry_out	out;
	int			fd, rc;

	if ((fd = child_open(p->fd, name, O_PATH | oflags, 0)) < 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	if ((rc = entry_of(s, fd, &out)) != 0)
		reply_error(r, h->unique, -rc);
	else
		reply_ok(r, h->unique, &out, sizeof(out));
}

static void
op_lookup(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	struct vino	*p;
	const char	*name;

	if ((name = named_req(s, h, body, blen, 0, r, &p)) == NULL)
		return;
	reply_child(s, h, p, name, 0, r);
}

static void
op_forget(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_forget_in	*in = body;

	if (blen >= sizeof(*in))
		ino_forget(s, h->nodeid, in->nlookup);
	r->framed = 0;			/* FORGET has no reply */
}

static void
op_getattr(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	struct vino	*v = ino_at(s, h->nodeid);

	(void)body;
	(void)blen;
	if (v == NULL)
		reply_error(r, h->unique, ENOENT);
	else
		reply_attr(h, v->fd, r);
}

/*
 * READLINK is dead by design: LOOKUP uses RESOLVE_NO_SYMLINKS, so no
 * nodeid can ever name a symlink, and readlinkat on anything else is
 * EINVAL.  But the guest is untrusted and can send FUSE_READLINK on any
 * live nodeid, so this must NOT issue the syscall -- readlinkat is kept
 * out of the VMM's seccomp filter, and reaching it would be a SIGSYS
 * kill.  Answer EINVAL without touching the kernel.  A future mode that
 * permits symlinks would add the real readlinkat and the filter rule.
 */
static void
op_readlink(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	struct vino	*v = ino_at(s, h->nodeid);

	(void)body;
	(void)blen;
	if (v == NULL)
		reply_error(r, h->unique, ENOENT);
	else
		reply_error(r, h->unique, EINVAL);	/* never a symlink */
}

static void
op_mkdir(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_mkdir_in	*in = body;
	struct vino			*p;
	const char			*name;

	if ((name = named_req(s, h, body, blen, sizeof(*in), r, &p)) ==
	    NULL)
		return;
	/* 0777, not 07777: a guest may not request setuid/setgid/sticky on
	 * the share.  A subdir of the setgid share still inherits the group
	 * (and the setgid bit) from its parent -- the kernel adds that. */
	if (mkdirat(p->fd, name, (in->mode & 0777) & ~in->umask) != 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	reply_child(s, h, p, name, O_DIRECTORY, r);
}

static void
op_unlink_rmdir(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r, int is_rmdir)
{
	struct vino	*p;
	const char	*name;

	if ((name = named_req(s, h, body, blen, 0, r, &p)) == NULL)
		return;
	if (unlinkat(p->fd, name, is_rmdir ? AT_REMOVEDIR : 0) != 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	reply_error(r, h->unique, 0);	/* success, no body */
}

static void
op_rename(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r, int with_flags)
{
	struct vino	*p = ino_at(s, h->nodeid);
	struct vino	*np;
	const char	*oldn, *newn;
	uint64_t	 newdir;
	unsigned int	 flags = 0;
	size_t		 off, rest;

	if (p == NULL) {
		reply_error(r, h->unique, ENOENT);
		return;
	}
	if (with_flags) {
		const struct fuse_rename2_in	*in = body;

		if (blen <= sizeof(*in)) {
			reply_error(r, h->unique, EINVAL);
			return;
		}
		newdir = in->newdir;
		flags = in->flags;
		off = sizeof(*in);
	} else {
		const struct fuse_rename_in	*in = body;

		if (blen <= sizeof(*in)) {
			reply_error(r, h->unique, EINVAL);
			return;
		}
		newdir = in->newdir;
		off = sizeof(*in);
	}
	oldn = (const char *)body + off;
	rest = blen - off;
	{
		size_t	oldlen = strnlen(oldn, rest);

		if (oldlen == rest) {		/* not terminated */
			reply_error(r, h->unique, EINVAL);
			return;
		}
		newn = oldn + oldlen + 1;
		rest -= oldlen + 1;
	}
	if (!name_ok(oldn, strlen(oldn) + 1) || !name_ok(newn, rest)) {
		reply_error(r, h->unique, EINVAL);
		return;
	}
	np = ino_at(s, newdir);
	if (np == NULL) {
		reply_error(r, h->unique, ENOENT);
		return;
	}
	if (syscall(SYS_renameat2, p->fd, oldn, np->fd, newn, flags) != 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	reply_error(r, h->unique, 0);
}

static void
op_open(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r, int is_dir)
{
	const struct fuse_open_in	*in = body;
	struct vino			*v = ino_at(s, h->nodeid);
	struct fuse_open_out		 out;
	DIR				*dir = NULL;
	uint64_t			 fh;
	int				 fd, acc, e;

	if (v == NULL) {
		reply_error(r, h->unique, ENOENT);
		return;
	}
	if (blen < sizeof(*in)) {
		reply_error(r, h->unique, EINVAL);
		return;
	}
	/*
	 * Reopen the pinned inode for I/O.  Only the access mode and a safe
	 * set of flags are honoured; creation/mode bits are ignored here.
	 */
	if (is_dir) {
		fd = openat(v->fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd < 0) {
			reply_error(r, h->unique, errno);
			return;
		}
		dir = fdopendir(fd);
		if (dir == NULL) {
			reply_error(r, h->unique, errno);
			(void)close(fd);
			return;
		}
	} else {
		acc = in->flags & O_ACCMODE;
		fd = reg_reopen(v->fd, acc | (in->flags & (O_APPEND | O_TRUNC)));
		if (fd < 0) {
			reply_error(r, h->unique, -fd);
			return;
		}
	}
	fh = fh_alloc(s, fd, is_dir, dir);
	if (fh == 0) {
		e = errno;
		if (dir != NULL)
			(void)closedir(dir);
		else
			(void)close(fd);
		reply_error(r, h->unique, e);
		return;
	}
	memset(&out, 0, sizeof(out));
	out.fh = fh;
	reply_ok(r, h->unique, &out, sizeof(out));
}

static void
op_create(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_create_in	*in = body;
	struct vino			*p;
	struct { struct fuse_entry_out e; struct fuse_open_out o; } out;
	const char			*name;
	uint64_t			 fh;
	int				 fd, pathfd, rc;

	if ((name = named_req(s, h, body, blen, sizeof(*in), r, &p)) ==
	    NULL)
		return;
	memset(&out, 0, sizeof(out));
	/*
	 * Create the file exclusively, so a success means we made a fresh
	 * regular file.  If it already exists and the guest did not demand
	 * exclusivity, reopen it through the same S_ISREG gate as op_open
	 * (reg_reopen): CREATE must never reopen a device, fifo or socket
	 * node for i/o, and must never block opening a fifo.
	 */
	/*
	 * The guest's create mode carries the file-type bits (S_IFREG|0644),
	 * which openat2 refuses above 07777 with EINVAL.  Keep only the low
	 * nine permission bits: a guest-served data share has no use for
	 * setuid/setgid/sticky, and a setuid file the guest plants here would
	 * be a cross-session identity trap if any mount ever forgot nosuid.
	 */
	fd = child_open(p->fd, name, (in->flags & O_ACCMODE) | O_CREAT |
	    O_EXCL | (in->flags & (O_TRUNC | O_APPEND)),
	    (in->mode & 0777) & ~in->umask);
	if (fd >= 0) {
		pathfd = child_open(p->fd, name, O_PATH, 0);
		if (pathfd < 0) {
			reply_error(r, h->unique, errno);
			(void)close(fd);
			return;
		}
	} else if (errno == EEXIST && !(in->flags & O_EXCL)) {
		pathfd = child_open(p->fd, name, O_PATH, 0);
		if (pathfd < 0) {
			reply_error(r, h->unique, errno);
			return;
		}
		fd = reg_reopen(pathfd, (in->flags & O_ACCMODE) |
		    (in->flags & (O_TRUNC | O_APPEND)));
		if (fd < 0) {
			reply_error(r, h->unique, -fd);
			(void)close(pathfd);
			return;
		}
	} else {
		reply_error(r, h->unique, errno);
		return;
	}
	if ((rc = entry_of(s, pathfd, &out.e)) != 0) {
		reply_error(r, h->unique, -rc);
		(void)close(fd);
		return;
	}
	fh = fh_alloc(s, fd, 0, NULL);
	if (fh == 0) {
		int	e = errno;

		(void)close(fd);
		ino_forget(s, out.e.nodeid, 1);	/* roll back the intern */
		reply_error(r, h->unique, e);
		return;
	}
	out.o.fh = fh;
	reply_ok(r, h->unique, &out, sizeof(out));
}

static void
op_read(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_read_in	*in = body;
	struct vh			*hd;
	ssize_t				 n;
	uint32_t			 size;

	if ((hd = handle_req(s, h, body, blen, sizeof(*in), r)) == NULL)
		return;
	size = in->size;
	if (size > VFS_MAX_WRITE)
		size = VFS_MAX_WRITE;
	if (r->cap < sizeof(struct fuse_out_header) + size) {
		/* Bound the read to what the reply buffer can hold. */
		if (r->cap <= sizeof(struct fuse_out_header)) {
			reply_error(r, h->unique, EOVERFLOW);
			return;
		}
		size = (uint32_t)(r->cap - sizeof(struct fuse_out_header));
	}
	n = pread(hd->fd, r->buf + sizeof(struct fuse_out_header), size,
	    (off_t)in->offset);
	if (n < 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	{
		struct fuse_out_header	oh;		/* header framed by hand */

		memset(&oh, 0, sizeof(oh));
		oh.len = (uint32_t)(sizeof(oh) + (size_t)n);
		oh.error = 0;
		oh.unique = h->unique;
		memcpy(r->buf, &oh, sizeof(oh));
		r->len = sizeof(oh) + (size_t)n;
		r->err = 0;		/* a hand-framed success keeps the invariant */
		r->framed = 1;
	}
}

static void
op_write(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_write_in	*in = body;
	struct fuse_write_out		 out;
	struct vh			*hd;
	const uint8_t			*data;
	ssize_t				 n;

	if ((hd = handle_req(s, h, body, blen, sizeof(*in), r)) == NULL)
		return;
	if (blen - sizeof(*in) < in->size) {	/* body must carry the data */
		reply_error(r, h->unique, EINVAL);
		return;
	}
	data = (const uint8_t *)body + sizeof(*in);
	n = pwrite(hd->fd, data, in->size, (off_t)in->offset);
	if (n < 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	memset(&out, 0, sizeof(out));
	out.size = (uint32_t)n;
	reply_ok(r, h->unique, &out, sizeof(out));
}

static void
op_release(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_release_in	*in = body;

	if (blen < sizeof(*in)) {
		reply_error(r, h->unique, EINVAL);
		return;
	}
	fh_free(s, in->fh);
	reply_error(r, h->unique, 0);
}

static void
op_fsync(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_fsync_in	*in = body;
	struct vh			*hd;
	int				 rc;

	if ((hd = handle_req(s, h, body, blen, sizeof(*in), r)) == NULL)
		return;
	rc = (in->fsync_flags & 1) ? fdatasync(hd->fd) : fsync(hd->fd);
	reply_error(r, h->unique, rc != 0 ? errno : 0);
}

static void
op_flush(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_flush_in	*in = body;

	if (handle_req(s, h, body, blen, sizeof(*in), r) != NULL)
		reply_error(r, h->unique, 0);
}

static void
op_readdir(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_read_in	*in = body;
	struct vh			*hd;
	struct dirent			*de;
	uint8_t				*p;
	size_t				 room, used = 0, size;

	if ((hd = handle_req(s, h, body, blen, sizeof(*in), r)) == NULL)
		return;
	if (hd->dir == NULL) {
		reply_error(r, h->unique, EBADF);
		return;
	}
	size = in->size;
	if (size > VFS_MAX_WRITE)
		size = VFS_MAX_WRITE;
	if (r->cap < sizeof(struct fuse_out_header)) {
		reply_error(r, h->unique, EOVERFLOW);
		return;
	}
	room = r->cap - sizeof(struct fuse_out_header);
	if (room > size)
		room = size;
	p = r->buf + sizeof(struct fuse_out_header);

	if (in->offset == 0)
		rewinddir(hd->dir);
	for (;;) {
		struct fuse_dirent	dh;
		size_t			nl, rec;
		long			off;

		errno = 0;
		off = telldir(hd->dir);		/* cursor before this entry */
		de = readdir(hd->dir);
		if (de == NULL)
			break;
		nl = strlen(de->d_name);
		rec = FUSE_DIRENT_ALIGN(sizeof(dh) + nl);
		if (used + rec > room) {
			/* No room; undo the read so the next call resends it. */
			seekdir(hd->dir, off);
			break;
		}
		memset(&dh, 0, sizeof(dh));
		dh.ino = de->d_ino;
		dh.off = (uint64_t)telldir(hd->dir);
		dh.namelen = (uint32_t)nl;
		dh.type = de->d_type;
		memcpy(p + used, &dh, sizeof(dh));
		memcpy(p + used + sizeof(dh), de->d_name, nl);
		if (rec > sizeof(dh) + nl)
			memset(p + used + sizeof(dh) + nl, 0,
			    rec - (sizeof(dh) + nl));
		used += rec;
	}
	{
		struct fuse_out_header	oh;		/* header framed by hand */

		memset(&oh, 0, sizeof(oh));
		oh.len = (uint32_t)(sizeof(oh) + used);
		oh.error = 0;
		oh.unique = h->unique;
		memcpy(r->buf, &oh, sizeof(oh));
		r->len = sizeof(oh) + used;
		r->err = 0;		/* a hand-framed success keeps the invariant */
		r->framed = 1;
	}
}

static void
op_setattr(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	const struct fuse_setattr_in	*in = body;
	struct vino			*v = ino_at(s, h->nodeid);
	int				 wfd = -1;

	if (v == NULL) {
		reply_error(r, h->unique, ENOENT);
		return;
	}
	if (blen < sizeof(*in)) {
		reply_error(r, h->unique, EINVAL);
		return;
	}
	/*
	 * A guest chgrps a share file to a group its session holds, as a
	 * container's owner may: the share's or its own gid, the VMM's egid
	 * -- so an owner may take its file out of the share group.  The VMM
	 * holds kvm besides, which the kernel would let it chgrp to and
	 * which no session holds: refuse any FATTR_GID but those two, and
	 * do it here -- before the reopen and the chmod below -- so a
	 * refused SETATTR mutates nothing.  EPERM is the kernel's own chgrp
	 * refusal, indistinguishable to the guest, and it is guest
	 * overreach rather than an operator-fixable state, so it is kept
	 * out of the operator log (deny_class).  Untold (share_gid 0, only
	 * a test -- the transport never binds a share to gid 0), the
	 * kernel's bound is the only one.  FATTR_UID is left to the kernel:
	 * non-root without CAP_CHOWN a uid change to another owner is
	 * EPERM, so a guest can neither give a file away nor steal one --
	 * an invariant the VMM's privilege drop holds, not this file.
	 */
	if ((in->valid & FATTR_GID) && s->share_gid != 0 &&
	    in->gid != s->share_gid && in->gid != s->own_gid) {
		reply_error(r, h->unique, EPERM);
		return;
	}
	/*
	 * A real (non-O_PATH) fd is needed to change size or times; O_PATH
	 * cannot ftruncate or futimens.  reg_reopen refuses anything but a
	 * regular file, so a device node can never be reopened for I/O here.
	 * ftruncate needs a writable fd; futimens does not (the owner may
	 * set times on a read-only file), so open O_RDONLY unless a size
	 * change is asked, or a times-only change on an owned unwritable
	 * file would fail EACCES that the kernel would not raise.
	 */
	if (in->valid & (FATTR_SIZE | FATTR_ATIME | FATTR_MTIME)) {
		int	rf = (in->valid & FATTR_SIZE) ? O_RDWR : O_RDONLY;

		wfd = reg_reopen(v->fd, rf);
		if (wfd < 0) {
			reply_error(r, h->unique, -wfd);
			return;
		}
	}
	/*
	 * chmod goes through the O_PATH fd with AT_EMPTY_PATH.  This needs
	 * Linux with /proc (the glibc emulation) or fchmodat2(2); the VMM
	 * always has both.  It changes metadata only, so a non-regular node
	 * is harmless here.  0777, not 07777: the guest may not set the
	 * setuid/setgid/sticky bits on a share file, on create or after.
	 */
	if ((in->valid & FATTR_MODE) &&
	    fchmodat(v->fd, "", in->mode & 0777, AT_EMPTY_PATH) != 0) {
		reply_error(r, h->unique, errno);
		if (wfd >= 0)
			(void)close(wfd);
		return;
	}
	/*
	 * A gid change has been bounded to share_gid above; a uid change is
	 * left to the kernel (EPERM without CAP_CHOWN).  The gid the guest may
	 * ask for is therefore only share_gid, which the VMM holds, so this
	 * fchownat succeeds.
	 */
	if ((in->valid & (FATTR_UID | FATTR_GID)) &&
	    fchownat(v->fd, "",
	    (in->valid & FATTR_UID) ? (uid_t)in->uid : (uid_t)-1,
	    (in->valid & FATTR_GID) ? (gid_t)in->gid : (gid_t)-1,
	    AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) != 0) {
		reply_error(r, h->unique, errno);
		if (wfd >= 0)
			(void)close(wfd);
		return;
	}
	if ((in->valid & FATTR_SIZE) && ftruncate(wfd, (off_t)in->size) != 0) {
		reply_error(r, h->unique, errno);
		(void)close(wfd);
		return;
	}
	if (in->valid & (FATTR_ATIME | FATTR_MTIME)) {
		struct timespec	ts[2];

		ts[0].tv_sec = 0;
		ts[0].tv_nsec = UTIME_OMIT;	/* atime: leave alone */
		ts[1].tv_sec = 0;
		ts[1].tv_nsec = UTIME_OMIT;	/* mtime: leave alone */
		if (in->valid & FATTR_ATIME) {
			if (in->valid & FATTR_ATIME_NOW)
				ts[0].tv_nsec = UTIME_NOW;
			else {
				ts[0].tv_sec = (time_t)in->atime;
				ts[0].tv_nsec = (long)in->atimensec;
			}
		}
		if (in->valid & FATTR_MTIME) {
			if (in->valid & FATTR_MTIME_NOW)
				ts[1].tv_nsec = UTIME_NOW;
			else {
				ts[1].tv_sec = (time_t)in->mtime;
				ts[1].tv_nsec = (long)in->mtimensec;
			}
		}
		if (futimens(wfd, ts) != 0) {
			reply_error(r, h->unique, errno);
			(void)close(wfd);
			return;
		}
	}
	if (wfd >= 0)
		(void)close(wfd);
	reply_attr(h, v->fd, r);
}

static void
op_statfs(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	struct vino		*v = ino_at(s, h->nodeid);
	struct fuse_statfs_out	 out;
	struct statfs		 sf;

	(void)body;
	(void)blen;
	if (v == NULL)
		v = ino_at(s, 1);
	if (v == NULL || fstatfs(v->fd, &sf) != 0) {
		reply_error(r, h->unique, errno);
		return;
	}
	memset(&out, 0, sizeof(out));
	out.st.blocks = sf.f_blocks;
	out.st.bfree = sf.f_bfree;
	out.st.bavail = sf.f_bavail;
	out.st.files = sf.f_files;
	out.st.ffree = sf.f_ffree;
	out.st.bsize = (uint32_t)sf.f_bsize;
	out.st.namelen = (uint32_t)sf.f_namelen;
	out.st.frsize = (uint32_t)sf.f_frsize;
	reply_ok(r, h->unique, &out, sizeof(out));
}

static void
op_lock(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r, int getlk, int wait)
{
	const struct fuse_lk_in	*in = body;
	struct fuse_lk_out	 out;
	struct vh		*hd;
	struct flock		 fl;
	int			 rc;

	if ((hd = handle_req(s, h, body, blen, sizeof(*in), r)) == NULL)
		return;
	/* flock(2)-style whole-file locks. */
	if (in->lk_flags & FUSE_LK_FLOCK) {
		int	op;

		if (getlk) {			/* FUSE never sends GETLK+FLOCK */
			reply_error(r, h->unique, EINVAL);
			return;
		}
		switch (in->lk.type) {
		case F_RDLCK:	op = LOCK_SH; break;
		case F_WRLCK:	op = LOCK_EX; break;
		default:	op = LOCK_UN; break;
		}
		if (!wait)
			op |= LOCK_NB;
		rc = flock(hd->fd, op);
		reply_error(r, h->unique, rc != 0 ? errno : 0);
		return;
	}
	/* POSIX byte-range locks, as owner-agnostic OFD locks. */
	memset(&fl, 0, sizeof(fl));
	fl.l_type = (short)in->lk.type;
	fl.l_whence = SEEK_SET;
	fl.l_start = (off_t)in->lk.start;
	fl.l_len = (in->lk.end == (uint64_t)VFS_OFFSET_MAX) ? 0 :
	    (off_t)(in->lk.end - in->lk.start + 1);
	if (getlk) {
		if (fcntl(hd->fd, F_OFD_GETLK, &fl) != 0) {
			reply_error(r, h->unique, errno);
			return;
		}
		memset(&out, 0, sizeof(out));
		out.lk.type = (uint32_t)fl.l_type;
		if (fl.l_type != F_UNLCK) {
			out.lk.start = (uint64_t)fl.l_start;
			out.lk.end = fl.l_len == 0 ? (uint64_t)VFS_OFFSET_MAX :
			    (uint64_t)(fl.l_start + fl.l_len - 1);
			out.lk.pid = (uint32_t)fl.l_pid;
		}
		reply_ok(r, h->unique, &out, sizeof(out));
		return;
	}
	rc = fcntl(hd->fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, &fl);
	reply_error(r, h->unique, rc != 0 ? errno : 0);
}

/*
 * DESTROY ends the session: release every handle and every inode but
 * the root.  A guest that unmounts and remounts the share in one VMM
 * INITs fresh and must not inherit the prior session's nodeids, which
 * would otherwise leak toward the cap.  The root (nodeid 1) stays, so a
 * following INIT has its anchor.
 */
static void
op_destroy(struct vfs_server *s, const struct fuse_in_header *h,
    const void *body, size_t blen, struct reply *r)
{
	size_t	i;

	(void)body;
	(void)blen;
	for (i = 0; i < s->nfh; i++)
		if (s->fh[i].fd >= 0)
			fh_free(s, (uint64_t)i + 1);
	for (i = 1; i < s->nino; i++)		/* slot 0 is the root, kept */
		if (s->ino[i].fd >= 0) {
			(void)close(s->ino[i].fd);
			s->ino[i].fd = -1;
			s->ino[i].nlookup = 0;
		}
	reply_ok(r, h->unique, NULL, 0);
}

/* --- dispatch ----------------------------------------------------------- */

int
vfs_msg_whole(const void *buf, size_t have, size_t hdr, size_t cap,
    uint32_t *len)
{
	if (have < hdr)
		return (0);
	memcpy(len, buf, sizeof(*len));
	if (*len < hdr || *len > cap)
		return (-1);
	return (have >= *len);
}

int
vfs_serve(struct vfs_server *s, const void *in, size_t inlen,
    void *out, size_t outcap, size_t *outlen)
{
	const struct fuse_in_header	*h;
	const void			*body;
	size_t				 blen;
	struct reply			 r;

	if (inlen < sizeof(*h))
		return (-1);			/* no header, cannot reply */
	h = in;
	if (h->len < sizeof(*h) || h->len > inlen)
		return (-1);			/* length lies */
	body = (const uint8_t *)in + sizeof(*h);
	blen = h->len - sizeof(*h);

	r.buf = out;
	r.cap = outcap;
	r.len = 0;
	r.err = 0;
	r.framed = 0;

	/* INIT must come first; before it, only INIT is honoured. */
	if (!s->init_done && h->opcode != FUSE_INIT) {
		reply_error(&r, h->unique, EPROTO);
		goto done;
	}

	switch (h->opcode) {
	case FUSE_INIT:		op_init(s, h, body, blen, &r); break;
	case FUSE_LOOKUP:	op_lookup(s, h, body, blen, &r); break;
	case FUSE_FORGET:	op_forget(s, h, body, blen, &r); break;
	case FUSE_GETATTR:	op_getattr(s, h, body, blen, &r); break;
	case FUSE_SETATTR:	op_setattr(s, h, body, blen, &r); break;
	case FUSE_READLINK:	op_readlink(s, h, body, blen, &r); break;
	case FUSE_MKDIR:	op_mkdir(s, h, body, blen, &r); break;
	case FUSE_UNLINK:	op_unlink_rmdir(s, h, body, blen, &r, 0); break;
	case FUSE_RMDIR:	op_unlink_rmdir(s, h, body, blen, &r, 1); break;
	case FUSE_RENAME:	op_rename(s, h, body, blen, &r, 0); break;
	case FUSE_RENAME2:	op_rename(s, h, body, blen, &r, 1); break;
	case FUSE_OPEN:		op_open(s, h, body, blen, &r, 0); break;
	case FUSE_OPENDIR:	op_open(s, h, body, blen, &r, 1); break;
	case FUSE_CREATE:	op_create(s, h, body, blen, &r); break;
	case FUSE_READ:		op_read(s, h, body, blen, &r); break;
	case FUSE_WRITE:	op_write(s, h, body, blen, &r); break;
	case FUSE_RELEASE:	op_release(s, h, body, blen, &r); break;
	case FUSE_RELEASEDIR:	op_release(s, h, body, blen, &r); break;
	case FUSE_READDIR:	op_readdir(s, h, body, blen, &r); break;
	case FUSE_FSYNC:	op_fsync(s, h, body, blen, &r); break;
	case FUSE_FSYNCDIR:	op_fsync(s, h, body, blen, &r); break;
	case FUSE_FLUSH:	op_flush(s, h, body, blen, &r); break;
	case FUSE_STATFS:	op_statfs(s, h, body, blen, &r); break;
	case FUSE_GETLK:	op_lock(s, h, body, blen, &r, 1, 0); break;
	case FUSE_SETLK:	op_lock(s, h, body, blen, &r, 0, 0); break;
	case FUSE_SETLKW:	op_lock(s, h, body, blen, &r, 0, 1); break;
	case FUSE_DESTROY:	op_destroy(s, h, body, blen, &r); break;
	default:		reply_error(&r, h->unique, ENOSYS); break;
	}

done:
	if (!r.framed)
		return (-1);
	/*
	 * A framed reply that carries an operator-actionable errno gets one
	 * rate-limited line on the VMM's stderr, where every other VMM
	 * diagnostic already goes, so "the guest cannot write /share" has a
	 * cause the operator can see and fix.
	 */
	if (r.err != 0) {
		char		line[VFS_DENY_LINE_MAX];
		struct timespec	ts;
		double		now = 0.0;

		if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
			now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
		if (vfs_deny_note(s, h->opcode, h->uid, h->gid, r.err, now,
		    line, sizeof(line)))
			warnx("%s", line);
	}
	*outlen = r.len;
	return (0);
}
