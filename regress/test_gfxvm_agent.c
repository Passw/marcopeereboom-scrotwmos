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
 * test_gfxvm_agent -- the gfx VM's reader of its trunk
 * (lib/libsession/gfxvm_agent.c; doc/design-gfx-vm.md), on bytes
 * as its VMM writes them: ADD and DEL kept, a tag's first record
 * answered by its END and no other, records cut anywhere read the same,
 * and every record the VMM never writes the agent's end.
 */

#include "lib/libsession/gfxvm_agent.h"

#include <stdio.h>
#include <string.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

static struct gfxvm_agent	a;
static uint8_t			out[8 * GFXVM_AGENT_OUT];
static size_t			nout;
static int			said;

static void
say(const char *line)
{
	(void)line;
	said++;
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
test_keep(void)
{
	uint8_t	b[512];
	size_t	n, i;
	int	ok;

	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	CHECK(feed(b, n) == 0 && nout == 0 && a.slot[0].live &&
	    a.slot[0].tag == 0, "an ADD keeps its slot's tag, answers nothing");
	n = hello(b, 0);
	CHECK(feed(b, n) == 0 && nout == GFXVM_AGENT_OUT && is_end(0, 0),
	    "a tag's first record is answered by its END");
	CHECK(feed(b, n) == 0 && nout == 0,
	    "and only the first: the END is written once");
	n = del(b, 0);
	n += add(b + n, GFXVM_SLOTS, 1);
	n += hello(b + n, GFXVM_SLOTS);
	CHECK(feed(b, n) == 0 && nout == GFXVM_AGENT_OUT &&
	    is_end(0, GFXVM_SLOTS),
	    "DEL, the slot's next ADD, its tag's first record: its END");

	/* Two slots in one read, cut a byte at a time: the same answers. */
	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	n += add(b + n, 1, 2);
	n += hello(b + n, 1);
	n += hello(b + n, 0);
	ok = 1;
	for (i = 0; i < n; i++) {
		if (feed(b + i, 1) != 0)
			ok = 0;
		if (nout != 0 && !(is_end(0, i < n - sizeof(struct vgt_hdr) -
		    sizeof(struct vgw_hello) ? 1 : 0)))
			ok = 0;
	}
	CHECK(ok && a.slot[0].ended && a.slot[1].ended,
	    "records cut a byte at a time are read whole, each tag ended");
	CHECK(said > 0, "it says what it did");
}

static void
test_refused(void)
{
	struct vgt_end	e;
	struct vgt_hdr	h;
	uint8_t		b[512];
	size_t		n;

	gfxvm_agent_init(&a, say);
	h.word = VGT_WORD(VGT_CHAN_WIRE, 0);
	h.len = 0;
	CHECK(feed((uint8_t *)&h, sizeof(h)) == -1,
	    "refused: a length of 0");
	gfxvm_agent_init(&a, say);
	h.len = VGT_MSG_MAX + 1;
	CHECK(feed((uint8_t *)&h, sizeof(h)) == -1,
	    "refused: a length past the longest message");

	gfxvm_agent_init(&a, say);
	n = hello(b, 0);
	CHECK(feed(b, n) == -1, "refused: a record of a tag never added");
	gfxvm_agent_init(&a, say);
	n = add(b, 0, 2);
	CHECK(feed(b, n) == -1, "refused: an ADD of a slot not its tag's");
	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	n += add(b + n, GFXVM_SLOTS, 1);
	CHECK(feed(b, n) == -1, "refused: a second ADD of a live slot");
	gfxvm_agent_init(&a, say);
	n = del(b, 0);
	CHECK(feed(b, n) == -1, "refused: a DEL of a tag not live");
	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	n += del(b + n, GFXVM_SLOTS);
	CHECK(feed(b, n) == -1, "refused: a DEL of another tag of the slot");

	gfxvm_agent_init(&a, say);
	memset(&e, 0, sizeof(e));
	e.hdr.type = VGT_END;
	e.hdr.len = sizeof(e);
	n = add(b, 0, 1);
	n += rec(b + n, VGT_CHAN_TRUNK, 0, &e, sizeof(e));
	CHECK(feed(b, n) == -1, "refused: an END, the agent's own");
	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	n += rec(b + n, VGT_CHAN_FRAME, 0, &e, sizeof(e));
	CHECK(feed(b, n) == -1, "refused: the frame channel");

	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	n += rec(b + n, VGT_CHAN_WIRE, 0, "x", 1);
	CHECK(feed(b, n) == -1, "refused: a wire record shorter than a "
	    "message");
	gfxvm_agent_init(&a, say);
	{
		struct vgw_fence	f;

		memset(&f, 0, sizeof(f));
		f.hdr.type = VGW_FENCE_SIGNALED;
		f.hdr.len = sizeof(f);
		n = add(b, 0, 1);
		n += rec(b + n, VGT_CHAN_WIRE, 0, &f, sizeof(f));
		CHECK(feed(b, n) == -1, "refused: a message vmm-gfx sends, "
		    "which no client does");
	}
	gfxvm_agent_init(&a, say);
	n = add(b, GFXVM_SLOTS, 1);
	n += del(b + n, GFXVM_SLOTS);
	n += add(b + n, 0, 1);
	CHECK(feed(b, n) == -1, "refused: an ADD of a tag older than the "
	    "slot's last (decision 22)");

	gfxvm_agent_init(&a, say);
	n = add(b, 0, 1);
	n += hello(b + n, 0);
	CHECK(gfxvm_agent_feed(&a, b, n, out, GFXVM_AGENT_OUT - 1,
	    &nout) == -1, "refused: no room for the END");
}

int
main(void)
{
	test_keep();
	test_refused();
	fprintf(stderr, "test_gfxvm_agent: %d/%d passed\n", tests - failures,
	    tests);
	return (failures != 0);
}
