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
 * test_net_switch -- the dom0 L2 switch, driven through socketpairs.
 *
 * A socket is a socket: the client end of each port is a socketpair
 * end the test holds, and the trunk is plain memory -- an iovec over a
 * buffer, cut into segments the way a guest's chain is.  No VM, no root.
 * The clock is a number the test moves.  Each case says which line of
 * net_switch.h it proves, and each boundary is tested on both sides.
 */

#define _GNU_SOURCE	/* POLLRDHUP */

#include "lib/libsession/net_switch.h"
#include "regress/fail_on.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define MS	1000000ULL	/* ns */
#define SEC	(1000 * MS)
#define T0	SEC		/* the test's clock starts here */
#define FREE	NET_SWITCH_RATE_MAX	/* a rate and burst that never bind */
#define FMAX	ETH_FRAME_LEN
#define TMAX	NET_SWITCH_TRUNK_MAX

/* The trunk: one chain's worth of memory, and the segments over it. */
static uint8_t		trunk[4096];
static struct iovec	seg[NET_SWITCH_SEGS + 1];

static int
passrights_off(int fd)
{
	int	off = 0;

	return (setsockopt(fd, SOL_SOCKET, SO_PASSRIGHTS, &off, sizeof(off)));
}

static int
is_open(int fd)
{
	return (fcntl(fd, F_GETFD) != -1);
}

/* A port with no binding limit; 0 when it took. */
static int
add(struct net_switch *sw, int fd, uint16_t tag)
{
	return (net_switch_port_add(sw, fd, tag, FREE, FREE, T0));
}

/* A frame of len bytes: MACs, ethertype, then a counting payload. */
static void
mkframe(uint8_t *f, size_t len, uint16_t type, uint8_t seed)
{
	size_t	i;

	for (i = 0; i < len; i++)
		f[i] = (uint8_t)(seed + i);
	if (len >= ETH_HLEN) {
		f[12] = (uint8_t)(type >> 8);
		f[13] = (uint8_t)(type & 0xff);
	}
}

/* Cut the trunk into segments of the sizes given, 0-terminated; -1: 0. */
static int
cut(const size_t *sizes)
{
	size_t	off = 0;
	int	n;

	for (n = 0; sizes[n] != 0; n++) {
		seg[n].iov_base = trunk + off;
		seg[n].iov_len = sizes[n] == (size_t)-1 ? 0 : sizes[n];
		off += seg[n].iov_len;
	}
	return (n);
}

/* One segment of len bytes over the trunk. */
static int
whole(size_t len)
{
	seg[0].iov_base = trunk;
	seg[0].iov_len = len;
	return (1);
}

/*
 * NET_SWITCH_SEGS segments over the trunk: a byte each, but two of five
 * that straddle the gap (10 to 14, 15 to 19), and a last one of last
 * bytes.  The first SEGS - 1 hold MANY_HEAD bytes.
 */
#define MANY_HEAD	(NET_SWITCH_SEGS - 1 + 8)
static int
many_segs(size_t last)
{
	size_t	sizes[NET_SWITCH_SEGS + 1];
	int	i;

	for (i = 0; i < NET_SWITCH_SEGS; i++)
		sizes[i] = 1;
	sizes[10] = 5;
	sizes[11] = 5;
	sizes[NET_SWITCH_SEGS - 1] = last;
	sizes[NET_SWITCH_SEGS] = 0;
	return (cut(sizes));
}

/* n segments of each bytes over the trunk. */
static int
bytes_segs(int n, size_t each)
{
	int	i;

	for (i = 0; i < n; i++) {
		seg[i].iov_base = trunk + (size_t)i * each;
		seg[i].iov_len = each;
	}
	return (n);
}

/* Fill pfd as the switch asks and let the kernel answer, no wait. */
static int
kpoll(struct net_switch *sw, struct pollfd *pfd, uint64_t now)
{
	int	to;

	to = net_switch_poll(sw, pfd, 1, now);
	(void)poll(pfd, NET_SWITCH_PORTS, 0);
	return (to);
}

static ssize_t
up(struct net_switch *sw, struct pollfd *pfd, uint64_t now)
{
	return (net_switch_up(sw, pfd, seg, whole(TMAX), now));
}

/* The slot a tag landed in. */
static int
slot_of(const struct net_switch *sw, uint16_t tag)
{
	return (sw->bytag[tag] - 1);
}

/* A trunk frame of len bytes, its TPID and TCI as given. */
static void
mktrunk(uint8_t *f, size_t len, uint16_t tpid, uint16_t tci, uint8_t seed)
{
	mkframe(f, len, ETH_P_IP, seed);
	f[12] = (uint8_t)(tpid >> 8);
	f[13] = (uint8_t)(tpid & 0xff);
	f[14] = (uint8_t)(tci >> 8);
	f[15] = (uint8_t)(tci & 0xff);
	if (len >= ETH_HLEN + NET_SWITCH_TAGLEN) {
		f[16] = ETH_P_IP >> 8;
		f[17] = ETH_P_IP & 0xff;
	}
}

/* Hand the trunk frame f to the switch as one segment. */
static void
down1(struct net_switch *sw, uint8_t *f, size_t len)
{
	seg[0].iov_base = f;
	seg[0].iov_len = len;
	net_switch_down(sw, seg, 1);
}

/* --- the pair --------------------------------------------------------- */

/* Send one byte with fd as SCM_RIGHTS from s; the sendmsg result. */
static ssize_t
send_fd(int s, int fd)
{
	struct msghdr	msg;
	struct iovec	v;
	union {
		struct cmsghdr	h;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	}		ctl;
	struct cmsghdr	*c;
	uint8_t		one = 1;

	v.iov_base = &one;
	v.iov_len = 1;
	memset(&msg, 0, sizeof(msg));
	memset(&ctl, 0, sizeof(ctl));
	msg.msg_iov = &v;
	msg.msg_iovlen = 1;
	msg.msg_control = ctl.b;
	msg.msg_controllen = sizeof(ctl.b);
	c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return (sendmsg(s, &msg, MSG_DONTWAIT));
}

/* Nothing waits on s. */
static int
empty(int s)
{
	uint8_t	b;

	errno = 0;
	return (recv(s, &b, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

/* The lowest free descriptor number (stderr is open: CHECK writes it). */
static int
lowest_free(void)
{
	int	fd;

	fd = fcntl(STDERR_FILENO, F_DUPFD, 0);
	if (fd != -1)
		close(fd);
	return (fd);
}

static void
test_pair(void)
{
	socklen_t	len;
	int		sv[2], ctl[2] = { -1, -1 };
	int		i, type, pass, on = 1, nul, ok;

	if (net_switch_pair(sv) != 0) {
		tally_check(0, "pair: made");
		return;
	}
	ok = 1;
	for (i = 0; i < 2; i++) {
		type = pass = -1;
		len = sizeof(type);
		(void)getsockopt(sv[i], SOL_SOCKET, SO_TYPE, &type, &len);
		len = sizeof(pass);
		(void)getsockopt(sv[i], SOL_SOCKET, SO_PASSRIGHTS, &pass, &len);
		if (type != SOCK_SEQPACKET || pass != 0 ||
		    (fcntl(sv[i], F_GETFD) & FD_CLOEXEC) == 0 ||
		    (fcntl(sv[i], F_GETFL) & O_NONBLOCK) != 0)
			ok = 0;
	}
	tally_check(ok,
	    "pair: SEQPACKET, close-on-exec, blocking, rights off, both");

	/* The one maker, one end off: the other still takes a descriptor. */
	if (net_rights_pair(SOCK_STREAM, NET_RIGHTS_OFF_0, ctl) == 0) {
		type = pass = -1;
		len = sizeof(type);
		(void)getsockopt(ctl[0], SOL_SOCKET, SO_TYPE, &type, &len);
		len = sizeof(pass);
		(void)getsockopt(ctl[1], SOL_SOCKET, SO_PASSRIGHTS, &pass,
		    &len);
		on = -1;
		len = sizeof(on);
		(void)getsockopt(ctl[0], SOL_SOCKET, SO_PASSRIGHTS, &on, &len);
		tally_check(type == SOCK_STREAM && on == 0 && pass == 1,
		    "pair: one end off: that end off, the other on, the type "
		    "asked");
		close(ctl[0]);
		close(ctl[1]);
		ctl[0] = ctl[1] = -1;
		on = 1;
	} else {
		tally_check(0, "pair: one end off: made");
	}

	/* The control: the same message goes over a pair with rights on. */
	nul = open("/dev/null", O_RDONLY | O_CLOEXEC);
	tally_check(nul != -1 && socketpair(AF_UNIX,
	    SOCK_SEQPACKET | SOCK_CLOEXEC,
	    0, ctl) == 0 && send_fd(ctl[0], nul) == 1,
	    "pair: the control -- a file goes over a plain pair");
	close(ctl[0]);
	close(ctl[1]);
	errno = 0;
	tally_check(send_fd(sv[0], nul) == -1 && errno == EPERM && empty(sv[1]),
	    "pair: no file into the second end (EPERM), nothing arrives");
	errno = 0;
	tally_check(send_fd(sv[1], nul) == -1 && errno == EPERM && empty(sv[0]),
	    "pair: no file into the first end (EPERM), nothing arrives");
	/* The option is the receiver's: a holder opens its end, only its. */
	(void)setsockopt(sv[1], SOL_SOCKET, SO_PASSRIGHTS, &on, sizeof(on));
	errno = 0;
	tally_check(send_fd(sv[0], nul) == 1 && send_fd(sv[1], nul) == -1 &&
	    errno == EPERM,
	    "pair: a holder that turns rights on opens its own end only");
	close(nul);
	close(sv[0]);
	close(sv[1]);
}

/*
 * A socket of the VMM's other than -R on a 3D path (net_sock_take_none,
 * vmm/main.c): its own end turned off, its peer's left; a descriptor
 * that is no socket left alone.
 */
static void
test_take_none(void)
{
	int	sv[2], p[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "take none: a pair made");
		return;
	}
	if (pipe(p) != 0) {
		tally_check(0, "take none: a pipe made");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(net_sock_rights(sv[0]) == 1 &&
	    net_sock_take_none(sv[0]) == 0 &&
	    net_sock_rights(sv[0]) == 0 && net_sock_rights(sv[1]) == 1,
	    "take none: its own end off, its peer's still on");
	errno = 0;
	tally_check(send_fd(sv[1], p[0]) == -1 && errno == EPERM &&
	    empty(sv[0]),
	    "take none: a descriptor sent to it refused (EPERM), nothing "
	    "arrives");
	tally_check(net_sock_take_none(sv[0]) == 0,
	    "take none: an end already off");
	tally_check(net_sock_take_none(p[0]) == 0 &&
	    net_sock_rights(p[0]) == -1,
	    "take none: a pipe, nothing to take");
	close(sv[0]);
	close(sv[1]);
	close(p[0]);
	close(p[1]);
}

/*
 * In a child: make a pair failing as how says (0 the first end's
 * setsockopt, 1 the second's, 2 socketpair itself on no free fd, 3 the
 * first end's setsockopt and then the close of the second end), and exit
 * 0 when the call failed with want and left sv -1 -- and, but for 3,
 * whose close only seemed to fail, nothing open.  exit, not _exit: the
 * child's coverage is kept.
 */
static int
pair_fails(int how, int want)
{
	struct rlimit	rl, keep;
	pid_t		pid;
	int		sv[2], low, status = -1, ok;

	pid = fork();
	if (pid == 0) {
		/*
		 * Run with 0 to 2 closed, the pair's two numbers could straddle
		 * one still open: fill them first.
		 */
		while ((low = open("/dev/null", O_RDWR)) != -1 &&
		    low <= STDERR_FILENO)
			continue;
		if (low != -1)
			close(low);
		low = lowest_free();
		/* The pair takes low and low + 1: both must be free. */
		ok = low != -1 && fcntl(low + 1, F_GETFD) == -1 &&
		    getrlimit(RLIMIT_NOFILE, &keep) == 0;
		if (how == 2) {
			/* The soft limit only, raised again before exit. */
			rl = keep;
			rl.rlim_cur = (rlim_t)low;
			ok = ok && setrlimit(RLIMIT_NOFILE, &rl) == 0;
		} else if (how == 3)
			ok = ok && fail_on(low, low + 1) == 0;
		else
			ok = ok && fail_on(low + how, -1) == 0;
		/* 0 is a descriptor: a failed call must leave -1, not this. */
		sv[0] = sv[1] = 0;
		errno = 0;
		ok = ok && net_switch_pair(sv) == -1 && errno == want &&
		    sv[0] == -1 && sv[1] == -1;
		if (how == 2)
			(void)setrlimit(RLIMIT_NOFILE, &keep);
		/* Both numbers the pair took, or would have, are free. */
		ok = ok && fcntl(low, F_GETFD) == -1 &&
		    (how == 3 || fcntl(low + 1, F_GETFD) == -1);
		exit(ok ? 0 : 1);
	}
	return (pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * NET_RIGHTS_SHUT_0: sv[0] shut for reading, so sv[1] cannot send; and a
 * shutdown the kernel refuses (fail_call, in a child) leaves -1 with its
 * errno, both ends -1, and nothing open.
 */
static void
test_rights_shut(void)
{
	pid_t	pid;
	int	sv[2], st, low, next;
	char	c = 'x';

	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_SHUT_0, sv) != 0) {
		tally_check(0, "shut: the pair");
		return;
	}
	tally_check(send(sv[1], &c, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == -1 &&
	    errno == EPIPE && send(sv[0], &c, 1, MSG_DONTWAIT) == 1,
	    "shut: the first end only sends; the second's send is EPIPE");
	(void)close(sv[0]);
	(void)close(sv[1]);

	(void)fflush(stderr);
	if ((pid = fork()) == 0) {
		if ((low = open("/dev/null", O_RDONLY)) == -1 ||
		    (next = open("/dev/null", O_RDONLY)) == -1)
			_exit(2);
		(void)close(low);
		(void)close(next);
		if (fail_call(SYS_shutdown, EINVAL) != 0)
			_exit(3);
		errno = 0;
		/* exit, not _exit: the coverage run counts this child. */
		exit(net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_SHUT_0,
		    sv) == -1 && errno == EINVAL && sv[0] == -1 &&
		    sv[1] == -1 && fcntl(low, F_GETFD) == -1 &&
		    fcntl(next, F_GETFD) == -1 ? 0 : 1);
	}
	tally_check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0,
	    "shut: refused: -1, its errno, nothing open");
}

static void
test_pair_fails(void)
{
	tally_check(pair_fails(0, ENOPROTOOPT),
	    "pair: the first end refuses: ENOPROTOOPT, both closed");
	tally_check(pair_fails(1, ENOPROTOOPT),
	    "pair: the second end refuses: ENOPROTOOPT, both closed");
	tally_check(pair_fails(2, EMFILE),
	    "pair: no descriptor left: EMFILE, sv -1");
	tally_check(pair_fails(3, ENOPROTOOPT),
	    "pair: a close that fails after does not change the errno");
}

/* --- ports: add, delete, close --------------------------------------- */

static void
test_add_refused(void)
{
	struct net_switch	sw;
	struct sockaddr_un	sun;
	int			sv[2], st[2], dg[2], pp[2], ud, un, ls, cl, ok;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0) {
		tally_check(0, "add: socketpair");
		return;
	}
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 0, FREE, FREE, T0) == -1 &&
	    errno == EINVAL, "add: VID 0 is reserved (EINVAL)");
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 4095, FREE, FREE,
	    T0) == -1 &&
	    errno == EINVAL, "add: VID 4095 is reserved (EINVAL)");
	errno = 0;
	tally_check(net_switch_port_add(&sw, -1, 5, FREE, FREE, T0) == -1 &&
	    errno == EINVAL, "add: fd -1 (EINVAL)");
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 5, 0, 100, T0) == -1 &&
	    errno == EINVAL, "add: rate 0: no port without a limit");
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 5, FREE + 1, FREE,
	    T0) == -1 &&
	    errno == EINVAL, "add: rate above RATE_MAX");
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 5, 100, 0, T0) == -1 &&
	    errno == EINVAL, "add: burst 0");
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 5, 100, FREE + 1,
	    T0) == -1 &&
	    errno == EINVAL, "add: burst above RATE_MAX");
	errno = 0;
	tally_check(net_switch_port_add(&sw, sv[0], 5, 1000000, 1999,
	    T0) == -1 &&
	    errno == EINVAL, "add: burst under two milliseconds of rate");
	tally_check(net_switch_port_add(&sw, sv[0], 5, 1000000, 2000, T0) == 0,
	    "add: two milliseconds of rate is enough");
	(void)net_switch_port_del(&sw, 5);	/* closes sv[0] */
	close(sv[1]);
	if (net_switch_pair(sv) != 0) {
		tally_check(0, "add: socketpair 2");
		return;
	}

	ok = pipe(pp) == 0;
	errno = 0;
	tally_check(ok && add(&sw, pp[0], 5) == -1 && errno == EINVAL,
	    "add: a pipe is not a socket (EINVAL)");
	tally_check(ok && is_open(pp[0]),
	    "add: a refused fd stays the caller's");
	if (ok) {
		close(pp[0]);
		close(pp[1]);
	}
	cl = dup(sv[0]);
	close(cl);
	errno = 0;
	tally_check(add(&sw, cl, 5) == -1 && errno == EINVAL,
	    "add: a closed fd (EINVAL)");
	/* SCM_RIGHTS off on these, so that only their type refuses them. */
	ok = socketpair(AF_UNIX, SOCK_STREAM, 0, st) == 0 &&
	    passrights_off(st[0]) == 0;
	errno = 0;
	tally_check(ok && add(&sw, st[0], 5) == -1 && errno == EINVAL,
	    "add: a stream loses frame edges (EINVAL)");
	close(st[0]);
	close(st[1]);
	ok = socketpair(AF_UNIX, SOCK_DGRAM, 0, dg) == 0 &&
	    passrights_off(dg[0]) == 0;
	errno = 0;
	tally_check(ok && add(&sw, dg[0], 5) == -1 && errno == EINVAL,
	    "add: a datagram socket (EINVAL)");
	close(dg[0]);
	close(dg[1]);
	ud = socket(AF_INET, SOCK_DGRAM, 0);
	errno = 0;
	tally_check(ud != -1 && add(&sw, ud, 5) == -1 && errno == EINVAL,
	    "add: not AF_UNIX, no SO_PASSRIGHTS (EINVAL)");
	if (ud != -1)
		close(ud);
	/* SCM_RIGHTS off, so that only the missing peer refuses these. */
	un = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	errno = 0;
	tally_check(un != -1 && passrights_off(un) == 0 && add(&sw, un,
	    5) == -1 &&
	    errno == EINVAL, "add: an unconnected socket has no peer (EINVAL)");
	if (un != -1)
		close(un);
	memset(&sun, 0, sizeof(sun));	/* autobound, an abstract name */
	sun.sun_family = AF_UNIX;
	ls = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	ok = ls != -1 && passrights_off(ls) == 0 &&
	    bind(ls, (struct sockaddr *)&sun, sizeof(sa_family_t)) == 0 &&
	    listen(ls, 1) == 0;
	errno = 0;
	tally_check(ok && add(&sw, ls, 5) == -1 && errno == EINVAL,
	    "add: a listening socket (EINVAL)");
	if (ls != -1)
		close(ls);
	net_switch_close(&sw);
	close(sv[0]);
	close(sv[1]);
}

static void
test_add(void)
{
	struct net_switch	sw;
	int			sv[2], many[NET_SWITCH_PORTS][2], d, i, ok;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0) {
		tally_check(0, "add: socketpair");
		return;
	}
	tally_check(net_switch_port_add(&sw, sv[0], BUS_NET_TAG_MAX, 1000, 100,
	    T0) == 0, "add: a connected SEQPACKET socket, VID 4094");
	i = slot_of(&sw, BUS_NET_TAG_MAX);
	tally_check(i >= 0 && sw.port[i].fd == sv[0] &&
	    sw.port[i].tokens == 100 &&
	    sw.port[i].stamp == T0, "add: the bucket starts full at now");
	errno = 0;
	tally_check(add(&sw, sv[0], 6) == -1 && errno == EEXIST,
	    "add: the same fd twice (EEXIST)");
	d = dup(sv[0]);
	errno = 0;
	tally_check(add(&sw, d, 6) == -1 && errno == EEXIST,
	    "add: a dup of a port's socket (EEXIST)");
	close(d);
	errno = 0;
	tally_check(add(&sw, sv[1], BUS_NET_TAG_MAX) == -1 && errno == EEXIST,
	    "add: the same tag twice (EEXIST)");

	/* Fill the other 31 slots, then one more. */
	ok = 1;
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		if (net_switch_pair(many[i]) != 0)
			ok = 0;
	for (i = 0; ok && i < NET_SWITCH_PORTS - 1; i++)
		if (add(&sw, many[i][0], (uint16_t)(100 + i)) != 0)
			ok = 0;
	tally_check(ok, "add: 32 ports fit");
	errno = 0;
	tally_check(ok && add(&sw, many[NET_SWITCH_PORTS - 1][0], 999) == -1 &&
	    errno == ENOSPC, "add: the 33rd (ENOSPC)");
	net_switch_close(&sw);
	for (i = 0; ok && i < NET_SWITCH_PORTS; i++)
		close(many[i][1]);
	if (ok)
		close(many[NET_SWITCH_PORTS - 1][0]);
	close(sv[1]);
}

/*
 * SCM_RIGHTS must be off before the port exists: the kernel checks at
 * send, so a file queued earlier would still arrive.  A socket with it
 * on is refused -- here with a file already waiting in it.
 */
static void
test_add_passrights(void)
{
	struct net_switch	sw;
	struct msghdr		msg;
	struct iovec		v;
	union {
		struct cmsghdr	h;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	}			ctl;
	struct cmsghdr		*c;
	uint8_t			f[60];
	int			sv[2], nul;

	net_switch_init(&sw);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "passrights: setup");
		return;
	}
	if ((nul = open("/dev/null", O_RDONLY | O_CLOEXEC)) == -1) {
		tally_check(0, "passrights: setup");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	mkframe(f, sizeof(f), ETH_P_IP, 1);
	v.iov_base = f;
	v.iov_len = sizeof(f);
	memset(&msg, 0, sizeof(msg));
	memset(&ctl, 0, sizeof(ctl));
	msg.msg_iov = &v;
	msg.msg_iovlen = 1;
	msg.msg_control = ctl.b;
	msg.msg_controllen = sizeof(ctl.b);
	c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &nul, sizeof(int));
	errno = 0;
	tally_check(sendmsg(sv[1], &msg, 0) == (ssize_t)sizeof(f) &&
	    add(&sw, sv[0], 5) == -1 && errno == EINVAL && is_open(sv[0]),
	    "add: SCM_RIGHTS not off, a file queued: refused (EINVAL)");
	close(nul);
	close(sv[0]);
	close(sv[1]);
}

static void
test_del_close(void)
{
	struct net_switch	sw;
	int			a[2], b[2], i, all;

	net_switch_init(&sw);
	if (net_switch_pair(a) != 0 || net_switch_pair(b) != 0 ||
	    add(&sw, a[0], 7) != 0 || add(&sw, b[0], 8) != 0) {
		tally_check(0, "del: setup");
		return;
	}
	errno = 0;
	tally_check(net_switch_port_del(&sw, 5000) == -1 && errno == ENOENT,
	    "del: a tag past 4094 (ENOENT)");
	errno = 0;
	tally_check(net_switch_port_del(&sw, 9) == -1 && errno == ENOENT,
	    "del: a tag no port has (ENOENT)");
	tally_check(net_switch_port_del(&sw, 7) == 0 && !is_open(a[0]) &&
	    sw.bytag[7] == 0, "del: closes the fd, forgets the tag");
	tally_check(add(&sw, a[1], 7) == 0, "del: the tag is free again");
	net_switch_close(&sw);
	all = !is_open(a[1]) && !is_open(b[0]);
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		if (sw.port[i].fd != -1)
			all = 0;
	for (i = 0; i < NET_SWITCH_VIDS; i++)
		if (sw.bytag[i] != 0)
			all = 0;
	tally_check(all, "close: every port closed, every slot free");
	close(b[1]);
}

/* --- port to trunk ---------------------------------------------------- */

static void
test_up_dst(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64], got[64];
	int			sv[2];

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 || add(&sw, sv[0], 10) != 0) {
		tally_check(0, "up dst: setup");
		return;
	}
	mkframe(f, 60, ETH_P_IP, 1);
	(void)send(sv[1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	errno = 0;
	tally_check(net_switch_up(&sw, pfd, seg, 0, T0) == -1 &&
	    errno == EINVAL,
	    "up: a chain of no segments (EINVAL)");
	errno = 0;
	tally_check(net_switch_up(&sw, pfd, seg, -1, T0) == -1 &&
	    errno == EINVAL,
	    "up: a chain of -1 segments (EINVAL)");
	errno = 0;
	tally_check(net_switch_up(&sw, pfd, seg, bytes_segs(NET_SWITCH_SEGS + 1,
	    2),
	    T0) == -1 && errno == EINVAL,
	    "up: SEGS + 1 segments, room enough: refused by count (EINVAL)");
	errno = 0;
	tally_check(net_switch_up(&sw, pfd, seg, whole(TMAX - 1), T0) == -1 &&
	    errno == EINVAL, "up: a chain under TRUNK_MAX (EINVAL)");
	tally_check(recv(sv[0], got, sizeof(got), MSG_DONTWAIT) == 60,
	    "up: a refused chain took no frame");
	net_switch_close(&sw);
	close(sv[1]);
}

static void
test_up_frame(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[FMAX], want[TMAX];
	size_t			odd[] = { 5, (size_t)-1, 7, 2, 1, 1, 2000, 0 };
	ssize_t			n;
	int			sv[2], to, s;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 || add(&sw, sv[0], 0x123) != 0) {
		tally_check(0, "up: setup");
		return;
	}
	s = slot_of(&sw, 0x123);
	to = net_switch_poll(&sw, pfd, 1, T0);
	tally_check(to == -1 && pfd[s].fd == sv[0] &&
	    pfd[s].events == (POLLIN | POLLRDHUP) &&
	    pfd[(s + 1) % NET_SWITCH_PORTS].fd == -1,
	    "poll: a live port asks for POLLIN, a free slot is fd -1");
	tally_check(up(&sw, pfd, T0) == 0, "up: nothing ready is 0");

	mkframe(f, 60, ETH_P_IP, 3);
	(void)send(sv[1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	memset(trunk, 0xee, sizeof(trunk));
	n = up(&sw, pfd, T0);
	memcpy(want, f, 12);
	want[12] = 0x81;
	want[13] = 0x00;
	want[14] = 0x01;
	want[15] = 0x23;
	memcpy(want + 16, f + 12, 48);
	tally_check(n == 64 && memcmp(trunk, want, 64) == 0,
	    "up: MACs, 8100 + tag, then the rest");
	tally_check(sw.port[s].st.up_frames == 1 &&
	    sw.port[s].st.up_bytes == 60,
	    "up: counted untagged");

	/* The smallest frame: the MACs and an ethertype. */
	mkframe(f, ETH_HLEN, ETH_P_IP, 4);
	(void)send(sv[1], f, ETH_HLEN, 0);
	kpoll(&sw, pfd, T0);
	tally_check(up(&sw, pfd, T0) == ETH_HLEN + NET_SWITCH_TAGLEN &&
	    sw.port[s].st.up_bad == 0, "up: an ETH_HLEN frame goes");

	/* The gap exactly a run of segments, a zero-length one among them. */
	mkframe(f, 100, 0x86dd, 9);
	(void)send(sv[1], f, 100, 0);
	kpoll(&sw, pfd, T0);
	memset(trunk, 0xee, sizeof(trunk));
	n = net_switch_up(&sw, pfd, seg, cut(odd), T0);
	memcpy(want, f, 12);
	memcpy(want + 16, f + 12, 88);
	tally_check(n == 104 && memcmp(trunk, want, 12) == 0 &&
	    memcmp(trunk + 16, want + 16, 88) == 0,
	    "up: the gap spans whole segments");

	/* SEGS segments, the gap cutting two of them. */
	(void)send(sv[1], f, 100, 0);
	kpoll(&sw, pfd, T0);
	memset(trunk, 0xee, sizeof(trunk));
	n = net_switch_up(&sw, pfd, seg, many_segs(600), T0);
	tally_check(n == 104 && memcmp(trunk, want, 12) == 0 &&
	    trunk[12] == 0x81 && trunk[13] == 0x00 && trunk[14] == 0x01 &&
	    trunk[15] == 0x23 && memcmp(trunk + 16, want + 16, 88) == 0,
	    "up: SEGS segments, the gap cutting two");

	/* The largest frame fits exactly. */
	mkframe(f, FMAX, ETH_P_IP, 5);
	(void)send(sv[1], f, FMAX, 0);
	kpoll(&sw, pfd, T0);
	n = up(&sw, pfd, T0);
	tally_check(n == TMAX && memcmp(trunk + 16, f + 12, FMAX - 12) == 0,
	    "up: an ETH_FRAME_LEN frame fills TRUNK_MAX");
	net_switch_close(&sw);
	close(sv[1]);
}

/*
 * Send one message, poll, serve over cnt segments of seg: a drop is a
 * 0, the port's revents cleared, the port up, and one more up_bad.
 */
static int
drop_one(struct net_switch *sw, int fd, int s, const void *buf, size_t len,
    int cnt)
{
	struct pollfd	pfd[NET_SWITCH_PORTS];
	uint64_t	before = sw->port[s].st.up_bad;
	ssize_t		n;

	(void)send(fd, buf, len, 0);
	kpoll(sw, pfd, T0);
	if (pfd[s].revents == 0)
		return (0);
	n = net_switch_up(sw, pfd, seg, cnt, T0);
	return (n == 0 && pfd[s].revents == 0 && !sw->port[s].down &&
	    sw->port[s].st.up_bad == before + 1);
}

static void
test_up_drops(void)
{
	struct net_switch	sw;
	struct msghdr		msg;
	struct iovec		v;
	union {
		struct cmsghdr	h;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	}			ctl;
	struct cmsghdr		*c;
	uint8_t			f[FMAX + 1];
	size_t			split[] = { 12, 4, 1, 1, 1600, 0 };
	int			sv[2], s, nul, on;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 || add(&sw, sv[0], 20) != 0) {
		tally_check(0, "drops: setup");
		return;
	}
	s = slot_of(&sw, 20);
	mkframe(f, ETH_HLEN - 1, 0, 1);
	tally_check(drop_one(&sw, sv[1], s, f, ETH_HLEN - 1, whole(TMAX)),
	    "up: an ETH_HLEN - 1 runt is up_bad");
	tally_check(drop_one(&sw, sv[1], s, f, 0, whole(TMAX)),
	    "up: an empty message is a runt, not EOF");
	mkframe(f, FMAX + 1, ETH_P_IP, 1);
	tally_check(drop_one(&sw, sv[1], s, f, FMAX + 1, whole(TMAX)),
	    "up: ETH_FRAME_LEN + 1 into a TRUNK_MAX chain: up_bad");
	tally_check(drop_one(&sw, sv[1], s, f, FMAX + 1, whole(sizeof(trunk))),
	    "up: ETH_FRAME_LEN + 1 into a larger chain: capped, up_bad");
	mkframe(f, 60, ETH_P_8021Q, 1);
	tally_check(drop_one(&sw, sv[1], s, f, 60, whole(TMAX)),
	    "up: a client 8100 tag is dropped");
	mkframe(f, 60, ETH_P_8021AD, 1);
	tally_check(drop_one(&sw, sv[1], s, f, 60, whole(TMAX)),
	    "up: a client 88a8 tag is dropped");
	mkframe(f, 60, ETH_P_QINQ1, 1);
	tally_check(drop_one(&sw, sv[1], s, f, 60, cut(split)),
	    "up: a 9100 tag, its ethertype split in two, is dropped");
	/* Credentials are control data too: MSG_CTRUNC, dropped. */
	on = 1;
	(void)setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
	mkframe(f, 60, ETH_P_IP, 1);
	tally_check(drop_one(&sw, sv[1], s, f, 60, whole(TMAX)),
	    "up: a frame with control data (SO_PASSCRED) is dropped");
	on = 0;
	(void)setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
	tally_check(sw.port[s].st.up_frames == 0,
	    "up: no drop reached the trunk");

	/* A descriptor never crosses: the client's own send fails. */
	v.iov_base = f;
	v.iov_len = 60;
	memset(&msg, 0, sizeof(msg));
	memset(&ctl, 0, sizeof(ctl));
	msg.msg_iov = &v;
	msg.msg_iovlen = 1;
	msg.msg_control = ctl.b;
	msg.msg_controllen = sizeof(ctl.b);
	c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	nul = open("/dev/null", O_RDONLY | O_CLOEXEC);
	memcpy(CMSG_DATA(c), &nul, sizeof(int));
	errno = 0;
	tally_check(nul != -1 && sendmsg(sv[1], &msg, 0) == -1 &&
	    errno == EPERM,
	    "up: SCM_RIGHTS to a port fails at the client (EPERM)");
	if (nul != -1)
		close(nul);
	net_switch_close(&sw);
	close(sv[1]);
}

/* Every frame received costs tokens, dropped or not; EFAULT's does not. */
static void
test_up_charge(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[FMAX + 100];
	int64_t			t0;
	unsigned		next;
	int			sv[2], s;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 ||
	    net_switch_port_add(&sw, sv[0], 25, 1000, 10000, T0) != 0) {
		tally_check(0, "charge: setup");
		return;
	}
	s = slot_of(&sw, 25);
	t0 = sw.port[s].tokens;
	mkframe(f, 13, 0, 1);
	tally_check(drop_one(&sw, sv[1], s, f, 13, whole(TMAX)) &&
	    sw.port[s].tokens == t0 - NET_SWITCH_CHARGE_MIN,
	    "charge: a runt costs CHARGE_MIN");
	mkframe(f, sizeof(f), ETH_P_IP, 1);
	tally_check(drop_one(&sw, sv[1], s, f, sizeof(f), whole(TMAX)) &&
	    sw.port[s].tokens == t0 - NET_SWITCH_CHARGE_MIN - FMAX,
	    "charge: an oversize frame costs ETH_FRAME_LEN");

	t0 = sw.port[s].tokens;
	next = sw.next;
	mkframe(f, 60, ETH_P_IP, 1);
	(void)send(sv[1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	seg[0].iov_base = (void *)8;	/* never mapped */
	seg[0].iov_len = TMAX;
	errno = 0;
	tally_check(net_switch_up(&sw, pfd, seg, 1, T0) == -1 &&
	    errno == EFAULT,
	    "up: a chain the kernel cannot write is EFAULT");
	tally_check(sw.port[s].st.up_bad == 3 && !sw.port[s].down &&
	    pfd[s].revents == 0 && sw.port[s].tokens == t0,
	    "up: EFAULT's frame is counted, and costs the client nothing");
	tally_check(sw.next == next,
	    "up: EFAULT serves no one: the round stays");
	net_switch_close(&sw);
	close(sv[1]);
}

/* EOF is the peer shut down with nothing left, asked at the read. */
static void
test_up_gone(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	int			a[2], b[2], c[2], d[2], sa, sb, sc, sd, i;

	net_switch_init(&sw);
	if (net_switch_pair(a) != 0 || net_switch_pair(b) != 0 ||
	    net_switch_pair(c) != 0 || net_switch_pair(d) != 0 ||
	    add(&sw, a[0], 30) != 0 || add(&sw, b[0], 31) != 0 ||
	    add(&sw, c[0], 32) != 0 || add(&sw, d[0], 33) != 0) {
		tally_check(0, "gone: setup");
		return;
	}
	sa = slot_of(&sw, 30);
	sb = slot_of(&sw, 31);
	sc = slot_of(&sw, 32);
	sd = slot_of(&sw, 33);

	/* EOF: the peer is closed everywhere. */
	close(a[1]);
	kpoll(&sw, pfd, T0);
	tally_check(pfd[sa].revents != 0 && up(&sw, pfd, T0) == 0 &&
	    sw.port[sa].down && sw.port[sa].st.up_bad == 0,
	    "up: EOF takes a port down, not a runt");

	/*
	 * An empty message, three frames, then SHUT_WR: the empty one is a
	 * runt, the frames all go, and only then is it EOF.
	 */
	mkframe(f, 60, ETH_P_IP, 1);
	(void)send(b[1], f, 0, 0);
	for (i = 0; i < 3; i++)
		(void)send(b[1], f, 60, 0);
	shutdown(b[1], SHUT_WR);
	for (i = 0; i < 5; i++) {
		kpoll(&sw, pfd, T0);
		(void)up(&sw, pfd, T0);
	}
	tally_check(sw.port[sb].st.up_bad == 1 &&
	    sw.port[sb].st.up_frames == 3 &&
	    sw.port[sb].down,
	    "up: an empty message before SHUT_WR loses no frame after it");

	/* EOF after the poll: asked at the read, not from the poll. */
	(void)send(d[1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	tally_check(up(&sw, pfd, T0) == 64, "gone: the frame before the close");
	close(d[1]);
	tally_check(pfd[sd].revents != 0 && up(&sw, pfd, T0) == 0 &&
	    sw.port[sd].down && sw.port[sd].st.up_bad == 0,
	    "up: a close after the poll is EOF, not a runt");

	/*
	 * ECONNRESET: the peer leaves with a frame it never read.  Send
	 * it one down the trunk, then close it.
	 */
	mktrunk(f, 64, ETH_P_8021Q, 32, 1);
	down1(&sw, f, 64);
	close(c[1]);
	kpoll(&sw, pfd, T0);
	tally_check(pfd[sc].revents != 0 && up(&sw, pfd, T0) == 0 &&
	    sw.port[sc].down && sw.port[sc].st.up_bad == 0,
	    "up: ECONNRESET takes a port down");
	tally_check(net_switch_poll(&sw, pfd, 1, T0) == -1 &&
	    pfd[sa].fd == -1 &&
	    pfd[sb].fd == -1 && pfd[sc].fd == -1 && pfd[sd].fd == -1,
	    "poll: a down port is fd -1, never woken");

	/* A frame for a down port whose peer still reads: not sent. */
	mktrunk(f, 64, ETH_P_8021Q, 31, 1);
	down1(&sw, f, 64);
	errno = 0;
	tally_check(sw.port[sb].st.down_err == 1 &&
	    recv(b[1], f, sizeof(f), MSG_DONTWAIT) == -1 && errno == EAGAIN,
	    "down: a down port gets nothing, down_err");
	net_switch_close(&sw);
	close(b[1]);
}

static void
test_up_stale(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	int			a[2], b[2], sa, sb, fd;

	net_switch_init(&sw);
	if (net_switch_pair(a) != 0 || net_switch_pair(b) != 0 ||
	    add(&sw, a[0], 40) != 0) {
		tally_check(0, "stale: setup");
		return;
	}
	sa = slot_of(&sw, 40);
	mkframe(f, 60, ETH_P_IP, 1);
	(void)send(a[1], f, 60, 0);

	/* Freed after the poll: the slot is empty. */
	kpoll(&sw, pfd, T0);
	fd = dup(a[0]);
	tally_check(pfd[sa].revents != 0 && net_switch_port_del(&sw, 40) == 0 &&
	    up(&sw, pfd, T0) == 0 && pfd[sa].revents == 0,
	    "up: a slot freed since poll is skipped");

	/* Taken again after the poll, by the very same fd number. */
	tally_check(dup2(fd, a[0]) == a[0] && add(&sw, a[0], 40) == 0,
	    "stale: the port back");
	close(fd);
	kpoll(&sw, pfd, T0);
	(void)send(b[1], f, 60, 0);	/* the new port has a frame waiting */
	tally_check(pfd[sa].revents != 0 && net_switch_port_del(&sw, 40) == 0 &&
	    dup2(b[0], a[0]) == a[0] && add(&sw, a[0], 41) == 0 &&
	    slot_of(&sw, 41) == sa && pfd[sa].fd == a[0] &&
	    up(&sw, pfd, T0) == 0 && pfd[sa].revents == 0 &&
	    sw.port[sa].st.up_frames == 0 &&
	    recv(a[0], f, sizeof(f), MSG_DONTWAIT | MSG_PEEK) == 60,
	    "up: a slot reused since poll, same fd number, is not read");
	(void)net_switch_port_del(&sw, 41);
	close(b[0]);
	close(b[1]);

	/* Down after the poll: a send down the trunk found its peer gone. */
	if (net_switch_pair(b) != 0 || add(&sw, b[0], 42) != 0) {
		tally_check(0, "stale: setup 2");
		return;
	}
	sb = slot_of(&sw, 42);
	(void)send(b[1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	close(b[1]);
	mktrunk(f, 64, ETH_P_8021Q, 42, 1);
	down1(&sw, f, 64);
	tally_check(pfd[sb].revents != 0 && sw.port[sb].down &&
	    up(&sw, pfd, T0) == 0 && sw.port[sb].st.up_frames == 0,
	    "up: a slot down since poll is skipped");
	net_switch_close(&sw);

	/* Ready by poll, empty by recv: EAGAIN clears it, the port stays. */
	if (net_switch_pair(b) != 0 || add(&sw, b[0], 43) != 0) {
		tally_check(0, "stale: setup 3");
		return;
	}
	sb = slot_of(&sw, 43);
	(void)net_switch_poll(&sw, pfd, 1, T0);
	pfd[sb].revents = POLLIN;
	tally_check(up(&sw, pfd, T0) == 0 && pfd[sb].revents == 0 &&
	    !sw.port[sb].down, "up: EAGAIN clears revents, the port stays up");
	close(b[1]);
	net_switch_close(&sw);
	close(a[1]);
}

static void
test_round_robin(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	uint16_t		got[6], want[6] = { 61, 62, 63, 61, 62, 63 };
	int			sv[3][2], i, j, ok = 1;

	net_switch_init(&sw);
	for (i = 0; i < 3; i++) {
		if (net_switch_pair(sv[i]) != 0 ||
		    add(&sw, sv[i][0], (uint16_t)(61 + i)) != 0) {
			tally_check(0, "rr: setup");
			return;
		}
		for (j = 0; j < 2; j++) {
			mkframe(f, 60, ETH_P_IP, (uint8_t)i);
			(void)send(sv[i][1], f, 60, 0);
		}
	}
	for (i = 0; i < 6; i++) {
		kpoll(&sw, pfd, T0);
		if (up(&sw, pfd, T0) != 64)
			ok = 0;
		got[i] = (uint16_t)((trunk[14] << 8 | trunk[15]) &
		    (NET_SWITCH_VIDS - 1));
	}
	tally_check(ok && memcmp(got, want, sizeof(got)) == 0,
	    "up: round robin, one frame a port a turn");

	/*
	 * A drop does not move the round: a runt in the first slot, frames
	 * in the next two -- one call serves the second slot, not the third.
	 */
	sw.next = 0;
	mkframe(f, ETH_HLEN - 1, 0, 1);
	(void)send(sv[0][1], f, ETH_HLEN - 1, 0);
	mkframe(f, 60, ETH_P_IP, 1);
	(void)send(sv[1][1], f, 60, 0);
	(void)send(sv[2][1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	tally_check(slot_of(&sw, 61) == 0 && up(&sw, pfd, T0) == 64 &&
	    ((trunk[14] << 8 | trunk[15]) & (NET_SWITCH_VIDS - 1)) == 62,
	    "up: a dropped frame does not move the round past the next port");
	net_switch_close(&sw);
	for (i = 0; i < 3; i++)
		close(sv[i][1]);
}

/* --- the token bucket ------------------------------------------------- */

static void
test_rate(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	uint64_t		t = T0;
	int			a[2], b[2], sa, sb, i;

	net_switch_init(&sw);
	/* 1000 bytes a second, 100 at once. */
	if (net_switch_pair(a) != 0 || net_switch_pair(b) != 0 ||
	    net_switch_port_add(&sw, a[0], 70, 1000, 100, t) != 0) {
		tally_check(0, "rate: setup");
		return;
	}
	sa = slot_of(&sw, 70);
	mkframe(f, 60, ETH_P_IP, 1);
	for (i = 0; i < 3; i++)
		(void)send(a[1], f, 60, 0);

	kpoll(&sw, pfd, t);
	tally_check(up(&sw, pfd, t) == 64 && sw.port[sa].tokens == 36,
	    "rate: a 60-byte frame costs 64 (CHARGE_MIN)");
	kpoll(&sw, pfd, t);
	tally_check(up(&sw, pfd, t) == 64 && sw.port[sa].tokens == -28,
	    "rate: any tokens let a frame through, into debt");

	/* 29 bytes owed at 1000 B/s: 29 ms. */
	tally_check(net_switch_poll(&sw, pfd, 1, t) == 29 && pfd[sa].fd == -1,
	    "rate: a starved port is fd -1, the timeout its debt");
	tally_check(net_switch_poll(&sw, pfd, 0, t) == -1 && pfd[sa].fd == -1,
	    "poll: no chain posted, nothing polled, no timeout");

	/* Half a byte of time adds nothing and keeps the stamp. */
	(void)net_switch_poll(&sw, pfd, 1, t + MS / 2);
	tally_check(sw.port[sa].tokens == -28 && sw.port[sa].stamp == T0,
	    "rate: a fraction of a token waits for the next");
	tally_check(net_switch_poll(&sw, pfd, 1, T0 - MS) == 29 &&
	    sw.port[sa].tokens == -28 && sw.port[sa].stamp == T0,
	    "rate: time going back refills nothing, the wait stays 29 ms");

	t = T0 + 29 * MS;
	kpoll(&sw, pfd, t);
	tally_check(sw.port[sa].tokens == 1 && pfd[sa].fd == a[0],
	    "rate: the debt paid, the port is polled again");

	/* Nearly full: the bucket caps at burst, the stamp is now. */
	sw.port[sa].tokens = 95;
	(void)net_switch_poll(&sw, pfd, 1, t + 10 * MS);
	tally_check(sw.port[sa].tokens == 100 &&
	    sw.port[sa].stamp == t + 10 * MS,
	    "rate: the bucket caps at burst");
	/*
	 * The clamp is the time a full refill takes from the deepest debt:
	 * (burst + ETH_FRAME_LEN) / rate, 1.614 s.  A second is under it,
	 * so the debt is paid only in part.
	 */
	t += 10 * MS;
	sw.port[sa].tokens = -1513;
	(void)net_switch_poll(&sw, pfd, 1, t + SEC);
	tally_check(sw.port[sa].tokens == -513,
	    "rate: a second from -1513 at 1000 B/s is -513, not full");
	/* A long idle: the clamp fills it without the multiply. */
	t += 1000000 * SEC;
	sw.port[sa].tokens = -1513;
	(void)net_switch_poll(&sw, pfd, 1, t);
	tally_check(sw.port[sa].tokens == 100 && sw.port[sa].stamp == t,
	    "rate: a long idle fills the bucket");

	/* The soonest of two starved ports sets the timeout. */
	if (net_switch_port_add(&sw, b[0], 71, 1000, 100, t) != 0) {
		tally_check(0, "rate: setup 2");
		return;
	}
	sb = slot_of(&sw, 71);
	sw.port[sa].tokens = -9;	/* 10 ms */
	sw.port[sb].tokens = -4;	/* 5 ms */
	tally_check(sa < sb && net_switch_poll(&sw, pfd, 1, t) == 5,
	    "rate: the soonest starved port sets the timeout");
	sw.port[sa].tokens = -2;	/* 3 ms */
	tally_check(net_switch_poll(&sw, pfd, 1, t) == 3,
	    "rate: whichever slot comes first");
	net_switch_close(&sw);
	close(a[1]);
	close(b[1]);
}

/* Exactly 0 tokens is spent: not polled, not served, and it waits. */
static void
test_rate_zero(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	int			sv[2], s;

	net_switch_init(&sw);
	/* 3000 bytes a second, 64 at once: one frame spends it all. */
	if (net_switch_pair(sv) != 0 ||
	    net_switch_port_add(&sw, sv[0], 76, 3000, 64, T0) != 0) {
		tally_check(0, "zero: setup");
		return;
	}
	s = slot_of(&sw, 76);
	mkframe(f, 60, ETH_P_IP, 1);
	(void)send(sv[1], f, 60, 0);
	(void)send(sv[1], f, 60, 0);
	kpoll(&sw, pfd, T0);
	tally_check(up(&sw, pfd, T0) == 64 && sw.port[s].tokens == 0,
	    "zero: one frame spends the bucket to exactly 0");
	tally_check(pfd[s].revents != 0 && up(&sw, pfd, T0) == 0 &&
	    pfd[s].revents == 0 && sw.port[s].st.up_frames == 1,
	    "zero: up at 0 tokens sends nothing (spent since the poll)");
	/* One token at 3000 B/s is a third of a ms: the timeout is 1. */
	tally_check(net_switch_poll(&sw, pfd, 1, T0) == 1 && pfd[s].fd == -1,
	    "zero: at 0 tokens poll waits, under a ms rounds up to 1");
	net_switch_close(&sw);
	close(sv[1]);

	/* 29 bytes owed at 1500 B/s: 19.33 ms, rounded up to 20. */
	if (net_switch_pair(sv) != 0 ||
	    net_switch_port_add(&sw, sv[0], 77, 1500, 100, T0) != 0) {
		tally_check(0, "zero: setup 2");
		return;
	}
	s = slot_of(&sw, 77);
	sw.port[s].tokens = -28;
	tally_check(net_switch_poll(&sw, pfd, 1, T0) == 20,
	    "rate: 19.33 ms rounds up to 20");
	net_switch_close(&sw);
	close(sv[1]);

	/*
	 * A rate that does not divide a second: at 3 B/s a token takes
	 * 333333333.3 ns.  At 0 tokens, 333333333 ns on, the wait is a
	 * nanosecond, never 0 -- 0 would read as no timeout, and spin.
	 */
	if (net_switch_pair(sv) != 0 ||
	    net_switch_port_add(&sw, sv[0], 79, 3, 64, T0) != 0) {
		tally_check(0, "zero: setup 4");
		return;
	}
	s = slot_of(&sw, 79);
	sw.port[s].tokens = 0;
	tally_check(net_switch_poll(&sw, pfd, 1, T0 + 333333333) == 1 &&
	    sw.port[s].tokens == 0, "rate: at 3 B/s the last nanosecond waits");
	net_switch_close(&sw);
	close(sv[1]);

	/*
	 * The wait counts from the stamp: 29 bytes at 100 B/s is 290 ms
	 * from it, and 9 ms later -- too little for a token -- 281 are left.
	 */
	if (net_switch_pair(sv) != 0 ||
	    net_switch_port_add(&sw, sv[0], 78, 100, 100, T0) != 0) {
		tally_check(0, "zero: setup 3");
		return;
	}
	s = slot_of(&sw, 78);
	sw.port[s].tokens = -28;
	tally_check(net_switch_poll(&sw, pfd, 1, T0 + 9 * MS) == 281 &&
	    sw.port[s].stamp == T0, "rate: the wait is 290 ms from the stamp");
	net_switch_close(&sw);
	close(sv[1]);
}

/* How often the caller asks must not change the rate. */
static void
test_rate_fraction(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	int			sv[2], s, i;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 ||
	    net_switch_port_add(&sw, sv[0], 75, 1500, 100000, T0) != 0) {
		tally_check(0, "fraction: setup");
		return;
	}
	s = slot_of(&sw, 75);
	sw.port[s].tokens = 0;
	for (i = 1; i <= 1000; i++)
		(void)net_switch_poll(&sw, pfd, 1, T0 + (uint64_t)i * MS);
	tally_check(sw.port[s].tokens >= 1499 && sw.port[s].tokens <= 1500,
	    "rate: 1000 polls a ms apart at 1500 B/s give 1500 tokens");
	sw.port[s].tokens = 0;
	sw.port[s].stamp = T0;
	for (i = 1; i <= 526; i++)
		(void)net_switch_poll(&sw, pfd, 1,
		    T0 + (uint64_t)i * 1900000);
	tally_check(sw.port[s].tokens >= 1498 && sw.port[s].tokens <= 1499,
	    "rate: polls 1.9 ms apart lose nothing either");
	net_switch_close(&sw);
	close(sv[1]);

	/* The largest rate, a second unclamped: rate * dt in 64 bits. */
	if (net_switch_pair(sv) != 0 || add(&sw, sv[0], 72) != 0) {
		tally_check(0, "fraction: setup 2");
		return;
	}
	s = slot_of(&sw, 72);
	sw.port[s].tokens = -1513;
	(void)net_switch_poll(&sw, pfd, 1, T0 + SEC);
	tally_check(sw.port[s].tokens == (int64_t)FREE - 1513,
	    "rate: RATE_MAX for a second does not overflow");
	/*
	 * A long idle at RATE_MAX, 2^42 ns: unclamped, rate * dt is 2^74,
	 * which wraps to 0 and would add nothing.
	 */
	sw.port[s].tokens = -1513;
	(void)net_switch_poll(&sw, pfd, 1, sw.port[s].stamp + (1ULL << 42));
	tally_check(sw.port[s].tokens == (int64_t)FREE,
	    "rate: RATE_MAX and a long idle: the clamp fills the bucket");
	net_switch_close(&sw);
	close(sv[1]);
}

/* --- trunk to port ---------------------------------------------------- */

static void
test_down(void)
{
	struct net_switch	sw;
	uint8_t			f[TMAX + 1], got[TMAX], want[FMAX];
	uint64_t		bad;
	ssize_t			n;
	int			sv[2], s, i;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 || add(&sw, sv[0], 80) != 0) {
		tally_check(0, "down: setup");
		return;
	}
	s = slot_of(&sw, 80);
	bad = sw.trunk_bad;
	net_switch_down(&sw, seg, 0);
	net_switch_down(&sw, seg, -1);
	tally_check(sw.trunk_bad == bad + 2, "down: 0 or -1 segments: bad");
	/* SEGS + 1 one-byte segments, a good frame but for its count. */
	mktrunk(trunk, NET_SWITCH_SEGS + 1, ETH_P_8021Q, 80, 1);
	net_switch_down(&sw, seg, bytes_segs(NET_SWITCH_SEGS + 1, 1));
	tally_check(sw.trunk_bad == bad + 3 && sw.port[s].st.down_frames == 0,
	    "down: SEGS + 1 segments, a good frame: refused by count");
	bad = sw.trunk_bad;
	mktrunk(f, ETH_HLEN + NET_SWITCH_TAGLEN - 1, ETH_P_8021Q, 80, 1);
	down1(&sw, f, ETH_HLEN + NET_SWITCH_TAGLEN - 1);
	mktrunk(f, TMAX + 1, ETH_P_8021Q, 80, 1);
	down1(&sw, f, TMAX + 1);
	tally_check(sw.trunk_bad == bad + 2,
	    "down: 17 bytes, TRUNK_MAX + 1: bad");
	mktrunk(f, 64, ETH_P_8021AD, 80, 1);
	down1(&sw, f, 64);
	tally_check(sw.trunk_bad == bad + 3,
	    "down: TPID 88a8 is not ours: bad");
	mktrunk(f, 64, ETH_P_8021Q, 0, 1);
	down1(&sw, f, 64);
	mktrunk(f, 64, ETH_P_8021Q, NET_SWITCH_VIDS - 1, 1);
	down1(&sw, f, 64);
	tally_check(sw.trunk_bad == bad + 5, "down: VID 0 and 4095: bad");
	mktrunk(f, 64, ETH_P_8021Q, 81, 1);
	down1(&sw, f, 64);
	tally_check(sw.trunk_unknown == 1 && sw.port[s].st.down_frames == 0,
	    "down: a VID no port has: unknown");
	errno = 0;
	tally_check(recv(sv[1], got, sizeof(got), MSG_DONTWAIT) == -1 &&
	    errno == EAGAIN, "down: no refused frame reached a port");

	/* PCP and DEI set, the header over five segments, one empty. */
	mktrunk(f, 100, ETH_P_8021Q, 0xf000 | 80, 7);
	memcpy(want, f, 12);
	memcpy(want + 12, f + 16, 84);
	seg[0].iov_base = f;
	seg[0].iov_len = 3;
	seg[1].iov_base = f + 3;
	seg[1].iov_len = 10;
	seg[2].iov_base = f + 13;
	seg[2].iov_len = 0;
	seg[3].iov_base = f + 13;
	seg[3].iov_len = 2;
	seg[4].iov_base = f + 15;
	seg[4].iov_len = 85;
	net_switch_down(&sw, seg, 5);
	n = recv(sv[1], got, sizeof(got), MSG_DONTWAIT);
	tally_check(n == 96 && memcmp(got, want, 96) == 0,
	    "down: untagged, PCP/DEI ignored, the header gathered");
	tally_check(sw.port[s].st.down_frames == 1 &&
	    sw.port[s].st.down_bytes == 96, "down: counted untagged");

	/* SEGS segments, the tag cut out of two of them. */
	mktrunk(trunk, MANY_HEAD + 37, ETH_P_8021Q, 80, 4);
	memcpy(want, trunk, 12);
	memcpy(want + 12, trunk + 16, MANY_HEAD + 37 - 16);
	net_switch_down(&sw, seg, many_segs(37));
	n = recv(sv[1], got, sizeof(got), MSG_DONTWAIT);
	tally_check(n == MANY_HEAD + 37 - 4 && memcmp(got, want,
	    (size_t)n) == 0,
	    "down: SEGS segments, the tag cut out of two");

	/* The smallest trunk frame: MACs, tag, ethertype. */
	mktrunk(f, ETH_HLEN + NET_SWITCH_TAGLEN, ETH_P_8021Q, 80, 2);
	down1(&sw, f, ETH_HLEN + NET_SWITCH_TAGLEN);
	n = recv(sv[1], got, sizeof(got), MSG_DONTWAIT);
	tally_check(n == ETH_HLEN && memcmp(got, f, 12) == 0 && got[12] == 0x08,
	    "down: an 18-byte frame is the smallest that goes");

	/* Full: the peer never reads, so its queue fills. */
	mktrunk(f, TMAX, ETH_P_8021Q, 80, 3);
	for (i = 0; i < 100000 && sw.port[s].st.down_full == 0; i++)
		down1(&sw, f, TMAX);
	tally_check(sw.port[s].st.down_full == 1 && !sw.port[s].down,
	    "down: a full port drops, stays up");
	net_switch_close(&sw);
	close(sv[1]);
}

static void
test_down_gone(void)
{
	struct net_switch	sw;
	uint8_t			f[64];
	int			a[2], b[2], sa, sb;

	/* SIGPIPE at its default: a SEQPACKET send raises none. */
	(void)signal(SIGPIPE, SIG_DFL);
	net_switch_init(&sw);
	if (net_switch_pair(a) != 0 || net_switch_pair(b) != 0 ||
	    add(&sw, a[0], 90) != 0 || add(&sw, b[0], 91) != 0) {
		tally_check(0, "gone: setup");
		return;
	}
	sa = slot_of(&sw, 90);
	sb = slot_of(&sw, 91);
	close(a[1]);
	mktrunk(f, 64, ETH_P_8021Q, 90, 1);
	down1(&sw, f, 64);
	tally_check(sw.port[sa].down && sw.port[sa].st.down_err == 1,
	    "down: EPIPE takes the port down");
	/* The peer left a frame unread: ECONNRESET, once. */
	mktrunk(f, 64, ETH_P_8021Q, 91, 1);
	down1(&sw, f, 64);
	close(b[1]);
	down1(&sw, f, 64);
	tally_check(sw.port[sb].down && sw.port[sb].st.down_err == 1 &&
	    sw.port[sb].st.down_frames == 1,
	    "down: ECONNRESET takes the port down");
	net_switch_close(&sw);
}

/* --- the link outlives the switch ------------------------------------- */

static void
test_restart(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	int			sv[2], keep = -1, i, ok = 1;

	net_switch_init(&sw);
	if (net_switch_pair(sv) != 0 || (keep = dup(sv[0])) == -1 ||
	    add(&sw, sv[0], 95) != 0) {
		tally_check(0, "restart: setup");
		return;
	}
	for (i = 0; i < 3; i++) {
		mkframe(f, 60, ETH_P_IP, (uint8_t)i);
		(void)send(sv[1], f, 60, 0);
	}
	net_switch_close(&sw);		/* the net VM's VMM dies */
	net_switch_init(&sw);
	if (add(&sw, keep, 95) != 0)	/* the monitor's copy */
		ok = 0;
	for (i = 0; ok && i < 3; i++) {
		kpoll(&sw, pfd, T0);
		if (up(&sw, pfd, T0) != 64 || trunk[0] != (uint8_t)i)
			ok = 0;
	}
	tally_check(ok,
	    "restart: frames queued in the socket reach the new switch");
	net_switch_close(&sw);
	close(sv[1]);
}

/* --- the control socket ------------------------------------------------ */

/* No tag has a port. */
static int
no_port(const struct net_switch *sw)
{
	size_t	i;

	for (i = 0; i < NET_SWITCH_VIDS; i++)
		if (sw->bytag[i] != 0)
			return (0);
	return (1);
}

/* Send len bytes of buf with nfd descriptors in one SCM_RIGHTS from s. */
static ssize_t
raw_send(int s, const void *buf, size_t len, const int *fds, int nfd)
{
	struct msghdr	msg;
	struct iovec	v;
	union {
		struct cmsghdr	h;
		uint8_t		b[CMSG_SPACE(3 * sizeof(int))];
	}		ctl;
	struct cmsghdr	*c;

	v.iov_base = (void *)(uintptr_t)buf;
	v.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	memset(&ctl, 0, sizeof(ctl));
	msg.msg_iov = &v;
	msg.msg_iovlen = 1;
	if (nfd > 0) {
		msg.msg_control = ctl.b;
		msg.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
		c = CMSG_FIRSTHDR(&msg);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
		memcpy(CMSG_DATA(c), fds, (size_t)nfd * sizeof(int));
	}
	return (sendmsg(s, &msg, MSG_DONTWAIT));
}

static struct net_switch_ctl
rec(uint32_t op, uint32_t tag, uint64_t rate, uint64_t burst)
{
	struct net_switch_ctl	r;

	memset(&r, 0, sizeof(r));
	r.op = op;
	r.tag = tag;
	r.rate = rate;
	r.burst = burst;
	return (r);
}

/* The monitor's end m and the trunk's end t: a SEQPACKET pair. */
static int
ctl_pair(int *m, int *t)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	*m = sv[0];
	*t = sv[1];
	return (0);
}

static int
opt_on(int fd, int opt)
{
	int	on = 1;

	return (setsockopt(fd, SOL_SOCKET, opt, &on, sizeof(on)));
}

static void
test_ctl_ok(void)
{
	static const struct {
		int		 opt;
		const char	*name;
	} on[] = {
		{ SO_PASSCRED, "ctl_ok: SO_PASSCRED on: refused (EINVAL)" },
		{ SO_PASSPIDFD, "ctl_ok: SO_PASSPIDFD on: refused (EINVAL)" },
		{ SO_PASSSEC, "ctl_ok: SO_PASSSEC on: refused (EINVAL)" },
	};
	size_t	i;
	int	m, t, st[2];

	if (ctl_pair(&m, &t) != 0) {
		tally_check(0, "ctl_ok: setup");
		return;
	}
	tally_check(net_switch_ctl_ok(t) == 0,
	    "ctl_ok: a SEQPACKET pair, rights on, nothing else: taken");
	close(m);
	close(t);
	for (i = 0; i < sizeof(on) / sizeof(on[0]); i++) {
		if (ctl_pair(&m, &t) != 0 || opt_on(t, on[i].opt) != 0) {
			tally_check(0, "%s", on[i].name);
			continue;
		}
		errno = 0;
		tally_check(net_switch_ctl_ok(t) == -1 && errno == EINVAL,
		    "%s", on[i].name);
		close(m);
		close(t);
	}
	if (ctl_pair(&m, &t) != 0 || passrights_off(t) != 0) {
		tally_check(0, "ctl_ok: setup");
		return;
	}
	errno = 0;
	tally_check(net_switch_ctl_ok(t) == -1 && errno == EINVAL,
	    "ctl_ok: SO_PASSRIGHTS off: no port could come (EINVAL)");
	close(m);
	close(t);
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, st) != 0) {
		tally_check(0, "ctl_ok: setup");
		return;
	}
	errno = 0;
	tally_check(net_switch_ctl_ok(st[0]) == -1 && errno == EINVAL,
	    "ctl_ok: a stream socket: refused (EINVAL)");
	close(st[0]);
	close(st[1]);
}

static void
test_ctl_add_del(void)
{
	struct net_switch	sw;
	struct net_switch_ctl	r;
	uint32_t		tag;
	uint8_t			f[60], b[64];
	int			m, t, sv[2], fd = -1, low, free1;

	net_switch_init(&sw);
	if (ctl_pair(&m, &t) != 0 || net_switch_pair(sv) != 0) {
		tally_check(0, "ctl: setup");
		return;
	}
	tag = 7;
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EAGAIN && tag == 0, "ctl: none waiting: EAGAIN, tag 0");
	r = rec(NET_SWITCH_CTL_ADD, 1, FREE, FREE);
	tally_check(net_switch_ctl_send(m, &r, sv[0]) == 0,
	    "ctl_send: ADD sent");
	close(sv[0]);			/* the monitor's copy: the port holds */
	low = lowest_free();		/* where the port's fd lands */
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == 0 && tag == 1 &&
	    slot_of(&sw, 1) != -1, "ctl: ADD tag 1: the port is in");
	fd = sw.port[slot_of(&sw, 1)].fd;
	tally_check(fd == low && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0,
	    "ctl: the port's fd arrives close-on-exec");
	mkframe(f, sizeof(f), ETH_P_IP, 3);
	tally_check(send(sv[1], f, sizeof(f), 0) == (ssize_t)sizeof(f) &&
	    recv(fd, b, sizeof(b), MSG_DONTWAIT) == (ssize_t)sizeof(f),
	    "ctl: the port's fd is the client's peer");
	r = rec(NET_SWITCH_CTL_ADD, 1, FREE, FREE);
	tally_check(net_switch_ctl_send(m, &r, sv[1]) == 0,
	    "ctl_send: ADD again");
	free1 = lowest_free();
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EEXIST && tag == 1 && lowest_free() == free1 &&
	    is_open(sv[1]),
	    "ctl: ADD of a tag in use: EEXIST, the fd that came closed");
	r = rec(NET_SWITCH_CTL_DEL, 9, 0, 0);
	tally_check(net_switch_ctl_send(m, &r, -1) == 0, "ctl_send: DEL sent");
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == ENOENT && tag == 9,
	    "ctl: DEL of a tag with no port: ENOENT, tag named");
	r = rec(NET_SWITCH_CTL_DEL, 1, 0, 0);
	(void)net_switch_ctl_send(m, &r, -1);
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == 0 && tag == 1 &&
	    slot_of(&sw, 1) == -1 && !is_open(fd),
	    "ctl: DEL tag 1: the port is out, its fd closed");
	tally_check(lowest_free() == low, "ctl: nothing leaked");
	close(sv[1]);
	close(m);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == ENOTCONN && tag == 0,
	    "ctl: the monitor closed its end: ENOTCONN");
	close(t);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EBADF,
	    "ctl: a recvmsg error passes through");
	net_switch_close(&sw);
}

/*
 * RATE: a port's new rate and burst, its tokens kept up to the burst; a
 * tag with no port ENOENT, a rate port_add refuses EINVAL.
 */
static void
test_ctl_rate(void)
{
	struct net_switch	sw;
	struct net_switch_ctl	r;
	struct net_switch_port	*p;
	uint32_t		tag;
	int			m, t, sv[2];

	net_switch_init(&sw);
	if (ctl_pair(&m, &t) != 0 || net_switch_pair(sv) != 0) {
		tally_check(0, "ctl rate: setup");
		return;
	}
	r = rec(NET_SWITCH_CTL_ADD, 1, FREE, FREE);
	(void)net_switch_ctl_send(m, &r, sv[0]);
	close(sv[0]);
	(void)net_switch_ctl(&sw, t, T0, &tag);
	r = rec(NET_SWITCH_CTL_RATE, 1, 312500000,
	    NET_SWITCH_BURST(312500000));
	(void)net_switch_ctl_send(m, &r, -1);
	p = slot_of(&sw, 1) != -1 ? &sw.port[slot_of(&sw, 1)] : NULL;
	tally_check(net_switch_ctl(&sw, t, T0 + 1, &tag) == 0 && tag == 1 &&
	    p != NULL && p->rate == 312500000 &&
	    p->burst == NET_SWITCH_BURST(312500000) &&
	    p->tokens == (int64_t)NET_SWITCH_BURST(312500000),
	    "ctl: RATE tag 1: its rate and burst, its full bucket cut to it");
	r = rec(NET_SWITCH_CTL_RATE, 9, FREE, FREE);
	(void)net_switch_ctl_send(m, &r, -1);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == ENOENT && tag == 9,
	    "ctl: RATE of a tag with no port: ENOENT, tag named");
	r = rec(NET_SWITCH_CTL_RATE, 1, 0, 0);
	(void)net_switch_ctl_send(m, &r, -1);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EINVAL && p->rate == 312500000,
	    "ctl: RATE 0: EINVAL, the port's rate as it was");
	r = rec(NET_SWITCH_CTL_RATE, 1, FREE, FREE);
	(void)net_switch_ctl_send(m, &r, -1);
	tally_check(net_switch_ctl(&sw, t, T0 + 1, &tag) == 0 &&
	    p->rate == FREE && p->tokens ==
	    (int64_t)NET_SWITCH_BURST(312500000),
	    "ctl: RATE up: its tokens as they were, the bucket fills");
	close(sv[1]);
	close(m);
	close(t);
	net_switch_close(&sw);
}

/* Send what the case says, read it, and want EPROTO with no fd left. */
static void
proto(const char *name, const void *buf, size_t len, int nfd)
{
	struct net_switch	sw;
	uint32_t		tag;
	int			m, t, nul[3], i, low, ok = 1;

	net_switch_init(&sw);
	if (ctl_pair(&m, &t) != 0) {
		tally_check(0, "%s", name);
		return;
	}
	for (i = 0; i < nfd; i++)
		if ((nul[i] = open("/dev/null", O_RDONLY | O_CLOEXEC)) == -1)
			ok = 0;
	ok = ok && raw_send(m, buf, len, nul, nfd) == (ssize_t)len;
	for (i = 0; i < nfd; i++)
		close(nul[i]);
	low = lowest_free();
	errno = 0;
	tally_check(ok && net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EPROTO && lowest_free() == low && no_port(&sw) &&
	    empty(t), "%s", name);
	close(m);
	close(t);
}

static void
test_ctl_proto(void)
{
	struct net_switch_ctl	r;
	uint8_t			big[sizeof(r) + 1];

	r = rec(NET_SWITCH_CTL_ADD, 5, FREE, FREE);
	proto("ctl: 23 bytes: EPROTO, the fd closed", &r, sizeof(r) - 1, 1);
	memset(big, 0, sizeof(big));
	memcpy(big, &r, sizeof(r));
	proto("ctl: 25 bytes (MSG_TRUNC): EPROTO, the fd closed", big,
	    sizeof(big), 1);
	proto("ctl: three fds (MSG_CTRUNC): EPROTO, the two that came closed",
	    &r, sizeof(r), 3);
	proto("ctl: ADD with no fd: EPROTO", &r, sizeof(r), 0);
	proto("ctl: ADD with two fds: EPROTO, both closed", &r, sizeof(r), 2);
	r = rec(NET_SWITCH_CTL_ADD, BUS_NET_TAG_MAX + 1, FREE, FREE);
	proto("ctl: ADD tag 4095: EPROTO, the fd closed", &r, sizeof(r), 1);
	r = rec(NET_SWITCH_CTL_ADD, 0, FREE, FREE);
	proto("ctl: ADD tag 0: EPROTO, the fd closed", &r, sizeof(r), 1);
	r = rec(NET_SWITCH_CTL_DEL, 0, 0, 0);
	proto("ctl: DEL tag 0: EPROTO", &r, sizeof(r), 0);
	proto("ctl: an empty record, the monitor still there: EPROTO",
	    &r, 0, 0);
	r = rec(NET_SWITCH_CTL_ADD, 65537, FREE, FREE);
	proto("ctl: ADD tag 65537 (1 in 16 bits): EPROTO, the fd closed",
	    &r, sizeof(r), 1);
	r = rec(NET_SWITCH_CTL_DEL, 5, 0, 0);
	proto("ctl: DEL with an fd: EPROTO, the fd closed", &r, sizeof(r), 1);
	r = rec(NET_SWITCH_CTL_DEL, 5, 1, 0);
	proto("ctl: DEL with a rate: EPROTO", &r, sizeof(r), 0);
	r = rec(NET_SWITCH_CTL_DEL, 5, 0, 1);
	proto("ctl: DEL with a burst: EPROTO", &r, sizeof(r), 0);
	r = rec(0, 5, 0, 0);
	proto("ctl: op 0: EPROTO", &r, sizeof(r), 0);
	r = rec(NET_SWITCH_CTL_RATE, 5, FREE, FREE);
	proto("ctl: RATE with an fd: EPROTO, the fd closed", &r, sizeof(r), 1);
	r = rec(7, 5, FREE, FREE);
	proto("ctl: op 7, none: EPROTO, the fd closed", &r, sizeof(r), 1);
	/* 3 and 4, the uplink's carrier once, are ops no more. */
	r = rec(3, 0, 0, 0);
	proto("ctl: op 3, not used: EPROTO", &r, sizeof(r), 0);
	r = rec(4, 0, 0, 0);
	proto("ctl: op 4, not used, with an fd: EPROTO, the fd closed", &r,
	    sizeof(r), 1);
	proto("ctl: an empty message with an fd: EPROTO, the fd closed",
	    &r, 0, 1);
}

/* A tag past 16 bits does not reach port 1 by narrowing. */
static void
test_ctl_narrow(void)
{
	struct net_switch	sw;
	struct net_switch_ctl	r;
	uint32_t		tag;
	int			m, t, sv[2];

	net_switch_init(&sw);
	if (ctl_pair(&m, &t) != 0 || net_switch_pair(sv) != 0 ||
	    add(&sw, sv[0], 1) != 0) {
		tally_check(0, "ctl narrow: setup");
		return;
	}
	r = rec(NET_SWITCH_CTL_DEL, 65537, 0, 0);
	(void)net_switch_ctl_send(m, &r, -1);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EPROTO && tag == 65537 && slot_of(&sw, 1) != -1 &&
	    is_open(sv[0]),
	    "ctl: DEL tag 65537 leaves port 1 in place");
	net_switch_close(&sw);
	close(sv[1]);
	close(m);
	close(t);
}

/* A control message other than SCM_RIGHTS, first in line: EPROTO. */
static void
test_ctl_cmsg(void)
{
	struct net_switch	sw;
	struct net_switch_ctl	r;
	uint32_t		tag;
	int			m, t, nul, low;

	net_switch_init(&sw);
	r = rec(NET_SWITCH_CTL_DEL, 5, 0, 0);
	if (ctl_pair(&m, &t) != 0 || opt_on(t, SO_PASSCRED) != 0) {
		tally_check(0, "ctl cmsg: setup");
		return;
	}
	(void)net_switch_ctl_send(m, &r, -1);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EPROTO,
	    "ctl: SCM_CREDENTIALS (SO_PASSCRED on): EPROTO");
	close(m);
	close(t);
	/* SO_PASSPIDFD, no port fd: the pidfd alone, whole. */
	if (ctl_pair(&m, &t) != 0 || opt_on(t, SO_PASSPIDFD) != 0) {
		tally_check(0, "ctl cmsg: setup");
		return;
	}
	(void)net_switch_ctl_send(m, &r, -1);
	low = lowest_free();
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EPROTO && lowest_free() == low,
	    "ctl: SCM_PIDFD (SO_PASSPIDFD on): EPROTO, the pidfd closed");
	close(m);
	close(t);
	/*
	 * SO_PASSPIDFD with the port's fd: the rights come first and fill
	 * the buffer; the pidfd does not fit (MSG_CTRUNC).
	 */
	r = rec(NET_SWITCH_CTL_ADD, 5, FREE, FREE);
	if (ctl_pair(&m, &t) != 0 || opt_on(t, SO_PASSPIDFD) != 0 ||
	    (nul = open("/dev/null", O_RDONLY | O_CLOEXEC)) == -1) {
		tally_check(0, "ctl cmsg: setup");
		return;
	}
	(void)net_switch_ctl_send(m, &r, nul);
	close(nul);
	low = lowest_free();
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EPROTO && lowest_free() == low && no_port(&sw),
	    "ctl: ADD and a pidfd (MSG_CTRUNC): EPROTO, what came closed");
	close(m);
	close(t);
}

static void
test_ctl_send(void)
{
	struct net_switch_ctl	r;
	struct sigaction	sa, old;
	int			m, t, n, fds[3];

	r = rec(NET_SWITCH_CTL_DEL, 5, 0, 0);
	if (ctl_pair(&m, &t) != 0) {
		tally_check(0, "ctl_send: setup");
		return;
	}
	for (n = 0; n < 100000 && net_switch_ctl_send(m, &r, -1) == 0; n++)
		;
	tally_check(n > 0 && n < 100000 && errno == EAGAIN,
	    "ctl_send: a trunk that stopped reading: EAGAIN, never blocks");
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;	/* SIGPIPE would end the test */
	(void)sigaction(SIGPIPE, &sa, &old);
	close(t);
	errno = 0;
	tally_check(net_switch_ctl_send(m, &r, -1) == -1 && errno == ECONNRESET,
	    "ctl_send: a trunk gone with records unread: ECONNRESET");
	close(m);
	if (ctl_pair(&m, &t) != 0) {
		tally_check(0, "ctl_send: setup");
		return;
	}
	close(t);
	errno = 0;
	tally_check(net_switch_ctl_send(m, &r, -1) == -1 && errno == EPIPE,
	    "ctl_send: a gone trunk: EPIPE, no SIGPIPE");
	(void)sigaction(SIGPIPE, &old, NULL);
	close(m);
	/* More descriptors than a record's control space holds: none sent. */
	fds[0] = fds[1] = fds[2] = 0;
	errno = 0;
	tally_check(net_rec_send_fds(-1, &r, sizeof(r), fds, 3) == -1 &&
	    errno == EINVAL && net_rec_send_fds(-1, &r, sizeof(r), fds, -1) ==
	    -1 && errno == EINVAL,
	    "rec_send_fds: three descriptors, or fewer than none: EINVAL");
}


/* --- a container's tap ----------------------------------------------- */

/*
 * The tap rows run in a user namespace and a netns of their own: its root
 * holds CAP_NET_ADMIN there, so a plain user makes taps, and the host's
 * links are never touched.  IPv6 off first, so the kernel sends nothing
 * of its own (RS, DAD, MLD) out a tap that goes up.
 */
static int
tap_world(void)
{
	static const char	*ip6[] = {
		"/proc/sys/net/ipv6/conf/all/disable_ipv6",
		"/proc/sys/net/ipv6/conf/default/disable_ipv6"
	};
	size_t			 i;
	int			 fd;

	if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0)
		return (-1);
	for (i = 0; i < sizeof(ip6) / sizeof(ip6[0]); i++)
		if ((fd = open(ip6[i], O_WRONLY | O_CLOEXEC)) != -1) {
			(void)!write(fd, "1\n", 2);
			(void)close(fd);
		}
	return (0);
}

/* A tap named name, as the monitor opens one: its fd, or -1. */
static int
tap_open(const char *name)
{
	struct ifreq	ifr;
	int		fd;

	if ((fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC)) == -1)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_TUN_EXCL;
	if (ioctl(fd, TUNSETIFF, &ifr) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* A link's flags (up or down) or MTU set: 0, or -1. */
static int
tap_link(const char *name, int up, int mtu)
{
	struct ifreq	ifr;
	int		s, rv = -1;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	if (mtu > 0) {
		ifr.ifr_mtu = mtu;
		rv = ioctl(s, SIOCSIFMTU, &ifr);
	} else if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
		if (up)
			ifr.ifr_flags |= IFF_UP;
		else
			ifr.ifr_flags &= ~IFF_UP;
		rv = ioctl(s, SIOCSIFFLAGS, &ifr);
	}
	(void)close(s);
	return (rv);
}

/* A link deleted by name over rtnetlink, acked: 0, or -1. */
static int
tap_del(const char *name)
{
	struct {
		struct nlmsghdr		h;
		struct ifinfomsg	i;
		struct rtattr		a;
		char			n[IFNAMSIZ];
	}			req;
	struct {
		struct nlmsghdr		h;
		struct nlmsgerr		e;
	}			ack;
	int			s, rv = -1;

	if ((s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = RTM_DELLINK;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.i.ifi_family = AF_UNSPEC;
	req.a.rta_type = IFLA_IFNAME;
	req.a.rta_len = (unsigned short)RTA_LENGTH(IFNAMSIZ);
	(void)strlcpy(req.n, name, sizeof(req.n));
	if (send(s, &req, sizeof(req), 0) == (ssize_t)sizeof(req) &&
	    recv(s, &ack, sizeof(ack), 0) >= (ssize_t)sizeof(ack.h) &&
	    ack.h.nlmsg_type == NLMSG_ERROR && ack.e.error == 0)
		rv = 0;
	(void)close(s);
	return (rv);
}

/*
 * The container's side of a tap, a packet socket on it: what it sends
 * goes out the tap to its reader, the switch; what the switch writes is
 * what it hears.  Its fd, or -1.
 */
static int
tap_peer(const char *name)
{
	struct sockaddr_ll	sll;
	int			s;

	if ((s = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    htons(ETH_P_ALL))) == -1)
		return (-1);
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	if ((sll.sll_ifindex = (int)if_nametoindex(name)) == 0 ||
	    bind(s, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
		(void)close(s);
		return (-1);
	}
	return (s);
}

/* An incoming frame on the peer (not its own sends), into b: its size. */
static ssize_t
tap_heard(int s, uint8_t *b, size_t len)
{
	struct sockaddr_ll	from;
	socklen_t		fl;
	ssize_t			n;
	int			i;

	for (i = 0; i < 100; i++) {
		fl = sizeof(from);
		n = recvfrom(s, b, len, 0, (struct sockaddr *)&from, &fl);
		if (n >= 0 && from.sll_pkttype != PACKET_OUTGOING)
			return (n);
		/* A link that went down leaves ENETDOWN once: not the end. */
		if (n == -1 && errno != EAGAIN && errno != ENETDOWN)
			return (-1);
		if (n == -1)
			(void)poll(NULL, 0, 10);
	}
	return (-1);
}

/* Poll the switch's ports until the kernel answers, bounded. */
static ssize_t
tap_up(struct net_switch *sw, struct pollfd *pfd)
{
	ssize_t	n;
	int	i;

	for (i = 0; i < 100; i++) {
		(void)net_switch_poll(sw, pfd, 1, T0);
		(void)poll(pfd, NET_SWITCH_PORTS, 10);
		if ((n = net_switch_up(sw, pfd, seg, whole(TMAX), T0)) != 0)
			return (n);
	}
	return (0);
}

static void
test_tap_add(void)
{
	struct net_switch	sw;
	int			a, b, d, sv[2], nul, fuse, ok;

	net_switch_init(&sw);
	a = tap_open("swmc2");
	b = tap_open("swmc3");
	tally_check(a != -1 && b != -1,
	    "tap: two taps made, in the test's netns");
	tally_check(net_switch_tap_add(&sw, a, 2, FREE, FREE, T0) == 0 &&
	    net_switch_tap_add(&sw, b, 3, FREE, FREE, T0) == 0 &&
	    sw.port[slot_of(&sw, 2)].tap && sw.port[slot_of(&sw, 3)].tap,
	    "tap: two taps, every tun fd the one inode, both ports");
	errno = 0;
	d = dup(a);
	ok = net_switch_tap_add(&sw, d, 2, FREE, FREE, T0) == -1 &&
	    errno == EEXIST;
	tally_check(ok, "tap: a second port on a tag in use: EEXIST");
	if (d != -1)
		close(d);
	nul = open("/dev/null", O_RDWR | O_CLOEXEC);
	fuse = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	ok = net_switch_pair(sv) == 0;
	errno = 0;
	ok = ok && net_switch_tap_add(&sw, sv[0], 4, FREE, FREE, T0) == -1 &&
	    errno == EINVAL;
	errno = 0;
	ok = ok && net_switch_tap_add(&sw, nul, 4, FREE, FREE, T0) == -1 &&
	    errno == EINVAL;
	errno = 0;
	ok = ok && fuse != -1 &&
	    net_switch_tap_add(&sw, fuse, 4, FREE, FREE, T0) == -1 &&
	    errno == EINVAL;
	errno = 0;
	ok = ok && net_switch_tap_add(&sw, -1, 4, FREE, FREE, T0) == -1 &&
	    errno == EINVAL;
	errno = 0;
	ok = ok && net_switch_tap_add(&sw, a, 0, FREE, FREE, T0) == -1 &&
	    errno == EINVAL;
	tally_check(ok,
	    "tap: a socket, /dev/null, 10:229 (fuse), no fd, a bad tag: "
	    "EINVAL");
	errno = 0;
	d = dup(a);
	tally_check(net_switch_port_add(&sw, d, 4, FREE, FREE, T0) == -1 &&
	    errno == EINVAL, "tap: a tap as a socket port: EINVAL");
	if (d != -1)
		close(d);
	tally_check(net_switch_port_add(&sw, sv[0], 4, FREE, FREE, T0) == 0 &&
	    !sw.port[slot_of(&sw, 4)].tap,
	    "tap: a socket port beside taps: added, a socket");
	close(sv[1]);
	close(nul);
	if (fuse != -1)
		close(fuse);
	net_switch_close(&sw);
}

static void
test_tap_frames(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[2000], g[2100];
	int			fd, peer = -1, s;
	ssize_t			n;

	net_switch_init(&sw);
	if ((fd = tap_open("swmc5")) == -1 || tap_link("swmc5", 1, 0) != 0 ||
	    (peer = tap_peer("swmc5")) == -1 ||
	    net_switch_tap_add(&sw, fd, 5, FREE, FREE, T0) != 0) {
		tally_check(0, "tap frames: setup");
		if (fd != -1)
			close(fd);
		if (peer != -1)
			close(peer);
		return;
	}
	s = slot_of(&sw, 5);
	/* Up: the container sends; the switch reads it tagged. */
	mkframe(f, 100, 0x88b5, 1);
	memset(f, 0xff, ETH_ALEN);
	n = send(peer, f, 100, 0);
	tally_check(n == 100 && tap_up(&sw, pfd) == 104 && trunk[12] == 0x81 &&
	    trunk[13] == 0x00 && trunk[15] == 5 &&
	    memcmp(trunk + 16, f + 12, 88) == 0,
	    "tap up: the container's frame, tagged with its port");
	/* A frame past ETH_FRAME_LEN: read whole into the sink, dropped. */
	(void)tap_link("swmc5", 0, 9000);
	mkframe(f, 1600, 0x88b5, 2);
	memset(f, 0xff, ETH_ALEN);
	(void)send(peer, f, 1600, 0);
	mkframe(f, 80, 0x88b5, 3);
	memset(f, 0xff, ETH_ALEN);
	(void)send(peer, f, 80, 0);
	n = tap_up(&sw, pfd);
	tally_check(n == 84 && trunk[16] == f[12] &&
	    sw.port[s].st.up_bad == 1 &&
	    !sw.port[s].down,
	    "tap up: a frame too big dropped, counted; the next whole");
	/* Down: the switch writes; the container hears it, untagged. */
	mktrunk(g, 120, ETH_P_8021Q, 5, 4);
	memset(g, 0xff, ETH_ALEN);
	down1(&sw, g, 120);
	n = tap_heard(peer, f, sizeof(f));
	tally_check(n == 116 && memcmp(f, g, 12) == 0 &&
	    memcmp(f + 12, g + 16, 104) == 0 && sw.port[s].st.down_frames == 1,
	    "tap down: the net VM's frame, its tag taken off");
	/* Down to a tap that is down: EIO, dropped, the port kept. */
	(void)tap_link("swmc5", 0, 0);
	down1(&sw, g, 120);
	tally_check(sw.port[s].st.down_full == 1 &&
	    sw.port[s].st.down_err == 0 &&
	    !sw.port[s].down,
	    "tap down: a tap down takes nothing (EIO): dropped, kept");
	(void)tap_link("swmc5", 1, 0);
	down1(&sw, g, 120);
	tally_check(tap_heard(peer, f, sizeof(f)) == 116 &&
	    sw.port[s].st.down_frames == 2, "tap down: up again, frames pass");
	close(peer);
	net_switch_close(&sw);
}

/* The device unregistered under the switch: POLLERR, then EBADFD. */
static void
test_tap_gone(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			g[120];
	int			fd, s, i, err = 0;

	net_switch_init(&sw);
	if ((fd = tap_open("swmc6")) == -1)
		s = -1;
	else if (net_switch_tap_add(&sw, fd, 6, FREE, FREE, T0) != 0) {
		close(fd);
		s = -1;
	} else if ((s = slot_of(&sw, 6)) >= 0 && tap_del("swmc6") != 0)
		s = -1;
	if (s < 0) {
		tally_check(0, "tap gone: setup");
		net_switch_close(&sw);
		return;
	}
	for (i = 0; i < 100 && !sw.port[s].down; i++) {
		(void)net_switch_poll(&sw, pfd, 1, T0);
		(void)poll(pfd, NET_SWITCH_PORTS, 10);
		err |= (pfd[s].revents & POLLERR) != 0;
		(void)net_switch_up(&sw, pfd, seg, whole(TMAX), T0);
	}
	tally_check(err && sw.port[s].down,
	    "tap gone: its device unregistered, POLLERR: the port down");
	sw.port[s].down = 0;		/* as if the poll had not come yet */
	mktrunk(g, sizeof(g), ETH_P_8021Q, 6, 7);
	down1(&sw, g, sizeof(g));
	tally_check(sw.port[s].down && sw.port[s].st.down_err == 1,
	    "tap gone: a write, EBADFD: the port down, counted");
	net_switch_close(&sw);
}

/* A trunk restart: frames queued in a tap reach the new switch. */
static void
test_tap_restart(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	uint8_t			f[64];
	int			fd, keep = -1, peer = -1, i, ok = 1;

	net_switch_init(&sw);
	if ((fd = tap_open("swmc7")) == -1 || (keep = dup(fd)) == -1 ||
	    tap_link("swmc7", 1, 0) != 0 || (peer = tap_peer("swmc7")) == -1 ||
	    net_switch_tap_add(&sw, fd, 7, FREE, FREE, T0) != 0) {
		tally_check(0, "tap restart: setup");
		if (fd != -1)
			close(fd);
		if (keep != -1)
			close(keep);
		if (peer != -1)
			close(peer);
		return;
	}
	for (i = 0; i < 3; i++) {
		mkframe(f, 64, 0x88b5, (uint8_t)(10 + i));
		memset(f, 0xff, ETH_ALEN);
		(void)send(peer, f, 64, 0);
	}
	net_switch_close(&sw);		/* the net VM's VMM dies */
	net_switch_init(&sw);
	if (net_switch_tap_add(&sw, keep, 7, FREE, FREE, T0) != 0) {
		close(keep);
		ok = 0;
	}
	for (i = 0; ok && i < 3; i++)
		if (tap_up(&sw, pfd) != 68 || trunk[16] != 0x88)
			ok = 0;
	tally_check(ok,
	    "tap restart: frames queued in the tap reach the new switch "
	    "through the monitor's fd");
	close(peer);
	net_switch_close(&sw);
}

/* ADD_TAP on the control socket: a tap taken; a socket refused. */
static void
test_tap_ctl(void)
{
	struct net_switch	sw;
	struct net_switch_ctl	r;
	uint32_t		tag;
	int			m, t, fd, sv[2], free1;

	net_switch_init(&sw);
	if (ctl_pair(&m, &t) != 0 || (fd = tap_open("swmc8")) == -1 ||
	    net_switch_pair(sv) != 0) {
		tally_check(0, "tap ctl: setup");
		return;
	}
	r = rec(NET_SWITCH_CTL_ADD_TAP, 8, FREE, FREE);
	tally_check(net_switch_ctl_send(m, &r, fd) == 0 &&
	    net_switch_ctl(&sw, t, T0, &tag) == 0 && tag == 8 &&
	    sw.port[slot_of(&sw, 8)].tap, "tap ctl: ADD_TAP: the tap a port");
	close(fd);
	r = rec(NET_SWITCH_CTL_ADD_TAP, 9, FREE, FREE);
	(void)net_switch_ctl_send(m, &r, sv[0]);
	free1 = lowest_free();
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EINVAL && lowest_free() == free1 && slot_of(&sw, 9) == -1,
	    "tap ctl: ADD_TAP of a socket: EINVAL, the fd that came closed");
	r = rec(NET_SWITCH_CTL_ADD_TAP, 9, FREE, FREE);
	(void)net_switch_ctl_send(m, &r, -1);
	errno = 0;
	tally_check(net_switch_ctl(&sw, t, T0, &tag) == -1 &&
	    errno == EPROTO, "tap ctl: ADD_TAP with no fd: EPROTO");
	close(sv[0]);
	close(sv[1]);
	close(m);
	close(t);
	net_switch_close(&sw);
}

static void
test_tap(void)
{
	if (tap_world() != 0) {
		tally_check(0,
		    "tap: a user namespace and a netns of the test's own "
		    "(unprivileged user namespaces off?)");
		return;
	}
	test_tap_add();
	test_tap_frames();
	test_tap_gone();
	test_tap_restart();
	test_tap_ctl();
}

int
main(void)
{
	tally_plan(192);
	fprintf(stderr, "=== net_switch ===\n");
	test_pair();
	test_take_none();
	test_pair_fails();
	test_rights_shut();
	test_add_refused();
	test_add();
	test_add_passrights();
	test_del_close();
	test_up_dst();
	test_up_frame();
	test_up_drops();
	test_up_charge();
	test_up_gone();
	test_up_stale();
	test_round_robin();
	test_rate();
	test_rate_zero();
	test_rate_fraction();
	test_down();
	test_down_gone();
	test_restart();
	test_ctl_ok();
	test_ctl_add_del();
	test_ctl_rate();
	test_ctl_proto();
	test_ctl_narrow();
	test_ctl_cmsg();
	test_ctl_send();
	test_tap();		/* last: it leaves for a netns of its own */
	return (tally_done());
}
