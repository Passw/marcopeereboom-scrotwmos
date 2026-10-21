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
 * fuzz_vgfx_trunk -- the gfx VM's trunk on the VMM's side
 * (vmm/vgfx_trunk.c; doc/design-gfx-vm.md) under libFuzzer, both
 * directions, with four clients on real port pairs.
 *
 * The input's first byte picks the direction and a chunk size.  Down,
 * the rest is the gfx VM's stream, fed in chunks of that size: whatever
 * it holds, each client gets only messages vmm-gfx sends, a MAP_REPLY
 * never OK, and once the trunk ends nothing more.  Up, the rest is
 * clients' messages, each a length of two bytes, a port, then its bytes:
 * each record on the trunk is a wire message of a type a VMM sends,
 * whole, under its own port's tag.  GEM: the slots' devices
 * hold G 1 of 4096 bytes, each client has a MAP of it open (seq 1),
 * and the input is the gfx VM's stream, then the dom0 vmm-gfx's frame
 * channel messages, each a length byte, a slot, then its bytes, then
 * the deadline: no client ever gets a MAP_REPLY OK, as no dma-buf is
 * ever sent, and every MAPX is G 1 of 4096 bytes.  The EXPORT relay:
 * each client has its compositor's frame channel, whose bytes
 * the frame-channel half sends too, the gfx VM's stream cut in two
 * around it: each record up of the frame channel an EXPORT, every
 * EXPORTX G 1, and no compositor ever gets an EXPORT_REPLY OK or a
 * descriptor.  It must never read out of bounds,
 * never crash, and keep those promises; a promise broken is abort().
 */

#include "vmm/vgpu_trunk.h"
#include "vmm/vgpu_frame.h"
#include "vmm/virtio_mmio.h"
#include "lib/libsession/net_switch.h"

#include <sys/socket.h>

#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEG		16384

static uint8_t	rx[3 * SEG];
static uint8_t	msg[VGT_MSG_MAX + 1];
static int	peer[GFXVM_SLOTS];	/* the dom0 vmm-gfx's channel ends */
static int	comp[GFXVM_SLOTS];	/* the compositors' channel ends */

static uint64_t
fz_mark(void *ctx, uint32_t slot)
{
	(void)ctx;
	(void)slot;
	return (0);
}

static int
fz_gem(void *ctx, uint32_t slot, uint32_t res, uint64_t size, uint64_t mark,
    uint32_t *cache)
{
	(void)ctx;
	(void)mark;
	*cache = res == 1 ? VGW_CACHE_WC : 0;
	return (slot == 4 ? -2 : res == 1 && size == 4096 ? 0 :
	    res == 2 && size == 4096 ? 1 : -1);
}

static int
fz_exp(void *ctx, uint32_t slot, uint32_t res, uint64_t mark)
{
	(void)ctx;
	(void)mark;
	return (slot == 4 ? -2 : res == 1 ? 0 : res == 2 ? 1 : -1);
}

static const struct vgt_ops	fz_ops = { NULL, fz_mark, fz_gem, fz_exp };

/* The four clients added by the monitor's records; their ends in c. */
static void
setup(struct vgt_trunk *t, int *c)
{
	struct vgt_ctl	rec;
	uint32_t	slot;
	int		ctl[2], sv[2], fp[2], i;

	vgt_init(t, GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ctl) != 0)
		abort();
	for (i = 0; i < GFXVM_SLOTS; i++) {
		if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_BOTH,
		    sv) != 0 || net_rights_pair(SOCK_SEQPACKET,
		    NET_RIGHTS_OFF_1, fp) != 0)
			abort();
		memset(&rec, 0, sizeof(rec));
		rec.op = VGT_CTL_ADD;
		rec.slot = (uint32_t)i + 1;
		rec.ram = 1ULL << 30;
		if (vgt_ctl_send(ctl[0], &rec, sv[0], fp[1]) != 0 ||
		    vgt_ctl(t, ctl[1], 1, &slot) != 0)
			abort();
		(void)close(sv[0]);
		(void)close(fp[1]);
		comp[i] = fp[0];
		c[i] = sv[1];
	}
	(void)close(ctl[0]);
	(void)close(ctl[1]);
}

/* The GEM leg's: the frame channels, the ops, a MAP open each port. */
static void
setup_gem(struct vgt_trunk *t, const int *c)
{
	struct pollfd	pfd[GFXVM_SLOTS];
	struct iovec	dst = { rx, sizeof(rx) };
	struct vgw_map	m;
	int		ffd[GFXVM_SLOTS], sv[2], i, k;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, sv) != 0)
			abort();
		ffd[i] = sv[0];
		peer[i] = sv[1];
	}
	vgt_frames(t, ffd, &fz_ops);
	memset(&m, 0, sizeof(m));
	m.hdr.type = VGW_MAP;
	m.hdr.len = sizeof(m);
	m.hdr.seq = 1;
	m.res = 1;
	m.size = 4096;
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (send(c[i], &m, sizeof(m), 0) != sizeof(m))
			abort();
	for (k = 0; k < 16; k++) {
		(void)vgt_poll(t, pfd, 1, 1);
		(void)poll(pfd, GFXVM_SLOTS, 0);
		if (vgt_up(t, pfd, &dst, 1, 1) < 0)
			abort();
	}
}

/* Every MAPX a slot's vmm-gfx got: G 1, 4096 bytes. */
static void
mapx_check(int fd)
{
	struct vgf_mapx	x;
	ssize_t		n;

	while ((n = recv(fd, msg, sizeof(msg), MSG_DONTWAIT)) > 0) {
		if (vgf_check(msg, (size_t)n) == VGF_EXPORTX) {
			memcpy(&x, msg, sizeof(struct vgf_exportx));
			if (x.res != 1)
				abort();
			continue;
		}
		if (vgf_check(msg, (size_t)n) != VGF_MAPX)
			abort();
		memcpy(&x, msg, sizeof(x));
		if (x.res != 1 || x.size != 4096)
			abort();
	}
}

/* What a compositor got: EXPORT_REPLYs, never OK, never a descriptor. */
static void
comp_check(int fd)
{
	struct vgf_export_reply	r;
	struct msghdr		m;
	struct iovec		iov;
	char			cb[CMSG_SPACE(sizeof(int))];
	ssize_t			n;

	for (;;) {
		iov.iov_base = msg;
		iov.iov_len = sizeof(msg);
		memset(&m, 0, sizeof(m));
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = cb;
		m.msg_controllen = sizeof(cb);
		if ((n = recvmsg(fd, &m, MSG_DONTWAIT)) <= 0)
			return;
		if (m.msg_controllen != 0 ||
		    vgf_check(msg, (size_t)n) != VGF_EXPORT_REPLY)
			abort();
		memcpy(&r, msg, sizeof(r));
		if (r.code == VGF_OK)
			abort();
	}
}

/* The records owed up, each of the frame channel an EXPORT. */
static void
from_frames(struct vgt_trunk *t)
{
	struct pollfd	pfd[GFXVM_SLOTS];
	struct iovec	dst = { rx, sizeof(rx) };
	struct vgt_hdr	h;
	ssize_t		r;

	memset(pfd, 0, sizeof(pfd));
	while (vgt_pending(t)) {
		if ((r = vgt_up(t, pfd, &dst, 1, 1)) <= 0)
			abort();
		memcpy(&h, rx, sizeof(h));
		if (h.word >> VGT_CHAN_SHIFT == VGT_CHAN_FRAME &&
		    vgf_check(rx + sizeof(h), h.len) != VGF_EXPORT)
			abort();
	}
}

/* What a client got: each a message vmm-gfx sends, never an OK map. */
static void
client_check(int fd)
{
	struct vgw_map_reply	r;
	ssize_t			n;

	while ((n = recv(fd, msg, sizeof(msg), MSG_DONTWAIT)) > 0) {
		switch (vgw_check(msg, (size_t)n)) {
		case VGW_CAPSET:
		case VGW_REPLY:
		case VGW_FENCE_SIGNALED:
			break;
		case VGW_MAP_REPLY:
			memcpy(&r, msg, sizeof(r));
			if (r.code == VGPU_RESP_OK_NODATA)
				abort();
			break;
		default:
			abort();
		}
	}
}

static void
fuzz_down(struct vgt_trunk *t, const int *c, const uint8_t *p, size_t n,
    size_t chunk)
{
	size_t	k;
	int	i, ended = 0;

	while (n > 0) {
		k = n < chunk ? n : chunk;
		if (vgt_down(t, p, k, 0) != 0)
			ended = 1;
		else if (ended)
			abort();	/* an ended trunk came back */
		p += k;
		n -= k;
	}
	if (t->ended != ended || t->strikes > GFXVM_STRIKES)
		abort();
	for (i = 0; i < GFXVM_SLOTS; i++)
		client_check(c[i]);
}

/*
 * The gfx VM's stream, then the slots' vmm-gfx's replies, then each
 * MAPX's deadline.
 */
static void
fuzz_gem(struct vgt_trunk *t, const int *c, const uint8_t *p, size_t n,
    size_t chunk)
{
	struct pollfd	pfd[VGT_FRAME_FDS];
	size_t		third = n / 3, k;
	uint8_t		len;
	int		i, s;

	fuzz_down(t, c, p, third, chunk);
	p += third;
	n -= 2 * third;
	for (i = 0; i < GFXVM_SLOTS; i++)
		mapx_check(peer[i]);
	while (n >= 2) {
		len = p[0];
		s = p[1] % (2 * GFXVM_SLOTS);
		p += 2;
		n -= 2;
		k = len > n ? n : len;
		(void)send(s < GFXVM_SLOTS ? peer[s] : comp[s - GFXVM_SLOTS],
		    p, k, MSG_DONTWAIT);
		p += k;
		n -= k;
		(void)vgt_frame_poll(t, pfd, 0);
		(void)poll(pfd, VGT_FRAME_FDS, 0);
		vgt_frame(t, pfd, 0);
		from_frames(t);
	}
	/* The stream's second half, with EXPORTs out. */
	if (!t->ended)
		fuzz_down(t, c, p, third, chunk);
	vgt_frame(t, NULL, (uint64_t)GFXVM_MAPX_MS * 1000000ULL);
	for (i = 0; i < GFXVM_SLOTS; i++) {
		client_check(c[i]);
		mapx_check(peer[i]);
		comp_check(comp[i]);
	}
	if (t->strikes > GFXVM_STRIKES)
		abort();
}

/* A record on the trunk: a client's message, whole, under its tag. */
static void
record_check(struct vgt_trunk *t, ssize_t n)
{
	struct vgt_hdr	h;
	uint32_t	type, tag;
	int		i;

	memcpy(&h, rx, sizeof(h));
	if ((size_t)n != sizeof(h) + h.len || h.len > VGT_MSG_MAX ||
	    h.word >> VGT_CHAN_SHIFT != VGT_CHAN_WIRE)
		abort();
	tag = h.word & VGT_TAG_MASK;
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (t->port[i].live && t->port[i].tag == tag)
			break;
	if (i == GFXVM_SLOTS)
		abort();
	type = vgw_check(rx + sizeof(h), h.len);
	if (type == 0 || type == VGW_CAPSET || type == VGW_REPLY ||
	    type == VGW_FENCE_SIGNALED || type == VGW_MAP_REPLY)
		abort();
}

static void
fuzz_up(struct vgt_trunk *t, const int *c, const uint8_t *p, size_t n)
{
	struct pollfd	pfd[GFXVM_SLOTS];
	struct iovec	dst[3];
	uint64_t	now = 1;
	uint16_t	len;
	ssize_t		r;
	int		i, k;

	for (i = 0; i < 3; i++) {
		dst[i].iov_base = rx + (size_t)i * SEG;
		dst[i].iov_len = SEG;
	}
	while (n >= 3) {
		len = (uint16_t)(p[0] | p[1] << 8);
		i = p[2] % GFXVM_SLOTS;
		p += 3;
		n -= 3;
		if (len > n)
			len = (uint16_t)n;
		(void)send(c[i], p, len, MSG_DONTWAIT);
		p += len;
		n -= len;
	}
	/* Every record the ports give, a bounded number of turns. */
	for (k = 0; k < 256; k++) {
		(void)vgt_poll(t, pfd, 1, now);
		(void)poll(pfd, GFXVM_SLOTS, 0);
		r = vgt_up(t, pfd, dst, 3, now);
		if (r < 0)
			abort();
		if (r > 0)
			record_check(t, r);
		now += 1000000000ULL;
	}
}

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct vgt_trunk	*t;
	int			 c[GFXVM_SLOTS], i;

	if (size < 1)
		return (0);
	if ((t = malloc(sizeof(*t))) == NULL)
		abort();
	setup(t, c);
	/* The four ADDs go first, as the console sends them. */
	while (vgt_pending(t)) {
		struct pollfd	pfd[GFXVM_SLOTS];
		struct iovec	dst = { rx, sizeof(rx) };

		memset(pfd, 0, sizeof(pfd));
		if (vgt_up(t, pfd, &dst, 1, 1) <= 0)
			abort();
	}
	if (data[0] & 1)
		fuzz_up(t, c, data + 1, size - 1);
	else if (data[0] & 2) {
		setup_gem(t, c);
		fuzz_gem(t, c, data + 1, size - 1, (size_t)(data[0] >> 2) + 1);
		for (i = 0; i < GFXVM_SLOTS; i++)
			(void)close(peer[i]);
	} else
		fuzz_down(t, c, data + 1, size - 1, (size_t)(data[0] >> 2) + 1);
	vgt_close(t);
	for (i = 0; i < GFXVM_SLOTS; i++) {
		(void)close(c[i]);
		(void)close(comp[i]);
	}
	free(t);
	return (0);
}
