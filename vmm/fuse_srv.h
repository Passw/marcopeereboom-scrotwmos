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

#ifndef _FUSE_SRV_H_
#define _FUSE_SRV_H_

/*
 * The share's FUSE server, transport-agnostic.
 *
 * One function turns one FUSE request into one FUSE reply, rooted on a
 * directory fd.  The VMM's virtio-fs transport gathers a request off
 * the virtqueue and calls it; the host test harness builds a request in
 * memory and calls it.  Same parser, so the untrusted-input surface --
 * everything the guest sends -- is exercised without a VM.
 *
 * The guest is not trusted.  Every path step is a single component
 * through openat2(RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
 * RESOLVE_NO_MAGICLINKS) from a fd the server holds, so nothing the
 * guest names can escape the share root: no "..", no absolute path, and
 * no symlink at all -- RESOLVE_NO_SYMLINKS refuses every symlink, in or
 * out.  A device, fifo or socket node is not a symlink, so it can be
 * named, but it is never reopened for I/O.  Every length in a request is
 * bounded against what was actually delivered before it is trusted.  An
 * opcode the server does not implement is answered ENOSYS, never
 * guessed.  Live inodes and open handles are each capped, so a guest
 * that never forgets what it looked up cannot exhaust the server.
 */

#include <stddef.h>
#include <stdint.h>

/*
 * A hostile guest can LOOKUP or OPEN without ever sending FORGET or
 * RELEASE.  Each live inode holds one O_PATH fd and each open handle
 * one fd, so an unbounded guest would exhaust the server's descriptors
 * and heap and, because an O_PATH fd pins an unlinked inode's blocks,
 * the share's disk.  Both tables are capped; past the cap a new inode
 * is ENFILE and a new handle EMFILE.  The transport must provision
 * RLIMIT_NOFILE for VFS_MAX_INODES + VFS_MAX_HANDLES plus its own
 * descriptors, or clamp the caps to what it has (vfs_server_set_limits).
 */
#define VFS_MAX_INODES		8192
#define VFS_MAX_HANDLES		4096

/*
 * The write ceiling FUSE_INIT gives (max_write), and so a request or a
 * reply at most: that and a page for the fixed headers.  A transport's
 * buffers are this size.
 */
#define VFS_MAX_WRITE		(1U << 20)
#define VFS_MSG_MAX		(VFS_MAX_WRITE + 4096)

struct vfs_server;

/*
 * Create a server rooted at root_fd (a directory fd the caller owns;
 * the server dup's what it needs and never closes root_fd).  Returns
 * NULL on allocation failure.
 */
struct vfs_server	*vfs_server_new(int root_fd);
void			 vfs_server_free(struct vfs_server *s);

/*
 * Lower the live-inode and open-handle ceilings from their defaults
 * (VFS_MAX_INODES / VFS_MAX_HANDLES).  A 0 leaves that ceiling as it
 * is.  The transport calls this to fit the caps to the RLIMIT_NOFILE it
 * has provisioned; nothing may raise a ceiling above the built-in
 * default.
 */
void			 vfs_server_set_limits(struct vfs_server *s,
			    size_t max_inodes, size_t max_handles);

/*
 * Fit the ceilings to the descriptor budget.  The server holds one fd
 * per live inode and one per open handle, so raise RLIMIT_NOFILE to
 * cover the built-in caps plus reserve, the transport's own
 * descriptors; where the hard limit will not allow that, clamp the caps
 * to what the soft limit affords, two inodes to one handle as the
 * defaults are.
 */
void			 vfs_server_fit_limits(struct vfs_server *s,
			    size_t reserve);

/*
 * Tell the server the share's group and the session's own, the VMM's
 * egid -- which it is: a container or VM has a session_uid
 * (session_uid_ok, the monitor's), and its VMM runs as that uid and gid.
 * With it set, a guest chgrp (SETATTR FATTR_GID) is to one of those two,
 * the groups the session holds, or refused EPERM: the kernel alone would
 * allow kvm too, which the VMM holds and no session does.  The kernel
 * bounds a uid change and a chgrp to a group the VMM does not hold.
 * Left unset (0) only the kernel's bound applies; the transport binds a
 * share above the session floor, never gid 0, so 0 is unambiguously "not
 * told".
 */
void			 vfs_server_set_share_gid(struct vfs_server *s,
			    uint32_t share_gid, uint32_t own_gid);

/*
 * Serve one request.  in/inlen is the request as delivered (a
 * fuse_in_header followed by the op body); out is a buffer of outcap
 * bytes for the reply (a fuse_out_header followed by the op reply).
 *
 * Returns 0 with *outlen set to the reply length -- an op-level error
 * is a normal reply carrying fuse_out_header.error, so 0 is the usual
 * return even on EACCES/ENOENT/etc.  Returns -1 when the request is so
 * malformed that no reply can be framed (too short for a header, or a
 * reply that will not fit outcap); the transport then drops it.
 */
int	vfs_serve(struct vfs_server *s, const void *in, size_t inlen,
	    void *out, size_t outcap, size_t *outlen);

/*
 * Is the FUSE message at the head of buf, have bytes of it there, all
 * there: 1, its length into *len, its header's len, the first field of
 * a request's header and of a reply's, hdr long.  0: not yet.  -1: a
 * length shorter than its header, or past cap: the stream lies.
 */
int	vfs_msg_whole(const void *buf, size_t have, size_t hdr, size_t cap,
	    uint32_t *len);

/* A denial line and a little room to grow; strerror and two ids are short. */
#define VFS_DENY_LINE_MAX	160

/*
 * Note one just-sent reply for the operator's denial log.  Returns 1 and
 * fills line (a message, no newline) when the operator should see it now;
 * 0, leaving line empty, when err is not an operator-actionable class
 * (only a wrong group/mode/mount, no space, or a hit ceiling qualifies --
 * ENOENT/EEXIST/EINVAL and the like are ordinary and stay silent), or
 * when a line was already emitted within the rate window (the denial is
 * folded into a count the next emitted line carries).  now_s is a
 * monotonic clock in seconds.  Its own function, and the rate state its
 * only caller-visible effect, so the whole policy is unit-testable
 * without a clock or a captured stderr.
 */
int	vfs_deny_note(struct vfs_server *s, uint32_t opcode, uint32_t uid,
	    uint32_t gid, int err, double now_s, char *line, size_t linelen);

#endif /* _FUSE_SRV_H_ */
