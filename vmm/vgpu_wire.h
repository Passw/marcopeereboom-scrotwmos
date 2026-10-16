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
 * vgpu_wire -- the messages between swm-vmm's GPU device and vmm-gfx
 * (doc/design-vm-gpu.md, "The channel to vmm-gfx"), one header both
 * sides include, as lib/libbus/bus_msg.h is for the bus.
 *
 * A SOCK_SEQPACKET socket pair: each message whole, in order, and never
 * a descriptor (the VMM's end takes none, SO_PASSRIGHTS off, and the VMM
 * writes with write(2) alone).  Little-endian, uint32_t and uint64_t
 * only, every field naturally aligned: no padding a compiler could add,
 * and the sizes are asserted below.  Each message starts with vgw_hdr:
 * its type, its whole length, and a sequence number; a REPLY carries the
 * sequence number of the request it answers.
 *
 * A ctx field is the VMM's handle for a context, never the guest's id:
 * the guest gives a destroyed context's id to the next one at once, while
 * the old one may still have fences to signal.  CTX_CREATE names a new
 * handle, and no handle is 0, which FENCE and FENCE_SIGNALED keep for the
 * device's timeline.
 *
 * vmm-gfx signals every FENCE it gets, in order on each timeline, and
 * never leaves one: destroying a context signals every FENCE still
 * waiting on it, and a FENCE on a context it has destroyed it signals at
 * once.  The VMM holds a chain behind each FENCE; one never signaled ends
 * the device (decision 7).
 *
 * A REPLY that is not OK undoes its CTX_CREATE or BLOB_CREATE in the VMM
 * too: the context or blob is no longer live there, and nothing more of
 * it is sent.  The guest's ring does not wait for the REPLY, so what was
 * sent of it before the REPLY came is already on the socket: vmm-gfx
 * takes a context it refused as one it destroyed.
 *
 * Every length is exact, but CAPSET's and SUBMIT's, which are 32 plus a
 * size bounded below.  A reader reads one message into a buffer one byte
 * longer than the longest it takes there, so a read that fills it was too
 * long, and calls vgw_check before it reads any field past the type.
 */

#ifndef _VGPU_WIRE_H_
#define _VGPU_WIRE_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VGW_VERSION	1

#define VGW_HELLO		1	/* VMM: the capset it names */
#define VGW_CAPSET		2	/* vmm-gfx: that capset's block */
#define VGW_CTX_CREATE		3
#define VGW_CTX_DESTROY		4
#define VGW_CTX_RES		5	/* attach or detach */
#define VGW_BLOB_CREATE		6
#define VGW_RES_UNREF		7
#define VGW_SUBMIT		8	/* a piece of SUBMIT_3D's bytes */
#define VGW_FENCE		9
#define VGW_REPLY		10	/* vmm-gfx: CTX_CREATE, BLOB_CREATE */
#define VGW_FENCE_SIGNALED	11	/* vmm-gfx */

/* The bounds of the two messages of a variable length. */
#define VGW_CAPSET_MAX		4096
#define VGW_PIECE_MAX		32768
#define VGW_SUBMIT_MAX		(1U << 20)	/* SUBMIT_3D's size */

/* FENCE's ring for the device's one timeline, ctx 0. */
#define VGW_RING_DEVICE		0xffffffffU
#define VGW_NAME_MAX		64

struct vgw_hdr {
	uint32_t	type;
	uint32_t	len;		/* the whole message */
	uint64_t	seq;
};

struct vgw_hello {
	struct vgw_hdr	hdr;
	uint32_t	version;
	uint32_t	capset;
};

struct vgw_capset {
	struct vgw_hdr	hdr;
	uint32_t	id;
	uint32_t	version;
	uint32_t	size;		/* the bytes after this, 1 to 4096 */
	uint32_t	pad;
};

struct vgw_ctx_create {
	struct vgw_hdr	hdr;
	uint32_t	ctx;
	uint32_t	capset;
	uint32_t	nlen;
	uint32_t	pad;
	char		name[VGW_NAME_MAX];
};

struct vgw_ctx_destroy {
	struct vgw_hdr	hdr;
	uint32_t	ctx;
	uint32_t	pad;
};

struct vgw_ctx_res {
	struct vgw_hdr	hdr;
	uint32_t	ctx;
	uint32_t	res;
	uint32_t	attach;		/* 1 attach, 0 detach */
	uint32_t	pad;
};

struct vgw_blob_create {
	struct vgw_hdr	hdr;
	uint32_t	ctx;
	uint32_t	res;
	uint64_t	blob_id;
	uint64_t	size;
	uint32_t	flags;
	uint32_t	pad;
};

struct vgw_res_unref {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
};

struct vgw_submit {
	struct vgw_hdr	hdr;
	uint32_t	ctx;
	uint32_t	total;		/* SUBMIT_3D's size */
	uint32_t	off;		/* this piece's offset in it */
	uint32_t	size;		/* the bytes after this, 1 to 32768 */
};

/* FENCE and FENCE_SIGNALED. */
struct vgw_fence {
	struct vgw_hdr	hdr;
	uint32_t	ctx;
	uint32_t	ring;
	uint64_t	fence;
};

struct vgw_reply {
	struct vgw_hdr	hdr;
	uint32_t	code;		/* a virtio-gpu response type */
	uint32_t	pad;
};

_Static_assert(sizeof(struct vgw_hdr) == 16 &&
    sizeof(struct vgw_hello) == 24 &&
    sizeof(struct vgw_capset) == 32 &&
    sizeof(struct vgw_ctx_create) == 96 &&
    sizeof(struct vgw_ctx_destroy) == 24 &&
    sizeof(struct vgw_ctx_res) == 32 &&
    sizeof(struct vgw_blob_create) == 48 &&
    sizeof(struct vgw_res_unref) == 24 &&
    sizeof(struct vgw_submit) == 32 &&
    sizeof(struct vgw_fence) == 32 &&
    sizeof(struct vgw_reply) == 24,
    "a vgpu_wire message is not its documented length");

/* The read buffers: one byte past the longest message taken there. */
#define VGW_READ_SETUP	(sizeof(struct vgw_capset) + VGW_CAPSET_MAX + 1)
#define VGW_READ_VMM	(sizeof(struct vgw_fence) + 1)
#define VGW_READ_GFX	(sizeof(struct vgw_submit) + VGW_PIECE_MAX + 1)

/* A type's exact length; 0 for CAPSET and SUBMIT, and for no type. */
static inline uint32_t
vgw_len(uint32_t type)
{
	switch (type) {
	case VGW_HELLO:
		return (sizeof(struct vgw_hello));
	case VGW_CTX_CREATE:
		return (sizeof(struct vgw_ctx_create));
	case VGW_CTX_DESTROY:
		return (sizeof(struct vgw_ctx_destroy));
	case VGW_CTX_RES:
		return (sizeof(struct vgw_ctx_res));
	case VGW_BLOB_CREATE:
		return (sizeof(struct vgw_blob_create));
	case VGW_RES_UNREF:
		return (sizeof(struct vgw_res_unref));
	case VGW_FENCE:
	case VGW_FENCE_SIGNALED:
		return (sizeof(struct vgw_fence));
	case VGW_REPLY:
		return (sizeof(struct vgw_reply));
	default:
		return (0);
	}
}

/*
 * One message of n bytes as read: the read's length, the length field
 * and the type's length agree, and for CAPSET and SUBMIT the size is in
 * its bound and the length 32 plus it.  Its type, or 0 when it is not a
 * message.  Nothing past the header is read but those sizes.
 */
static inline uint32_t
vgw_check(const uint8_t *buf, size_t n)
{
	struct vgw_hdr	h;
	uint32_t	size, max;

	if (n < sizeof(h))
		return (0);
	memcpy(&h, buf, sizeof(h));
	if (h.len != n)
		return (0);
	if (h.type == VGW_CAPSET || h.type == VGW_SUBMIT) {
		if (n < sizeof(struct vgw_capset))
			return (0);
		memcpy(&size, buf + (h.type == VGW_CAPSET ?
		    offsetof(struct vgw_capset, size) :
		    offsetof(struct vgw_submit, size)), sizeof(size));
		max = h.type == VGW_CAPSET ? VGW_CAPSET_MAX : VGW_PIECE_MAX;
		if (size == 0 || size > max ||
		    n != sizeof(struct vgw_capset) + (size_t)size)
			return (0);
		return (h.type);
	}
	if (vgw_len(h.type) == 0 || vgw_len(h.type) != n)
		return (0);
	return (h.type);
}

#endif
