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
 * vgfx_fake -- a fake vmm-gfx, the VMM's GPU peer where the real one is
 * not (doc/design-vm-gpu.md): the vgpu_wire.h messages,
 * spoken from the other end of the VMM's -R socket.  test_vgpu, the
 * fuzzers and check-vm's host process use it.
 *
 * Every message it reads, it reads with recvmsg and room for a
 * descriptor, from an end that takes them: a VMM that sent one would be
 * caught, so each read is a proof that the VMM sends none.  It answers a
 * MAP as vmm-gfx does (doc/design-vmm-gfx.md): a memfd of the
 * blob's size, sealed against shrinking and growing, beside an OK
 * MAP_REPLY; and when the blob is unref'd it says the memfd's last word,
 * which the guest wrote through its mapping.
 */

#ifndef _VGFX_FAKE_H_
#define _VGFX_FAKE_H_

#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/types.h>
#include <sys/socket.h>

#include <stdint.h>

/* Linux 6.16, asm-generic/socket.h; lib/libsession/net_switch.h's too. */
#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS	83
#endif

/* Mesa's drm_hw.h, a DRM capset's context_type: VIRTGPU_DRM_CONTEXT_I915. */
#define VGFX_DRM_CONTEXT_I915	3

/* What vgfx_serve saw. */
struct vgfx_stats {
	uint64_t	msgs;		/* every message, none with a cmsg */
	uint64_t	ctx_create;
	uint64_t	ctx_destroy;
	uint64_t	ctx_res;
	uint64_t	blob_create;
	uint64_t	res_unref;
	uint64_t	submit;		/* pieces */
	uint64_t	submit_bytes;
	uint64_t	fence;
	uint64_t	map;		/* MAP_REPLY with a memfd */
	uint32_t	last_capset;	/* CTX_CREATE's */
	int		bad;		/* a message that broke the protocol */
};

/*
 * A SOCK_SEQPACKET pair: sv[0] the VMM's, which takes descriptors as -R
 * must; sv[1] the fake's, which takes them too, to catch one.  0 or -1.
 */
int	vgfx_pair(int sv[2]);
/* CAPSET onto the fake's end, ahead of HELLO: the setup reads it at once. */
int	vgfx_capset(int fd, uint32_t id, uint32_t version, const void *data,
	    uint32_t size);
/*
 * One message from the VMM within ms (-1: wait for ever) into buf, at
 * least VGW_READ_GFX bytes: its length; 0 when the VMM hung up, -1 when
 * nothing came, -2 when it broke the protocol -- a descriptor or any
 * control data with it, or not a message of its length.
 */
ssize_t	vgfx_recv(int fd, uint8_t *buf, int ms);
int	vgfx_reply(int fd, uint64_t seq, uint32_t code);
int	vgfx_signal(int fd, uint32_t ctx, uint32_t ring, uint64_t fence);
/*
 * A MAP_REPLY of seq: code, cache, size, and mfd beside it when mfd is
 * not -1, else no descriptor.  0 or -1.
 */
/*
 * MAP_GEM, the gfx VM's vmm-gfx's answer to a MAP; vgfx_gem set, the
 * serve loop answers each MAP of a blob it holds so.
 */
extern int	vgfx_gem;
int	vgfx_map_gem(int fd, uint64_t seq, uint32_t res, uint64_t size);
int	vgfx_map_reply(int fd, uint64_t seq, uint32_t code, uint32_t cache,
	    uint64_t size, int mfd);
/*
 * A memfd of size bytes, sealed against shrinking and growing when
 * sealed: as vmm-gfx gives one.  -1 when it could not be made.
 */
int	vgfx_memfd(uint64_t size, int sealed);
/*
 * The fake at work, until the VMM hangs up or *stop: REPLY OK_NODATA to
 * every CTX_CREATE and BLOB_CREATE, FENCE_SIGNALED to every FENCE, a
 * memfd to every MAP of a blob it made (vgfx_memfd), each counted in st;
 * a message that breaks the protocol is counted bad and the fake hangs
 * up.  verbose says each CTX_CREATE, and each unref'd blob's last word,
 * on stdout.  end_submit, when not 0: the fake hangs up at that SUBMIT,
 * counted whole when its last piece is in, as a vmm-gfx that dies while
 * the guest waits on it.
 */
void	vgfx_serve(int fd, struct vgfx_stats *st, const int *stop,
	    int verbose, int end_submit);

#endif
