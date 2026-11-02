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
 * The FUSE server driven directly: craft the exact request bytes the
 * guest would send and check the reply.  No KVM, no virtqueue, no
 * mount -- this is the untrusted-input parser under a microscope, so
 * every op and every refusal (.., absolute, a symlink out, an
 * over-long name, a lying length, an unknown opcode) is a case that
 * fails if its guard is removed.
 */

#define _GNU_SOURCE

#include "vmm/fuse_srv.h"
#include "tally.h"

#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/fuse.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE	(1 << 0)
#endif


/* Count the process's open fds, to catch a leak across a batch of ops. */
static int
count_open_fds(void)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	d = opendir("/proc/self/fd");
	if (d == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	(void)closedir(d);
	return (n);
}

static uint8_t	reqbuf[2 * 1024 * 1024];
static uint8_t	repbuf[2 * 1024 * 1024];
static uint64_t	uniq_ctr = 1;

/* Build a request; returns its length. */
static size_t
mkreq(uint32_t op, uint64_t nodeid, const void *body, size_t blen)
{
	struct fuse_in_header	h;

	memset(&h, 0, sizeof(h));
	h.len = (uint32_t)(sizeof(h) + blen);
	h.opcode = op;
	h.unique = uniq_ctr++;
	h.nodeid = nodeid;
	h.uid = getuid();
	h.gid = getgid();
	memcpy(reqbuf, &h, sizeof(h));
	if (blen > 0)
		memcpy(reqbuf + sizeof(h), body, blen);
	return (sizeof(h) + blen);
}

/*
 * Serve reqbuf; on a framed reply set body and blen and return the
 * FUSE error (0 = success).  Returns -9999 when the reply is unframed.
 */
static int
serve(struct vfs_server *s, size_t rlen, void **body, size_t *blen)
{
	struct fuse_out_header	*oh;
	size_t			 olen = 0;

	if (vfs_serve(s, reqbuf, rlen, repbuf, sizeof(repbuf), &olen) != 0)
		return (-9999);
	oh = (void *)repbuf;
	if (body != NULL)
		*body = repbuf + sizeof(*oh);
	if (blen != NULL)
		*blen = olen - sizeof(*oh);
	return (oh->error);
}

/* Convenience: LOOKUP name under parent, return the error and nodeid. */
static int
do_lookup(struct vfs_server *s, uint64_t parent, const char *name,
    uint64_t *nid)
{
	struct fuse_entry_out	*e;
	void			*b;
	size_t			 rl, bl;
	int			 err;

	rl = mkreq(FUSE_LOOKUP, parent, name, strlen(name) + 1);
	err = serve(s, rl, &b, &bl);
	if (err == 0 && nid != NULL) {
		e = b;
		*nid = e->nodeid;
	}
	return (err);
}

/*
 * The stack a handler's frame will take, filled with ones: a reply field
 * the handler leaves unset then carries them, not a zero left by chance.
 */
static void __attribute__((noinline))
stack_dirty(void)
{
	volatile unsigned char	b[64 * 1024];
	size_t			i;

	for (i = 0; i < sizeof(b); i++)
		b[i] = 0xff;
}

/* Create a regular file under the root and release its handle, leaving it. */
static void
mk_reg(struct vfs_server *s, const char *name)
{
	unsigned char		body[sizeof(struct fuse_create_in) + 64];
	struct fuse_create_in	*ci = (void *)body;
	struct fuse_entry_out	*eo;
	struct fuse_release_in	 rr;
	void			*b;
	size_t			 nl = strlen(name) + 1;

	if (nl > 64) {
		tally_check(0, "mk_reg: name too long (test bug)");
		return;
	}
	memset(ci, 0, sizeof(*ci));
	ci->flags = O_RDWR;
	ci->mode = 0644;
	memcpy(body + sizeof(*ci), name, nl);
	if (serve(s, mkreq(FUSE_CREATE, 1, body, sizeof(*ci) + nl), &b,
	    NULL) != 0) {
		tally_check(0, "mk_reg: CREATE failed (test setup)");
		return;
	}
	eo = b;
	memset(&rr, 0, sizeof(rr));
	rr.fh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;
	(void)serve(s, mkreq(FUSE_RELEASE, eo->nodeid, &rr, sizeof(rr)), NULL,
	    NULL);
}

int
main(void)
{
	struct vfs_server	*s;
	struct fuse_init_in	 ii;
	struct fuse_init_out	*io;
	struct fuse_attr_out	*ao;
	struct fuse_entry_out	*eo;
	struct fuse_open_out	*oo;
	struct fuse_create_in	*ci;
	struct fuse_mkdir_in	*mi;
	struct fuse_open_in	 oi;
	struct fuse_read_in	 ri;
	struct fuse_write_in	*wi;
	struct fuse_release_in	 rli;
	void			*b;
	size_t			 rl, bl;
	char			 tmpl[] = "/tmp/vfsfuse.XXXXXX";
	char			 buf[512], out[512], outside[256];
	char			*root;
	uint64_t		 sub = 0, f = 0, fh = 0, dh = 0;
	int			 rootfd, err, extfd;

	tally_plan(122);
	printf("--- test_vfs_fuse ---\n");

	root = mkdtemp(tmpl);
	if (root == NULL) {
		printf("mkdtemp failed\n");
		return (1);
	}
	rootfd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (rootfd < 0) {
		printf("open root failed\n");
		return (1);
	}
	s = vfs_server_new(rootfd);
	tally_check(s != NULL, "server created on the root dir");
	if (s == NULL)
		return (1);

	/* Before INIT, a real op is refused. */
	rl = mkreq(FUSE_GETATTR, 1, NULL, 0);
	tally_check(serve(s, rl, NULL, NULL) == -EPROTO,
	    "an op before INIT is refused EPROTO");

	/* INIT negotiates. */
	memset(&ii, 0, sizeof(ii));
	ii.major = 7;
	ii.minor = FUSE_KERNEL_MINOR_VERSION;
	ii.max_readahead = 131072;
	rl = mkreq(FUSE_INIT, 0, &ii, sizeof(ii));
	err = serve(s, rl, &b, &bl);
	io = b;
	tally_check(err == 0 && bl >= sizeof(*io) &&
	    io->major == FUSE_KERNEL_VERSION,
	    "INIT returns our major version");

	/* GETATTR of the root is a directory. */
	rl = mkreq(FUSE_GETATTR, 1, NULL, 0);
	err = serve(s, rl, &b, &bl);
	ao = b;
	tally_check(err == 0 && S_ISDIR(ao->attr.mode),
	    "GETATTR root: it is a directory");

	/* LOOKUP of a missing name is ENOENT. */
	tally_check(do_lookup(s, 1, "nope", NULL) == -ENOENT,
	    "LOOKUP of a missing name is ENOENT");

	/*
	 * READLINK on a live nodeid is EINVAL and issues no syscall: no
	 * nodeid can be a symlink (RESOLVE_NO_SYMLINKS), and readlinkat is
	 * kept out of the VMM's seccomp filter, so a hostile guest sending
	 * FUSE_READLINK must be answered, not let reach the kernel.
	 */
	rl = mkreq(FUSE_READLINK, 1, NULL, 0);
	tally_check(serve(s, rl, NULL, NULL) == -EINVAL,
	    "READLINK on the root is EINVAL, never a syscall");
	rl = mkreq(FUSE_READLINK, 999, NULL, 0);
	tally_check(serve(s, rl, NULL, NULL) == -ENOENT,
	    "READLINK on a bad nodeid is ENOENT");

	/* --- the refusals: a name must be one safe component --- */
	tally_check(do_lookup(s, 1, "..", NULL) == -EINVAL,
	    "LOOKUP of .. is refused");
	tally_check(do_lookup(s, 1, "a/b", NULL) == -EINVAL,
	    "LOOKUP of a path with / is refused");
	tally_check(do_lookup(s, 1, "", NULL) == -EINVAL,
	    "LOOKUP of an empty name is refused");
	tally_check(do_lookup(s, 1, ".", NULL) == -EINVAL,
	    "LOOKUP of . is refused");

	/* An unknown opcode is ENOSYS, never guessed. */
	rl = mkreq(4242, 1, NULL, 0);
	tally_check(serve(s, rl, NULL, NULL) == -ENOSYS,
	    "an unknown opcode is ENOSYS");

	/* A header whose len lies (larger than delivered) is unframed. */
	rl = mkreq(FUSE_GETATTR, 1, NULL, 0);
	((struct fuse_in_header *)reqbuf)->len = 4096;	/* > rl */
	tally_check(serve(s, rl, NULL, NULL) == -9999,
	    "a lying header length is dropped, not served");

	/* MKDIR a subdirectory. */
	mi = (void *)buf;
	memset(mi, 0, sizeof(*mi));
	mi->mode = 0755;
	memcpy(buf + sizeof(*mi), "sub", 4);
	rl = mkreq(FUSE_MKDIR, 1, buf, sizeof(*mi) + 4);
	err = serve(s, rl, &b, &bl);
	eo = b;
	sub = (err == 0) ? eo->nodeid : 0;
	tally_check(err == 0 && sub != 0 && S_ISDIR(eo->attr.mode),
	    "MKDIR creates a directory and returns its nodeid");

	/* CREATE a file, write to it, read it back. */
	ci = (void *)buf;
	memset(ci, 0, sizeof(*ci));
	ci->flags = O_RDWR;
	ci->mode = 0644;
	memcpy(buf + sizeof(*ci), "file", 5);
	rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*ci) + 5);
	stack_dirty();
	err = serve(s, rl, &b, &bl);
	eo = b;
	oo = (void *)((uint8_t *)b + sizeof(*eo));
	f = (err == 0) ? eo->nodeid : 0;
	fh = (err == 0) ? oo->fh : 0;
	tally_check(err == 0 && f != 0 && fh != 0,
	    "CREATE makes a file and returns a nodeid and handle");
	/*
	 * FOPEN_STREAM among them would have the guest write every byte at
	 * offset 0, each write over the last.
	 */
	tally_check(err == 0 && oo->open_flags == 0,
	    "CREATE's open flags are none, whatever its stack held");

	/*
	 * A real guest's kernel sends the whole st_mode.  Two things must be
	 * stripped: the file-type bits (S_IFREG), or openat2 EINVALs every
	 * create; and the setuid/setgid/sticky bits, which a data share must
	 * never carry -- a guest-planted setuid file would be a cross-session
	 * trap.  Send S_IFREG | S_ISUID | 0644 and require a plain 0644 file:
	 * err==0 pins the type-bit strip (else EINVAL), &07000==0 pins the
	 * special-bit strip (else the setuid survives to 0777 vs 07777).
	 */
	ci = (void *)buf;
	memset(ci, 0, sizeof(*ci));
	ci->flags = O_WRONLY | O_CREAT | O_TRUNC;
	ci->mode = 0104644;			/* S_IFREG | S_ISUID | 0644 */
	memcpy(buf + sizeof(*ci), "typed", 6);
	rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*ci) + 6);
	err = serve(s, rl, &b, &bl);
	eo = b;
	oo = (void *)((uint8_t *)b + sizeof(*eo));
	tally_check(err == 0 && eo->nodeid != 0 &&
	    (eo->attr.mode & 07000) == 0 &&
	    (eo->attr.mode & 0777) == 0644,
	    "CREATE strips the type and setuid/setgid/sticky bits from the mode");
	/* Release its handle so the handle-cap test below counts from clean. */
	if (err == 0) {
		struct fuse_release_in	rli2;

		memset(&rli2, 0, sizeof(rli2));
		rli2.fh = oo->fh;
		rl = mkreq(FUSE_RELEASE, eo->nodeid, &rli2, sizeof(rli2));
		(void)serve(s, rl, NULL, NULL);
	}

	/*
	 * MKDIR: mkdirat ignores the type bits on its own, so those cannot be
	 * what this pins -- the high mode bits can.  Send the sticky bit, not
	 * setgid: the kernel drops S_ISGID from a mkdir mode when the parent
	 * is not itself setgid (so a setgid input would read back clean here
	 * whether or not the server masked it), but it honours S_ISVTX, so a
	 * 07777 mask would leave it set.  Require a plain 0755 dir: &07000==0
	 * fails if the mask is 07777.  The server strips all three high bits;
	 * sticky is simply the one this filesystem lets the test observe.
	 */
	mi = (void *)buf;
	memset(mi, 0, sizeof(*mi));
	mi->mode = 0041755;			/* S_IFDIR | S_ISVTX | 0755 */
	memcpy(buf + sizeof(*mi), "typedir", 8);
	rl = mkreq(FUSE_MKDIR, 1, buf, sizeof(*mi) + 8);
	err = serve(s, rl, &b, &bl);
	eo = b;
	tally_check(err == 0 && eo->nodeid != 0 && S_ISDIR(eo->attr.mode) &&
	    (eo->attr.mode & 07000) == 0 && (eo->attr.mode & 0777) == 0755,
	    "MKDIR strips the setuid/setgid/sticky bits from the mode");

	wi = (void *)buf;
	memset(wi, 0, sizeof(*wi));
	wi->fh = fh;
	wi->offset = 0;
	wi->size = 5;
	memcpy(buf + sizeof(*wi), "hello", 5);
	rl = mkreq(FUSE_WRITE, f, buf, sizeof(*wi) + 5);
	err = serve(s, rl, &b, &bl);
	tally_check(err == 0 && ((struct fuse_write_out *)b)->size == 5,
	    "WRITE reports the bytes written");

	/* A WRITE whose size exceeds the body is refused. */
	wi = (void *)buf;
	memset(wi, 0, sizeof(*wi));
	wi->fh = fh;
	wi->size = 999;			/* but only 5 bytes follow */
	memcpy(buf + sizeof(*wi), "hello", 5);
	rl = mkreq(FUSE_WRITE, f, buf, sizeof(*wi) + 5);
	tally_check(serve(s, rl, NULL, NULL) == -EINVAL,
	    "a WRITE claiming more than it carries is refused");

	memset(&ri, 0, sizeof(ri));
	ri.fh = fh;
	ri.offset = 0;
	ri.size = 5;
	rl = mkreq(FUSE_READ, f, &ri, sizeof(ri));
	err = serve(s, rl, &b, &bl);
	tally_check(err == 0 && bl == 5 && memcmp(b, "hello", 5) == 0,
	    "READ returns what WRITE stored");

	memset(&rli, 0, sizeof(rli));
	rli.fh = fh;
	rl = mkreq(FUSE_RELEASE, f, &rli, sizeof(rli));
	tally_check(serve(s, rl, NULL, NULL) == 0, "RELEASE closes the handle");

	/* A stale handle is EBADF. */
	memset(&ri, 0, sizeof(ri));
	ri.fh = fh;			/* just released */
	ri.size = 5;
	rl = mkreq(FUSE_READ, f, &ri, sizeof(ri));
	tally_check(serve(s, rl, NULL, NULL) == -EBADF,
	    "a released handle is EBADF");

	/* GETATTR the file: size is 5. */
	rl = mkreq(FUSE_GETATTR, f, NULL, 0);
	err = serve(s, rl, &b, &bl);
	ao = b;
	tally_check(err == 0 && ao->attr.size == 5, "GETATTR file: size is 5");

	/* OPENDIR + READDIR of the root shows sub and file. */
	memset(&oi, 0, sizeof(oi));
	rl = mkreq(FUSE_OPENDIR, 1, &oi, sizeof(oi));
	err = serve(s, rl, &b, &bl);
	dh = (err == 0) ? ((struct fuse_open_out *)b)->fh : 0;
	tally_check(err == 0 && dh != 0, "OPENDIR root returns a handle");

	memset(&ri, 0, sizeof(ri));
	ri.fh = dh;
	ri.size = 4096;
	rl = mkreq(FUSE_READDIR, 1, &ri, sizeof(ri));
	err = serve(s, rl, &b, &bl);
	{
		size_t	off = 0;
		int	saw_sub = 0, saw_file = 0;

		while (off + sizeof(struct fuse_dirent) <= bl) {
			struct fuse_dirent	*de =
			    (void *)((uint8_t *)b + off);
			char			nm[256];

			if (de->namelen >= sizeof(nm))
				break;
			memcpy(nm, (uint8_t *)de + sizeof(*de), de->namelen);
			nm[de->namelen] = '\0';
			if (strcmp(nm, "sub") == 0)
				saw_sub = 1;
			if (strcmp(nm, "file") == 0)
				saw_file = 1;
			off += FUSE_DIRENT_ALIGN(sizeof(*de) + de->namelen);
		}
		tally_check(err == 0 && saw_sub && saw_file,
		    "READDIR lists both entries");
	}
	memset(&rli, 0, sizeof(rli));
	rli.fh = dh;
	rl = mkreq(FUSE_RELEASEDIR, 1, &rli, sizeof(rli));
	(void)serve(s, rl, NULL, NULL);

	/* RENAME file -> file2, then it is gone under the old name. */
	{
		struct fuse_rename2_in	*r2 = (void *)buf;
		size_t			 o;

		memset(r2, 0, sizeof(*r2));
		r2->newdir = 1;
		o = sizeof(*r2);
		memcpy(buf + o, "file", 5);
		o += 5;
		memcpy(buf + o, "file2", 6);
		o += 6;
		rl = mkreq(FUSE_RENAME2, 1, buf, o);
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "RENAME2 renames a file");
	}
	tally_check(do_lookup(s, 1, "file", NULL) == -ENOENT,
	    "the old name is gone after RENAME2");
	tally_check(do_lookup(s, 1, "file2", NULL) == 0,
	    "the new name is present after RENAME2");

	/* UNLINK the file, RMDIR the dir. */
	rl = mkreq(FUSE_UNLINK, 1, "file2", 6);
	tally_check(serve(s, rl, NULL, NULL) == 0, "UNLINK removes the file");
	rl = mkreq(FUSE_RMDIR, 1, "sub", 4);
	tally_check(serve(s, rl, NULL, NULL) == 0,
	    "RMDIR removes the directory");

	/* --- confinement: a symlink out of the root is refused --- */
	(void)snprintf(outside, sizeof(outside), "%s/../vfs-outside-XXXXXX",
	    root);
	/* A real file outside the root. */
	(void)snprintf(out, sizeof(out), "/tmp/vfs-outside-target");
	extfd = open(out, O_CREAT | O_RDWR, 0600);
	if (extfd >= 0)
		(void)close(extfd);
	/* A symlink INSIDE the root pointing at it. */
	if (symlinkat(out, rootfd, "escape") == 0) {
		tally_check(do_lookup(s, 1, "escape", NULL) != 0,
		    "LOOKUP through a symlink out of the root is refused");
	} else
		printf("  (could not create escape symlink; not tested)\n");
	(void)unlink(out);

	/* STATFS answers. */
	rl = mkreq(FUSE_STATFS, 1, NULL, 0);
	tally_check(serve(s, rl, &b, &bl) == 0 &&
	    bl >= sizeof(struct fuse_statfs_out),
	    "STATFS returns filesystem stats");

	/* --- SETATTR, FSYNC, locks on a fresh file --- */
	{
		struct fuse_create_in	*c2 = (void *)buf;
		struct fuse_setattr_in	*sa;
		struct fuse_fsync_in	*fs;
		struct fuse_lk_in	*lk;
		uint64_t		 sf = 0, sfh = 0;

		memset(c2, 0, sizeof(*c2));
		c2->flags = O_RDWR;
		c2->mode = 0644;
		memcpy(buf + sizeof(*c2), "sf", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c2) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		oo = (void *)((uint8_t *)b + sizeof(*eo));
		sf = eo->nodeid;
		sfh = oo->fh;

		wi = (void *)buf;
		memset(wi, 0, sizeof(*wi));
		wi->fh = sfh;
		wi->size = 6;
		memcpy(buf + sizeof(*wi), "abcdef", 6);
		rl = mkreq(FUSE_WRITE, sf, buf, sizeof(*wi) + 6);
		(void)serve(s, rl, NULL, NULL);

		/* SETATTR chmod 0600. */
		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_MODE;
		sa->mode = 0600;
		rl = mkreq(FUSE_SETATTR, sf, buf, sizeof(*sa));
		err = serve(s, rl, &b, &bl);
		ao = b;
		tally_check(err == 0 && (ao->attr.mode & 0777) == 0600,
		    "SETATTR chmod changes the mode");

		/* SETATTR truncate to 2. */
		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_SIZE;
		sa->size = 2;
		rl = mkreq(FUSE_SETATTR, sf, buf, sizeof(*sa));
		err = serve(s, rl, &b, &bl);
		ao = b;
		tally_check(err == 0 && ao->attr.size == 2,
		    "SETATTR truncate shrinks the file");

		/* FSYNC. */
		fs = (void *)buf;
		memset(fs, 0, sizeof(*fs));
		fs->fh = sfh;
		rl = mkreq(FUSE_FSYNC, sf, buf, sizeof(*fs));
		tally_check(serve(s, rl, NULL, NULL) == 0, "FSYNC succeeds");

		/* A POSIX write lock, then unlock. */
		lk = (void *)buf;
		memset(lk, 0, sizeof(*lk));
		lk->fh = sfh;
		lk->lk.type = F_WRLCK;
		lk->lk.start = 0;
		lk->lk.end = 0x7fffffffffffffffULL;
		rl = mkreq(FUSE_SETLK, sf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "SETLK takes a write lock");

		lk->lk.type = F_UNLCK;
		rl = mkreq(FUSE_SETLK, sf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "SETLK releases the lock");

		/* GETLK on a free range reports it unlocked. */
		lk->lk.type = F_WRLCK;
		rl = mkreq(FUSE_GETLK, sf, buf, sizeof(*lk));
		err = serve(s, rl, &b, &bl);
		tally_check(err == 0 &&
		    ((struct fuse_lk_out *)b)->lk.type == F_UNLCK,
		    "GETLK reports a free range unlocked");

		/* A lock op on a bad handle is EBADF. */
		lk->fh = 999999;
		rl = mkreq(FUSE_SETLK, sf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == -EBADF,
		    "a lock on a bad handle is EBADF");

		/* FUSE_OPEN an existing file (the /proc/self/fd reopen). */
		{
			struct fuse_open_in	oo2;
			uint64_t		ofh;

			memset(&oo2, 0, sizeof(oo2));
			oo2.flags = O_RDONLY;
			rl = mkreq(FUSE_OPEN, sf, &oo2, sizeof(oo2));
			err = serve(s, rl, &b, &bl);
			ofh = (err == 0) ? ((struct fuse_open_out *)b)->fh : 0;
			tally_check(err == 0 && ofh != 0,
			    "OPEN reopens an existing file");
			memset(&ri, 0, sizeof(ri));
			ri.fh = ofh;
			ri.size = 2;
			rl = mkreq(FUSE_READ, sf, &ri, sizeof(ri));
			err = serve(s, rl, &b, &bl);
			tally_check(err == 0 && bl == 2 && memcmp(b, "ab",
			    2) == 0,
			    "READ through an OPEN handle");
			memset(&rli, 0, sizeof(rli));
			rli.fh = ofh;
			rl = mkreq(FUSE_RELEASE, sf, &rli, sizeof(rli));
			(void)serve(s, rl, NULL, NULL);
		}

		memset(&rli, 0, sizeof(rli));
		rli.fh = sfh;
		rl = mkreq(FUSE_RELEASE, sf, &rli, sizeof(rli));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_UNLINK, 1, "sf", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	(void)unlinkat(rootfd, "escape", 0);

	/* --- the device-node gate: a non-regular node is never reopened --- */
	if (mkfifoat(rootfd, "fifo", 0600) == 0) {
		uint64_t		 ffh = 0;
		struct fuse_open_in	 fo;

		/* LOOKUP interns it: a fifo is not a symlink, so it is named. */
		tally_check(do_lookup(s, 1, "fifo", &ffh) == 0,
		    "LOOKUP of a fifo succeeds (it is not a symlink)");
		/* GETATTR is only a stat: harmless, so it answers. */
		rl = mkreq(FUSE_GETATTR, ffh, NULL, 0);
		tally_check(serve(s, rl, &b, &bl) == 0,
		    "GETATTR of a fifo answers (stat only)");
		/* But OPEN must refuse to reopen it for I/O. */
		memset(&fo, 0, sizeof(fo));
		fo.flags = O_RDWR;
		rl = mkreq(FUSE_OPEN, ffh, &fo, sizeof(fo));
		tally_check(serve(s, rl, NULL, NULL) == -EACCES,
		    "OPEN of a fifo is refused EACCES (not a regular file)");

		/* CREATE (no O_EXCL) of the existing fifo must not reopen it. */
		{
			struct fuse_create_in	*fc = (void *)buf;

			memset(fc, 0, sizeof(*fc));
			fc->flags = O_RDWR;	/* no O_EXCL: would open the node */
			fc->mode = 0644;
			memcpy(buf + sizeof(*fc), "fifo", 5);
			rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*fc) + 5);
			tally_check(serve(s, rl, NULL, NULL) == -EACCES,
			    "CREATE opening an existing fifo is refused EACCES");
		}

		/* SETATTR that needs a real fd must not reopen the fifo. */
		{
			struct fuse_setattr_in	*fsa = (void *)buf;

			memset(fsa, 0, sizeof(*fsa));
			fsa->valid = FATTR_SIZE;
			rl = mkreq(FUSE_SETATTR, ffh, buf, sizeof(*fsa));
			tally_check(serve(s, rl, NULL, NULL) == -EACCES,
			    "SETATTR size on a fifo is refused EACCES");

			memset(fsa, 0, sizeof(*fsa));
			fsa->valid = FATTR_MTIME;
			fsa->mtime = 1234567890;
			rl = mkreq(FUSE_SETATTR, ffh, buf, sizeof(*fsa));
			tally_check(serve(s, rl, NULL, NULL) == -EACCES,
			    "SETATTR time on a fifo is refused EACCES");
		}
		(void)unlinkat(rootfd, "fifo", 0);
	} else
		printf("  (could not create fifo; device-node gate not tested)\n");

	/* --- bad nodeid on every inode op is ENOENT --- */
	rl = mkreq(FUSE_GETATTR, 999, NULL, 0);
	tally_check(serve(s, rl, NULL, NULL) == -ENOENT,
	    "GETATTR of a bad nodeid is ENOENT");
	tally_check(do_lookup(s, 999, "x", NULL) == -ENOENT,
	    "LOOKUP under a bad parent is ENOENT");
	{
		struct fuse_open_in	bo;

		memset(&bo, 0, sizeof(bo));
		rl = mkreq(FUSE_OPEN, 999, &bo, sizeof(bo));
		tally_check(serve(s, rl, NULL, NULL) == -ENOENT,
		    "OPEN of a bad nodeid is ENOENT");
	}
	{
		struct fuse_setattr_in	bsa;

		memset(&bsa, 0, sizeof(bsa));
		bsa.valid = FATTR_MODE;
		bsa.mode = 0600;
		rl = mkreq(FUSE_SETATTR, 999, &bsa, sizeof(bsa));
		tally_check(serve(s, rl, NULL, NULL) == -ENOENT,
		    "SETATTR of a bad nodeid is ENOENT");
	}

	/* --- the name bound: 255 is allowed, 256 is refused --- */
	{
		char	longname[300];

		memset(longname, 'a', 255);
		longname[255] = '\0';
		tally_check(do_lookup(s, 1, longname, NULL) == -ENOENT,
		    "a 255-char name passes the bound (ENOENT, not EINVAL)");
		memset(longname, 'a', 256);
		longname[256] = '\0';
		tally_check(do_lookup(s, 1, longname, NULL) == -EINVAL,
		    "a 256-char name is refused EINVAL");
	}

	/* An unterminated name (no NUL in the delivered bytes) is refused. */
	{
		char	raw[4] = { 'a', 'b', 'c', 'd' };

		rl = mkreq(FUSE_LOOKUP, 1, raw, sizeof(raw));
		tally_check(serve(s, rl, NULL, NULL) == -EINVAL,
		    "an unterminated name is refused EINVAL");
	}

	/* A header len below the header size underflows blen: it is dropped. */
	rl = mkreq(FUSE_GETATTR, 1, NULL, 0);
	((struct fuse_in_header *)reqbuf)->len = 8;	/* < sizeof(header) */
	tally_check(serve(s, rl, NULL, NULL) == -9999,
	    "a header len below the header size is dropped, not served");

	/* A buffer too short for even a header cannot be replied to. */
	{
		size_t	olen = 0;

		rl = mkreq(FUSE_GETATTR, 1, NULL, 0);
		tally_check(vfs_serve(s, reqbuf, 8, repbuf, sizeof(repbuf),
		    &olen) == -1,
		    "an input shorter than a header returns -1");
	}

	/* --- INIT edge cases --- */
	{
		struct fuse_init_in	i2;
		struct fuse_init_out	*i2o;

		memset(&i2, 0, sizeof(i2));
		i2.major = 6;			/* too old */
		i2.minor = 0;
		rl = mkreq(FUSE_INIT, 0, &i2, sizeof(i2));
		tally_check(serve(s, rl, NULL, NULL) == -EPROTO,
		    "INIT with major < 7 is EPROTO");

		rl = mkreq(FUSE_INIT, 0, &i2, 4);	/* short body */
		tally_check(serve(s, rl, NULL, NULL) == -EINVAL,
		    "a short INIT body is EINVAL");

		memset(&i2, 0, sizeof(i2));
		i2.major = 7;
		i2.minor = 999;			/* higher than ours */
		rl = mkreq(FUSE_INIT, 0, &i2, sizeof(i2));
		err = serve(s, rl, &b, &bl);
		i2o = b;
		tally_check(err == 0 && i2o->minor == FUSE_KERNEL_MINOR_VERSION,
		    "INIT clamps the minor to ours");
	}

	/* --- FORGET: dedup, then free the slot --- */
	{
		struct fuse_mkdir_in	*md = (void *)buf;
		struct fuse_forget_in	 fg;
		uint64_t		 n1 = 0, n2 = 0;

		memset(md, 0, sizeof(*md));
		md->mode = 0755;
		memcpy(buf + sizeof(*md), "fdir", 5);
		rl = mkreq(FUSE_MKDIR, 1, buf, sizeof(*md) + 5);
		(void)serve(s, rl, NULL, NULL);

		tally_check(do_lookup(s, 1, "fdir", &n1) == 0 && n1 != 0,
		    "LOOKUP interns a nodeid");
		tally_check(do_lookup(s, 1, "fdir", &n2) == 0 && n2 == n1,
		    "a second LOOKUP of the same name dedups to one nodeid");

		/* A partial FORGET only decrements: the nodeid still answers. */
		memset(&fg, 0, sizeof(fg));
		fg.nlookup = 1;
		rl = mkreq(FUSE_FORGET, n1, &fg, sizeof(fg));
		tally_check(serve(s, rl, NULL, NULL) == -9999,
		    "FORGET has no reply");
		rl = mkreq(FUSE_GETATTR, n1, NULL, 0);
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "a partial FORGET only decrements the lookup count");

		/* A FORGET of the rest frees the slot. */
		memset(&fg, 0, sizeof(fg));
		fg.nlookup = 1000;		/* >= whatever remains */
		rl = mkreq(FUSE_FORGET, n1, &fg, sizeof(fg));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_GETATTR, n1, NULL, 0);
		tally_check(serve(s, rl, NULL, NULL) == -ENOENT,
		    "a full FORGET frees the nodeid");

		/* FORGET of the root is ignored; the root still answers. */
		memset(&fg, 0, sizeof(fg));
		fg.nlookup = 1;
		rl = mkreq(FUSE_FORGET, 1, &fg, sizeof(fg));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_GETATTR, 1, NULL, 0);
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "the root is never forgotten");
		rl = mkreq(FUSE_RMDIR, 1, "fdir", 5);
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- plain RENAME (not RENAME2) --- */
	{
		struct fuse_create_in	*c3 = (void *)buf;
		struct fuse_rename_in	*r1;
		uint64_t		 rfh = 0;
		size_t			 o;

		memset(c3, 0, sizeof(*c3));
		c3->flags = O_RDWR;
		c3->mode = 0644;
		memcpy(buf + sizeof(*c3), "ra", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c3) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		rfh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;
		{
			struct fuse_release_in	rr;

			memset(&rr, 0, sizeof(rr));
			rr.fh = rfh;
			rl = mkreq(FUSE_RELEASE, eo->nodeid, &rr, sizeof(rr));
			(void)serve(s, rl, NULL, NULL);
		}

		r1 = (void *)buf;
		memset(r1, 0, sizeof(*r1));
		r1->newdir = 1;
		o = sizeof(*r1);
		memcpy(buf + o, "ra", 3);
		o += 3;
		memcpy(buf + o, "rb", 3);
		o += 3;
		rl = mkreq(FUSE_RENAME, 1, buf, o);
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "plain RENAME renames a file");
		tally_check(do_lookup(s, 1, "rb", NULL) == 0,
		    "the new name is present after plain RENAME");

		/* RENAME into a bad newdir is ENOENT. */
		r1 = (void *)buf;
		memset(r1, 0, sizeof(*r1));
		r1->newdir = 999;
		o = sizeof(*r1);
		memcpy(buf + o, "rb", 3);
		o += 3;
		memcpy(buf + o, "rc", 3);
		o += 3;
		rl = mkreq(FUSE_RENAME, 1, buf, o);
		tally_check(serve(s, rl, NULL, NULL) == -ENOENT,
		    "RENAME into a bad newdir is ENOENT");
		rl = mkreq(FUSE_UNLINK, 1, "rb", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- FLUSH: happy, bad handle, short body --- */
	{
		struct fuse_create_in	*c4 = (void *)buf;
		struct fuse_flush_in	 fl;
		struct fuse_release_in	 rr;
		uint64_t		 cf = 0, cfh = 0;

		memset(c4, 0, sizeof(*c4));
		c4->flags = O_RDWR;
		c4->mode = 0644;
		memcpy(buf + sizeof(*c4), "fl", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c4) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		cf = eo->nodeid;
		cfh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;

		memset(&fl, 0, sizeof(fl));
		fl.fh = cfh;
		rl = mkreq(FUSE_FLUSH, cf, &fl, sizeof(fl));
		tally_check(serve(s, rl, NULL, NULL) == 0, "FLUSH succeeds");

		fl.fh = 999999;
		rl = mkreq(FUSE_FLUSH, cf, &fl, sizeof(fl));
		tally_check(serve(s, rl, NULL, NULL) == -EBADF,
		    "FLUSH on a bad handle is EBADF");

		rl = mkreq(FUSE_FLUSH, cf, &fl, 4);	/* short body */
		tally_check(serve(s, rl, NULL, NULL) == -EINVAL,
		    "a short FLUSH body is EINVAL");

		memset(&rr, 0, sizeof(rr));
		rr.fh = cfh;
		rl = mkreq(FUSE_RELEASE, cf, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_UNLINK, 1, "fl", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- SETATTR chown (to our own ids) and atime/mtime --- */
	{
		struct fuse_create_in	*c5 = (void *)buf;
		struct fuse_setattr_in	*sa;
		struct fuse_release_in	 rr;
		uint64_t		 tf = 0, tfh = 0;

		memset(c5, 0, sizeof(*c5));
		c5->flags = O_RDWR;
		c5->mode = 0644;
		memcpy(buf + sizeof(*c5), "ta", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c5) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		tf = eo->nodeid;
		tfh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;

		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_UID | FATTR_GID;
		sa->uid = getuid();
		sa->gid = getgid();
		rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "SETATTR chown to our own ids succeeds");

		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_ATIME | FATTR_MTIME;
		sa->atime = 1000000000;		/* a fixed, checkable instant */
		sa->atimensec = 0;
		sa->mtime = 1234567890;
		sa->mtimensec = 0;
		rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
		err = serve(s, rl, &b, &bl);
		ao = b;
		tally_check(err == 0 && ao->attr.mtime == 1234567890 &&
		    ao->attr.atime == 1000000000,
		    "SETATTR atime/mtime is applied, not silently dropped");

		/* Only atime set: mtime must be left alone (UTIME_OMIT). */
		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_ATIME;
		sa->atime = 555000000;
		rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
		err = serve(s, rl, &b, &bl);
		ao = b;
		tally_check(err == 0 && ao->attr.atime == 555000000 &&
		    ao->attr.mtime == 1234567890,
		    "SETATTR of only atime leaves mtime untouched");

		/* MTIME_NOW must advance mtime to roughly now. */
		{
			time_t	before = time(NULL);

			sa = (void *)buf;
			memset(sa, 0, sizeof(*sa));
			sa->valid = FATTR_MTIME | FATTR_MTIME_NOW;
			rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
			err = serve(s, rl, &b, &bl);
			ao = b;
			tally_check(err == 0 &&
			    ao->attr.mtime >= (uint64_t)before,
			    "SETATTR MTIME_NOW advances mtime to now");
		}

		/*
		 * A time change on a read-only file the server owns must
		 * succeed: futimens as owner needs no write bit, so the reopen
		 * is O_RDONLY.  An O_RDWR reopen would fail EACCES here.
		 */
		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_MODE;
		sa->mode = 0444;
		rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
		(void)serve(s, rl, NULL, NULL);
		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_MTIME;
		sa->mtime = 777000000;
		rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
		err = serve(s, rl, &b, &bl);
		ao = b;
		tally_check(err == 0 && ao->attr.mtime == 777000000,
		    "a read-only owned file still accepts a time change");

		/*
		 * A chmod that asks for setuid/setgid/sticky is honoured only
		 * for the permission bits.  A guest that could set setuid on a
		 * file the host owns would have a cross-session identity trap;
		 * the server masks to 0777, and the reply must prove the high
		 * bits never landed.
		 */
		sa = (void *)buf;
		memset(sa, 0, sizeof(*sa));
		sa->valid = FATTR_MODE;
		sa->mode = 0104755;		/* S_IFREG | S_ISUID | 0755 */
		rl = mkreq(FUSE_SETATTR, tf, buf, sizeof(*sa));
		err = serve(s, rl, &b, &bl);
		ao = b;
		tally_check(err == 0 && (ao->attr.mode & 07000) == 0 &&
		    (ao->attr.mode & 0777) == 0755,
		    "SETATTR chmod strips setuid/setgid/sticky, keeps perms");

		memset(&rr, 0, sizeof(rr));
		rr.fh = tfh;
		rl = mkreq(FUSE_RELEASE, tf, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_UNLINK, 1, "ta", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- FLOCK and SETLKW and a held GETLK range --- */
	{
		struct fuse_create_in	*c6 = (void *)buf;
		struct fuse_lk_in	*lk;
		struct fuse_release_in	 rr;
		uint64_t		 lf = 0, lfh = 0, lfh2 = 0;

		memset(c6, 0, sizeof(*c6));
		c6->flags = O_RDWR;
		c6->mode = 0644;
		memcpy(buf + sizeof(*c6), "lk", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c6) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		lf = eo->nodeid;
		lfh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;

		/* flock: a whole-file write lock, then unlock. */
		lk = (void *)buf;
		memset(lk, 0, sizeof(*lk));
		lk->fh = lfh;
		lk->lk_flags = FUSE_LK_FLOCK;
		lk->lk.type = F_WRLCK;
		rl = mkreq(FUSE_SETLK, lf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "SETLK+FLOCK takes a lock");

		/* GETLK+FLOCK is a contradiction and is refused. */
		rl = mkreq(FUSE_GETLK, lf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == -EINVAL,
		    "GETLK with FLOCK is refused EINVAL");

		lk->lk.type = F_UNLCK;
		rl = mkreq(FUSE_SETLK, lf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "SETLK+FLOCK unlocks");

		/* SETLKW: a blocking POSIX lock that is free, so it returns at once. */
		lk = (void *)buf;
		memset(lk, 0, sizeof(*lk));
		lk->fh = lfh;
		lk->lk.type = F_WRLCK;
		lk->lk.start = 0;
		lk->lk.end = 4095;
		rl = mkreq(FUSE_SETLKW, lf, buf, sizeof(*lk));
		tally_check(serve(s, rl, NULL, NULL) == 0,
		    "SETLKW takes a free lock");

		/* A second handle sees the range held by the first (OFD owners). */
		{
			struct fuse_open_in	oi2;

			memset(&oi2, 0, sizeof(oi2));
			oi2.flags = O_RDWR;
			rl = mkreq(FUSE_OPEN, lf, &oi2, sizeof(oi2));
			err = serve(s, rl, &b, &bl);
			lfh2 = (err == 0) ? ((struct fuse_open_out *)b)->fh : 0;
		}
		lk = (void *)buf;
		memset(lk, 0, sizeof(*lk));
		lk->fh = lfh2;
		lk->lk.type = F_WRLCK;
		lk->lk.start = 0;
		lk->lk.end = 4095;
		rl = mkreq(FUSE_GETLK, lf, buf, sizeof(*lk));
		err = serve(s, rl, &b, &bl);
		tally_check(err == 0 &&
		    ((struct fuse_lk_out *)b)->lk.type == F_WRLCK,
		    "GETLK reports a range another handle holds");

		memset(&rr, 0, sizeof(rr));
		rr.fh = lfh2;
		rl = mkreq(FUSE_RELEASE, lf, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		rr.fh = lfh;
		rl = mkreq(FUSE_RELEASE, lf, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_UNLINK, 1, "lk", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- FSYNC fdatasync and FSYNCDIR --- */
	{
		struct fuse_fsync_in	fs;
		struct fuse_open_in	od;
		struct fuse_release_in	rr;
		uint64_t		ddh = 0;

		memset(&od, 0, sizeof(od));
		rl = mkreq(FUSE_OPENDIR, 1, &od, sizeof(od));
		err = serve(s, rl, &b, &bl);
		ddh = (err == 0) ? ((struct fuse_open_out *)b)->fh : 0;

		memset(&fs, 0, sizeof(fs));
		fs.fh = ddh;
		rl = mkreq(FUSE_FSYNCDIR, 1, &fs, sizeof(fs));
		tally_check(serve(s, rl, NULL, NULL) == 0, "FSYNCDIR succeeds");

		memset(&rr, 0, sizeof(rr));
		rr.fh = ddh;
		rl = mkreq(FUSE_RELEASEDIR, 1, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- READ bounds: the clamp and a too-small reply buffer --- */
	{
		struct fuse_create_in	*c7 = (void *)buf;
		struct fuse_read_in	 rd;
		struct fuse_write_in	*w7;
		struct fuse_release_in	 rr;
		uint64_t		 xf = 0, xfh = 0;
		size_t			 olen;

		memset(c7, 0, sizeof(*c7));
		c7->flags = O_RDWR;
		c7->mode = 0644;
		memcpy(buf + sizeof(*c7), "rx", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c7) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		xf = eo->nodeid;
		xfh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;

		w7 = (void *)buf;
		memset(w7, 0, sizeof(*w7));
		w7->fh = xfh;
		w7->size = 5;
		memcpy(buf + sizeof(*w7), "ABCDE", 5);
		rl = mkreq(FUSE_WRITE, xf, buf, sizeof(*w7) + 5);
		(void)serve(s, rl, NULL, NULL);

		/* A size far above FUSE_MAX_WRITE clamps; pread still caps at EOF. */
		memset(&rd, 0, sizeof(rd));
		rd.fh = xfh;
		rd.size = (1U << 20) + 1;	/* > FUSE_MAX_WRITE */
		rl = mkreq(FUSE_READ, xf, &rd, sizeof(rd));
		err = serve(s, rl, &b, &bl);
		tally_check(err == 0 && bl == 5,
		    "READ clamps an over-large size and returns the file bytes");

		/* A reply buffer with room for two bytes bounds the read to two. */
		memset(&rd, 0, sizeof(rd));
		rd.fh = xfh;
		rd.size = 5;
		rl = mkreq(FUSE_READ, xf, &rd, sizeof(rd));
		olen = 0;
		err = vfs_serve(s, reqbuf, rl, repbuf,
		    sizeof(struct fuse_out_header) + 2, &olen);
		tally_check(err == 0 &&
		    olen == sizeof(struct fuse_out_header) + 2 &&
		    memcmp(repbuf + sizeof(struct fuse_out_header), "AB", 2) == 0,
		    "READ is bounded to what the reply buffer can hold");

		/* A reply buffer with room for only the header is EOVERFLOW. */
		olen = 0;
		err = vfs_serve(s, reqbuf, rl, repbuf,
		    sizeof(struct fuse_out_header), &olen);
		tally_check(err == 0 &&
		    ((struct fuse_out_header *)repbuf)->error == -EOVERFLOW,
		    "READ with no room past the header is EOVERFLOW");

		memset(&rr, 0, sizeof(rr));
		rr.fh = xfh;
		rl = mkreq(FUSE_RELEASE, xf, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_UNLINK, 1, "rx", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	/* --- READDIR on a file handle is EBADF --- */
	{
		struct fuse_create_in	*c8 = (void *)buf;
		struct fuse_read_in	 rd;
		struct fuse_release_in	 rr;
		uint64_t		 df = 0, dfh = 0;

		memset(c8, 0, sizeof(*c8));
		c8->flags = O_RDWR;
		c8->mode = 0644;
		memcpy(buf + sizeof(*c8), "df", 3);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c8) + 3);
		err = serve(s, rl, &b, &bl);
		eo = b;
		df = eo->nodeid;
		dfh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;

		memset(&rd, 0, sizeof(rd));
		rd.fh = dfh;			/* a file handle, not a dir */
		rd.size = 4096;
		rl = mkreq(FUSE_READDIR, df, &rd, sizeof(rd));
		tally_check(serve(s, rl, NULL, NULL) == -EBADF,
		    "READDIR on a file handle is EBADF");

		memset(&rr, 0, sizeof(rr));
		rr.fh = dfh;
		rl = mkreq(FUSE_RELEASE, df, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		rl = mkreq(FUSE_UNLINK, 1, "df", 3);
		(void)serve(s, rl, NULL, NULL);
	}

	/*
	 * --- READDIR across buffers loses no entry ---
	 * Fill a directory, then read it one small buffer at a time.  Every
	 * name must appear exactly once: the bug where an overflowing entry
	 * is skipped instead of resent shows up here as a missing name.
	 */
	{
		struct fuse_mkdir_in	*md = (void *)buf;
		struct fuse_open_in	 od;
		struct fuse_read_in	 rd;
		struct fuse_release_in	 rr;
		uint64_t		 rdir = 0, rdh = 0;
		int			 seen[8];
		int			 i, ok = 1, calls;

		memset(md, 0, sizeof(*md));
		md->mode = 0755;
		memcpy(buf + sizeof(*md), "big", 4);
		rl = mkreq(FUSE_MKDIR, 1, buf, sizeof(*md) + 4);
		err = serve(s, rl, &b, &bl);
		eo = b;
		rdir = eo->nodeid;

		for (i = 0; i < 5; i++) {
			struct fuse_create_in	*cc = (void *)buf;
			char			 nm[4];

			(void)snprintf(nm, sizeof(nm), "g%d", i);
			memset(cc, 0, sizeof(*cc));
			cc->flags = O_RDWR;
			cc->mode = 0644;
			memcpy(buf + sizeof(*cc), nm, strlen(nm) + 1);
			rl = mkreq(FUSE_CREATE, rdir, buf,
			    sizeof(*cc) + strlen(nm) + 1);
			err = serve(s, rl, &b, &bl);
			eo = b;
			{
				struct fuse_release_in	cr;
				uint64_t		cfh;

				cfh = ((struct fuse_open_out *)((uint8_t *)b +
				    sizeof(*eo)))->fh;
				memset(&cr, 0, sizeof(cr));
				cr.fh = cfh;
				rl = mkreq(FUSE_RELEASE, eo->nodeid, &cr,
				    sizeof(cr));
				(void)serve(s, rl, NULL, NULL);
			}
		}

		memset(&od, 0, sizeof(od));
		rl = mkreq(FUSE_OPENDIR, rdir, &od, sizeof(od));
		err = serve(s, rl, &b, &bl);
		rdh = (err == 0) ? ((struct fuse_open_out *)b)->fh : 0;

		for (i = 0; i < 8; i++)
			seen[i] = 0;
		/* A small size so only one entry fits per call: force refills. */
		for (calls = 0; calls < 64; calls++) {
			size_t	off = 0;
			int	got = 0;

			memset(&rd, 0, sizeof(rd));
			rd.fh = rdh;
			rd.offset = (uint64_t)calls;	/* 0 rewinds; >0 continues */
			rd.size = 40;			/* room for one dirent */
			rl = mkreq(FUSE_READDIR, rdir, &rd, sizeof(rd));
			err = serve(s, rl, &b, &bl);
			if (err != 0)
				break;
			while (off + sizeof(struct fuse_dirent) <= bl) {
				struct fuse_dirent	*de =
				    (void *)((uint8_t *)b + off);
				char			nm[8];

				if (de->namelen >= sizeof(nm))
					break;
				memcpy(nm, (uint8_t *)de + sizeof(*de),
				    de->namelen);
				nm[de->namelen] = '\0';
				if (nm[0] == 'g' && nm[1] >= '0' &&
				    nm[1] <= '4') {
					int	k = nm[1] - '0';

					seen[k]++;
					if (seen[k] > 1)
						ok = 0;	/* a duplicate */
				}
				off += FUSE_DIRENT_ALIGN(sizeof(*de) +
				    de->namelen);
				got++;
			}
			if (bl == 0 && got == 0)
				break;			/* end of stream */
		}
		for (i = 0; i < 5; i++)
			if (seen[i] != 1)
				ok = 0;			/* missing or doubled */
		tally_check(ok,
		    "READDIR across many small buffers loses no entry");

		memset(&rr, 0, sizeof(rr));
		rr.fh = rdh;
		rl = mkreq(FUSE_RELEASEDIR, rdir, &rr, sizeof(rr));
		(void)serve(s, rl, NULL, NULL);
		for (i = 0; i < 5; i++) {
			char	nm[4];

			(void)snprintf(nm, sizeof(nm), "g%d", i);
			rl = mkreq(FUSE_UNLINK, rdir, nm, strlen(nm) + 1);
			(void)serve(s, rl, NULL, NULL);
		}
		rl = mkreq(FUSE_RMDIR, 1, "big", 4);
		(void)serve(s, rl, NULL, NULL);
	}

	/*
	 * --- the handle cap holds ---
	 * Lower the ceiling (the box's fd hard limit is too low to reach the
	 * default), then open one file until the cap refuses a handle.
	 */
	{
		struct fuse_create_in	*c9 = (void *)buf;
		struct fuse_open_in	 co;
		uint64_t		 hf = 0;
		int			 opened = 0, hit_cap = 0, n;

		vfs_server_set_limits(s, 0, 64);	/* only the handle cap */

		memset(c9, 0, sizeof(*c9));
		c9->flags = O_RDWR;
		c9->mode = 0644;
		memcpy(buf + sizeof(*c9), "cap", 4);
		rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*c9) + 4);
		err = serve(s, rl, &b, &bl);
		eo = b;
		hf = eo->nodeid;
		/* release the create handle so we count only our OPENs */
		{
			struct fuse_release_in	cr;

			memset(&cr, 0, sizeof(cr));
			cr.fh = ((struct fuse_open_out *)((uint8_t *)b +
			    sizeof(*eo)))->fh;
			rl = mkreq(FUSE_RELEASE, hf, &cr, sizeof(cr));
			(void)serve(s, rl, NULL, NULL);
		}

		for (n = 0; n < 500; n++) {
			memset(&co, 0, sizeof(co));
			co.flags = O_RDONLY;
			rl = mkreq(FUSE_OPEN, hf, &co, sizeof(co));
			err = serve(s, rl, NULL, NULL);
			if (err == 0)
				opened++;
			else if (err == -EMFILE) {
				hit_cap = 1;
				break;
			} else
				break;		/* some other error: stop */
		}
		tally_check(hit_cap && opened == 64,
		    "the open-handle cap refuses the handle past the ceiling");

		/*
		 * With the handle table at the cap, CREATE also fails EMFILE.
		 * Its rollback must close the i/o fd and forget the interned
		 * inode, so a batch of failed CREATEs leaks no descriptor.
		 */
		{
			struct fuse_create_in	*cc = (void *)buf;
			int			 before, after, k;

			before = count_open_fds();
			err = 0;
			for (k = 0; k < 8; k++) {
				memset(cc, 0, sizeof(*cc));
				cc->flags = O_RDWR;
				cc->mode = 0644;
				memcpy(buf + sizeof(*cc), "capnew", 7);
				rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*cc) + 7);
				err = serve(s, rl, NULL, NULL);
				(void)unlinkat(rootfd, "capnew", 0);
				if (err != -EMFILE)
					break;
			}
			after = count_open_fds();
			tally_check(err == -EMFILE && after <= before,
			    "CREATE at the handle cap fails EMFILE and leaks no fd");
		}
		(void)hf;
	}

	/*
	 * --- the inode cap holds, and a rejected intern leaks no fd ---
	 * A fresh server with a tiny ceiling: root plus three files fill it,
	 * the fourth intern is ENFILE, and that reject closes both fds it
	 * opened, so the descriptor count does not grow.
	 */
	{
		char			 t2[] = "/tmp/vfsfuse2.XXXXXX";
		char			*r2;
		struct vfs_server	*s2;
		struct fuse_init_in	 i3;
		int			 r2fd, before, after, k;

		r2 = mkdtemp(t2);
		r2fd = (r2 != NULL) ?
		    open(r2, O_DIRECTORY | O_RDONLY | O_CLOEXEC) : -1;
		if (r2fd >= 0 && (s2 = vfs_server_new(r2fd)) != NULL) {
			vfs_server_set_limits(s2, 4, 0);   /* root + three files */
			memset(&i3, 0, sizeof(i3));
			i3.major = 7;
			i3.minor = FUSE_KERNEL_MINOR_VERSION;
			rl = mkreq(FUSE_INIT, 0, &i3, sizeof(i3));
			(void)serve(s2, rl, NULL, NULL);

			for (k = 0; k < 3; k++) {	/* fill to the cap */
				struct fuse_create_in	*cc = (void *)buf;
				char			 nm[8];

				(void)snprintf(nm, sizeof(nm), "i%d", k);
				memset(cc, 0, sizeof(*cc));
				cc->flags = O_RDWR;
				cc->mode = 0644;
				memcpy(buf + sizeof(*cc), nm, strlen(nm) + 1);
				rl = mkreq(FUSE_CREATE, 1, buf,
				    sizeof(*cc) + strlen(nm) + 1);
				(void)serve(s2, rl, NULL, NULL);
			}
			before = count_open_fds();
			{
				struct fuse_create_in	*cc = (void *)buf;

				memset(cc, 0, sizeof(*cc));
				cc->flags = O_RDWR;
				cc->mode = 0644;
				memcpy(buf + sizeof(*cc), "i3", 3);
				rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*cc) + 3);
				err = serve(s2, rl, NULL, NULL);
				(void)unlinkat(r2fd, "i3", 0);
			}
			after = count_open_fds();
			tally_check(err == -ENFILE && after <= before,
			    "the inode cap refuses a further inode with ENFILE, "
			    "leaking no fd");
			vfs_server_free(s2);
			for (k = 0; k < 3; k++) {
				char	nm[8];

				(void)snprintf(nm, sizeof(nm), "i%d", k);
				(void)unlinkat(r2fd, nm, 0);
			}
			(void)close(r2fd);
			(void)unlinkat(AT_FDCWD, r2, AT_REMOVEDIR);
		} else
			printf("  (could not set up inode-cap server; skipped)\n");
	}

	/*
	 * --- F3: the negative / escape matrix ---
	 * On a fresh server, so the handle-cap section above (which leaves s's
	 * table full) cannot starve these CREATEs and the order does not
	 * matter.
	 */
	{
		struct vfs_server	*sn = vfs_server_new(rootfd);
		struct fuse_init_in	 ni;

		if (sn == NULL)
			tally_check(0, "F3: could not make a server");
		else {
		memset(&ni, 0, sizeof(ni));
		ni.major = 7;
		ni.minor = 31;
		(void)serve(sn, mkreq(FUSE_INIT, 0, &ni, sizeof(ni)), NULL, NULL);

		/*
		 * A guest cannot create a device node: MKNOD is simply not
		 * served, so it falls to the ENOSYS default like any unhandled
		 * opcode.  This is a tripwire -- it fails the day someone wires
		 * an op_mknod in -- not a proof of a refusal path, so it claims
		 * only what it shows.
		 */
		{
			struct fuse_mknod_in	*mk = (void *)buf;
			size_t			 o;

			memset(mk, 0, sizeof(*mk));
			mk->mode = S_IFCHR | 0666;
			mk->rdev = 0;			/* would-be /dev/null (1,3) */
			o = sizeof(*mk);
			memcpy(buf + o, "nod", 4);
			o += 4;
			rl = mkreq(FUSE_MKNOD, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -ENOSYS,
			    "MKNOD is not served (no device-node op): falls to "
			    "ENOSYS");
		}

		/* MKDIR over an existing name is EEXIST, not a silent success. */
		{
			struct fuse_mkdir_in	*mi3 = (void *)buf;
			size_t			 o;

			memset(mi3, 0, sizeof(*mi3));
			mi3->mode = 0755;
			o = sizeof(*mi3);
			memcpy(buf + o, "e3dir", 6);
			o += 6;
			rl = mkreq(FUSE_MKDIR, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == 0,
			    "MKDIR e3dir");
			rl = mkreq(FUSE_MKDIR, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -EEXIST,
			    "MKDIR over an existing name is EEXIST");
		}

		/* RMDIR of a non-empty directory is ENOTEMPTY. */
		{
			struct fuse_create_in	*ci3 = (void *)buf;
			struct fuse_release_in	 rr;
			uint64_t		 dnode = 0, cfh = 0;
			void			*b3;

			if (do_lookup(sn, 1, "e3dir", &dnode) == 0 &&
			    dnode != 0) {
				memset(ci3, 0, sizeof(*ci3));
				ci3->flags = O_RDWR;
				ci3->mode = 0644;
				memcpy(buf + sizeof(*ci3), "kid", 4);
				rl = mkreq(FUSE_CREATE, dnode, buf,
				    sizeof(*ci3) + 4);
				if (serve(sn, rl, &b3, NULL) == 0)
					cfh = ((struct fuse_open_out *)
					    ((uint8_t *)b3 +
					    sizeof(struct fuse_entry_out)))->fh;
				rl = mkreq(FUSE_RMDIR, 1, "e3dir", 6);
				tally_check(serve(sn, rl, NULL,
				    NULL) == -ENOTEMPTY,
				    "RMDIR of a non-empty directory is "
				    "ENOTEMPTY");
				memset(&rr, 0, sizeof(rr));
				rr.fh = cfh;
				rl = mkreq(FUSE_RELEASE, dnode, &rr, sizeof(rr));
				(void)serve(sn, rl, NULL, NULL);
				rl = mkreq(FUSE_UNLINK, dnode, "kid", 4);
				(void)serve(sn, rl, NULL, NULL);
			}
			rl = mkreq(FUSE_RMDIR, 1, "e3dir", 6);
			(void)serve(sn, rl, NULL, NULL);
		}

		/* RENAME may not name .., . or a path with / on either side. */
		{
			struct fuse_rename2_in	*r2;
			size_t			 o;

			/* Two real files: r3 (source) and r3b (target). */
			mk_reg(sn, "r3");
			mk_reg(sn, "r3b");

			r2 = (void *)buf;
			memset(r2, 0, sizeof(*r2));
			r2->newdir = 1;
			o = sizeof(*r2);
			memcpy(buf + o, "..", 3);		/* oldname */
			o += 3;
			memcpy(buf + o, "ok", 3);		/* newname */
			o += 3;
			rl = mkreq(FUSE_RENAME2, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -EINVAL,
			    "RENAME with .. as the old name is refused EINVAL");

			r2 = (void *)buf;
			memset(r2, 0, sizeof(*r2));
			r2->newdir = 1;
			o = sizeof(*r2);
			memcpy(buf + o, ".", 2);			/* oldname . */
			o += 2;
			memcpy(buf + o, "ok", 3);
			o += 3;
			rl = mkreq(FUSE_RENAME2, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -EINVAL,
			    "RENAME with . as the old name is refused EINVAL");

			r2 = (void *)buf;
			memset(r2, 0, sizeof(*r2));
			r2->newdir = 1;
			o = sizeof(*r2);
			memcpy(buf + o, "r3", 3);		/* oldname (exists) */
			o += 3;
			memcpy(buf + o, "..", 3);		/* newname .. */
			o += 3;
			rl = mkreq(FUSE_RENAME2, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -EINVAL,
			    "RENAME to .. as the new name is refused EINVAL");

			r2 = (void *)buf;
			memset(r2, 0, sizeof(*r2));
			r2->newdir = 1;
			o = sizeof(*r2);
			memcpy(buf + o, "r3", 3);		/* oldname (exists) */
			o += 3;
			memcpy(buf + o, "a/b", 4);		/* newname w/ slash */
			o += 4;
			rl = mkreq(FUSE_RENAME2, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -EINVAL,
			    "RENAME to a name with a slash is refused EINVAL");

			/* RENAME_NOREPLACE onto an existing name is EEXIST. */
			r2 = (void *)buf;
			memset(r2, 0, sizeof(*r2));
			r2->newdir = 1;
			r2->flags = RENAME_NOREPLACE;
			o = sizeof(*r2);
			memcpy(buf + o, "r3", 3);
			o += 3;
			memcpy(buf + o, "r3b", 4);
			o += 4;
			rl = mkreq(FUSE_RENAME2, 1, buf, o);
			tally_check(serve(sn, rl, NULL, NULL) == -EEXIST,
			    "RENAME_NOREPLACE onto an existing name is EEXIST");

			(void)serve(sn, mkreq(FUSE_UNLINK, 1, "r3", 3), NULL,
			    NULL);
			(void)serve(sn, mkreq(FUSE_UNLINK, 1, "r3b", 4), NULL,
			    NULL);
		}

		vfs_server_free(sn);
		}
	}

	/*
	 * SETATTR chgrp is bounded, once the server is told the share's
	 * group, to the two its session holds: that one and its own.
	 */
	{
		struct vfs_server	*tg = vfs_server_new(rootfd);
		struct fuse_init_in	 gii;
		struct fuse_create_in	*gci = (void *)buf;
		struct fuse_setattr_in	*sa;
		struct fuse_release_in	 rr;
		void			*b3;
		uint64_t		 gf = 0, gfh = 0;

		if (tg != NULL) {
			memset(&gii, 0, sizeof(gii));
			gii.major = 7;
			gii.minor = 31;
			(void)serve(tg, mkreq(FUSE_INIT, 0, &gii, sizeof(gii)),
			    NULL, NULL);

			memset(gci, 0, sizeof(*gci));
			gci->flags = O_RDWR;
			gci->mode = 0644;
			memcpy(buf + sizeof(*gci), "g3", 3);
			if (serve(tg, mkreq(FUSE_CREATE, 1, buf, sizeof(*gci) + 3),
			    &b3, NULL) == 0) {
				gf = ((struct fuse_entry_out *)b3)->nodeid;
				gfh = ((struct fuse_open_out *)((uint8_t *)b3 +
				    sizeof(struct fuse_entry_out)))->fh;
			}

			/*
			 * share_gid is our own gid, which the kernel will let a
			 * non-root chgrp set: a chgrp to it is allowed.
			 */
			vfs_server_set_share_gid(tg, (uint32_t)getgid(),
			    (uint32_t)getegid());
			sa = (void *)buf;
			memset(sa, 0, sizeof(*sa));
			sa->valid = FATTR_GID;
			sa->gid = (uint32_t)getgid();
			rl = mkreq(FUSE_SETATTR, gf, buf, sizeof(*sa));
			tally_check(serve(tg, rl, NULL, NULL) == 0,
			    "SETATTR chgrp to share_gid is allowed");

			/*
			 * Now make share_gid a group we are NOT: a chgrp to our
			 * own gid, the session's own, is still allowed (an owner
			 * may take its file out of the share group, as in a
			 * container).
			 */
			vfs_server_set_share_gid(tg,
			    (uint32_t)getgid() + 1000000u, (uint32_t)getegid());
			sa = (void *)buf;
			memset(sa, 0, sizeof(*sa));
			sa->valid = FATTR_GID;
			sa->gid = (uint32_t)getgid();
			rl = mkreq(FUSE_SETATTR, gf, buf, sizeof(*sa));
			tally_check(serve(tg, rl, NULL, NULL) == 0,
			    "SETATTR chgrp to the session's own gid is "
			    "allowed");

			/*
			 * A group we may chgrp to that is neither (the VMM's
			 * kvm; here one of ours, or as root any): the kernel
			 * WOULD allow it, so the EPERM can only be the server's
			 * own refusal -- the check is what is under test,
			 * isolated.  None to be had: nothing to ask.
			 */
			{
				gid_t	gl[64], og;
				int	gn, gi;

				gn = getgroups((int)(sizeof(gl) /
				    sizeof(gl[0])), gl);
				for (gi = 0; gi < gn && gl[gi] == getgid();
				    gi++)
					;
				og = gi < gn ? gl[gi] : geteuid() == 0 ?
				    getgid() + 1 : getgid();
				if (og != getgid()) {
					sa = (void *)buf;
					memset(sa, 0, sizeof(*sa));
					sa->valid = FATTR_GID;
					sa->gid = (uint32_t)og;
					rl = mkreq(FUSE_SETATTR, gf, buf,
					    sizeof(*sa));
					tally_check(serve(tg, rl, NULL, NULL) ==
					    -EPERM, "SETATTR chgrp to a group "
					    "the VMM holds and no session does "
					    "is refused by the server");
				} else
					printf("  (skip: no group held but "
					    "our own to refuse)\n");
			}

			memset(&rr, 0, sizeof(rr));
			rr.fh = gfh;
			(void)serve(tg, mkreq(FUSE_RELEASE, gf, &rr, sizeof(rr)),
			    NULL, NULL);
			(void)serve(tg, mkreq(FUSE_UNLINK, 1, "g3", 3), NULL,
			    NULL);
			vfs_server_free(tg);
		}
	}

	/* --- the operator's denial log (vfs_deny_note) --- */
	{
		char	line[VFS_DENY_LINE_MAX];

		/* Every actionable errno emits, each with its own cause text. */
		{
			static const struct { int e; const char *cause; } act[] = {
				{ EACCES, "permission denied" },
				{ EROFS,  "read-only" },
				{ ENOSPC, "backing store is full" },
				{ EDQUOT, "disk quota" },
				{ EXDEV,  "cross the share boundary" },
				{ ENFILE, "live-inode ceiling" },
				{ EMFILE, "open-handle ceiling" },
			};
			struct vfs_server	*ta = vfs_server_new(rootfd);
			size_t			 i;
			int			 ok = 1;

			if (ta == NULL)
				tally_check(0,
				    "deny-log: could not make a server");
			else {
				for (i = 0; i < sizeof(act) / sizeof(act[0]); i++) {
					/* Each well past the window, so each emits. */
					double	now = 100.0 + (double)i * 4.0;

					if (vfs_deny_note(ta, FUSE_CREATE, 1, 1,
					    act[i].e, now, line, sizeof(line)) != 1 ||
					    strstr(line, act[i].cause) == NULL)
						ok = 0;
				}
				tally_check(ok,
				    "deny-log: every actionable errno emits, "
				    "each with its own cause");
				vfs_server_free(ta);
			}
		}

		/* No non-actionable errno is logged -- EPERM among them. */
		{
			static const int non[] = { ENOENT, EEXIST, ENOTEMPTY,
			    EINVAL, EPERM, EPROTO, ENOSYS, EOVERFLOW };
			struct vfs_server	*tn = vfs_server_new(rootfd);
			size_t			 i;
			int			 ok = 1;

			if (tn != NULL) {
				for (i = 0; i < sizeof(non) / sizeof(non[0]); i++) {
					line[0] = 'x';
					if (vfs_deny_note(tn, FUSE_CREATE, 1, 1,
					    non[i], 100.0, line, sizeof(line)) != 0 ||
					    line[0] != '\0')
						ok = 0;
				}
				tally_check(ok,
				    "deny-log: no non-actionable errno is "
				    "logged (EPERM included)");
				vfs_server_free(tn);
			}
		}

		/* op_name maps the aliases and the unknown default. */
		{
			struct vfs_server	*to = vfs_server_new(rootfd);
			int			 ok = 1;

			if (to != NULL) {
				if (vfs_deny_note(to, FUSE_WRITE, 1, 1, EACCES,
				    100.0, line, sizeof(line)) != 1 ||
				    strstr(line, "write denied") == NULL)
					ok = 0;
				if (vfs_deny_note(to, FUSE_RENAME2, 1, 1, EACCES,
				    104.0, line, sizeof(line)) != 1 ||
				    strstr(line, "rename denied") == NULL)
					ok = 0;
				if (vfs_deny_note(to, FUSE_SETLKW, 1, 1, EACCES,
				    108.0, line, sizeof(line)) != 1 ||
				    strstr(line, "setlk denied") == NULL)
					ok = 0;
				if (vfs_deny_note(to, 4242u, 1, 1, EACCES,
				    112.0, line, sizeof(line)) != 1 ||
				    strstr(line, "op denied") == NULL)
					ok = 0;
				tally_check(ok,
				    "deny-log: op_name maps write, the rename2/"
				    "setlkw aliases, and the unknown default");
				vfs_server_free(to);
			}
		}

		/* The first line's exact text: op, labelled guest ids, cause. */
		{
			struct vfs_server	*te = vfs_server_new(rootfd);

			if (te != NULL) {
				tally_check(vfs_deny_note(te, FUSE_CREATE,
				    500002, 500500,
				    EACCES, 100.0, line, sizeof(line)) == 1 &&
				    strcmp(line, "share: create denied for guest "
				    "uid=500002 gid=500500: permission denied "
				    "(check share_gid and the setgid share dir)")
				    == 0,
				    "deny-log: the first EACCES line is exact");

				/* Two folded inside the window, then the count emits. */
				tally_check(vfs_deny_note(te, FUSE_WRITE, 1, 1,
				    EACCES,
				    100.5, line, sizeof(line)) == 0 &&
				    vfs_deny_note(te, FUSE_WRITE, 1, 1, EROFS,
				    101.0, line, sizeof(line)) == 0,
				    "deny-log: denials inside the window fold");
				tally_check(vfs_deny_note(te, FUSE_MKDIR,
				    500002, 500500,
				    EROFS, 103.0, line, sizeof(line)) == 1 &&
				    strcmp(line, "share: mkdir denied for guest "
				    "uid=500002 gid=500500: the share is mounted "
				    "read-only (+2 more)") == 0,
				    "deny-log: the line after the window carries the "
				    "fold count");
				vfs_server_free(te);
			}
		}

		/* The window edge is inclusive: exactly a window later emits. */
		{
			struct vfs_server	*tw = vfs_server_new(rootfd);

			if (tw != NULL) {
				tally_check(vfs_deny_note(tw, FUSE_WRITE, 1, 1,
				    EACCES,
				    50.0, line, sizeof(line)) == 1,
				    "deny-log: the first denial on a fresh server "
				    "emits");
				tally_check(vfs_deny_note(tw, FUSE_WRITE, 1, 1,
				    EACCES,
				    51.9, line, sizeof(line)) == 0,
				    "deny-log: 0.1s before the edge still folds");
				tally_check(vfs_deny_note(tw, FUSE_WRITE, 1, 1,
				    EACCES,
				    52.0, line, sizeof(line)) == 1,
				    "deny-log: exactly a window later emits (>=, not "
				    ">)");
				vfs_server_free(tw);
			}
		}

		/* A non-advancing clock emits, never wedges the log shut. */
		{
			struct vfs_server	*tb = vfs_server_new(rootfd);

			if (tb != NULL) {
				tally_check(vfs_deny_note(tb, FUSE_WRITE, 1, 1,
				    EACCES,
				    100.0, line, sizeof(line)) == 1,
				    "deny-log: a fresh denial emits");
				tally_check(vfs_deny_note(tb, FUSE_WRITE, 1, 1,
				    EACCES,
				    50.0, line, sizeof(line)) == 1,
				    "deny-log: a backward clock emits, not folds");
				vfs_server_free(tb);
			}
		}

		/*
		 * The first denial emits under a window's worth of uptime: a
		 * fresh server has never emitted, so the window test is not what
		 * lets the first line out.
		 */
		{
			struct vfs_server	*tf = vfs_server_new(rootfd);

			if (tf != NULL) {
				tally_check(vfs_deny_note(tf, FUSE_WRITE, 1, 1,
				    EACCES,
				    1.0, line, sizeof(line)) == 1,
				    "deny-log: the first line emits under a window of "
				    "uptime");
				vfs_server_free(tf);
			}
		}

		/* A non-actionable denial inside the window folds nothing. */
		{
			struct vfs_server	*tc = vfs_server_new(rootfd);

			if (tc != NULL) {
				(void)vfs_deny_note(tc, FUSE_WRITE, 1, 1, EACCES,
				    100.0, line, sizeof(line));	/* emit, fold=0 */
				(void)vfs_deny_note(tc, FUSE_LOOKUP, 1, 1, ENOENT,
				    100.5, line, sizeof(line));	/* silent, no fold */
				(void)vfs_deny_note(tc, FUSE_WRITE, 1, 1, EACCES,
				    100.6, line, sizeof(line));	/* folds: count 1 */
				tally_check(vfs_deny_note(tc, FUSE_MKDIR, 1, 1,
				    EACCES,
				    103.0, line, sizeof(line)) == 1 &&
				    strstr(line, "(+1 more)") != NULL,
				    "deny-log: an ordinary miss inside the window is "
				    "not counted");
				vfs_server_free(tc);
			}
		}

		/* No buffer, no note -- and no state touched. */
		{
			struct vfs_server	*tz = vfs_server_new(rootfd);

			if (tz != NULL) {
				(void)vfs_deny_note(tz, FUSE_WRITE, 1, 1, EACCES,
				    100.0, line, sizeof(line));	/* emit, fold=0 */
				tally_check(vfs_deny_note(tz, FUSE_CREATE, 1, 1,
				    EACCES,
				    100.5, NULL, 0) == 0,
				    "deny-log: a null line buffer notes nothing");
				tally_check(vfs_deny_note(tz, FUSE_MKDIR, 1, 1,
				    EACCES,
				    103.0, line, sizeof(line)) == 1 &&
				    strstr(line, "more") == NULL,
				    "deny-log: the null call folded nothing");
				vfs_server_free(tz);
			}
		}
	}

	/*
	 * Wiring: a real denial through vfs_serve reaches the operator's
	 * stderr, and an ordinary miss on the same captured path does not.
	 * DAC is what makes the create fail, so root -- which bypasses it --
	 * cannot run this; say so rather than skip in silence.
	 */
	if (getuid() == 0)
		tally_check(1,
		    "deny-log wiring: skipped (running as root, DAC bypassed)");
	else {
		char	rw[] = "/tmp/swm-vfsdeny.XXXXXX";
		char	*rwd = mkdtemp(rw);

		if (rwd == NULL)
			tally_check(0, "deny-log wiring: mkdtemp failed");
		else {
			int			 rwfd = open(rwd,
			    O_RDONLY | O_DIRECTORY);
			struct vfs_server	*tw = (rwfd >= 0) ?
			    vfs_server_new(rwfd) : NULL;

			if (tw == NULL)
				tally_check(0,
				    "deny-log wiring: could not make a server");
			else {
				struct fuse_init_in	wii;
				struct fuse_create_in	*cc = (void *)buf;
				char			cap[1024];
				FILE			*tmp = tmpfile();
				int			saved = dup(2);
				size_t			n = 0;

				memset(&wii, 0, sizeof(wii));
				wii.major = 7;
				wii.minor = 31;
				rl = mkreq(FUSE_INIT, 0, &wii, sizeof(wii));
				(void)serve(tw, rl, NULL, NULL);

				/* Read-only so the create is denied EACCES. */
				(void)fchmod(rwfd, 0555);
				if (tmp != NULL)
					(void)dup2(fileno(tmp), 2);

				/*
				 * Under capture and on a still-fresh server: the miss
				 * comes first, so if a lookup ENOENT were actionable it
				 * would emit here (deny_seen is 0, nothing to fold) --
				 * its absence below is genuine, not suppression.
				 */
				rl = mkreq(FUSE_LOOKUP, 1, "none", 5);
				(void)serve(tw, rl, NULL, NULL);

				memset(cc, 0, sizeof(*cc));
				cc->flags = O_RDWR;
				cc->mode = 0644;
				memcpy(buf + sizeof(*cc), "x", 2);
				rl = mkreq(FUSE_CREATE, 1, buf, sizeof(*cc) + 2);
				tally_check(serve(tw, rl, NULL,
				    NULL) == -EACCES,
				    "deny-log wiring: a create in a ro share is EACCES");

				fflush(stderr);
				if (saved >= 0)
					(void)dup2(saved, 2);
				if (saved >= 0)
					(void)close(saved);
				if (tmp != NULL) {
					rewind(tmp);
					n = fread(cap, 1, sizeof(cap) - 1, tmp);
					(void)fclose(tmp);
				}
				cap[n] = '\0';
				tally_check(strstr(cap,
				    "share: create denied") != NULL,
				    "deny-log wiring: the EACCES reached stderr");
				tally_check(strstr(cap, "lookup") == NULL,
				    "deny-log wiring: the ordinary miss did not");

				(void)fchmod(rwfd, 0755);
				vfs_server_free(tw);
			}
			if (rwfd >= 0)
				(void)close(rwfd);
			(void)unlinkat(AT_FDCWD, rwd, AT_REMOVEDIR);
		}
	}

	vfs_server_free(s);
	(void)unlinkat(rootfd, "typed", 0);
	(void)unlinkat(rootfd, "typedir", AT_REMOVEDIR);
	(void)close(rootfd);
	(void)unlinkat(AT_FDCWD, root, AT_REMOVEDIR);

	return (tally_done());
}
