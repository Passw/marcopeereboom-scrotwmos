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
 * Venus's commands, as Mesa's Venus driver encodes them for vkr
 * (virglrenderer 1.3.0's venus-protocol/vn_protocol_renderer_*.h), for
 * the tests that drive the real vkr: test_vgfx_hw, and vgpu_client, the
 * guest's half of test_vm_gpu.sh.  Each command a type and its flags;
 * each field 4 or 8 bytes, little-endian; a pointer a u64 of 1 (0 for
 * none) before what it points at; an array, and a string, its count as
 * a u64 first; a handle the guest's u64 id of it.
 *
 * The ring: on a blob of size bytes, its head, tail and status words at
 * 0, 4 and 8, its buffer at VN_RING_BUF, an extra region after it.  The
 * blob is zero, so its tail is the head: the ring's thread finds
 * nothing, spins, sleeps, then idles and waits.
 */

#ifndef _REGRESS_VN_CS_H_
#define _REGRESS_VN_CS_H_

#include <stdint.h>
#include <string.h>

#define VN_CREATE_INSTANCE	0	/* vkCreateInstance */
#define VN_DESTROY_INSTANCE	1
#define VN_ENUM_DEVICES		2	/* vkEnumeratePhysicalDevices */
#define VN_MEMORY_PROPERTIES	8	/* vkGetPhysicalDeviceMemoryProperties */
#define VN_ALLOC_MEMORY		21	/* vkAllocateMemory */
#define VN_CREATE_DEVICE	11
#define VN_DESTROY_DEVICE	12
#define VN_CREATE_SHADER_MODULE	59
#define VN_DESTROY_SHADER_MODULE 60
#define VN_CREATE_COMPUTE_PIPELINES 66
#define VN_DESTROY_PIPELINE	67
#define VN_CREATE_PIPELINE_LAYOUT 68
#define VN_DESTROY_PIPELINE_LAYOUT 69
#define VN_ENUM_VERSION		137	/* vkEnumerateInstanceVersion */
#define VN_SET_REPLY_STREAM	178	/* vkSetReplyCommandStreamMESA */
#define VN_SEEK_REPLY_STREAM	179	/* vkSeekReplyCommandStreamMESA */
#define VN_CREATE_RING		188	/* vkCreateRingMESA */
#define VN_DESTROY_RING		189	/* vkDestroyRingMESA */
#define VN_NOTIFY_RING		190	/* vkNotifyRingMESA */
#define VN_REPLY		1	/* VK_COMMAND_GENERATE_REPLY_BIT_EXT */

/* sTypes */
#define VN_APPLICATION_INFO	0
#define VN_INSTANCE_INFO	1
#define VN_QUEUE_INFO		2
#define VN_DEVICE_INFO		3
#define VN_MEMORY_ALLOCATE_INFO	5
#define VN_SHADER_MODULE_INFO	16
#define VN_SHADER_STAGE_INFO	18
#define VN_COMPUTE_PIPELINE_INFO 29
#define VN_PIPELINE_LAYOUT_INFO	30
#define VN_RING_CREATE_INFO	1000384000

#define VN_API_1_1		((1U << 22) | (1U << 12))
#define VN_RING_ID		1
#define VN_RING_IDLE_NS		(20 * 1000 * 1000ULL)
#define VN_RING_BUF		64	/* the ring's buffer, in the blob */
#define VN_RING_BUF_SIZE	4096
#define VN_RING_EXTRA		(VN_RING_BUF + VN_RING_BUF_SIZE)
#define VN_RING_IDLE		1	/* VK_RING_STATUS_IDLE_BIT_MESA */

struct vn_cs {
	uint8_t	b[1024];
	size_t	len;
};

static inline void
vn_u32(struct vn_cs *cs, uint32_t v)
{
	memcpy(cs->b + cs->len, &v, sizeof(v));
	cs->len += sizeof(v);
}

static inline void
vn_u64(struct vn_cs *cs, uint64_t v)
{
	memcpy(cs->b + cs->len, &v, sizeof(v));
	cs->len += sizeof(v);
}

static inline void
vn_cmd(struct vn_cs *cs, uint32_t type, uint32_t flags)
{
	vn_u32(cs, type);
	vn_u32(cs, flags);
}

/* vkSetReplyCommandStreamMESA: the blob res, from 0, size bytes. */
static inline void
vn_set_reply(struct vn_cs *cs, uint32_t res, uint64_t size)
{
	vn_cmd(cs, VN_SET_REPLY_STREAM, 0);
	vn_u64(cs, 1);
	vn_u32(cs, res);
	vn_u64(cs, 0);
	vn_u64(cs, size);
}

/* vkCreateRingMESA on blob res, of size bytes. */
static inline void
vn_create_ring(struct vn_cs *cs, uint32_t res, uint64_t size)
{
	vn_cmd(cs, VN_CREATE_RING, 0);
	vn_u64(cs, VN_RING_ID);
	vn_u64(cs, 1);
	vn_u32(cs, VN_RING_CREATE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u32(cs, res);
	vn_u64(cs, 0);			/* offset */
	vn_u64(cs, size);
	vn_u64(cs, VN_RING_IDLE_NS);
	vn_u64(cs, 0);			/* head */
	vn_u64(cs, 4);			/* tail */
	vn_u64(cs, 8);			/* status */
	vn_u64(cs, VN_RING_BUF);
	vn_u64(cs, VN_RING_BUF_SIZE);
	vn_u64(cs, VN_RING_EXTRA);
	vn_u64(cs, 64);
}

static inline void
vn_destroy_ring(struct vn_cs *cs)
{
	vn_cmd(cs, VN_DESTROY_RING, 0);
	vn_u64(cs, VN_RING_ID);
}

/* vkNotifyRingMESA: the ring's thread, idle, woken to read to seqno. */
static inline void
vn_notify_ring(struct vn_cs *cs, uint32_t seqno)
{
	vn_cmd(cs, VN_NOTIFY_RING, 0);
	vn_u64(cs, VN_RING_ID);
	vn_u32(cs, seqno);
	vn_u32(cs, 0);			/* flags */
}

/* vkSeekReplyCommandStreamMESA: the next reply at position. */
static inline void
vn_seek_reply(struct vn_cs *cs, uint64_t position)
{
	vn_cmd(cs, VN_SEEK_REPLY_STREAM, 0);
	vn_u64(cs, position);
}

/*
 * vkEnumerateInstanceVersion, replied: the command's type, VK_SUCCESS,
 * a pointer of 1 and the version, at the reply stream's offset.
 */
static inline void
vn_enum_version(struct vn_cs *cs)
{
	vn_cmd(cs, VN_ENUM_VERSION, VN_REPLY);
	vn_u64(cs, 1);			/* pApiVersion */
}

/*
 * vkCreateInstance of Vulkan 1.1, no name, layer or extension, its id
 * in; replied.
 */
static inline void
vn_create_instance(struct vn_cs *cs, uint64_t in)
{
	vn_cmd(cs, VN_CREATE_INSTANCE, VN_REPLY);
	vn_u64(cs, 1);			/* pCreateInfo */
	vn_u32(cs, VN_INSTANCE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u64(cs, 1);			/* pApplicationInfo */
	vn_u32(cs, VN_APPLICATION_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u64(cs, 0);			/* no application name */
	vn_u32(cs, 0);
	vn_u64(cs, 0);			/* no engine name */
	vn_u32(cs, 0);
	vn_u32(cs, VN_API_1_1);
	vn_u32(cs, 0);			/* no layer */
	vn_u64(cs, 0);
	vn_u32(cs, 0);			/* no extension */
	vn_u64(cs, 0);
	vn_u64(cs, 0);			/* no pAllocator */
	vn_u64(cs, 1);			/* pInstance */
	vn_u64(cs, in);
}

/* vkEnumeratePhysicalDevices of instance in: one, its id pd; replied. */
static inline void
vn_enum_devices(struct vn_cs *cs, uint64_t in, uint64_t pd)
{
	vn_cmd(cs, VN_ENUM_DEVICES, VN_REPLY);
	vn_u64(cs, in);
	vn_u64(cs, 1);			/* pPhysicalDeviceCount */
	vn_u32(cs, 1);
	vn_u64(cs, 1);			/* pPhysicalDevices, one */
	vn_u64(cs, pd);
}

/*
 * vkCreateDevice on physical device pd: one queue of family 0, no layer,
 * extension or feature, its id dev; replied.
 */
static inline void
vn_create_device(struct vn_cs *cs, uint64_t pd, uint64_t dev)
{
	float		prio = 1.0f;
	uint32_t	p;

	memcpy(&p, &prio, sizeof(p));
	vn_cmd(cs, VN_CREATE_DEVICE, VN_REPLY);
	vn_u64(cs, pd);
	vn_u64(cs, 1);			/* pCreateInfo */
	vn_u32(cs, VN_DEVICE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u32(cs, 1);			/* one queue's info */
	vn_u64(cs, 1);
	vn_u32(cs, VN_QUEUE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u32(cs, 0);			/* family */
	vn_u32(cs, 1);			/* one queue */
	vn_u64(cs, 1);			/* its priority */
	vn_u32(cs, p);
	vn_u32(cs, 0);			/* no layer */
	vn_u64(cs, 0);
	vn_u32(cs, 0);			/* no extension */
	vn_u64(cs, 0);
	vn_u64(cs, 0);			/* no pEnabledFeatures */
	vn_u64(cs, 0);			/* no pAllocator */
	vn_u64(cs, 1);			/* pDevice */
	vn_u64(cs, dev);
}

/*
 * vkGetPhysicalDeviceMemoryProperties of pd, replied: the command's
 * type, a pointer of 1, memoryTypeCount, an array size of 32 and each
 * type's flags and heap, at the reply stream's offset.
 */
#define VN_MEMPROPS_COUNT	12	/* the reply's memoryTypeCount */
#define VN_MEMPROPS_TYPES	24	/* its first type's flags */
static inline void
vn_memory_properties(struct vn_cs *cs, uint64_t pd)
{
	vn_cmd(cs, VN_MEMORY_PROPERTIES, VN_REPLY);
	vn_u64(cs, pd);
	vn_u64(cs, 1);			/* pMemoryProperties */
	vn_u64(cs, 32);			/* VK_MAX_MEMORY_TYPES */
	vn_u64(cs, 16);			/* VK_MAX_MEMORY_HEAPS */
}

/* vkAllocateMemory on device dev: size bytes of type, its id mem. */
static inline void
vn_alloc_memory(struct vn_cs *cs, uint64_t dev, uint64_t size, uint32_t type,
    uint64_t mem)
{
	vn_cmd(cs, VN_ALLOC_MEMORY, 0);
	vn_u64(cs, dev);
	vn_u64(cs, 1);			/* pAllocateInfo */
	vn_u32(cs, VN_MEMORY_ALLOCATE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u64(cs, size);
	vn_u32(cs, type);
	vn_u64(cs, 0);			/* no pAllocator */
	vn_u64(cs, 1);			/* pMemory */
	vn_u64(cs, mem);
}

static inline void
vn_destroy_device(struct vn_cs *cs, uint64_t dev)
{
	vn_cmd(cs, VN_DESTROY_DEVICE, 0);
	vn_u64(cs, dev);
	vn_u64(cs, 0);			/* no pAllocator */
}

/* vkCreateShaderModule on device dev of n words of SPIR-V, its id mod. */
static inline void
vn_create_shader_module(struct vn_cs *cs, uint64_t dev, uint64_t mod,
    const uint32_t *code, size_t n)
{
	size_t	i;

	vn_cmd(cs, VN_CREATE_SHADER_MODULE, 0);
	vn_u64(cs, dev);
	vn_u64(cs, 1);			/* pCreateInfo */
	vn_u32(cs, VN_SHADER_MODULE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u64(cs, n * 4);		/* codeSize, in bytes */
	vn_u64(cs, n);			/* pCode, in words */
	for (i = 0; i < n; i++)
		vn_u32(cs, code[i]);
	vn_u64(cs, 0);			/* no pAllocator */
	vn_u64(cs, 1);			/* pShaderModule */
	vn_u64(cs, mod);
}

/* vkCreatePipelineLayout on device dev, of no set or range, its id pl. */
static inline void
vn_create_pipeline_layout(struct vn_cs *cs, uint64_t dev, uint64_t pl)
{
	vn_cmd(cs, VN_CREATE_PIPELINE_LAYOUT, 0);
	vn_u64(cs, dev);
	vn_u64(cs, 1);			/* pCreateInfo */
	vn_u32(cs, VN_PIPELINE_LAYOUT_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u32(cs, 0);			/* no set layout */
	vn_u64(cs, 0);
	vn_u32(cs, 0);			/* no push constant range */
	vn_u64(cs, 0);
	vn_u64(cs, 0);			/* no pAllocator */
	vn_u64(cs, 1);			/* pPipelineLayout */
	vn_u64(cs, pl);
}

/*
 * vkCreateComputePipelines on device dev, no cache: one, module mod's
 * "main" in layout pl, its id pipe; replied.
 */
static inline void
vn_create_compute_pipeline(struct vn_cs *cs, uint64_t dev, uint64_t pl,
    uint64_t mod, uint64_t pipe)
{
	vn_cmd(cs, VN_CREATE_COMPUTE_PIPELINES, VN_REPLY);
	vn_u64(cs, dev);
	vn_u64(cs, 0);			/* no pipelineCache */
	vn_u32(cs, 1);			/* createInfoCount */
	vn_u64(cs, 1);			/* pCreateInfos, one */
	vn_u32(cs, VN_COMPUTE_PIPELINE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u32(cs, VN_SHADER_STAGE_INFO);
	vn_u64(cs, 0);			/* no pNext */
	vn_u32(cs, 0);			/* flags */
	vn_u32(cs, 0x20);		/* VK_SHADER_STAGE_COMPUTE_BIT */
	vn_u64(cs, mod);
	vn_u64(cs, 5);			/* pName: "main", its NUL, padded */
	vn_u32(cs, 'm' | 'a' << 8 | 'i' << 16 | (uint32_t)'n' << 24);
	vn_u32(cs, 0);
	vn_u64(cs, 0);			/* no pSpecializationInfo */
	vn_u64(cs, pl);
	vn_u64(cs, 0);			/* no basePipelineHandle */
	vn_u32(cs, (uint32_t)-1);	/* basePipelineIndex */
	vn_u64(cs, 0);			/* no pAllocator */
	vn_u64(cs, 1);			/* pPipelines, one */
	vn_u64(cs, pipe);
}

/* A device's object destroyed: a pipeline, its layout, a module. */
static inline void
vn_destroy_object(struct vn_cs *cs, uint32_t type, uint64_t dev, uint64_t obj)
{
	vn_cmd(cs, type, 0);
	vn_u64(cs, dev);
	vn_u64(cs, obj);
	vn_u64(cs, 0);			/* no pAllocator */
}

static inline void
vn_destroy_instance(struct vn_cs *cs, uint64_t in)
{
	vn_cmd(cs, VN_DESTROY_INSTANCE, 0);
	vn_u64(cs, in);
	vn_u64(cs, 0);			/* no pAllocator */
}

#endif
