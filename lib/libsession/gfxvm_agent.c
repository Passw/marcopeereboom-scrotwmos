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
 * gfxvm_agent -- the gfx VM's agent between its trunk and one vmm-gfx a
 * tag; gfxvm_agent.h says what it keeps, checks and answers.
 */

#include "lib/libsession/gfxvm_agent.h"
#include "vmm/vgpu_frame.h"
#include "vmm/virtio_mmio.h"			/* VGPU_RESP_* */

#include <stdio.h>
#include <string.h>

static void
say_tag(const struct gfxvm_agent *a, const char *what, uint32_t tag)
{
	char	line[96];

	if (a->say == NULL)
		return;
	(void)snprintf(line, sizeof(line), "gfx: tag %u: %s\n", tag, what);
	a->say(line);
}

void
gfxvm_agent_init(struct gfxvm_agent *a, void (*say)(const char *),
    const struct gfxvm_agent_ops *ops)
{
	int	i;

	memset(a, 0, sizeof(*a));
	for (i = 0; i < GFXVM_SLOTS; i++)
		a->slot[i].fd = -1;
	a->say = say;
	a->ops = ops;
}

/* A record of tag on chan, of a message of len bytes, at out: its size. */
static size_t
put_rec(uint8_t *out, uint32_t chan, uint32_t tag, const void *m,
    uint32_t len)
{
	struct vgt_hdr	h;

	h.word = VGT_WORD(chan, tag);
	h.len = len;
	memcpy(out, &h, sizeof(h));
	memcpy(out + sizeof(h), m, len);
	return (sizeof(h) + len);
}

/* The END of tag, as a record, at out. */
static size_t
put_end(uint8_t *out, uint32_t tag)
{
	struct vgt_end	e;

	memset(&e, 0, sizeof(e));
	e.hdr.type = VGT_END;
	e.hdr.len = sizeof(e);
	return (put_rec(out, VGT_CHAN_TRUNK, tag, &e, sizeof(e)));
}

/*
 * Slot s's vmm-gfx ended: its socket closed, its jail killed, its END
 * at out unless written already.  The bytes put.
 */
static size_t
end_slot(struct gfxvm_agent *a, uint32_t s, uint8_t *out, const char *why)
{
	if (a->slot[s].fd != -1) {
		if (a->ops != NULL)
			a->ops->close(a->ops->ctx, a->slot[s].fd);
		a->slot[s].fd = -1;
		if (a->ops != NULL)
			a->ops->kill(a->ops->ctx, s + 1);
	}
	if (a->slot[s].ended)
		return (0);
	a->slot[s].ended = 1;
	say_tag(a, why, a->slot[s].tag);
	return (put_end(out, a->slot[s].tag));
}

/* A trunk message of the VMM's: ADD or DEL.  0, or -1; *k put at out. */
static int
trunk_msg(struct gfxvm_agent *a, uint32_t tag, uint8_t *out, size_t *k)
{
	struct vgt_add	add;
	uint32_t	s = tag % GFXVM_SLOTS;

	switch (vgt_check(a->msg, a->hdr.len)) {
	case VGT_ADD:
		memcpy(&add, a->msg, sizeof(add));
		/* A tag new at each ADD, never one the slot had (decision 22). */
		if (add.slot != s + 1 || a->slot[s].live || add.ram == 0 ||
		    add.cpu > GFXVM_CPU_MAX_PCT ||
		    (a->slot[s].seen && tag <= a->slot[s].tag))
			return (-1);
		a->slot[s].seen = 1;
		a->slot[s].tag = tag;
		a->slot[s].live = 1;
		a->slot[s].ended = 0;
		a->slot[s].fd = a->ops == NULL || a->ops->spawn == NULL ? -1 :
		    a->ops->spawn(a->ops->ctx, s + 1, tag, add.ram, add.cpu);
		if (a->slot[s].fd == -1)
			*k = end_slot(a, s, out, "no vmm-gfx: its END");
		else
			say_tag(a, "added, its vmm-gfx started", tag);
		return (0);
	case VGT_DEL:
		if (!a->slot[s].live || a->slot[s].tag != tag)
			return (-1);
		if (a->slot[s].fd != -1) {
			a->ops->close(a->ops->ctx, a->slot[s].fd);
			a->slot[s].fd = -1;
			a->ops->kill(a->ops->ctx, s + 1);
		}
		a->slot[s].live = 0;
		say_tag(a, "deleted", tag);
		return (0);
	default:
		return (-1);
	}
}

/*
 * The compositor's EXPORT of tag, relayed by the VMM: to its vmm-gfx on
 * the wire, as EXPORT (doc/design-gfx-vm.md, decision 54), the EXPORT's
 * sequence number and R.  Any other frame-channel message is not the
 * VMM's.  0, or -1; *k put at out.
 */
static int
frame_msg(struct gfxvm_agent *a, uint32_t tag, uint8_t *out, size_t *k)
{
	struct vgf_export	x;
	struct vgw_export	w;
	uint32_t		s = tag % GFXVM_SLOTS;

	if (vgf_check(a->msg, a->hdr.len) != VGF_EXPORT || !a->slot[s].live ||
	    a->slot[s].tag != tag)
		return (-1);
	memcpy(&x, a->msg, sizeof(x));
	if (x.pad != 0)
		return (-1);
	if (a->slot[s].fd == -1)
		return (0);	/* ended: its END went */
	memset(&w, 0, sizeof(w));
	w.hdr.type = VGW_EXPORT;
	w.hdr.len = sizeof(w);
	w.hdr.seq = x.hdr.seq;
	w.res = x.res;
	if (a->ops->send(a->ops->ctx, a->slot[s].fd, &w, sizeof(w)) != 0)
		*k = end_slot(a, s, out, "its vmm-gfx took no message: ended");
	return (0);
}

/* One whole record.  0, or -1; *k the bytes put at out. */
static int
record(struct gfxvm_agent *a, uint8_t *out, size_t room, size_t *k)
{
	uint32_t	chan, tag, s;

	*k = 0;
	if (room < GFXVM_AGENT_OUT)
		return (-1);
	chan = a->hdr.word >> VGT_CHAN_SHIFT;
	tag = a->hdr.word & VGT_TAG_MASK;
	s = tag % GFXVM_SLOTS;
	if (chan == VGT_CHAN_TRUNK)
		return (trunk_msg(a, tag, out, k));
	if (chan == VGT_CHAN_FRAME)
		return (frame_msg(a, tag, out, k));
	if (chan != VGT_CHAN_WIRE || !a->slot[s].live ||
	    a->slot[s].tag != tag ||
	    !vgt_client_type(vgw_check(a->msg, a->hdr.len)))
		return (-1);
	if (a->slot[s].fd == -1)
		return (0);	/* ended: its END went */
	if (a->ops->send(a->ops->ctx, a->slot[s].fd, a->msg, a->hdr.len) != 0)
		*k = end_slot(a, s, out, "its vmm-gfx took no message: ended");
	return (0);
}

int
gfxvm_agent_feed(struct gfxvm_agent *a, const uint8_t *p, size_t n,
    uint8_t *out, size_t room, size_t *outn)
{
	size_t	k;

	*outn = 0;
	while (n > 0) {
		if (a->got < sizeof(a->hdr)) {
			k = sizeof(a->hdr) - a->got;
			if (k > n)
				k = n;
			memcpy((uint8_t *)&a->hdr + a->got, p, k);
			a->got += (uint32_t)k;
			p += k;
			n -= k;
			if (a->got == sizeof(a->hdr) &&
			    (a->hdr.len == 0 || a->hdr.len > VGT_MSG_MAX))
				return (-1);
			continue;
		}
		k = sizeof(a->hdr) + a->hdr.len - a->got;
		if (k > n)
			k = n;
		memcpy(a->msg + a->got - sizeof(a->hdr), p, k);
		a->got += (uint32_t)k;
		p += k;
		n -= k;
		if (a->got < sizeof(a->hdr) + a->hdr.len)
			continue;
		a->got = 0;
		if (record(a, out + *outn, room - *outn, &k) != 0)
			return (-1);
		*outn += k;
	}
	return (0);
}

/*
 * A vmm-gfx's message, held to what the gfx VM's vmm-gfx sends, never
 * with a descriptor: 0 to frame it as it is, 1 to frame the GEM record
 * put in *g in its place (doc/design-gfx-vm.md, decisions 34 and 39), 2
 * the EXPORT_REPLY of kind GEM put in *x (decision 54), -1 to end that
 * vmm-gfx.  A MAP_REPLY OK is dom0's shape, with a descriptor: here it
 * is broken, as is a MAP_GEM of another length, and an EXPORT_GEM whose
 * code is not one of EXPORT_REPLY's, with G when OK and none else.
 */
static int
gfx_check(const uint8_t *m, size_t n, int nfd, struct vgt_gem *g,
    struct vgt_xgem *x)
{
	struct vgw_map_reply	r;
	struct vgw_map_gem	mg;
	struct vgw_export_gem	xg;

	if (nfd != 0)
		return (-1);
	switch (vgw_check(m, n)) {
	case VGW_CAPSET:
	case VGW_REPLY:
	case VGW_FENCE_SIGNALED:
		return (0);
	case VGW_MAP_REPLY:
		memcpy(&r, m, sizeof(r));
		return (r.code != VGPU_RESP_OK_NODATA ? 0 : -1);
	case VGW_MAP_GEM:
		/* Its size is not passed on: the VMM holds G to the MAP's. */
		memcpy(&mg, m, sizeof(mg));
		if (mg.pad != 0)
			return (-1);
		memset(g, 0, sizeof(*g));
		g->hdr.type = VGT_MAP_REPLY;
		g->hdr.len = sizeof(*g);
		g->hdr.seq = mg.hdr.seq;
		g->kind = VGT_KIND_GEM;
		g->res = mg.res;
		return (1);
	case VGW_EXPORT_GEM:
		memcpy(&xg, m, sizeof(xg));
		if (xg.pad != 0 || (xg.code == VGF_OK) != (xg.gem != 0) ||
		    (xg.code != VGF_OK && xg.code != VGF_UNKNOWN &&
		    xg.code != VGF_KIND && xg.code != VGF_FAILED))
			return (-1);
		memset(x, 0, sizeof(*x));
		x->hdr.type = VGT_EXPORT_REPLY;
		x->hdr.len = sizeof(*x);
		x->hdr.seq = xg.hdr.seq;
		x->kind = VGT_KIND_GEM;
		x->code = xg.code;
		x->res = xg.res;
		x->gem = xg.gem;
		return (2);
	default:
		return (-1);
	}
}

#ifdef GFXVM_SWAP
/*
 * A test's build alone, never the image's (the top Makefile's
 * AGENT_CHECKS refuses gfxvm_agent_swap in the shipped agent): the
 * hostile gfx VM of test_vm_gfxvm.sh's leg 9 (doc/design-gfx-vm.md, PR
 * 3c-2), an agent taken over (the threat model's attacker 4), which
 * sees every client's G.  Slot 1's GEM records go as they are, and its
 * last G is kept; a later slot's names that G instead of its own, once
 * slot 1 named one.
 */
static uint32_t	gfxvm_agent_swap;

static void
swap(struct gfxvm_agent *a, uint32_t s, struct vgt_gem *g)
{
	char	line[128];

	if (s == 0) {
		gfxvm_agent_swap = g->res;
		return;
	}
	if (gfxvm_agent_swap == 0)
		return;
	if (a->say != NULL) {
		(void)snprintf(line, sizeof(line), "gfx: tag %u names tag "
		    "%u's G %u for its own %u (swap)\n", a->slot[s].tag,
		    a->slot[0].tag, gfxvm_agent_swap, g->res);
		a->say(line);
	}
	g->res = gfxvm_agent_swap;
}
#endif

int
gfxvm_agent_gfx(struct gfxvm_agent *a, uint32_t slot, const uint8_t *m,
    ssize_t n, const int *fds, int nfd, uint8_t *out, size_t room,
    size_t *outn)
{
	struct vgt_gem		g;
	struct vgt_xgem		x;
	uint32_t		s = slot - 1;
	int			i, rv;

	*outn = 0;
	for (i = 0; i < nfd; i++)
		if (a->ops != NULL)
			a->ops->close(a->ops->ctx, fds[i]);
	if (slot < 1 || slot > GFXVM_SLOTS || a->slot[s].fd == -1)
		return (0);	/* none there: nothing to answer */
	if (room < GFXVM_AGENT_GFX_ROOM)
		return (-1);
	if (n <= 0) {
		*outn = end_slot(a, s, out, "its vmm-gfx hung up: ended");
		return (0);
	}
	rv = gfx_check(m, (size_t)n, nfd, &g, &x);
	if (rv < 0) {
		*outn = end_slot(a, s, out, "its vmm-gfx broke the wire: "
		    "ended");
		return (0);
	}
#ifdef GFXVM_SWAP
	if (rv == 1)
		swap(a, s, &g);
#endif
	if (rv == 1)
		*outn = put_rec(out, VGT_CHAN_TRUNK, a->slot[s].tag, &g,
		    sizeof(g));
	else if (rv == 2)
		*outn = put_rec(out, VGT_CHAN_TRUNK, a->slot[s].tag, &x,
		    sizeof(x));
	else
		*outn = put_rec(out, VGT_CHAN_WIRE, a->slot[s].tag, m,
		    (uint32_t)n);
	return (0);
}
