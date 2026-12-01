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
 * fuzz_bus_msg — libFuzzer harness for bus message validation.
 *
 * Build:
 *   clang -fsanitize=fuzzer,address -o fuzz_bus_msg \
 *       fuzz_bus_msg.c ../bus/bus_msg.c
 *
 * Run:
 *   ./fuzz_bus_msg [-max_len=256] [-runs=1000000]
 *
 * The harness feeds arbitrary bytes into bus_msg_validate and
 * bus_msg_payload_len.  These functions must never crash, never
 * read out of bounds, and never hang regardless of input.
 */

#include "lib/libbus/bus_msg.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * A NET_PORT_ADD the validator took, checked again another way: a
 * record it passed that this refuses is a bug, and abort() says so.
 */
static void
net_port_add_again(const struct bus_net_port_add *pa)
{
	if (pa->tag == 0 || pa->tag >= 4095)
		abort();
	/* 100.64.0.0 to 100.127.255.255, and a /30's .2. */
	if (pa->addr < 0x64400000ULL || pa->addr > 0x647FFFFFULL ||
	    pa->addr % 4 != 2)
		abort();
}

/* A size one way, then the other: 1..BUS_SURFACE_MAX_DIM, or abort. */
static void
size_again(uint64_t w, uint64_t h)
{
	if (!(w - 1 < BUS_SURFACE_MAX_DIM) || !(h - 1 < BUS_SURFACE_MAX_DIM))
		abort();
}

/* A BUF_FORMATS the validator took, every bound checked again. */
static void
buf_formats_again(const struct bus_buf_formats *bf)
{
	uint64_t	i;

	size_again(bf->width, bf->height);
	if (bf->epoch == 0 || bf->format != BUS_BUF_XRGB8888 ||
	    bf->n > BUS_BUF_MODIFIERS)
		abort();
	for (i = BUS_BUF_MODIFIERS; i > bf->n; i--)
		if (bf->modifier[i - 1] != 0)
			abort();
}

/* A BUF_ADD the validator took, every bound checked again. */
static void
buf_add_again(const struct bus_buf_add *ba)
{
	uint64_t	i;

	size_again(ba->width, ba->height);
	if (ba->epoch == 0 || ba->serial == 0 ||
	    ba->format != BUS_BUF_XRGB8888 || ba->res > UINT32_MAX ||
	    ba->planes == 0 || ba->planes > BUS_BUF_PLANES)
		abort();
	for (i = 0; i < BUS_BUF_PLANES; i++) {
		if (i < ba->planes && ba->stride[i] == 0)
			abort();
		if (i >= ba->planes && (ba->offset[i] | ba->stride[i]) != 0)
			abort();
	}
}

/* A BUF_FRAME the validator took against w by h, checked again. */
static void
buf_frame_again(const struct bus_buf_frame *fr, uint64_t w, uint64_t h)
{
	const struct bus_buf_rect	*r;
	uint64_t			 i;

	if (fr->serial == 0 || fr->n > BUS_BUF_DAMAGE)
		abort();
	for (i = 0; i < BUS_BUF_DAMAGE; i++) {
		r = &fr->damage[i];
		if (i >= fr->n) {
			if ((r->x | r->y | r->w | r->h) != 0)
				abort();
			continue;
		}
		if (r->w == 0 || r->h == 0 ||
		    (__uint128_t)r->x + r->w > w ||
		    (__uint128_t)r->y + r->h > h)
			abort();
	}
}

/* A BUF_RELEASE the validator took, checked again. */
static void
buf_release_again(const struct bus_buf_release *rl)
{
	uint64_t	i;

	if (rl->n == 0 || rl->n > BUS_BUF_LIVE)
		abort();
	for (i = 0; i < BUS_BUF_LIVE; i++)
		if ((rl->serial[i] == 0) == (i < rl->n))
			abort();
}

/* A scene's box the validator took: inside the frame w by h. */
static void
box_again(uint64_t x, uint64_t y, uint64_t bw, uint64_t bh, uint64_t w,
    uint64_t h)
{
	if (bw == 0 || bh == 0 || (__uint128_t)x + bw > w ||
	    (__uint128_t)y + bh > h)
		abort();
}

/* SCENE_ITEMS the validator took against w by h, checked again. */
static void
scene_items_again(const struct bus_scene_items *si, uint64_t w, uint64_t h)
{
	const struct bus_scene_item	*it;
	uint64_t			 i;

	if (si->n == 0 || si->n > BUS_SCENE_CHUNK ||
	    si->first + si->n > BUS_SCENE_ITEMS_MAX || si->seq == 0 ||
	    si->output == 0 || si->output > BUS_SCENE_OUTPUTS)
		abort();
	for (i = 0; i < si->n; i++) {
		it = &si->item[i];
		box_again(it->x, it->y, it->w, it->h, w, h);
		if (it->alpha > 0xffff || it->filter > 1 || it->opaque > 1 ||
		    it->transform > 7)
			abort();
		if (it->kind == BUS_ITEM_SRC && (it->id == 0 ||
		    it->id > UINT32_MAX || it->sw == 0 || it->sh == 0 ||
		    it->sx + it->sw > UINT32_MAX || it->sy + it->sh > UINT32_MAX))
			abort();
		if (it->kind != BUS_ITEM_SRC && (it->kind != BUS_ITEM_RECT ||
		    it->id != 0))
			abort();
	}
}

/*
 * Exercise union field access for alignment and layout coverage.
 */
static void
fuzz_msg_fields(const uint8_t *data, size_t size, struct bus_hdr *hdr)
{
	struct bus_msg	msg;
	uint64_t	w, h, i;

	if (bus_msg_validate(hdr, 64 * 1024) != 0 ||
	    size < sizeof(*hdr) + hdr->len)
		return;

	memset(&msg, 0, sizeof(msg));
	memcpy(&msg.hdr, data, sizeof(msg.hdr));
	memcpy(&msg.u, data + sizeof(msg.hdr), (size_t)hdr->len);

	switch (msg.hdr.type) {
	case BUS_MSG_SURFACE_CREATE:
		(void)msg.u.surface_create.surface_id;
		(void)msg.u.surface_create.width;
		(void)msg.u.surface_create.height;
		(void)msg.u.surface_create.format;
		break;
	case BUS_MSG_SURFACE_DAMAGE:
		(void)msg.u.surface_damage.surface_id;
		(void)msg.u.surface_damage.buf_offset;
		(void)msg.u.surface_damage.buf_len;
		break;
	case BUS_MSG_KEY:
		(void)msg.u.key.keycode;
		(void)msg.u.key.state;
		(void)msg.u.key.mods;
		break;
	case BUS_MSG_POINTER:
		(void)msg.u.pointer.x;
		(void)msg.u.pointer.y;
		(void)msg.u.pointer.button;
		break;
	case BUS_MSG_HELLO:
		(void)msg.u.hello.endian;
		(void)msg.u.hello.version_major;
		break;
	case BUS_MSG_CLIP_SYNC:
		if (bus_msg_validate_clip_sync(&msg.u.clip_sync) == 0 &&
		    msg.u.clip_sync.on > 1)
			abort();
		break;
	case BUS_MSG_NET_PORT_ADD:
		if (bus_msg_validate_net_port_add(&msg.u.net_port_add,
		    BUS_NET_TAG_MAX) == 0)
			net_port_add_again(&msg.u.net_port_add);
		break;
	case BUS_MSG_NET_PORT_DEL:
		if (bus_msg_validate_net_port_del(&msg.u.net_port_del,
		    BUS_NET_TAG_MAX) == 0 && (msg.u.net_port_del.tag == 0 ||
		    msg.u.net_port_del.tag >= 4095))
			abort();
		break;
	case BUS_MSG_NET_PORT_DROPPED:
		if (bus_msg_validate_net_port_dropped(
		    &msg.u.net_port_dropped, 32) == 0 &&
		    (msg.u.net_port_dropped.tag == 0 ||
		    msg.u.net_port_dropped.tag > 32))
			abort();
		break;
	case BUS_MSG_BUF_FORMATS:
		if (bus_msg_validate_buf_formats(&msg.u.buf_formats) == 0)
			buf_formats_again(&msg.u.buf_formats);
		break;
	case BUS_MSG_BUF_ADD:
		if (bus_msg_validate_buf_add(&msg.u.buf_add) == 0)
			buf_add_again(&msg.u.buf_add);
		break;
	case BUS_MSG_BUF_FRAME:
		/* The epoch's size from the input too: its seq. */
		w = (msg.hdr.seq & 0x7fff) + 1;
		h = ((msg.hdr.seq >> 15) & 0x7fff) + 1;
		if (bus_msg_validate_buf_frame(&msg.u.buf_frame, w, h) == 0)
			buf_frame_again(&msg.u.buf_frame, w, h);
		break;
	case BUS_MSG_BUF_REMOVE:
		if (bus_msg_validate_buf_remove(&msg.u.buf_remove) == 0 &&
		    msg.u.buf_remove.serial == 0)
			abort();
		break;
	case BUS_MSG_BUF_RELEASE:
		if (bus_msg_validate_buf_release(&msg.u.buf_release) == 0)
			buf_release_again(&msg.u.buf_release);
		break;
	case BUS_MSG_BUF_PICK:
		if (bus_msg_validate_buf_pick(&msg.u.buf_pick) == 0 &&
		    (msg.u.buf_pick.epoch == 0 || msg.u.buf_pick.n > 1 ||
		    (msg.u.buf_pick.n == 0 && msg.u.buf_pick.modifier != 0)))
			abort();
		break;
	case BUS_MSG_BUF_GIVE:
		if (bus_msg_validate_buf_add(&msg.u.buf_give) == 0)
			buf_add_again(&msg.u.buf_give);
		break;
	case BUS_MSG_SCREEN_OUTPUT:
		if (bus_msg_validate_screen_output(&msg.u.screen_output) == 0 &&
		    (msg.u.screen_output.transform > 7 ||
		    msg.u.screen_output.scale == 0 ||
		    msg.u.screen_output.n > BUS_BUF_MODIFIERS))
			abort();
		break;
	case BUS_MSG_SRC_ADD:
		if (bus_msg_validate_src_add(&msg.u.src_add) == 0 &&
		    (msg.u.src_add.id == 0 || msg.u.src_add.planes == 0 ||
		    msg.u.src_add.planes > BUS_BUF_PLANES ||
		    (msg.u.src_add.kind == BUS_SRC_SHM &&
		    msg.u.src_add.stride[0] < msg.u.src_add.width * 4)))
			abort();
		break;
	case BUS_MSG_SCENE_ITEMS:
		/* The frame's size from the input too: its seq. */
		w = (msg.hdr.seq & 0x7fff) + 1;
		h = ((msg.hdr.seq >> 15) & 0x7fff) + 1;
		if (bus_msg_validate_scene_items(&msg.u.scene_items, w, h) == 0)
			scene_items_again(&msg.u.scene_items, w, h);
		break;
	case BUS_MSG_SCENE:
		w = (msg.hdr.seq & 0x7fff) + 1;
		h = ((msg.hdr.seq >> 15) & 0x7fff) + 1;
		if (bus_msg_validate_scene(&msg.u.scene, w, h) == 0) {
			if (msg.u.scene.items > BUS_SCENE_ITEMS_MAX ||
			    msg.u.scene.n > BUS_SCENE_DAMAGE)
				abort();
			for (i = 0; i < msg.u.scene.n; i++)
				box_again(msg.u.scene.damage[i].x,
				    msg.u.scene.damage[i].y, msg.u.scene.damage[i].w,
				    msg.u.scene.damage[i].h, w, h);
		}
		break;
	case BUS_MSG_NET_TIME:
		if (bus_msg_validate_net_time(&msg.u.net_time) == 0 &&
		    msg.u.net_time.op != BUS_NET_TIME_OFFSET &&
		    msg.u.net_time.op != BUS_NET_TIME_STEP)
			abort();
		break;
	case BUS_MSG_SPAWN_OUT:
		/* A session's, untrusted: n bytes, zeros past them. */
		if (bus_msg_validate_spawn_out(&msg.u.spawn_out) == 0) {
			if (msg.u.spawn_out.id == 0 || msg.u.spawn_out.n == 0 ||
			    msg.u.spawn_out.n > BUS_SPAWN_CHUNK ||
			    (msg.u.spawn_out.fd != 1 &&
			    msg.u.spawn_out.fd != 2))
				abort();
			for (i = msg.u.spawn_out.n; i < BUS_SPAWN_CHUNK; i++)
				if (msg.u.spawn_out.data[i] != 0)
					abort();
		}
		break;
	case BUS_MSG_SPAWN_IN_TAKEN:
		if (bus_msg_validate_spawn_taken(&msg.u.spawn_in_taken) == 0 &&
		    (msg.u.spawn_in_taken.id == 0 ||
		    msg.u.spawn_in_taken.n == 0 ||
		    msg.u.spawn_in_taken.n > BUS_SPAWN_WINDOW))
			abort();
		break;
	case BUS_MSG_SPAWN_EXIT:
		if (bus_msg_validate_spawn_exit(&msg.u.spawn_exit,
		    BUS_SPAWN_REFUSED) == 0 && (msg.u.spawn_exit.id == 0 ||
		    msg.u.spawn_exit.status > 0xffff ||
		    (msg.u.spawn_exit.flags & ~(uint64_t)BUS_SPAWN_REFUSED) ||
		    (msg.u.spawn_exit.flags && msg.u.spawn_exit.status)))
			abort();
		break;
	case BUS_MSG_NET_UPLINK:
		if (bus_msg_validate_net_uplink(&msg.u.net_uplink) == 0 &&
		    msg.u.net_uplink.state != BUS_NET_UPLINK_NONE &&
		    msg.u.net_uplink.state != BUS_NET_UPLINK_LEASE)
			abort();
		break;
	default:
		break;
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct bus_hdr	hdr;

	/*
	 * Feed raw bytes into the header.  If we have fewer bytes
	 * than a header, pad with zeros — the validator must handle
	 * any content.
	 */
	memset(&hdr, 0, sizeof(hdr));
	if (size >= sizeof(hdr))
		memcpy(&hdr, data, sizeof(hdr));
	else if (size > 0)
		memcpy(&hdr, data, size);

	/* These must never crash. */
	(void)bus_msg_validate(&hdr, 64 * 1024);
	(void)bus_msg_validate(&hdr, 0);
	(void)bus_msg_validate(&hdr, UINT64_MAX);
	(void)bus_msg_payload_len(hdr.type, NULL);
	(void)bus_msg_type_name(hdr.type);

	/*
	 * If the header validates, try to fill a full bus_msg
	 * and access the union.  This exercises the struct layout.
	 */
	fuzz_msg_fields(data, size, &hdr);

	return (0);
}
