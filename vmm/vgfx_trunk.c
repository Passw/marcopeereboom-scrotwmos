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
 * vgfx_trunk -- the gfx VM's trunk on the VMM's side: its ports, their
 * buckets, the records each way (vmm/vgpu_trunk.h says what a record is;
 * doc/design-gfx-vm.md, "The gfx VM's VMM: ports and the trunk", why).
 *
 * Port to trunk is the switch's shape (lib/libsession/net_switch.h): the
 * ports by round robin, one message a turn, each charged to its port's
 * byte bucket; a port with no tokens, or no room in the trunk, waits in
 * its socket, so its client's queue fills and its guest slows.  The
 * message is received straight into the gfx VM's chains past the
 * record's header, but for its first 32 bytes, which land here first:
 * the header that vgw_check reads is the one the gfx VM gets, whatever
 * the gfx VM writes over its buffer meanwhile.  A client's VMM is
 * checked too, as an escaped one sends what it likes: a message that
 * fails vgw_check, comes cut, or is of a type no VMM sends closes its
 * port.
 *
 * Trunk to port never waits: a port that cannot take a message is
 * closed, and its client's device ends; with the send buffer the monitor
 * gives each port (GFXVM_PORT_SNDBUF) only a client that broke the
 * protocol meets this.  The gfx VM's stream is read record by record
 * into msg, whole before any byte of it leaves, and every record is
 * checked by its tag (decision 22) and its channel (decision 13).
 *
 * The GEM leg (doc/design-gfx-vm.md, decisions 37 to 45): a client's
 * MAP is kept with its size until its MAP_REPLY.  The gfx VM answers it
 * with a GEM record naming G, which must be a blob of the slot's device
 * (vgt_ops), made after the ADD, MAPPABLE, of the kept size; the VMM then
 * asks the slot's vmm-gfx in dom0 for G's dma-buf on the slot's frame
 * channel (MAPX), and sends the client its MAP_REPLY with it.  One MAPX
 * is out a slot; the tag's later records wait in its port's queue, in
 * order, and the others go on.  A G that is not one, a reply's
 * descriptor that is not a dma-buf of the size, or no reply in
 * GFXVM_MAPX_MS closes the port; a dead slot closes it with no strike;
 * a reply of UNKNOWN, KIND or FAILED, an honest race with the gfx VM's
 * unref, is a MAP_REPLY not OK to the client, its port kept.  So is an
 * OK reply whose cache type is not the one of the gfx VM's own live map
 * of G, when it has one (decision 52): the client maps the pages as the
 * gfx VM does, so the two maps are coherent; anv maps the memory it
 * exports write-combined, the host keeps an object's first type.  A
 * reply that answers no MAPX ends the slot's channel.
 *
 * The control socket's records come from the monitor alone, and so are
 * trusted for what they name, but not for their shape: a record of
 * another shape halts the trunk as a broken release.
 *
 * The calls it makes, which the gfx VM's VMM's filter lets through
 * (vmm/seccomp_vmm.c, gfxvm_rules): recvmsg (MSG_DONTWAIT |
 * MSG_CMSG_CLOEXEC, on a port, the control socket and a frame channel),
 * send (sendto with no address, MSG_DONTWAIT | MSG_NOSIGNAL), sendmsg
 * (MSG_DONTWAIT | MSG_NOSIGNAL: a MAP_REPLY and its dma-buf), fstat and
 * fstatfs (the dma-buf's check), getsockopt (SO_TYPE, SO_PASSRIGHTS,
 * SO_COOKIE), getpeername and close.  vgt_ctl_send is the
 * monitor's, not the VMM's.
 */

#include "vmm/vgpu_trunk.h"
#include "vmm/vgpu_frame.h"
#include "vmm/virtio_mmio.h"			/* VGPU_RESP_OK_NODATA */
#include "lib/libsession/net_switch.h"	/* net_sock_ok, net_bucket_* */

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>

#define NS		1000000000ULL
#define NS_MS		1000000ULL
#define HEAD		32	/* a message's bytes that vgw_check reads */
#define UP_SEGS		(UIO_MAXIOV - 1)	/* dst's segments, at most */
#define IN_MAX		(sizeof(struct vgt_hdr) + sizeof(struct vgt_add))
#ifndef DMA_BUF_MAGIC
#define DMA_BUF_MAGIC	0x444d4142	/* linux/magic.h, 3.19 */
#endif

_Static_assert(HEAD >= sizeof(struct vgw_capset) &&
    HEAD >= sizeof(struct vgw_submit),
    "vgw_check reads past the head");

static uint64_t
iov_total(const struct iovec *v, int cnt)
{
	uint64_t	n = 0;
	int		i;

	for (i = 0; i < cnt; i++)
		n += v[i].iov_len;
	return (n);
}

/* The pieces of v from off, len bytes at most, into out: their count. */
static int
iov_slice(const struct iovec *v, int cnt, uint64_t off, uint64_t len,
    struct iovec *out)
{
	uint64_t	k;
	int		i, n = 0;

	for (i = 0; i < cnt && len > 0; i++) {
		if (off >= v[i].iov_len) {
			off -= v[i].iov_len;
			continue;
		}
		k = v[i].iov_len - off;
		if (k > len)
			k = len;
		out[n].iov_base = (uint8_t *)v[i].iov_base + off;
		out[n].iov_len = (size_t)k;
		n++;
		len -= k;
		off = 0;
	}
	return (n);
}

/*
 * len bytes of buf, at most IN_MAX, into v at off, wherever the segments
 * cut them: each piece a byte at least.
 */
static void
iov_in(const struct iovec *v, int cnt, uint64_t off, const void *buf,
    size_t len)
{
	struct iovec	piece[IN_MAX];
	const uint8_t	*b = buf;
	int		n, i;

	n = iov_slice(v, cnt, off, len, piece);
	for (i = 0; i < n; i++) {
		memcpy(piece[i].iov_base, b, piece[i].iov_len);
		b += piece[i].iov_len;
	}
}

/* The compositor's frame channel closed: its EXPORT, if out, forgotten. */
static void
cfd_close(struct vgt_port *p)
{
	if (p->cfd != -1)
		(void)close(p->cfd);
	p->cfd = -1;
	p->xout = 0;
}

/*
 * The port's client end closed, and its compositor's channel with it:
 * its tag stays the slot's until DEL.
 */
static void
port_close(struct vgt_trunk *t, struct vgt_port *p)
{
	if (p->fd != -1) {
		(void)close(p->fd);
		t->closed++;
	}
	cfd_close(p);
	p->fd = -1;
	p->polled = 0;
	p->nheld = 0;
	p->hhead = 0;
}

/* Bad content from the gfx VM: its port closed, if it has one, a strike. */
static void
strike(struct vgt_trunk *t, struct vgt_port *p)
{
	if (p != NULL)
		port_close(t, p);
	if (++t->strikes >= GFXVM_STRIKES)
		t->ended = 1;
}

/*
 * A trunk message owed the agent.  A DEL whose ADD has not gone yet
 * takes that ADD back: the agent never hears of the tag, and no record
 * of it went, since every record waits for the messages owed; and its
 * EXPORT owed, which the agent would take for a tag gone; and a new
 * EXPORT owed replaces its tag's older one.  So the owed are at most a
 * DEL, an ADD and an EXPORT a slot.
 */
static void
out_add(struct vgt_trunk *t, uint32_t type, uint32_t tag, uint32_t slot,
    uint64_t ram, uint32_t cpu)
{
	unsigned	i;

	if (type == VGT_DEL) {
		for (i = 0; i < t->nout; i++)
			if (t->out[i].type == (VGT_OUT_FRAME | VGF_EXPORT) &&
			    t->out[i].tag == tag) {
				t->nout--;
				memmove(&t->out[i], &t->out[i + 1],
				    (t->nout - i) * sizeof(t->out[0]));
				break;
			}
		for (i = 0; i < t->nout; i++)
			if (t->out[i].type == VGT_ADD && t->out[i].tag == tag) {
				t->nout--;
				memmove(&t->out[i], &t->out[i + 1],
				    (t->nout - i) * sizeof(t->out[0]));
				return;
			}
	}
	/* A new EXPORT owed takes the place of its tag's older one. */
	if (type == (VGT_OUT_FRAME | VGF_EXPORT))
		for (i = 0; i < t->nout; i++)
			if (t->out[i].type == type && t->out[i].tag == tag) {
				t->out[i].slot = slot;
				t->out[i].ram = ram;
				return;
			}
	if (t->nout >= sizeof(t->out) / sizeof(t->out[0]))
		return;		/* cannot be: the bound above */
	t->out[t->nout].type = type;
	t->out[t->nout].tag = tag;
	t->out[t->nout].slot = slot;
	t->out[t->nout].ram = ram;
	t->out[t->nout].cpu = cpu;
	t->nout++;
}

void
vgt_init(struct vgt_trunk *t, uint64_t rate, uint64_t burst)
{
	int	i;

	memset(t, 0, sizeof(*t));
	for (i = 0; i < GFXVM_SLOTS; i++) {
		t->port[i].fd = -1;
		t->port[i].cfd = -1;
		t->fr[i].fd = -1;
	}
	t->rate = rate;
	t->burst = burst;
}

void
vgt_close(struct vgt_trunk *t)
{
	int	i;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		port_close(t, &t->port[i]);
		if (t->fr[i].fd != -1)
			(void)close(t->fr[i].fd);
		t->fr[i].fd = -1;
		t->fr[i].out = 0;
	}
}

void
vgt_frames(struct vgt_trunk *t, const int *ffd, const struct vgt_ops *ops)
{
	int	i;

	for (i = 0; i < GFXVM_SLOTS; i++)
		t->fr[i].fd = ffd[i];
	t->ops = ops;
}

/*
 * One record from the monitor, with room for two descriptors: a third
 * comes as MSG_CTRUNC, the kernel closing it, and the record is refused.
 * 0, *nfd descriptors in fds; -1 with errno, none left open.
 */
static int
ctl_recv(int ctl, struct vgt_ctl *rec, int *fds, int *nfd)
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
	memset(rec, 0, sizeof(*rec));
	iov.iov_base = rec;
	iov.iov_len = sizeof(*rec);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	n = recvmsg(ctl, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n == -1)
		return (-1);
	c = CMSG_FIRSTHDR(&msg);
	if (c != NULL && c->cmsg_level == SOL_SOCKET &&
	    c->cmsg_type == SCM_RIGHTS) {
		*nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		memcpy(fds, CMSG_DATA(c), (size_t)*nfd * sizeof(int));
	}
	if (n == 0 && c == NULL) {
		errno = ENOTCONN;	/* the monitor closed its end */
		return (-1);
	}
	if ((msg.msg_flags & MSG_CTRUNC) != 0 || n != (ssize_t)sizeof(*rec) ||
	    (msg.msg_flags & MSG_TRUNC) != 0 ||
	    (c != NULL && c->cmsg_type != SCM_RIGHTS)) {
		for (i = 0; i < *nfd; i++)
			(void)close(fds[i]);
		*nfd = 0;
		errno = (msg.msg_flags & MSG_CTRUNC) != 0 ? EINVAL : EPROTO;
		return (-1);
	}
	return (0);
}

/* A socket's cookie, the socket itself however dup'd; 0 when none. */
static uint64_t
sock_cookie(int fd)
{
	socklen_t	len;
	uint64_t	cookie = 0;

	len = sizeof(cookie);
	if (getsockopt(fd, SOL_SOCKET, SO_COOKIE, &cookie, &len) != 0)
		return (0);
	return (cookie);
}

/* An ADD's checks, the take of its port and the ADD owed the agent. */
static int
ctl_add(struct vgt_trunk *t, const struct vgt_ctl *rec, const int *fds,
    int nfd, uint64_t now)
{
	struct vgt_port	*p = &t->port[rec->slot - 1];
	uint64_t	 ck[2], tag;
	int		 i, j;

	if (rec->ram == 0 || rec->cpu > GFXVM_CPU_MAX_PCT || rec->pad != 0) {
		errno = EINVAL;
		return (-1);
	}
	if (p->live) {
		errno = EEXIST;
		return (-1);
	}
	for (i = 0; i < nfd; i++) {
		ck[i] = sock_cookie(fds[i]);
		if (!net_sock_ok(fds[i], 0) || ck[i] == 0) {
			errno = EINVAL;
			return (-1);
		}
		for (j = 0; j < GFXVM_SLOTS; j++)
			if ((t->port[j].fd != -1 &&
			    t->port[j].cookie == ck[i]) ||
			    (t->port[j].cfd != -1 &&
			    t->port[j].ccookie == ck[i])) {
				errno = EINVAL;
				return (-1);
			}
	}
	if (nfd == 2 && ck[0] == ck[1]) {
		errno = EINVAL;
		return (-1);
	}
	tag = (uint64_t)p->gen * GFXVM_SLOTS + rec->slot - 1;
	if (tag > VGT_TAG_MASK) {
		errno = EOVERFLOW;
		return (-1);
	}
	p->fd = fds[0];
	p->live = 1;
	p->polled = 0;
	p->tag = (uint32_t)tag;
	p->gen++;
	p->nopen = 0;
	p->nheld = 0;
	p->hhead = 0;
	p->mark = t->ops != NULL ? t->ops->mark(t->ops->ctx, rec->slot) : 0;
	p->cookie = ck[0];
	/* The compositor's frame channel, the VMM's end: it takes none. */
	p->cfd = nfd == 2 ? fds[1] : -1;
	p->ccookie = nfd == 2 ? ck[1] : 0;
	p->xout = 0;
	p->xlast = 0;
	p->tokens = (int64_t)t->burst;
	p->stamp = now;
	memset(&p->st, 0, sizeof(p->st));
	out_add(t, VGT_ADD, p->tag, rec->slot, rec->ram, rec->cpu);
	return (0);
}

int
vgt_ctl(struct vgt_trunk *t, int ctl, uint64_t now, uint32_t *slot)
{
	struct vgt_port	*p;
	struct vgt_ctl	 rec;
	int		 fds[2], nfd, i, saved;

	*slot = 0;
	if (ctl_recv(ctl, &rec, fds, &nfd) != 0)
		return (-1);
	*slot = rec.slot;
	if ((rec.op == VGT_CTL_ADD && (nfd < 1 || nfd > 2)) ||
	    (rec.op == VGT_CTL_DEL && (nfd != 0 || rec.ram != 0 ||
	    rec.cpu != 0 || rec.pad != 0)) ||
	    (rec.op != VGT_CTL_ADD && rec.op != VGT_CTL_DEL)) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		errno = EPROTO;
		return (-1);
	}
	if (rec.slot < 1 || rec.slot > GFXVM_SLOTS) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		errno = EINVAL;
		return (-1);
	}
	if (rec.op == VGT_CTL_ADD) {
		if (ctl_add(t, &rec, fds, nfd, now) == 0)
			return (0);
		saved = errno;
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		errno = saved;
		return (-1);
	}
	p = &t->port[rec.slot - 1];
	if (!p->live) {
		errno = ENOENT;
		return (-1);
	}
	port_close(t, p);
	p->live = 0;
	out_add(t, VGT_DEL, p->tag, rec.slot, 0, 0);
	return (0);
}

int
vgt_poll(struct vgt_trunk *t, struct pollfd *pfd, int up_ready, uint64_t now)
{
	struct vgt_port	*p;
	uint64_t	 wait, soonest = 0;
	int		 i;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		p = &t->port[i];
		pfd[i].fd = -1;
		pfd[i].events = 0;
		pfd[i].revents = 0;
		if (!up_ready || p->fd == -1)
			continue;
		net_bucket_refill(&p->tokens, &p->stamp, t->rate, t->burst,
		    VGT_REC_MAX, now);
		if (p->tokens <= 0) {
			wait = net_bucket_wait(p->tokens, p->stamp, t->rate,
			    now);
			if (soonest == 0 || wait < soonest)
				soonest = wait;
			continue;
		}
		p->polled = 1;
		pfd[i].fd = p->fd;
		pfd[i].events = POLLIN;
	}
	if (soonest == 0)
		return (-1);
	return ((int)((soonest + NS_MS - 1) / NS_MS));
}

int
vgt_pending(const struct vgt_trunk *t)
{
	return (t->nout > 0);
}

/* The first trunk message owed, as a record into dst: its length. */
static ssize_t
up_out(struct vgt_trunk *t, const struct iovec *dst, int dstcnt)
{
	struct {
		struct vgt_hdr	h;
		struct vgt_add	m;
	} r;
	const struct vgt_out	*o = &t->out[0];
	size_t			 len;

	memset(&r, 0, sizeof(r));
	if (o->type == (VGT_OUT_FRAME | VGF_EXPORT)) {
		struct vgf_export	x;

		memset(&x, 0, sizeof(x));
		x.hdr.type = VGF_EXPORT;
		x.hdr.len = sizeof(x);
		x.hdr.seq = o->ram;
		x.res = o->slot;
		r.h.word = VGT_WORD(VGT_CHAN_FRAME, o->tag);
		r.h.len = sizeof(x);
		memcpy(&r.m, &x, sizeof(x));
		len = sizeof(x);
		goto put;
	}
	len = o->type == VGT_ADD ? sizeof(struct vgt_add) :
	    sizeof(struct vgt_end);
	r.h.word = VGT_WORD(VGT_CHAN_TRUNK, o->tag);
	r.h.len = (uint32_t)len;
	r.m.hdr.type = o->type;
	r.m.hdr.len = (uint32_t)len;
	if (o->type == VGT_ADD) {
		r.m.slot = o->slot;
		r.m.cpu = o->cpu;
		r.m.ram = o->ram;
	}
put:
	iov_in(dst, dstcnt, 0, &r, sizeof(r.h) + len);
	t->nout--;
	memmove(&t->out[0], &t->out[1], t->nout * sizeof(t->out[0]));
	return ((ssize_t)(sizeof(r.h) + len));
}

/*
 * One message of a port poll marked, as a record into dst.  Its length;
 * 0 when the port gave none for the trunk (nothing to read, no tokens,
 * closed), its revents cleared; -1 with errno EFAULT when the kernel
 * could not write dst, the message lost and the port closed.
 */
static ssize_t
up_port(struct vgt_trunk *t, struct vgt_port *p, struct pollfd *pfd,
    const struct iovec *dst, int dstcnt, uint64_t now)
{
	struct iovec	iov[1 + UP_SEGS + 1];
	struct msghdr	msg;
	struct vgt_hdr	h;
	uint8_t		head[HEAD];
	uint32_t	type;
	ssize_t		n;
	int		cnt;

	pfd->revents = 0;
	if (!p->polled || p->fd == -1)
		return (0);	/* closed since the poll */
	net_bucket_refill(&p->tokens, &p->stamp, t->rate, t->burst,
	    VGT_REC_MAX, now);
	if (p->tokens <= 0)
		return (0);	/* spent since the poll */
	iov[0].iov_base = head;
	iov[0].iov_len = sizeof(head);
	cnt = 1 + iov_slice(dst, dstcnt, sizeof(h) + HEAD, VGT_MSG_MAX - HEAD,
	    iov + 1);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = iov;
	msg.msg_iovlen = (size_t)cnt;
	n = recvmsg(p->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n == -1 && (errno == EAGAIN || errno == EINTR))
		return (0);
	if (n == -1 && errno == EFAULT) {
		port_close(t, p);
		return (-1);
	}
	if (n <= 0) {
		port_close(t, p);	/* the client's VMM hung up, or an empty one */
		return (0);
	}
	p->tokens -= (int64_t)sizeof(h) + n < GFXVM_CHARGE_MIN ?
	    GFXVM_CHARGE_MIN : (int64_t)sizeof(h) + n;
	/* vgw_check reads the header and a size, all inside head. */
	type = (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ? 0 :
	    vgw_check(head, (size_t)n);
	if (!vgt_client_type(type)) {
		port_close(t, p);
		return (0);
	}
	/* A MAP kept with its size; one past what a client holds broke it. */
	if (type == VGW_MAP) {
		if (p->nopen >= VGW_HOLD_MAX) {
			port_close(t, p);
			return (0);
		}
		memcpy(&p->open[p->nopen].seq,
		    head + offsetof(struct vgw_hdr, seq), sizeof(uint64_t));
		memcpy(&p->open[p->nopen].size,
		    head + offsetof(struct vgw_map, size), sizeof(uint64_t));
		p->nopen++;
	}
	h.word = VGT_WORD(VGT_CHAN_WIRE, p->tag);
	h.len = (uint32_t)n;
	iov_in(dst, dstcnt, 0, &h, sizeof(h));
	iov_in(dst, dstcnt, sizeof(h), head,
	    (size_t)n < sizeof(head) ? (size_t)n : sizeof(head));
	p->st.up_msgs++;
	p->st.up_bytes += (uint64_t)n;
	return ((ssize_t)sizeof(h) + n);
}

ssize_t
vgt_up(struct vgt_trunk *t, struct pollfd *pfd, const struct iovec *dst,
    int dstcnt, uint64_t now)
{
	ssize_t		n;
	unsigned	k, i;

	if (dstcnt > UP_SEGS || iov_total(dst, dstcnt) < VGT_REC_MAX) {
		errno = EINVAL;
		return (-1);
	}
	if (t->nout > 0)
		return (up_out(t, dst, dstcnt));
	for (k = 0; k < GFXVM_SLOTS; k++) {
		i = (t->next + k) % GFXVM_SLOTS;
		if (pfd[i].revents == 0)
			continue;
		n = up_port(t, &t->port[i], &pfd[i], dst, dstcnt, now);
		if (n > 0)
			t->next = i + 1;
		if (n != 0)
			return (n);
	}
	return (0);
}

/* A client's MAP that waits, by its sequence number: its size, taken. */
static int
open_take(struct vgt_port *p, uint64_t seq, uint64_t *size)
{
	uint32_t	i;

	for (i = 0; i < p->nopen; i++)
		if (p->open[i].seq == seq) {
			*size = p->open[i].size;
			p->open[i] = p->open[--p->nopen];
			return (0);
		}
	return (-1);
}

/*
 * A wire message of the gfx VM's: one vmm-gfx sends, and a MAP_REPLY
 * only with a code that is not OK, to a MAP still open (decision 16).
 */
static int
down_wire(struct vgt_port *p, const uint8_t *m, uint32_t len)
{
	struct vgw_map_reply	r;
	uint64_t		size;

	switch (vgw_check(m, len)) {
	case VGW_CAPSET:
	case VGW_REPLY:
	case VGW_FENCE_SIGNALED:
		return (0);
	case VGW_MAP_REPLY:
		memcpy(&r, m, sizeof(r));
		if (r.code == VGPU_RESP_OK_NODATA ||
		    open_take(p, r.hdr.seq, &size) != 0)
			return (-1);
		return (0);
	default:
		return (-1);
	}
}

/* The port's slot has a MAPX out, for this port's tag or an older one. */
static int
mapx_out(const struct vgt_trunk *t, const struct vgt_port *p)
{
	return (t->fr[p - t->port].out);
}

static int	map_reply_send(struct vgt_port *, uint64_t, uint32_t, uint32_t,
		    uint64_t, int);
static void	exportx_done(struct vgt_trunk *, struct vgt_port *,
		    const struct vgt_frame *, uint32_t, int, int);

/*
 * The port's slot's request out (f->out), sent: G checked with the
 * slot's device, then MAPX or EXPORTX on the slot's channel.  A G
 * vmm-gfx has not yet made (1): left out unsent, its seq the next, tried
 * again each VGT_WAIT_MS until its deadline -- a MAPX sent now could
 * reach vmm-gfx before the BLOB_CREATE that makes G.  A G not the
 * slot's at the first look (again 0): bad content.  At a later look G
 * gone -- its BLOB_CREATE refused, or the gfx VM's unref -- is the
 * honest race decision 43 answers with no strike: the client a
 * MAP_REPLY not OK, the compositor an EXPORT_REPLY UNKNOWN.  A dead
 * slot, or a channel gone: the port closed, no strike (decision 45).
 */
static void
frame_send(struct vgt_trunk *t, struct vgt_port *p, int again)
{
	struct vgt_frame	*f = &t->fr[p - t->port];
	struct vgf_mapx		 x;
	struct vgf_exportx	 e;
	uint32_t		 slot = (uint32_t)(p - t->port) + 1, cache = 0;
	int			 rv;

	if (f->exp)
		rv = t->ops->exp(t->ops->ctx, slot, f->res, p->mark);
	else
		rv = t->ops->gem(t->ops->ctx, slot, f->res, f->size,
		    p->mark, &cache);
	f->sent = 0;
	f->seq = t->fseq + 1;
	if (rv == 1 && f->fd != -1)
		return;
	if (rv == -2 || f->fd == -1) {
		f->out = 0;
		port_close(t, p);
		return;
	}
	if (rv != 0 && again) {
		f->out = 0;
		if (f->exp)
			exportx_done(t, p, f, VGF_UNKNOWN, -1, 0);
		else if (map_reply_send(p, f->mapseq, VGPU_RESP_ERR_UNSPEC,
		    0, 0, -1) != 0)
			port_close(t, p);
		return;
	}
	if (rv != 0) {
		f->out = 0;
		strike(t, p);
		return;
	}
	if (f->exp) {
		memset(&e, 0, sizeof(e));
		e.hdr.type = VGF_EXPORTX;
		e.hdr.len = sizeof(e);
		e.hdr.seq = ++t->fseq;
		e.res = f->res;
		rv = send(f->fd, &e, sizeof(e), MSG_DONTWAIT | MSG_NOSIGNAL) ==
		    (ssize_t)sizeof(e) ? 0 : -1;
	} else {
		memset(&x, 0, sizeof(x));
		x.hdr.type = VGF_MAPX;
		x.hdr.len = sizeof(x);
		x.hdr.seq = ++t->fseq;
		x.res = f->res;
		x.size = f->size;
		rv = send(f->fd, &x, sizeof(x), MSG_DONTWAIT | MSG_NOSIGNAL) ==
		    (ssize_t)sizeof(x) ? 0 : -1;
	}
	if (rv != 0) {
		f->out = 0;
		port_close(t, p);
		return;
	}
	f->cache = cache;
	f->sent = 1;
}

/*
 * A GEM record (decision 43): the MAP it answers kept, G a blob of the
 * slot's device, made after the ADD, MAPPABLE, of the kept size; then
 * MAPX on the slot's channel.  No -Y: bad content; the rest is
 * frame_send's.
 */
static void
gem(struct vgt_trunk *t, struct vgt_port *p, const uint8_t *m, uint32_t len,
    uint64_t now)
{
	struct vgt_frame	*f = &t->fr[p - t->port];
	struct vgt_gem		 g;
	uint64_t		 size;

	if (t->ops == NULL || len != sizeof(g)) {
		strike(t, p);
		return;
	}
	memcpy(&g, m, sizeof(g));
	if (g.kind != VGT_KIND_GEM || open_take(p, g.hdr.seq, &size) != 0) {
		strike(t, p);
		return;
	}
	f->out = 1;
	f->exp = 0;
	f->tag = p->tag;
	f->res = g.res;
	f->mapseq = g.hdr.seq;
	f->size = size;
	f->deadline = now + GFXVM_MAPX_MS * NS_MS;
	frame_send(t, p, 0);
}

/*
 * The compositor's EXPORT_REPLY on the port's frame channel: code, and
 * with OK the dma-buf beside it.  A channel that cannot take it closed.
 */
static void
export_reply_send(struct vgt_port *p, uint32_t code, int fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct vgf_export_reply	r;
	struct msghdr		msg;
	struct iovec		iov;

	p->xout = 0;
	if (p->cfd == -1)
		return;
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_EXPORT_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = p->xseq;
	r.code = code;
	r.res = p->xres;
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (fd != -1) {
		memset(&cm, 0, sizeof(cm));
		cm.h.cmsg_level = SOL_SOCKET;
		cm.h.cmsg_type = SCM_RIGHTS;
		cm.h.cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(&cm.h), &fd, sizeof(int));
		msg.msg_control = cm.b;
		msg.msg_controllen = CMSG_SPACE(sizeof(int));
	}
	if (sendmsg(p->cfd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(r))
		cfd_close(p);
}

/*
 * An EXPORT_REPLY of kind GEM (decisions 54 and 55): the EXPORT out on
 * the port, or one past its deadline (dropped, no strike); a code not OK
 * to the compositor as it is; OK, G a blob of the slot's device, made
 * after the ADD, SHAREABLE, then EXPORTX on the slot's channel.  No -Y,
 * a reply to no EXPORT, or a G not the slot's: bad content.  A dead
 * slot, or a channel gone: the port closed, no strike (decision 45).
 */
static void
xgem(struct vgt_trunk *t, struct vgt_port *p, const uint8_t *m, uint32_t len,
    uint64_t now)
{
	struct vgt_frame	*f = &t->fr[p - t->port];
	struct vgt_xgem		 x;

	if (t->ops == NULL || t->ops->exp == NULL || len != sizeof(x)) {
		strike(t, p);
		return;
	}
	memcpy(&x, m, sizeof(x));
	if (x.kind != VGT_KIND_GEM || (x.code == VGF_OK) != (x.gem != 0) ||
	    (x.code != VGF_OK && x.code != VGF_UNKNOWN &&
	    x.code != VGF_KIND && x.code != VGF_FAILED)) {
		strike(t, p);
		return;
	}
	if (!p->xout || x.hdr.seq != p->xseq || x.res != p->xres) {
		if (x.hdr.seq != 0 && x.hdr.seq <= p->xlast &&
		    (!p->xout || x.hdr.seq != p->xseq))
			p->st.dropped++;	/* past its deadline */
		else
			strike(t, p);
		return;
	}
	if (x.code != VGF_OK) {
		export_reply_send(p, x.code, -1);
		return;
	}
	f->out = 1;
	f->exp = 1;
	f->tag = p->tag;
	f->res = x.gem;
	f->mapseq = x.hdr.seq;
	f->size = 0;
	f->deadline = now + GFXVM_MAPX_MS * NS_MS;
	frame_send(t, p, 0);
}

/* A record of a live port: its trunk message, or its wire message sent. */
static void
rec_do(struct vgt_trunk *t, struct vgt_port *p, uint32_t word,
    const uint8_t *m, uint32_t len, uint64_t now)
{
	ssize_t	n;

	if (word >> VGT_CHAN_SHIFT == VGT_CHAN_TRUNK) {
		switch (vgt_check(m, len)) {
		case VGT_END:
			port_close(t, p);
			break;
		case VGT_MAP_REPLY:
			gem(t, p, m, len, now);
			break;
		case VGT_EXPORT_REPLY:
			xgem(t, p, m, len, now);
			break;
		default:
			strike(t, p);	/* the VMM's */
			break;
		}
		return;
	}
	if (word >> VGT_CHAN_SHIFT != VGT_CHAN_WIRE ||
	    down_wire(p, m, len) != 0) {
		strike(t, p);	/* a frame channel's is the VMM's */
		return;
	}
	n = send(p->fd, m, len, MSG_DONTWAIT | MSG_NOSIGNAL);
	if (n != (ssize_t)len) {
		port_close(t, p);	/* the client cannot take it, or is gone */
		return;
	}
	p->st.down_msgs++;
	p->st.down_bytes += len;
}

/*
 * The port's queue served in order, until it is empty, a record of it
 * sends a MAPX, or the port closes.
 */
static void
drain(struct vgt_trunk *t, struct vgt_port *p, uint64_t now)
{
	struct vgt_held	h;

	while (p->nheld > 0 && p->fd != -1 && !mapx_out(t, p)) {
		h = p->held[p->hhead];
		p->hhead = (p->hhead + 1) % VGT_HELD_MAX;
		p->nheld--;
		rec_do(t, p, h.word, h.msg, h.len, now);
	}
}

/* One whole record of the gfx VM's: to its port, held, dropped, or a strike. */
static void
down_rec(struct vgt_trunk *t, uint64_t now)
{
	struct vgt_port	*p;
	struct vgt_held	*h;
	uint32_t	 tag, len = t->hdr.len;

	tag = t->hdr.word & VGT_TAG_MASK;
	p = &t->port[tag % GFXVM_SLOTS];
	if (tag / GFXVM_SLOTS >= p->gen) {
		strike(t, NULL);	/* a tag never given */
		return;
	}
	if (!p->live || tag != p->tag || p->fd == -1) {
		p->st.dropped++;	/* older, or closed before its DEL */
		return;
	}
	if (mapx_out(t, p) || p->nheld > 0) {
		if (len > VGT_HELD_LEN || p->nheld == VGT_HELD_MAX) {
			strike(t, p);
			return;
		}
		h = &p->held[(p->hhead + p->nheld) % VGT_HELD_MAX];
		h->word = t->hdr.word;
		h->len = len;
		memcpy(h->msg, t->msg, len);
		p->nheld++;
		return;
	}
	rec_do(t, p, t->hdr.word, t->msg, len, now);
}

int
vgt_down(struct vgt_trunk *t, const uint8_t *p, size_t n, uint64_t now)
{
	size_t	k;

	while (n > 0 && !t->ended) {
		if (t->got < sizeof(t->hdr)) {
			k = sizeof(t->hdr) - t->got;
			if (k > n)
				k = n;
			memcpy((uint8_t *)&t->hdr + t->got, p, k);
			t->got += (uint32_t)k;
			p += k;
			n -= k;
			/* A length it cannot trust: no later byte can be. */
			if (t->got == sizeof(t->hdr) &&
			    (t->hdr.len == 0 || t->hdr.len > VGT_MSG_MAX))
				t->ended = 1;
			continue;
		}
		k = sizeof(t->hdr) + t->hdr.len - t->got;
		if (k > n)
			k = n;
		memcpy(t->msg + t->got - sizeof(t->hdr), p, k);
		t->got += (uint32_t)k;
		p += k;
		n -= k;
		if (t->got == sizeof(t->hdr) + t->hdr.len) {
			down_rec(t, now);
			t->got = 0;
		}
	}
	return (t->ended ? -1 : 0);
}

int
vgt_down_reset(struct vgt_trunk *t)
{
	if (t->got != 0)
		t->ended = 1;
	t->got = 0;
	return (t->ended ? -1 : 0);
}

int
vgt_frame_poll(struct vgt_trunk *t, struct pollfd *pfd, uint64_t now)
{
	uint64_t	soonest = 0, wait;
	int		i;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		pfd[i].fd = t->fr[i].fd;
		pfd[i].events = POLLIN;
		pfd[i].revents = 0;
		pfd[GFXVM_SLOTS + i].fd = t->port[i].cfd;
		pfd[GFXVM_SLOTS + i].events = POLLIN;
		pfd[GFXVM_SLOTS + i].revents = 0;
		if (t->port[i].cfd != -1 && t->port[i].xout) {
			wait = t->port[i].xdeadline > now ?
			    t->port[i].xdeadline - now : 1;
			if (soonest == 0 || wait < soonest)
				soonest = wait;
		}
		if (!t->fr[i].out)
			continue;
		wait = t->fr[i].deadline > now ? t->fr[i].deadline - now : 1;
		if (!t->fr[i].sent && wait > VGT_WAIT_MS * NS_MS)
			wait = VGT_WAIT_MS * NS_MS;
		if (soonest == 0 || wait < soonest)
			soonest = wait;
	}
	if (soonest == 0)
		return (-1);
	return ((int)((soonest + NS_MS - 1) / NS_MS));
}

/* The MAPX's port, while its tag is current and the port open; or NULL. */
static struct vgt_port *
mapx_port(struct vgt_trunk *t, int s)
{
	struct vgt_port	*p = &t->port[s];

	if (!p->live || p->tag != t->fr[s].tag || p->fd == -1)
		return (NULL);
	return (p);
}

/* The slot's port, live and open, served from its queue: its MAPX is done. */
static void
slot_drain(struct vgt_trunk *t, int s, uint64_t now)
{
	struct vgt_port	*p = &t->port[s];

	if (p->live && p->fd != -1)
		drain(t, p, now);
}

/*
 * The slot's channel is over: closed, and its port with it, a MAPX out
 * or not.  Its vmm-gfx is gone or broke its channel, so the client has
 * no GPU: its device ends now, not when the gfx VM's own vmm-gfx for
 * it fails (decision 45: a dead slot, the port closed, no strike).
 */
static void
frame_end(struct vgt_trunk *t, int s, uint64_t now)
{
	struct vgt_frame	*f = &t->fr[s];
	struct vgt_port		*p;

	if (f->fd != -1)
		(void)close(f->fd);
	f->fd = -1;
	p = &t->port[s];
	if (p->live && p->fd != -1)
		port_close(t, p);
	f->out = 0;
	slot_drain(t, s, now);
}

/* A dma-buf of at least size bytes, as the client's VMM checks it. */
static int
dmabuf_ok(int fd, uint64_t size)
{
	struct statfs	sfs;
	struct stat	st;

	return (fstatfs(fd, &sfs) == 0 && fstat(fd, &st) == 0 &&
	    (unsigned long)sfs.f_type == DMA_BUF_MAGIC && st.st_size >= 0 &&
	    (uint64_t)st.st_size >= size);
}

/* The client's MAP_REPLY: code, and with OK the cache type and fd. */
static int
map_reply_send(struct vgt_port *p, uint64_t seq, uint32_t code,
    uint32_t cache, uint64_t size, int fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct vgw_map_reply	r;
	struct msghdr		msg;
	struct iovec		iov;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	if (fd != -1) {
		r.cache = cache;
		r.size = size;
	}
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (fd != -1) {
		memset(&cm, 0, sizeof(cm));
		cm.h.cmsg_level = SOL_SOCKET;
		cm.h.cmsg_type = SCM_RIGHTS;
		cm.h.cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(&cm.h), &fd, sizeof(int));
		msg.msg_control = cm.b;
		msg.msg_controllen = CMSG_SPACE(sizeof(int));
	}
	if (sendmsg(p->fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(r))
		return (-1);
	p->st.down_msgs++;
	p->st.down_bytes += sizeof(r);
	return (0);
}

/*
 * The EXPORTX's reply, for port p: to the compositor, its EXPORT still
 * out, as EXPORT_REPLY -- OK with the one dma-buf, or the code not OK
 * with none; a reply of another shape closes the port, as a MAPX's
 * does.  The compositor's EXPORT past its deadline: nothing sent.
 */
static void
exportx_done(struct vgt_trunk *t, struct vgt_port *p,
    const struct vgt_frame *f, uint32_t code, int fd, int nfd)
{
	if (code == VGF_OK ? nfd != 1 || !dmabuf_ok(fd, 1) :
	    (code != VGF_UNKNOWN && code != VGF_KIND && code != VGF_FAILED) ||
	    nfd != 0) {
		port_close(t, p);
		return;
	}
	if (!p->xout || p->xseq != f->mapseq)
		return;
	export_reply_send(p, code, code == VGF_OK ? fd : -1);
}

/*
 * One message on slot s's channel: the MAPX_REPLY or EXPORTX_REPLY its
 * request waits for, with one dma-buf when OK; else the channel is over.
 * The port's queue then served.  The two replies keep their code and
 * res at one place.
 */
static void
frame_read(struct vgt_trunk *t, int s, uint64_t now)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	struct vgt_frame	*f = &t->fr[s];
	struct vgf_mapx_reply	 r;
	struct vgt_port		*p;
	struct cmsghdr		*c;
	struct msghdr		 msg;
	struct iovec		 iov;
	uint8_t			 buf[VGF_READ];
	ssize_t			 n;
	uint32_t		 type;
	int			 fds[2], nfd = 0, i, bad = 0;

	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	n = recvmsg(f->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n == -1 && (errno == EAGAIN || errno == EINTR))
		return;
	for (c = n > 0 ? CMSG_FIRSTHDR(&msg) : NULL; c != NULL;
	    c = CMSG_NXTHDR(&msg, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
			bad = 1;
			continue;
		}
		for (i = 0; i < (int)((c->cmsg_len - CMSG_LEN(0)) /
		    sizeof(int)); i++) {
			if (nfd < 2)
				memcpy(&fds[nfd++], CMSG_DATA(c) + i *
				    sizeof(int), sizeof(int));
			else
				bad = 1;
		}
	}
	if (n <= 0 || bad || nfd > 1 ||
	    (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
		goto broke;
	type = vgf_check(buf, (size_t)n);
	if (type != VGF_MAPX_REPLY && type != VGF_EXPORTX_REPLY)
		goto broke;
	memset(&r, 0, sizeof(r));
	memcpy(&r, buf, (size_t)n);
	/* The reply to a MAPX that timed out: one after the last answered. */
	if (r.hdr.seq > f->answered && r.hdr.seq < (f->out ? f->seq :
	    t->fseq + 1))
		goto drop;
	if (!f->out || !f->sent || r.hdr.seq != f->seq || r.res != f->res ||
	    type != (f->exp ? VGF_EXPORTX_REPLY : VGF_MAPX_REPLY))
		goto broke;
	f->out = 0;
	f->answered = f->seq;
	if ((p = mapx_port(t, s)) == NULL) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		slot_drain(t, s, now);	/* its port closed meanwhile */
		return;
	}
	if (f->exp) {
		exportx_done(t, p, f, r.code, nfd == 1 ? fds[0] : -1, nfd);
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		slot_drain(t, s, now);
		return;
	}
	if (r.code == VGF_OK) {
		if (nfd != 1 || r.size != f->size ||
		    r.cache < VGW_CACHE_CACHED || r.cache > VGW_CACHE_WC ||
		    !dmabuf_ok(fds[0], f->size))
			port_close(t, p);
		else if (f->cache != 0 && r.cache != f->cache) {
			if (map_reply_send(p, f->mapseq, VGPU_RESP_ERR_UNSPEC,
			    0, 0, -1) != 0)
				port_close(t, p);
		} else if (map_reply_send(p, f->mapseq, VGPU_RESP_OK_NODATA,
		    r.cache, f->size, fds[0]) != 0)
			port_close(t, p);
		else
			t->mapx_ns = now - (f->deadline -
			    GFXVM_MAPX_MS * NS_MS);
	} else if ((r.code == VGF_UNKNOWN || r.code == VGF_KIND ||
	    r.code == VGF_FAILED) && nfd == 0) {
		if (map_reply_send(p, f->mapseq, VGPU_RESP_ERR_UNSPEC, 0, 0,
		    -1) != 0)
			port_close(t, p);
	} else
		port_close(t, p);
	for (i = 0; i < nfd; i++)
		(void)close(fds[i]);
	slot_drain(t, s, now);
	return;
broke:
	for (i = 0; i < nfd; i++)
		(void)close(fds[i]);
	frame_end(t, s, now);
	return;
drop:
	for (i = 0; i < nfd; i++)
		(void)close(fds[i]);
}

/*
 * One message on the compositor's frame channel of port p: an EXPORT,
 * owed the agent as a record of the frame channel.  The compositor
 * sends one at a time and drops it after its own wait, so a new one
 * replaces one still out, whose late reply is then dropped: the two can
 * meet here while the gfx VM boots, both queued.  Anything else, an
 * EXPORT not past the last, or a hang-up, the channel closed.  The channel
 * takes no descriptor (SO_PASSRIGHTS off), read with no room for one,
 * as a port is, so the call is the filter's.
 */
static void
cfd_read(struct vgt_trunk *t, struct vgt_port *p, uint64_t now)
{
	struct vgf_export	x;
	struct msghdr		msg;
	struct iovec		iov;
	uint8_t			buf[VGF_READ];
	ssize_t			n;

	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = recvmsg(p->cfd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n == -1 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0 || vgf_check(buf, (size_t)n) != VGF_EXPORT || !p->live) {
		cfd_close(p);
		return;
	}
	memcpy(&x, buf, sizeof(x));
	if (x.pad != 0 || x.hdr.seq <= p->xlast) {
		cfd_close(p);
		return;
	}
	p->xout = 1;
	p->xseq = x.hdr.seq;
	p->xlast = x.hdr.seq;
	p->xres = x.res;
	p->xdeadline = now + GFXVM_EXPORT_MS * NS_MS;
	out_add(t, VGT_OUT_FRAME | VGF_EXPORT, p->tag, x.res, x.hdr.seq, 0);
}

void
vgt_frame(struct vgt_trunk *t, struct pollfd *pfd, uint64_t now)
{
	struct vgt_port	*p;
	int		 s;

	for (s = 0; s < GFXVM_SLOTS; s++) {
		p = &t->port[s];
		if (p->cfd != -1 && pfd != NULL &&
		    pfd[GFXVM_SLOTS + s].fd == p->cfd &&
		    pfd[GFXVM_SLOTS + s].revents != 0)
			cfd_read(t, p, now);
		/* The compositor has dropped it: a late reply dropped too. */
		if (p->xout && now >= p->xdeadline)
			p->xout = 0;
	}
	for (s = 0; s < GFXVM_SLOTS; s++) {
		if (t->fr[s].fd != -1 && pfd != NULL &&
		    pfd[s].fd == t->fr[s].fd && pfd[s].revents != 0)
			frame_read(t, s, now);
		if (t->fr[s].out && !t->fr[s].sent && now < t->fr[s].deadline) {
			if ((p = mapx_port(t, s)) == NULL) {
				t->fr[s].out = 0;	/* its port closed */
				slot_drain(t, s, now);
			} else {
				frame_send(t, p, 1);
				if (!t->fr[s].out)
					slot_drain(t, s, now);
			}
			continue;
		}
		if (!t->fr[s].out || now < t->fr[s].deadline)
			continue;
		/* No reply in time: its port closed, a late one dropped. */
		t->fr[s].out = 0;
		if ((p = mapx_port(t, s)) != NULL)
			port_close(t, p);
		slot_drain(t, s, now);
	}
}
