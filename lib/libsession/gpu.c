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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libsession/gpu.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/helper.h"

_Static_assert(DEV_MAX <= ALERT_GPU_INDEX_MAX, "an alert names every GPU kept");
_Static_assert(DEV_MAX == HELPER_GPUS, "GPU_STATUS carries every GPU kept");
#include "lib/libsession/sysfs.h"
#include "lib/libsession/vfio_place.h"

#include <ctype.h>
#include <endian.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>

#include <sys/stat.h>

#define PCI_CLASS_BRIDGE_PCI	0x0604		/* base and subclass */
#define PCI_SUBCLASS_HDA	0x0403		/* base and subclass */
#define PCI_SUBCLASS_USB	0x0c03		/* base and subclass: any USB */
#define PCI_BASE_MEMORY		0x05		/* a memory controller: SRAM */
#define PCI_CLASS_XHCI		0x0c0330	/* the whole class */
#define PCI_CLASS_UCSI		0x0c8000
#define PCI_CLASS_MASK		0xffffff	/* class, subclass, prog-if */
#define GPU_SCAN_CAP0		64

int
gpu_is_gpu(const struct gpu_fn *f)
{
	return ((f->cls >> 16) == GPU_CLASS_DISPLAY ||
	    (f->cls >> 16) == GPU_CLASS_ACCEL);
}

int
gpu_is_net(const struct gpu_fn *f)
{
	return ((f->cls >> 16) == GPU_CLASS_NETWORK);
}

int
gpu_is_usb(const struct gpu_fn *f)
{
	return (f->cls == PCI_CLASS_XHCI);
}

int
gpu_role_of(const struct gpu_fn *f)
{
	return (gpu_is_net(f) ? GPU_ROLE_NET : gpu_is_usb(f) ? GPU_ROLE_DEV :
	    GPU_ROLE_GUEST);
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
#if (defined(GPU_TEST_ROWS) || defined(GPU_TEST_NIC)) && \
    !defined(SWM_TEST_BUILD)
#error "GPU_TEST_ROWS gives emulated cards whole: a test build's alone"
#endif
#ifdef GPU_TEST_NIC
#pragma message "gpu: qemu's e1000e given whole -- a TEST release's, never ship"
const int	gpu_test_nic = 1;
#else
const int	gpu_test_nic = 0;
#endif
#ifdef GPU_TEST_ROWS
#pragma message "gpu: check-handoff's emulated cards given whole -- never ship"
/* check-handoff's cards, a test build's alone (regress/test_handoff_boot.sh). */
static const uint16_t	ids_test_bochs[] = { 0x1111 };	/* bochs-display */
static const uint16_t	ids_test_virtio[] = { 0x1050 };	/* virtio-gpu-pci */
#endif
#if defined(GPU_TEST_ROWS) || defined(GPU_TEST_NIC)
static const uint16_t	ids_test_e1000e[] = { 0x10d3 };	/* qemu's e1000e */
#endif
static const uint16_t	ids_rtl8168[] = { 0x8168 };	/* RTL8111/8168 */
static const uint16_t	ids_qca9377[] = { 0x0042 };	/* QCA9377, ath10k */
static const uint16_t	ids_be200[] = { 0x272b };	/* BE200, iwlwifi */
/*
 * Intel's NPUs, onboard AI accelerators (class 0x12, held as a GPU is):
 * Meteor Lake, Arrow Lake, Lunar Lake, Panther Lake
 * (drivers/accel/ivpu/ivpu_drv.h).  Not GPUs: a row of their own.
 */
static const uint16_t	ids_npu[] = { 0x7d1d, 0xad1d, 0x643e, 0xb03e };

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
 * The GPU table.  An allowlist: only a GPU_ALLOWED row gives a path.
 */
const struct gpu_row	gpu_rows[] = {
#ifdef GPU_TEST_ROWS
	/*
	 * check-handoff's emulated cards, given whole: never in a shipped
	 * build (the Makefile builds none with GPU_TEST_ROWS).
	 */
	{ 0x1234, IDS(ids_test_bochs), GPU_SECOND, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "test: bochs-display", "check-handoff only", NULL },
	{ 0x1af4, IDS(ids_test_virtio), GPU_SECOND, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "test: virtio-gpu-pci", "check-handoff only", NULL },
#endif
#if defined(GPU_TEST_ROWS) || defined(GPU_TEST_NIC)
	/*
	 * qemu's e1000e, the net VM's proof: check-handoff's, and a TEST
	 * release's (GPU_TEST_NIC, the top Makefile's TEST dom0), so the
	 * appliance proofs' qemu has a network.  No real release has it.
	 */
	{ PCI_VENDOR_INTEL, IDS(ids_test_e1000e), GPU_NET, GPU_DRV_HELD,
	    GPU_VFIO, GPU_ALLOWED, "test: e1000e", "the net VM's proof only",
	    NULL },
#endif
	{ PCI_VENDOR_INTEL, IDS(ids_tgl), GPU_DISPLAY, drv_i915, GPU_NCTX,
	    GPU_ALLOWED, "Intel Gen12 Tiger Lake, display GPU",
	    "one VM with dom0, 1080p and 4K; hang test", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_tgl), GPU_DISPLAY, drv_i915, GPU_GFXVM,
	    GPU_ALLOWED, "Intel Gen12 Tiger Lake, display GPU",
	    "not measured", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_rkl), GPU_DISPLAY, drv_i915, GPU_NCTX,
	    GPU_ALLOWED, "Intel Gen12 Rocket Lake, display GPU",
	    "one VM with dom0; three VMs; two screens; hang test", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_rkl), GPU_DISPLAY, drv_i915, GPU_GFXVM,
	    GPU_ALLOWED, "Intel Gen12 Rocket Lake, display GPU",
	    "one client and up to four, rendering only: frame rates meet the "
	    "bar; Chromium's canvas p99 misses it at three and four clients "
	    "(below)", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_mtl), GPU_DISPLAY, drv_i915, GPU_NCTX,
	    GPU_ALLOWED, "Intel Meteor Lake, display GPU",
	    "one VM, rendering only, 30 min a browser (below)", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_mtl), GPU_DISPLAY, drv_i915, GPU_GFXVM,
	    GPU_ALLOWED, "Intel Meteor Lake, display GPU",
	    "not measured", NULL },
	{ PCI_VENDOR_INTEL, ANYID, GPU_DISPLAY, drv_intel, GPU_SRIOV,
	    GPU_IMPOSSIBLE, "Any Intel, SR-IOV",
	    "`PCI_IOV` is off in the kernel; on Tiger Lake it also failed "
	    "(below)", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_xe2), GPU_DISPLAY, drv_xe, GPU_NCTX,
	    GPU_EXCLUDED, "Intel Xe2 and later (Lunar Lake, Battlemage), "
	    "display GPU", "not in Mesa or virglrenderer", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_xe2), GPU_DISPLAY, drv_xe, GPU_GFXVM,
	    GPU_UNMEASURED, "Intel Xe2 and later (Lunar Lake, Battlemage), "
	    "display GPU", "not measured", NULL },
	{ PCI_VENDOR_NVIDIA, ANYID, GPU_DISPLAY, drv_nvidia,
	    GPU_NCTX | GPU_VENUS, GPU_EXCLUDED, "Nvidia, display GPU",
	    "no native context; Venus refused (below)", NULL },
	{ PCI_VENDOR_AMD, ANYID, GPU_DISPLAY, drv_amd,
	    GPU_NCTX | GPU_VENUS | GPU_VFIO, GPU_DEFERRED,
	    "AMD, display GPU", "", NULL },
	{ PCI_VENDOR_NVIDIA, IDS(ids_ada), GPU_SECOND, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "Nvidia RTX 2000 Ada (AD107), discrete, PCIe, not "
	    "the display GPU", "rendering only and with dom0, 1080p and 4K; "
	    "hang test on the 5060 Ti only", "ga10x" },
	{ PCI_VENDOR_NVIDIA, IDS(ids_ada), GPU_SECOND, GPU_DRV_HELD, GPU_GFXVM,
	    GPU_UNMEASURED, "Nvidia RTX 2000 Ada (AD107), discrete, PCIe, not "
	    "the display GPU", "not measured", NULL },
	{ PCI_VENDOR_NVIDIA, RANGE(GPU_NV_TURING_FIRST, 0xffff), GPU_SECOND,
	    GPU_DRV_HELD, GPU_VFIO, GPU_UNMEASURED,
	    "Other Nvidia Turing and later, discrete, PCIe",
	    "not measured on PCIe; a row per measured card", NULL },
	{ GPU_VENDOR_ANY, ANYID, GPU_EXTERNAL, GPU_DRV_HELD, GPU_VFIO,
	    GPU_DEFERRED, "Any GPU on Thunderbolt",
	    "not supported; the RTX 5060 Ti rows are evidence only", NULL },
	{ PCI_VENDOR_INTEL, IDS(ids_npu), GPU_ONBOARD, GPU_DRV_HELD, GPU_VFIO,
	    GPU_UNMEASURED, "Intel NPU, onboard, an AI accelerator, not a GPU",
	    "not measured; no VM is given one", NULL },
	{ GPU_VENDOR_ANY, ANYID, GPU_ONBOARD, GPU_DRV_HELD, GPU_VFIO,
	    GPU_UNMEASURED, "Any onboard GPU, not the display GPU",
	    "not measured; an Intel onboard GPU always fails the gate "
	    "(relaxable reserved region)", NULL },
	{ PCI_VENDOR_NVIDIA, RANGE(0, GPU_NV_TURING_FIRST - 1), GPU_SECOND,
	    GPU_DRV_HELD, GPU_VFIO, GPU_EXCLUDED,
	    "Nvidia before Turing, discrete",
	    "its firmware updates are not signed (below)", NULL },
	{ GPU_VENDOR_ANY, ANYID, GPU_SECOND, GPU_DRV_HELD, GPU_VFIO,
	    GPU_UNMEASURED, "Any other discrete GPU (AMD, Intel Arc)",
	    "not measured; firmware signing not checked", NULL },
	{ 0x10ec, IDS(ids_rtl8168), GPU_NET, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "Realtek RTL8111/8168, PCIe (r8169)",
	    "on a Rocket Lake desktop: held, gated, given whole, reset by its "
	    "bridge, given again (check-handoff hostnic); the net VM's lease "
	    "not measured", NULL },
	{ 0x168c, IDS(ids_qca9377), GPU_NET, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "Qualcomm Atheros QCA9377 Wi-Fi, PCIe (ath10k)",
	    "on a Rocket Lake desktop: held, gated, given whole, reset by its "
	    "bridge, given again (check-handoff hostnic); joined "
	    "(verify-appliance-wifi.sh)", NULL },
	{ 0x8086, IDS(ids_be200), GPU_NET, GPU_DRV_HELD, GPU_VFIO,
	    GPU_ALLOWED, "Intel BE200 Wi-Fi 7, PCIe (iwlwifi)",
	    "on a Meteor Lake laptop: held, gated, given whole, given back after "
	    "each run; joined, on the stick and in the net VM "
	    "(verify-appliance-wifi.sh)", NULL },
	{ GPU_VENDOR_ANY, ANYID, GPU_NET, GPU_DRV_HELD, GPU_VFIO, GPU_UNMEASURED,
	    "Any PCI network function", "not measured; the net VM's, its "
	    "IOMMU group whole", NULL },
	/* By its class: no option ROM, a defined reset (HCRST). */
	{ GPU_VENDOR_ANY, ANYID, GPU_USB, GPU_DRV_HELD, GPU_VFIO, GPU_ALLOWED,
	    "Any xHCI controller", "by its class: dev.vm's, its IOMMU group "
	    "whole, reset by its bridge or HCRST", NULL },
	/* dev_box_here's alone: the last, matching no device. */
	{ GPU_VENDOR_ANY, ANYID, GPU_HERE, GPU_DRV_HELD, GPU_VFIO, GPU_ALLOWED,
	    "Network card measured on this box", "held, gated, given whole, "
	    "reset, given again, on its box; approved there", NULL },
};
const size_t	gpu_nrows = sizeof(gpu_rows) / sizeof(gpu_rows[0]);
const struct gpu_row *const	gpu_row_here =
				    &gpu_rows[sizeof(gpu_rows) /
				    sizeof(gpu_rows[0]) - 1];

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
	case GPU_GFXVM:
		return (4);
	}
	return (-1);
}

const char *
gpu_path_words(size_t slot)
{
	static const char *const	w[GPU_PATHS] = {
		"native context", "Venus", "VFIO", "SR-IOV", "gfx VM (Venus)"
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

	if (r->where != where || (where == GPU_NET) != gpu_is_net(f) ||
	    (where == GPU_USB) != gpu_is_usb(f) ||
	    (r->vendor != GPU_VENDOR_ANY && r->vendor != f->vendor))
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

/* Keep fn[i] as the box's next GPU, or count it past DEV_MAX. */
static void
dev_box_keep(const char *sysroot, struct dev_box *box, size_t i)
{
	struct dev_one	*g;
	char		 dir[PATH_MAX], v[32];

	if (box->ng == DEV_MAX) {
		box->more++;
		return;
	}
	g = &box->g[box->ng++];
	g->fi = i;
	g->first = GPU_GATE_NOT_RUN;
	g->ready[0] = g->ready[1] = -1;
	g->ats = GPU_CFG_BAD;
	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    box->fn[i].addr) < (int)sizeof(dir) &&
	    sys_line(dir, "removable", v, sizeof(v)) == 0 &&
	    strcmp(v, "removable") == 0)
		g->where = GPU_EXTERNAL;
}

/*
 * Whether fn[i], a NIC or an xHCI, is a kept unit's: a NIC's or an
 * xHCI's unit is its group (dev_of_unit), so the second port of a card
 * in one group, or a second controller, is the first's, never a unit of
 * its own whose hand-off would take the same group; and a GPU card's
 * own xHCI (its USB-C) is the card's.  A NIC in an xHCI's group stays a
 * unit, for why it goes to no VM (dev_net_why).
 */
static int
dev_box_kept(const struct dev_box *box, size_t i)
{
	const struct gpu_fn	*u;
	size_t			 g;

	for (g = 0; g < box->ng; g++) {
		u = &box->fn[box->g[g].fi];
		if (dev_of_unit(box, g, i) && (gpu_is_gpu(u) ||
		    gpu_role_of(u) == gpu_role_of(&box->fn[i])))
			return (1);
	}
	return (0);
}

int
dev_box_read(const char *sysroot, const char *iomem, struct dev_box *box)
{
	size_t	i;
	int	pass;

	memset(box, 0, sizeof(*box));
	box->disp = -1;
	if ((box->fn = gpu_scan(sysroot, &box->n)) == NULL) {
		box->box = GPU_BOX_SCAN_FAILED;
		return (-1);
	}
	box->disp = gpu_display(sysroot, iomem, box->fn, box->n);
	box->box = box->disp >= 0 ? GPU_BOX_READ : GPU_BOX_NO_DISPLAY;
	if (box->disp >= 0)
		dev_box_keep(sysroot, box, (size_t)box->disp);
	/* The GPUs first: a card's own xHCI is the card's (dev_box_kept). */
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < box->n; i++)
			if ((pass == 0 ? gpu_is_gpu(&box->fn[i]) :
			    gpu_role_of(&box->fn[i]) != GPU_ROLE_GUEST) &&
			    (int)i != box->disp && !dev_box_kept(box, i))
				dev_box_keep(sysroot, box, i);
	return (0);
}

int
dev_box_usable(const struct dev_box *box, size_t g)
{
	return (box->box == GPU_BOX_READ || (box->box == GPU_BOX_NO_DISPLAY &&
	    g < box->ng &&
	    gpu_role_of(&box->fn[box->g[g].fi]) != GPU_ROLE_GUEST));
}

int
dev_box_shares(const struct dev_box *box)
{
	return (box->box == GPU_BOX_READ || box->box == GPU_BOX_SHARED);
}

void
dev_box_unit_rows(struct dev_box *box, size_t i)
{
	static const uint8_t	 path[GPU_PATHS] = {
		GPU_NCTX, GPU_VENUS, GPU_VFIO, GPU_SRIOV, GPU_GFXVM
	};
	struct dev_one		*g = &box->g[i];
	const struct gpu_fn	*f = &box->fn[g->fi];
	size_t			 p, r;

	if (g->where != GPU_EXTERNAL)
		g->where = (int)g->fi == box->disp ? GPU_DISPLAY :
		    gpu_is_net(f) ? GPU_NET : gpu_is_usb(f) ? GPU_USB :
		    f->parent == GPU_PARENT_ROOT ? GPU_ONBOARD : GPU_SECOND;
	g->release = NULL;
	for (p = 0; p < GPU_PATHS; p++) {
		g->row[p] = NULL;
		for (r = 0; r < gpu_nrows && g->row[p] == NULL; r++)
			if ((gpu_rows[r].paths & path[p]) &&
			    gpu_row_match(&gpu_rows[r], f, g->where))
				g->row[p] = &gpu_rows[r];
	}
}

void
dev_box_rows(struct dev_box *box)
{
	size_t	i;

	for (i = 0; i < box->ng; i++)
		dev_box_unit_rows(box, i);
}

/* g's release row for VFIO: the one gpu_row_here stands in for. */
static const struct gpu_row *
dev_box_release(const struct dev_box *box, size_t g)
{
	const struct dev_one	*o = &box->g[g];

	return (o->row[gpu_path_slot(GPU_VFIO)] == gpu_row_here ? o->release :
	    o->row[gpu_path_slot(GPU_VFIO)]);
}

int
dev_box_measurable(const struct dev_box *box, size_t g)
{
	const struct gpu_row	*r;

	if (g >= box->ng || !gpu_is_net(&box->fn[box->g[g].fi]) ||
	    box->g[g].where != GPU_NET || !box->fn[box->g[g].fi].held ||
	    !dev_box_usable(box, g))
		return (0);
	r = dev_box_release(box, g);
	return (r != NULL && (r->state == GPU_UNMEASURED ||
	    r->state == GPU_DEFERRED));
}

int
dev_box_installable(const struct dev_box *box, size_t g)
{
	const struct gpu_facts	*fa;
	const struct gpu_fn	*gf, *f;
	const struct gpu_row	*r;
	size_t			 i, j;

	if (g >= box->ng)
		return (0);
	gf = &box->fn[box->g[g].fi];
	fa = &box->g[g].facts;
	if (!gpu_is_net(gf) || box->g[g].where != GPU_NET ||
	    !dev_box_usable(box, g) || gf->group < 0 || fa->mem_bad ||
	    fa->nmem == 0)
		return (0);
	r = dev_box_release(box, g);
	if (r == NULL || (r->state != GPU_UNMEASURED &&
	    r->state != GPU_DEFERRED))
		return (0);
	for (i = 0; i < fa->nmem; i++) {
		for (j = 0; j < box->n && strcmp(box->fn[j].addr,
		    fa->mem[i]) != 0; j++)
			;
		if (j == box->n || !box->fn[j].cls_ok)
			return (0);
		f = &box->fn[j];
		if ((f->cls >> 8) == PCI_CLASS_BRIDGE_PCI)
			continue;
		if (!gpu_is_net(f) || !gpu_same_slot(gf->addr, f->addr))
			return (0);
	}
	return (1);
}

/*
 * Unit g's group of members that are each ok: 1, else 0 and the
 * lowest-address member that is not in *with (-1 for no group at all).
 */
static int
dev_group_alone(const struct dev_box *box, size_t g, int *with,
    int (*ok)(const struct gpu_fn *))
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi], *f;
	size_t			 j;

	*with = -1;
	for (j = 0; j < box->n; j++) {
		f = &box->fn[j];
		/* A member whose class did not read: not ok, fail closed. */
		if (((gf->group >= 0 && f->group == gf->group && !f->cls_ok) ||
		    (dev_of_unit(box, g, j) && !ok(f))) &&
		    (*with < 0 ||
		    strcmp(f->addr, box->fn[*with].addr) < 0))
			*with = (int)j;
	}
	return (*with < 0 && gf->group >= 0);
}

int
dev_net_alone(const struct dev_box *box, size_t g, int *with)
{
	return (dev_group_alone(box, g, with, gpu_is_net));
}

/*
 * What dev.vm may take beside an xHCI, dev_usb_alone's, each class
 * named: another xHCI, a network function, a memory controller (the
 * xHCI's SRAM).  Not a companion UHCI, OHCI or EHCI, which the devvm
 * kernel has no driver for, nor USB4's NHI, nor the rest of 0x0c80,
 * I2C controllers among them: a keyboard there is the boot's.
 */
static int
dev_usb_member(const struct gpu_fn *f)
{
	return (gpu_is_usb(f) || gpu_is_net(f) ||
	    (f->cls >> 16) == PCI_BASE_MEMORY);
}

int
dev_usb_alone(const struct dev_box *box, size_t g, int *with)
{
	return (dev_group_alone(box, g, with, dev_usb_member));
}

int
dev_unit_reset(const char *sysroot, const struct dev_box *box, size_t g)
{
	size_t	j, n = 0;
	int	flr = 1;

	for (j = 0; j < box->n; j++)
		if (dev_of_unit(box, g, j)) {
			n++;
			if (gpu_flr(sysroot, box->fn[j].addr) == NULL)
				flr = 0;
		}
	if (flr)
		return (GPU_RESET_FLR);
	return (n == 1 && gpu_is_usb(&box->fn[box->g[g].fi]) &&
	    box->fn[box->g[g].fi].parent == GPU_PARENT_ROOT ?
	    GPU_RESET_HCRST : GPU_RESET_BUS);
}

uint32_t
dev_net_why(const struct dev_box *box, size_t g, int *with)
{
	const struct dev_one	*o = &box->g[g];
	const struct gpu_row	*r = o->row[gpu_path_slot(GPU_VFIO)];

	*with = -1;
	if (!dev_box_usable(box, g))
		return (box->box == GPU_BOX_SCAN_FAILED ?
		    HELPER_NET_UPLINK_UNREAD : box->box == GPU_BOX_NO_STUB ?
		    HELPER_NET_UPLINK_NO_STUB : HELPER_NET_UPLINK_HOST);
	if (!dev_net_alone(box, g, with))
		return (*with >= 0 ? HELPER_NET_UPLINK_GROUP :
		    HELPER_NET_UPLINK_NO_GROUP);
	if (!box->fn[o->fi].held)
		return (HELPER_NET_UPLINK_NOT_HELD);
	if (r == NULL)
		return (HELPER_NET_UPLINK_UNLISTED);
	if (r->state == GPU_UNMEASURED || r->state == GPU_DEFERRED)
		return (HELPER_NET_UPLINK_UNMEASURED);
	if (r->state == GPU_IMPOSSIBLE)
		return (HELPER_NET_UPLINK_IMPOSSIBLE);
	if (r->state != GPU_ALLOWED)
		return (HELPER_NET_UPLINK_REFUSED);
	if (o->first != 0 || o->fails != 0 || o->boot_fails != 0)
		return (HELPER_NET_UPLINK_GATE);
	if (o->hand_why == GPU_HELD_NO_RECORD ||
	    o->hand_why == GPU_HELD_ROM_CHANGED ||
	    o->hand_why == GPU_HELD_RECORD_BAD)
		return (HELPER_NET_UPLINK_ROM);
	return (HELPER_NET_UPLINK_NOT);
}

uint32_t
dev_net_state(const struct dev_box *box, const int *trunk, size_t n,
    int measuring, size_t g, int *with)
{
	size_t	i;

	*with = -1;
	if ((int)g == measuring)
		return (HELPER_NET_UPLINK_MEASURING);
	for (i = 0; trunk != NULL && i < n; i++)
		if (trunk[i] == (int)g)
			return (HELPER_NET_UPLINK_HELD);
	return (dev_net_why(box, g, with));
}

/* Whether f is a network function not wired: a radio, F5's and F9's. */
static int
net_unwired(const struct gpu_fn *f)
{
	return (gpu_is_net(f) && (f->cls >> 8) != GPU_NET_WIRED);
}

int
dev_net_unwired(const struct dev_box *box, const int *trunk, size_t n)
{
	const struct gpu_fn	*f;
	size_t			 g, i;
	int			 w = -1;

	/* The trunk's first, as the net VM tries its cards (-A's order). */
	for (i = 0; trunk != NULL && i < n; i++)
		if (trunk[i] >= 0 && (size_t)trunk[i] < box->ng &&
		    net_unwired(&box->fn[box->g[trunk[i]].fi]))
			return (trunk[i]);
	for (g = 0; g < box->ng; g++) {
		f = &box->fn[box->g[g].fi];
		if (net_unwired(f) && (w < 0 ||
		    strcmp(f->addr, box->fn[box->g[w].fi].addr) < 0))
			w = (int)g;
	}
	return (w);
}

const char *
gpu_kind(unsigned int cls)
{
	static const struct {
		unsigned int	 cls, mask;
		const char	*word;
	} k[] = {
		/* A subclass the box has many of, first; then the base. */
		{ GPU_NET_WIRED << 8, 0xffff00, "wired" },
		{ 0x010800, 0xffff00, "nvme" },
		{ 0x010600, 0xffff00, "sata" },
		{ 0x040300, 0xffff00, "audio" },
		{ 0x070000, 0xffff00, "uart" },
		{ 0x078000, 0xffff00, "mei" },
		{ 0x0c0340, 0xffffff, "thunderbolt" },
		{ 0x0c0300, 0xffff00, "usb" },
		{ 0x0c0500, 0xffff00, "smbus" },
		{ 0x0c8000, 0xffff00, "serial" },
		{ 0x000000, 0xff0000, "unclassed" },
		{ 0x010000, 0xff0000, "storage" },
		{ 0x020000, 0xff0000, "net" },
		{ GPU_CLASS_DISPLAY << 16, 0xff0000, "gpu" },
		{ 0x040000, 0xff0000, "media" },
		{ 0x050000, 0xff0000, "ram" },
		{ 0x060000, 0xff0000, "bridge" },
		{ 0x070000, 0xff0000, "comm" },
		{ 0x080000, 0xff0000, "system" },
		{ 0x090000, 0xff0000, "input" },
		{ 0x0a0000, 0xff0000, "dock" },
		{ 0x0b0000, 0xff0000, "cpu" },
		{ 0x0c0000, 0xff0000, "bus" },
		{ 0x0d0000, 0xff0000, "radio" },
		{ 0x0e0000, 0xff0000, "i2o" },
		{ 0x0f0000, 0xff0000, "satellite" },
		{ 0x100000, 0xff0000, "crypto" },
		{ 0x110000, 0xff0000, "signal" },
		{ GPU_CLASS_ACCEL << 16, 0xff0000, "accel" },
		{ 0x130000, 0xff0000, "instrument" },
		{ 0xff0000, 0xff0000, "vendor" },
	};
	size_t	i;

	for (i = 0; i < sizeof(k) / sizeof(k[0]); i++)
		if ((cls & k[i].mask) == k[i].cls)
			return (k[i].word);
	return ("other");
}

const char *
gpu_net_words(uint32_t why)
{
	static const char *const	w[HELPER_NET_UPLINK_MAX + 1] = {
		[HELPER_NET_UPLINK_HELD] = "in net VM",
		[HELPER_NET_UPLINK_UNREAD] = "PCI devices unread",
		[HELPER_NET_UPLINK_HOST] = "host's",
		[HELPER_NET_UPLINK_NO_STUB] = "no pci-stub",
		[HELPER_NET_UPLINK_GROUP] = "IOMMU group shared",
		[HELPER_NET_UPLINK_NO_GROUP] = "no IOMMU group",
		[HELPER_NET_UPLINK_NOT_HELD] = "not held",
		[HELPER_NET_UPLINK_UNLISTED] = "not listed",
		[HELPER_NET_UPLINK_REFUSED] = "excluded",
		[HELPER_NET_UPLINK_IMPOSSIBLE] = "kernel cannot pass it",
		[HELPER_NET_UPLINK_UNMEASURED] = "not measured",
		[HELPER_NET_UPLINK_GATE] = "failed DMA checks",
		[HELPER_NET_UPLINK_ROM] = "ROM not approved",
		[HELPER_NET_UPLINK_NOT] = "held, not given",
		[HELPER_NET_UPLINK_MEASURING] = "measuring",
	};

	return (why <= HELPER_NET_UPLINK_MAX ? w[why] : NULL);
}

const char *
gpu_usb_words(uint32_t usb)
{
	static const char *const	w[HELPER_USB_MAX + 1] = {
		[HELPER_USB_UNSET] = "not decided yet",
		[HELPER_USB_OFF] = "off",
		[HELPER_USB_GROUP] = "IOMMU group shared",
		[HELPER_USB_NO_GROUP] = "no IOMMU group",
		[HELPER_USB_BOOT] = "USB device at boot",
		[HELPER_USB_GATE] = "failed DMA checks",
		[HELPER_USB_DEVVM] = "in dev.vm",
	};

	return (usb <= HELPER_USB_MAX ? w[usb] : NULL);
}

/* Function f as NET_STATUS carries it: address, ids, class. */
static void
net_fn_card(const struct gpu_fn *f, struct helper_net_card *c)
{
	memset(c, 0, sizeof(*c));
	(void)strlcpy(c->name, f->addr, sizeof(c->name));
	c->vendor = (uint16_t)f->vendor;
	c->device = (uint16_t)f->device;
	c->cls = f->cls;
}

uint32_t
dev_net_trunk(const struct dev_box *box, const char *fns,
    struct helper_net_card *c, uint32_t *at)
{
	struct vfio_place	p[VFIO_FN_MAX];
	size_t			k;
	uint32_t		n = 0;
	int			np, i;

	if (fns == NULL || fns[0] == '\0' ||
	    vfio_place(fns, p, &np) != NULL)
		return (0);
	for (i = 0; i < np; i++)
		for (k = 0; k < box->n; k++)
			if (strcmp(box->fn[k].addr, p[i].addr) == 0 &&
			    gpu_is_net(&box->fn[k])) {
				net_fn_card(&box->fn[k], &c[n]);
				at[n++] = VFIO_PLACE_AT(&p[i]);
				break;
			}
	return (n);
}

void
dev_net_card(const struct dev_box *box, size_t g, int with,
    struct helper_net_card *c)
{
	const struct gpu_fn	*f = &box->fn[box->g[g].fi];

	net_fn_card(f, c);
	if (with >= 0) {
		(void)strlcpy(c->with, box->fn[with].addr, sizeof(c->with));
		c->with_cls = box->fn[with].cls;
	}
}

/* Why a card is where it is: GROUP's with what it shares the group with. */
static void
gpu_net_why(char *buf, size_t len, uint32_t why,
    const struct helper_net_card *c)
{
	const char	*w = gpu_net_words(why);

	if (why == HELPER_NET_UPLINK_GROUP && c->with[0] != '\0')
		(void)snprintf(buf, len, "%s with %s %s", w, c->with,
		    gpu_kind(c->with_cls));
	else
		(void)snprintf(buf, len, "%s", w != NULL ? w : "?");
}

void
gpu_net_line(char *buf, size_t len, uint32_t why,
    const struct helper_net_card *c)
{
	char	w[128];

	gpu_net_why(w, sizeof(w), why, c);
	(void)snprintf(buf, len, "%s %04x:%04x: %s", c->name, c->vendor,
	    c->device, w);
}

/* An F5 value of a card: head, its address and why, then more; no ids. */
static void
gpu_net_f5(char *buf, size_t len, const char *head, uint32_t why,
    const struct helper_net_card *c, const char *more)
{
	char	w[128];

	gpu_net_why(w, sizeof(w), why, c);
	(void)snprintf(buf, len, "%s%s %s%s", head, c->name, w, more);
}

void
gpu_net_f5_off(const struct helper_net_status *s, char *buf, size_t len)
{
	if (s->uplink == HELPER_NET_UPLINK_UNREAD)
		(void)snprintf(buf, len, "off: %s", gpu_net_words(s->uplink));
	else if (s->up.name[0] == '\0' || gpu_net_words(s->uplink) == NULL)
		(void)snprintf(buf, len, "off: no network card");
	else
		gpu_net_f5(buf, len, "off: ", s->uplink, &s->up, "");
}

void
gpu_net_f5_wifi(const struct helper_net_status *s, char *buf, size_t len)
{
	if (s->wifi == 0)
		(void)snprintf(buf, len, "no card");
	else if (s->wifi == HELPER_NET_UPLINK_UNREAD)
		(void)snprintf(buf, len, "unknown: %s", gpu_net_words(s->wifi));
	else if (s->wifi != HELPER_NET_UPLINK_HELD)
		gpu_net_f5(buf, len, "", s->wifi, &s->wifi_card, "");
	else if (s->trunk == HELPER_NET_TRUNK_READY)
		gpu_net_f5(buf, len, "", s->wifi, &s->wifi_card, ", no driver");
	else
		(void)snprintf(buf, len, "starting");
}

int
dev_box_here(struct dev_box *box, size_t g, int on)
{
	struct dev_one	*o;
	int		 s = gpu_path_slot(GPU_VFIO);

	if (g >= box->ng)
		return (-1);
	o = &box->g[g];
	if (!on) {
		if (o->row[s] == gpu_row_here)
			o->row[s] = o->release;
		o->release = NULL;
		return (0);
	}
	if (!dev_box_measurable(box, g))
		return (-1);
	if (o->row[s] != gpu_row_here) {
		o->release = o->row[s];
		o->row[s] = gpu_row_here;
	}
	return (0);
}

int
dev_box_is_here(const struct dev_box *box, size_t g)
{
	return (g < box->ng &&
	    box->g[g].row[gpu_path_slot(GPU_VFIO)] == gpu_row_here);
}

void
dev_box_free(struct dev_box *box)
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
gpu_allowed(const struct dev_one *g, uint8_t p)
{
	int			 s = gpu_path_slot(p);
	const struct gpu_row	*r = s >= 0 ? g->row[s] : NULL;

	return (r != NULL && r->state == GPU_ALLOWED ? r : NULL);
}

const char *
gpu_fw_family(const struct dev_box *box, size_t g)
{
	const struct gpu_row	*r;

	if (g >= box->ng)
		return (NULL);
	r = gpu_allowed(&box->g[g], GPU_VFIO);
	return (r != NULL ? r->fw : NULL);
}

/* The named GPU: given whole, or why not (pick->fell). */
static void
gpu_tree_named(const struct dev_box *box, const char *name,
    const struct gpu_attach *at, struct gpu_pick *pick)
{
	const struct dev_one	*g = NULL;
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
	if (!dev_box_usable(box, (size_t)(g - box->g))) {
		pick->fell = GPU_FELL_NO_BOX;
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
		pick->gpu = box->fn[g->fi].addr;
	}
}

int
gpu_dmar_flags(const char *sysroot)
{
	char	path[PATH_MAX];
	uint8_t	hdr[38];
	ssize_t	n;
	int	fd;

	if (snprintf(path, sizeof(path), "%s/firmware/acpi/tables/DMAR",
	    sysroot) >= (int)sizeof(path) ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) == -1)
		return (-1);
	n = pread(fd, hdr, sizeof(hdr), 0);
	(void)close(fd);
	if (n != (ssize_t)sizeof(hdr) || memcmp(hdr, "DMAR", 4) != 0)
		return (-1);
	return (hdr[37]);
}

int
gpu_name(const struct dev_box *box, int role)
{
	size_t	g;

	if (role == GPU_ROLE_GFX)
		return (-1);
	for (g = 0; g < box->ng; g++)
		if (dev_box_usable(box, g) && box->g[g].hand == GPU_HAND_READY &&
		    gpu_role_of(&box->fn[box->g[g].fi]) == role)
			return ((int)g);
	return (-1);
}

void
gpu_tree(const struct dev_box *box, const struct gpu_vm *vm,
    const struct gpu_attach *at, struct gpu_pick *pick)
{
	const struct dev_one	*disp = NULL;
	size_t			 i;

	memset(pick, 0, sizeof(*pick));
	pick->path = GPU_NONE;
	/* No display GPU: its NICs still (dev_box_usable). */
	if (!dev_box_shares(box) && box->box != GPU_BOX_NO_DISPLAY) {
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
	if (vm->nctx && (pick->row = gpu_allowed(disp, GPU_NCTX)) != NULL) {
		pick->path = GPU_NCTX;
		return;
	}
	/*
	 * Venus only in the gfx VM, never in dom0 (dom0 draws with the
	 * CPU alone), and only where a gfx VM starts
	 * (gpu_gfxvm_allowed): never on byol's shared box, so no slot to
	 * fall from there.
	 */
	if (gpu_gfxvm_allowed(box)) {
		pick->row = gpu_allowed(disp, GPU_GFXVM);
		if (vm->gfxvm) {
			pick->path = GPU_GFXVM;
			return;
		}
		if (pick->fell == 0)
			pick->fell = GPU_FELL_GFXVM;
	}
	pick->row = NULL;
}

int
gpu_gfxvm_allowed(const struct dev_box *box)
{
	size_t	i;

	if (box->box != GPU_BOX_READ)
		return (0);
	for (i = 0; i < box->ng; i++)
		if ((int)box->g[i].fi == box->disp)
			return (gpu_allowed(&box->g[i], GPU_GFXVM) != NULL);
	return (0);
}

/*
 * The config reader: one bridge's config space, size bytes (256 or
 * 4096), each dword pread once into buf the first time it is needed, so
 * the device cannot change a value under the walk.  Nothing indexes buf
 * but cfg_u32.
 */
#define CFG_MAX		4096
#define CFG_STD_TTL	48		/* the kernel's PCI_FIND_CAP_TTL */
#define CFG_EXT_TTL	((CFG_MAX - 256) / 8)
#define CFG_STATUS	0x06
#define CFG_STATUS_CAP	0x0010			/* a capability list */
#define CFG_CAP_PTR	0x34
#define CFG_CAP_PCIE	0x10
#define CFG_CAP_SHPC	0x0c
#define CFG_PCIE_FLAGS	0x02
#define CFG_PCIE_SLOT	0x0100			/* Slot Implemented */
#define CFG_PCIE_SLTCAP	0x14
#define CFG_SLTCAP_HPC	0x00000040		/* Hot-Plug Capable */
#define CFG_EXT_VSEC	0x000b
#define CFG_VSEC_HDR	0x04
#define CFG_VSEC_TBT	0x1234
#define CFG_EXT_ATS	0x000f
#define CFG_ATS_CTL	0x06
#define CFG_ATS_ENABLE	0x8000

struct gpu_cfg {
	int		fd;
	size_t		size;
	size_t		reads;
	uint32_t	got[CFG_MAX / 4 / 32];	/* bit: that dword read */
	uint32_t	dw[CFG_MAX / 4];
};

/* The dword holding off, read once; -1 past the config or short. */
static int
cfg_dword(struct gpu_cfg *c, size_t off, uint32_t *v)
{
	size_t	i = off / 4;

	if (off >= c->size || off > c->size - 4)
		return (-1);
	if (!(c->got[i / 32] & (1U << (i % 32)))) {
		if (pread(c->fd, &c->dw[i], 4, (off_t)(i * 4)) != 4)
			return (-1);
		/* Config space is little-endian. */
		c->dw[i] = le32toh(c->dw[i]);
		c->got[i / 32] |= 1U << (i % 32);
		c->reads++;
	}
	*v = c->dw[i];
	return (0);
}

/* width bytes (1, 2 or 4) at off, inside one dword; -1 past the end. */
static int
cfg_read(struct gpu_cfg *c, size_t off, size_t width, uint32_t *v)
{
	uint32_t	d;

	if ((off % 4) + width > 4 || cfg_dword(c, off & ~(size_t)3, &d) != 0)
		return (-1);
	d >>= 8 * (off % 4);
	*v = width == 4 ? d : d & ((1U << (8 * width)) - 1);
	return (0);
}

/* The standard capabilities: hot-plug slot, SHPC.  -1 on a bad list. */
static int
cfg_std(struct gpu_cfg *c, uint8_t *out)
{
	uint32_t	v, id, ptr, fl, slt;
	uint8_t		seen[256 / 8];
	int		ttl;

	memset(seen, 0, sizeof(seen));
	if (cfg_read(c, CFG_STATUS, 2, &v) != 0)
		return (-1);
	if (!(v & CFG_STATUS_CAP))
		return (0);
	if (cfg_read(c, CFG_CAP_PTR, 1, &ptr) != 0)
		return (-1);
	for (ttl = 0; ptr != 0; ttl++) {
		if (ttl == CFG_STD_TTL || ptr < 0x40 || ptr % 4 != 0 ||
		    ptr >= 256 || (seen[ptr / 8] & (1U << (ptr % 8))))
			return (-1);
		seen[ptr / 8] |= 1U << (ptr % 8);
		if (cfg_read(c, ptr, 1, &id) != 0)
			return (-1);
		if (id == CFG_CAP_SHPC)
			*out |= GPU_CFG_SHPC;
		if (id == CFG_CAP_PCIE) {
			if (cfg_read(c, ptr + CFG_PCIE_FLAGS, 2, &fl) != 0 ||
			    cfg_read(c, ptr + CFG_PCIE_SLTCAP, 4, &slt) != 0)
				return (-1);
			if ((fl & CFG_PCIE_SLOT) && (slt & CFG_SLTCAP_HPC))
				*out |= GPU_CFG_HOTPLUG;
		}
		if (cfg_read(c, ptr + 1, 1, &ptr) != 0)
			return (-1);
	}
	return (0);
}

/* The extended capabilities: the Thunderbolt VSEC, ATS.  -1 on a bad list. */
static int
cfg_ext(struct gpu_cfg *c, uint8_t *out)
{
	uint32_t	h, vh, off = 0x100;
	uint8_t		seen[CFG_MAX / 4 / 8];
	int		ttl;

	memset(seen, 0, sizeof(seen));
	if (c->size < CFG_MAX)
		return (0);
	for (ttl = 0; ; ttl++) {
		if (ttl == CFG_EXT_TTL || off < 0x100 || off % 4 != 0 ||
		    off >= c->size || (seen[off / 32] & (1U << (off / 4 % 8))))
			return (-1);
		seen[off / 32] |= 1U << (off / 4 % 8);
		if (cfg_read(c, off, 4, &h) != 0)
			return (-1);
		if (h == 0 || h == 0xffffffff)
			return (0);	/* no extended capabilities */
		if ((h & 0xffff) == CFG_EXT_VSEC) {
			if (cfg_read(c, off + CFG_VSEC_HDR, 4, &vh) != 0)
				return (-1);
			if ((vh & 0xffff) == CFG_VSEC_TBT)
				*out |= GPU_CFG_TBT;
		}
		if ((h & 0xffff) == CFG_EXT_ATS) {
			if (cfg_read(c, off + CFG_ATS_CTL, 2, &vh) != 0)
				return (-1);
			*out |= GPU_CFG_ATS;
			if (vh & CFG_ATS_ENABLE)
				*out |= GPU_CFG_ATS_ON;
		}
		if ((off = h >> 20) == 0)
			return (0);
	}
}

uint8_t
gpu_cfg_bridge(const char *path, size_t *reads)
{
	struct gpu_cfg	*c;
	struct stat	 st;
	uint8_t		 out = 0;

	if ((c = calloc(1, sizeof(*c))) == NULL)
		return (GPU_CFG_BAD);
	if ((c->fd = open(path, O_RDONLY | O_CLOEXEC)) < 0 ||
	    fstat(c->fd, &st) != 0 ||
	    (st.st_size != 256 && st.st_size != CFG_MAX))
		out = GPU_CFG_BAD;
	else {
		c->size = (size_t)st.st_size;
		if (cfg_std(c, &out) != 0 || cfg_ext(c, &out) != 0)
			out |= GPU_CFG_BAD;
	}
	if (c->fd >= 0)
		(void)close(c->fd);
	if (reads != NULL)
		*reads = c->reads;
	free(c);
	return (out);
}

int
gpu_cmdline_noats(const char *cmdline)
{
	char	 line[4096], *w, *o, *sw, *so;
	FILE	*f;
	int	 hit = 0;

	if (cmdline == NULL || (f = fopen(cmdline, "re")) == NULL)
		return (0);
	if (fgets(line, sizeof(line), f) == NULL)
		line[0] = '\0';
	(void)fclose(f);
	for (w = strtok_r(line, " \t\n\v\f\r", &sw); w != NULL && !hit;
	    w = strtok_r(NULL, " \t\n\v\f\r", &sw)) {
		/* A quoted word is not split here as the kernel would: none. */
		if (strncmp(w, "pci=", 4) != 0 || strchr(w, '"') != NULL)
			continue;
		for (o = strtok_r(w + 4, ",", &so); o != NULL && !hit;
		    o = strtok_r(NULL, ",", &so))
			hit = strncmp(o, GPU_CMDLINE_NOATS,
			    strlen(GPU_CMDLINE_NOATS)) == 0;
	}
	return (hit);
}

/* Whether some interrupt chip under sysroot remaps: its name is IR-*. */
static int
gpu_irq_remap(const char *sysroot)
{
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX], v[64];
	int		 hit = 0;

	if (snprintf(dir, sizeof(dir), "%s/kernel/irq", sysroot) >=
	    (int)sizeof(dir) || (d = opendir(dir)) == NULL)
		return (0);
	while (!hit && (de = readdir(d)) != NULL) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9' ||
		    snprintf(dir, sizeof(dir), "%s/kernel/irq/%s", sysroot,
		    de->d_name) >= (int)sizeof(dir))
			continue;
		hit = sys_line(dir, "chip_name", v, sizeof(v)) == 0 &&
		    strncmp(v, "IR-", 3) == 0;
	}
	(void)closedir(d);
	return (hit);
}

/*
 * Whether the IOMMU under sysroot is AMD-Vi, an ivhd unit, or cannot be
 * told: then remapping is proven at attach, never passed here.
 */
static int
gpu_amd_vi(const char *sysroot)
{
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX];
	int		 hit = 0;

	if (snprintf(dir, sizeof(dir), "%s/class/iommu", sysroot) >=
	    (int)sizeof(dir) || (d = opendir(dir)) == NULL)
		return (1);
	while (!hit && (de = readdir(d)) != NULL)
		hit = strncmp(de->d_name, "ivhd", 4) == 0;
	(void)closedir(d);
	return (hit);
}

/* Whether group g has a direct region, or cannot be read: 1 or 0. */
static int
gpu_group_direct(const char *sysroot, int g)
{
	char	 p[PATH_MAX], line[128], type[32];
	FILE	*f;
	int	 hit = 0;

	if (g < 0 || snprintf(p, sizeof(p),
	    "%s/kernel/iommu_groups/%d/reserved_regions", sysroot, g) >=
	    (int)sizeof(p) || (f = fopen(p, "re")) == NULL)
		return (1);
	while (!hit && fgets(line, sizeof(line), f) != NULL)
		hit = sscanf(line, "%*s %*s %31s", type) == 1 &&
		    strncmp(type, "direct", 6) == 0;
	if (ferror(f))
		hit = 1;
	(void)fclose(f);
	return (hit);
}

/* Group grp's members now into fa: mem_bad when unread or past the max. */
static void
gpu_members(const char *sysroot, int grp, struct gpu_facts *fa)
{
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX];

	fa->nmem = 0;
	if (grp < 0 || snprintf(dir, sizeof(dir),
	    "%s/kernel/iommu_groups/%d/devices", sysroot, grp) >=
	    (int)sizeof(dir) || (d = opendir(dir)) == NULL) {
		fa->mem_bad = 1;
		return;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (fa->nmem == GPU_MEMBERS ||
		    strlen(de->d_name) >= sizeof(fa->mem[0])) {
			fa->mem_bad = 1;
			break;
		}
		(void)strlcpy(fa->mem[fa->nmem++], de->d_name,
		    sizeof(fa->mem[0]));
	}
	(void)closedir(d);
}

/* Whether f is in gf's IOMMU group, its class read, and not a port. */
static int
dev_group_fn(const struct gpu_fn *gf, const struct gpu_fn *f)
{
	return (gf->group >= 0 && f->group == gf->group && f->cls_ok &&
	    (f->cls >> 8) != PCI_CLASS_BRIDGE_PCI);
}

/*
 * Check 8's facts: the ATS capability of each of GPU g's card functions,
 * the card's slot's and the group's members that are not bridges, read
 * from config space before the hold, as the kernel enumerated them.
 */
static void
gpu_card_ats(const char *sysroot, const struct dev_box *box, size_t g,
    struct gpu_facts *fa)
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi], *f;
	char			 p[PATH_MAX];
	size_t			 j;

	for (j = 0; j < box->n; j++) {
		f = &box->fn[j];
		if (!dev_of_unit(box, g, j) && !dev_group_fn(gf, f))
			continue;
		fa->ats |= snprintf(p, sizeof(p),
		    "%s/bus/pci/devices/%s/config", sysroot, f->addr) >=
		    (int)sizeof(p) ? GPU_CFG_BAD : gpu_cfg_bridge(p, NULL) &
		    (GPU_CFG_ATS | GPU_CFG_BAD);
	}
}

void
dev_box_facts(const char *sysroot, const char *cmdline, struct dev_box *box)
{
	struct gpu_facts	*fa;
	struct gpu_bridge	*br;
	const struct gpu_fn	*f;
	char			 p[PATH_MAX];
	size_t			 i;
	int			 j;

	box->irq_remap = gpu_irq_remap(sysroot);
	box->amd_vi = gpu_amd_vi(sysroot);
	box->noats = gpu_cmdline_noats(cmdline);
	for (i = 0; i < box->ng; i++) {
		if ((int)box->g[i].fi == box->disp)
			continue;
		fa = &box->g[i].facts;
		memset(fa, 0, sizeof(*fa));
		f = &box->fn[box->g[i].fi];
		fa->direct = gpu_group_direct(sysroot, f->group);
		gpu_members(sysroot, f->group, fa);
		gpu_card_ats(sysroot, box, i, fa);
		if (f->parent == GPU_PARENT_UNKNOWN)
			fa->cfg |= GPU_CFG_BAD;	/* a path not walked */
		for (j = f->parent; j >= 0; j = box->fn[j].parent) {
			if (fa->nbr == GPU_BRIDGES) {
				fa->cfg |= GPU_CFG_BAD;
				break;
			}
			br = &fa->br[fa->nbr++];
			(void)strlcpy(br->addr, box->fn[j].addr,
			    sizeof(br->addr));
			br->vendor = box->fn[j].vendor;
			br->device = box->fn[j].device;
			br->cfg = snprintf(p, sizeof(p),
			    "%s/bus/pci/devices/%s/config", sysroot,
			    br->addr) >= (int)sizeof(p) ? GPU_CFG_BAD :
			    gpu_cfg_bridge(p, NULL);
			fa->cfg |= br->cfg;
			if ((br->cfg & GPU_CFG_TBT) &&
			    br->vendor == PCI_VENDOR_INTEL)
				box->g[i].where = GPU_EXTERNAL;
			if (box->fn[j].parent == GPU_PARENT_UNKNOWN)
				fa->cfg |= GPU_CFG_BAD;
		}
	}
}

int
dev_of_unit(const struct dev_box *box, size_t g, size_t j)
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi];
	const struct gpu_fn	*f = &box->fn[j];

	if (j == box->g[g].fi)
		return (1);
	if (gpu_role_of(gf) != GPU_ROLE_GUEST)
		return (dev_group_fn(gf, f));
	return (gpu_same_slot(gf->addr, f->addr) && !gpu_is_gpu(f) &&
	    gpu_is_card_fn(gf, f));
}

/*
 * fn[j] held now as expect says: pci-stub's override and no driver but
 * pci-stub; or, "ready", vfio-pci's override and vfio-pci bound.  Its
 * driver re-read.
 */
static int
gpu_held_now(const char *sysroot, const struct gpu_fn *fj, int expect)
{
	struct gpu_fn	f = *fj;
	char		dir[PATH_MAX], ov[32];

	gpu_driver(sysroot, f.addr, f.drv, sizeof(f.drv));
	if (expect != GPU_EXPECT_VFIO)
		return (gpu_is_held(sysroot, &f));
	return (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    f.addr) < (int)sizeof(dir) &&
	    sys_line(dir, "driver_override", ov, sizeof(ov)) == 0 &&
	    strcmp(ov, "vfio-pci") == 0 && strcmp(f.drv, "vfio-pci") == 0);
}

/* 1: the GPU and each function of its card held, as expected. */
static int
gpu_check_held(const char *sysroot, const struct dev_box *box, size_t g)
{
	size_t	j;

	for (j = 0; j < box->n; j++)
		if (dev_of_unit(box, g, j) && !gpu_held_now(sysroot,
		    &box->fn[j], box->g[g].expect))
			return (GPU_FAIL);
	return (GPU_PASS);
}

/* 2: its group translates addresses, strictly: DMA, not DMA-FQ. */
static int
gpu_check_translate(const char *sysroot, const struct dev_box *box,
    size_t g)
{
	char	dir[PATH_MAX], v[32];
	int	grp = box->fn[box->g[g].fi].group;

	if (grp < 0 || snprintf(dir, sizeof(dir), "%s/kernel/iommu_groups/%d",
	    sysroot, grp) >= (int)sizeof(dir) ||
	    sys_line(dir, "type", v, sizeof(v)) != 0)
		return (GPU_FAIL);
	return (strcmp(v, "DMA") == 0 ? GPU_PASS : GPU_FAIL);
}

/* 3: interrupts fenced: remapping live, unsafe interrupts not allowed. */
static int
gpu_check_irq(const char *sysroot, const struct dev_box *box, size_t g)
{
	char	dir[PATH_MAX], v[8];

	if (!box->irq_remap || snprintf(dir, sizeof(dir),
	    "%s/module/vfio_iommu_type1/parameters", sysroot) >=
	    (int)sizeof(dir) ||
	    sys_line(dir, "allow_unsafe_interrupts", v, sizeof(v)) != 0 ||
	    strcmp(v, "N") != 0)
		return (GPU_FAIL);
	/* On AMD-Vi one unit may not remap: the attach proves it. */
	return (box->amd_vi ? GPU_UNPROVEN : GPU_PASS);
}

/* 4: no direct region in its group, relaxable or not. */
static int
gpu_check_direct(const char *sysroot, const struct dev_box *box, size_t g)
{
	return (box->g[g].facts.direct ? GPU_FAIL : GPU_PASS);
}

const char *
gpu_flr(const char *sysroot, const char *addr)
{
	char		 dir[PATH_MAX], v[128], *w, *sv;
	const char	*word = NULL;

	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    addr) >= (int)sizeof(dir) ||
	    sys_line(dir, "reset_method", v, sizeof(v)) != 0)
		return (NULL);
	for (w = strtok_r(v, " ", &sv); w != NULL;
	    w = strtok_r(NULL, " ", &sv))
		if (strcmp(w, "flr") == 0)
			return ("flr");
		else if (word == NULL && strcmp(w, "af_flr") == 0)
			word = "af_flr";
	return (word);
}

/*
 * 5: reset on its own, by the kind gpu_gate decided (dev_unit_reset).
 * FLR, or an xHCI's HCRST: passed.  Else the bus: none on a root bus,
 * none on a bus shared with another function; otherwise unproven until
 * the kernel's hot-reset probe answers.
 */
static int
gpu_check_reset(const char *sysroot, const struct dev_box *box, size_t g)
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi];
	size_t			 j;

	if (box->g[g].reset != GPU_RESET_BUS)
		return (GPU_PASS);
	if (gf->parent < 0)	/* a root bus, or a bus not found */
		return (GPU_FAIL);
	for (j = 0; j < box->n; j++)
		if ((box->fn[j].parent == gf->parent ||
		    box->fn[j].parent == GPU_PARENT_UNKNOWN) &&
		    !dev_of_unit(box, g, j))
			return (GPU_FAIL);
	return (GPU_UNPROVEN);
}

/* 6: fixed in place: not removable, no hot-plug or Thunderbolt bridge. */
static int
gpu_check_fixed(const char *sysroot, const struct dev_box *box, size_t g)
{
	return (box->g[g].where == GPU_EXTERNAL || box->g[g].facts.cfg != 0 ?
	    GPU_FAIL : GPU_PASS);
}

/* Whether fn[j] may share GPU g's group: its card held, or a port. */
static int
gpu_group_ok(const char *sysroot, const struct dev_box *box, size_t g,
    size_t j)
{
	const struct gpu_fn	*f = &box->fn[j];
	char			 drv[NAME_MAX + 1];

	if (dev_of_unit(box, g, j))
		return (gpu_held_now(sysroot, f, box->g[g].expect));
	if (!f->cls_ok || (f->cls >> 8) != PCI_CLASS_BRIDGE_PCI)
		return (0);
	gpu_driver(sysroot, f->addr, drv, sizeof(drv));
	return (drv[0] == '\0' || strcmp(drv, "pcieport") == 0);
}

/* Whether name is one of fa's members at boot. */
static int
gpu_was_member(const struct gpu_facts *fa, const char *name)
{
	size_t	i;

	for (i = 0; i < fa->nmem; i++)
		if (strcmp(fa->mem[i], name) == 0)
			return (1);
	return (0);
}

/*
 * Check 7's compare: GPU g's group number, its group's members as a set,
 * the bridges on its path and each one's ids, read again and held to
 * boot's.  0 the same; -1 with the item, at boot and now, in why.
 */
static int
gpu_topology(const char *sysroot, const struct dev_box *box, size_t g,
    char *why, size_t len)
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi];
	const struct gpu_facts	*fa = &box->g[g].facts;
	const struct gpu_bridge	*br;
	struct dirent		*de;
	DIR			*d;
	char			 dir[PATH_MAX], real[PATH_MAX], v[32];
	char			*c, *sv, *path[GPU_BRIDGES + 2];
	unsigned long		 vend, dev;
	size_t			 n = 0, i, now = 0;
	int			 grp;

	why[0] = '\0';
	/* No group, or past what boot kept: check 7's own, "shared". */
	if (gf->group < 0 || fa->mem_bad)
		return (0);
	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    gf->addr) >= (int)sizeof(dir))
		return (-1);
	if ((grp = gpu_group(dir)) != gf->group) {
		(void)snprintf(why, len, "its group: %d at boot, %d now",
		    gf->group, grp);
		return (-1);
	}
	(void)snprintf(dir, sizeof(dir), "%s/kernel/iommu_groups/%d/devices",
	    sysroot, grp);
	if ((d = opendir(dir)) == NULL) {
		(void)snprintf(why, len, "its group's members: unread");
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		now++;
		if (!gpu_was_member(fa, de->d_name)) {
			(void)snprintf(why, len, "its group: %.32s added since "
			    "boot", de->d_name);
			(void)closedir(d);
			return (-1);
		}
	}
	(void)closedir(d);
	if (now != fa->nmem) {
		(void)snprintf(why, len, "its group: %zu members at boot, %zu "
		    "now", fa->nmem, now);
		return (-1);
	}
	/* The path: each PCI address above the GPU's, the root port first. */
	(void)snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot,
	    gf->addr);
	if (realpath(dir, real) == NULL) {
		(void)snprintf(why, len, "its path: unread");
		return (-1);
	}
	/*
	 * Counted from the last root bus, as gpu_parent stops there: a VMD
	 * domain's pciDDDDD:BB sits under a function of the host's.
	 */
	for (c = strtok_r(real, "/", &sv); c != NULL;
	    c = strtok_r(NULL, "/", &sv))
		if (strncmp(c, "pci", 3) == 0 &&
		    isxdigit((unsigned char)c[3]) && strchr(c, ':') != NULL)
			n = 0;
		else if (gpu_addr_ok(c) && n < GPU_BRIDGES + 2)
			path[n++] = c;
	if (n == 0 || n - 1 != fa->nbr) {
		(void)snprintf(why, len, "its path: %zu bridges at boot, %zu "
		    "now", fa->nbr, n > 0 ? n - 1 : 0);
		return (-1);
	}
	for (i = 0; i < fa->nbr; i++) {
		br = &fa->br[i];
		if (strcmp(path[n - 2 - i], br->addr) != 0) {
			(void)snprintf(why, len, "its path: %s at boot, %s now",
			    br->addr, path[n - 2 - i]);
			return (-1);
		}
		(void)snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s",
		    sysroot, br->addr);
		vend = sys_line(dir, "vendor", v, sizeof(v)) == 0 ?
		    strtoul(v, NULL, 16) : ~0UL;
		dev = sys_line(dir, "device", v, sizeof(v)) == 0 ?
		    strtoul(v, NULL, 16) : ~0UL;
		if (vend != br->vendor || dev != br->device) {
			(void)snprintf(why, len, "bridge %s: %04x:%04x at "
			    "boot, %04lx:%04lx now", br->addr, br->vendor,
			    br->device, vend, dev);
			return (-1);
		}
	}
	return (0);
}

/*
 * Whether fn[j], in GPU g's slot, may stay another's: g on the root bus,
 * where a slot is the chipset's and no card's, fn[j] not of its unit and
 * in an IOMMU group of its own.  The kernel groups a slot's functions
 * together unless ACS keeps each from reaching the others
 * (pci_device_group): the xHCI beside a CNVi Wi-Fi at 00:14.3.  On a
 * card, its functions reach each other inside it: never.
 */
static int
gpu_slot_apart(const struct dev_box *box, size_t g, size_t j)
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi];
	const struct gpu_fn	*f = &box->fn[j];

	return (gf->parent == GPU_PARENT_ROOT && !dev_of_unit(box, g, j) &&
	    gf->group >= 0 && f->group >= 0 && f->group != gf->group);
}

/*
 * 7: a clean group and slot, the same as at boot: the topology's
 * compare (gpu_gate's, in why7), then each member of its group its
 * card's, held, or a port; each function in its slot its card's, held,
 * or in a group of its own (gpu_slot_apart).
 */
static int
gpu_check_group(const char *sysroot, const struct dev_box *box, size_t g)
{
	const struct gpu_fn	*gf = &box->fn[box->g[g].fi];
	struct dirent		*de;
	DIR			*d;
	char			 dir[PATH_MAX];
	size_t			 j;
	int			 ok = 1, any = 0;

	if (box->g[g].why7 == GPU_WHY7_TOPOLOGY || box->g[g].facts.mem_bad)
		return (GPU_FAIL);
	for (j = 0; j < box->n && ok; j++)
		if (gpu_same_slot(gf->addr, box->fn[j].addr))
			ok = gpu_slot_apart(box, g, j) ||
			    (dev_of_unit(box, g, j) &&
			    gpu_held_now(sysroot, &box->fn[j],
			    box->g[g].expect));
	if (!ok || gf->group < 0 || snprintf(dir, sizeof(dir),
	    "%s/kernel/iommu_groups/%d/devices", sysroot, gf->group) >=
	    (int)sizeof(dir) || (d = opendir(dir)) == NULL)
		return (GPU_FAIL);
	while (ok && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		any = 1;
		for (j = 0; j < box->n &&
		    strcmp(box->fn[j].addr, de->d_name) != 0; j++)
			;
		ok = j < box->n && gpu_group_ok(sysroot, box, g, j);
	}
	(void)closedir(d);
	return (ok && any ? GPU_PASS : GPU_FAIL);
}

/*
 * 8: no ATS, decided at boot: the line says noats, or no card function
 * has the capability (its config space read before the hold).  One that
 * did not read fails.
 */
static int
gpu_check_ats(const char *sysroot, const struct dev_box *box, size_t g)
{
	return (box->noats || box->g[g].facts.ats == 0 ? GPU_PASS : GPU_FAIL);
}

const struct gpu_check	gpu_checks[] = {
	{ GPU_GATE_HELD, "not held by pci-stub", NULL, gpu_check_held },
	{ GPU_GATE_TRANSLATE, "IOMMU group: not DMA strict", NULL,
	    gpu_check_translate },
	{ GPU_GATE_IRQ, "interrupts not fenced", "remapping: checked at "
	    "attach", gpu_check_irq },
	{ GPU_GATE_DIRECT, "IOMMU group: direct region", NULL,
	    gpu_check_direct },
	{ GPU_GATE_RESET, "reset: none of own", "reset not proven: bus only",
	    gpu_check_reset },
	{ GPU_GATE_FIXED, "path: removable, hot-plug or Thunderbolt",
	    NULL, gpu_check_fixed },
	{ GPU_GATE_GROUP, "IOMMU group or slot: shared", NULL,
	    gpu_check_group },
	{ GPU_GATE_ATS, "ATS capable", NULL, gpu_check_ats },
};
const size_t	gpu_nchecks = NITEMS(gpu_checks);

void
gpu_gate(const char *sysroot, struct dev_box *box, size_t g, int expect)
{
	struct dev_one	*o = &box->g[g];
	size_t		 i;
	int		 r;

	/* What holds for the boot stays failed: "left on vfio-pci". */
	o->fails = o->boot_fails;
	o->unproven = 0;
	o->first = 0;
	o->expect = (uint8_t)expect;
	o->why7 = gpu_topology(sysroot, box, g, o->topo, sizeof(o->topo)) ==
	    0 ? GPU_WHY7_NONE : GPU_WHY7_TOPOLOGY;
	o->reset = (uint8_t)dev_unit_reset(sysroot, box, g);
	for (i = 0; i < gpu_nchecks; i++) {
		r = gpu_checks[i].fn(sysroot, box, g);
		if (r == GPU_UNPROVEN)
			o->unproven |= 1U << gpu_checks[i].code;
		else if (r != GPU_PASS)
			o->fails |= 1U << gpu_checks[i].code;
	}
	if ((o->fails & (1U << GPU_GATE_GROUP)) && o->why7 == GPU_WHY7_NONE)
		o->why7 = GPU_WHY7_SHARED;
	for (i = 1; i <= GPU_GATE_ATS && o->first == 0; i++)
		if (o->fails & (1U << i))
			o->first = (uint8_t)i;
}

const char *
gpu_check_words(uint8_t code, uint8_t why7)
{
	size_t	i;

	if (code == GPU_GATE_GROUP && why7 == GPU_WHY7_TOPOLOGY)
		return ("topology changed since boot");
	for (i = 0; i < gpu_nchecks; i++)
		if (gpu_checks[i].code == code)
			return (gpu_checks[i].words);
	return ("?");
}

uint32_t
gpu_gate_alert(const struct dev_box *box, size_t g)
{
	const struct dev_one	*o = &box->g[g];
	const struct gpu_row	*r = o->row[gpu_path_slot(GPU_VFIO)];

	if (o->first == 0 || o->first == GPU_GATE_NOT_RUN || r == NULL ||
	    r->state != GPU_ALLOWED)
		return (0);
	return (ALERT_GPU_CHECK(o->first));
}

void
dev_box_rows_by_id(struct dev_box *box)
{
	struct gpu_fn	*f;
	size_t		 i;
	int		 with;

	for (i = 0; i < box->ng; i++) {
		f = &box->fn[box->g[i].fi];
		if ((int)box->g[i].fi != box->disp)
			f->drv[0] = '\0';
		if (gpu_is_net(f))
			f->held = dev_net_alone(box, i, &with);
	}
	dev_box_rows(box);
}

/* The path bits of row slot s of a helper_gpu (NCTX, GFXVM, VFIO). */
static const uint8_t	status_path[HELPER_GPU_PATHS] = {
	GPU_NCTX, GPU_GFXVM, GPU_VFIO
};

uint32_t
gpu_vmm_path(const struct gpu_pick *pick, const char *vm, int shared,
    const char **path, char *line, size_t len)
{
	int	slot;

	*path = "none";
	line[0] = '\0';
	if (pick->path == GPU_NONE) {
		if (pick->fell != GPU_FELL_GFXVM)
			return (0);
		(void)snprintf(line, len, "gpu: %s: no slot in the gfx VM; "
		    "no GPU given", vm);
		return (ALERT_GPU_NOT_GIVEN);
	}
	if (pick->path == GPU_NCTX || pick->path == GPU_GFXVM) {
		if (shared) {
			*path = pick->path == GPU_NCTX ? "nctx" : "venus";
			return (0);
		}
		(void)snprintf(line, len, "gpu: %s: %s is off, the shared "
		    "paths off; no GPU given", vm,
		    gpu_path_words((size_t)gpu_path_slot(pick->path)));
		return (ALERT_GPU_SHARED_OFF);
	}
	if (pick->path == GPU_VFIO) {
		/* -G none: the VMM takes the GPU by -C and -V. */
		(void)snprintf(line, len, "gpu: %s: the whole GPU %s", vm,
		    pick->gpu != NULL ? pick->gpu : "?");
		return (0);
	}
	if ((slot = gpu_path_slot(pick->path)) < 0)
		(void)snprintf(line, len, "gpu: %s: path %#x unknown; no GPU "
		    "given", vm, (unsigned)pick->path);
	else
		(void)snprintf(line, len, "gpu: %s: %s is not given to a VM; "
		    "no GPU given", vm, gpu_path_words((size_t)slot));
	return (ALERT_GPU_NOT_GIVEN);
}

/* The paths some VM could get on GPU g: the tree, asked for all. */
static uint8_t
gpu_status_paths(const struct dev_box *box, size_t g)
{
	struct gpu_vm	vm;
	struct gpu_pick	pk;
	uint8_t		paths = 0;

	if ((int)box->g[g].fi == box->disp) {
		vm.gpu = NULL;
		vm.nctx = 1;
		vm.gfxvm = 0;
		gpu_tree(box, &vm, NULL, &pk);
		paths |= pk.path;
		/*
		 * A guest with no native context, a slot of the gfx VM free:
		 * gpu_tree gives none where no gfx VM starts (byol's shared
		 * box).
		 */
		vm.nctx = 0;
		vm.gfxvm = 1;
		gpu_tree(box, &vm, NULL, &pk);
		paths |= pk.path;
	} else {
		vm.gpu = box->fn[box->g[g].fi].addr;
		vm.nctx = 0;
		vm.gfxvm = 0;
		gpu_tree(box, &vm, NULL, &pk);
		if (pk.path == GPU_VFIO)
			paths |= GPU_VFIO;
	}
	return (paths);
}

void
gpu_status_pack(const struct dev_box *box, const int *trunk, size_t n,
    int measuring, struct helper_gpu_status *s)
{
	struct helper_gpu	*h;
	const struct dev_one	*o;
	const struct gpu_fn	*f;
	size_t			 i, p;
	int			 slot, with;

	memset(s, 0, sizeof(*s));
	s->box = (uint32_t)box->box;
	s->more = (uint32_t)(box->more < HELPER_GPU_MORE ? box->more :
	    HELPER_GPU_MORE);
	for (i = 0; i < box->ng && i < HELPER_GPUS; i++) {
		o = &box->g[i];
		f = &box->fn[o->fi];
		h = &s->g[s->n++];
		(void)strlcpy(h->addr, f->addr, sizeof(h->addr));
		h->vendor = (uint16_t)f->vendor;
		h->device = (uint16_t)f->device;
		h->cls = (uint8_t)(f->cls >> 16);
		h->net = gpu_is_net(f) ? (uint8_t)dev_net_state(box, trunk, n,
		    measuring, i, &with) : 0;
		h->wifi = net_unwired(f);
		h->usb = o->where == GPU_USB ? (o->usb != 0 ? o->usb :
		    HELPER_USB_UNSET) : 0;
		h->where = o->where;
		h->held = f->held ? 1 : 0;
		h->first = o->first;
		h->paths = gpu_status_paths(box, i);
		for (p = 0; p < HELPER_GPU_PATHS; p++) {
			slot = gpu_path_slot(status_path[p]);
			h->row[p] = o->row[slot] != NULL ?
			    (uint16_t)(o->row[slot] - gpu_rows) : GPU_ROW_NONE;
		}
		h->fails = o->fails & GPU_CHECKS;
		h->unproven = o->unproven & GPU_CHECKS;
		(void)strlcpy(h->drv, f->drv, sizeof(h->drv));
		h->hand = o->hand;
		h->hand_why = o->hand_why;
		h->hand_check = o->hand_check;
		h->rom_src = (uint8_t)o->rom.src;
		h->proven = o->hand_at.proven & GPU_CHECKS;
		h->refused = o->hand_at.refused & GPU_CHECKS;
		h->rom_kib = (uint32_t)(o->rom.watched >> 10);
		h->bar_kib = (uint32_t)(o->rom_bar >> 10);
		(void)strlcpy(h->user, o->user, sizeof(h->user));
	}
}

void
gpu_status_ats(const char *sysroot, struct dev_box *box, uint32_t keep,
    struct helper_gpu_status *s)
{
	char		path[PATH_MAX];
	uint32_t	i;
	uint8_t		c;

	for (i = 0; i < s->n && i < HELPER_GPUS && i < box->ng; i++) {
		if (!(keep & (1u << i)))
			box->g[i].ats = snprintf(path, sizeof(path),
			    "%s/bus/pci/devices/%s/config", sysroot,
			    s->g[i].addr) >= (int)sizeof(path) ? GPU_CFG_BAD :
			    gpu_cfg_bridge(path, NULL);
		if ((c = box->g[i].ats) & GPU_CFG_BAD) {
			s->g[i].ats = HELPER_ATS_UNREAD;
			continue;
		}
		s->g[i].ats = (c & GPU_CFG_ATS ? HELPER_ATS_CAP : 0) |
		    (c & GPU_CFG_ATS_ON ? HELPER_ATS_ON : 0);
	}
}

/*
 * Whether a is a PCI address as sysfs names one: a 4 or 5 hex digit
 * domain, then ":bb:dd.f" in hex.  sscanf alone takes "0x" as a prefix.
 */
int
gpu_addr_ok(const char *a)
{
	size_t	len = strlen(a), i;

	if (len < 12 || len > 13 || a[len - 8] != ':' ||
	    a[len - 5] != ':' || a[len - 2] != '.')
		return (0);
	for (i = 0; i < len; i++)
		if (i != len - 8 && i != len - 5 && i != len - 2 &&
		    !isxdigit((unsigned char)a[i]))
			return (0);
	return (a[len - 1] <= '7');
}

/*
 * A GPU's hand-off as the compositor takes it: a state, a reason, a check
 * and a source in range; no check both proven and refused; a watched
 * length within the ROM region's size; a name with its NUL.  0, or -1.
 */
static int
gpu_hand_check(const struct helper_gpu *h)
{
	if (h->hand > GPU_HAND_ENDED || h->hand_why > GPU_HELD_MAX ||
	    h->hand_check > GPU_GATE_ATS || h->rom_src > GPU_ROM_SRC_BOOT ||
	    (h->proven & ~GPU_CHECKS) != 0 ||
	    (h->refused & ~GPU_CHECKS) != 0 ||
	    (h->proven & h->refused) != 0 || h->rom_kib > h->bar_kib ||
	    memchr(h->user, '\0', sizeof(h->user)) == NULL)
		return (-1);
	return (0);
}

/* The held reasons' words (GPU_HELD_*), a table as the checks' are. */
static const char *const	gpu_held_words[] = {
	[GPU_HELD_NONE] = "",
	[GPU_HELD_NO_RECORD] = "no ROM record",
	[GPU_HELD_ROM_CHANGED] = "ROM changed",
	[GPU_HELD_ROM_CHANGED_VM] = "ROM changed after last guest; "
	    "power off",
	[GPU_HELD_ROM_UNREAD] = "ROM unreadable",
	[GPU_HELD_RECORD_BAD] = "record unreadable",
	[GPU_HELD_RESET] = "reset failed",
	[GPU_HELD_SETUP] = "setup failed",
	[GPU_HELD_WEDGED] = "hand-off wedged",
	[GPU_HELD_TOPOLOGY] = "topology changed since boot",
	[GPU_HELD_REFUSED] = "refused at attach",
	[GPU_HELD_LEFT] = "left on vfio-pci",
	[GPU_HELD_HANDOFF] = "hand-off",
	[GPU_HELD_GATE] = "gate failed",
	[GPU_HELD_FD_LIVES] = "descriptor outlives VM",
	[GPU_HELD_TAKEN] = "taken by other driver",
	[GPU_HELD_USED] = "used this boot; power off to reassign",
	[GPU_HELD_MEASURED] = "measured; F5: approve",
};

/* What the hand-off's words are made of: the box's, or GPU_STATUS's. */
struct hand_w {
	uint8_t		 hand, why, check, why7;
	const char	*user;
};

static void
hand_words(const struct hand_w *h, char *buf, size_t len)
{
	switch (h->hand) {
	case GPU_HAND_READY:
		(void)strlcpy(buf, "ready: graphics", len);
		return;
	case GPU_HAND_IN_USE:
		(void)snprintf(buf, len, "in use by %s", h->user);
		return;
	case GPU_HAND_HELD:
		break;
	default:
		(void)strlcpy(buf, "checking", len);
		return;
	}
	if (h->why > GPU_HELD_MAX || gpu_held_words[h->why] == NULL)
		(void)strlcpy(buf, "held: ?", len);
	else if (h->why == GPU_HELD_REFUSED || h->why == GPU_HELD_GATE)
		(void)snprintf(buf, len, "held: %u: %s%s", h->check,
		    gpu_check_words(h->check, h->why7),
		    h->why == GPU_HELD_REFUSED ? ", refused at attach" : "");
	else if (h->why == GPU_HELD_ROM_CHANGED_VM && h->user[0] != '\0')
		(void)snprintf(buf, len, "held: ROM changed after %s; power "
		    "off", h->user);
	else
		(void)snprintf(buf, len, "held: %s", gpu_held_words[h->why]);
}

void
gpu_hand_line(const struct dev_one *o, char *buf, size_t len)
{
	struct hand_w	h;

	h.hand = o->hand;
	h.why = o->hand_why;
	h.check = o->hand_check;
	h.why7 = o->why7;
	h.user = o->user;
	hand_words(&h, buf, len);
}

const struct gpu_row *
gpu_status_row(const struct helper_gpu *h)
{
	size_t	p;

	for (p = HELPER_GPU_PATHS; p-- > 0;)
		if (h->row[p] != GPU_ROW_NONE && h->row[p] < gpu_nrows)
			return (&gpu_rows[h->row[p]]);
	return (NULL);
}

int
gpu_approvable(const struct helper_gpu *h)
{
	return (h->hand == GPU_HAND_HELD &&
	    (h->hand_why == GPU_HELD_NO_RECORD ||
	    h->hand_why == GPU_HELD_ROM_CHANGED ||
	    h->hand_why == GPU_HELD_RECORD_BAD));
}

int
gpu_approve_wait(const struct helper_gpu_status *s, char *buf, size_t len)
{
	static const char *const	why[] = {
		[GPU_HELD_NO_RECORD] = "no ROM record",
		[GPU_HELD_ROM_CHANGED] = "ROM changed",
		[GPU_HELD_RECORD_BAD] = "record unreadable",
	};
	uint32_t	i;

	buf[0] = '\0';
	for (i = 0; i < s->n && i < HELPER_GPUS; i++)
		if (gpu_approvable(&s->g[i])) {
			(void)snprintf(buf, len, "%s: %s", s->g[i].addr,
			    why[s->g[i].hand_why]);
			return ((int)i);
		}
	return (-1);
}

const char *
gpu_approve_words(uint32_t code)
{
	static const char *const	w[] = {
		[HELPER_APPROVE_OK] = "approved: ROM recorded, checked again",
		[HELPER_APPROVE_NONE] = "refused: no such GPU",
		[HELPER_APPROVE_NOT_ROM] = "refused: not held for ROM",
		[HELPER_APPROVE_AFTER_VM] = "refused: ROM changed after "
		    "guest; power off",
		[HELPER_APPROVE_NO_WORLD] = "refused: no world swmdata",
		[HELPER_APPROVE_WRITE] = "refused: record not written",
		[HELPER_APPROVE_OTHER] = "refused: other card at address",
		[HELPER_APPROVE_PASS] = "refused: password wrong",
		[HELPER_APPROVE_WAIT] = "refused: password wrong; wait, try "
		    "again",
	};

	return (code <= HELPER_APPROVE_MAX ? w[code] : "refused: no answer");
}

const char *
gpu_revoke_words(uint32_t code)
{
	static const char *const	w[] = {
		[HELPER_REVOKE_OK] = "record deleted",
		[HELPER_REVOKE_NONE] = "refused: no such record",
		[HELPER_REVOKE_BUSY] = "refused: card busy; try again",
		[HELPER_REVOKE_NO_WORLD] = "refused: no world swmdata",
		[HELPER_REVOKE_WRITE] = "refused: record not removed",
	};

	return (code <= HELPER_REVOKE_MAX ? w[code] : "refused: no answer");
}

int
gpu_roms_check(struct helper_gpu_roms *r)
{
	uint32_t	i;

	if (r->status > HELPER_ROMS_MAX || r->n > HELPER_GPU_ROMS ||
	    r->pad != 0 || (r->status != HELPER_ROMS_OK && (r->n != 0 ||
	    r->more != 0)))
		return (-1);
	for (i = 0; i < r->n; i++)
		if (memchr(r->r[i].addr, '\0', sizeof(r->r[i].addr)) ==
		    NULL || !gpu_addr_ok(r->r[i].addr) ||
		    r->r[i].src > GPU_ROM_SRC_BOOT ||
		    r->r[i].kind > HELPER_ROM_KIND_NIC ||
		    r->r[i].how > GPU_ROM_HOW_INSTALL || r->r[i].pad != 0 ||
		    (r->r[i].kind == HELPER_ROM_KIND_NIC &&
		    (r->r[i].src != GPU_ROM_SRC_NONE || r->r[i].len != 0 ||
		    r->r[i].watched != 0)) ||
		    r->r[i].vendor > 0xffff || r->r[i].device > 0xffff ||
		    r->r[i].subvendor > 0xffff || r->r[i].subdevice > 0xffff)
			return (-1);
	return (0);
}

void
gpu_hand_status_line(const struct helper_gpu *g, char *buf, size_t len)
{
	const struct gpu_row	*r = NULL;
	struct hand_w		 h;
	char			 w[96];
	size_t			 p, n;

	buf[0] = '\0';
	for (p = 0; p < HELPER_GPU_PATHS; p++)
		if (status_path[p] == GPU_VFIO && g->row[p] != GPU_ROW_NONE &&
		    g->row[p] < gpu_nrows)
			r = &gpu_rows[g->row[p]];
	/* Never in the cycle: not held, no row, no gate; or failed it. */
	if (r == NULL || r->state != GPU_ALLOWED || !g->held ||
	    g->first == GPU_GATE_NOT_RUN || (g->hand == GPU_HAND_CHECK &&
	    g->fails != 0))
		return;
	h.hand = g->hand;
	h.why = g->hand_why;
	h.check = g->hand_check;
	h.why7 = GPU_WHY7_SHARED;	/* topology has its own reason */
	h.user = g->user;
	hand_words(&h, buf, len);
	if (g->hand != GPU_HAND_HELD || (g->hand_why != GPU_HELD_NO_RECORD &&
	    g->hand_why != GPU_HELD_ROM_CHANGED &&
	    g->hand_why != GPU_HELD_ROM_CHANGED_VM &&
	    g->hand_why != GPU_HELD_RECORD_BAD))
		return;
	/* What an approval would record. */
	if (g->rom_src == GPU_ROM_SRC_CARD)
		(void)snprintf(w, sizeof(w), "; ROM watched: %u of %u KiB",
		    g->rom_kib, g->bar_kib);
	else if (g->rom_src == GPU_ROM_SRC_BOOT)
		(void)strlcpy(w, "; boot copy: checked each boot", sizeof(w));
	else
		(void)strlcpy(w, "; firmware: not watched", sizeof(w));
	n = strlen(buf);
	if (n < len)
		(void)strlcpy(buf + n, w, len - n);
	if (g->user[0] != '\0' && g->hand_why != GPU_HELD_ROM_CHANGED_VM &&
	    (n = strlen(buf)) < len)
		(void)snprintf(buf + n, len - n, "; last guest: %s",
		    g->user);
}

/* gpu_held_words's, a word or two for F9's table. */
static const char *const	gpu_held_labels[] = {
	[GPU_HELD_NONE] = "held",
	[GPU_HELD_NO_RECORD] = "held: no ROM record",
	[GPU_HELD_ROM_CHANGED] = "held: ROM changed",
	[GPU_HELD_ROM_CHANGED_VM] = "held: ROM changed",
	[GPU_HELD_ROM_UNREAD] = "held: ROM unread",
	[GPU_HELD_RECORD_BAD] = "held: record unreadable",
	[GPU_HELD_RESET] = "held: reset failed",
	[GPU_HELD_SETUP] = "held: setup failed",
	[GPU_HELD_WEDGED] = "held: wedged",
	[GPU_HELD_TOPOLOGY] = "held: topology",
	[GPU_HELD_REFUSED] = "held: check",
	[GPU_HELD_LEFT] = "held: vfio-pci",
	[GPU_HELD_HANDOFF] = "held: hand-off",
	[GPU_HELD_GATE] = "held: check",
	[GPU_HELD_FD_LIVES] = "held: fd lives",
	[GPU_HELD_TAKEN] = "held: taken",
	[GPU_HELD_USED] = "held: used",
	[GPU_HELD_MEASURED] = "held: measured",
};
_Static_assert(sizeof(gpu_held_labels) / sizeof(gpu_held_labels[0]) ==
    GPU_HELD_MAX + 1, "a label each held reason");

void
gpu_hand_label(const struct helper_gpu *h, char *buf, size_t len)
{
	const struct gpu_row	*r = NULL;
	size_t			 p;

	for (p = 0; p < HELPER_GPU_PATHS; p++)
		if (status_path[p] == GPU_VFIO && h->row[p] != GPU_ROW_NONE &&
		    h->row[p] < gpu_nrows)
			r = &gpu_rows[h->row[p]];
	if (h->where == GPU_DISPLAY)
		(void)strlcpy(buf, "display", len);
	else if (!h->held)
		(void)strlcpy(buf, "released", len);
	else if (r == NULL)
		(void)strlcpy(buf, "held: not in table", len);
	else if (r->state != GPU_ALLOWED)
		(void)snprintf(buf, len, "held: row %s",
		    gpu_state_words(r->state));
	else if (h->first == GPU_GATE_NOT_RUN)
		(void)strlcpy(buf, "held: gate not run", len);
	else if (h->hand == GPU_HAND_CHECK && h->fails != 0)
		(void)snprintf(buf, len, "held: check %u", h->first);
	else if (h->hand == GPU_HAND_READY)
		(void)strlcpy(buf, "ready: graphics", len);
	else if (h->hand == GPU_HAND_IN_USE)
		(void)strlcpy(buf, "in use", len);
	else if (h->hand != GPU_HAND_HELD)
		(void)strlcpy(buf, "checking", len);
	else if (h->hand_why > GPU_HELD_MAX ||
	    gpu_held_labels[h->hand_why] == NULL)
		(void)strlcpy(buf, "held: ?", len);
	else if (h->hand_why == GPU_HELD_REFUSED ||
	    h->hand_why == GPU_HELD_GATE)
		(void)snprintf(buf, len, "held: check %u", h->hand_check);
	else
		(void)strlcpy(buf, gpu_held_labels[h->hand_why], len);
}

/*
 * The hang part as the compositor takes it: each code in range, each
 * name and the why ended within its field; a name only on a VM or a
 * container.  0, or -1.
 */
static int
gpu_hangs_check(const struct helper_gpu_hangs *h)
{
	uint32_t	i;

	if (h->shared > HELPER_SHARED_WEDGE || h->nlast > HELPER_HANGS_LAST ||
	    memchr(h->why, '\0', sizeof(h->why)) == NULL)
		return (-1);
	for (i = 0; i < h->nlast; i++)
		if (h->last[i].kind > HELPER_HANG_DOM0 || h->last[i].pad != 0 ||
		    memchr(h->last[i].name, '\0',
		    sizeof(h->last[i].name)) == NULL ||
		    ((h->last[i].kind == HELPER_HANG_VM ||
		    h->last[i].kind == HELPER_HANG_CONTAINER) !=
		    (h->last[i].name[0] != '\0')))
			return (-1);
	return (0);
}

int
gpu_status_check(struct helper_gpu_status *s)
{
	struct helper_gpu	*h;
	uint32_t		 i, p;

	if (s->n > HELPER_GPUS || s->box > GPU_BOX_MAX || s->pad != 0 ||
	    s->more > HELPER_GPU_MORE)
		return (-1);
	for (i = 0; i < s->n; i++) {
		h = &s->g[i];
		h->drv[sizeof(h->drv) - 1] = '\0';
		if (memchr(h->addr, '\0', sizeof(h->addr)) == NULL ||
		    !gpu_addr_ok(h->addr) || (h->cls != GPU_CLASS_DISPLAY &&
		    h->cls != GPU_CLASS_ACCEL && h->cls != GPU_CLASS_NETWORK &&
		    h->cls != GPU_CLASS_SERIAL) ||
		    h->where < GPU_EXTERNAL || h->where > GPU_USB ||
		    /* An xHCI at GPU_USB, or on Thunderbolt; none else there. */
		    (h->where == GPU_USB) != (h->cls == GPU_CLASS_SERIAL &&
		    h->where != GPU_EXTERNAL) ||
		    h->held > 1 ||
		    (h->first > GPU_GATE_ATS && h->first != GPU_GATE_NOT_RUN) ||
		    (h->paths & ~(GPU_NCTX | GPU_GFXVM | GPU_VFIO)) != 0 ||
		    (h->fails & ~GPU_CHECKS) != 0 ||
		    (h->unproven & ~GPU_CHECKS) != 0 ||
		    (h->fails & h->unproven) != 0 ||
		    (h->ats & ~(HELPER_ATS_CAP | HELPER_ATS_ON |
		    HELPER_ATS_UNREAD)) != 0 ||
		    ((h->ats & HELPER_ATS_ON) && !(h->ats & HELPER_ATS_CAP)) ||
		    (h->cls == GPU_CLASS_NETWORK ?
		    h->net < HELPER_NET_UPLINK_HELD ||
		    h->net > HELPER_NET_UPLINK_MAX : h->net != 0) ||
		    h->wifi > (h->cls == GPU_CLASS_NETWORK) ||
		    (h->where == GPU_USB ? h->usb < HELPER_USB_UNSET ||
		    h->usb > HELPER_USB_MAX : h->usb != 0) ||
		    gpu_hand_check(h) != 0)
			return (-1);
		for (p = 0; p < HELPER_GPU_PATHS; p++)
			if (h->row[p] != GPU_ROW_NONE &&
			    (h->row[p] >= gpu_nrows ||
			    !(gpu_rows[h->row[p]].paths & status_path[p])))
				return (-1);
	}
	return (gpu_hangs_check(&s->hangs));
}

int
gpu_shared(int gate, int tripped)
{
	return (gate && !tripped);
}

uint32_t
gpu_shared_alert(int tripped, uint32_t code)
{
	if (code == ALERT_GPU_SHARED_OFF && tripped)
		return (ALERT_GPU_HANGS_OFF);
	return (code);
}

/* A file under dir as a decimal number, or -1 (none, or not one). */
static long
gate_num(const char *dir, const char *file)
{
	char	v[32], *e;
	long	n;

	if (sys_line(dir, file, v, sizeof(v)) != 0 || v[0] == '\0')
		return (-1);
	errno = 0;
	n = strtol(v, &e, 10);
	if (errno != 0 || *e != '\0' || n < 0)
		return (-1);
	return (n);
}

/* The display GPU's DRM card under sysroot, "card<N>", into card. */
static int
gate_card(const char *sysroot, const char *addr, char *card, size_t len)
{
	char		 dir[PATH_MAX];
	struct dirent	*de;
	DIR		*d;
	int		 rc = -1;

	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s/drm", sysroot,
	    addr) >= (int)sizeof(dir) || (d = opendir(dir)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, "card", 4) == 0 &&
		    strlcpy(card, de->d_name, len) < len) {
			rc = 0;
			break;
		}
	(void)closedir(d);
	return (rc);
}

/* Each engine of card, as the gate wants it.  1, or 0 with why. */
static int
gate_engines(const char *sysroot, const char *card, char *why, size_t len)
{
	char		 dir[PATH_MAX], eng[PATH_MAX], t[16];
	struct dirent	*de;
	DIR		*d;
	long		 v;
	int		 n = 0, ok = 1;

	if (snprintf(dir, sizeof(dir), "%s/class/drm/%s/engine", sysroot,
	    card) >= (int)sizeof(dir) || (d = opendir(dir)) == NULL) {
		(void)snprintf(why, len, "the display GPU has no engine "
		    "directory");
		return (0);
	}
	while (ok && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (snprintf(eng, sizeof(eng), "%s/%s", dir, de->d_name) >=
		    (int)sizeof(eng))
			continue;
		n++;
		if ((v = gate_num(eng, "preempt_timeout_ms")) != 100) {
			if (v < 0)
				(void)snprintf(why, len, "engine %s's preempt "
				    "timeout is not read", de->d_name);
			else
				(void)snprintf(why, len, "engine %s's preempt "
				    "timeout is %ld ms, not 100", de->d_name,
				    v);
			ok = 0;
		} else if ((v = gate_num(eng, "heartbeat_interval_ms")) < 1 ||
		    v > 2500) {
			if (v < 0)
				(void)snprintf(why, len, "engine %s's "
				    "heartbeat is not read", de->d_name);
			else
				(void)snprintf(why, len, "engine %s's "
				    "heartbeat is %ld ms, not 1 to 2500",
				    de->d_name, v);
			ok = 0;
		} else if (sys_line(eng, "timeslice_duration_ms", t,
		    sizeof(t)) == 0 &&
		    gate_num(eng, "timeslice_duration_ms") < 1) {
			(void)snprintf(why, len, "engine %s's timeslice is "
			    "off", de->d_name);
			ok = 0;
		}
	}
	(void)closedir(d);
	if (ok && n == 0) {
		(void)snprintf(why, len, "the display GPU has no engine");
		ok = 0;
	}
	return (ok);
}

int
gpu_hang_gate(const char *sysroot, const char *proc, const char *release,
    const char *pin, const struct dev_box *box, char *why, size_t len)
{
	char		 dir[PATH_MAX], card[64], v[16];
	const char	*drv;
	long		 n;

	why[0] = '\0';
	if (pin != NULL && strcmp(release, pin) != 0) {
		(void)snprintf(why, len, "the kernel is %s, not %s", release,
		    pin);
		return (0);
	}
	/* byol's shared box too: its VMs' native context is gated alike. */
	if (!dev_box_shares(box) || box->disp < 0) {
		(void)snprintf(why, len, "no display GPU");
		return (0);
	}
	drv = box->fn[box->disp].drv;
	if (strcmp(drv, "i915") != 0) {
		(void)snprintf(why, len, "the display GPU's driver is %s, not "
		    "i915", drv[0] != '\0' ? drv : "none");
		return (0);
	}
	if (gate_card(sysroot, box->fn[box->disp].addr, card,
	    sizeof(card)) != 0) {
		(void)snprintf(why, len, "the display GPU has no DRM card");
		return (0);
	}
	if (!gate_engines(sysroot, card, why, len))
		return (0);
	(void)snprintf(dir, sizeof(dir), "%s/module/i915/parameters", sysroot);
	if (sys_line(dir, "error_capture", v, sizeof(v)) != 0 ||
	    strcmp(v, "Y") != 0) {
		(void)snprintf(why, len, "i915's error capture is off");
		return (0);
	}
	if (sys_line(dir, "enable_hangcheck", v, sizeof(v)) != 0 ||
	    strcmp(v, "Y") != 0) {
		(void)snprintf(why, len, "i915's hang check is off");
		return (0);
	}
	if ((n = gate_num(dir, "reset")) < 2) {
		(void)snprintf(why, len, "i915's engine reset is off");
		return (0);
	}
	(void)snprintf(dir, sizeof(dir), "%s/sys/kernel", proc);
	if ((n = gate_num(dir, "pid_max")) < 1 || n > 999999) {
		(void)snprintf(why, len, "pid_max is past six digits");
		return (0);
	}
	return (1);
}

int
gpu_hang_line(const struct helper_gpu_hangs *h, int k, char *buf, size_t len)
{
	static const char *const	kind[] = {
		"no one", "VM", "container", "dom0"
	};
	static const char *const	state[] = {
		"on", "off: box", "off: 3 hangs/min, no VM named",
		"off: GPU wedged"
	};
	const struct helper_gpu_hang	*l;
	int				 none;

	buf[0] = '\0';
	if (k < 0 || h->shared > HELPER_SHARED_WEDGE ||
	    h->nlast > HELPER_HANGS_LAST)
		return (0);
	/* No hang this boot: its word, then the shared paths alone. */
	none = (h->count[0] | h->count[1] | h->count[2] | h->count[3] |
	    h->lost | h->full | h->nlast) == 0;
	if (none && k == 0) {
		(void)strlcpy(buf, "none this boot", len);
		return (1);
	}
	if (none && k > 1)
		return (0);
	switch (none ? 0 : k) {
	case 0:
		if (h->shared == HELPER_SHARED_BOX)
			(void)snprintf(buf, len, "shared paths: off: box %s",
			    h->why);
		else
			(void)snprintf(buf, len, "shared paths: %s",
			    state[h->shared]);
		return (1);
	case 1:
		(void)snprintf(buf, len, "VM %u, container %u, dom0 %u, no one "
		    "%u", h->count[HELPER_HANG_VM],
		    h->count[HELPER_HANG_CONTAINER], h->count[HELPER_HANG_DOM0],
		    h->count[HELPER_HANG_NOONE]);
		return (1);
	case 2:
		(void)snprintf(buf, len, "records lost %u, full resets %u",
		    h->lost, h->full);
		return (1);
	default:
		if ((uint32_t)(k - 3) >= h->nlast)
			return (0);
		l = &h->last[k - 3];
		if (l->kind > HELPER_HANG_DOM0)
			return (0);
		(void)snprintf(buf, len, "%llu.%03llu s  %s%s%s",
		    (unsigned long long)(l->usec / 1000000),
		    (unsigned long long)(l->usec / 1000 % 1000),
		    kind[l->kind], l->name[0] != '\0' ? " " : "", l->name);
		return (1);
	}
}
