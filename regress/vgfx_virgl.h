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
 * vgfx_virgl -- a fake virglrenderer and render node for vmm-gfx's
 * server (bin/vmm-gfx/gfx.c), as test_vgfx and fuzz_vgfx_wire link it:
 * each virgl_renderer_* call gfx.c makes is recorded, with its
 * arguments, in a struct vfake the test may share with the server's
 * process (MAP_SHARED), and answered as the test set it.  The node's
 * functions likewise: no device is opened, and LMEM is what the test
 * says.
 *
 * Fences are signaled as virglrenderer signals a fence on a timeline
 * with nothing queued: from the caller's thread, inside its own call.
 * Or, with storm set, not at all, until a SUBMIT of the bytes "STRM":
 * then storm threads, made at virgl_renderer_init as virglrenderer's
 * own are made before vmm-gfx's list, call the fence callback for every
 * (context, ring) the test named, fences 1 to storm_fences, as fast as
 * they can, and record how long the longest call took.
 *
 * vkr likewise: each vkr_renderer_* call recorded, a blob made as vkr
 * makes it (a memfd that may take seals, sized; or, with vk_dmabuf, a
 * blob vkr calls a dma-buf, of which it keeps a copy, as it does of
 * memory that may be exported; or, with vk_opaque, one of its opaque
 * kind, kept the same), an import of an id the context already holds
 * refused, as virglrenderer.patch refuses it, a dma-buf's descriptor
 * kept; and the driconf option vmm-gfx sets, as vkr_renderer_init finds
 * it in the environment.  And anv's entry point, for Venus's probe: an
 * instance whose one device sits on the node gfx_node_open opens
 * (/dev/null here), or on another, or none, as the test says.
 */

#ifndef _VGFX_VIRGL_H_
#define _VGFX_VIRGL_H_

#include <stdint.h>

#define VFAKE_CALLS	8192
#define VFAKE_STORM	8		/* threads */
#define VFAKE_TL	256		/* storm timelines */

enum {
	VF_INIT = 1, VF_CAPSET, VF_FILL, VF_CTX_CREATE, VF_CTX_DESTROY,
	VF_SUBMIT, VF_ATTACH, VF_DETACH, VF_UNREF, VF_BLOB, VF_MAP_INFO,
	VF_EXPORT, VF_FENCE, VF_SCREEN,
	/* vkr's, and anv's instance (Venus's probe) */
	VF_VK_INSTANCE, VKR_INIT, VKR_CTX_CREATE, VKR_CTX_DESTROY, VKR_SUBMIT,
	VKR_FENCE, VKR_CREATE, VKR_IMPORT, VKR_DESTROY
};

#define VFAKE_IMPORTS	64		/* (context, blob) pairs vkr holds */

struct vfake_call {
	uint32_t	what;		/* VF_* */
	uint32_t	a, b, c;	/* its arguments, in order */
	uint64_t	d, e;
	uint64_t	sum;		/* SUBMIT: its bytes' FNV-1a */
};

struct vfake {
	struct vfake_call call[VFAKE_CALLS];
	uint32_t	ncalls;

	/* What the next calls answer. */
	int		node;		/* gfx_node_find: 0 or -1 */
	int		lmem;		/* gfx_node_lmem */
	int		init;		/* virgl_renderer_init */
	uint32_t	capset_size;	/* 0: 160, a DRM capset's */
	int		ctx_err;	/* the next CTX_CREATE's, once */
	int		blob_err;	/* the next BLOB_CREATE's (negative) */
	int		submit_err;
	int		fence_err;
	uint32_t	fd_type;	/* export: VIRGL_..._FD_TYPE_* */
	int		export_fd;	/* duplicated at each export */
	uint32_t	map_info;
	/* The screen role: its takes, and the last one's lseek size. */
	uint32_t	takes;
	int64_t		take_size;

	/* Venus: anv's devices and vkr's blobs. */
	int		vk_nodev;	/* anv finds no device */
	int		vk_other;	/* its one device on another node */
	int		vk_unsealable;	/* the next memfd takes no seal */
	int		vk_dmabuf;	/* blobs made dma-bufs, copies kept */
	int		vk_opaque;	/* blobs made of vkr's opaque kind */
	/* The driconf option vmm-gfx sets, as vkr_renderer_init saw it. */
	char		vk_isync[8];
	uint32_t	imp_ctx[VFAKE_IMPORTS];
	uint32_t	imp_res[VFAKE_IMPORTS];
	int		imp_fd[VFAKE_IMPORTS];	/* a copy kept, plus 1 */

	/* The storm (test_vgfx's, under check-tsan too). */
	int		storm;		/* fences not signaled at their call */
	uint32_t	storm_fences;
	uint32_t	storm_ctx[VFAKE_TL];
	uint32_t	storm_ring[VFAKE_TL];
	uint32_t	storm_n;
	uint32_t	storm_go;
	uint32_t	storm_done;
	uint64_t	storm_max_ns;	/* the longest callback */
	uint64_t	storm_calls;
};

/* The state the fake reads and writes: the test's, else its own. */
extern struct vfake	*vfake;

#endif
