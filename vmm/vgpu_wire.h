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
 * A SOCK_SEQPACKET socket pair: each message whole, in order.  A
 * descriptor crosses it one way only, from vmm-gfx, one, with a MAP_REPLY
 * that is OK (doc/design-vmm-gfx.md, decision 1): the VMM writes with
 * write(2) alone, and vmm-gfx's end takes none (SO_PASSRIGHTS off); the
 * VMM's end takes them, the one socket of the VMM's that does.  After
 * setup the VMM's io thread reads it with recvmsg alone, room for one
 * descriptor; the setup's CAPSET is read with read(2), which drops any.
 * Little-endian, uint32_t and uint64_t only, every field naturally
 * aligned: no padding a compiler could add, and the sizes are asserted
 * below.  Each message starts with vgw_hdr: its type, its whole length,
 * and a sequence number; a REPLY or MAP_REPLY carries the sequence number
 * of the request it answers.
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
 * takes a context it refused as one it destroyed.  Such a message is
 * bounded: the VMM holds at most VGW_HOLD_MAX chains, and each CTX_CREATE
 * and BLOB_CREATE holds one until its REPLY.  The REPLYs come in order,
 * so once VGW_HOLD_MAX more creates have come after a refusal, the VMM
 * had read its REPLY before it sent the last, and nothing it sent before
 * that is still on the socket.
 *
 * Every length is exact, but CAPSET's and SUBMIT's, which are 32 plus a
 * size bounded below.  A reader reads one message into a buffer one byte
 * longer than the longest it takes there, so a read that fills it was too
 * long, and calls vgw_check before it reads any field past the type.
 *
 * MAP_GEM is the gfx VM's alone (doc/design-gfx-vm.md, decision 39): its
 * vmm-gfx answers a MAP with the blob's resource on its slot's device,
 * G, and no descriptor, and the agent turns it into the trunk's GEM
 * record.  No client's VMM takes it: one that gets it ends its device.
 *
 * EXPORT and EXPORT_GEM are the gfx VM's alone too (decision 54): its
 * agent asks the vmm-gfx of a client for a frame buffer the compositor
 * named, R, and the vmm-gfx answers with its code and G, R's resource on
 * its slot's device, and no descriptor.  No client's VMM sends or takes
 * either, and dom0's vmm-gfx refuses EXPORT.
 */

#ifndef _VGPU_WIRE_H_
#define _VGPU_WIRE_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VGW_VERSION	2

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
#define VGW_MAP			12	/* VMM: RESOURCE_MAP_BLOB's blob */
#define VGW_MAP_REPLY		13	/* vmm-gfx: its descriptor, if OK */
#define VGW_MAP_GEM		14	/* the gfx VM's vmm-gfx: G, no fd */
#define VGW_EXPORT		15	/* the gfx VM's agent: a frame */
#define VGW_EXPORT_GEM		16	/* its vmm-gfx: code, G */

/* The bounds of the two messages of a variable length. */
#define VGW_CAPSET_MAX		4096
#define VGW_PIECE_MAX		32768
#define VGW_SUBMIT_MAX		(1U << 20)	/* SUBMIT_3D's size */

/* A blob's size, at most: both sides check BLOB_CREATE's against it. */
#define VGW_BLOB_MAX		(1ULL << 30)
/* The chains the VMM holds at once, at most (VQ_TAKE_MAX). */
#define VGW_HOLD_MAX		256
/*
 * The VMM's bounds, vmm-gfx's tables sized by them: contexts a VM, rings
 * a context, blobs a VM.  A handle is a generation times VGW_CTX_MAX
 * plus its slot, so handle % VGW_CTX_MAX is the same slot on both sides.
 */
#define VGW_CTX_MAX		256
#define VGW_RINGS		64
#define VGW_BLOBS_MAX		65536

/*
 * Venus's blobs hold descriptors: vmm-gfx keeps vkr's for each, vkr may
 * keep a copy of a dma-buf's, and keeps the one of each import into
 * another context.  Those may fill the descriptor table up to this many
 * short of its soft limit, which vmm-gfx raises to the hard one; the
 * rest stays for what vkr and anv open besides (GFX_FD_SLACK): 64 for
 * the process, and four a context (anv's DRM files of its physical
 * device and its device, a sync file of a submit, one of a fence).
 * Past it a BLOB_CREATE is answered ERR_OUT_OF_MEMORY and an import is
 * refused, so no other call meets EMFILE.  The monitor sets the hard
 * limit, GFX_NOFILE: two for each blob, and the rest.
 */
#define GFX_FD_SLACK		(64 + 4 * VGW_CTX_MAX)
#define GFX_NOFILE		(2 * VGW_BLOBS_MAX + GFX_FD_SLACK)

/* MAP_REPLY's cache types: virtio-gpu's VIRTIO_GPU_MAP_CACHE_*. */
#define VGW_CACHE_CACHED	1
#define VGW_CACHE_UNCACHED	2
#define VGW_CACHE_WC		3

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

/*
 * MAP: the blob the guest maps, and the size the VMM kept at its
 * BLOB_CREATE.  MAP_REPLY: a virtio-gpu response type; when it is OK, a
 * cache type and the size vmm-gfx kept, which must be the VMM's, and one
 * descriptor beside it, else none.
 */
struct vgw_map {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
	uint64_t	size;
};

struct vgw_map_reply {
	struct vgw_hdr	hdr;
	uint32_t	code;
	uint32_t	cache;
	uint64_t	size;
};

/*
 * MAP_GEM: the MAP's sequence number in the header, G, the blob's
 * resource on the gfx VM's slot device, and the size of the MAP.
 */
struct vgw_map_gem {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
	uint64_t	size;
};

/* EXPORT: the compositor's EXPORT's sequence number in the header, R. */
struct vgw_export {
	struct vgw_hdr	hdr;
	uint32_t	res;
	uint32_t	pad;
};

/*
 * EXPORT_GEM: the EXPORT's sequence number, its code (vmm/vgpu_frame.h's
 * EXPORT_REPLY codes), R, and with OK G; else G is 0.
 */
struct vgw_export_gem {
	struct vgw_hdr	hdr;
	uint32_t	code;
	uint32_t	res;
	uint32_t	gem;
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
    sizeof(struct vgw_reply) == 24 &&
    sizeof(struct vgw_map) == 32 &&
    sizeof(struct vgw_map_reply) == 32 &&
    sizeof(struct vgw_map_gem) == 32 &&
    sizeof(struct vgw_export) == 24 &&
    sizeof(struct vgw_export_gem) == 32,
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
	case VGW_MAP:
		return (sizeof(struct vgw_map));
	case VGW_MAP_REPLY:
		return (sizeof(struct vgw_map_reply));
	case VGW_MAP_GEM:
		return (sizeof(struct vgw_map_gem));
	case VGW_EXPORT:
		return (sizeof(struct vgw_export));
	case VGW_EXPORT_GEM:
		return (sizeof(struct vgw_export_gem));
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

/*
 * The index of blob ids each side keeps (vmm/virtio_gpu.c,
 * bin/vmm-gfx/gfx.c): open addressing, linear probing, a power of two of
 * slots, mask one less.  A delete leaves no marker: each entry after the
 * gap in its run moves back into it when its home allows, which
 * vgw_bidx_fills says.
 */
static inline uint32_t
vgw_bidx_home(uint32_t id, uint32_t mask)
{
	return ((id * 2654435761U) & mask);
}

/*
 * The gap at slot i, an entry at slot j after it in the run, its home h:
 * whether it may fill the gap, its home not in (i, j], the run wrapping
 * past the last slot or not.
 */
static inline int
vgw_bidx_fills(uint32_t i, uint32_t j, uint32_t h)
{
	return (i <= j ? (h <= i || h > j) : (h <= i && h > j));
}

#endif
