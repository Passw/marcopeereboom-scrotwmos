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
 * gpu -- the PCI functions and the GPUs among them, as sysfs shows them
 * under a sysroot (/sys, or a test's fake tree): the scan, the display
 * GPU, and a hold read back (doc/gpu.md).  Plain attributes only, which
 * any user can read, so any caller, unprivileged too, can use it.  Reads
 * only; the writes (hold, release) are privsep.c's.
 */

#ifndef _GPU_H_
#define _GPU_H_

#include <limits.h>
#include <stddef.h>

/* gpu_fn's parent when it is not an index. */
#define GPU_PARENT_ROOT		-1	/* on a host bridge's root bus */
#define GPU_PARENT_UNKNOWN	-2	/* no bridge found in the scan */

/* A PCI function. */
struct gpu_fn {
	char		addr[16];	/* dddd:bb:dd.f */
	unsigned int	vendor;
	unsigned int	device;
	unsigned int	cls;		/* 24 bits */
	int		cls_ok;		/* 0: the class could not be read */
	int		group;		/* its IOMMU group, -1 for none */
	int		parent;		/* its bridge's index, GPU_PARENT_* */
	int		boot;		/* in the display GPU's slot */
	int		held;
	char		drv[NAME_MAX + 1];	/* "" for none */
};

/* A display or accelerator function (cls 0, none, when not read). */
int	gpu_is_gpu(const struct gpu_fn *f);
/* A function of gpu's card: its vendor's audio, USB-C or UCSI. */
int	gpu_is_card_fn(const struct gpu_fn *gpu, const struct gpu_fn *f);
/* Same domain, bus and device: "dddd:bb:dd." */
int	gpu_same_slot(const char *a, const char *b);
/* The driver bound to addr into drv, "" for none. */
void	gpu_driver(const char *sysroot, const char *addr, char *drv,
	    size_t len);
/*
 * Every PCI function under sysroot, *n of them, each with its parent;
 * NULL when unreadable.  A function whose class cannot be read is kept,
 * cls_ok 0.  The caller frees it.
 */
struct gpu_fn	*gpu_scan(const char *sysroot, size_t *n);
/*
 * The display GPU: the function whose BAR holds the firmware framebuffer
 * (iomem's BOOTFB, iomem being /proc/iomem), else the boot VGA device;
 * every function in its slot marked boot.  0 when found, -1 when none.
 */
int	gpu_display(const char *sysroot, const char *iomem, struct gpu_fn *fn,
	    size_t n);
/*
 * f's hold read back: its driver_override is pci-stub and no driver but
 * pci-stub has it.  1 or 0.
 */
int	gpu_is_held(const char *sysroot, const struct gpu_fn *f);

#endif /* _GPU_H_ */
