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

	if (iomem == NULL || (f = fopen(iomem, "re")) == NULL)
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
	return (disp != n ? (int)disp : -1);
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

/*
 * The kernel's lists (include/drm/intel/pciids.h), held to it by
 * check-gpu-ids.
 */
static const uint16_t	ids_tgl[] = {	/* INTEL_TGL_IDS */
	0x9a60, 0x9a68, 0x9a70, 0x9a40, 0x9a49, 0x9a59, 0x9a78, 0x9ac0,
	0x9ac9, 0x9ad9, 0x9af8
};
static const uint16_t	ids_rkl[] = {	/* INTEL_RKL_IDS */
	0x4c80, 0x4c8a, 0x4c8b, 0x4c8c, 0x4c90, 0x4c9a
};
static const uint16_t	ids_mtl[] = {	/* INTEL_MTL_IDS */
	0x7d40, 0x7d45, 0x7d55, 0x7d60, 0x7dd5
};
/* INTEL_LNL_IDS (the first IDS_LNL), then INTEL_BMG_IDS. */
#define IDS_LNL		3
static const uint16_t	ids_xe2[] = {
	0x6420, 0x64a0, 0x64b0,
	0xe202, 0xe209, 0xe20b, 0xe20c, 0xe20d, 0xe210, 0xe211, 0xe212,
	0xe216, 0xe220, 0xe221, 0xe222, 0xe223
};
/* The measured card, read back from its sysfs: the RTX 2000 Ada. */
static const uint16_t	ids_ada[] = { 0x28b8 };

#define NITEMS(a)	(sizeof(a) / sizeof((a)[0]))
#define IDS(a)		(a), NITEMS(a), 0, 0
#define RANGE(lo, hi)	NULL, 0, (lo), (hi)
#define ANYID		RANGE(0, 0xffff)

const struct gpu_idlist	gpu_idlists[] = {
	{ "INTEL_TGL_IDS", ids_tgl, NITEMS(ids_tgl) },
	{ "INTEL_RKL_IDS", ids_rkl, NITEMS(ids_rkl) },
	{ "INTEL_MTL_IDS", ids_mtl, NITEMS(ids_mtl) },
	{ "INTEL_LNL_IDS", ids_xe2, IDS_LNL },
	{ "INTEL_BMG_IDS", ids_xe2 + IDS_LNL, NITEMS(ids_xe2) - IDS_LNL },
};
const size_t	gpu_nidlists = sizeof(gpu_idlists) / sizeof(gpu_idlists[0]);

const char *const	gpu_drv_held[] = { "", NULL };
static const char *const	drv_i915[] = { "i915", NULL };
static const char *const	drv_xe[] = { "xe", NULL };
static const char *const	drv_intel[] = { "i915", "xe", NULL };
static const char *const	drv_nvidia[] = { "nvidia", "nouveau", NULL };
static const char *const	drv_amd[] = { "amdgpu", "radeon", NULL };

/*
 * doc/gpu.md's table, row for row (test_helper_wire's table_doc_cases
 * holds the two together).  An allowlist: only a GPU_ALLOWED row gives a path.
 */
const struct gpu_row	gpu_rows[] = {
	{ PCI_VENDOR_INTEL, IDS(ids_tgl), GPU_DISPLAY, drv_i915, GPU_NCTX,
	    GPU_ALLOWED, "Intel Gen12 Tiger Lake, display GPU",
	    "one VM with dom0, 1080p and 4K; hang test" },
	{ PCI_VENDOR_INTEL, IDS(ids_tgl), GPU_DISPLAY, drv_i915, GPU_VENUS,
	    GPU_ALLOWED, "Intel Gen12 Tiger Lake, display GPU",
	    "one VM with dom0" },
	{ PCI_VENDOR_INTEL, IDS(ids_rkl), GPU_DISPLAY, drv_i915, GPU_NCTX,
	    GPU_ALLOWED, "Intel Gen12 Rocket Lake, display GPU",
	    "one VM with dom0; three VMs; two screens; hang test" },
	{ PCI_VENDOR_INTEL, IDS(ids_rkl), GPU_DISPLAY, drv_i915, GPU_VENUS,
	    GPU_ALLOWED, "Intel Gen12 Rocket Lake, display GPU",
	    "one VM with dom0" },
	{ PCI_VENDOR_INTEL, IDS(ids_mtl), GPU_DISPLAY, drv_i915, GPU_VENUS,
	    GPU_ALLOWED, "Intel Meteor Lake, display GPU",
	    "one VM with dom0; three VMs; hang test" },
	{ PCI_VENDOR_INTEL, IDS(ids_mtl), GPU_DISPLAY, drv_i915, GPU_NCTX,
	    GPU_EXCLUDED, "Intel Meteor Lake, display GPU",
	    "GPU hangs (below)" },
	{ PCI_VENDOR_INTEL, ANYID, GPU_DISPLAY, drv_intel, GPU_SRIOV,
	    GPU_IMPOSSIBLE, "Any Intel, SR-IOV",
	    "`PCI_IOV` is off in the kernel; on Tiger Lake it also failed "
	    "(below)" },
	{ PCI_VENDOR_INTEL, IDS(ids_xe2), GPU_DISPLAY, drv_xe, GPU_NCTX,
	    GPU_EXCLUDED, "Intel Xe2 and later (Lunar Lake, Battlemage), "
	    "display GPU", "not in Mesa or virglrenderer" },
	{ PCI_VENDOR_INTEL, IDS(ids_xe2), GPU_DISPLAY, drv_xe, GPU_VENUS,
	    GPU_UNMEASURED, "Intel Xe2 and later (Lunar Lake, Battlemage), "
	    "display GPU", "not measured" },
	{ PCI_VENDOR_NVIDIA, ANYID, GPU_DISPLAY, drv_nvidia,
	    GPU_NCTX | GPU_VENUS, GPU_EXCLUDED, "Nvidia, display GPU",
	    "no native context; Venus refused (below)" },
	{ PCI_VENDOR_AMD, ANYID, GPU_DISPLAY, drv_amd,
	    GPU_NCTX | GPU_VENUS | GPU_VFIO, GPU_DEFERRED,
	    "AMD, display GPU", "" },
	{ PCI_VENDOR_NVIDIA, IDS(ids_ada), GPU_SECOND, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "Nvidia RTX 2000 Ada (AD107), discrete, PCIe, not "
	    "the display GPU", "rendering only and with dom0, 1080p and 4K; "
	    "hang test on the 5060 Ti only" },
	{ PCI_VENDOR_NVIDIA, RANGE(GPU_NV_TURING_FIRST, 0xffff), GPU_SECOND,
	    GPU_DRV_HELD, GPU_VFIO, GPU_UNMEASURED,
	    "Other Nvidia Turing and later, discrete, PCIe",
	    "not measured on PCIe; a row per measured card" },
	{ GPU_VENDOR_ANY, ANYID, GPU_EXTERNAL, GPU_DRV_HELD, GPU_VFIO,
	    GPU_DEFERRED, "Any GPU on Thunderbolt",
	    "not supported (rule 11); the RTX 5060 Ti rows are evidence only" },
	{ GPU_VENDOR_ANY, ANYID, GPU_ONBOARD, GPU_DRV_HELD, GPU_VFIO,
	    GPU_UNMEASURED, "Any onboard GPU, not the display GPU",
	    "not measured; an Intel onboard GPU always fails the gate "
	    "(relaxable reserved region)" },
	{ PCI_VENDOR_NVIDIA, RANGE(0, GPU_NV_TURING_FIRST - 1), GPU_SECOND,
	    GPU_DRV_HELD, GPU_VFIO, GPU_EXCLUDED,
	    "Nvidia before Turing, discrete",
	    "its firmware updates are not signed (below)" },
	{ GPU_VENDOR_ANY, ANYID, GPU_SECOND, GPU_DRV_HELD, GPU_VFIO,
	    GPU_UNMEASURED, "Any other discrete GPU (AMD, Intel Arc)",
	    "not measured; firmware signing not checked" },
};
const size_t	gpu_nrows = sizeof(gpu_rows) / sizeof(gpu_rows[0]);

int
gpu_path_slot(uint8_t path)
{
	switch (path) {
	case GPU_NCTX:
		return (0);
	case GPU_VENUS:
		return (1);
	case GPU_VFIO:
		return (2);
	case GPU_SRIOV:
		return (3);
	}
	return (-1);
}

const char *
gpu_path_words(size_t slot)
{
	static const char *const	w[GPU_PATHS] = {
		"native context", "Venus", "VFIO", "SR-IOV"
	};

	return (slot < GPU_PATHS ? w[slot] : "?");
}

const char *
gpu_state_words(uint8_t state)
{
	switch (state) {
	case GPU_ALLOWED:
		return ("allowed");
	case GPU_EXCLUDED:
		return ("excluded");
	case GPU_IMPOSSIBLE:
		return ("impossible");
	case GPU_UNMEASURED:
		return ("none");
	case GPU_DEFERRED:
		return ("deferred");
	}
	return ("?");
}

/* Does row r match f, sitting where? */
static int
gpu_row_match(const struct gpu_row *r, const struct gpu_fn *f, int where)
{
	size_t	i;
	int	id = 0;

	if (r->where != where || (r->vendor != GPU_VENDOR_ANY &&
	    r->vendor != f->vendor))
		return (0);
	if (r->ids != NULL) {
		for (i = 0; i < r->nids && !id; i++)
			id = r->ids[i] == f->device;
	} else
		id = f->device >= r->lo && f->device <= r->hi;
	if (!id)
		return (0);
	for (i = 0; r->drv != NULL && r->drv[i] != NULL; i++)
		if (strcmp(r->drv[i], f->drv) == 0)
			return (1);
	return (0);
}

/* Keep fn[i] as the box's next GPU, or count it past GPU_MAX. */
static void
gpu_box_keep(const char *sysroot, struct gpu_box *box, size_t i)
{
	struct gpu_one	*g;
	char		 dir[PATH_MAX], v[32];

	if (box->ng == GPU_MAX) {
		box->more++;
		return;
	}
	g = &box->g[box->ng++];
	g->fi = i;
	g->first = GPU_GATE_NOT_RUN;
	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    box->fn[i].addr) < (int)sizeof(dir) &&
	    sys_line(dir, "removable", v, sizeof(v)) == 0 &&
	    strcmp(v, "removable") == 0)
		g->where = GPU_EXTERNAL;
}

int
gpu_box_read(const char *sysroot, const char *iomem, struct gpu_box *box)
{
	size_t	i;

	memset(box, 0, sizeof(*box));
	box->disp = -1;
	if ((box->fn = gpu_scan(sysroot, &box->n)) == NULL) {
		box->box = GPU_BOX_SCAN_FAILED;
		return (-1);
	}
	box->disp = gpu_display(sysroot, iomem, box->fn, box->n);
	box->box = box->disp >= 0 ? GPU_BOX_READ : GPU_BOX_NO_DISPLAY;
	if (box->disp >= 0)
		gpu_box_keep(sysroot, box, (size_t)box->disp);
	for (i = 0; i < box->n; i++)
		if (gpu_is_gpu(&box->fn[i]) && (int)i != box->disp)
			gpu_box_keep(sysroot, box, i);
	return (0);
}

void
gpu_box_rows(struct gpu_box *box)
{
	static const uint8_t	 path[GPU_PATHS] = {
		GPU_NCTX, GPU_VENUS, GPU_VFIO, GPU_SRIOV
	};
	struct gpu_one		*g;
	const struct gpu_fn	*f;
	size_t			 i, p, r;

	for (i = 0; i < box->ng; i++) {
		g = &box->g[i];
		f = &box->fn[g->fi];
		if (g->where != GPU_EXTERNAL)
			g->where = (int)g->fi == box->disp ? GPU_DISPLAY :
			    f->parent == GPU_PARENT_ROOT ? GPU_ONBOARD :
			    GPU_SECOND;
		for (p = 0; p < GPU_PATHS; p++) {
			g->row[p] = NULL;
			for (r = 0; r < gpu_nrows && g->row[p] == NULL; r++)
				if ((gpu_rows[r].paths & path[p]) &&
				    gpu_row_match(&gpu_rows[r], f, g->where))
					g->row[p] = &gpu_rows[r];
		}
	}
}

void
gpu_box_free(struct gpu_box *box)
{
	free(box->fn);
	memset(box, 0, sizeof(*box));
	box->disp = -1;
}

/* The lowest bit set in m, 1 to 15; 0 for none. */
static uint8_t
gpu_low_bit(uint16_t m)
{
	uint8_t	b;

	for (b = 1; b < 16; b++)
		if (m & (1U << b))
			return (b);
	return (0);
}

/* Whether path p of g has an allowed row. */
static const struct gpu_row *
gpu_allowed(const struct gpu_one *g, uint8_t p)
{
	int			 s = gpu_path_slot(p);
	const struct gpu_row	*r = s >= 0 ? g->row[s] : NULL;

	return (r != NULL && r->state == GPU_ALLOWED ? r : NULL);
}

/* The named GPU: given whole, or why not (pick->fell). */
static void
gpu_tree_named(const struct gpu_box *box, const char *name,
    const struct gpu_attach *at, struct gpu_pick *pick)
{
	const struct gpu_one	*g = NULL;
	const struct gpu_row	*r;
	uint16_t		 bad, open;
	size_t			 i;

	for (i = 0; i < box->ng && g == NULL; i++)
		if (strcmp(box->fn[box->g[i].fi].addr, name) == 0)
			g = &box->g[i];
	if (g == NULL) {
		pick->fell = GPU_FELL_ABSENT;
		return;
	}
	if (!box->fn[g->fi].held) {
		pick->fell = GPU_FELL_NOT_HELD;
		return;
	}
	if ((r = gpu_allowed(g, GPU_VFIO)) == NULL) {
		pick->fell = GPU_FELL_NO_ROW;
		return;
	}
	if (g->first == GPU_GATE_NOT_RUN) {
		pick->fell = GPU_FELL_NOT_RUN;
		return;
	}
	bad = (g->fails | (at != NULL ? at->refused : 0)) & GPU_CHECKS;
	open = g->unproven & ~(at != NULL ? at->proven : 0) & GPU_CHECKS;
	if (bad != 0)
		pick->fell = gpu_low_bit(bad);
	else if (open != 0)
		pick->fell = GPU_FELL_UNPROVEN | gpu_low_bit(open);
	else {
		pick->path = GPU_VFIO;
		pick->row = r;
	}
}

void
gpu_tree(const struct gpu_box *box, const struct gpu_vm *vm,
    const struct gpu_attach *at, struct gpu_pick *pick)
{
	const struct gpu_one	*disp = NULL;
	size_t			 i;

	memset(pick, 0, sizeof(*pick));
	pick->path = GPU_NONE;
	if (box->box != GPU_BOX_READ) {
		if (vm->gpu != NULL)
			pick->fell = GPU_FELL_NO_BOX;
		return;
	}
	if (vm->gpu != NULL) {
		gpu_tree_named(box, vm->gpu, at, pick);
		if (pick->path == GPU_VFIO)
			return;
	}
	for (i = 0; i < box->ng && disp == NULL; i++)
		if ((int)box->g[i].fi == box->disp)
			disp = &box->g[i];
	if (disp == NULL)
		return;
	if (vm->nctx && (pick->row = gpu_allowed(disp, GPU_NCTX)) != NULL)
		pick->path = GPU_NCTX;
	else if ((pick->row = gpu_allowed(disp, GPU_VENUS)) != NULL)
		pick->path = GPU_VENUS;
}
