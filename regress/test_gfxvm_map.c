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
 * test_gfxvm_map -- the GEM leg of the gfx VM's trunk (vmm/vgfx_trunk.c;
 * doc/design-gfx-vm.md, decisions 37 to 45), on fakes: the slots'
 * devices a table of blobs behind vgt_ops, each slot's vmm-gfx in dom0
 * the other end of its frame channel, answered here.  A client's MAP,
 * the gfx VM's GEM record for it, the MAPX on that slot's channel alone,
 * and the client's MAP_REPLY with the dma-buf (a udmabuf, where
 * /dev/udmabuf opens) and the cache type; every G refused -- not held,
 * made before the ADD, smaller, not MAPPABLE, of a MAP never made,
 * with no -Y -- and the dead slot's port closed with no strike; every
 * reply refused -- another size, a memfd, no descriptor, two, one that
 * answers no MAPX -- and UNKNOWN, an honest race, and a cache type not
 * the gfx VM's own map's (decision 52), each a MAP_REPLY not OK;
 * the deadline and the late reply dropped; the tag's records held behind
 * its MAPX, in order, others not; the queue's bounds.  The EXPORT
 * relay: the compositor's EXPORT up, G held and EXPORTX on the slot's
 * channel alone, the dma-buf back in its EXPORT_REPLY; a code not OK
 * passed on; a new one replacing one out; the deadline; behind a MAPX; every G
 * and reply refused; a DEL taking back its EXPORT.  Then the good path
 * under the gfx VM's filter, and its latency through the fake, said.
 */

#define _GNU_SOURCE

#include "vmm/vgpu_trunk.h"
#include "vmm/vgpu_frame.h"
#include "vmm/virtio_mmio.h"
#include "vmm/vmm.h"
#include "lib/libsession/net_switch.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/wait.h>

#include <linux/udmabuf.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SEG		16384
#define NS		1000000000ULL
#define MS		1000000ULL
#define SIZE		8192		/* the blobs' */
#define BLOBS		8
#define ROUNDS		2000		/* the latency's */


/* vm_halt is the VMM's; the filter's file needs none of it here. */
int	vmm_halt;

static struct vgt_trunk	t;
static int		mon = -1, ctl = -1;	/* -W: monitor's, VMM's */
static int		peer[GFXVM_SLOTS];	/* each slot's dom0 end */
static uint8_t		rx[3 * SEG];
static struct iovec	dst[3];
static uint64_t		now = 1000 * NS;
static int		have_udmabuf;

/* The slots' devices: blobs, and whether each device is dead. */
static struct {
	uint32_t	slot;
	uint32_t	res;
	uint32_t	flags;
	uint64_t	size;
	uint64_t	born;
	uint32_t	cache;		/* the gfx VM's own map; 0 none */
	int		unmade;		/* its BLOB_CREATE not yet answered */
} blob[BLOBS];
static uint64_t	made[GFXVM_SLOTS + 1];
static int	dead[GFXVM_SLOTS + 1];

static uint64_t
fake_mark(uint32_t slot)
{
	return (made[slot]);
}

static int
fake_gem(uint32_t slot, uint32_t res, uint64_t size,
    uint64_t mark, uint32_t *cache)
{
	int	i;

	*cache = 0;
	if (dead[slot])
		return (-2);
	for (i = 0; i < BLOBS; i++)
		if (blob[i].slot == slot && blob[i].res == res &&
		    blob[i].born > mark && blob[i].size >= size &&
		    (blob[i].flags & VGPU_BLOB_FLAG_MAPPABLE)) {
			*cache = blob[i].cache;
			return (blob[i].unmade ? 1 : 0);
		}
	return (-1);
}

static int
fake_exp(uint32_t slot, uint32_t res, uint64_t mark)
{
	int	i;

	if (dead[slot])
		return (-2);
	for (i = 0; i < BLOBS; i++)
		if (blob[i].slot == slot && blob[i].res == res &&
		    blob[i].born > mark &&
		    (blob[i].flags & VGPU_BLOB_FLAG_SHAREABLE))
			return (blob[i].unmade ? 1 : 0);
	return (-1);
}

static const struct vgt_ops	fake_ops = {
	.mark = fake_mark,
	.gem = fake_gem,
	.exp = fake_exp,
};

/* A blob made on slot's device now. */
static void
make(int i, uint32_t slot, uint32_t res, uint32_t flags, uint64_t size)
{
	blob[i].slot = slot;
	blob[i].res = res;
	blob[i].flags = flags;
	blob[i].size = size;
	blob[i].born = ++made[slot];
	blob[i].cache = 0;
	blob[i].unmade = 0;
}

/* A fresh trunk, its frame channels, and with ops the slots' devices. */
static void
fresh(int with_ops)
{
	int	sv[2], ffd[GFXVM_SLOTS], i;

	if (ctl != -1) {
		vgt_close(&t);
		(void)close(mon);
		(void)close(ctl);
		for (i = 0; i < GFXVM_SLOTS; i++)
			(void)close(peer[i]);
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	mon = sv[0];
	ctl = sv[1];
	vgt_init(&t, GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	/* vmm-gfx's end takes none, as -F's; the VMM's takes the dma-buf. */
	for (i = 0; i < GFXVM_SLOTS; i++) {
		if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, sv) != 0)
			err(1, "net_rights_pair");
		ffd[i] = sv[0];
		peer[i] = sv[1];
	}
	vgt_frames(&t, ffd, with_ops ? &fake_ops : NULL);
	memset(blob, 0, sizeof(blob));
	memset(made, 0, sizeof(made));
	memset(dead, 0, sizeof(dead));
	dst[0].iov_base = rx;
	dst[0].iov_len = SEG;
	dst[1].iov_base = rx + SEG;
	dst[1].iov_len = SEG;
	dst[2].iov_base = rx + 2 * SEG;
	dst[2].iov_len = SEG;
}

/* A client in slot: the client's end, which takes descriptors. */
static int
client(uint32_t slot)
{
	struct vgt_ctl	rec;
	uint32_t	got;
	int		sv[2];

	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv) != 0)
		err(1, "net_rights_pair");
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_ADD;
	rec.slot = slot;
	rec.ram = 1ULL << 30;
	if (vgt_ctl_send(mon, &rec, sv[0], -1) != 0)
		err(1, "vgt_ctl_send");
	(void)close(sv[0]);
	if (vgt_ctl(&t, ctl, now, &got) != 0)
		err(1, "vgt_ctl");
	return (sv[1]);
}

/* The monitor's DEL of slot: vgt_ctl's answer, errno in *e. */
static int
del_slot(uint32_t slot, int *e)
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

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t	x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y);
}

/* The trunk's records out, as the io thread takes them, all of them. */
static void
up_all(void)
{
	struct pollfd	pfd[GFXVM_SLOTS];

	for (;;) {
		if (vgt_pending(&t)) {
			(void)vgt_up(&t, pfd, dst, 3, now);
			continue;
		}
		(void)vgt_poll(&t, pfd, 1, now);
		(void)poll(pfd, GFXVM_SLOTS, 0);
		if (vgt_up(&t, pfd, dst, 3, now) <= 0)
			return;
	}
}

/* The client's MAP of res, seq, size, taken up by the trunk. */
static void
map(int c, uint64_t seq, uint32_t res, uint64_t size)
{
	struct vgw_map	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGW_MAP;
	m.hdr.len = sizeof(m);
	m.hdr.seq = seq;
	m.res = res;
	m.size = size;
	if (send(c, &m, sizeof(m), 0) != sizeof(m))
		err(1, "send");
	up_all();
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
	return (vgt_down(&t, buf, sizeof(h) + len, now));
}

/* The gfx VM's GEM record for tag's MAP seq: G res. */
static int
gem(uint32_t tag, uint64_t seq, uint32_t res)
{
	struct vgt_gem	g;

	memset(&g, 0, sizeof(g));
	g.hdr.type = VGT_MAP_REPLY;
	g.hdr.len = sizeof(g);
	g.hdr.seq = seq;
	g.kind = VGT_KIND_GEM;
	g.res = res;
	return (down(VGT_CHAN_TRUNK, tag, &g, sizeof(g)));
}

static int
signaled(uint32_t tag, uint64_t fence)
{
	struct vgw_fence	f;

	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE_SIGNALED;
	f.hdr.len = sizeof(f);
	f.hdr.seq = fence;
	f.fence = fence;
	return (down(VGT_CHAN_WIRE, tag, &f, sizeof(f)));
}

/* The MAPX slot's vmm-gfx got, or 0 for none. */
static int
mapx_got(uint32_t slot, struct vgf_mapx *x)
{
	struct pollfd	p;

	p.fd = peer[slot - 1];
	p.events = POLLIN;
	if (poll(&p, 1, 0) != 1)
		return (0);
	return (recv(peer[slot - 1], x, sizeof(*x), 0) == sizeof(*x) &&
	    vgf_check((uint8_t *)x, sizeof(*x)) == VGF_MAPX);
}

/* Slot's vmm-gfx answers: code, res, cache, size and nfd copies of fd. */
static void
answer(uint32_t slot, uint64_t seq, uint32_t code, uint32_t res,
    uint32_t cache, uint64_t size, int fd, int nfd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	struct vgf_mapx_reply	r;
	struct msghdr		msg;
	struct iovec		iov;
	int			fds[2] = { fd, fd };

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_MAPX_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.res = res;
	r.cache = cache;
	r.size = size;
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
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
	if (sendmsg(peer[slot - 1], &msg, 0) != (ssize_t)sizeof(r))
		err(1, "sendmsg");
}

/* The io thread's turn at the frame channels. */
static void
frames(void)
{
	struct pollfd	pfd[VGT_FRAME_FDS];

	(void)vgt_frame_poll(&t, pfd, now);
	(void)poll(pfd, VGT_FRAME_FDS, 0);
	vgt_frame(&t, pfd, now);
}

/* A sealed memfd of size. */
static int
mfd_of(uint64_t size)
{
	int	fd;

	if ((fd = memfd_create("gem", MFD_CLOEXEC | MFD_ALLOW_SEALING)) == -1 ||
	    ftruncate(fd, (off_t)size) != 0 ||
	    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0)
		err(1, "memfd");
	return (fd);
}

/* A dma-buf of size, as i915's would be: a udmabuf, or -1. */
static int
dmabuf_of(uint64_t size)
{
	struct udmabuf_create	c;
	int			dev, mfd, fd;

	if ((dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) == -1)
		return (-1);
	mfd = mfd_of(size);
	memset(&c, 0, sizeof(c));
	c.memfd = (uint32_t)mfd;
	c.flags = UDMABUF_FLAGS_CLOEXEC;
	c.size = size;
	fd = ioctl(dev, UDMABUF_CREATE, &c);
	(void)close(mfd);
	(void)close(dev);
	return (fd);
}

/*
 * The client's next message: a MAP_REPLY into r, its descriptor into
 * *fd (-1 none); the type, 0 none.
 */
static uint32_t
reply(int c, void *m, size_t len, int *fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct cmsghdr	*cp;
	struct msghdr	 msg;
	struct iovec	 iov;
	ssize_t		 n;
	uint8_t		 buf[64];

	*fd = -1;
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	if ((n = recvmsg(c, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC)) <= 0)
		return (0);
	if ((cp = CMSG_FIRSTHDR(&msg)) != NULL &&
	    cp->cmsg_type == SCM_RIGHTS)
		memcpy(fd, CMSG_DATA(cp), sizeof(int));
	memcpy(m, buf, (size_t)n < len ? (size_t)n : len);
	return (vgw_check(buf, (size_t)n));
}

static int
is_dmabuf(int fd)
{
	struct statfs	s;

	return (fd != -1 && fstatfs(fd, &s) == 0 &&
	    (unsigned long)s.f_type == 0x444d4142);
}

static int
hung(int fd)
{
	struct pollfd	p;

	p.fd = fd;
	p.events = POLLIN;
	p.revents = 0;
	return (poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
}

/* The good path: G held, MAPX, the dma-buf, the client's MAP_REPLY. */
static void
test_good(void)
{
	struct vgw_map_reply	r;
	struct vgf_mapx		x;
	int			c1, c2, fd = -1, got = -1;

	fresh(1);
	c1 = client(1);
	c2 = client(2);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c1, 5, 70, SIZE);
	tally_check(gem(0, 5, 7) == 0 && t.strikes == 0 && mapx_got(1, &x) &&
	    x.res == 7 && x.size == SIZE && x.pad == 0 && !mapx_got(2, &x),
	    "a GEM record of a held G: MAPX on slot 1's channel alone, G and "
	    "the size the client's MAP kept");
	if (!have_udmabuf) {
		fprintf(stderr, "  skip: no /dev/udmabuf: the dma-buf legs\n");
		(void)close(c1);
		(void)close(c2);
		return;
	}
	fd = dmabuf_of(SIZE);
	answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, fd, 1);
	(void)close(fd);
	frames();
	tally_check(reply(c1, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.hdr.seq == 5 && r.code == VGPU_RESP_OK_NODATA &&
	    r.cache == VGW_CACHE_CACHED && r.size == SIZE && is_dmabuf(got) &&
	    t.port[0].nopen == 0 && !t.fr[0].out && t.strikes == 0,
	    "its reply's dma-buf goes to the client in a MAP_REPLY of the "
	    "MAP's seq, the cache type and the size; the MAP closed");
	if (got != -1)
		(void)close(got);
	(void)close(c1);
	(void)close(c2);
}

/*
 * Each G refused: not held, too old, smaller than the MAP, not MAPPABLE.
 * A larger one is taken, the MAPX of the MAP's size: anv puts its
 * compression data behind the memory on Meteor Lake and later.
 */
static void
test_refused_g(void)
{
	struct vgf_mapx	x;
	int		c, c2, e;

	fresh(1);
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);	/* before the ADD */
	c = client(1);
	c2 = client(2);
	up_all();
	make(1, 2, 8, VGPU_BLOB_FLAG_MAPPABLE, SIZE);	/* slot 2's */
	make(2, 1, 9, VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	make(3, 1, 10, VGPU_BLOB_FLAG_MAPPABLE, 2 * SIZE);
	map(c, 1, 0, SIZE);
	tally_check(gem(0, 1, 7) == 0 && hung(c) && t.strikes == 1 &&
	    !mapx_got(1, &x) && !hung(c2),
	    "a G made before the port's ADD: a strike, its port closed, no "
	    "MAPX, the others open");
	(void)close(c);
	(void)del_slot(1, &e);
	c = client(1);
	up_all();
	map(c, 1, 0, SIZE);
	tally_check(gem(4, 1, 8) == 0 && hung(c) && t.strikes == 2 &&
	    !mapx_got(1, &x), "another slot's G: a strike, closed");
	(void)close(c);
	fresh(1);
	c = client(1);
	up_all();
	make(2, 1, 9, VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	map(c, 1, 0, SIZE);
	tally_check(gem(0, 1, 9) == 0 && hung(c) && t.strikes == 1,
	    "a G not MAPPABLE: a strike, closed");
	(void)close(c);
	fresh(1);
	c = client(1);
	up_all();
	make(3, 1, 10, VGPU_BLOB_FLAG_MAPPABLE, SIZE / 2);
	map(c, 1, 0, SIZE);
	tally_check(gem(0, 1, 10) == 0 && hung(c) && t.strikes == 1,
	    "a G smaller than the MAP kept: a strike, closed");
	(void)close(c);
	fresh(1);
	c = client(1);
	up_all();
	make(3, 1, 10, VGPU_BLOB_FLAG_MAPPABLE, 2 * SIZE);
	map(c, 1, 0, SIZE);
	tally_check(gem(0, 1, 10) == 0 && !hung(c) && t.strikes == 0 &&
	    mapx_got(1, &x) && x.res == 10 && x.size == SIZE,
	    "a G larger than the MAP kept: MAPX of the MAP's size");
	(void)close(c);
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	tally_check(gem(0, 2, 7) == 0 && hung(c) && t.strikes == 1,
	    "a GEM record of a MAP never made: a strike, closed");
	(void)close(c);
	fresh(1);
	c = client(1);
	up_all();
	tally_check(gem(0, 1, 77) == 0 && hung(c) && t.strikes == 1,
	    "a G never held: a strike, closed");
	(void)close(c);
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	dead[1] = 1;
	tally_check(gem(0, 1, 7) == 0 && hung(c) && t.strikes == 0 &&
	    !mapx_got(1, &x),
	    "a dead slot's GEM record: its port closed, no strike");
	(void)close(c);
	fresh(0);
	c = client(1);
	up_all();
	map(c, 1, 0, SIZE);
	tally_check(gem(0, 1, 7) == 0 && hung(c) && t.strikes == 1,
	    "a GEM record with no -Y: a strike, closed");
	(void)close(c);
}

/* Each reply refused, UNKNOWN answered, the deadline, a late reply. */
static void
test_replies(void)
{
	struct vgw_map_reply	r;
	struct vgf_mapx		x, x2;
	int			c, c2, e, fd, got, ok;

	if (!have_udmabuf)
		fprintf(stderr, "  skip: no /dev/udmabuf: a dma-buf of "
		    "another size\n");
	else {
		fresh(1);
		c = client(1);
		up_all();
		make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
		map(c, 1, 0, SIZE);
		(void)gem(0, 1, 7);
		(void)mapx_got(1, &x);
		fd = dmabuf_of(SIZE / 2);
		answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, fd, 1);
		(void)close(fd);
		frames();
		tally_check(hung(c) && t.fr[0].fd != -1 && t.strikes == 0,
		    "a dma-buf smaller than the MAP: the port closed, the "
		    "channel kept");
		(void)close(c);
	}
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)mapx_got(1, &x);
	fd = mfd_of(SIZE);
	answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, fd, 1);
	(void)close(fd);
	frames();
	tally_check(hung(c), "a memfd, not a dma-buf: the port closed");
	(void)close(c);

	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)mapx_got(1, &x);
	answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, -1, 0);
	frames();
	tally_check(hung(c), "OK with no descriptor: the port closed");
	(void)close(c);

	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)mapx_got(1, &x);
	fd = mfd_of(SIZE);
	answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, fd, 2);
	(void)close(fd);
	frames();
	tally_check(hung(c) && t.fr[0].fd == -1,
	    "two descriptors: the channel ends, and the port its MAPX was for");
	(void)close(c);

	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 4, 0, SIZE);
	(void)gem(0, 4, 7);
	(void)mapx_got(1, &x);
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	tally_check(reply(c, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    got == -1 &&
	    r.hdr.seq == 4 && r.code == VGPU_RESP_ERR_UNSPEC && !hung(c) &&
	    t.strikes == 0 && t.fr[0].fd != -1,
	    "UNKNOWN, the gfx VM's unref racing: a MAP_REPLY not OK, the port "
	    "kept, no strike");
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	tally_check(t.fr[0].fd == -1 && hung(c) && t.strikes == 0,
	    "a reply that answers no MAPX ends the slot's channel, and its "
	    "port with it, no strike: the slot has no GPU to give");
	tally_check(gem(0, 5, 7) == 0 && t.strikes == 0,
	    "and a late GEM record for its tag is dropped, no strike");
	(void)close(c);

	/*
	 * Decision 52: the reply's cache type the one of the gfx VM's own
	 * map of G, when it has one: another a MAP_REPLY not OK; the same,
	 * write-combined as anv maps what it exports, the client's map.
	 */
	if (!have_udmabuf)
		fprintf(stderr, "  skip: no /dev/udmabuf: the cache types\n");
	else {
		fresh(1);
		c = client(1);
		up_all();
		make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
		blob[0].cache = VGW_CACHE_CACHED;
		map(c, 6, 0, SIZE);
		(void)gem(0, 6, 7);
		(void)mapx_got(1, &x);
		fd = dmabuf_of(SIZE);
		answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_WC, SIZE, fd, 1);
		(void)close(fd);
		frames();
		tally_check(reply(c, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
		    got == -1 && r.hdr.seq == 6 &&
		    r.code == VGPU_RESP_ERR_UNSPEC && !hung(c) &&
		    t.strikes == 0 && t.fr[0].fd != -1,
		    "a write-combined dma-buf of what the gfx VM maps cached: a "
		    "MAP_REPLY not OK, no descriptor, the port and the channel "
		    "kept, no strike");
		make(1, 1, 8, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
		blob[1].cache = VGW_CACHE_WC;
		map(c, 7, 0, SIZE);
		(void)gem(0, 7, 8);
		(void)mapx_got(1, &x);
		fd = dmabuf_of(SIZE);
		answer(1, x.hdr.seq, VGF_OK, 8, VGW_CACHE_WC, SIZE, fd, 1);
		(void)close(fd);
		frames();
		tally_check(reply(c, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
		    r.hdr.seq == 7 && r.code == VGPU_RESP_OK_NODATA &&
		    r.cache == VGW_CACHE_WC && is_dmabuf(got) && !hung(c),
		    "a write-combined dma-buf of what the gfx VM maps so: the "
		    "client's MAP_REPLY with it, write-combined");
		if (got != -1)
			(void)close(got);
		(void)close(c);
	}

	/* The deadline, then the late reply dropped, the channel kept. */
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)mapx_got(1, &x);
	now += GFXVM_MAPX_MS * MS - 1;
	frames();
	tally_check(!hung(c) && t.fr[0].out, "a MAPX just inside its deadline: "
	    "the port open");
	now += 1;
	frames();
	tally_check(hung(c) && !t.fr[0].out && t.strikes == 0,
	    "a MAPX not answered in GFXVM_MAPX_MS: its port closed");
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	tally_check(t.fr[0].fd != -1,
	    "its late reply dropped, the channel kept");
	(void)close(c);

	/* A late reply after the slot's next MAPX went: dropped too. */
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)mapx_got(1, &x);
	now += GFXVM_MAPX_MS * MS;
	frames();
	(void)close(c);
	(void)del_slot(1, &e);
	c2 = client(1);
	up_all();
	make(1, 1, 8, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c2, 2, 0, SIZE);
	(void)gem(4, 2, 8);
	ok = mapx_got(1, &x2) && x2.res == 8;
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	answer(1, x2.hdr.seq, VGF_UNKNOWN, 8, 0, 0, -1, 0);
	frames();
	tally_check(ok && t.fr[0].fd != -1 &&
	    reply(c2, &r, sizeof(r), &got) == VGW_MAP_REPLY && r.hdr.seq == 2,
	    "a late reply that comes after the slot's next MAPX: dropped, "
	    "the channel kept, the next answered");
	(void)close(c2);

	/*
	 * A port closed and its slot added again while its MAPX is out:
	 * the new client's GEM record waits for the slot, its reply drops,
	 * then the new MAPX goes, the channel kept.
	 */
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)mapx_got(1, &x);
	(void)del_slot(1, &e);
	(void)close(c);
	c2 = client(1);
	up_all();
	make(1, 1, 8, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c2, 2, 0, SIZE);
	tally_check(gem(4, 2, 8) == 0 && !mapx_got(1, &x2) &&
	    t.port[0].nheld == 1 && t.strikes == 0,
	    "a deleted port's MAPX still out: the slot's next client's GEM "
	    "record waits for it");
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	ok = mapx_got(1, &x2) && x2.res == 8 && t.fr[0].fd != -1;
	answer(1, x2.hdr.seq, VGF_UNKNOWN, 8, 0, 0, -1, 0);
	frames();
	tally_check(ok && reply(c2, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.hdr.seq == 2 && t.fr[0].fd != -1,
	    "its reply dropped, then the new MAPX out and answered, the "
	    "channel kept");
	(void)close(c2);
}

/* The tag's records behind its MAPX, in order; another tag's not. */
static void
test_queue(void)
{
	struct vgw_map_reply	r;
	struct vgw_fence	f;
	struct vgf_mapx		x, x2;
	struct vgw_capset	cs;
	uint8_t			capset[sizeof(struct vgw_capset) + 64];
	int			c1, c2, got, i, ok;

	fresh(1);
	c1 = client(1);
	c2 = client(2);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	make(1, 1, 8, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c1, 1, 0, SIZE);
	map(c1, 2, 0, SIZE);
	(void)gem(0, 1, 7);
	(void)signaled(0, 11);
	(void)gem(0, 2, 8);
	(void)signaled(0, 12);
	(void)signaled(1, 21);
	tally_check(mapx_got(1, &x) && !mapx_got(1, &x2) &&
	    reply(c1, &r, sizeof(r), &got) == 0 &&
	    reply(c2, &f, sizeof(f), &got) == VGW_FENCE_SIGNALED &&
	    f.fence == 21 && t.port[0].nheld == 3,
	    "behind a MAPX its tag's records wait, a second GEM record too; "
	    "another tag's go on");
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	ok = reply(c1, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.hdr.seq == 1 && reply(c1, &f, sizeof(f), &got) ==
	    VGW_FENCE_SIGNALED && f.fence == 11 && mapx_got(1, &x2) &&
	    x2.res == 8 && reply(c1, &f, sizeof(f), &got) == 0 &&
	    t.port[0].nheld == 1;
	tally_check(ok,
	    "the reply: its MAP_REPLY first, then the queue in order "
	    "up to the next GEM record, whose MAPX goes out");
	answer(1, x2.hdr.seq, VGF_UNKNOWN, 8, 0, 0, -1, 0);
	frames();
	tally_check(reply(c1, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.hdr.seq == 2 && reply(c1, &f, sizeof(f), &got) ==
	    VGW_FENCE_SIGNALED && f.fence == 12 && t.port[0].nheld == 0 &&
	    t.strikes == 0, "and its reply, then the rest");

	/* The queue's bounds: VGT_HELD_MAX records, VGT_HELD_LEN each. */
	map(c1, 3, 0, SIZE);
	(void)gem(0, 3, 7);
	for (i = 0; i < VGT_HELD_MAX; i++)
		(void)signaled(0, 100 + (uint64_t)i);
	tally_check(!hung(c1) && t.port[0].nheld == VGT_HELD_MAX,
	    "the queue holds VGT_HELD_MAX records");
	(void)signaled(0, 99);
	tally_check(hung(c1) && t.strikes == 1 && t.port[0].nheld == 0,
	    "one past it: a strike, the port closed, its queue dropped");
	(void)close(c1);
	(void)close(c2);

	fresh(1);
	c1 = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c1, 1, 0, SIZE);
	(void)gem(0, 1, 7);
	memset(&cs, 0, sizeof(cs));
	cs.hdr.type = VGW_CAPSET;
	cs.hdr.len = sizeof(capset);
	cs.size = 64;
	memset(capset, 0, sizeof(capset));
	memcpy(capset, &cs, sizeof(cs));
	(void)down(VGT_CHAN_WIRE, 0, capset, sizeof(capset));
	tally_check(hung(c1) && t.strikes == 1,
	    "a record past VGT_HELD_LEN behind a MAPX: a strike, closed");
	(void)close(c1);
}

/*
 * The good path in a child under the gfx VM's filter, as the VMM runs
 * it: MAPX sent, the reply's dma-buf checked (fstatfs) and sent on
 * (sendmsg).  Then ROUNDS of it timed: the GEM record down to the
 * client's MAP_REPLY, the fake answering at once.
 */
static void
test_filter_latency(void)
{
	struct vgw_map_reply	r;
	struct vgf_mapx		x;
	uint64_t		lat[ROUNDS], t0;
	struct timespec		ts;
	pid_t			pid;
	int			c, fd, got, st, i, p[2];

	if (!have_udmabuf) {
		fprintf(stderr, "  skip: no /dev/udmabuf: the filter's leg "
		    "and the latency\n");
		return;
	}
	fresh(1);
	c = client(1);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	fd = dmabuf_of(SIZE);
	if (pipe(p) != 0)
		err(1, "pipe");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		if (vmm_seccomp_install(0, ctl, NULL, 0, 0, NULL, 0) != 0)
			_exit(3);
		/* The child is the VMM: its turn waits for the reply. */
		map(c, 1, 0, SIZE);
		(void)gem(0, 1, 7);
		(void)write(p[1], "g", 1);
		for (i = 0; i < 2000 && t.fr[0].out; i++) {
			(void)poll(NULL, 0, 1);
			frames();
		}
		_exit(t.fr[0].out ? 4 : 0);
	}
	(void)read(p[0], &st, 1);
	(void)poll(NULL, 0, 50);
	if (mapx_got(1, &x))
		answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, fd, 1);
	tally_check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 &&
	    reply(c, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.code == VGPU_RESP_OK_NODATA && is_dmabuf(got),
	    "under the gfx VM's filter: MAPX out, the dma-buf checked and "
	    "sent on, nothing killed");
	if (got != -1)
		(void)close(got);
	(void)close(p[0]);
	(void)close(p[1]);

	for (i = 0; i < ROUNDS; i++) {
		map(c, 10 + (uint64_t)i, 0, SIZE);
		(void)clock_gettime(CLOCK_MONOTONIC, &ts);
		t0 = (uint64_t)ts.tv_sec * NS + (uint64_t)ts.tv_nsec;
		(void)gem(0, 10 + (uint64_t)i, 7);
		if (!mapx_got(1, &x))
			break;
		answer(1, x.hdr.seq, VGF_OK, 7, VGW_CACHE_CACHED, SIZE, fd, 1);
		frames();
		if (reply(c, &r, sizeof(r), &got) != VGW_MAP_REPLY)
			break;
		(void)clock_gettime(CLOCK_MONOTONIC, &ts);
		lat[i] = (uint64_t)ts.tv_sec * NS + (uint64_t)ts.tv_nsec - t0;
		(void)close(got);
	}
	tally_check(i == ROUNDS, "a GEM record to its MAP_REPLY, ROUNDS times");
	if (i == ROUNDS) {
		qsort(lat, ROUNDS, sizeof(lat[0]), cmp_u64);
		fprintf(stderr, "test_gfxvm_map: a good MAP through the fake, "
		    "GEM record to the client's MAP_REPLY: p50 %llu us "
		    "p99 %llu us max %llu us over %d\n",
		    (unsigned long long)(lat[ROUNDS / 2] / 1000),
		    (unsigned long long)(lat[ROUNDS * 99 / 100] / 1000),
		    (unsigned long long)(lat[ROUNDS - 1] / 1000), ROUNDS);
	}
	(void)close(fd);
	(void)close(c);
}

/*
 * The EXPORT relay (decisions 54 and 55): a client with its
 * compositor's frame channel; that compositor's EXPORT up as a record of
 * the frame channel; the gfx VM's EXPORT_REPLY of kind GEM, G held to
 * the slot's device and asked for with EXPORTX on that slot's channel
 * alone; the dma-buf to the compositor in its EXPORT_REPLY.
 */
static int
client_fr(uint32_t slot, int *comp)
{
	struct vgt_ctl	rec;
	uint32_t	got;
	int		sv[2], fp[2];

	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv) != 0 ||
	    net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fp) != 0)
		err(1, "net_rights_pair");
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_ADD;
	rec.slot = slot;
	rec.ram = 1ULL << 30;
	if (vgt_ctl_send(mon, &rec, sv[0], fp[1]) != 0)
		err(1, "vgt_ctl_send");
	(void)close(sv[0]);
	(void)close(fp[1]);
	if (vgt_ctl(&t, ctl, now, &got) != 0)
		err(1, "vgt_ctl");
	*comp = fp[0];
	return (sv[1]);
}

/* The compositor's EXPORT of res, seq, taken by the io thread. */
static void
cexport(int comp, uint64_t seq, uint32_t res)
{
	struct vgf_export	x;

	memset(&x, 0, sizeof(x));
	x.hdr.type = VGF_EXPORT;
	x.hdr.len = sizeof(x);
	x.hdr.seq = seq;
	x.res = res;
	if (send(comp, &x, sizeof(x), 0) != sizeof(x))
		err(1, "send");
	frames();
}

/* The record the trunk sent up last: an EXPORT of tag, seq, res. */
static int
up_export(uint32_t tag, uint64_t seq, uint32_t res)
{
	struct pollfd		pfd[GFXVM_SLOTS];
	struct vgt_hdr		h;
	struct vgf_export	x;

	if (!vgt_pending(&t) || vgt_up(&t, pfd, dst, 3, now) !=
	    (ssize_t)(sizeof(h) + sizeof(x)))
		return (0);
	memcpy(&h, rx, sizeof(h));
	memcpy(&x, rx + sizeof(h), sizeof(x));
	return (h.word == VGT_WORD(VGT_CHAN_FRAME, tag) &&
	    vgf_check((uint8_t *)&x, sizeof(x)) == VGF_EXPORT &&
	    x.hdr.seq == seq && x.res == res);
}

/* The gfx VM's EXPORT_REPLY of kind GEM for tag. */
static int
xgem(uint32_t tag, uint64_t seq, uint32_t code, uint32_t res, uint32_t g)
{
	struct vgt_xgem	x;

	memset(&x, 0, sizeof(x));
	x.hdr.type = VGT_EXPORT_REPLY;
	x.hdr.len = sizeof(x);
	x.hdr.seq = seq;
	x.kind = VGT_KIND_GEM;
	x.code = code;
	x.res = res;
	x.gem = g;
	return (down(VGT_CHAN_TRUNK, tag, &x, sizeof(x)));
}

/* The EXPORTX slot's vmm-gfx got: its seq, or 0 for none. */
static uint64_t
exportx_got(uint32_t slot, uint32_t res)
{
	struct vgf_exportx	x;
	struct pollfd		p;

	p.fd = peer[slot - 1];
	p.events = POLLIN;
	if (poll(&p, 1, 0) != 1 || recv(peer[slot - 1], &x, sizeof(x), 0) !=
	    sizeof(x) || vgf_check((uint8_t *)&x, sizeof(x)) != VGF_EXPORTX ||
	    x.res != res || x.pad != 0)
		return (0);
	return (x.hdr.seq);
}

/* Slot's vmm-gfx's EXPORTX_REPLY: code, res, with fd when not -1. */
static void
xanswer(uint32_t slot, uint64_t seq, uint32_t code, uint32_t res, int fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct vgf_exportx_reply	r;
	struct msghdr			msg;
	struct iovec			iov;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_EXPORTX_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.res = res;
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
	if (sendmsg(peer[slot - 1], &msg, 0) != (ssize_t)sizeof(r))
		err(1, "sendmsg");
}

/* The compositor's EXPORT_REPLY: its code into *code, its fd into *fd. */
static int
creply(int comp, uint64_t seq, uint32_t res, uint32_t *code, int *fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct vgf_export_reply	 r;
	struct cmsghdr		*cp;
	struct msghdr		 msg;
	struct iovec		 iov;

	*fd = -1;
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	if (recvmsg(comp, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) !=
	    (ssize_t)sizeof(r))
		return (0);
	if ((cp = CMSG_FIRSTHDR(&msg)) != NULL && cp->cmsg_type == SCM_RIGHTS)
		memcpy(fd, CMSG_DATA(cp), sizeof(int));
	*code = r.code;
	return (vgf_check((uint8_t *)&r, sizeof(r)) == VGF_EXPORT_REPLY &&
	    r.hdr.seq == seq && r.res == res);
}

static void
test_export(void)
{
	struct vgf_mapx	mx;
	uint64_t	seq = 0;
	uint32_t	code;
	int		c1, c2, comp1, comp2, fd, got;

	fresh(1);
	c1 = client_fr(1, &comp1);
	c2 = client_fr(2, &comp2);
	up_all();
	make(0, 1, 9, VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	make(1, 2, 11, VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	cexport(comp1, 3, 70);
	tally_check(t.port[0].xout && up_export(0, 3, 70),
	    "export: the compositor's EXPORT up as a frame-channel record "
	    "of its tag, its seq and R");
	tally_check(xgem(0, 3, VGF_OK, 70, 9) == 0 && t.strikes == 0 &&
	    (seq = exportx_got(1, 9)) != 0 && exportx_got(2, 9) == 0 &&
	    t.fr[0].out && t.fr[0].exp,
	    "export: a G held to slot 1's device: EXPORTX on its channel "
	    "alone");
	if (have_udmabuf) {
		fd = dmabuf_of(SIZE);
		xanswer(1, seq, VGF_OK, 9, fd);
		(void)close(fd);
		frames();
		tally_check(creply(comp1, 3, 70, &code, &got) &&
		    code == VGF_OK &&
		    is_dmabuf(got) && !t.port[0].xout && !t.fr[0].out,
		    "export: its dma-buf to the compositor in EXPORT_REPLY "
		    "OK of its seq and R");
		if (got != -1)
			(void)close(got);
	} else {
		/* The EXPORTX answered all the same, for the legs after. */
		xanswer(1, seq, VGF_KIND, 9, -1);
		frames();
		(void)creply(comp1, 3, 70, &code, &got);
		fprintf(stderr, "  skip: no /dev/udmabuf: the dma-buf leg\n");
	}

	/* A code not OK goes as it is: no EXPORTX. */
	cexport(comp1, 4, 71);
	(void)up_export(0, 4, 71);
	tally_check(xgem(0, 4, VGF_KIND, 71, 0) == 0 && exportx_got(1,
	    0) == 0 &&
	    creply(comp1, 4, 71, &code, &got) && code == VGF_KIND &&
	    got == -1 && t.strikes == 0,
	    "export: KIND from the gfx VM: the compositor's EXPORT_REPLY "
	    "KIND, no descriptor, no EXPORTX");

	/*
	 * A new EXPORT replaces one out (the compositor dropped it): the
	 * first's reply dropped, the second's sent.  One not past the last
	 * closes the compositor's channel alone.
	 */
	cexport(comp2, 5, 80);
	(void)up_export(1, 5, 80);
	cexport(comp2, 6, 81);
	tally_check(t.port[1].cfd != -1 && t.port[1].xseq == 6 && up_export(1,
	    6,
	    81) && xgem(1, 5, VGF_KIND, 80, 0) == 0 && t.strikes == 0 &&
	    !creply(comp2, 5, 80, &code, &got) && xgem(1, 6, VGF_KIND, 81,
	    0) == 0 && creply(comp2, 6, 81, &code, &got) && code == VGF_KIND,
	    "export: a new EXPORT replaces one out: the first's reply "
	    "dropped, the second's sent");
	cexport(comp2, 6, 82);
	tally_check(t.port[1].cfd == -1 && hung(comp2) && t.port[1].fd != -1,
	    "export: an EXPORT not past the last closes the compositor's "
	    "channel alone");
	(void)close(comp2);

	/* The deadline: forgotten; a late reply dropped, no strike. */
	cexport(comp1, 7, 72);
	(void)up_export(0, 7, 72);
	now += (GFXVM_EXPORT_MS + 1) * MS;
	frames();
	tally_check(!t.port[0].xout && xgem(0, 7, VGF_OK, 72, 9) == 0 &&
	    t.strikes == 0 && exportx_got(1, 9) == 0 && t.port[0].fd != -1,
	    "export: past its deadline forgotten, its late reply dropped");

	/* An EXPORTX waits behind the slot's MAPX, in order. */
	make(2, 1, 12, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	map(c1, 20, 73, SIZE);
	tally_check(gem(0, 20, 12) == 0 && mapx_got(1, &mx),
	    "export: a MAPX out");
	cexport(comp1, 8, 74);
	(void)up_export(0, 8, 74);
	tally_check(xgem(0, 8, VGF_OK, 74, 9) == 0 && exportx_got(1, 9) == 0 &&
	    t.port[0].nheld == 1,
	    "export: its EXPORT_REPLY held behind the MAPX");
	answer(1, mx.hdr.seq, VGF_UNKNOWN, 12, 0, 0, -1, 0);
	frames();
	tally_check((seq = exportx_got(1, 9)) != 0 && t.port[0].nheld == 0,
	    "export: the MAPX answered: the EXPORTX goes");
	/* A memfd for a dma-buf: the port closed, as for a MAPX. */
	fd = mfd_of(SIZE);
	xanswer(1, seq, VGF_OK, 9, fd);
	(void)close(fd);
	frames();
	tally_check(t.port[0].fd == -1 && t.port[0].cfd == -1 && hung(c1),
	    "export: an EXPORTX_REPLY with a memfd closes the port and its "
	    "channel");
	(void)close(c1);
	(void)close(comp1);

	/* G not the slot's, not SHAREABLE, no EXPORT out: bad content. */
	fresh(1);
	c1 = client_fr(1, &comp1);
	c2 = client_fr(2, &comp2);
	got = client_fr(3, &fd);
	up_all();
	make(0, 2, 9, VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	make(1, 2, 10, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	cexport(comp1, 1, 70);
	(void)up_export(0, 1, 70);
	tally_check(xgem(0, 1, VGF_OK, 70, 9) == 0 && t.strikes == 1 &&
	    hung(c1) && exportx_got(1, 9) == 0 && exportx_got(2, 9) == 0,
	    "export: another slot's G: a strike, the port closed");
	cexport(comp2, 1, 70);
	(void)up_export(1, 1, 70);
	tally_check(xgem(1, 1, VGF_OK, 70, 10) == 0 && t.strikes == 2 &&
	    hung(c2),
	    "export: a G not SHAREABLE: a strike");
	tally_check(xgem(2, 1, VGF_OK, 70, 9) == -1 && t.strikes == 3 &&
	    t.ended,
	    "export: a reply to no EXPORT: a strike, the third ends the "
	    "trunk");
	(void)close(c1);
	(void)close(comp1);
	(void)close(c2);
	(void)close(comp2);
	(void)close(got);
	(void)close(fd);

	/* No -Y: an EXPORT_REPLY is bad content. */
	fresh(0);
	c1 = client_fr(1, &comp1);
	up_all();
	cexport(comp1, 1, 70);
	(void)up_export(0, 1, 70);
	tally_check(xgem(0, 1, VGF_OK, 70, 9) == 0 && t.strikes == 1,
	    "export: with no -Y, an EXPORT_REPLY is a strike");
	(void)close(c1);
	(void)close(comp1);

	/* A DEL takes back the EXPORT it owes, and closes the channel. */
	fresh(1);
	c1 = client_fr(1, &comp1);
	up_all();
	cexport(comp1, 1, 70);
	tally_check(vgt_pending(&t) && del_slot(1, &fd) == 0 && hung(comp1) &&
	    t.nout == 1 && t.out[0].type == VGT_DEL,
	    "export: a DEL takes back its EXPORT owed; the compositor's "
	    "channel closed");
	(void)close(c1);
	(void)close(comp1);

	/*
	 * While the trunk takes nothing, EXPORTs one after another (a
	 * compositor's retries, or a flood): one owed, the newest, so the
	 * owed stay within their bound; a DEL takes it back.
	 */
	fresh(1);
	c1 = client_fr(1, &comp1);
	up_all();
	for (seq = 1; seq <= 40; seq++)
		cexport(comp1, seq, 100 + (uint32_t)seq);
	tally_check(t.nout == 1 && t.port[0].xseq == 40 && up_export(0, 40,
	    140),
	    "export: 40 EXPORTs with none taken up: one owed, the newest");
	cexport(comp1, 41, 141);
	tally_check(t.nout == 1 && del_slot(1, &fd) == 0 && t.nout == 1 &&
	    t.out[0].type == VGT_DEL,
	    "export: its DEL takes back the one owed, no EXPORT of a tag gone "
	    "left");
	(void)close(c1);
	(void)close(comp1);
}

/*
 * A G whose BLOB_CREATE vmm-gfx has not yet answered: its MAPX or
 * EXPORTX owed, not sent, the port's records held, looked at again on
 * the io thread's turns; sent once vmm-gfx has G; past the deadline
 * still not, the port closed, no strike.
 */
static void
test_not_made(void)
{
	uint8_t			junk[256];
	struct pollfd	pfd[VGT_FRAME_FDS];
	struct vgw_map_reply	r;
	struct vgf_mapx	x;
	uint64_t	seq;
	uint32_t	code;
	int		c1, c2, comp1, got, to;

	fresh(1);
	c1 = client_fr(1, &comp1);
	c2 = client(2);
	up_all();
	make(0, 1, 7, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	blob[0].unmade = 1;
	map(c1, 5, 70, SIZE);
	tally_check(gem(0, 5, 7) == 0 && t.strikes == 0 && !mapx_got(1, &x) &&
	    t.fr[0].out && !t.fr[0].sent && t.port[0].fd != -1,
	    "not made: a GEM record of a G vmm-gfx has not yet made: its "
	    "MAPX owed, not sent, no strike");
	to = vgt_frame_poll(&t, pfd, now);
	tally_check(to == VGT_WAIT_MS,
	    "not made: the io thread looks again within VGT_WAIT_MS");
	tally_check(signaled(0, 1) == 0 && t.port[0].nheld == 1,
	    "not made: the port's next record held behind it");
	now += 2 * MS;
	frames();
	tally_check(!mapx_got(1, &x) && t.fr[0].out && !t.fr[0].sent,
	    "not made: still not made at the io thread's turn: still owed");
	blob[0].unmade = 0;
	now += 2 * MS;
	frames();
	tally_check(mapx_got(1, &x) && x.res == 7 && x.size == SIZE &&
	    t.fr[0].sent && x.hdr.seq == t.fr[0].seq && t.strikes == 0,
	    "not made: made: the MAPX goes at the io thread's next turn");
	answer(1, x.hdr.seq, VGF_UNKNOWN, 7, 0, 0, -1, 0);
	frames();
	tally_check(reply(c1, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.hdr.seq == 5 && r.code == VGPU_RESP_ERR_UNSPEC && got == -1 &&
	    t.port[0].nheld == 0 && !t.fr[0].out,
	    "not made: its reply answers the MAP; the held record goes");

	/* An EXPORTX the same. */
	make(1, 1, 9, VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	blob[1].unmade = 1;
	cexport(comp1, 3, 71);
	(void)up_export(0, 3, 71);
	tally_check(xgem(0, 3, VGF_OK, 71, 9) == 0 && exportx_got(1, 9) == 0 &&
	    t.fr[0].out && t.fr[0].exp && !t.fr[0].sent && t.strikes == 0,
	    "not made: an EXPORT's G not yet made: its EXPORTX owed");
	blob[1].unmade = 0;
	now += 2 * MS;
	frames();
	tally_check((seq = exportx_got(1, 9)) != 0 && t.fr[0].sent,
	    "not made: made: the EXPORTX goes");
	xanswer(1, seq, VGF_KIND, 9, -1);
	frames();
	tally_check(creply(comp1, 3, 71, &code, &got) && code == VGF_KIND,
	    "not made: its reply to the compositor");

	/*
	 * Gone while owed -- its BLOB_CREATE refused, or the gfx VM's unref:
	 * the honest race, no strike; the client a MAP_REPLY not OK, the
	 * compositor an EXPORT_REPLY UNKNOWN; the port kept.
	 */
	tally_check(reply(c1, junk, sizeof(junk), &got) == VGW_FENCE_SIGNALED &&
	    got == -1, "not made: the record held behind the MAPX reached its "
	    "client");
	make(3, 1, 11, VGPU_BLOB_FLAG_MAPPABLE | VGPU_BLOB_FLAG_SHAREABLE, SIZE);
	blob[3].unmade = 1;
	map(c1, 9, 73, SIZE);
	(void)gem(0, 9, 11);
	blob[3].res = 0;
	now += 2 * MS;
	frames();
	tally_check(reply(c1, &r, sizeof(r), &got) == VGW_MAP_REPLY &&
	    r.hdr.seq == 9 && r.code == VGPU_RESP_ERR_UNSPEC && got == -1 &&
	    !t.fr[0].out && !mapx_got(1, &x) && t.strikes == 0 && !hung(c1),
	    "not made: gone while owed: a MAP_REPLY not OK, no MAPX, no "
	    "strike, the port kept");
	blob[3].res = 11;
	cexport(comp1, 4, 74);
	(void)up_export(0, 4, 74);
	(void)xgem(0, 4, VGF_OK, 74, 11);
	blob[3].res = 0;
	now += 2 * MS;
	frames();
	tally_check(creply(comp1, 4, 74, &code, &got) && code == VGF_UNKNOWN &&
	    got == -1 && exportx_got(1, 11) == 0 && !t.fr[0].out &&
	    t.strikes == 0,
	    "not made: an EXPORT's G gone while owed: EXPORT_REPLY UNKNOWN, "
	    "no EXPORTX, no strike");

	/* Never made in time: the port closed, no strike. */
	make(2, 1, 8, VGPU_BLOB_FLAG_MAPPABLE, SIZE);
	blob[2].unmade = 1;
	map(c1, 6, 72, SIZE);
	(void)gem(0, 6, 8);
	now += (GFXVM_MAPX_MS + 1) * MS;
	frames();
	tally_check(!mapx_got(1, &x) && !t.fr[0].out && hung(c1) &&
	    t.strikes == 0,
	    "not made: still not made at its deadline: the port closed, no "
	    "strike, nothing sent");
	(void)close(c1);
	(void)close(c2);
	(void)close(comp1);

	/* The slot's vmm-gfx gone, nothing out: its port closed at once. */
	fresh(1);
	c1 = client(1);
	c2 = client(2);
	up_all();
	(void)close(peer[0]);
	peer[0] = -1;
	frames();
	tally_check(t.fr[0].fd == -1 && hung(c1) && !hung(c2) && t.strikes == 0,
	    "a slot's channel hung up with nothing out: its port closed at "
	    "once, no strike; the other slots' kept");
	(void)close(c1);
	(void)close(c2);
}

int
main(void)
{
	int	fd;

	tally_unplanned();
	(void)signal(SIGPIPE, SIG_IGN);
	(void)alarm(120);
	if ((fd = dmabuf_of(SIZE)) != -1) {
		have_udmabuf = 1;
		(void)close(fd);
	}
	test_good();
	test_refused_g();
	test_replies();
	test_queue();
	test_export();
	test_not_made();
	test_filter_latency();
	return (tally_done());
}
