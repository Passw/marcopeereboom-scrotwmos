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

/*
 * Exercise union field access for alignment and layout coverage.
 */
static void
fuzz_msg_fields(const uint8_t *data, size_t size, struct bus_hdr *hdr)
{
	struct bus_msg	msg;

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
	case BUS_MSG_CLIP_DATA:
		(void)msg.u.clip_data.mime_type;
		(void)msg.u.clip_data.buf_offset;
		(void)msg.u.clip_data.buf_len;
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
	case BUS_MSG_NET_TIME:
		if (bus_msg_validate_net_time(&msg.u.net_time) == 0 &&
		    msg.u.net_time.op != BUS_NET_TIME_OFFSET &&
		    msg.u.net_time.op != BUS_NET_TIME_STEP)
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
