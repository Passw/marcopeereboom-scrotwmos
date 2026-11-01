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
 * test_vgfx_trunk -- the gfx VM's trunk on the VMM's side
 * (vmm/vgfx_trunk.c), on real sockets and a fake clock.
 *
 * The test is the monitor on the control socket, each client's VMM on
 * its port's other end, and the gfx VM on the trunk: what vgt_up writes
 * is what the gfx VM would read, and what the test feeds vgt_down is
 * what it would write.  The trunk's rx chains are three segments of one
 * buffer, so every record is written across them.  The clock is the
 * test's, so the buckets are proved to the byte (doc/design-gfx-vm.md,
 * decision 20).  The last case is the gfx VM's VMM's filter: setsockopt
 * kills it.
 */

#include "vmm/vmm.h"
#include "vmm/vgpu_trunk.h"
#include "vmm/virtio_mmio.h"
#include "lib/libsession/net_switch.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEG		16384		/* an rx segment: three hold a record */
#define NS		1000000000ULL


static struct vgt_trunk	t;
static int		mon = -1, ctl = -1;	/* -W: monitor's, VMM's */
static uint8_t		rx[3 * SEG];		/* the gfx VM's rx chains */
static struct iovec	dst[3];
static uint64_t		now = 1000 * NS;
static uint32_t		add_cpu;	/* the next ADD's cpu.max */

/* vm_halt is the VMM's; the filter's file needs none of it here. */
int	vmm_halt;

/* A fresh trunk and control socket, the bucket as given. */
static void
fresh(uint64_t rate, uint64_t burst)
{
	int	sv[2];

	if (ctl != -1) {
		vgt_close(&t);
		(void)close(mon);
		(void)close(ctl);
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	mon = sv[0];
	ctl = sv[1];
	vgt_init(&t, rate, burst);
	dst[0].iov_base = rx;
	dst[0].iov_len = SEG;
	dst[1].iov_base = rx + SEG;
	dst[1].iov_len = SEG;
	dst[2].iov_base = rx + 2 * SEG;
	dst[2].iov_len = SEG;
}

/* A port's pair as the monitor makes it: neither end takes one. */
static void
port_pair(int sv[2])
{
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_BOTH, sv) != 0)
		err(1, "net_rights_pair");
}

/*
 * The monitor's ADD of slot with wire (and frame, or -1), its own copies
 * closed after, and the VMM's take of it: vgt_ctl's answer, errno in
 * *e.
 */
static int
add(uint32_t slot, uint64_t ram, int wire, int frame, int *e)
{
	struct vgt_ctl	rec;
	uint32_t	got;
	int		rv;

	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_ADD;
	rec.slot = slot;
	rec.ram = ram;
	rec.cpu = add_cpu;
	if (vgt_ctl_send(mon, &rec, wire, frame) != 0)
		err(1, "vgt_ctl_send");
	if (wire != -1)
		(void)close(wire);
	if (frame != -1)
		(void)close(frame);
	errno = 0;
	rv = vgt_ctl(&t, ctl, now, &got);
	*e = errno;
	return (rv);
}

static int
del(uint32_t slot, int *e)
{
	struct vgt_ctl	rec;
	uint32_t	got;
	int		rv;

	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_DEL;
	rec.slot = slot;
	if (vgt_ctl_send(mon, &rec, -1, -1) != 0)
		err(1, "vgt_ctl_send");
	errno = 0;
	rv = vgt_ctl(&t, ctl, now, &got);
	*e = errno;
	return (rv);
}

/* A client port added in slot: the client's end, or -1. */
static int
client(uint32_t slot)
{
	int	sv[2], e;

	port_pair(sv);
	if (add(slot, 1ULL << 30, sv[0], -1, &e) != 0) {
		(void)close(sv[1]);
		return (-1);
	}
	return (sv[1]);
}

/* Whether the VMM closed its end: the client sees the hang-up. */
static int
hung(int fd)
{
	struct pollfd	p;

	p.fd = fd;
	p.events = POLLIN;
	p.revents = 0;
	return (poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
}

/* The bytes queued on fd, unread. */
static int
queued(int fd)
{
	int	n = 0;

	(void)ioctl(fd, FIONREAD, &n);
	return (n);
}

/*
 * One turn of the trunk's io thread: the ports polled as vgt_poll asks
 * (ready: the trunk has room), then one record into rx.  Its length, 0
 * for none; *to the poll's timeout.
 */
static ssize_t
turn(int ready, int *to)
{
	struct pollfd	pfd[GFXVM_SLOTS];
	int		t_o;

	if (vgt_pending(&t))
		return (vgt_up(&t, pfd, dst, 3, now));
	t_o = vgt_poll(&t, pfd, ready, now);
	if (to != NULL)
		*to = t_o;
	(void)poll(pfd, GFXVM_SLOTS, 0);
	return (vgt_up(&t, pfd, dst, 3, now));
}

/* The record in rx: its header, and its message's first bytes. */
static void
rec_hdr(struct vgt_hdr *h, void *m, size_t len)
{
	memcpy(h, rx, sizeof(*h));
	memcpy(m, rx + sizeof(*h), len);
}

static void
fence_msg(struct vgw_fence *f, uint32_t type, uint64_t fence)
{
	memset(f, 0, sizeof(*f));
	f->hdr.type = type;
	f->hdr.len = sizeof(*f);
	f->hdr.seq = fence;
	f->ctx = 1;
	f->ring = 0;
	f->fence = fence;
}

/* The gfx VM writes one record: chan, tag, the message. */
static int
down(uint32_t chan, uint32_t tag, const void *m, uint32_t len)
{
	uint8_t		buf[sizeof(struct vgt_hdr) + VGT_MSG_MAX];
	struct vgt_hdr	h;

	h.word = VGT_WORD(chan, tag);
	h.len = len;
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), m, len);
	return (vgt_down(&t, buf, sizeof(h) + len, 0));
}

static void
test_add(void)
{
	struct vgt_hdr	h;
	struct vgt_add	a;
	int		sv[2], sv2[2], p[2], e, fds[3], cnt;
	ssize_t		n;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);

	/* A seqpacket end that takes none: the port; the ADD owed first. */
	add_cpu = 150;
	port_pair(sv);
	tally_check(add(1, 1ULL << 30, sv[0], -1, &e) == 0 && vgt_pending(&t),
	    "add: a seqpacket end that takes none is a port, its ADD owed");
	n = turn(1, NULL);
	rec_hdr(&h, &a, sizeof(a));
	tally_check(n == (ssize_t)(sizeof(h) + sizeof(a)) &&
	    h.word == VGT_WORD(VGT_CHAN_TRUNK, 0) && h.len == sizeof(a) &&
	    vgt_check((uint8_t *)&a, sizeof(a)) == VGT_ADD && a.slot == 1 &&
	    a.ram == 1ULL << 30 && a.cpu == 150 && !vgt_pending(&t),
	    "add: the ADD goes to the gfx VM, tag 0 of slot 1, the RAM and "
	    "the cpu.max");
	add_cpu = 0;
	(void)close(sv[1]);

	/* An end that takes descriptors: refused, closed. */
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(add(2, 1, sv[0], -1, &e) == -1 && e == EINVAL &&
	    hung(sv[1]),
	    "add: an end that takes descriptors is refused and closed");
	(void)close(sv[1]);

	/* A stream socket, a pipe: refused. */
	if (net_rights_pair(SOCK_STREAM, NET_RIGHTS_OFF_BOTH, sv) != 0)
		err(1, "net_rights_pair");
	tally_check(add(2, 1, sv[0], -1, &e) == -1 && e == EINVAL,
	    "add: a stream socket is refused");
	(void)close(sv[1]);
	if (pipe(p) != 0)
		err(1, "pipe");
	tally_check(add(2, 1, p[0], -1, &e) == -1 && e == EINVAL,
	    "add: a pipe is refused");
	(void)close(p[1]);

	/* Two copies of one socket, wire and frame: refused, both closed. */
	port_pair(sv);
	tally_check(add(2, 1, sv[0], dup(sv[0]), &e) == -1 && e == EINVAL &&
	    hung(sv[1]),
	    "add: two copies of one socket are refused, both closed");
	(void)close(sv[1]);

	/*
	 * A frame channel end, the compositor's channel: taken with the
	 * port, and closed with it at the DEL.
	 */
	port_pair(sv);
	port_pair(sv2);
	tally_check(add(2, 1, sv[0], sv2[0], &e) == 0 && t.port[1].live &&
	    t.port[1].cfd != -1 && del(2, &e) == 0 && t.port[1].cfd == -1 &&
	    hung(sv[1]) && hung(sv2[1]),
	    "add: a frame channel end taken with its port, closed at its DEL");
	(void)close(sv[1]);
	(void)close(sv2[1]);
	while (vgt_pending(&t))
		(void)turn(0, NULL);

	/* A socket that is a port already, by another descriptor. */
	port_pair(sv);
	tally_check(add(2, 1, dup(t.port[0].fd), -1, &e) == -1 && e == EINVAL,
	    "add: a port's socket, dup'd, is refused for a second slot");
	(void)close(sv[0]);
	(void)close(sv[1]);

	/* Three descriptors: the third cut by the kernel, refused. */
	port_pair(sv);
	{
		union {
			struct cmsghdr	h;
			char		b[CMSG_SPACE(3 * sizeof(int))];
		} cm;
		struct vgt_ctl	rec;
		struct msghdr	msg;
		struct iovec	iov;
		uint32_t	slot;

		memset(&rec, 0, sizeof(rec));
		rec.op = VGT_CTL_ADD;
		rec.slot = 2;
		rec.ram = 1;
		fds[0] = sv[0];
		fds[1] = dup(sv[0]);
		fds[2] = dup(sv[0]);
		iov.iov_base = &rec;
		iov.iov_len = sizeof(rec);
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		memset(&cm, 0, sizeof(cm));
		cm.h.cmsg_level = SOL_SOCKET;
		cm.h.cmsg_type = SCM_RIGHTS;
		cm.h.cmsg_len = CMSG_LEN(3 * sizeof(int));
		memcpy(CMSG_DATA(&cm.h), fds, sizeof(fds));
		msg.msg_control = cm.b;
		msg.msg_controllen = sizeof(cm.b);
		if (sendmsg(mon, &msg, 0) == -1)
			err(1, "sendmsg");
		for (cnt = 0; cnt < 3; cnt++)
			(void)close(fds[cnt]);
		errno = 0;
		tally_check(vgt_ctl(&t, ctl, now, &slot) == -1 &&
		    errno == EINVAL &&
		    hung(sv[1]) && !t.port[1].live,
		    "add: three descriptors are refused, none kept");
	}
	(void)close(sv[1]);

	/* The record's fields. */
	port_pair(sv);
	tally_check(add(0, 1, dup(sv[0]), -1, &e) == -1 && e == EINVAL,
	    "add: slot 0 is refused");
	tally_check(add(GFXVM_SLOTS + 1, 1, dup(sv[0]), -1, &e) == -1 &&
	    e == EINVAL, "add: a slot past GFXVM_SLOTS is refused");
	tally_check(add(2, 0, dup(sv[0]), -1, &e) == -1 && e == EINVAL,
	    "add: a RAM of 0 is refused");
	add_cpu = GFXVM_CPU_MAX_PCT + 1;
	tally_check(add(2, 1, dup(sv[0]), -1, &e) == -1 && e == EINVAL,
	    "add: a cpu.max past GFXVM_CPU_MAX_PCT is refused");
	add_cpu = 0;
	tally_check(add(1, 1, dup(sv[0]), -1, &e) == -1 && e == EEXIST,
	    "add: a slot in use is refused");
	tally_check(add(2, 1, -1, -1, &e) == -1 && e == EPROTO,
	    "add: an ADD with no descriptor is another shape");
	tally_check(del(3, &e) == -1 && e == ENOENT,
	    "del: a slot not in use is refused");
	{
		struct vgt_ctl	rec;
		uint32_t	slot;

		memset(&rec, 0, sizeof(rec));
		rec.op = VGT_CTL_DEL;
		rec.slot = 1;
		if (vgt_ctl_send(mon, &rec, dup(sv[0]), -1) != 0)
			err(1, "vgt_ctl_send");
		errno = 0;
		tally_check(vgt_ctl(&t, ctl, now, &slot) == -1 &&
		    errno == EPROTO &&
		    t.port[0].live,
		    "del: a DEL with a descriptor is another shape");
		if (send(mon, &rec, sizeof(rec) - 1, 0) == -1)
			err(1, "send");
		errno = 0;
		tally_check(vgt_ctl(&t, ctl, now, &slot) == -1 &&
		    errno == EPROTO,
		    "ctl: a record of another length is another shape");
		rec.op = 9;
		if (send(mon, &rec, sizeof(rec), 0) == -1)
			err(1, "send");
		errno = 0;
		tally_check(vgt_ctl(&t, ctl, now, &slot) == -1 &&
		    errno == EPROTO,
		    "ctl: an op unknown is another shape");
		errno = 0;
		tally_check(vgt_ctl(&t, ctl, now, &slot) == -1 &&
		    errno == EAGAIN,
		    "ctl: none waiting is EAGAIN");
		(void)close(mon);
		mon = open("/dev/null", O_RDONLY);
		errno = 0;
		tally_check(vgt_ctl(&t, ctl, now, &slot) == -1 &&
		    errno == ENOTCONN, "ctl: the monitor gone is ENOTCONN");
	}
	(void)close(sv[0]);
	(void)close(sv[1]);
}

static void
test_records(void)
{
	struct vgw_fence	f, g;
	struct vgt_hdr		h;
	uint8_t			piece[sizeof(struct vgw_submit) + 20000];
	struct vgw_submit	s;
	int			c1, c2;
	ssize_t			n;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	c1 = client(1);
	c2 = client(2);
	while (turn(1, NULL) > 0)
		continue;	/* the two ADDs */

	fence_msg(&f, VGW_FENCE, 7);
	if (send(c1, &f, sizeof(f), 0) != sizeof(f))
		err(1, "send");
	n = turn(1, NULL);
	rec_hdr(&h, &g, sizeof(g));
	tally_check(n == (ssize_t)(sizeof(h) + sizeof(f)) &&
	    h.word == VGT_WORD(VGT_CHAN_WIRE, 0) && h.len == sizeof(f) &&
	    memcmp(&f, &g, sizeof(f)) == 0,
	    "up: a client's FENCE goes on the trunk whole, with its tag");

	/* A piece across all three segments, its bytes whole. */
	memset(&s, 0, sizeof(s));
	s.hdr.type = VGW_SUBMIT;
	s.hdr.len = sizeof(piece);
	s.ctx = 1;
	s.total = 20000;
	s.size = 20000;
	memcpy(piece, &s, sizeof(s));
	for (n = 0; n < 20000; n++)
		piece[sizeof(s) + (size_t)n] = (uint8_t)(n * 7);
	if (send(c2, piece, sizeof(piece), 0) != sizeof(piece))
		err(1, "send");
	n = turn(1, NULL);
	memcpy(&h, rx, sizeof(h));
	tally_check(n == (ssize_t)(sizeof(h) + sizeof(piece)) &&
	    h.word == VGT_WORD(VGT_CHAN_WIRE, 1) &&
	    memcmp(rx + sizeof(h), piece, sizeof(piece)) == 0,
	    "up: a SUBMIT piece of slot 2, across the chains, whole");

	/* Down: to its tag's client alone. */
	fence_msg(&f, VGW_FENCE_SIGNALED, 7);
	tally_check(down(VGT_CHAN_WIRE, 1, &f, sizeof(f)) == 0 &&
	    recv(c2, &g, sizeof(g), MSG_DONTWAIT) == sizeof(g) &&
	    memcmp(&f, &g, sizeof(f)) == 0 && queued(c1) == 0,
	    "down: FENCE_SIGNALED of tag 1 reaches slot 2's client alone");

	/* A record fed a byte at a time is the same record. */
	{
		uint8_t		buf[sizeof(h) + sizeof(f)];
		size_t		i;

		h.word = VGT_WORD(VGT_CHAN_WIRE, 0);
		h.len = sizeof(f);
		memcpy(buf, &h, sizeof(h));
		memcpy(buf + sizeof(h), &f, sizeof(f));
		for (i = 0; i < sizeof(buf); i++)
			(void)vgt_down(&t, buf + i, 1, 0);
		tally_check(recv(c1, &g, sizeof(g),
		    MSG_DONTWAIT) == sizeof(g) &&
		    memcmp(&f, &g, sizeof(f)) == 0,
		    "down: a record a byte at a time reaches its client");
	}

	/* A client's message of a type no VMM sends closes its port. */
	fence_msg(&f, VGW_FENCE_SIGNALED, 1);
	if (send(c1, &f, sizeof(f), 0) != sizeof(f))
		err(1, "send");
	tally_check(turn(1, NULL) == 0 && hung(c1) && t.port[0].live &&
	    t.strikes == 0,
	    "up: a client sending what vmm-gfx sends is closed, no strike");
	(void)close(c1);

	/* A client's message cut, or empty: closed. */
	if (send(c2, piece, 10, 0) != 10)
		err(1, "send");
	tally_check(turn(1, NULL) == 0 && hung(c2),
	    "up: a client's short message closes its port");
	(void)close(c2);
}

static void
test_header(void)
{
	struct vgw_fence	f;
	struct vgt_hdr		h;
	int			c;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	c = client(1);
	fence_msg(&f, VGW_FENCE_SIGNALED, 1);
	h.word = VGT_WORD(VGT_CHAN_WIRE, 0);
	h.len = 0;
	tally_check(vgt_down(&t, (uint8_t *)&h, sizeof(h), 0) == -1 && t.ended,
	    "header: a length of 0 ends the trunk at once");
	tally_check(down(VGT_CHAN_WIRE, 0, &f, sizeof(f)) == -1 &&
	    queued(c) == 0,
	    "header: past it nothing is read");
	(void)close(c);

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	h.len = VGT_MSG_MAX + 1;
	tally_check(vgt_down(&t, (uint8_t *)&h, sizeof(h), 0) == -1 && t.ended,
	    "header: a length over the longest message ends the trunk");

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	h.len = sizeof(f);
	tally_check(vgt_down(&t, (uint8_t *)&h, 5, 0) == 0 &&
	    vgt_down_reset(&t) == -1,
	    "header: one cut short by a reset ends the trunk");
	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	tally_check(vgt_down(&t, (uint8_t *)&h, sizeof(h), 0) == 0 &&
	    vgt_down(&t, (uint8_t *)&f, 3, 0) == 0 && vgt_down_reset(&t) == -1,
	    "header: a message cut short by a reset ends the trunk");
	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	tally_check(vgt_down_reset(&t) == 0 && !t.ended,
	    "header: a reset between records is no end");
}

static void
test_content(void)
{
	struct vgw_map_reply	r;
	struct vgw_fence	f;
	struct vgw_map		m;
	struct vgt_kind		k;
	struct vgt_end		e;
	int			c1, c2, c3;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	c1 = client(1);
	c2 = client(2);
	c3 = client(3);
	while (turn(1, NULL) > 0)
		continue;

	/* A tag never given: a strike, no port touched. */
	fence_msg(&f, VGW_FENCE_SIGNALED, 1);
	tally_check(down(VGT_CHAN_WIRE, 4, &f, sizeof(f)) == 0 &&
	    t.strikes == 1 && !hung(c1),
	    "content: a tag never given is a strike, every port open");

	/* A MAP_REPLY with no MAP open: closed, a strike. */
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.code = VGPU_RESP_ERR_UNSPEC;
	tally_check(down(VGT_CHAN_WIRE, 0, &r, sizeof(r)) == 0 && hung(c1) &&
	    t.strikes == 2 && !hung(c2),
	    "content: a MAP_REPLY with no MAP open closes its port alone");

	/* A MAP open: a MAP_REPLY not OK passes once, an OK one never. */
	memset(&m, 0, sizeof(m));
	m.hdr.type = VGW_MAP;
	m.hdr.len = sizeof(m);
	m.res = 5;
	m.size = 4096;
	if (send(c2, &m, sizeof(m), 0) != sizeof(m))
		err(1, "send");
	(void)turn(1, NULL);
	tally_check(t.port[1].nopen == 1 &&
	    down(VGT_CHAN_WIRE, 1, &r, sizeof(r)) == 0 &&
	    recv(c2, &r, sizeof(r), MSG_DONTWAIT) == sizeof(r) &&
	    t.port[1].nopen == 0 && t.strikes == 2,
	    "content: a MAP_REPLY not OK to an open MAP reaches its client");
	if (send(c2, &m, sizeof(m), 0) != sizeof(m))
		err(1, "send");
	(void)turn(1, NULL);
	r.code = VGPU_RESP_OK_NODATA;
	tally_check(down(VGT_CHAN_WIRE, 1, &r, sizeof(r)) == -1 && hung(c2) &&
	    t.strikes == 3 && t.ended,
	    "content: an OK wire MAP_REPLY is a strike, the third ends it");
	(void)close(c1);
	(void)close(c2);
	(void)close(c3);

	/* Each kind of bad content, a strike each. */
	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	c1 = client(1);
	c2 = client(2);
	c3 = client(3);
	while (turn(1, NULL) > 0)
		continue;
	fence_msg(&f, VGW_FENCE, 1);
	tally_check(down(VGT_CHAN_WIRE, 0, &f, sizeof(f)) == 0 && hung(c1) &&
	    t.strikes == 1, "content: a type vmm-gfx never sends: a strike");
	memset(&k, 0, sizeof(k));
	k.hdr.type = VGT_MAP_REPLY;
	k.hdr.len = sizeof(k);
	k.kind = 1;
	tally_check(down(VGT_CHAN_TRUNK, 1, &k, sizeof(k)) == 0 && hung(c2) &&
	    t.strikes == 2,
	    "content: a trunk MAP_REPLY of a kind unknown: a strike");
	fence_msg(&f, VGW_FENCE_SIGNALED, 1);
	tally_check(down(VGT_CHAN_BAD, 2, &f, sizeof(f)) == -1 && hung(c3) &&
	    t.ended, "content: channel 3 is the third strike: the end");
	(void)close(c1);
	(void)close(c2);
	(void)close(c3);

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	c1 = client(1);
	c2 = client(2);
	while (turn(1, NULL) > 0)
		continue;
	tally_check(down(VGT_CHAN_FRAME, 0, &f, sizeof(f)) == 0 && hung(c1) &&
	    t.strikes == 1, "content: the frame channel: a strike");
	memset(&e, 0, sizeof(e));
	e.hdr.type = VGT_ADD;
	e.hdr.len = sizeof(e);
	tally_check(down(VGT_CHAN_TRUNK, 1, &e, sizeof(e)) == 0 && hung(c2) &&
	    t.strikes == 2, "content: a trunk message of the VMM's: a strike");
	(void)close(c1);
	(void)close(c2);
}

static void
test_races(void)
{
	struct vgw_fence	f, g;
	struct vgt_end		e;
	struct vgt_hdr		h;
	struct vgt_add		a;
	int			c1, c2, c3, er;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	c1 = client(1);
	c2 = client(2);
	while (turn(1, NULL) > 0)
		continue;
	fence_msg(&f, VGW_FENCE_SIGNALED, 1);

	/* The client hangs up: its records dropped until DEL, no strike. */
	(void)close(c1);
	(void)turn(1, NULL);
	tally_check(t.port[0].fd == -1 && t.port[0].live &&
	    down(VGT_CHAN_WIRE, 0, &f, sizeof(f)) == 0 && t.strikes == 0 &&
	    t.port[0].st.dropped == 1,
	    "race: a client's hang-up closes its port alone; its records "
	    "dropped, no strike");
	tally_check(t.port[1].fd != -1, "race: the other port lives on");

	/* DEL: the DEL owed, then the old tag's records dropped. */
	tally_check(del(1, &er) == 0 && vgt_pending(&t),
	    "race: DEL owes a DEL");
	(void)turn(1, NULL);
	memcpy(&h, rx, sizeof(h));
	memcpy(&e, rx + sizeof(h), sizeof(e));
	tally_check(h.word == VGT_WORD(VGT_CHAN_TRUNK, 0) &&
	    vgt_check((uint8_t *)&e, sizeof(e)) == VGT_DEL,
	    "race: the DEL goes to the gfx VM with the tag");
	tally_check(down(VGT_CHAN_WIRE, 0, &f, sizeof(f)) == 0 &&
	    t.strikes == 0,
	    "race: a record of a deleted tag is dropped, no strike");

	/* The slot again: a new tag; the old tag's records reach no one. */
	c1 = client(1);
	(void)turn(1, NULL);
	memcpy(&h, rx, sizeof(h));
	memcpy(&a, rx + sizeof(h), sizeof(a));
	tally_check(h.word == VGT_WORD(VGT_CHAN_TRUNK, GFXVM_SLOTS) &&
	    a.slot == 1,
	    "race: the slot's next ADD has the next generation's tag");
	tally_check(down(VGT_CHAN_WIRE, 0, &f, sizeof(f)) == 0 &&
	    t.strikes == 0 &&
	    queued(c1) == 0,
	    "race: the old tag's record never reaches the new client");
	tally_check(down(VGT_CHAN_WIRE, GFXVM_SLOTS, &f, sizeof(f)) == 0 &&
	    recv(c1, &g, sizeof(g), MSG_DONTWAIT) == sizeof(g),
	    "race: the new tag's reaches it");

	/* END: its port closed, no strike; an older tag's END dropped. */
	memset(&e, 0, sizeof(e));
	e.hdr.type = VGT_END;
	e.hdr.len = sizeof(e);
	tally_check(down(VGT_CHAN_TRUNK, 0, &e, sizeof(e)) == 0 && !hung(c1) &&
	    t.strikes == 0, "race: an older tag's END is dropped");
	tally_check(down(VGT_CHAN_TRUNK, 1, &e, sizeof(e)) == 0 && hung(c2) &&
	    t.strikes == 0, "race: END closes its port, no strike");

	/* A DEL before its ADD went takes the ADD back. */
	(void)del(1, &er);
	(void)turn(1, NULL);
	c3 = client(3);
	tally_check(c3 != -1 && del(3, &er) == 0 && !vgt_pending(&t),
	    "race: a DEL takes back its ADD not yet sent");
	(void)close(c3);
	(void)close(c1);
	(void)close(c2);
}

static void
test_fair(void)
{
	uint8_t			piece[sizeof(struct vgw_submit) +
				    VGW_PIECE_MAX];
	struct vgw_submit	s;
	struct vgw_fence	f;
	struct vgt_hdr		h;
	int			a, b, i, to, ok, order[8];
	uint64_t		rate = 100000, burst = 40000;
	ssize_t			n;

	fresh(rate, burst);
	a = client(1);
	b = client(2);
	while (turn(1, NULL) > 0)
		continue;
	memset(&s, 0, sizeof(s));
	s.hdr.type = VGW_SUBMIT;
	s.hdr.len = sizeof(piece);
	s.ctx = 1;
	s.total = VGW_PIECE_MAX;
	s.size = VGW_PIECE_MAX;
	memset(piece, 0, sizeof(piece));
	memcpy(piece, &s, sizeof(s));
	for (i = 0; i < 4; i++)
		if (send(a, piece, sizeof(piece), 0) != sizeof(piece))
			err(1, "send");
	fence_msg(&f, VGW_FENCE, 1);
	for (i = 0; i < 4; i++)
		if (send(b, &f, sizeof(f), 0) != sizeof(f))
			err(1, "send");

	/* Round robin: B's turn comes between A's. */
	for (i = 0; i < 4; i++) {
		n = turn(1, &to);
		memcpy(&h, rx, sizeof(h));
		order[i] = n > 0 ? (int)(h.word & VGT_TAG_MASK) : -1;
	}
	tally_check(order[0] == 0 && order[1] == 1 && order[2] == 0 &&
	    order[3] == 1, "fair: the ports take turns, a message each");

	/*
	 * A's bucket: 40000 bytes, two pieces of 32808 took it to -25616.
	 * It waits; B goes on.
	 */
	n = turn(1, &to);
	memcpy(&h, rx, sizeof(h));
	tally_check(n > 0 && (h.word & VGT_TAG_MASK) == 1 && to > 0 &&
	    queued(t.port[0].fd) == 2 * (int)sizeof(piece),
	    "fair: A past its bucket waits in its socket, B goes on");
	n = turn(1, &to);
	memcpy(&h, rx, sizeof(h));
	tally_check(n > 0 && (h.word & VGT_TAG_MASK) == 1, "fair: B's last");
	n = turn(1, &to);
	tally_check(n == 0 && to == 257,
	    "fair: A's wait is its debt at the rate, "
	    "rounded up to the ms");
	now += (uint64_t)to * 1000000ULL;
	n = turn(1, &to);
	memcpy(&h, rx, sizeof(h));
	tally_check(n > 0 && (h.word & VGT_TAG_MASK) == 0,
	    "fair: A goes again once a token is back");

	/* No room in the trunk: no port polled, the message stays. */
	ok = queued(t.port[0].fd) == (int)sizeof(piece);
	now += 10 * NS;
	tally_check(ok && turn(0, &to) == 0 &&
	    queued(t.port[0].fd) == (int)sizeof(piece),
	    "fair: with no room in the trunk a message stays in its socket");
	tally_check(vgt_up(&t, (struct pollfd [GFXVM_SLOTS]){ { 0 } }, dst, 1,
	    now) == -1 && errno == EINVAL,
	    "fair: room under a record is refused, nothing read");
	(void)close(a);
	(void)close(b);
}

static void
test_sndbuf(void)
{
	uint8_t			capset[sizeof(struct vgw_capset) + 64];
	struct vgw_capset	cs;
	struct vgw_fence	f;
	int			c, sv[2], e, sz, i;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	port_pair(sv);
	/* The monitor's SO_SNDBUFFORCE, or the most a user may ask. */
	sz = (int)GFXVM_PORT_SNDBUF;
	if (setsockopt(sv[0], SOL_SOCKET, SO_SNDBUFFORCE, &sz,
	    sizeof(sz)) != 0)
		(void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz,
		    sizeof(sz));
	if (add(1, 1ULL << 30, sv[0], -1, &e) != 0)
		errx(1, "add");
	c = sv[1];
	(void)turn(1, NULL);

	memset(&cs, 0, sizeof(cs));
	cs.hdr.type = VGW_CAPSET;
	cs.hdr.len = sizeof(capset);
	cs.id = 4;
	cs.size = 64;
	memset(capset, 0, sizeof(capset));
	memcpy(capset, &cs, sizeof(cs));
	(void)down(VGT_CHAN_WIRE, 0, capset, sizeof(capset));
	fence_msg(&f, VGW_FENCE_SIGNALED, 1);
	for (i = 0; i < VGW_HOLD_MAX; i++)
		(void)down(VGT_CHAN_WIRE, 0, &f, sizeof(f));
	tally_check(!hung(c) && t.port[0].fd != -1 &&
	    t.port[0].st.down_msgs == VGW_HOLD_MAX + 1,
	    "sndbuf: a port never read holds a CAPSET and VGW_HOLD_MAX "
	    "replies, open");
	for (i = 0; i < 100000 && t.port[0].fd != -1; i++)
		(void)down(VGT_CHAN_WIRE, 0, &f, sizeof(f));
	tally_check(t.port[0].fd == -1 && hung(c) && t.strikes == 0,
	    "sndbuf: past its buffer the port is closed, no strike");
	(void)close(c);
}

/* The gfx VM's VMM's filter: setsockopt kills it. */
static void
test_filter(void)
{
	pid_t		pid;
	uint64_t	ck;
	socklen_t	len;
	int		st, sv[2], off = 1;

	port_pair(sv);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		if (vmm_seccomp_install(0, ctl, NULL, 0, 0, NULL, 0) != 0)
			_exit(3);
		len = sizeof(ck);
		if (getsockopt(sv[0], SOL_SOCKET, SO_COOKIE, &ck, &len) != 0)
			_exit(4);
		(void)setsockopt(sv[0], SOL_SOCKET, SO_PASSRIGHTS, &off,
		    sizeof(off));
		_exit(0);
	}
	tally_check(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGSYS,
	    "filter: under the gfx VM's list getsockopt passes, setsockopt "
	    "kills");
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * The gfx VM's VMM's filter, the monitor's end of -W closed: the trunk
 * reads that end with the switch's record read, which asks FIONREAD
 * whether bytes are left (lib/libsession/net_switch.c, peer_gone).  Under
 * the gfx VM's list that passes and the read says the end; with FIONREAD
 * off the list the gfx VM's VMM was killed at every monitor's end.
 */
static void
test_filter_end(void)
{
	pid_t		pid;
	uint32_t	slot;
	int		st;

	fresh(GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	(void)close(mon);
	mon = -1;
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		if (vmm_seccomp_install(0, ctl, NULL, 0, 0, NULL, 0) != 0)
			_exit(3);
		_exit(vgt_ctl(&t, ctl, now, &slot) == -1 ? 0 : 5);
	}
	tally_check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0,
	    "filter: the monitor's end of -W read under the gfx VM's list: "
	    "said, the VMM alive");
}

int
main(void)
{
	tally_unplanned();
	(void)signal(SIGPIPE, SIG_IGN);
	(void)alarm(60);
	test_add();
	test_records();
	test_header();
	test_content();
	test_races();
	test_fair();
	test_sndbuf();
	test_filter();
	test_filter_end();
	return (tally_done());
}
