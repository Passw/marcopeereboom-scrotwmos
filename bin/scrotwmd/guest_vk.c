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
 * guest_vk -- zink's Vulkan in the static agent alone
 * (doc/design-vm-guest-gpu.md).  A static binary has no Vulkan loader to
 * open, so zink takes vkGetInstanceProcAddr from this hook, which its
 * code declares weak (bin/swm-wl/mesa.patch), and vkGetDeviceProcAddr
 * through it once it has an instance.  It is the Venus driver's own
 * entry point: the one Vulkan driver the agent links, found as vmm-gfx
 * finds anv's (bin/vmm-gfx/vmm-gfx.c).  zink, on a VM whose device
 * offers Venus, is the one caller.
 */

#include <vulkan/vulkan_core.h>
#include <vulkan/vk_icd.h>

PFN_vkVoidFunction	swm_vk_proc(VkInstance, const char *);

PFN_vkVoidFunction
swm_vk_proc(VkInstance instance, const char *name)
{
	return (vk_icdGetInstanceProcAddr(instance, name));
}
