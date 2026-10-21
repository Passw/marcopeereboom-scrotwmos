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
 * vgpu_frame -- the frame channel between the compositor and a VM's
 * vmm-gfx (doc/design-vm-frames.md, "The frame channel"), one header
 * both sides include, beside vmm/vgpu_wire.h and in its form.
 *
 * A SOCK_SEQPACKET pair the monitor makes for a VM on a 3D path.  The
 * compositor names a guest's buffer by its resource id in EXPORT;
 * vmm-gfx answers EXPORT_REPLY, with the buffer's dma-buf beside it when
 * the code is OK, and none else.  A descriptor crosses one way only:
 * vmm-gfx's end takes none (SO_PASSRIGHTS off).  The reply carries the
 * EXPORT's sequence number and its res.
 *
 * MAPX and MAPX_REPLY are a gfx VM slot's alone (doc/design-gfx-vm.md,
 * decisions 37 and 40): the gfx VM's VMM asks slot N's vmm-gfx in dom0,
 * started with -S, for a MAPPABLE blob's dma-buf of exactly size, for
 * client N's MAP; the reply carries the cache type and the dma-buf when
 * OK.  EXPORTX and EXPORTX_REPLY are a slot's too (decision 55): the
 * same VMM asks for the dma-buf of a live SHAREABLE blob, as EXPORT
 * does, for a frame client N's compositor named.  A slot's channel
 * carries MAPX and EXPORTX alone, any other channel EXPORT alone.
 *
 * Little-endian, uint32_t and uint64_t only, each message vgw_hdr first,
 * every length exact.  A SOCK_SEQPACKET reader cuts a message longer
 * than its buffer to it, and read(2) says nothing of the rest, so each
 * end reads into VGF_READ bytes, more than any message, and calls
 * vgf_check before it reads any field past the type.
 */

#ifndef _VGPU_FRAME_H_
#define _VGPU_FRAME_H_

#include "vmm/vgpu_wire.h"	/* vgw_hdr */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VGF_EXPORT		1	/* compositor: a resource id */
#define VGF_EXPORT_REPLY	2	/* vmm-gfx: its code, a dma-buf if OK */
#define VGF_MAPX		3	/* a slot's VMM: a blob to map */
#define VGF_MAPX_REPLY		4	/* vmm-gfx -S: code, cache, a dma-buf */
#define VGF_EXPORTX		5	/* a slot's VMM: a frame's G */
#define VGF_EXPORTX_REPLY	6	/* vmm-gfx -S: code, a dma-buf */

/* EXPORT_REPLY's codes. */
#define VGF_OK			1
#define VGF_UNKNOWN		2	/* no live blob of that id */
#define VGF_KIND		3	/* not SHAREABLE, or not a dma-buf */
#define VGF_FAILED		4	/* the export or the fault-in failed */

/* EXPORT: the guest's resource id, and a word that is 0. */
struct vgf_export {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
};

struct vgf_export_reply {
	struct vgw_hdr	hdr;
	uint32_t	code;
	uint32_t	res;
};

/* MAPX: the blob and the size the client's MAP kept. */
struct vgf_mapx {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
	uint64_t	size;
};

/* MAPX_REPLY: its code, the MAPX's res, the cache type, the size. */
struct vgf_mapx_reply {
	struct vgw_hdr	hdr;
	uint32_t	code;
	uint32_t	res;
	uint32_t	cache;
	uint32_t	pad;
	uint64_t	size;
};

/* EXPORTX and its reply: EXPORT's and EXPORT_REPLY's shapes, G for R. */
struct vgf_exportx {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
};

struct vgf_exportx_reply {
	struct vgw_hdr	hdr;
	uint32_t	code;
	uint32_t	res;
};

_Static_assert(sizeof(struct vgf_export) == 24 &&
    sizeof(struct vgf_exportx) == 24 &&
    sizeof(struct vgf_exportx_reply) == 24 &&
    sizeof(struct vgf_export_reply) == 24 &&
    sizeof(struct vgf_mapx) == 32 &&
    sizeof(struct vgf_mapx_reply) == 40,
    "a vgpu_frame message is not its documented length");

/* The read buffer, both ends': larger than every message. */
#define VGF_READ	64

_Static_assert(VGF_READ > sizeof(struct vgf_export) &&
    VGF_READ > sizeof(struct vgf_export_reply) &&
    VGF_READ > sizeof(struct vgf_mapx_reply),
    "the frame channel's read buffer is not past every message");

/* A type's exact length; 0 for no type. */
static inline uint32_t
vgf_len(uint32_t type)
{
	switch (type) {
	case VGF_EXPORT:
		return (sizeof(struct vgf_export));
	case VGF_EXPORT_REPLY:
		return (sizeof(struct vgf_export_reply));
	case VGF_MAPX:
		return (sizeof(struct vgf_mapx));
	case VGF_MAPX_REPLY:
		return (sizeof(struct vgf_mapx_reply));
	case VGF_EXPORTX:
		return (sizeof(struct vgf_exportx));
	case VGF_EXPORTX_REPLY:
		return (sizeof(struct vgf_exportx_reply));
	default:
		return (0);
	}
}

/*
 * One message of n bytes as read: the read's length, the length field
 * and the type's length agree.  Its type, or 0 when it is not a message.
 */
static inline uint32_t
vgf_check(const uint8_t *buf, size_t n)
{
	struct vgw_hdr	h;

	if (n < sizeof(h))
		return (0);
	memcpy(&h, buf, sizeof(h));
	if (h.len != n || vgf_len(h.type) != n)
		return (0);
	return (h.type);
}

#endif
