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
 * vgfx_virgl -- the fake virglrenderer and render node; see vgfx_virgl.h.
 */

#include "bin/vmm-gfx/gfx.h"
#include "regress/vgfx_virgl.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <virglrenderer.h>

static struct vfake	own;
struct vfake		*vfake = &own;

static struct virgl_renderer_callbacks	*cbs;
static pthread_mutex_t	storm_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	storm_cv = PTHREAD_COND_INITIALIZER;
static pthread_t	storm_t[VFAKE_STORM];
static int		storm_up;

static struct vfake_call *
rec(uint32_t what, uint32_t a, uint32_t b, uint32_t c, uint64_t d,
    uint64_t e)
{
	struct vfake_call	*k;
	uint32_t		 n;

	n = __atomic_fetch_add(&vfake->ncalls, 1, __ATOMIC_RELAXED);
	k = &vfake->call[n % VFAKE_CALLS];
	k->what = what;
	k->a = a;
	k->b = b;
	k->c = c;
	k->d = d;
	k->e = e;
	k->sum = 0;
	return (k);
}

static uint64_t
ns(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

/* One storm thread: its share of the timelines, every fence, in order. */
static void *
storm_main(void *arg)
{
	uint64_t	t, d, max = 0, calls = 0;
	uint32_t	me = (uint32_t)(uintptr_t)arg, f, i;

	pthread_mutex_lock(&storm_mtx);
	while (!__atomic_load_n(&vfake->storm_go, __ATOMIC_ACQUIRE))
		pthread_cond_wait(&storm_cv, &storm_mtx);
	pthread_mutex_unlock(&storm_mtx);
	for (f = 1; f <= vfake->storm_fences; f++)
		for (i = me; i < vfake->storm_n; i += VFAKE_STORM) {
			t = ns();
			cbs->write_context_fence(NULL, vfake->storm_ctx[i],
			    vfake->storm_ring[i], f);
			d = ns() - t;
			if (d > max)
				max = d;
			calls++;
		}
	pthread_mutex_lock(&storm_mtx);
	if (max > vfake->storm_max_ns)
		vfake->storm_max_ns = max;
	vfake->storm_calls += calls;
	pthread_mutex_unlock(&storm_mtx);
	__atomic_fetch_add(&vfake->storm_done, 1, __ATOMIC_RELEASE);
	return (NULL);
}

/* Its log goes where vmm-gfx says; the fake never logs. */
void
virgl_set_log_callback(virgl_log_callback_type cb, void *user_data,
    virgl_free_data_callback_type free_user_data_cb)
{
	(void)cb;
	(void)user_data;
	(void)free_user_data_cb;
}

int
virgl_renderer_init(void *cookie, int flags,
    struct virgl_renderer_callbacks *cb)
{
	uintptr_t	i;

	(void)cookie;
	rec(VF_INIT, (uint32_t)flags, (uint32_t)cb->version, 0, 0, 0);
	cbs = cb;
	if (vfake->init != 0)
		return (vfake->init);
	/* As virglrenderer's threads are: before vmm-gfx's list. */
	if (vfake->storm && !storm_up) {
		for (i = 0; i < VFAKE_STORM; i++)
			if (pthread_create(&storm_t[i], NULL, storm_main,
			    (void *)i) != 0 || pthread_detach(storm_t[i]) != 0)
				return (-1);
		storm_up = 1;
	}
	return (0);
}

void
virgl_renderer_get_cap_set(uint32_t set, uint32_t *max_ver,
    uint32_t *max_size)
{
	rec(VF_CAPSET, set, 0, 0, 0, 0);
	*max_ver = 0;
	*max_size = vfake->capset_size != 0 ? vfake->capset_size : 160;
}

void
virgl_renderer_fill_caps(uint32_t set, uint32_t version, void *caps)
{
	uint32_t	head[5] = { 1, 1, 6, 0, 3 };	/* an i915 DRM capset */

	rec(VF_FILL, set, version, 0, 0, 0);
	memcpy(caps, head, sizeof(head));
}

int
virgl_renderer_context_create_with_flags(uint32_t ctx_id,
    uint32_t ctx_flags, uint32_t nlen, const char *name)
{
	struct vfake_call	*k;
	int			 rv = vfake->ctx_err;

	k = rec(VF_CTX_CREATE, ctx_id, ctx_flags, nlen, 0, 0);
	memcpy(&k->d, name, nlen < sizeof(k->d) ? nlen : sizeof(k->d));
	vfake->ctx_err = 0;
	return (rv);
}

void
virgl_renderer_context_destroy(uint32_t handle)
{
	rec(VF_CTX_DESTROY, handle, 0, 0, 0, 0);
}

int
virgl_renderer_submit_cmd(void *buffer, int ctx_id, int ndw)
{
	struct vfake_call	*k;
	const uint8_t		*p = buffer;
	uint64_t		 h = 0xcbf29ce484222325ULL;
	size_t			 i;

	k = rec(VF_SUBMIT, (uint32_t)ctx_id, (uint32_t)ndw,
	    (uint32_t)((uintptr_t)buffer & 7), 0, 0);
	for (i = 0; i < (size_t)ndw * 4; i++)
		h = (h ^ p[i]) * 0x100000001b3ULL;
	k->sum = h;
	if (ndw == 1 && memcmp(buffer, "STRM", 4) == 0 && storm_up) {
		pthread_mutex_lock(&storm_mtx);
		__atomic_store_n(&vfake->storm_go, 1, __ATOMIC_RELEASE);
		pthread_cond_broadcast(&storm_cv);
		pthread_mutex_unlock(&storm_mtx);
	}
	return (vfake->submit_err);
}

void
virgl_renderer_ctx_attach_resource(int ctx_id, int res_handle)
{
	rec(VF_ATTACH, (uint32_t)ctx_id, (uint32_t)res_handle, 0, 0, 0);
}

void
virgl_renderer_ctx_detach_resource(int ctx_id, int res_handle)
{
	rec(VF_DETACH, (uint32_t)ctx_id, (uint32_t)res_handle, 0, 0, 0);
}

void
virgl_renderer_resource_unref(uint32_t res_handle)
{
	rec(VF_UNREF, res_handle, 0, 0, 0, 0);
}

int
virgl_renderer_resource_create_blob(
    const struct virgl_renderer_resource_create_blob_args *args)
{
	int	rv = vfake->blob_err;

	rec(VF_BLOB, args->res_handle, args->ctx_id, args->blob_mem |
	    args->blob_flags << 16 | args->num_iovs << 24, args->blob_id,
	    args->size);
	vfake->blob_err = 0;
	return (args->iovecs != NULL ? -EINVAL : rv);
}

int
virgl_renderer_resource_get_map_info(uint32_t res_handle,
    uint32_t *map_info)
{
	rec(VF_MAP_INFO, res_handle, 0, 0, 0, 0);
	if (vfake->map_info == 0)
		return (-EINVAL);
	*map_info = vfake->map_info;
	return (0);
}

int
virgl_renderer_resource_export_blob(uint32_t res_id, uint32_t *fd_type,
    int *fd)
{
	rec(VF_EXPORT, res_id, 0, 0, 0, 0);
	if (vfake->export_fd < 0)
		return (-EINVAL);
	if ((*fd = fcntl(vfake->export_fd, F_DUPFD_CLOEXEC, 3)) == -1)
		return (-errno);
	*fd_type = vfake->fd_type;
	return (0);
}

int
virgl_renderer_context_create_fence(uint32_t ctx_id, uint32_t flags,
    uint32_t ring_idx, uint64_t fence_id)
{
	rec(VF_FENCE, ctx_id, flags, ring_idx, fence_id, 0);
	if (vfake->fence_err != 0)
		return (vfake->fence_err);
	if (!vfake->storm)
		cbs->write_context_fence(NULL, ctx_id, ring_idx, fence_id);
	return (0);
}

int
gfx_node_find(void)
{
	if (vfake->node != 0)
		gfx_log("/dev/dri holds 2 render nodes, not the one");
	return (vfake->node);
}

int
gfx_node_open(void)
{
	return (open("/dev/null", O_RDWR | O_CLOEXEC));
}

int
gfx_node_lmem(int fd)
{
	(void)fd;
	return (vfake->lmem);
}
