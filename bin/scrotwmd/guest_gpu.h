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

#ifndef _GUEST_GPU_H_
#define _GUEST_GPU_H_

/*
 * A VM's GPU device as its compositor and its PID 1 see it
 * (doc/design-vm-guest-gpu.md): the path the device offers, told by its
 * one capset, and the render node given to the session's user.  No
 * wlroots and no EGL here, so a test can play the guest's DRM.
 */

#include <stddef.h>
#include <stdint.h>

/* What the device of a render node offers. */
#define GGPU_GPU	0	/* not virtio_gpu: a real GPU, as before */
#define GGPU_NO3D	1	/* virtio_gpu with no one 3D capset */
#define GGPU_NCTX	2	/* the DRM capset alone: native context */
#define GGPU_VENUS	3	/* the VENUS capset alone */

/* The longest line ggpu_path or ggpu_nodes says, with its NUL. */
#define GGPU_LINE	128

/* A render node's and a primary node's names in /dev/dri, and their minors. */
#define GGPU_RENDER		"renderD"
#define GGPU_RENDER_MIN		128	/* drivers/gpu/drm/drm_drv.c */
#define GGPU_RENDER_MAX		192
#define GGPU_CARD		"card"
#define GGPU_CARD_MAX		64	/* a primary node's minors: 0 to 63 */

/*
 * The driver Mesa's loader takes in place of the kernel's name: "zink"
 * on Venus, else NULL, Mesa's own choice.  Mesa reads it through a weak
 * reference; scrotwmd alone defines it.
 */
extern const char	*swm_loader_driver;

/*
 * The path of the device of drm, a render node file, and the driver
 * Mesa's loader is to take on it (swm_loader_driver).  The capsets are
 * asked only of virtio_gpu: the same ioctl number is another driver's
 * on i915, xe or amdgpu.  The VMM offers one capset, so any answer but
 * exactly DRM or exactly VENUS is no 3D.  line gets what to log, empty
 * on a real GPU.
 */
int	ggpu_path(int drm, char *line, size_t len);

/*
 * The first render node in dri, a directory file, opened read-write by
 * no link; -1 when there is none.
 */
int	ggpu_render(int dri);

/*
 * PID 1's: each renderD* in dri, a directory file, that is a character
 * device of DRM's major and a render minor, made uid's and gid's, mode
 * 0600, through a descriptor of the node itself, never its path;
 * anything else of that name left alone, and said.  A node given is
 * then looked for in sys, the directory file of sysfs's class/drm or
 * -1, as the GPU stack finds it there, and said.  The nodes given.
 */
int	ggpu_nodes(int dri, int sys, uint32_t uid, uint32_t gid);

/*
 * The root disk's read-ahead window, block/<disk>/queue/read_ahead_kb
 * under sys, set to kb: a GPU's user libraries are faulted in page by
 * page off the disk, and the kernel reads this much around each miss;
 * the default 128 KiB is a stick at a third of its rate (261 MB of
 * NVIDIA's at 25 MB/s, measured).  0, or -1 said.
 */
int	ggpu_readahead(int sys, const char *disk, unsigned int kb);

/*
 * The same for each card* in dri, a primary node (a minor under
 * GGPU_CARD_MAX), under NVIDIA's stack alone (guest_nv.h): its EGL on a
 * Wayland display opens the GPU's primary node to match the device the
 * compositor names (egl-wayland).  The nodes given.
 */
int	ggpu_cards(int dri, int sys, uint32_t uid, uint32_t gid);

/*
 * Whether card0, open as card, takes PID 1's frames (fb_open;
 * doc/design-vfio-copyout.md, rule 5): only a virtio_gpu card with a
 * scanout (gkms_probe).  A real GPU's card, a VM's with a whole GPU, is
 * never a frame device, connector or not: its frames would go to its
 * own dumb buffers and not to dom0.  1 keep it; 0 close it and map the
 * window, the line why in line (at most GGPU_LINE).
 */
int	ggpu_fb_card(int card, char *line, size_t len);

#endif /* _GUEST_GPU_H_ */
