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
 * scrub_probe_vk -- the probe's VM A program ("The
 * measure"): BAR1's write-combined write rate and MOVNTDQA read rate as
 * a guest with the whole Ada sees them, through NVIDIA's Vulkan, in a
 * heap that is device-local and host-visible (BAR1, in the guest's
 * address space through EPT).  The same stores and loads as swm-scrub's
 * pattern.c: eight words a line in order then a fence; four 16-byte
 * MOVNTDQA a line.  One "name value" line each;
 * the exit is 0 when every word read back was the one written.
 */

#include <smmintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <vulkan/vulkan.h>

#define GIB		(1ULL << 30)
#define ROUNDS		3

static uint64_t
usec(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

static double
gib_s(uint64_t bytes, uint64_t us)
{
	return (us == 0 ? 0.0 : (double)bytes / (double)GIB /
	    ((double)us / 1e6));
}

/* A word of the pattern: its address, mixed, as no zero page reads. */
static uint64_t
word(uint64_t a)
{
	a ^= a >> 33;
	a *= 0xff51afd7ed558ccdULL;
	return (a ^ (a >> 29) ^ 0x5a5a5a5a5a5a5a5aULL);
}

static void
fill(volatile uint64_t *w, uint64_t len)
{
	uint64_t	i, n = len / 8;

	for (i = 0; i < n; i++)
		w[i] = word(i * 8);
	__asm__ volatile("sfence" ::: "memory");
}

__attribute__((target("sse4.1")))
static uint64_t
check(const volatile uint64_t *w, uint64_t len)
{
	uint64_t	i, j, n = len / 8, bad = 0, got[8];
	__m128i		*l;

	for (i = 0; i + 8 <= n; ) {
		l = (__m128i *)(uintptr_t)&w[i];
		_mm_storeu_si128((__m128i *)&got[0], _mm_stream_load_si128(l));
		_mm_storeu_si128((__m128i *)&got[2],
		    _mm_stream_load_si128(l + 1));
		_mm_storeu_si128((__m128i *)&got[4],
		    _mm_stream_load_si128(l + 2));
		_mm_storeu_si128((__m128i *)&got[6],
		    _mm_stream_load_si128(l + 3));
		for (j = 0; j < 8; j++, i++)
			if (got[j] != word(i * 8))
				bad++;
	}
	return (bad);
}

int
main(void)
{
	VkApplicationInfo		 ai = {
	    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
	    .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo		 ici = {
	    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
	    .pApplicationInfo = &ai };
	float				 pri = 1.0f;
	VkDeviceQueueCreateInfo		 qci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
	    .queueCount = 1, .pQueuePriorities = &pri };
	VkDeviceCreateInfo		 dci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
	    .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
	VkMemoryAllocateInfo		 mai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	const VkMemoryPropertyFlags	 want =
	    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
	    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
	VkPhysicalDeviceMemoryProperties mp;
	VkPhysicalDeviceProperties	 pp;
	VkPhysicalDevice		 pd[8];
	VkInstance			 inst;
	VkDevice			 dev;
	VkDeviceMemory			 mem;
	void				*map;
	uint64_t			 len, t0, tw, tr, bad = 0;
	uint32_t			 n = 8, i, t = UINT32_MAX;
	int				 r, d = -1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS)
		return (printf("verdict no Vulkan instance\n"), 2);
	if (vkEnumeratePhysicalDevices(inst, &n, pd) < 0)
		return (printf("verdict no device list\n"), 2);
	for (i = 0; i < n && d < 0; i++) {
		vkGetPhysicalDeviceProperties(pd[i], &pp);
		if (pp.vendorID == 0x10de)
			d = (int)i;
	}
	if (d < 0)
		return (printf("verdict no NVIDIA device\n"), 2);
	printf("device %s\ndriver 0x%08x\n", pp.deviceName,
	    pp.driverVersion);
	vkGetPhysicalDeviceMemoryProperties(pd[d], &mp);
	for (i = 0; i < mp.memoryTypeCount && t == UINT32_MAX; i++)
		if ((mp.memoryTypes[i].propertyFlags & want) == want)
			t = i;
	if (t == UINT32_MAX)
		return (printf("verdict no device-local host-visible type\n"),
		    1);
	printf("type %u flags 0x%x heap %u heap_bytes %llu\n", t,
	    mp.memoryTypes[t].propertyFlags, mp.memoryTypes[t].heapIndex,
	    (unsigned long long)mp.memoryHeaps[
	    mp.memoryTypes[t].heapIndex].size);
	if (vkCreateDevice(pd[d], &dci, NULL, &dev) != VK_SUCCESS)
		return (printf("verdict no device\n"), 2);
	mai.memoryTypeIndex = t;
	for (len = GIB; len >= 64ULL << 20; len /= 2) {
		mai.allocationSize = len;
		if (vkAllocateMemory(dev, &mai, NULL, &mem) == VK_SUCCESS)
			break;
	}
	if (len < 64ULL << 20)
		return (printf("verdict no allocation of 64 MiB\n"), 1);
	if (vkMapMemory(dev, mem, 0, len, 0, &map) != VK_SUCCESS)
		return (printf("verdict no map\n"), 1);
	printf("bytes %llu\n", (unsigned long long)len);
	for (r = 0; r < ROUNDS; r++) {
		t0 = usec();
		fill(map, len);
		tw = usec() - t0;
		t0 = usec();
		bad += check(map, len);
		tr = usec() - t0;
		printf("round %d write_gib_s %.3f read_gib_s %.3f\n", r,
		    gib_s(len, tw), gib_s(len, tr));
	}
	printf("mismatched %llu\n", (unsigned long long)bad);
	vkUnmapMemory(dev, mem);
	vkFreeMemory(dev, mem, NULL);
	vkDestroyDevice(dev, NULL);
	vkDestroyInstance(inst, NULL);
	printf("verdict %s\n", bad == 0 ? "ok" : "words differ");
	return (bad == 0 ? 0 : 1);
}
