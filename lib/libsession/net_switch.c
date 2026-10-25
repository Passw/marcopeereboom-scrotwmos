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
 * net_switch -- the dom0 L2 switch between client ports and the net VM
 * trunk.  The contract is net_switch.h; this file moves the bytes.
 */

#define _GNU_SOURCE	/* POLLRDHUP */

#include "lib/libsession/net_switch.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/un.h>

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>

#define VID_MASK	0x0fff
#define VID_RESERVED	0x0fff		/* 4095 */
#define HDR_LEN		(NET_SWITCH_MACS + NET_SWITCH_TAGLEN)
#define NS		1000000000ULL
#define NS_MS		1000000ULL

/* bytag holds slot + 1 in a byte, 0 for none. */
_Static_assert(NET_SWITCH_PORTS < 256, "a slot + 1 must fit bytag");
/*
 * The longest token wait is the largest debt -- an ETH_FRAME_LEN frame
 * charged on a single token -- at the least rate, a byte a second.  It
 * must fit an int of milliseconds, so the timeout needs no clamp.
 */
_Static_assert((ETH_FRAME_LEN + 1ULL) * 1000 <= INT_MAX,
    "the longest token wait must fit the poll timeout");

/* The bytes of a chain, summed in 64 bits: a segment may be huge. */
uint64_t
net_iov_total(const struct iovec *v, int cnt)
{
	uint64_t	total = 0;
	int		i;

	for (i = 0; i < cnt; i++)
		total += v[i].iov_len;
	return (total);
}

/*
 * Write to out the pieces of v that cover [off, off + len).  The caller
 * has proved v holds off + len bytes.  Every piece is at least a byte
 * and comes from its own segment, so there are at most min(cnt, len).
 * Returns the count.
 */
int
net_iov_slice(const struct iovec *v, int cnt, uint64_t off, uint64_t len,
    struct iovec *out)
{
	uint64_t	take;
	int		i, n = 0;

	for (i = 0; i < cnt && len > 0; i++) {
		if (off >= v[i].iov_len) {
			off -= v[i].iov_len;
			continue;
		}
		take = v[i].iov_len - off;
		if (take > len)
			take = len;
		out[n].iov_base = (uint8_t *)v[i].iov_base + off;
		out[n].iov_len = take;
		n++;
		len -= take;
		off = 0;
	}
	return (n);
}

/* Gather len (at most HDR_LEN) bytes at off in v into buf. */
static void
iov_out(const struct iovec *v, int cnt, uint64_t off, uint8_t *buf,
    size_t len)
{
	struct iovec	piece[HDR_LEN];
	int		i, n;

	n = net_iov_slice(v, cnt, off, len, piece);
	for (i = 0; i < n; i++) {
		memcpy(buf, piece[i].iov_base, piece[i].iov_len);
		buf += piece[i].iov_len;
	}
}

/* Scatter the tag into the gap, bytes 12 to 15 of v. */
static void
tag_in(const struct iovec *v, int cnt, const uint8_t tag[NET_SWITCH_TAGLEN])
{
	struct iovec	piece[NET_SWITCH_TAGLEN];
	int		i, n;

	n = net_iov_slice(v, cnt, NET_SWITCH_MACS, NET_SWITCH_TAGLEN, piece);
	for (i = 0; i < n; i++) {
		memcpy(piece[i].iov_base, tag, piece[i].iov_len);
		tag += piece[i].iov_len;
	}
}

/*
 * Top a bucket up for the time since its stamp.  The stamp moves only by
 * the time the tokens added took, so the fraction of a token left over
 * carries to the next refill: how often the caller asks does not change
 * the rate.
 */
void
net_bucket_refill(int64_t *tokens, uint64_t *stamp, uint64_t rate,
    uint64_t burst, uint64_t debt, uint64_t now)
{
	uint64_t	dt, add;

	if (now <= *stamp)
		return;		/* a clock that did not move on */
	dt = now - *stamp;
	/*
	 * Past the time a full refill from the deepest debt takes, the
	 * bucket is full; the clamp also keeps rate * dt inside 64 bits
	 * (burst + debt bytes of ns is under 2^63).
	 */
	if (dt > (burst + debt) * NS / rate) {
		*tokens = (int64_t)burst;
		*stamp = now;
		return;
	}
	add = rate * dt / NS;
	*tokens += (int64_t)add;
	if (*tokens >= (int64_t)burst) {
		*tokens = (int64_t)burst;
		*stamp = now;		/* a full bucket banks no time */
		return;
	}
	*stamp += (add * NS + rate - 1) / rate;
}

/*
 * One token is back need ns after the stamp; a refill leaves less than a
 * token's time since it, so the wait is never 0.
 */
uint64_t
net_bucket_wait(int64_t tokens, uint64_t stamp, uint64_t rate, uint64_t now)
{
	uint64_t	need;

	need = ((uint64_t)(1 - tokens) * NS + rate - 1) / rate;
	return (need - (now > stamp ? now - stamp : 0));
}

/* A port's bucket, its deepest debt a frame. */
static void
refill(struct net_switch_port *p, uint64_t now)
{
	net_bucket_refill(&p->tokens, &p->stamp, p->rate, p->burst,
	    ETH_FRAME_LEN, now);
}

int
net_rights_pair(int type, int flags, int sv[2])
{
	int	i, no = 0, saved;

	if (socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, sv) != 0) {
		sv[0] = sv[1] = -1;
		return (-1);
	}
	for (i = 0; i < 2; i++)
		if ((flags & 1 << i) != 0 && setsockopt(sv[i], SOL_SOCKET,
		    SO_PASSRIGHTS, &no, sizeof(no)) != 0)
			goto fail;
	if ((flags & NET_RIGHTS_SHUT_0) != 0 && shutdown(sv[0], SHUT_RD) != 0)
		goto fail;
	return (0);
fail:
	saved = errno;
	(void)close(sv[0]);
	(void)close(sv[1]);
	sv[0] = sv[1] = -1;
	errno = saved;
	return (-1);
}

int
net_switch_pair(int sv[2])
{
	return (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_BOTH, sv));
}

void
net_switch_init(struct net_switch *sw)
{
	int	i;

	memset(sw, 0, sizeof(*sw));
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		sw->port[i].fd = -1;
}

/*
 * fd's SO_PASSRIGHTS: 0, it takes no descriptor; 1, it takes them.
 * SO_PASSRIGHTS exists on AF_UNIX alone, so it is the family test too.
 * A failed query leaves the -1 -- another family, a pipe, a bad fd and a
 * kernel before 6.16 cannot say, and every caller refuses that.
 */
int
net_sock_rights(int fd)
{
	socklen_t	len;
	int		pass = -1;

	len = sizeof(pass);
	(void)getsockopt(fd, SOL_SOCKET, SO_PASSRIGHTS, &pass, &len);
	return (pass);
}

/*
 * A connected SEQPACKET socket whose SO_PASSRIGHTS is rights: a stream
 * loses the frame edges, and an unconnected socket has no one to hear.
 */
int
net_sock_ok(int fd, int rights)
{
	struct sockaddr_un	peer;
	socklen_t		len;
	int			type = -1;

	len = sizeof(type);
	(void)getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len);
	len = sizeof(peer);
	return (type == SOCK_SEQPACKET && net_sock_rights(fd) == rights &&
	    getpeername(fd, (struct sockaddr *)&peer, &len) == 0);
}

int
net_sock_take_none(int fd)
{
	int	off = 0;

	if (net_sock_rights(fd) == -1)
		return (0);
	return (setsockopt(fd, SOL_SOCKET, SO_PASSRIGHTS, &off, sizeof(off)));
}

/* A port's tag, rate and burst in range (net_switch_port_add). */
static int
port_args_ok(uint16_t tag, uint64_t rate, uint64_t burst)
{
	return (tag >= BUS_NET_TAG_MIN && tag <= BUS_NET_TAG_MAX &&
	    rate != 0 && rate <= NET_SWITCH_RATE_MAX && burst != 0 &&
	    burst <= NET_SWITCH_RATE_MAX && burst >= rate / 500);
}

/*
 * The port in the first free slot, its tag taken; the socket's cookie,
 * 0 for a tap.  -1 with errno EEXIST for a tag in use, ENOSPC.
 */
static int
port_take(struct net_switch *sw, int fd, uint16_t tag, uint64_t rate,
    uint64_t burst, uint64_t now, uint64_t cookie, int tap)
{
	struct net_switch_port	*p;
	int			 i, slot = -1;

	for (i = 0; i < NET_SWITCH_PORTS && slot == -1; i++)
		if (sw->port[i].fd == -1)
			slot = i;
	if (sw->bytag[tag] != 0) {
		errno = EEXIST;
		return (-1);
	}
	if (slot == -1) {
		errno = ENOSPC;
		return (-1);
	}
	p = &sw->port[slot];
	memset(p, 0, sizeof(*p));
	p->fd = fd;
	p->cookie = cookie;
	p->tap = tap;
	p->tag = tag;
	p->rate = rate;
	p->burst = burst;
	p->tokens = (int64_t)burst;
	p->stamp = now;
	sw->bytag[tag] = (uint8_t)(slot + 1);
	return (0);
}

int
net_switch_port_add(struct net_switch *sw, int fd, uint16_t tag,
    uint64_t rate, uint64_t burst, uint64_t now)
{
	uint64_t		 cookie = 0;
	socklen_t		 len;
	int			 i;

	if (!port_args_ok(tag, rate, burst)) {
		errno = EINVAL;
		return (-1);
	}
	/*
	 * SCM_RIGHTS off since the monitor made the pair: the kernel checks
	 * it at send, so only an option set before the client could send
	 * keeps every file out of the queue.
	 */
	if (!net_sock_ok(fd, 0)) {
		errno = EINVAL;
		return (-1);
	}
	/*
	 * The socket, not the number: a dup of a port is the same port.  Its
	 * cookie names it, 64 bits the kernel never reuses.
	 */
	len = sizeof(cookie);
	(void)getsockopt(fd, SOL_SOCKET, SO_COOKIE, &cookie, &len);
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		if (sw->port[i].fd != -1 && !sw->port[i].tap &&
		    sw->port[i].cookie == cookie) {
			errno = EEXIST;
			return (-1);
		}
	return (port_take(sw, fd, tag, rate, burst, now, cookie, 0));
}

int
net_switch_tap_add(struct net_switch *sw, int fd, uint16_t tag,
    uint64_t rate, uint64_t burst, uint64_t now)
{
	struct stat	st;

	if (!port_args_ok(tag, rate, burst)) {
		errno = EINVAL;
		return (-1);
	}
	/* /dev/net/tun, 10:200, and nothing else. */
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) ||
	    major(st.st_rdev) != 10 || minor(st.st_rdev) != 200) {
		errno = EINVAL;
		return (-1);
	}
	return (port_take(sw, fd, tag, rate, burst, now, 0, 1));
}

int
net_switch_port_del(struct net_switch *sw, uint16_t tag)
{
	struct net_switch_port	*p;

	if (tag > BUS_NET_TAG_MAX || sw->bytag[tag] == 0) {
		errno = ENOENT;
		return (-1);
	}
	p = &sw->port[sw->bytag[tag] - 1];
	(void)close(p->fd);
	memset(p, 0, sizeof(*p));
	p->fd = -1;
	sw->bytag[tag] = 0;
	return (0);
}

void
net_switch_close(struct net_switch *sw)
{
	int	i;

	for (i = 0; i < NET_SWITCH_PORTS; i++)
		if (sw->port[i].fd != -1)
			(void)close(sw->port[i].fd);
	net_switch_init(sw);
}

/*
 * A read of 0 is an empty message or EOF; SEQPACKET says the same for
 * both.  Ask the socket now, not the poll that came before: EOF is the
 * peer shut down with no bytes left to read.  An empty message still
 * queued behind it would be a runt, so none is lost that counts.
 */
static int
peer_gone(int fd)
{
	struct pollfd	q;
	int		inq = 0;

	q.fd = fd;
	q.events = POLLRDHUP;
	q.revents = 0;
	(void)poll(&q, 1, 0);
	(void)ioctl(fd, FIONREAD, &inq);
	return ((q.revents & (POLLHUP | POLLRDHUP)) != 0 && inq == 0);
}

int
net_switch_ctl_ok(int ctl)
{
	static const int	off[] = {
		SO_PASSCRED, SO_PASSPIDFD, SO_PASSSEC
	};
	socklen_t		len;
	size_t			i;
	int			v;

	if (!net_sock_ok(ctl, 1)) {
		errno = EINVAL;
		return (-1);
	}
	for (i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
		v = -1;
		len = sizeof(v);
		(void)getsockopt(ctl, SOL_SOCKET, off[i], &v, &len);
		if (v != 0) {
			errno = EINVAL;
			return (-1);
		}
	}
	return (0);
}

int
net_rec_send_fds(int s, const void *rec, size_t len, const int *fds, int nfd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	struct msghdr	msg;
	struct iovec	iov;

	if (nfd < 0 || nfd > 2) {
		errno = EINVAL;
		return (-1);
	}
	iov.iov_base = (void *)(uintptr_t)rec;	/* sendmsg only reads it */
	iov.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (nfd > 0) {
		memset(&cm, 0, sizeof(cm));
		cm.h.cmsg_level = SOL_SOCKET;
		cm.h.cmsg_type = SCM_RIGHTS;
		cm.h.cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
		memcpy(CMSG_DATA(&cm.h), fds, (size_t)nfd * sizeof(int));
		msg.msg_control = cm.b;
		msg.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
	}
	return (sendmsg(s, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) == -1 ? -1 : 0);
}

int
net_rec_send(int s, const void *rec, size_t len, int fd)
{
	return (net_rec_send_fds(s, rec, len, &fd, fd != -1));
}

int
net_switch_ctl_send(int ctl, const struct net_switch_ctl *rec, int fd)
{
	return (net_rec_send(ctl, rec, sizeof(*rec), fd));
}

int
net_rec_recv_fds(int s, void *rec, size_t len, int fds[2], int *nfd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	struct cmsghdr		*c;
	struct msghdr		 msg;
	struct iovec		 iov;
	ssize_t			 n;
	int			 i;

	*nfd = 0;
	memset(rec, 0, len);
	iov.iov_base = rec;
	iov.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	/*
	 * Exactly the record: a longer message comes cut, with MSG_TRUNC.
	 * Room for two descriptors: a third comes as MSG_CTRUNC, and the
	 * kernel closes what did not fit.  One control message at most fits,
	 * so only the first is read: any other that comes first (a
	 * credential, a timestamp) leaves no room for a descriptor after it,
	 * and the kernel drops that one.  The leak-freedom rests on this
	 * exact size; a larger buffer would install descriptors behind a
	 * message nobody reads.  AF_UNIX (net_sock_ok) sends SOL_SOCKET
	 * messages alone, and cmsg_len is the kernel's, inside this buffer,
	 * so *nfd is at most 2.
	 */
	n = recvmsg(s, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n == -1)
		return (-1);	/* EAGAIN: none waiting; else recvmsg's */
	/* The descriptors that came, whatever else, so no path leaks one. */
	c = CMSG_FIRSTHDR(&msg);
	if (c != NULL && (c->cmsg_type == SCM_RIGHTS ||
	    c->cmsg_type == SCM_PIDFD)) {
		*nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		memcpy(fds, CMSG_DATA(c), (size_t)*nfd * sizeof(int));
	}
	/* An empty record reads as EOF does; the socket tells them apart. */
	if (n == 0 && c == NULL && peer_gone(s)) {
		errno = ENOTCONN;	/* the peer closed its end */
		return (-1);
	}
	if (n != (ssize_t)len ||
	    (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
	    (c != NULL && c->cmsg_type != SCM_RIGHTS)) {
		for (i = 0; i < *nfd; i++)
			(void)close(fds[i]);
		errno = (msg.msg_flags & MSG_CTRUNC) != 0 ? EINVAL : EPROTO;
		*nfd = 0;
		return (-1);
	}
	return (0);
}

int
net_rec_recv(int s, void *rec, size_t len, int *fd)
{
	int	fds[2], nfd, i;

	*fd = -1;
	if (net_rec_recv_fds(s, rec, len, fds, &nfd) != 0) {
		if (errno == EINVAL)
			errno = EPROTO;
		return (-1);
	}
	if (nfd > 1) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		errno = EPROTO;
		return (-1);
	}
	if (nfd == 1)
		*fd = fds[0];
	return (0);
}


int
net_switch_ctl(struct net_switch *sw, int ctl, uint64_t now, int *link,
    uint32_t *tag)
{
	struct net_switch_ctl	rec;
	int			fd, bad, saved, rv;

	*tag = 0;
	*link = -1;
	if (net_rec_recv(ctl, &rec, sizeof(rec), &fd) != 0) {
		/* A record read in part still names its tag. */
		if (errno == EPROTO)
			*tag = rec.tag;
		return (-1);
	}
	*tag = rec.tag;
	/* The uplink's carrier: not the switch's, handed back. */
	if ((rec.op == NET_SWITCH_CTL_LINK_DOWN ||
	    rec.op == NET_SWITCH_CTL_LINK_UP) && rec.tag == 0 && fd == -1 &&
	    rec.rate == 0 && rec.burst == 0) {
		*link = rec.op == NET_SWITCH_CTL_LINK_UP;
		return (0);
	}
	bad = rec.tag < BUS_NET_TAG_MIN || rec.tag > BUS_NET_TAG_MAX;
	if (!bad && (rec.op == NET_SWITCH_CTL_ADD ||
	    rec.op == NET_SWITCH_CTL_ADD_TAP))
		bad = fd == -1;
	else if (!bad && rec.op == NET_SWITCH_CTL_DEL)
		bad = fd != -1 || rec.rate != 0 || rec.burst != 0;
	else
		bad = 1;
	if (bad) {
		if (fd != -1)
			(void)close(fd);
		errno = EPROTO;
		return (-1);
	}
	if (rec.op == NET_SWITCH_CTL_DEL)
		return (net_switch_port_del(sw, (uint16_t)rec.tag));
	if (rec.op == NET_SWITCH_CTL_ADD_TAP)
		rv = net_switch_tap_add(sw, fd, (uint16_t)rec.tag, rec.rate,
		    rec.burst, now);
	else
		rv = net_switch_port_add(sw, fd, (uint16_t)rec.tag, rec.rate,
		    rec.burst, now);
	if (rv == 0)
		return (0);
	saved = errno;
	(void)close(fd);	/* refused: the fd is still ours */
	errno = saved;
	return (-1);
}

int
net_switch_poll(struct net_switch *sw, struct pollfd *pfd, int up_ready,
    uint64_t now)
{
	struct net_switch_port	*p;
	uint64_t		 wait, soonest = 0;
	int			 i;

	for (i = 0; i < NET_SWITCH_PORTS; i++) {
		p = &sw->port[i];
		pfd[i].fd = -1;
		pfd[i].events = 0;
		pfd[i].revents = 0;
		if (!up_ready || p->fd == -1 || p->down)
			continue;
		refill(p, now);
		if (p->tokens <= 0) {
			wait = net_bucket_wait(p->tokens, p->stamp, p->rate,
			    now);
			if (soonest == 0 || wait < soonest)
				soonest = wait;
			continue;
		}
		p->polled = 1;
		pfd[i].fd = p->fd;
		pfd[i].events = POLLIN | POLLRDHUP;
	}
	if (soonest == 0)
		return (-1);
	return ((int)((soonest + NS_MS - 1) / NS_MS));
}

/* Whether the ethertype at off in v is a VLAN tag's (net_switch.h). */
int
net_frame_tagged(const struct iovec *v, int cnt, uint64_t off)
{
	uint8_t		et[2];
	uint16_t	type;

	iov_out(v, cnt, off, et, sizeof(et));
	type = (uint16_t)(et[0] << 8 | et[1]);
	return (type == ETH_P_8021Q || type == ETH_P_8021AD ||
	    type == ETH_P_QINQ1);
}

/*
 * Serve one slot poll marked: one receive into iov, which is dst with
 * the gap cut out.  Returns the tagged length; 0 when the slot gave no
 * frame for the trunk (nothing left, dropped, down), its revents
 * cleared; -1 with errno EFAULT when the kernel could not write dst.
 */
static ssize_t
up_slot(struct net_switch_port *p, struct pollfd *pfd, struct iovec *iov,
    int cnt, const struct iovec *dst, int dstcnt, uint64_t now)
{
	struct msghdr	msg;
	uint8_t		tag[NET_SWITCH_TAGLEN];
	uint8_t		sink;
	ssize_t		n;

	if (!p->polled || p->down) {
		pfd->revents = 0;	/* freed, reused, or down since poll */
		return (0);
	}
	refill(p, now);
	if (p->tokens <= 0) {
		pfd->revents = 0;	/* spent since the poll */
		return (0);
	}
	memset(&msg, 0, sizeof(msg));
	if (p->tap) {
		/*
		 * A tap: its device unregistered (the netns gone) polls
		 * POLLERR before a read says EBADFD.  A read takes one
		 * frame, cut to the buffer with no flag, so the buffer is
		 * one byte more: past ETH_FRAME_LEN is a frame too big.
		 */
		if ((pfd->revents & POLLERR) != 0) {
			p->down = 1;
			pfd->revents = 0;
			return (0);
		}
		iov[cnt].iov_base = &sink;
		iov[cnt].iov_len = 1;
		n = readv(p->fd, iov, cnt + 1);
		if (n > ETH_FRAME_LEN) {
			n = ETH_FRAME_LEN;
			msg.msg_flags = MSG_TRUNC;
		}
	} else {
		msg.msg_iov = iov;
		msg.msg_iovlen = (size_t)cnt;
		n = recvmsg(p->fd, &msg, MSG_DONTWAIT);
	}
	if (n == -1 && errno == EAGAIN) {
		pfd->revents = 0;
		return (0);
	}
	if (n == -1 && errno == EFAULT) {
		p->st.up_bad++;		/* dequeued, then the copy failed */
		pfd->revents = 0;
		return (-1);
	}
	if (n == -1 || (n == 0 && peer_gone(p->fd))) {
		p->down = 1;	/* EOF, ECONNRESET, ENOTCONN; a tap's EBADFD */
		pfd->revents = 0;
		return (0);
	}
	p->tokens -= n < NET_SWITCH_CHARGE_MIN ? NET_SWITCH_CHARGE_MIN : n;
	/* A client frame that already carries a tag -- its ethertype after the
	 * gap, at 16 and 17 -- is a stacking attempt. */
	if (n < ETH_HLEN || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
	    net_frame_tagged(dst, dstcnt, HDR_LEN)) {
		p->st.up_bad++;
		pfd->revents = 0;
		return (0);
	}
	tag[0] = ETH_P_8021Q >> 8;
	tag[1] = ETH_P_8021Q & 0xff;
	tag[2] = (uint8_t)(p->tag >> 8);
	tag[3] = (uint8_t)(p->tag & 0xff);
	tag_in(dst, dstcnt, tag);
	p->st.up_frames++;
	p->st.up_bytes += (uint64_t)n;
	return (n + NET_SWITCH_TAGLEN);
}

ssize_t
net_switch_up(struct net_switch *sw, struct pollfd *pfd,
    const struct iovec *dst, int dstcnt, uint64_t now)
{
	struct iovec	iov[NET_SWITCH_SEGS + 2];	/* + a tap's sink */
	ssize_t		n;
	unsigned	k, i;
	int		cnt;

	if (dstcnt > NET_SWITCH_SEGS ||
	    net_iov_total(dst, dstcnt) < NET_SWITCH_TRUNK_MAX) {
		errno = EINVAL;
		return (-1);
	}
	/*
	 * The MACs, then the rest past the gap, capped at ETH_FRAME_LEN so
	 * a larger message truncates and says so.  The segment the gap cuts
	 * yields a piece on each side: cnt + 1 at most.
	 */
	cnt = net_iov_slice(dst, dstcnt, 0, NET_SWITCH_MACS, iov);
	cnt += net_iov_slice(dst, dstcnt, HDR_LEN,
	    ETH_FRAME_LEN - NET_SWITCH_MACS, iov + cnt);

	for (k = 0; k < NET_SWITCH_PORTS; k++) {
		i = (sw->next + k) % NET_SWITCH_PORTS;
		if (pfd[i].revents == 0)
			continue;
		n = up_slot(&sw->port[i], &pfd[i], iov, cnt, dst, dstcnt, now);
		if (n > 0)
			sw->next = i + 1;
		if (n != 0)
			return (n);
	}
	return (0);
}

void
net_switch_down(struct net_switch *sw, const struct iovec *src, int srccnt)
{
	struct net_switch_port	*p;
	struct iovec		 iov[NET_SWITCH_SEGS + 1];
	struct msghdr		 msg;
	uint8_t			 hdr[HDR_LEN];
	uint64_t		 len;
	uint16_t		 tpid, vid;
	ssize_t			 n;
	int			 cnt;

	if (srccnt > NET_SWITCH_SEGS) {
		sw->trunk_bad++;
		return;
	}
	len = net_iov_total(src, srccnt);
	if (len < ETH_HLEN + NET_SWITCH_TAGLEN || len > NET_SWITCH_TRUNK_MAX) {
		sw->trunk_bad++;
		return;
	}
	/* One copy: only it is read, and its MACs are what is sent. */
	iov_out(src, srccnt, 0, hdr, sizeof(hdr));
	tpid = (uint16_t)(hdr[12] << 8 | hdr[13]);
	vid = (uint16_t)((hdr[14] << 8 | hdr[15]) & VID_MASK);
	if (tpid != ETH_P_8021Q || vid == 0 || vid == VID_RESERVED) {
		sw->trunk_bad++;
		return;
	}
	if (sw->bytag[vid] == 0) {
		sw->trunk_unknown++;
		return;
	}
	p = &sw->port[sw->bytag[vid] - 1];
	if (p->down) {
		p->st.down_err++;
		return;
	}
	iov[0].iov_base = hdr;
	iov[0].iov_len = NET_SWITCH_MACS;
	cnt = 1 + net_iov_slice(src, srccnt, HDR_LEN, len - HDR_LEN, iov + 1);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = iov;
	msg.msg_iovlen = (size_t)cnt;
	if (p->tap)
		n = writev(p->fd, iov, cnt);
	else
		n = sendmsg(p->fd, &msg, MSG_DONTWAIT);
	if (n != -1) {
		p->st.down_frames++;
		p->st.down_bytes += len - NET_SWITCH_TAGLEN;
		return;
	}
	/*
	 * The peer gone: a socket's EPIPE or ECONNRESET, a tap's EBADFD
	 * (its device unregistered).  A tap's EIO is its device down, as
	 * it is until the container brings eth0 up: for now.
	 */
	if (errno == EPIPE || errno == ECONNRESET ||
	    (p->tap && errno == EBADFD)) {
		p->down = 1;
		p->st.down_err++;
		return;
	}
	p->st.down_full++;	/* EAGAIN, ENOBUFS, a tap's EIO: for now */
}
