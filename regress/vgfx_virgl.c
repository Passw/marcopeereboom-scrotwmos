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

#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <virglrenderer.h>
#include <vulkan/vulkan_core.h>

static struct vfake	own;
struct vfake		*vfake = &own;

static struct virgl_renderer_callbacks	*cbs;
static pthread_mutex_t	storm_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	storm_cv = PTHREAD_COND_INITIALIZER;
static pthread_t	storm_t[VFAKE_STORM];
static uint32_t		storm_up;	/* storm threads running */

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
	storm_up++;
	pthread_cond_broadcast(&storm_cv);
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
	/*
	 * As virglrenderer's threads are: before vmm-gfx's list.  Each has
	 * run before init returns: libc's own start of a thread (glibc's
	 * rseq, when the test is built on it) is not the list's to allow,
	 * and under load a thread may first run long after the list is in.
	 */
	if (vfake->storm && !storm_up) {
		for (i = 0; i < VFAKE_STORM; i++)
			if (pthread_create(&storm_t[i], NULL, storm_main,
			    (void *)i) != 0 || pthread_detach(storm_t[i]) != 0)
				return (-1);
		pthread_mutex_lock(&storm_mtx);
		while (storm_up < VFAKE_STORM)
			pthread_cond_wait(&storm_cv, &storm_mtx);
		pthread_mutex_unlock(&storm_mtx);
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

static virgl_renderer_import_take	take;

void
virgl_renderer_screen_role(virgl_renderer_import_take t)
{
	rec(VF_SCREEN, 0, 0, 0, 0, 0);
	take = t;
}

/*
 * A blob of the import half, as virglrenderer.patch's get_blob takes it:
 * refused with no screen role or with a flag, ENOENT when the take
 * gives nothing, refused when its size is not the blob's.
 */
static int
blob_import(const struct virgl_renderer_resource_create_blob_args *args)
{
	int	fd;

	if (take == NULL || args->blob_flags != 0)
		return (-EINVAL);
	if ((fd = take((uint32_t)args->blob_id &
	    ~VIRGL_RENDERER_SCREEN_IMPORT)) < 0)
		return (-ENOENT);
	vfake->takes++;
	vfake->take_size = lseek(fd, 0, SEEK_END);
	(void)close(fd);
	return (vfake->take_size != (int64_t)args->size ? -EINVAL : 0);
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
	if (args->iovecs != NULL)
		return (-EINVAL);
	if (rv == 0 && (args->blob_id & VIRGL_RENDERER_SCREEN_IMPORT))
		return (blob_import(args));
	return (rv);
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

/* vkr, as vmm-gfx calls it on Venus. */
static const struct vkr_renderer_callbacks	*vcbs;

/* vkr's capset: 160 bytes, its wire format first, no guest VRAM. */
size_t
vkr_get_capset(void *capset, uint32_t flags)
{
	uint32_t	head[1] = { 1 };

	(void)flags;
	if (capset != NULL) {
		memset(capset, 0, 160);
		memcpy(capset, head, sizeof(head));
	}
	return (160);
}

bool
vkr_renderer_init(uint32_t flags, const struct vkr_renderer_callbacks *cb)
{
	const char	*v = getenv("anv_external_memory_implicit_sync");

	rec(VKR_INIT, flags, 0, 0, 0, 0);
	(void)snprintf(vfake->vk_isync, sizeof(vfake->vk_isync), "%s",
	    v != NULL ? v : "");
	vcbs = cb;
	return (vfake->init == 0);
}

bool
vkr_renderer_create_context(uint32_t ctx_id, uint32_t ctx_flags,
    uint32_t nlen, const char *name)
{
	int	rv = vfake->ctx_err;

	(void)name;
	rec(VKR_CTX_CREATE, ctx_id, ctx_flags, nlen, 0, 0);
	vfake->ctx_err = 0;
	return (rv == 0);
}

/* vkr's (context, blob) pair at *at; -1 none. */
static int
imp_find(uint32_t ctx, uint32_t res)
{
	int	i;

	for (i = 0; i < VFAKE_IMPORTS; i++)
		if (vfake->imp_ctx[i] == ctx && vfake->imp_res[i] == res)
			return (i);
	return (-1);
}

/* The pair added, keeping fd (-1 none), as vkr keeps a dma-buf's. */
static int
imp_add(uint32_t ctx, uint32_t res, int fd)
{
	int	i;

	if (imp_find(ctx, res) != -1 || (i = imp_find(0, 0)) == -1)
		return (-1);
	vfake->imp_ctx[i] = ctx;
	vfake->imp_res[i] = res;
	vfake->imp_fd[i] = fd + 1;
	return (0);
}

static void
imp_del(int i)
{
	if (vfake->imp_fd[i] > 0)
		(void)close(vfake->imp_fd[i] - 1);
	vfake->imp_ctx[i] = vfake->imp_res[i] = 0;
	vfake->imp_fd[i] = 0;
}

void
vkr_renderer_destroy_context(uint32_t ctx_id)
{
	int	i;

	rec(VKR_CTX_DESTROY, ctx_id, 0, 0, 0, 0);
	for (i = 0; i < VFAKE_IMPORTS; i++)
		if (vfake->imp_ctx[i] == ctx_id)
			imp_del(i);
}

bool
vkr_renderer_submit_cmd(uint32_t ctx_id, void *cmd, uint32_t size)
{
	struct vfake_call	*k;
	const uint8_t		*p = cmd;
	uint64_t		 h = 0xcbf29ce484222325ULL;
	uint32_t		 i;

	k = rec(VKR_SUBMIT, ctx_id, size, (uint32_t)((uintptr_t)cmd & 7), 0,
	    0);
	for (i = 0; i < size; i++)
		h = (h ^ p[i]) * 0x100000001b3ULL;
	k->sum = h;
	return (vfake->submit_err == 0);
}

bool
vkr_renderer_submit_fence(uint32_t ctx_id, uint32_t flags, uint64_t ring_idx,
    uint64_t fence_id)
{
	rec(VKR_FENCE, ctx_id, flags, (uint32_t)ring_idx, fence_id, 0);
	if (vfake->fence_err != 0)
		return (false);
	vcbs->retire_fence(ctx_id, (uint32_t)ring_idx, fence_id);
	return (true);
}

/*
 * As vkr makes a blob of id 0, only MAPPABLE: a memfd, sized.  With
 * vk_dmabuf, one it calls a dma-buf, of which it keeps a copy; with
 * vk_opaque, one of its opaque kind, likewise kept.
 */
bool
vkr_renderer_create_resource(uint32_t ctx_id, uint32_t res_id,
    uint64_t blob_id, uint64_t blob_size, uint32_t blob_flags,
    enum virgl_resource_fd_type *out_fd_type, int *out_res_fd,
    uint32_t *out_map_info, struct virgl_resource_vulkan_info *out_vk)
{
	int	fd, keep = -1, rv = vfake->blob_err;

	(void)out_vk;
	rec(VKR_CREATE, res_id, ctx_id, blob_flags, blob_id, blob_size);
	vfake->blob_err = 0;
	if (rv != 0)
		return (false);
	fd = memfd_create("vkr-shmem", MFD_CLOEXEC | (vfake->vk_unsealable ?
	    0 : MFD_ALLOW_SEALING));
	vfake->vk_unsealable = 0;
	if (fd == -1 || ftruncate(fd, (off_t)blob_size) != 0 ||
	    ((vfake->vk_dmabuf || vfake->vk_opaque) &&
	    (keep = fcntl(fd, F_DUPFD_CLOEXEC, 0)) == -1) ||
	    imp_add(ctx_id, res_id, keep) != 0) {
		if (fd != -1)
			(void)close(fd);
		if (keep != -1)
			(void)close(keep);
		return (false);
	}
	*out_fd_type = vfake->vk_opaque ? VIRGL_RESOURCE_FD_OPAQUE :
	    vfake->vk_dmabuf ? VIRGL_RESOURCE_FD_DMABUF : VIRGL_RESOURCE_FD_SHM;
	*out_res_fd = fd;
	*out_map_info = VIRGL_RENDERER_MAP_CACHE_CACHED;
	return (true);
}

/*
 * As virglrenderer.patch's import: an id the context holds refused.  A
 * memfd is only mapped by vkr, so its descriptor is not kept; a
 * dma-buf's is.
 */
bool
vkr_renderer_import_resource(uint32_t ctx_id, uint32_t res_id,
    enum virgl_resource_fd_type fd_type, int fd, uint64_t size)
{
	rec(VKR_IMPORT, ctx_id, res_id, (uint32_t)fd_type, (uint64_t)fd,
	    size);
	if (fd < 0 || fcntl(fd, F_GETFD) == -1 ||
	    (fd_type != VIRGL_RESOURCE_FD_SHM &&
	    fd_type != VIRGL_RESOURCE_FD_DMABUF))
		return (false);
	if (imp_add(ctx_id, res_id, fd_type == VIRGL_RESOURCE_FD_DMABUF ?
	    fd : -1) != 0)
		return (false);
	return (true);
}

void
vkr_renderer_destroy_resource(uint32_t ctx_id, uint32_t res_id)
{
	int	i;

	rec(VKR_DESTROY, ctx_id, res_id, 0, 0, 0);
	if ((i = imp_find(ctx_id, res_id)) != -1)
		imp_del(i);
}

/* anv, for Venus's probe: an instance and its one device, or none. */
static VkResult VKAPI_CALL
fake_create_instance(const VkInstanceCreateInfo *ci,
    const VkAllocationCallbacks *a, VkInstance *in)
{
	(void)a;
	rec(VF_VK_INSTANCE, ci->pApplicationInfo != NULL ?
	    ci->pApplicationInfo->apiVersion : 0, ci->enabledExtensionCount,
	    0, 0, 0);
	*in = (VkInstance)(uintptr_t)0x1000;
	return (VK_SUCCESS);
}

static VkResult VKAPI_CALL
fake_enumerate(VkInstance in, uint32_t *n, VkPhysicalDevice *pd)
{
	(void)in;
	if (vfake->vk_nodev) {
		*n = 0;
		return (VK_SUCCESS);
	}
	if (pd != NULL && *n >= 1)
		pd[0] = (VkPhysicalDevice)(uintptr_t)0x2000;
	*n = 1;
	return (VK_SUCCESS);
}

/* /dev/null is 1:3; another node, 1:5. */
static void VKAPI_CALL
fake_props2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
	VkPhysicalDeviceDrmPropertiesEXT	*drm = p->pNext;

	(void)pd;
	if (drm != NULL && drm->sType ==
	    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT) {
		drm->hasRender = VK_TRUE;
		drm->renderMajor = 1;
		drm->renderMinor = vfake->vk_other ? 5 : 3;
	}
}

static void VKAPI_CALL
fake_destroy_instance(VkInstance in, const VkAllocationCallbacks *a)
{
	(void)in;
	(void)a;
}

PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance in, const char *name)
{
	(void)in;
	if (strcmp(name, "vkCreateInstance") == 0)
		return ((PFN_vkVoidFunction)fake_create_instance);
	if (strcmp(name, "vkEnumeratePhysicalDevices") == 0)
		return ((PFN_vkVoidFunction)fake_enumerate);
	if (strcmp(name, "vkGetPhysicalDeviceProperties2") == 0)
		return ((PFN_vkVoidFunction)fake_props2);
	if (strcmp(name, "vkDestroyInstance") == 0)
		return ((PFN_vkVoidFunction)fake_destroy_instance);
	return (NULL);
}
