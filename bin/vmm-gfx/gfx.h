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
 * vmm-gfx's pieces (doc/design-vmm-gfx.md): the server of the wire
 * (gfx.c), the render node (gfx_node.c) and the seccomp list
 * (seccomp_gfx.c).  regress/test_vgfx links gfx.c against fakes of
 * virglrenderer, vkr, anv's entry point and the node.
 */

#ifndef _VMM_GFX_GFX_H_
#define _VMM_GFX_GFX_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <virglrenderer.h>

/*
 * vkr's API, Venus's (doc/design-vmm-gfx.md, decision 9): what the
 * render server's state code calls, as virglrenderer 1.3.0's
 * src/venus/vkr_renderer.h and src/virgl_resource.h have it.  Neither
 * header is installed (the first includes the build's config.h), so the
 * calls vmm-gfx makes are declared here; virglrenderer.patch keeps them
 * global in the static library.
 */
#define VKR_RENDERER_THREAD_SYNC	(1u << 0)
#define VKR_RENDERER_ASYNC_FENCE_CB	(1u << 1)

enum virgl_resource_fd_type {
	VIRGL_RESOURCE_FD_DMABUF,
	VIRGL_RESOURCE_FD_OPAQUE,
	VIRGL_RESOURCE_FD_SHM,
	VIRGL_RESOURCE_OPAQUE_HANDLE,
	VIRGL_RESOURCE_FD_INVALID = -1
};

struct virgl_resource_vulkan_info {
	uint8_t		device_uuid[16];
	uint8_t		driver_uuid[16];
	uint64_t	allocation_size;
	uint32_t	memory_type_index;
};

typedef void	(*vkr_renderer_retire_fence_callback_type)(uint32_t ctx_id,
		    uint32_t ring_idx, uint64_t fence_id);

struct vkr_renderer_callbacks {
	virgl_log_callback_type			 debug_logger;
	vkr_renderer_retire_fence_callback_type	 retire_fence;
};

size_t	vkr_get_capset(void *capset, uint32_t flags);
bool	vkr_renderer_init(uint32_t flags,
	    const struct vkr_renderer_callbacks *cbs);
bool	vkr_renderer_create_context(uint32_t ctx_id, uint32_t ctx_flags,
	    uint32_t nlen, const char *name);
void	vkr_renderer_destroy_context(uint32_t ctx_id);
bool	vkr_renderer_submit_cmd(uint32_t ctx_id, void *cmd, uint32_t size);
bool	vkr_renderer_submit_fence(uint32_t ctx_id, uint32_t flags,
	    uint64_t ring_idx, uint64_t fence_id);
bool	vkr_renderer_create_resource(uint32_t ctx_id, uint32_t res_id,
	    uint64_t blob_id, uint64_t blob_size, uint32_t blob_flags,
	    enum virgl_resource_fd_type *out_fd_type, int *out_res_fd,
	    uint32_t *out_map_info,
	    struct virgl_resource_vulkan_info *out_vulkan_info);
bool	vkr_renderer_import_resource(uint32_t ctx_id, uint32_t res_id,
	    enum virgl_resource_fd_type fd_type, int fd, uint64_t size);
void	vkr_renderer_destroy_resource(uint32_t ctx_id, uint32_t res_id);

/*
 * The server, on the socket fd for the path of capset (VGPU_CAPSET_DRM
 * or VGPU_CAPSET_VENUS), and the frame channel ffd (-1 none, which is
 * the server's to close),
 * name in each log line: the probe, virglrenderer and the seccomp list at
 * HELLO, then every message in the order sent, until the VMM hangs up (0)
 * or breaks the protocol (1).
 */
int	gfx_serve(int fd, int ffd, uint32_t capset, const char *name);
/*
 * The same in steps, for a fuzzer: gfx_start, each message as read to
 * gfx_msg (-1 when it ends the server), or as read from the frame channel
 * to gfx_frame (-1 when the channel is closed, or none), gfx_wake after
 * each to send the fences signaled, gfx_stop to destroy what is left.
 */
int	gfx_start(int fd, int ffd, uint32_t capset, const char *name);
/* A gfx VM slot's vmm-gfx (-S): its frame channel takes MAPX, not EXPORT. */
void	gfx_set_slot(int on);
void	gfx_set_screen(int ifd);
int	gfx_msg(const uint8_t *buf, size_t n);
int	gfx_frame(const uint8_t *buf, size_t n);
int	gfx_import(void);
int	gfx_wake(void);
void	gfx_stop(void);
#if defined(GFXVM) && defined(VGFX_FUZZ)
/*
 * The gfx VM's fuzzer's, in its build alone: the descriptor vkr gave
 * for live blob res, a dma-buf of the slot's device, the server's (not
 * to be closed), which a guest's writes reach through a map of it; or
 * -1.
 */
int	gfx_blob_dmabuf(uint32_t res);
#endif
void	gfx_log(const char *, ...) __attribute__((format(printf, 1, 2)));

/*
 * The render node: the one /dev/dri/renderD* in vmm-gfx's root, found
 * once (0, or -1 said); a new open of it for each DRM file (-1 errno);
 * whether its GPU has memory of its own, LMEM (1, 0, -1 the query failed).
 */
int	gfx_node_find(void);
int	gfx_node_open(void);
int	gfx_node_lmem(int fd);
int	gfx_node_virtio(int fd);

/* The path's seccomp list, with TSYNC: 0 or -1 said. */
int	gfx_seccomp_install(uint32_t capset, int screen);

#endif
