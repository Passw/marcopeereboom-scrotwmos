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
 * test_gfxvm_agent -- the gfx VM's agent (lib/libsession/gfxvm_agent.c;
 * doc/design-gfx-vm.md), on bytes as its VMM and each vmm-gfx
 * send them, its callbacks faked: PID 1's spawn and kill counted, each
 * vmm-gfx a number and what it was sent kept.  ADD and DEL kept; a tag
 * that gets no vmm-gfx ended by its END at once; a client's message to
 * its tag's vmm-gfx and none other; each vmm-gfx message held to what
 * vmm-gfx sends, a MAP_GEM made the trunk's GEM record and a MAP_REPLY
 * not OK sent, no descriptor ever (decisions 34 and 39, which replace
 * decision 30's answer); every bad one, a hang-up or a full socket ends
 * that vmm-gfx alone; every record the VMM never writes refused.
 */

#include "lib/libsession/gfxvm_agent.h"
#include "vmm/vgpu_frame.h"
#include "vmm/virtio_mmio.h"
#include "tally.h"

#include <stdio.h>
#include <string.h>


/* The fakes: vmm-gfx of slot s is socket 100 + s. */
static struct {
	int		spawn_ok;	/* spawn gives a socket */
	int		send_ok;	/* a vmm-gfx takes what it is sent */
	int		spawns, kills, closes;
	uint32_t	last_cpu;
	uint64_t	last_ram;
	int		sent_fd;
	size_t		sent_len;
	uint8_t		sent[64];
} fk;

static int
fk_spawn(void *ctx, uint32_t slot, uint32_t tag, uint64_t ram, uint32_t cpu)
{
	(void)ctx;
	(void)tag;
	fk.spawns++;
	fk.last_ram = ram;
	fk.last_cpu = cpu;
	return (fk.spawn_ok ? 100 + (int)slot : -1);
}

static void
fk_kill(void *ctx, uint32_t slot)
{
	(void)ctx;
	(void)slot;
	fk.kills++;
}

static int
fk_send(void *ctx, int fd, const void *msg, size_t len)
{
	(void)ctx;
	fk.sent_fd = fd;
	fk.sent_len = len;
	memcpy(fk.sent, msg, len < sizeof(fk.sent) ? len : sizeof(fk.sent));
	return (fk.send_ok ? 0 : -1);
}

static void
fk_close(void *ctx, int fd)
{
	(void)ctx;
	(void)fd;
	fk.closes++;
}

static const struct gfxvm_agent_ops	ops = {
	NULL, fk_spawn, fk_kill, fk_send, fk_close
};

static struct gfxvm_agent	a;
static uint8_t			out[GFXVM_AGENT_GFX_ROOM + 8 * GFXVM_AGENT_OUT];
static size_t			nout;
static int			said;

static void
say(const char *line)
{
	(void)line;
	said++;
}

static void
fresh(int spawn_ok)
{
	memset(&fk, 0, sizeof(fk));
	fk.spawn_ok = spawn_ok;
	fk.send_ok = 1;
	gfxvm_agent_init(&a, say, &ops);
}

/* A record: its channel, tag and message, appended at b; its length. */
static size_t
rec(uint8_t *b, uint32_t chan, uint32_t tag, const void *m, uint32_t len)
{
	struct vgt_hdr	h;

	h.word = VGT_WORD(chan, tag);
	h.len = len;
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), m, len);
	return (sizeof(h) + len);
}

static size_t
add(uint8_t *b, uint32_t tag, uint32_t slot)
{
	struct vgt_add	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGT_ADD;
	m.hdr.len = sizeof(m);
	m.slot = slot;
	m.cpu = 200;
	m.ram = 1ULL << 30;
	return (rec(b, VGT_CHAN_TRUNK, tag, &m, sizeof(m)));
}

static size_t
del(uint8_t *b, uint32_t tag)
{
	struct vgt_end	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGT_DEL;
	m.hdr.len = sizeof(m);
	return (rec(b, VGT_CHAN_TRUNK, tag, &m, sizeof(m)));
}

static size_t
hello(uint8_t *b, uint32_t tag)
{
	struct vgw_hello	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGW_HELLO;
	m.hdr.len = sizeof(m);
	m.version = VGW_VERSION;
	m.capset = 4;
	return (rec(b, VGT_CHAN_WIRE, tag, &m, sizeof(m)));
}

static int
feed(const uint8_t *b, size_t n)
{
	return (gfxvm_agent_feed(&a, b, n, out, sizeof(out), &nout));
}

/* A vmm-gfx's read, of slot, with nfd descriptors beside it. */
static int
gfx(uint32_t slot, const void *m, ssize_t n, int nfd)
{
	static const int	fds[2] = { 7, 8 };

	return (gfxvm_agent_gfx(&a, slot, m, n, fds, nfd, out, sizeof(out),
	    &nout));
}

/* Whether out holds exactly the END of tag, at off. */
static int
is_end(size_t off, uint32_t tag)
{
	struct vgt_hdr	h;
	struct vgt_end	e;

	memcpy(&h, out + off, sizeof(h));
	memcpy(&e, out + off + sizeof(h), sizeof(e));
	return (h.word == VGT_WORD(VGT_CHAN_TRUNK, tag) &&
	    h.len == sizeof(e) &&
	    vgt_check((const uint8_t *)&e, sizeof(e)) == VGT_END);
}

static void
test_none(void)
{
	uint8_t	b[512];
	size_t	n, i;
	int	ok;

	fresh(0);
	n = add(b, 0, 1);
	tally_check(feed(b, n) == 0 && nout == GFXVM_AGENT_OUT && is_end(0,
	    0) &&
	    a.slot[0].live && fk.spawns == 1,
	    "no vmm-gfx: an ADD asks for one and, given none, ends its tag");
	n = hello(b, 0);
	tally_check(feed(b, n) == 0 && nout == 0,
	    "an ended tag's record is dropped: its END went once");
	n = del(b, 0);
	n += add(b + n, GFXVM_SLOTS, 1);
	tally_check(feed(b, n) == 0 && nout == GFXVM_AGENT_OUT &&
	    is_end(0, GFXVM_SLOTS), "DEL, the slot's next ADD: its END");

	/* Two ADDs cut a byte at a time: the same answers. */
	fresh(0);
	n = add(b, 0, 1);
	n += add(b + n, 1, 2);
	ok = 1;
	for (i = 0; i < n; i++)
		if (feed(b + i, 1) != 0 || (nout != 0 &&
		    !is_end(0, i < n / 2 ? 0 : 1)))
			ok = 0;
	tally_check(ok && a.slot[0].ended && a.slot[1].ended,
	    "records cut a byte at a time are read whole, each tag ended");
	gfxvm_agent_init(&a, say, NULL);
	n = add(b, 0, 1);
	tally_check(feed(b, n) == 0 && is_end(0, 0),
	    "with no callbacks, no vmm-gfx: the same END");
	tally_check(said > 0, "it says what it did");
}

static void
test_relay(void)
{
	struct vgw_map_reply	r;
	struct vgw_map_gem	mg;
	struct vgt_gem		g;
	struct vgw_fence	f;
	struct vgt_hdr		h;
	uint8_t			b[512], capset[sizeof(struct vgw_capset) + 8];
	struct vgw_capset	c;
	size_t			n;

	fresh(1);
	n = add(b, 0, 1);
	n += add(b + n, 1, 2);
	tally_check(feed(b, n) == 0 && nout == 0 && fk.spawns == 2 &&
	    a.slot[0].fd == 101 && a.slot[1].fd == 102 && fk.last_cpu == 200 &&
	    fk.last_ram == 1ULL << 30,
	    "an ADD starts its tag's vmm-gfx with the client's RAM and cpu.max");
	n = hello(b, 1);
	tally_check(feed(b, n) == 0 && nout == 0 && fk.sent_fd == 102 &&
	    fk.sent_len == sizeof(struct vgw_hello),
	    "a client's message goes to its own tag's vmm-gfx");

	/* vmm-gfx to the trunk, under its tag. */
	memset(&c, 0, sizeof(c));
	c.hdr.type = VGW_CAPSET;
	c.hdr.len = sizeof(capset);
	c.id = 4;
	c.size = 8;
	memset(capset, 0, sizeof(capset));
	memcpy(capset, &c, sizeof(c));
	memcpy(&h, out, sizeof(h));
	tally_check(gfx(2, capset, sizeof(capset), 0) == 0 &&
	    nout == sizeof(h) + sizeof(capset) &&
	    (memcpy(&h, out, sizeof(h)), h.word == VGT_WORD(VGT_CHAN_WIRE, 1)) &&
	    memcmp(out + sizeof(h), capset, sizeof(capset)) == 0,
	    "a vmm-gfx's CAPSET goes on the trunk whole, under its tag");

	/* MAP_GEM: the trunk's GEM record, under the tag, G kept. */
	memset(&mg, 0, sizeof(mg));
	mg.hdr.type = VGW_MAP_GEM;
	mg.hdr.len = sizeof(mg);
	mg.hdr.seq = 9;
	mg.res = 7;
	mg.size = 4096;
	tally_check(gfx(2, &mg, sizeof(mg), 0) == 0 && fk.closes == 0 &&
	    nout == sizeof(h) + sizeof(g) &&
	    (memcpy(&h, out, sizeof(h)),
	    h.word == VGT_WORD(VGT_CHAN_TRUNK, 1) && h.len == sizeof(g)) &&
	    (memcpy(&g, out + sizeof(h), sizeof(g)),
	    g.hdr.type == VGT_MAP_REPLY && g.hdr.len == sizeof(g) &&
	    g.hdr.seq == 9 && g.kind == VGT_KIND_GEM && g.res == 7) &&
	    vgt_check(out + sizeof(h), sizeof(g)) == VGT_MAP_REPLY &&
	    a.slot[1].fd == 102,
	    "a MAP_GEM: the trunk's GEM record, the MAP's seq and G, the "
	    "vmm-gfx kept");
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = 9;
	r.code = VGPU_RESP_ERR_UNSPEC;
	tally_check(gfx(2, &r, sizeof(r), 0) == 0 &&
	    nout == sizeof(h) + sizeof(r) &&
	    (memcpy(&h, out, sizeof(h)), h.word == VGT_WORD(VGT_CHAN_WIRE, 1)),
	    "a MAP_REPLY not OK, with no descriptor, goes as it is");

	/* What ends a vmm-gfx: each its own, that slot alone. */
	r.code = VGPU_RESP_OK_NODATA;
	r.cache = VGW_CACHE_CACHED;
	r.size = 4096;
	tally_check(gfx(2, &r, sizeof(r), 1) == 0 && is_end(0, 1) &&
	    fk.closes == 2 && a.slot[1].fd == -1 && fk.kills == 1 &&
	    a.slot[0].fd == 101,
	    "a MAP_REPLY OK with a descriptor, dom0's shape: closed, that "
	    "vmm-gfx alone ended (decision 30's answer is gone)");
	fresh(1);
	n = add(b, 0, 1);
	(void)feed(b, n);
	tally_check(gfx(1, &r, sizeof(r), 0) == 0 && is_end(0, 0),
	    "a MAP_REPLY OK with no descriptor ends it");
	fresh(1);
	(void)feed(b, n);
	tally_check(gfx(1, &mg, sizeof(mg), 1) == 0 && is_end(0, 0) &&
	    fk.closes == 2, "a MAP_GEM with a descriptor: closed, ended");
	fresh(1);
	(void)feed(b, n);
	mg.pad = 1;
	tally_check(gfx(1, &mg, sizeof(mg), 0) == 0 && is_end(0, 0),
	    "a MAP_GEM whose pad is not 0 ends it");
	fresh(1);
	(void)feed(b, n);
	tally_check(gfx(1, &mg, sizeof(mg) - 8, 0) == 0 && is_end(0, 0),
	    "a MAP_GEM cut short ends it");
	fresh(1);
	(void)feed(b, n);
	tally_check(gfx(1, &r, sizeof(r), 2) == 0 && is_end(0, 0) &&
	    fk.closes == 3, "two descriptors: both closed, the vmm-gfx ended");
	fresh(1);
	(void)feed(b, n);
	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE;
	f.hdr.len = sizeof(f);
	tally_check(gfx(1, &f, sizeof(f), 0) == 0 && is_end(0, 0),
	    "a type vmm-gfx never sends ends it");
	fresh(1);
	(void)feed(b, n);
	f.hdr.type = VGW_FENCE_SIGNALED;
	tally_check(gfx(1, &f, sizeof(f), 1) == 0 && is_end(0, 0),
	    "a descriptor beside a FENCE_SIGNALED ends it");
	fresh(1);
	(void)feed(b, n);
	tally_check(gfx(1, &f, 9, 0) == 0 && is_end(0, 0),
	    "a message cut short ends it");
	fresh(1);
	(void)feed(b, n);
	tally_check(gfx(1, NULL, 0, 0) == 0 && is_end(0, 0) && fk.kills == 1,
	    "a hang-up ends it");
	fresh(1);
	(void)feed(b, n);
	fk.send_ok = 0;
	n = hello(b, 0);
	tally_check(feed(b, n) == 0 && is_end(0, 0) && fk.kills == 1,
	    "a vmm-gfx that takes no message is ended");

	/* DEL kills; a slot with none answers nothing. */
	fresh(1);
	n = add(b, 0, 1);
	n += del(b + n, 0);
	tally_check(feed(b, n) == 0 && nout == 0 && fk.kills == 1 &&
	    a.slot[0].fd == -1 && !a.slot[0].live,
	    "a DEL kills its vmm-gfx, and writes no END");
	tally_check(gfx(1, &f, sizeof(f), 0) == 0 && nout == 0,
	    "a read of a slot with no vmm-gfx answers nothing");
}

static void
test_refused(void)
{
	struct vgt_end	e;
	struct vgt_hdr	h;
	struct vgt_add	m;
	uint8_t		b[512];
	size_t		n;

	fresh(1);
	h.word = VGT_WORD(VGT_CHAN_WIRE, 0);
	h.len = 0;
	tally_check(feed((uint8_t *)&h, sizeof(h)) == -1,
	    "refused: a length of 0");
	fresh(1);
	h.len = VGT_MSG_MAX + 1;
	tally_check(feed((uint8_t *)&h, sizeof(h)) == -1,
	    "refused: a length past the longest message");
	fresh(1);
	n = hello(b, 0);
	tally_check(feed(b, n) == -1, "refused: a record of a tag never added");
	fresh(1);
	n = add(b, 0, 2);
	tally_check(feed(b, n) == -1,
	    "refused: an ADD of a slot not its tag's");
	fresh(1);
	memset(&m, 0, sizeof(m));
	m.hdr.type = VGT_ADD;
	m.hdr.len = sizeof(m);
	m.slot = 1;
	m.cpu = GFXVM_CPU_MAX_PCT + 1;
	m.ram = 1;
	n = rec(b, VGT_CHAN_TRUNK, 0, &m, sizeof(m));
	tally_check(feed(b, n) == -1,
	    "refused: an ADD's cpu.max past the bound");
	fresh(1);
	n = add(b, 0, 1);
	n += add(b + n, GFXVM_SLOTS, 1);
	tally_check(feed(b, n) == -1, "refused: a second ADD of a live slot");
	fresh(1);
	n = add(b, GFXVM_SLOTS, 1);
	n += del(b + n, GFXVM_SLOTS);
	n += add(b + n, 0, 1);
	tally_check(feed(b, n) == -1, "refused: an ADD of a tag older than the "
	    "slot's last (decision 22)");
	fresh(1);
	n = del(b, 0);
	tally_check(feed(b, n) == -1, "refused: a DEL of a tag not live");
	fresh(1);
	n = add(b, 0, 1);
	n += del(b + n, GFXVM_SLOTS);
	tally_check(feed(b, n) == -1,
	    "refused: a DEL of another tag of the slot");
	fresh(1);
	memset(&e, 0, sizeof(e));
	e.hdr.type = VGT_END;
	e.hdr.len = sizeof(e);
	n = add(b, 0, 1);
	n += rec(b + n, VGT_CHAN_TRUNK, 0, &e, sizeof(e));
	tally_check(feed(b, n) == -1, "refused: an END, the agent's own");
	fresh(1);
	n = add(b, 0, 1);
	n += rec(b + n, VGT_CHAN_FRAME, 0, &e, sizeof(e));
	tally_check(feed(b, n) == -1, "refused: the frame channel");
	fresh(1);
	n = add(b, 0, 1);
	n += rec(b + n, VGT_CHAN_WIRE, 0, "x", 1);
	tally_check(feed(b, n) == -1, "refused: a wire record shorter than a "
	    "message");
	fresh(1);
	{
		struct vgw_fence	f;

		memset(&f, 0, sizeof(f));
		f.hdr.type = VGW_FENCE_SIGNALED;
		f.hdr.len = sizeof(f);
		n = add(b, 0, 1);
		n += rec(b + n, VGT_CHAN_WIRE, 0, &f, sizeof(f));
		tally_check(feed(b, n) == -1,
		    "refused: a message vmm-gfx sends, "
		    "which no client does");
	}
	fresh(0);
	n = add(b, 0, 1);
	tally_check(gfxvm_agent_feed(&a, b, n, out, GFXVM_AGENT_OUT - 1,
	    &nout) == -1, "refused: no room for the END");
}

/*
 * The EXPORT relay (doc/design-gfx-vm.md, decision 54): the VMM's
 * frame-channel EXPORT to its tag's vmm-gfx as the wire's EXPORT; its
 * EXPORT_GEM back as the trunk's EXPORT_REPLY of kind GEM; what breaks
 * either.
 */
static void
test_export(void)
{
	struct vgf_export	x;
	struct vgw_export	w;
	struct vgw_export_gem	xg;
	struct vgt_xgem		r;
	struct vgt_hdr		h;
	uint8_t			b[256], ab[64];
	size_t			n, k;

	fresh(1);
	n = add(ab, 0, 1);
	(void)feed(ab, n);
	memset(&x, 0, sizeof(x));
	x.hdr.type = VGF_EXPORT;
	x.hdr.len = sizeof(x);
	x.hdr.seq = 3;
	x.res = 70;
	k = rec(b, VGT_CHAN_FRAME, 0, &x, sizeof(x));
	tally_check(feed(b, k) == 0 && nout == 0 && fk.sent_fd == 101 &&
	    fk.sent_len == sizeof(w) &&
	    (memcpy(&w, fk.sent, sizeof(w)), vgw_check(fk.sent, sizeof(w)) ==
	    VGW_EXPORT && w.hdr.seq == 3 && w.res == 70 && w.pad == 0),
	    "export: the VMM's EXPORT to its tag's vmm-gfx as the wire's "
	    "EXPORT, its seq and R");
	memset(&xg, 0, sizeof(xg));
	xg.hdr.type = VGW_EXPORT_GEM;
	xg.hdr.len = sizeof(xg);
	xg.hdr.seq = 3;
	xg.code = VGF_OK;
	xg.res = 70;
	xg.gem = 9;
	tally_check(gfx(1, &xg, sizeof(xg), 0) == 0 &&
	    nout == sizeof(h) + sizeof(r) &&
	    (memcpy(&h, out, sizeof(h)), h.word ==
	    VGT_WORD(VGT_CHAN_TRUNK, 0)) &&
	    (memcpy(&r, out + sizeof(h), sizeof(r)),
	    vgt_check(out + sizeof(h), sizeof(r)) == VGT_EXPORT_REPLY &&
	    r.hdr.seq == 3 && r.kind == VGT_KIND_GEM && r.code == VGF_OK &&
	    r.res == 70 && r.gem == 9) && a.slot[0].fd == 101,
	    "export: its EXPORT_GEM: the trunk's EXPORT_REPLY of kind GEM, "
	    "seq, code, R and G");
	xg.code = VGF_UNKNOWN;
	xg.gem = 0;
	tally_check(gfx(1, &xg, sizeof(xg), 0) == 0 &&
	    (memcpy(&r, out + sizeof(h), sizeof(r)), r.code == VGF_UNKNOWN &&
	    r.gem == 0), "export: a code not OK, with no G, passed on");

	/* What breaks it: that vmm-gfx ended. */
	xg.code = VGF_OK;
	tally_check(gfx(1, &xg, sizeof(xg), 0) == 0 && is_end(0, 0),
	    "export: OK with no G ends the vmm-gfx");
	fresh(1);
	(void)feed(ab, n);
	xg.code = VGF_KIND;
	xg.gem = 9;
	tally_check(gfx(1, &xg, sizeof(xg), 0) == 0 && is_end(0, 0),
	    "export: a G with a code not OK ends it");
	fresh(1);
	(void)feed(ab, n);
	xg.code = 77;
	xg.gem = 0;
	tally_check(gfx(1, &xg, sizeof(xg), 0) == 0 && is_end(0, 0),
	    "export: a code that is none of EXPORT_REPLY's ends it");
	fresh(1);
	(void)feed(ab, n);
	xg.code = VGF_OK;
	xg.gem = 9;
	tally_check(gfx(1, &xg, sizeof(xg), 1) == 0 && is_end(0, 0) &&
	    fk.closes == 2, "export: an EXPORT_GEM with a descriptor: closed, "
	    "ended");
	fresh(1);
	(void)feed(ab, n);
	xg.pad = 1;
	tally_check(gfx(1, &xg, sizeof(xg), 0) == 0 && is_end(0, 0),
	    "export: an EXPORT_GEM whose pad is not 0 ends it");

	/* The VMM's frame record broken: the trunk is. */
	fresh(1);
	(void)feed(ab, n);
	x.pad = 1;
	k = rec(b, VGT_CHAN_FRAME, 0, &x, sizeof(x));
	tally_check(feed(b, k) == -1,
	    "export: an EXPORT whose pad is not 0: the "
	    "stream refused");
	fresh(1);
	n = add(ab, 0, 1);
	(void)feed(ab, n);
	x.pad = 0;
	x.hdr.type = VGF_MAPX;
	k = rec(b, VGT_CHAN_FRAME, 0, &x, sizeof(x));
	tally_check(feed(b, k) == -1,
	    "export: a frame record not an EXPORT: the "
	    "stream refused");
	fresh(1);
	n = add(ab, 0, 1);
	(void)feed(ab, n);
	x.hdr.type = VGF_EXPORT;
	k = rec(b, VGT_CHAN_FRAME, 4, &x, sizeof(x));
	tally_check(feed(b, k) == -1,
	    "export: an EXPORT of a tag not live: the "
	    "stream refused");
	fresh(1);
	n = add(ab, 0, 1);
	(void)feed(ab, n);
	k = rec(b, VGT_CHAN_WIRE, 0, &w, sizeof(w));
	tally_check(feed(b, k) == -1,
	    "export: the wire's EXPORT from the VMM, a "
	    "client's type it is not: the stream refused");
}

int
main(void)
{
	tally_unplanned();
	test_none();
	test_relay();
	test_refused();
	test_export();
	return (tally_done());
}
