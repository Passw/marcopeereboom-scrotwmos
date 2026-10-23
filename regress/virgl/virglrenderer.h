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
 * The part of virglrenderer 1.3.0's public header (src/virglrenderer.h)
 * that bin/vmm-gfx/gfx.c calls, its names and values as there, for the
 * host's build of regress/test_vgfx and fuzz_vgfx_wire: they link gfx.c
 * against regress/vgfx_virgl.c, a fake that records each call, and the
 * host has no virglrenderer.  vmm-gfx itself is built against the real
 * header in the dom0 prefix, never this one.
 */

#ifndef VIRGLRENDERER_H
#define VIRGLRENDERER_H

#include <stdint.h>
#include <stdbool.h>

struct iovec;

typedef void *virgl_renderer_gl_context;
struct virgl_renderer_gl_ctx_param;

#define VIRGL_RENDERER_CALLBACKS_VERSION 4

struct virgl_renderer_callbacks {
	int	version;
	void	(*write_fence)(void *cookie, uint32_t fence);
	virgl_renderer_gl_context (*create_gl_context)(void *cookie,
		    int scanout_idx, struct virgl_renderer_gl_ctx_param *param);
	void	(*destroy_gl_context)(void *cookie,
		    virgl_renderer_gl_context ctx);
	int	(*make_current)(void *cookie, int scanout_idx,
		    virgl_renderer_gl_context ctx);
	int	(*get_drm_fd)(void *cookie);
	void	(*write_context_fence)(void *cookie, uint32_t ctx_id,
		    uint32_t ring_idx, uint64_t fence_id);
	int	(*get_server_fd)(void *cookie, uint32_t version);
	void	*(*get_egl_display)(void *cookie);
};

#define VIRGL_RENDERER_NO_VIRGL		(1 << 7)
#define VIRGL_RENDERER_ASYNC_FENCE_CB	(1 << 8)
#define VIRGL_RENDERER_DRM		(1 << 10)

enum virgl_log_level_flags {
	VIRGL_LOG_LEVEL_DEBUG,
	VIRGL_LOG_LEVEL_INFO,
	VIRGL_LOG_LEVEL_WARNING,
	VIRGL_LOG_LEVEL_ERROR,
	VIRGL_LOG_LEVEL_SILENT,
};

typedef void (*virgl_free_data_callback_type)(void *user_data);
typedef void (*virgl_log_callback_type)(enum virgl_log_level_flags log_level,
    const char *message, void *user_data);

int	virgl_renderer_init(void *cookie, int flags,
	    struct virgl_renderer_callbacks *cb);
void	virgl_set_log_callback(virgl_log_callback_type cb, void *user_data,
	    virgl_free_data_callback_type free_user_data_cb);
void	virgl_renderer_get_cap_set(uint32_t set, uint32_t *max_ver,
	    uint32_t *max_size);
void	virgl_renderer_fill_caps(uint32_t set, uint32_t version, void *caps);
int	virgl_renderer_context_create_with_flags(uint32_t ctx_id,
	    uint32_t ctx_flags, uint32_t nlen, const char *name);
void	virgl_renderer_context_destroy(uint32_t handle);
int	virgl_renderer_submit_cmd(void *buffer, int ctx_id, int ndw);
void	virgl_renderer_ctx_attach_resource(int ctx_id, int res_handle);
void	virgl_renderer_ctx_detach_resource(int ctx_id, int res_handle);
void	virgl_renderer_resource_unref(uint32_t res_handle);

#define VIRGL_RENDERER_BLOB_MEM_HOST3D		0x0002
#define VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE	0x0001
#define VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE	0x0002

struct virgl_renderer_resource_create_blob_args {
	uint32_t		 res_handle;
	uint32_t		 ctx_id;
	uint32_t		 blob_mem;
	uint32_t		 blob_flags;
	uint64_t		 blob_id;
	uint64_t		 size;
	const struct iovec	*iovecs;
	uint32_t		 num_iovs;
};

int	virgl_renderer_resource_create_blob(
	    const struct virgl_renderer_resource_create_blob_args *args);

#define VIRGL_RENDERER_MAP_CACHE_MASK		0x0f
#define VIRGL_RENDERER_MAP_CACHE_NONE		0x00
#define VIRGL_RENDERER_MAP_CACHE_CACHED		0x01
#define VIRGL_RENDERER_MAP_CACHE_UNCACHED	0x02
#define VIRGL_RENDERER_MAP_CACHE_WC		0x03

int	virgl_renderer_resource_get_map_info(uint32_t res_handle,
	    uint32_t *map_info);

#define VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF	0x0001
#define VIRGL_RENDERER_BLOB_FD_TYPE_OPAQUE	0x0002
#define VIRGL_RENDERER_BLOB_FD_TYPE_SHM		0x0003

int	virgl_renderer_resource_export_blob(uint32_t res_id,
	    uint32_t *fd_type, int *fd);

/* virglrenderer.patch's screen role. */
#define VIRGL_RENDERER_SCREEN_IMPORT	(1u << 31)

typedef int	(*virgl_renderer_import_take)(uint32_t id);

void	virgl_renderer_screen_role(virgl_renderer_import_take take);

#define VIRGL_RENDERER_FENCE_FLAG_MERGEABLE	(1 << 0)

int	virgl_renderer_context_create_fence(uint32_t ctx_id, uint32_t flags,
	    uint32_t ring_idx, uint64_t fence_id);

#endif
