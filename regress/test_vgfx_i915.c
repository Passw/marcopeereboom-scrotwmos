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
 * test_vgfx_i915 -- virglrenderer's i915 backend, i915_ccmd.c as
 * virglrenderer.patch leaves it (the host source fuzz_vkr_cs builds
 * from), on a fake: drmIoctl records what would reach i915, and the drm
 * context's calls are stubs (doc/design-gpu-blame.md).  A guest's
 * execbuffer whose buffers carry EXEC_OBJECT_CAPTURE reaches the kernel
 * without it, each other flag of the buffer kept; one buffer without it
 * unchanged; and the guest's request in its shared page not written.
 */

#include "config.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drm_context.h"
#include "drm_renderer.h"
#include "drm_fence.h"
#include "drm_util.h"
#include "i915_ccmd.h"
#include "i915_object.h"
#include "i915_proto.h"
#include "i915_renderer.h"

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

/* What the last execbuffer would have given i915. */
static struct drm_i915_gem_exec_object2	seen[4];
static unsigned int			nseen, nexec;

int
drmIoctl(int fd, unsigned long cmd, void *arg)
{
	struct drm_i915_gem_execbuffer2	*eb = arg;

	(void)fd;
	if (cmd != DRM_IOCTL_I915_GEM_EXECBUFFER2_WR) {
		errno = ENOTTY;
		return (-1);
	}
	nexec++;
	nseen = eb->buffer_count < 4 ? eb->buffer_count : 4;
	memcpy(seen, (void *)(uintptr_t)eb->buffers_ptr,
	    nseen * sizeof(seen[0]));
	eb->rsvd2 = (uint64_t)-1 << 32;	/* no out fence */
	return (0);
}

/* The drm context's side: res_id n is the GEM handle n + 100. */
static struct drm_object	objs[4];
static uint8_t			rspbuf[256];

struct drm_object *
drm_context_get_object_from_res_id(struct drm_context *dctx, uint32_t id)
{
	(void)dctx;
	if (id == 0 || id > 4)
		return (NULL);
	objs[id - 1].handle = id + 100;
	return (&objs[id - 1]);
}

void *
drm_context_rsp(struct drm_context *dctx, const struct vdrm_ccmd_req *hdr,
    size_t len)
{
	(void)dctx;
	(void)hdr;
	if (len > sizeof(rspbuf))
		return (NULL);
	memset(rspbuf, 0, sizeof(rspbuf));
	return (rspbuf);
}

int
virgl_context_take_in_fence_fd(struct virgl_context *ctx)
{
	(void)ctx;
	return (-1);
}

void
drm_timeline_init(struct drm_timeline *t, struct virgl_context *vctx,
    const char *name, int ring_idx, virgl_context_fence_retire retire)
{
	(void)t;
	(void)vctx;
	(void)name;
	(void)ring_idx;
	(void)retire;
}

void
drm_timeline_set_last_fence_fd(struct drm_timeline *t, int fd)
{
	(void)t;
	(void)fd;
}

void
drm_context_fence_retire(struct virgl_context *vctx, uint32_t ring_idx,
    uint64_t fence_id)
{
	(void)vctx;
	(void)ring_idx;
	(void)fence_id;
}

void
_drm_log(enum virgl_log_level_flags level, const char *fmt, ...)
{
	(void)level;
	(void)fmt;
}

/* No execbuffer reaches these: each is a call the test did not make. */
bool
drm_context_blob_id_valid(struct drm_context *dctx, uint32_t blob_id)
{
	(void)dctx;
	(void)blob_id;
	abort();
}

void
drm_context_object_set_blob_id(struct drm_context *dctx,
    struct drm_object *obj, uint32_t blob_id)
{
	(void)dctx;
	(void)obj;
	(void)blob_id;
	abort();
}

struct i915_object *
i915_object_create(uint32_t handle, uint64_t size)
{
	(void)handle;
	(void)size;
	abort();
}

struct virgl_resource *
virgl_resource_lookup(uint32_t res_id)
{
	(void)res_id;
	abort();
}

int (*drm_renderer_screen_take(void))(uint32_t id)
{
	abort();
}

/* One execbuffer of n buffers with flags f, as the guest sends it. */
static int
execbuf(struct i915_context *ictx, unsigned int n, const uint64_t *f,
    struct drm_i915_gem_exec_object2 *sent)
{
	struct i915_ccmd_gem_execbuffer2_req	*req;
	struct drm_i915_gem_exec_object2	*b;
	size_t					 len;
	unsigned int				 i;
	int					 rc;

	len = sizeof(*req) + n * sizeof(*b);
	if ((req = calloc(1, len)) == NULL)
		abort();
	req->hdr.cmd = I915_CCMD_GEM_EXECBUFFER2;
	req->hdr.len = len;
	req->buffer_count = n;
	b = (void *)req->payload;
	for (i = 0; i < n; i++) {
		b[i].handle = i + 1;
		b[i].flags = f[i];
	}
	nseen = 0;
	rc = i915_ccmd_dispatch[I915_CCMD_GEM_EXECBUFFER2].handler(
	    &ictx->base, &req->hdr);
	memcpy(sent, b, n * sizeof(*b));
	free(req);
	return (rc);
}

int
main(void)
{
	struct i915_context			ictx;
	struct drm_i915_gem_exec_object2	sent[3];
	const uint64_t				f[3] = {
		EXEC_OBJECT_CAPTURE | EXEC_OBJECT_WRITE,
		EXEC_OBJECT_CAPTURE | EXEC_OBJECT_ASYNC |
		    EXEC_OBJECT_SUPPORTS_48B_ADDRESS,
		EXEC_OBJECT_WRITE
	};
	int					rc;

	printf("virglrenderer's i915 backend on a fake drmIoctl:\n");
	memset(&ictx, 0, sizeof(ictx));
	ictx.base.fd = -1;
	rc = execbuf(&ictx, 3, f, sent);
	check(rc == 0 && nexec == 1 && nseen == 3 &&
	    ((struct i915_ccmd_gem_execbuffer2_rsp *)rspbuf)->ret == 0,
	    "an execbuffer of three buffers reaches i915 once");
	check(nseen == 3 && seen[0].flags == EXEC_OBJECT_WRITE &&
	    seen[1].flags == (EXEC_OBJECT_ASYNC |
	    EXEC_OBJECT_SUPPORTS_48B_ADDRESS),
	    "EXEC_OBJECT_CAPTURE cleared, each other flag kept");
	check(nseen == 3 && seen[2].flags == EXEC_OBJECT_WRITE,
	    "a buffer without it reaches i915 unchanged");
	check(nseen == 3 && seen[0].handle == 101 && seen[2].handle == 103,
	    "each res_id translated to its GEM handle");
	check(sent[0].flags == f[0] && sent[1].flags == f[1] &&
	    sent[0].handle == 1,
	    "the guest's request not written: the backend's own copy");
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
