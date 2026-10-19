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
 * trunk_answer -- a fake vmm-gfx's answer to one wire message, the one
 * code trunk_echo runs inside the gfx VM and trunk_bench runs on a direct
 * socket pair, so the two differ by the trunk alone (doc/design-gfx-vm.md,
 * decision 19).  HELLO gets the capset it names, as vgfx_fake gives it
 * (a DRM capset of Intel Rocket Lake, or a Venus one); CTX_CREATE and
 * BLOB_CREATE a REPLY OK_NODATA; FENCE its FENCE_SIGNALED; MAP a
 * MAP_REPLY that is not OK, since no descriptor crosses the trunk;
 * the rest nothing.
 */

#ifndef _TRUNK_ANSWER_H_
#define _TRUNK_ANSWER_H_

#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <stdint.h>
#include <string.h>

/* The longest answer: a Venus capset. */
#define TRUNK_ANSWER_MAX	(sizeof(struct vgw_capset) + 160)

/* The answer to m, len bytes vgw_check passed, into out: its length. */
static inline uint32_t
trunk_answer(const uint8_t *m, uint32_t len, uint8_t *out)
{
	static const uint32_t	drm[12] = { 1, 1, 6, 0, 3, 0, 0, 2, 0, 4,
				    0, 0x4c8b };
	static const uint32_t	venus[40] = { 1, (1 << 22) | (4 << 12), 1, 1,
				    1, [37] = 1, [38] = 1 };
	struct vgw_map_reply	mr;
	struct vgw_capset	c;
	struct vgw_reply	r;
	struct vgw_hello	h;
	struct vgw_fence	f;
	struct vgw_hdr		q;
	uint32_t		type;

	if ((type = vgw_check(m, len)) == 0)
		return (0);
	memcpy(&q, m, sizeof(q));
	switch (type) {
	case VGW_HELLO:
		memcpy(&h, m, sizeof(h));
		memset(&c, 0, sizeof(c));
		c.hdr.type = VGW_CAPSET;
		c.hdr.seq = q.seq;
		c.id = h.capset;
		c.size = h.capset == VGPU_CAPSET_VENUS ? sizeof(venus) :
		    sizeof(drm);
		c.hdr.len = (uint32_t)sizeof(c) + c.size;
		memcpy(out, &c, sizeof(c));
		memcpy(out + sizeof(c), h.capset == VGPU_CAPSET_VENUS ?
		    (const void *)venus : (const void *)drm, c.size);
		return (c.hdr.len);
	case VGW_CTX_CREATE:
	case VGW_BLOB_CREATE:
		memset(&r, 0, sizeof(r));
		r.hdr.type = VGW_REPLY;
		r.hdr.len = sizeof(r);
		r.hdr.seq = q.seq;
		r.code = VGPU_RESP_OK_NODATA;
		memcpy(out, &r, sizeof(r));
		return (sizeof(r));
	case VGW_FENCE:
		memcpy(&f, m, sizeof(f));
		f.hdr.type = VGW_FENCE_SIGNALED;
		memcpy(out, &f, sizeof(f));
		return (sizeof(f));
	case VGW_MAP:
		memset(&mr, 0, sizeof(mr));
		mr.hdr.type = VGW_MAP_REPLY;
		mr.hdr.len = sizeof(mr);
		mr.hdr.seq = q.seq;
		mr.code = VGPU_RESP_ERR_UNSPEC;
		memcpy(out, &mr, sizeof(mr));
		return (sizeof(mr));
	default:
		return (0);
	}
}

#endif
