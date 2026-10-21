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
 * fuzz_gfxvm_agent -- the gfx VM's agent (lib/libsession/gfxvm_agent.c;
 * doc/design-gfx-vm.md) under libFuzzer, both directions and PID
 * 1's answers.  The input is steps, each a byte then its bytes: 0, the
 * trunk's bytes (a length of two bytes, then them); 1, a vmm-gfx's read
 * (its slot, its descriptors, 0 to 3, a length, then the bytes; a
 * length of 0 its hang-up, of 0xffff a read cut short, -1); 2, PID 1's
 * next answers, modelled as given or not (bit 2 set: spawn gives no
 * socket; bit 3 set: a vmm-gfx takes nothing it is sent).  It must never
 * read out of bounds, never crash, and keep its promises: what it puts
 * is within its room; each record a trunk message, END, a GEM record
 * of its exact shape or an EXPORT_REPLY of kind GEM of its
 * exact shape, G with OK alone, or a wire message of what vmm-gfx
 * sends, never a MAP_REPLY OK; what it sends a vmm-gfx a client's type
 * or the wire's EXPORT; no tag's END twice; each
 * descriptor given closed once, and none it was not given.  A promise
 * broken is abort(); a refusal of the trunk ends the input, as it ends
 * the agent.  PID 1's side (gfx_serve, gfx_ask) is not run here; check-vm
 * runs it.
 */

#include "lib/libsession/gfxvm_agent.h"
#include "vmm/vgpu_frame.h"
#include "vmm/virtio_mmio.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define FD_BASE		1000	/* the descriptors given: 1000 and up */
#define FDS		4096

static uint8_t	out[GFXVM_AGENT_ROOM(65536) + GFXVM_AGENT_GFX_ROOM];
static uint8_t	closed[FDS];	/* a descriptor's closes */
static int	spawn_ok = 1, send_ok = 1, next_fd;
static uint32_t	ended[4096];
static size_t	nended;

static int
f_spawn(void *ctx, uint32_t slot, uint32_t tag, uint64_t ram, uint32_t cpu)
{
	(void)ctx;
	(void)tag;
	(void)ram;
	if (slot < 1 || slot > GFXVM_SLOTS || cpu > GFXVM_CPU_MAX_PCT ||
	    ram == 0)
		abort();
	if (!spawn_ok || next_fd >= FDS)
		return (-1);
	return (FD_BASE + next_fd++);
}

static void
f_kill(void *ctx, uint32_t slot)
{
	(void)ctx;
	if (slot < 1 || slot > GFXVM_SLOTS)
		abort();
}

static int
f_send(void *ctx, int fd, const void *msg, size_t len)
{
	(void)ctx;
	if (fd < FD_BASE || fd >= FD_BASE + next_fd || closed[fd - FD_BASE] ||
	    (!vgt_client_type(vgw_check(msg, len)) &&
	    vgw_check(msg, len) != VGW_EXPORT))
		abort();
	return (send_ok ? 0 : -1);
}

static void
f_close(void *ctx, int fd)
{
	(void)ctx;
	if (fd < FD_BASE || fd >= FD_BASE + next_fd || closed[fd - FD_BASE])
		abort();
	closed[fd - FD_BASE] = 1;
}

static const struct gfxvm_agent_ops	ops = {
	NULL, f_spawn, f_kill, f_send, f_close
};

/* What the agent put: each record a promise kept. */
static void
check_out(size_t nout)
{
	struct vgw_map_reply	r;
	struct vgt_gem		g;
	struct vgt_xgem		x;
	struct vgt_hdr		h;
	size_t			off, i;
	uint32_t		tag;

	for (off = 0; off < nout; off += sizeof(h) + h.len) {
		if (nout - off < sizeof(h))
			abort();
		memcpy(&h, out + off, sizeof(h));
		if (h.len > nout - off - sizeof(h))
			abort();
		tag = h.word & VGT_TAG_MASK;
		switch (h.word >> VGT_CHAN_SHIFT) {
		case VGT_CHAN_TRUNK:
			if (vgt_check(out + off + sizeof(h), h.len) ==
			    VGT_MAP_REPLY) {
				memcpy(&g, out + off + sizeof(h), sizeof(g));
				if (h.len != sizeof(g) ||
				    g.kind != VGT_KIND_GEM)
					abort();
				break;
			}
			if (vgt_check(out + off + sizeof(h), h.len) ==
			    VGT_EXPORT_REPLY) {
				memcpy(&x, out + off + sizeof(h), sizeof(x));
				if (h.len != sizeof(x) ||
				    x.kind != VGT_KIND_GEM ||
				    (x.code == VGF_OK) != (x.gem != 0))
					abort();
				break;
			}
			if (vgt_check(out + off + sizeof(h), h.len) != VGT_END)
				abort();
			for (i = 0; i < nended; i++)
				if (ended[i] == tag)
					abort();
			if (nended < sizeof(ended) / sizeof(ended[0]))
				ended[nended++] = tag;
			break;
		case VGT_CHAN_WIRE:
			switch (vgw_check(out + off + sizeof(h), h.len)) {
			case VGW_CAPSET:
			case VGW_REPLY:
			case VGW_FENCE_SIGNALED:
				break;
			case VGW_MAP_REPLY:
				memcpy(&r, out + off + sizeof(h), sizeof(r));
				if (r.code == VGPU_RESP_OK_NODATA)
					abort();
				break;
			default:
				abort();
			}
			break;
		default:
			abort();
		}
	}
}

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static struct gfxvm_agent	a;
	int				fds[3], nfd, i, cut;
	size_t				len, nout;
	uint32_t			slot;

	gfxvm_agent_init(&a, NULL, &ops);
	memset(closed, 0, sizeof(closed));
	spawn_ok = send_ok = 1;
	next_fd = 0;
	nended = 0;
	while (size >= 1) {
		switch (data[0] % 3) {
		case 0:
			if (size < 3)
				return (0);
			len = (size_t)(data[1] | data[2] << 8);
			data += 3;
			size -= 3;
			if (len > size)
				len = size;
			if (gfxvm_agent_feed(&a, data, len, out,
			    GFXVM_AGENT_ROOM(len), &nout) != 0)
				return (0);
			if (nout > GFXVM_AGENT_ROOM(len))
				abort();
			check_out(nout);
			break;
		case 1:
			if (size < 5)
				return (0);
			slot = data[1] % (GFXVM_SLOTS + 2);
			nfd = data[2] % 4;
			len = (size_t)(data[3] | data[4] << 8);
			data += 5;
			size -= 5;
			if (len > size && len != 0xffff)
				len = size;
			if (len > GFXVM_AGENT_GFX_READ - 1 && len != 0xffff)
				len = GFXVM_AGENT_GFX_READ - 1;
			for (i = 0; i < nfd && next_fd < FDS; i++)
				fds[i] = FD_BASE + next_fd++;
			nfd = i;
			cut = len == 0xffff;
			if (cut)
				len = 0;
			if (gfxvm_agent_gfx(&a, slot, data, cut ? -1 :
			    (ssize_t)len, fds, nfd, out, GFXVM_AGENT_GFX_ROOM,
			    &nout) != 0 ||
			    nout > GFXVM_AGENT_GFX_ROOM)
				abort();
			for (i = 0; i < nfd; i++)
				if (!closed[fds[i] - FD_BASE])
					abort();
			check_out(nout);
			break;
		default:
			spawn_ok = data[0] & 4 ? 0 : 1;
			send_ok = data[0] & 8 ? 0 : 1;
			len = 0;
			data++;
			size--;
			continue;
		}
		data += len;
		size -= len;
	}
	return (0);
}
