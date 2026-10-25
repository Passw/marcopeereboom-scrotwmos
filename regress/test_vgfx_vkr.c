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
 * test_vgfx_vkr -- vkr's bound of VkInstances and VkDevices, vkr_instance.c,
 * vkr_device.c and vkr_physical_device.c as virglrenderer.patch leaves
 * them (doc/design-vmm-gfx.md, "Bounds"), dispatched on a fake driver:
 * its create and destroy calls counted, every other call of vkr's a
 * stub here, vkr_context.c's object table a fake that holds nothing.  The
 * 5th VkInstance in the process refused, the 5th VkDevice of a context
 * and of the process refused, each without reaching the driver; a
 * destroy, a create the driver failed, and a context's teardown give
 * their slots back.  Built again with SWM_GFXVM, the gfx VM's compile
 * (test_vgfx_vkr_gfxvm): no bound across contexts, the 5th VkDevice of
 * a context still refused.
 */

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vkr_common.h"
#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_instance.h"
#include "vkr_physical_device.h"
#include "vkr_queue.h"
#include "vkr_device_memory.h"

#define NCTX	6

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

/* The driver: its creates counted, failed while fail is set. */
static int		ninst, ndev, live_inst, live_dev, fail;
static uintptr_t	next_handle = 0x1000;

static VkResult VKAPI_CALL
fake_EnumerateInstanceVersion(uint32_t *v)
{
	*v = VK_API_VERSION_1_1;
	return (VK_SUCCESS);
}

static VkResult VKAPI_CALL
fake_CreateInstance(const VkInstanceCreateInfo *ci,
    const VkAllocationCallbacks *a, VkInstance *in)
{
	(void)ci;
	(void)a;
	ninst++;
	if (fail)
		return (VK_ERROR_OUT_OF_DEVICE_MEMORY);
	live_inst++;
	*in = (VkInstance)next_handle++;
	return (VK_SUCCESS);
}

static void VKAPI_CALL
fake_DestroyInstance(VkInstance in, const VkAllocationCallbacks *a)
{
	(void)in;
	(void)a;
	live_inst--;
}

static VkResult VKAPI_CALL
fake_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
    const VkAllocationCallbacks *a, VkDevice *dev)
{
	(void)pd;
	(void)ci;
	(void)a;
	ndev++;
	if (fail)
		return (VK_ERROR_OUT_OF_DEVICE_MEMORY);
	live_dev++;
	*dev = (VkDevice)next_handle++;
	return (VK_SUCCESS);
}

static void VKAPI_CALL
fake_DestroyDevice(VkDevice dev, const VkAllocationCallbacks *a)
{
	(void)dev;
	(void)a;
	live_dev--;
}

static VkResult VKAPI_CALL
fake_DeviceWaitIdle(VkDevice dev)
{
	(void)dev;
	return (VK_SUCCESS);
}

static PFN_vkVoidFunction VKAPI_CALL
fake_gipa(VkInstance in, const char *name)
{
	(void)in;
	if (strcmp(name, "vkDestroyInstance") == 0)
		return ((PFN_vkVoidFunction)fake_DestroyInstance);
	return (NULL);
}

static PFN_vkVoidFunction VKAPI_CALL
fake_gdpa(VkDevice dev, const char *name)
{
	(void)dev;
	if (strcmp(name, "vkDestroyDevice") == 0)
		return ((PFN_vkVoidFunction)fake_DestroyDevice);
	if (strcmp(name, "vkDeviceWaitIdle") == 0)
		return ((PFN_vkVoidFunction)fake_DeviceWaitIdle);
	return (NULL);
}

/*
 * vkr_context.c's object table: it holds nothing, so an object's removal
 * frees it alone (vkr_context_remove_object_locked).  The last object
 * added is kept: the test's handle of what vkr made.
 */
static struct hash_entry	 entry;
static void			*last;

struct hash_entry *
_mesa_hash_table_insert(struct hash_table *ht, const void *key, void *data)
{
	(void)ht;
	(void)key;
	last = data;
	return (&entry);
}

struct hash_entry *
_mesa_hash_table_search(struct hash_table *ht, const void *key)
{
	(void)ht;
	(void)key;
	return (NULL);
}

void
_mesa_hash_table_remove(struct hash_table *ht, struct hash_entry *e)
{
	(void)ht;
	(void)e;
}

void
vkr_context_free_object(struct hash_entry *e)
{
	free(e->data);
}

/* vkr_context.c's, as it has them. */
void
vkr_context_add_instance(struct vkr_context *ctx,
    struct vkr_instance *instance, const char *name)
{
	(void)name;
	vkr_context_add_object(ctx, &instance->base);
	ctx->instance = instance;
}

void
vkr_context_remove_instance(struct vkr_context *ctx,
    struct vkr_instance *instance)
{
	ctx->instance = NULL;
	vkr_context_remove_object(ctx, &instance->base);
}

/* The rest of vkr: never reached with no queue, extension or memory. */
uint32_t	vkr_debug_flags;

/* vkr's asserts, kept: a fake that breaks one ends the test. */
void
_debug_assert_fail(const char *expr, const char *file, unsigned line,
    const char *function)
{
	printf("  FAIL: %s:%u: %s: %s\n", file, line, function, expr);
	abort();
}

void
vkr_log(const char *fmt, ...)
{
	(void)fmt;
}

uint32_t
vkr_extension_get_spec_version(const char *name)
{
	(void)name;
	return (1);
}

void
vkr_extension_table_init(struct vn_info_extension_table *table,
    const char *const *exts, uint32_t count)
{
	(void)exts;
	(void)count;
	memset(table, 0, sizeof(*table));
}

struct vkr_queue *
vkr_queue_create(struct vkr_context *ctx, struct vkr_device *dev,
    VkDeviceQueueCreateFlags flags, uint32_t family, uint32_t index,
    VkQueue handle)
{
	(void)ctx;
	(void)dev;
	(void)flags;
	(void)family;
	(void)index;
	(void)handle;
	return (NULL);
}

void
vkr_queue_destroy(struct vkr_context *ctx, struct vkr_queue *queue)
{
	(void)ctx;
	(void)queue;
}

void
vkr_device_memory_release(struct vkr_device_memory *mem)
{
	(void)mem;
}

/* A context as vkr_context_create leaves it, on the worker thread. */
static struct vkr_context *
ctx_new(void)
{
	struct vkr_context	*ctx;

	if ((ctx = calloc(1, sizeof(*ctx))) == NULL)
		abort();
	mtx_init(&ctx->object_mutex, mtx_plain);
	ctx->on_worker_thread = true;
	ctx->get_proc_addr = fake_gipa;
	ctx->proc_table.EnumerateInstanceVersion =
	    fake_EnumerateInstanceVersion;
	ctx->proc_table.CreateInstance = fake_CreateInstance;
	ctx->dispatch.data = ctx;
	vkr_context_init_instance_dispatch(ctx);
	vkr_context_init_device_dispatch(ctx);
	return (ctx);
}

/* vkCreateInstance, as the decoder hands it: its VkResult. */
static VkResult
instance_create(struct vkr_context *ctx)
{
	static uint64_t				 id = 1;
	struct vn_command_vkCreateInstance	 args;
	VkInstanceCreateInfo			 ci;
	VkInstance				 h;
	uint64_t				 my = id++;

	memset(&ci, 0, sizeof(ci));
	ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	memset(&args, 0, sizeof(args));
	args.pCreateInfo = &ci;
	h = (VkInstance)&my;
	args.pInstance = &h;
	ctx->dispatch.dispatch_vkCreateInstance(&ctx->dispatch, &args);
	if (args.ret != VK_SUCCESS)
		return (args.ret);

	/* One physical device, as vkEnumeratePhysicalDevices leaves it. */
	struct vkr_instance		*in = ctx->instance;
	struct vkr_physical_device	*pd;

	if ((pd = calloc(1, sizeof(*pd))) == NULL ||
	    (in->physical_devices = calloc(1, sizeof(pd))) == NULL)
		abort();
	pd->base.type = VK_OBJECT_TYPE_PHYSICAL_DEVICE;
	pd->base.id = 1000 + my;
	pd->base.handle.u64 = next_handle++;
	pd->api_version = VK_API_VERSION_1_1;
	pd->proc_table.CreateDevice = fake_CreateDevice;
	pd->proc_table.GetDeviceProcAddr = fake_gdpa;
	list_inithead(&pd->devices);
	in->physical_devices[0] = pd;
	in->physical_device_count = 1;
	return (VK_SUCCESS);
}

static void
instance_destroy(struct vkr_context *ctx)
{
	struct vn_command_vkDestroyInstance	args;

	memset(&args, 0, sizeof(args));
	args.instance = (VkInstance)ctx->instance;
	ctx->dispatch.dispatch_vkDestroyInstance(&ctx->dispatch, &args);
}

/* vkCreateDevice on the context's physical device; the device in *dev. */
static VkResult
device_create(struct vkr_context *ctx, struct vkr_device **dev)
{
	static uint64_t				 id = 1;
	struct vn_command_vkCreateDevice	 args;
	VkDeviceCreateInfo			 ci;
	VkDevice				 h;
	uint64_t				 my = id++;

	memset(&ci, 0, sizeof(ci));
	ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	memset(&args, 0, sizeof(args));
	args.physicalDevice =
	    (VkPhysicalDevice)ctx->instance->physical_devices[0];
	args.pCreateInfo = &ci;
	h = (VkDevice)&my;
	args.pDevice = &h;
	last = NULL;
	ctx->dispatch.dispatch_vkCreateDevice(&ctx->dispatch, &args);
	if (dev != NULL)
		*dev = args.ret == VK_SUCCESS ? last : NULL;
	return (args.ret);
}

static void
device_destroy(struct vkr_context *ctx, struct vkr_device *dev)
{
	struct vn_command_vkDestroyDevice	args;

	memset(&args, 0, sizeof(args));
	args.device = (VkDevice)dev;
	ctx->dispatch.dispatch_vkDestroyDevice(&ctx->dispatch, &args);
}

/* n creates of devices on ctx; how many were made, the last in *dev. */
static int
devices(struct vkr_context *ctx, int n, struct vkr_device **dev)
{
	int	i, got = 0;

	for (i = 0; i < n; i++)
		got += device_create(ctx, dev) == VK_SUCCESS;
	return (got);
}

#ifdef SWM_GFXVM
/* The gfx VM's: its anv on that VM's own kernel, no bound across contexts. */
int
main(void)
{
	struct vkr_context	*ctx[NCTX];
	struct vkr_device	*dev;
	VkResult		 r;
	int			 i, got, calls;

	printf("vkr's VkInstances and VkDevices, the gfx VM's build:\n");
	for (i = 0; i < NCTX; i++)
		ctx[i] = ctx_new();

	for (i = got = 0; i < NCTX; i++)
		got += instance_create(ctx[i]) == VK_SUCCESS;
	check(got == NCTX && live_inst == NCTX,
	    "6 VkInstances made in 6 contexts: no bound in the process");
	instance_destroy(ctx[NCTX - 1]);
	check(live_inst == NCTX - 1 && instance_create(ctx[NCTX - 1]) ==
	    VK_SUCCESS, "a destroyed VkInstance made again");

	got = devices(ctx[0], 4, &dev);
	calls = ndev;
	r = device_create(ctx[0], NULL);
	check(got == 4 && r == VK_ERROR_INITIALIZATION_FAILED &&
	    ndev == calls,
	    "4 VkDevices made in a context, the 5th refused before the "
	    "driver");
	check(devices(ctx[1], 4, NULL) == 4 && live_dev == 8,
	    "4 more in another context: no bound in the process");
	device_destroy(ctx[0], dev);
	check(device_create(ctx[0], NULL) == VK_SUCCESS &&
	    device_create(ctx[0], NULL) == VK_ERROR_INITIALIZATION_FAILED,
	    "a destroyed VkDevice's slot taken again, once");

	vkr_instance_destroy(ctx[0], ctx[0]->instance, false);
	r = instance_create(ctx[0]);
	check(r == VK_SUCCESS && live_dev == 4 &&
	    devices(ctx[0], 5, NULL) == 4,
	    "a context's teardown gives back its 4 device slots");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
#else
int
main(void)
{
	struct vkr_context	*ctx[NCTX];
	struct vkr_device	*dev;
	VkResult		 r;
	int			 i, got, calls;

	printf("vkr's VkInstances and VkDevices, bounded:\n");
	for (i = 0; i < NCTX; i++)
		ctx[i] = ctx_new();

	/* A context holds one instance (vkr's own rule): five contexts. */
	for (i = got = 0; i < 4; i++)
		got += instance_create(ctx[i]) == VK_SUCCESS;
	calls = ninst;
	r = instance_create(ctx[4]);
	check(got == 4 && r == VK_ERROR_INITIALIZATION_FAILED &&
	    ninst == calls && live_inst == 4,
	    "4 VkInstances made, the 5th in the process refused before the "
	    "driver");
	instance_destroy(ctx[3]);
	check(live_inst == 3 && instance_create(ctx[4]) == VK_SUCCESS,
	    "a destroyed VkInstance's slot taken again");
	instance_destroy(ctx[4]);
	fail = 1;
	r = instance_create(ctx[3]);
	fail = 0;
	check(r == VK_ERROR_OUT_OF_DEVICE_MEMORY &&
	    instance_create(ctx[3]) == VK_SUCCESS &&
	    instance_create(ctx[4]) == VK_ERROR_INITIALIZATION_FAILED,
	    "a VkInstance the driver failed gives its slot back");

	got = devices(ctx[0], 4, NULL);
	calls = ndev;
	r = device_create(ctx[0], NULL);
	check(got == 4 && r == VK_ERROR_INITIALIZATION_FAILED &&
	    ndev == calls && live_dev == 4,
	    "4 VkDevices made in a context, the 5th refused before the "
	    "driver");
	r = device_create(ctx[1], NULL);
	check(r == VK_ERROR_INITIALIZATION_FAILED && ndev == calls,
	    "another context's first refused: 4 in the process");

	instance_destroy(ctx[0]);	/* its devices with it, vkr's way */
	instance_destroy(ctx[1]);
	instance_destroy(ctx[2]);
	instance_create(ctx[0]);
	instance_create(ctx[1]);
	got = devices(ctx[1], 4, &dev);
	check(got == 4 && live_dev == 4,
	    "the refused context's slot was given back: 4 there");
	device_destroy(ctx[1], dev);
	check(live_dev == 3 && device_create(ctx[0], NULL) == VK_SUCCESS &&
	    device_create(ctx[0], NULL) == VK_ERROR_INITIALIZATION_FAILED,
	    "a destroyed VkDevice's slot taken again, once");

	/* vkr_context_destroy: the instance, its devices with it. */
	vkr_instance_destroy(ctx[1], ctx[1]->instance, false);
	check(live_dev == 1 && live_inst == 2 && ctx[1]->instance == NULL,
	    "a context's teardown destroys its instance and its 3 devices");
	got = devices(ctx[0], 4, NULL);
	r = instance_create(ctx[1]);
	check(got == 3 && r == VK_SUCCESS && instance_create(ctx[2]) ==
	    VK_SUCCESS && instance_create(ctx[4]) ==
	    VK_ERROR_INITIALIZATION_FAILED,
	    "and gives back every slot of theirs, in it and in the process");

	vkr_instance_destroy(ctx[0], ctx[0]->instance, false);
	fail = 1;
	r = device_create(ctx[1], NULL);
	fail = 0;
	check(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && live_dev == 0 &&
	    devices(ctx[1], 5, NULL) == 4,
	    "a VkDevice the driver failed gives its slot back");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
#endif
