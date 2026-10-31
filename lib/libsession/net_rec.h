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
 * net_rec -- a message and its descriptors over an AF_UNIX socket, the
 * one SCM_RIGHTS pack and walk.  The switch's control socket and the
 * monitor's sync channel send a fixed record (net_rec_*); the gfx VM's
 * channels, the helper's reply, the seat's devices and the pixel window
 * a message of their own (net_fds_*).  At most NET_REC_FDS descriptors
 * go with a message, and a receiver's room is exactly that: a third
 * comes as MSG_CTRUNC, the kernel closing it, and no descriptor is
 * installed behind a control message nobody reads.
 */

#ifndef _NET_REC_H_
#define _NET_REC_H_

#include <sys/types.h>
#include <sys/socket.h>	/* before the fallback: SCM_PIDFD */

#include <stddef.h>

/* Linux 6.5, asm-generic/socket.h: a pidfd of the sender, as SCM_PIDFD. */
#ifndef SCM_PIDFD
#define SCM_PIDFD	0x04
#endif

#define NET_REC_FDS	2

/*
 * One message of len bytes with nfd descriptors beside it (0 to
 * NET_REC_FDS; more is EINVAL), sendmsg(2)'s flags the caller's --
 * MSG_DONTWAIT and MSG_NOSIGNAL as its socket and its filter want --
 * and sendmsg's return.
 */
ssize_t	net_fds_send(int s, const void *buf, size_t len, const int *fds,
	    int nfd, int flags);

/*
 * One message into buf (len bytes at most) and its descriptors into
 * fds, *nfd of them, recvmsg(2)'s flags the caller's (MSG_CMSG_CLOEXEC
 * for close-on-exec) and its return: the bytes read; 0 at a hang-up or
 * an empty message, which SEQPACKET says alike (net_peer_gone tells
 * them apart); -1 with recvmsg's errno.  A message cut (MSG_TRUNC), its
 * descriptors cut (a third: MSG_CTRUNC) or control data not SCM_RIGHTS
 * is -1 too, EINVAL for the descriptors cut and EPROTO for the rest,
 * every descriptor that came closed and *nfd 0: no path leaks one.
 */
ssize_t	net_fds_recv(int s, void *buf, size_t len, int fds[NET_REC_FDS],
	    int *nfd, int flags);

/*
 * Whether fd's peer shut down with nothing left to read, asked of the
 * socket now, not of the poll before: a read of 0 told from an empty
 * message.  An empty message still queued behind the shutdown would be
 * a runt, so none is lost that counts.
 */
int	net_peer_gone(int fd);

/*
 * One fixed record over a connected SOCK_SEQPACKET socket, the one
 * transport the switch's control socket and the monitor's sync channel
 * (mon_sync.h) share.  net_rec_send sends len bytes and fd (or -1 for
 * none) in SCM_RIGHTS, never blocking, all or nothing: 0, or -1 with
 * errno in the classes net_switch_ctl_send names.  net_rec_recv takes
 * one record of exactly len bytes, never blocking, into rec (zeroed
 * first), and in *fd the one descriptor it carried, or -1: 0, or -1 with
 * errno EAGAIN (none waiting), ENOTCONN (the peer closed its end: EOF,
 * told from an empty record by the socket), EPROTO (a length not len,
 * an empty record among them; a truncated control message; a control
 * message other than SCM_RIGHTS; more than one descriptor -- every
 * descriptor it carried is closed, and rec holds what arrived), or
 * recvmsg's.
 */
int	net_rec_send(int s, const void *rec, size_t len, int fd);
int	net_rec_recv(int s, void *rec, size_t len, int *fd);

/*
 * The same with up to two descriptors, the gfx VM's control socket's
 * (vmm/vgpu_trunk.h): fds[0] to fds[nfd - 1] sent; taken into fds, *nfd
 * of them.  A third the kernel closes, and the record, its descriptors
 * closed, is EINVAL; the rest as net_rec_recv's.
 */
int	net_rec_send_fds(int s, const void *rec, size_t len, const int *fds,
	    int nfd);
int	net_rec_recv_fds(int s, void *rec, size_t len, int fds[2], int *nfd);

#endif
