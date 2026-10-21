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
 * gfx_node -- the display GPU's render node, the one device in vmm-gfx's
 * root (doc/design-vmm-gfx.md, "How it starts").  Each guest program's
 * context gets an open of its own, so i915 keeps their buffers, contexts
 * and GPU address spaces apart.  A root with more than one render node is
 * not vmm-gfx's: it is refused, not chosen from.
 *
 * The probe's check: the 3D paths run only where i915's dma-buf mmap is
 * the shmem path, a GPU with no memory of its own (LMEM).  The gfx VM's
 * build (GFXVM; doc/design-gfx-vm.md, decision 47) takes its slot's
 * virtio-gpu node instead, the native-context device of dom0's slot
 * vmm-gfx, whose i915 that one checks.
 */

#include "bin/vmm-gfx/gfx.h"

#include <sys/ioctl.h>

#include <drm/drm.h>
#include <drm/i915_drm.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GFX_DRI		"/dev/dri"
#define GFX_RENDER	"renderD"

static char	node[sizeof(GFX_DRI) + 256];

int
gfx_node_find(void)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if ((d = opendir(GFX_DRI)) == NULL) {
		gfx_log("%s: %s", GFX_DRI, strerror(errno));
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, GFX_RENDER, strlen(GFX_RENDER)) != 0)
			continue;
		if (n++ == 0)
			(void)snprintf(node, sizeof(node), "%s/%s", GFX_DRI,
			    de->d_name);
	}
	(void)closedir(d);
	if (n != 1) {
		gfx_log("%s holds %d render nodes, not the one", GFX_DRI, n);
		node[0] = '\0';
		return (-1);
	}
	return (0);
}

int
gfx_node_open(void)
{
	if (node[0] == '\0') {
		errno = ENOENT;
		return (-1);
	}
	return (open(node, O_RDWR | O_CLOEXEC | O_NOCTTY));
}

/* The node's driver, DRM_IOCTL_VERSION's name: 1 virtio_gpu, 0 another. */
int
gfx_node_virtio(int fd)
{
	struct drm_version	v;
	char			name[16];

	memset(&v, 0, sizeof(v));
	memset(name, 0, sizeof(name));
	v.name = name;
	v.name_len = sizeof(name) - 1;
	if (ioctl(fd, DRM_IOCTL_VERSION, &v) != 0)
		return (-1);
	return (v.name_len == strlen("virtio_gpu") &&
	    strcmp(name, "virtio_gpu") == 0);
}

/* DRM_I915_QUERY_MEMORY_REGIONS: its length, then its regions. */
int
gfx_node_lmem(int fd)
{
	struct drm_i915_query_memory_regions	*mr;
	struct drm_i915_query_item		 item;
	struct drm_i915_query			 q;
	uint32_t				 i;
	int					 lmem = 0;

	memset(&item, 0, sizeof(item));
	item.query_id = DRM_I915_QUERY_MEMORY_REGIONS;
	memset(&q, 0, sizeof(q));
	q.num_items = 1;
	q.items_ptr = (uintptr_t)&item;
	if (ioctl(fd, DRM_IOCTL_I915_QUERY, &q) != 0 ||
	    item.length < (int32_t)sizeof(*mr))
		return (-1);
	if ((mr = calloc(1, (size_t)item.length)) == NULL)
		return (-1);
	item.data_ptr = (uintptr_t)mr;
	if (ioctl(fd, DRM_IOCTL_I915_QUERY, &q) != 0 ||
	    item.length < (int32_t)sizeof(*mr) ||
	    mr->num_regions > ((size_t)item.length - sizeof(*mr)) /
	    sizeof(mr->regions[0])) {
		free(mr);
		return (-1);
	}
	for (i = 0; i < mr->num_regions; i++)
		if (mr->regions[i].region.memory_class ==
		    I915_MEMORY_CLASS_DEVICE)
			lmem = 1;
	free(mr);
	return (lmem);
}
