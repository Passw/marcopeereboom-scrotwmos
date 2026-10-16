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
 * vmm-gfx -- one VM's GPU commands on the display GPU
 * (doc/design-vmm-gfx.md).  For now the link alone: bin/vmm-gfx/Makefile
 * names every call it will make (GFX_API), so the static link takes
 * each library's code and the build's checks (the top Makefile's
 * GFX_CHECKS) read what it holds.  It serves nothing and exits.
 *
 * anv is found without a Vulkan loader: vkr asks for
 * vkGetInstanceProcAddr by name (its src/venus/vkr_library.h, built
 * without vulkan-dload), and that is anv's own vk_icdGetInstanceProcAddr.
 */

/* PFN_vkVoidFunction, as vulkan_core.h has it; VkInstance is a pointer. */
typedef void	(*vmm_gfx_vkfn)(void);

vmm_gfx_vkfn	vk_icdGetInstanceProcAddr(void *, const char *);
vmm_gfx_vkfn	vkGetInstanceProcAddr(void *, const char *);

vmm_gfx_vkfn
vkGetInstanceProcAddr(void *instance, const char *name)
{
	return (vk_icdGetInstanceProcAddr(instance, name));
}

int
main(void)
{
	return (0);
}
