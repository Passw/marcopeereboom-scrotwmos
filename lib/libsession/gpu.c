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

/* The PCI functions and the GPUs among them: see gpu.h. */

#define _GNU_SOURCE

#include "lib/libsession/gpu.h"
#include "lib/libsession/sysfs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>

#define PCI_CLASS_DISPLAY	0x03		/* base classes */
#define PCI_CLASS_ACCEL		0x12
#define PCI_SUBCLASS_HDA	0x0403		/* base and subclass */
#define PCI_CLASS_XHCI		0x0c0330	/* the whole class */
#define PCI_CLASS_UCSI		0x0c8000
#define PCI_CLASS_MASK		0xffffff	/* class, subclass, prog-if */
#define GPU_SCAN_CAP0		64

int
gpu_is_gpu(const struct gpu_fn *f)
{
	return ((f->cls >> 16) == PCI_CLASS_DISPLAY ||
	    (f->cls >> 16) == PCI_CLASS_ACCEL);
}

int
gpu_is_card_fn(const struct gpu_fn *gpu, const struct gpu_fn *f)
{
	return (f->vendor == gpu->vendor &&
	    ((f->cls >> 8) == PCI_SUBCLASS_HDA || f->cls == PCI_CLASS_XHCI ||
	    f->cls == PCI_CLASS_UCSI));
}

int
gpu_same_slot(const char *a, const char *b)
{
	const char	*dot = strrchr(a, '.');

	return (dot != NULL && strncmp(a, b, dot - a + 1) == 0);
}

void
gpu_driver(const char *sysroot, const char *addr, char *drv, size_t len)
{
	char		 p[PATH_MAX], link[PATH_MAX];
	const char	*slash;
	ssize_t		 r;

	drv[0] = '\0';
	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/driver", sysroot,
	    addr) >= (int)sizeof(p) ||
	    (r = readlink(p, link, sizeof(link) - 1)) <= 0)
		return;
	link[r] = '\0';
	if ((slash = strrchr(link, '/')) != NULL)
		(void)strlcpy(drv, slash + 1, len);
}

/* dir's IOMMU group: the number its iommu_group link names; -1 none. */
static int
gpu_group(const char *dir)
{
	char		 p[PATH_MAX], link[PATH_MAX], *end;
	const char	*slash;
	ssize_t		 r;
	long		 g;

	if (snprintf(p, sizeof(p), "%s/iommu_group", dir) >= (int)sizeof(p) ||
	    (r = readlink(p, link, sizeof(link) - 1)) <= 0)
		return (-1);
	link[r] = '\0';
	slash = strrchr(link, '/');
	slash = slash != NULL ? slash + 1 : link;
	if (*slash < '0' || *slash > '9')
		return (-1);
	errno = 0;
	g = strtol(slash, &end, 10);
	return (errno == 0 && *end == '\0' && g <= INT_MAX ? (int)g : -1);
}

/*
 * One function's class, vendor, device, group, boot_vga and driver into
 * f; cls_ok 0 when its class cannot be read.
 */
static void
gpu_read_fn(const char *sysroot, const char *addr, struct gpu_fn *f)
{
	char	dir[PATH_MAX], v[32];

	memset(f, 0, sizeof(*f));
	(void)strlcpy(f->addr, addr, sizeof(f->addr));
	f->group = -1;
	f->parent = GPU_PARENT_UNKNOWN;
	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    addr) >= (int)sizeof(dir))
		return;
	if (sys_line(dir, "class", v, sizeof(v)) == 0 && v[0] != '\0') {
		f->cls = strtoul(v, NULL, 16) & PCI_CLASS_MASK;
		f->cls_ok = 1;
	}
	if (sys_line(dir, "vendor", v, sizeof(v)) == 0)
		f->vendor = strtoul(v, NULL, 16);
	if (sys_line(dir, "device", v, sizeof(v)) == 0)
		f->device = strtoul(v, NULL, 16);
	f->group = gpu_group(dir);
	f->boot = sys_line(dir, "boot_vga", v, sizeof(v)) == 0 &&
	    v[0] == '1';
	gpu_driver(sysroot, addr, f->drv, sizeof(f->drv));
}

/*
 * fn[i]'s upstream bridge: the directory its device directory sits in.
 * A host bridge's pciDDDD:BB is the root bus, whatever its number (a VMD
 * root bus is not 00); a function of the scan, its index; else unknown.
 */
static int
gpu_parent(const char *sysroot, const struct gpu_fn *fn, size_t n, size_t i)
{
	char		 p[PATH_MAX], real[PATH_MAX], *slash;
	const char	*up;
	size_t		 j;

	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s", sysroot,
	    fn[i].addr) >= (int)sizeof(p) || realpath(p, real) == NULL ||
	    (slash = strrchr(real, '/')) == NULL || slash == real)
		return (GPU_PARENT_UNKNOWN);
	*slash = '\0';
	up = (slash = strrchr(real, '/')) != NULL ? slash + 1 : real;
	if (strncmp(up, "pci", 3) == 0 && isxdigit((unsigned char)up[3]) &&
	    strchr(up, ':') != NULL)
		return (GPU_PARENT_ROOT);
	for (j = 0; j < n; j++)
		if (j != i && strcmp(fn[j].addr, up) == 0)
			return ((int)j);
	return (GPU_PARENT_UNKNOWN);
}

struct gpu_fn *
gpu_scan(const char *sysroot, size_t *n)
{
	struct gpu_fn	*fn = NULL, *more;
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX];
	size_t		 cap = 0, i;

	*n = 0;
	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices", sysroot) >=
	    (int)sizeof(dir) || (d = opendir(dir)) == NULL)
		return (NULL);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' ||
		    strlen(de->d_name) >= sizeof(fn->addr))
			continue;
		if (*n == cap) {
			cap = cap != 0 ? cap * 2 : GPU_SCAN_CAP0;
			if ((more = reallocarray(fn, cap, sizeof(*fn))) ==
			    NULL) {
				free(fn);
				(void)closedir(d);
				return (NULL);
			}
			fn = more;
		}
		gpu_read_fn(sysroot, de->d_name, &fn[(*n)++]);
	}
	(void)closedir(d);
	if (fn == NULL)
		return (calloc(1, sizeof(*fn)));
	for (i = 0; i < *n; i++)
		fn[i].parent = gpu_parent(sysroot, fn, *n, i);
	return (fn);
}

/* Whether one of addr's BARs holds address a. */
static int
gpu_bar_holds(const char *sysroot, const char *addr, unsigned long long a)
{
	char			 p[PATH_MAX], line[128];
	unsigned long long	 lo, hi, fl;
	FILE			*f;
	int			 hit = 0;

	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/resource",
	    sysroot, addr) >= (int)sizeof(p) || (f = fopen(p, "re")) == NULL)
		return (0);
	while (!hit && fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%llx %llx %llx", &lo, &hi, &fl) == 3 &&
		    hi > lo && a >= lo && a <= hi)
			hit = 1;
	(void)fclose(f);
	return (hit);
}

/* The firmware framebuffer's start (iomem's BOOTFB), 0 for none. */
static unsigned long long
gpu_bootfb(const char *iomem)
{
	char			 line[256];
	unsigned long long	 start = 0;
	FILE			*f;

	if ((f = fopen(iomem, "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strstr(line, " : BOOTFB") != NULL &&
		    sscanf(line, " %llx-", &start) == 1)
			break;
	(void)fclose(f);
	return (start);
}

int
gpu_display(const char *sysroot, const char *iomem, struct gpu_fn *fn,
    size_t n)
{
	unsigned long long	fb = gpu_bootfb(iomem);
	size_t			i, disp = n;

	for (i = 0; fb != 0 && i < n && disp == n; i++)
		if (gpu_is_gpu(&fn[i]) && gpu_bar_holds(sysroot, fn[i].addr,
		    fb))
			disp = i;
	for (i = 0; i < n && disp == n; i++)
		if (gpu_is_gpu(&fn[i]) && fn[i].boot)
			disp = i;
	for (i = 0; i < n; i++)
		fn[i].boot = disp != n &&
		    gpu_same_slot(fn[disp].addr, fn[i].addr);
	return (disp != n ? 0 : -1);
}

int
gpu_is_held(const char *sysroot, const struct gpu_fn *f)
{
	char	dir[PATH_MAX], ov[32];

	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    f->addr) >= (int)sizeof(dir))
		return (0);
	return (sys_line(dir, "driver_override", ov, sizeof(ov)) == 0 &&
	    strcmp(ov, "pci-stub") == 0 && (f->drv[0] == '\0' ||
	    strcmp(f->drv, "pci-stub") == 0));
}
