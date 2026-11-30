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
 * vfio — whole devices given to the VM through VFIO: a GPU, or the net
 * VM's NICs.
 *
 * The launcher hands the VMM the VFIO container (-C) and the devices'
 * groups (-V, once a group), all opened by root, and the PCI addresses of
 * the devices' functions (-A); the VMM opens no VFIO file by name.
 * vm_create made the full in-kernel irqchip, which INTx's resample irqfd
 * needs (arch_vm_init), or the VMM ended there.  vfio_start then, before
 * the guest exists and in this order: each group attached to the container
 * and the type1 IOMMU set once, with nothing mapped, so any DMA a device
 * sends faults; the IOMMU's allowed ranges and the memory lock limit held
 * against guest RAM; KVM's VFIO device told each group; each function
 * opened from the group that has it, its regions and interrupt indexes
 * read; each device reset; each config space read after the reset; ATS
 * refused when the attach turned it on; and only then guest RAM mapped for
 * DMA, which pins it.  Then each function on the bus (pci.c), a device a
 * slot from 00:02 in -A's order, its config space built from the device's,
 * its mappable BARs mapped for the bus's memslots, its INTx line wired in
 * the host kernel; the error and request eventfds and the thread that waits
 * on them; and last the groups and the container closed: the device
 * descriptors keep their groups, the groups keep the container and its map,
 * and from here the VMM can map, unmap and hot-reset nothing.
 *
 * On the bus the guest sees the device's ids, its memory BARs, a pin of
 * the slot's own, of its capabilities PCI Express alone, rewritten as an
 * endpoint with no link and no FLR, and MSI and MSI-X of the VMM's own
 * on the bus's vectors, each offered when the device has it.  The
 * guest's Enable picks the mode, INTx, MSI or MSI-X, and the VMM puts
 * VFIO in it (irq_mode); the guest's addresses and data stay in the
 * VMM, checked before KVM routes them (pci.c).  Of every config write
 * the guest makes, the device hears Memory Space Enable, Bus Master
 * Enable and INTx Disable alone (cmd_set), over the rest of its command
 * register as read after the reset; the rest stays in the bus's copy.
 * The allowlist, the FLR hiding and the three bits bind config space
 * alone: a BAR mapped whole is mapped with all it holds, and NVIDIA's
 * BAR0 mirrors the device's config space from 0x88000, where the guest
 * writes the device's own registers past the VMM and past VFIO.  A BAR's
 * trapped pages, the MSI-X table's and the PBA's, and a BAR VFIO does
 * not let the VMM map, are the device's region, read and written with
 * preadv and pwritev (bar_io), but for the table and the PBA themselves,
 * which are the bus's.
 *
 * One map, never changed: IOVA 0 to the end of guest RAM, the guest's
 * own addresses, so its driver programs the device with the addresses
 * it knows.  Nothing else is mapped: not the pixel window, not a BAR.
 * Pinning is the map (vfio_iommu_type1.c, vfio_pin_pages_remote): every
 * page of guest RAM is resident from the start, counted against
 * RLIMIT_MEMLOCK, which the launcher set to guest RAM as root.
 *
 * The reset is one the VMM names, a device at a time: VFIO_DEVICE_RESET
 * of each of its functions when every one says VFIO can reset it, else
 * VFIO's hot reset with every group, after the kernel's probe says one
 * is possible and reaches only -A's functions.  The line names the
 * call, never a method: with "flr bus" in reset_method a failed FLR
 * becomes a bus reset the VMM cannot see.
 *
 * Every failure is one line, the function and the step, and a fixed
 * exit code (vmm_exit.h); the monitor branches on the code alone.
 */

#include "vmm/pci.h"

#include <linux/pci_regs.h>
#include <linux/vfio.h>

#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/uio.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VFIO_CFG_MAX	4096		/* a function's config space */
#define VFIO_ECAP_START	0x100		/* the extended capabilities' */
/* The most capabilities a walk follows, as Linux's PCI_FIND_CAP_TTL. */
#define VFIO_CAP_TTL	48
/* The most devices a hot reset's probe may list: -A's and a margin. */
#define VFIO_HOT_MAX	32
/* xHCI 1.2, 5.3 and 5.4: its class, CAPLENGTH's least, the registers. */
#define XHCI_CLASS	0x0c0330
#define XHCI_CAP_MIN	0x20
#define XHCI_USBCMD	0x00
#define XHCI_USBSTS	0x04
#define XHCI_CMD_RUN	(1U << 0)
#define XHCI_CMD_HCRST	(1U << 1)
#define XHCI_STS_HCH	(1U << 0)
#define XHCI_STS_CNR	(1U << 11)
/* Each wait's most: Linux's long reset wait is 10 s, its usual 250 ms. */
#define XHCI_WAIT_MS	1000
/* The most VFIO_IOMMU_GET_INFO's answer may be, its capabilities too. */
#define VFIO_INFO_MAX	65536
/* The thread's descriptors: two a function, and its stop. */
#define VFIO_POLL_MAX	(2 * VFIO_FN_MAX + 1)
/*
 * The regions the VMM serves: the six BARs, the ROM and config space.
 * Not the VGA region, which VFIO has only with VFIO_PCI_VGA, pinned off
 * (kernel/host.fragment.x86_64), and refuses with EINVAL without it
 * (vfio_pci_ioctl_get_region_info).
 */
#define VFIO_FN_REGIONS	(VFIO_PCI_CONFIG_REGION_INDEX + 1)
/*
 * The PCI Express capability the guest sees: an endpoint with no link,
 * up to Device Status 2 (v2), or Device Status (v1).
 */
#define VFIO_PCIE_LEN	PCI_CAP_EXP_RC_ENDPOINT_SIZEOF_V2
/* The command bits the device hears: the three the guest may write. */
#define VFIO_CMD_FWD	(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | \
			 PCI_COMMAND_INTX_DISABLE)

/*
 * A function: where it sits, the guest's slot it is on, its descriptor,
 * what VFIO says of it, its config space as read after the reset; on
 * the bus, its BARs' mappings, the command register the device is told,
 * its rewritten PCI Express capability, its INTx line's two eventfds and
 * GSI, and the interrupt mode VFIO has it in.
 */
struct vfio_fn {
	char			 addr[VFIO_ADDR_LEN];
	uint16_t		 seg;
	uint8_t			 bus;
	uint8_t			 devfn;
	uint8_t			 slot;		/* the guest's, VFIO_SLOT on */
	uint8_t			 fn;		/* the guest's */
	int			 grp;		/* of -V's, the one that has it */
	int			 fd;
	struct vfio_device_info	 info;
	struct vfio_region_info	 region[VFIO_FN_REGIONS];
	struct vfio_irq_info	 irq[VFIO_PCI_NUM_IRQS];
	uint8_t			 cfg[VFIO_CFG_MAX];
	size_t			 cfg_len;
	int			 err_efd;	/* -1: not PCIe, none */
	int			 req_efd;
	struct pci_fn		*pci;		/* the bus's handle */
	uint8_t			*map[PCI_BAR_MAX];	/* NULL: exits */
	uint64_t		 map_len[PCI_BAR_MAX];
	uint16_t		 cmd;		/* its own, the 3 bits 0 */
	uint8_t			 pcie[VFIO_PCIE_LEN];
	uint8_t			 pcie_wm[VFIO_PCIE_LEN];
	int			 intx_efd;	/* -1: no line */
	int			 intx_rfd;	/* the resample */
	int			 gsi;		/* the line's */
	int			 mode;		/* PCI_IRQ_*, VFIO's now */
	int			 said;		/* a region access failed */
};

static struct {
	struct vm	*vm;
	struct vfio_fn	 fn[VFIO_FN_MAX];
	int		 nfn;
	int		 nslot;		/* the devices: VFIO_SLOT on */
	const int	*group;		/* -V's, until vfio_start returns */
	int		 ngroup;
	int		 kvm_dev;	/* KVM's VFIO device, kept */
	int		 stop_efd;	/* the thread's stop */
	pthread_t	 thread;
	int		 running;
} vf = { .kvm_dev = -1, .stop_efd = -1 };

static long long
ms_since(const struct timespec *t0)
{
	struct timespec	t1;

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	return ((long long)(t1.tv_sec - t0->tv_sec) * 1000 +
	    (t1.tv_nsec - t0->tv_nsec) / 1000000);
}

/* Little-endian, as config space and registers are, whatever the host. */
static uint32_t
get32(const uint8_t *p, size_t off)
{
	return ((uint32_t)p[off] | (uint32_t)p[off + 1] << 8 |
	    (uint32_t)p[off + 2] << 16 | (uint32_t)p[off + 3] << 24);
}

static void
put16(uint8_t *p, size_t off, uint16_t v)
{
	p[off] = (uint8_t)v;
	p[off + 1] = (uint8_t)(v >> 8);
}

static void
put32(uint8_t *p, size_t off, uint32_t v)
{
	put16(p, off, (uint16_t)v);
	put16(p, off + 2, (uint16_t)(v >> 16));
}

static uint32_t
cfg32(const struct vfio_fn *f, size_t off)
{
	return (get32(f->cfg, off));
}

static uint16_t
cfg16(const struct vfio_fn *f, size_t off)
{
	return ((uint16_t)(f->cfg[off] | f->cfg[off + 1] << 8));
}

const char *
vfio_addrs(const char *list)
{
	struct vfio_place	 p[VFIO_FN_MAX];
	const char		*why;
	int			 i;

	vf.nslot = 0;
	if ((why = vfio_place(list, p, &vf.nfn)) != NULL) {
		vf.nfn = 0;
		return (why);
	}
	for (i = 0; i < vf.nfn; i++) {
		memcpy(vf.fn[i].addr, p[i].addr, sizeof(vf.fn[i].addr));
		vf.fn[i].seg = p[i].seg;
		vf.fn[i].bus = p[i].bus;
		vf.fn[i].devfn = p[i].devfn;
		vf.fn[i].slot = p[i].slot;
		vf.fn[i].fn = p[i].fn;
		if (p[i].slot - VFIO_SLOT + 1 > vf.nslot)
			vf.nslot = p[i].slot - VFIO_SLOT + 1;
	}
	return (NULL);
}

/*
 * Each group attached to the container, and type1 set once, over them
 * all: the IOMMU domain is made, empty.  EPERM at VFIO_SET_IOMMU is
 * type1's refusal of a group whose interrupts are not isolated
 * (vfio_iommu_type1.c, vfio_iommu_type1_attach_group): the gate's check
 * 3, refused here.
 */
static int
attach(int container)
{
	struct vfio_group_status	st;
	int				ver, i;

	if ((ver = ioctl(container, VFIO_GET_API_VERSION)) !=
	    VFIO_API_VERSION) {
		warnx("vfio: -C is not a VFIO container (API version %d)",
		    ver);
		return (VMM_EXIT_FAILURE);
	}
	if (ioctl(container, VFIO_CHECK_EXTENSION, VFIO_TYPE1v2_IOMMU) <= 0) {
		warnx("vfio: the container has no type1v2 IOMMU");
		return (VMM_EXIT_GPU);
	}
	for (i = 0; i < vf.ngroup; i++) {
		memset(&st, 0, sizeof(st));
		st.argsz = sizeof(st);
		if (ioctl(vf.group[i], VFIO_GROUP_GET_STATUS, &st) != 0) {
			warn("vfio: -V %d is not a VFIO group", vf.group[i]);
			return (VMM_EXIT_FAILURE);
		}
		if (!(st.flags & VFIO_GROUP_FLAGS_VIABLE)) {
			warnx("vfio: -V %d: the group is not viable: a member "
			    "is on a host driver", vf.group[i]);
			return (VMM_EXIT_GPU);
		}
		if (st.flags & VFIO_GROUP_FLAGS_CONTAINER_SET) {
			warnx("vfio: -V %d: the group is in a container "
			    "already", vf.group[i]);
			return (VMM_EXIT_GPU);
		}
		if (ioctl(vf.group[i], VFIO_GROUP_SET_CONTAINER,
		    &container) != 0) {
			warn("vfio: -V %d: VFIO_GROUP_SET_CONTAINER",
			    vf.group[i]);
			return (VMM_EXIT_GPU);
		}
	}
	if (ioctl(container, VFIO_SET_IOMMU, VFIO_TYPE1v2_IOMMU) != 0) {
		if (errno == EPERM) {
			warnx("vfio: VFIO_SET_IOMMU refused the group: no "
			    "interrupt remapping (the gate's check 3)");
			return (VMM_EXIT_GPU_IR);
		}
		warn("vfio: VFIO_SET_IOMMU");
		return (VMM_EXIT_GPU);
	}
	return (0);
}

/*
 * Guest RAM, 0 to its end, inside one range the IOMMU allows
 * (VFIO_IOMMU_TYPE1_INFO_CAP_IOVA_RANGE) and whole pages of its
 * smallest; the interrupt range at 0xfee00000 is never allowed, and RAM
 * ends below it.  A kernel that says no ranges is refused: the map's
 * IOVA would be a guess.
 */
static int
iova_ok(struct vm *vm, int container)
{
	struct vfio_iommu_type1_info		 hdr, *info = NULL;
	struct vfio_info_cap_header		*cap;
	struct vfio_iommu_type1_info_cap_iova_range *r;
	uint64_t				 pg, last;
	uint32_t				 off, i, hops;
	int					 rv = VMM_EXIT_GPU, found = 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.argsz = sizeof(hdr);
	if (ioctl(container, VFIO_IOMMU_GET_INFO, &hdr) != 0) {
		warn("vfio: VFIO_IOMMU_GET_INFO");
		return (VMM_EXIT_GPU);
	}
	if (hdr.argsz < sizeof(hdr) || hdr.argsz > VFIO_INFO_MAX ||
	    (info = calloc(1, hdr.argsz)) == NULL) {
		warnx("vfio: VFIO_IOMMU_GET_INFO: %u bytes", hdr.argsz);
		return (VMM_EXIT_GPU);
	}
	info->argsz = hdr.argsz;
	if (ioctl(container, VFIO_IOMMU_GET_INFO, info) != 0) {
		warn("vfio: VFIO_IOMMU_GET_INFO");
		goto out;
	}
	if (!(info->flags & VFIO_IOMMU_INFO_PGSIZES) ||
	    info->iova_pgsizes == 0) {
		warnx("vfio: the IOMMU says no page sizes");
		goto out;
	}
	pg = info->iova_pgsizes & -info->iova_pgsizes;
	if (vm->ram_size % pg != 0 || (uintptr_t)vm->ram % pg != 0) {
		warnx("vfio: guest RAM is not whole IOMMU pages of %llu",
		    (unsigned long long)pg);
		goto out;
	}
	last = vm->ram_size - 1;
	off = (info->flags & VFIO_IOMMU_INFO_CAPS) ? info->cap_offset : 0;
	for (hops = 0; off != 0 && hops < 64; hops++) {
		if (off < sizeof(*info) || off > info->argsz - sizeof(*cap))
			break;
		cap = (struct vfio_info_cap_header *)((uint8_t *)info + off);
		if (cap->id == VFIO_IOMMU_TYPE1_INFO_CAP_IOVA_RANGE &&
		    off + sizeof(*r) <= info->argsz) {
			r = (struct vfio_iommu_type1_info_cap_iova_range *)cap;
			found = 1;
			for (i = 0; i < r->nr_iovas && off + sizeof(*r) +
			    (i + 1) * sizeof(r->iova_ranges[0]) <= info->argsz;
			    i++)
				if (r->iova_ranges[i].start == 0 &&
				    r->iova_ranges[i].end >= last)
					rv = 0;
		}
		off = cap->next;
	}
	if (!found)
		warnx("vfio: the IOMMU says no IOVA ranges");
	else if (rv != 0)
		warnx("vfio: guest RAM, 0 to 0x%llx, lies outside the IOMMU's "
		    "IOVA ranges", (unsigned long long)last);
out:
	free(info);
	return (rv);
}

/*
 * The pin is the map's, counted against RLIMIT_MEMLOCK, which the
 * launcher set to guest RAM as root: said here, before the kernel's
 * own refusal at the map, which names nothing.
 */
static int
limit_ok(struct vm *vm)
{
	struct rlimit	rl;

	if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0) {
		warn("vfio: RLIMIT_MEMLOCK");
		return (VMM_EXIT_GPU);
	}
	if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < vm->ram_size) {
		warnx("vfio: RLIMIT_MEMLOCK %llu is below guest RAM %zu: the "
		    "map pins it all", (unsigned long long)rl.rlim_cur,
		    vm->ram_size);
		return (VMM_EXIT_GPU);
	}
	return (0);
}

/*
 * KVM's VFIO device, told each group before any function is opened, so
 * the group knows its VM from the first open
 * (vfio_group_ioctl_get_device_fd).  KVM registers no-snoop DMA when the
 * IOMMU lets it through, and then honours the guest's PAT for its RAM.
 * The device's descriptor is kept: its close takes the groups off the VM
 * (kvm_device_release).
 */
static int
kvm_vfio(struct vm *vm, int container)
{
	struct kvm_create_device	cd;
	struct kvm_device_attr		at;
	int32_t				fd;
	int				cc, i;

	memset(&cd, 0, sizeof(cd));
	cd.type = KVM_DEV_TYPE_VFIO;
	if (ioctl(vm->vm_fd, KVM_CREATE_DEVICE, &cd) != 0) {
		warn("vfio: KVM_CREATE_DEVICE");
		return (VMM_EXIT_GPU);
	}
	vf.kvm_dev = (int)cd.fd;
	for (i = 0; i < vf.ngroup; i++) {
		fd = vf.group[i];
		memset(&at, 0, sizeof(at));
		at.group = KVM_DEV_VFIO_FILE;
		at.attr = KVM_DEV_VFIO_FILE_ADD;
		at.addr = (uint64_t)(uintptr_t)&fd;
		if (ioctl(vf.kvm_dev, KVM_SET_DEVICE_ATTR, &at) != 0) {
			warn("vfio: -V %d: KVM_DEV_VFIO_FILE_ADD", vf.group[i]);
			return (VMM_EXIT_GPU);
		}
	}
	cc = ioctl(container, VFIO_CHECK_EXTENSION, VFIO_DMA_CC_IOMMU);
	warnx("vfio: KVM's VFIO device has the group%s; DMA %s",
	    vf.ngroup == 1 ? "" : "s", cc > 0 ? "coherent" :
	    "no-snoop possible");
	return (0);
}

/*
 * A function's descriptor, by its address, from the group that has it,
 * which runs the kernel's reset at first open (vfio_pci_core_enable); a
 * vfio-pci function, and every region and interrupt index the VMM
 * serves read.  A group without the function answers ENODEV and gives
 * nothing (vfio_device_get_from_name), so each is asked in -V's order.
 */
static int
fn_open(struct vfio_fn *f)
{
	uint32_t	i;
	int		g;

	for (g = 0, f->fd = -1; g < vf.ngroup; g++) {
		if ((f->fd = ioctl(vf.group[g], VFIO_GROUP_GET_DEVICE_FD,
		    f->addr)) >= 0) {
			f->grp = g;
			break;
		}
		if (errno != ENODEV)
			break;
	}
	if (f->fd < 0) {
		f->fd = -1;
		warn("vfio: %s: VFIO_GROUP_GET_DEVICE_FD", f->addr);
		return (VMM_EXIT_GPU);
	}
	memset(&f->info, 0, sizeof(f->info));
	f->info.argsz = sizeof(f->info);
	if (ioctl(f->fd, VFIO_DEVICE_GET_INFO, &f->info) != 0) {
		warn("vfio: %s: VFIO_DEVICE_GET_INFO", f->addr);
		return (VMM_EXIT_GPU);
	}
	if (!(f->info.flags & VFIO_DEVICE_FLAGS_PCI) ||
	    f->info.num_regions < VFIO_PCI_NUM_REGIONS ||
	    f->info.num_irqs < VFIO_PCI_NUM_IRQS) {
		warnx("vfio: %s: not a PCI device (flags 0x%x, %u regions, "
		    "%u interrupt indexes)", f->addr, f->info.flags,
		    f->info.num_regions, f->info.num_irqs);
		return (VMM_EXIT_GPU);
	}
	for (i = 0; i < VFIO_FN_REGIONS; i++) {
		memset(&f->region[i], 0, sizeof(f->region[i]));
		f->region[i].argsz = sizeof(f->region[i]);
		f->region[i].index = i;
		if (ioctl(f->fd, VFIO_DEVICE_GET_REGION_INFO,
		    &f->region[i]) != 0) {
			warn("vfio: %s: VFIO_DEVICE_GET_REGION_INFO %u",
			    f->addr, i);
			return (VMM_EXIT_GPU);
		}
	}
	for (i = 0; i < VFIO_PCI_NUM_IRQS; i++) {
		memset(&f->irq[i], 0, sizeof(f->irq[i]));
		f->irq[i].argsz = sizeof(f->irq[i]);
		f->irq[i].index = i;
		if (ioctl(f->fd, VFIO_DEVICE_GET_IRQ_INFO, &f->irq[i]) == 0)
			continue;
		/*
		 * A function that is not PCIe has no error index: VFIO
		 * answers EINVAL (vfio_pci_ioctl_get_irq_info), and its
		 * count stays 0.
		 */
		if (i == VFIO_PCI_ERR_IRQ_INDEX && errno == EINVAL)
			continue;
		warn("vfio: %s: VFIO_DEVICE_GET_IRQ_INFO %u", f->addr, i);
		return (VMM_EXIT_GPU);
	}
	return (0);
}

/*
 * VFIO's hot reset from function f, its device's first in -A: the
 * kernel's probe first (vfio_pci_ioctl_get_pci_hot_reset_info), which
 * honours its no-bus-reset quirks and lists every device the reset
 * reaches.  Each must be one of -A's, all of which the groups the VMM
 * holds gave it; the kernel refuses the other case too, with an EINVAL
 * that names no device.  Then the reset, with the groups of the devices
 * it reaches and no other: the kernel refuses more groups than devices
 * reached (vfio_pci_ioctl_pci_hot_reset_groups).
 */
static int
hot_reset(const struct vfio_fn *f, const char *why)
{
	struct vfio_pci_hot_reset_info	*hi;
	struct vfio_pci_hot_reset	*hr;
	struct vfio_pci_dependent_device *d;
	struct timespec			 t0;
	size_t				 hlen, rlen;
	uint32_t			 i;
	int				 j, used[VFIO_GROUP_MAX] = { 0 };
	int				 rv = VMM_EXIT_GPU_RESET;

	hlen = sizeof(*hi) + VFIO_HOT_MAX * sizeof(hi->devices[0]);
	rlen = sizeof(*hr) + (size_t)vf.ngroup * sizeof(hr->group_fds[0]);
	if ((hi = calloc(1, hlen)) == NULL || (hr = calloc(1, rlen)) == NULL) {
		free(hi);
		warn("vfio: hot reset");
		return (VMM_EXIT_GPU);
	}
	warnx("vfio: %s: VFIO_DEVICE_GET_PCI_HOT_RESET_INFO", why);
	hi->argsz = (uint32_t)hlen;
	if (ioctl(f->fd, VFIO_DEVICE_GET_PCI_HOT_RESET_INFO, hi) != 0) {
		/* ENOSPC: more than fit, their number filled in. */
		if (errno == ENOSPC)
			warnx("vfio: no reset: the hot reset reaches %u "
			    "devices, more than %d", hi->count, VFIO_HOT_MAX);
		else
			warn("vfio: no reset: %s: "
			    "VFIO_DEVICE_GET_PCI_HOT_RESET_INFO", f->addr);
		goto out;
	}
	for (i = 0; i < hi->count; i++) {
		d = &hi->devices[i];
		for (j = 0; j < vf.nfn; j++)
			if (d->segment == vf.fn[j].seg &&
			    d->bus == vf.fn[j].bus &&
			    d->devfn == vf.fn[j].devfn)
				break;
		if (j == vf.nfn) {
			warnx("vfio: no reset: the hot reset reaches "
			    "%04x:%02x:%02x.%u, not one of -A's", d->segment,
			    d->bus, d->devfn >> 3, d->devfn & 7);
			goto out;
		}
		used[vf.fn[j].grp] = 1;
	}
	for (j = 0; j < vf.ngroup; j++)
		if (used[j])
			hr->group_fds[hr->count++] = vf.group[j];
	hr->argsz = (uint32_t)(sizeof(*hr) +
	    hr->count * sizeof(hr->group_fds[0]));
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	if (ioctl(f->fd, VFIO_DEVICE_PCI_HOT_RESET, hr) != 0) {
		warn("vfio: no reset: VFIO_DEVICE_PCI_HOT_RESET");
		goto out;
	}
	warnx("vfio: VFIO_DEVICE_PCI_HOT_RESET ok, %u device%s, %lld ms",
	    hi->count, hi->count == 1 ? "" : "s", ms_since(&t0));
	rv = 0;
out:
	free(hi);
	free(hr);
	return (rv);
}

/*
 * A 32-bit register of f's region bar, at off: read into *v, or *v
 * written.  0, or -1 when the region refuses or is short, *v unchanged.
 */
static int
reg32(const struct vfio_fn *f, int bar, uint64_t off, uint32_t *v,
    int is_write)
{
	const struct vfio_region_info	*r = &f->region[bar];
	uint8_t				 b[4];
	off_t				 at = (off_t)(r->offset + off);

	if (off > r->size || r->size - off < sizeof(b))
		return (-1);
	if (is_write) {
		put32(b, 0, *v);
		return (pwrite(f->fd, b, sizeof(b), at) == (ssize_t)sizeof(b) ?
		    0 : -1);
	}
	if (pread(f->fd, b, sizeof(b), at) != (ssize_t)sizeof(b))
		return (-1);
	*v = get32(b, 0);
	return (0);
}

/*
 * Wait for the operational register at reg (op its base) to read as want
 * in its bits mask, XHCI_WAIT_MS at most.  0, or -1 with *v the last
 * read.
 */
static int
xhci_wait(const struct vfio_fn *f, uint64_t reg, uint32_t mask,
    uint32_t want, uint32_t *v)
{
	struct timespec	t0, nap = { 0, 1000000 };

	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		if (reg32(f, VFIO_PCI_BAR0_REGION_INDEX, reg, v, 0) != 0)
			return (-1);
		if ((*v & mask) == want)
			return (0);
		if (ms_since(&t0) > XHCI_WAIT_MS)
			return (-1);
		(void)nanosleep(&nap, NULL);
	}
}

/*
 * The xHCI class reset (xHCI 1.2, 4.2, 5.4.1 and 5.4.2), for a
 * controller neither VFIO reset reaches, the one function of its slot,
 * through BAR0, its operational registers past CAPLENGTH, as Linux's
 * xhci_reset: Run/Stop cleared and the halt awaited; HCRST set, 1 ms (an
 * Intel controller's), HCRST awaited clear, then Controller Not Ready.
 * It resets the controller's registers, its rings and its ports; its
 * config space the VMM reads after it.
 */
static int
xhci_reset(const struct vfio_fn *f)
{
	struct timespec	t0, nap = { 0, 1000000 };
	uint32_t	cap, cmd, v = 0;
	uint64_t	op;

	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	if (reg32(f, VFIO_PCI_BAR0_REGION_INDEX, 0, &cap, 0) != 0 ||
	    (op = cap & 0xff) < XHCI_CAP_MIN ||
	    reg32(f, VFIO_PCI_BAR0_REGION_INDEX, op + XHCI_USBCMD, &cmd,
	    0) != 0) {
		warnx("vfio: no reset: %s: xHCI registers unread", f->addr);
		return (VMM_EXIT_GPU_RESET);
	}
	cmd &= ~XHCI_CMD_RUN;
	if (reg32(f, VFIO_PCI_BAR0_REGION_INDEX, op + XHCI_USBCMD, &cmd,
	    1) != 0 || xhci_wait(f, op + XHCI_USBSTS, XHCI_STS_HCH,
	    XHCI_STS_HCH, &v) != 0) {
		warnx("vfio: no reset: %s: xHCI did not halt (USBSTS 0x%x)",
		    f->addr, v);
		return (VMM_EXIT_GPU_RESET);
	}
	cmd |= XHCI_CMD_HCRST;
	if (reg32(f, VFIO_PCI_BAR0_REGION_INDEX, op + XHCI_USBCMD, &cmd,
	    1) != 0) {
		warnx("vfio: no reset: %s: xHCI HCRST not written", f->addr);
		return (VMM_EXIT_GPU_RESET);
	}
	(void)nanosleep(&nap, NULL);
	if (xhci_wait(f, op + XHCI_USBCMD, XHCI_CMD_HCRST, 0, &v) != 0 ||
	    xhci_wait(f, op + XHCI_USBSTS, XHCI_STS_CNR, 0, &v) != 0) {
		warnx("vfio: no reset: %s: xHCI HCRST did not end (0x%x)",
		    f->addr, v);
		return (VMM_EXIT_GPU_RESET);
	}
	warnx("vfio: %s xHCI HCRST ok, %lld ms", f->addr, ms_since(&t0));
	return (0);
}

/* Whether f is an xHCI by its class, read from its config space. */
static int
is_xhci(const struct vfio_fn *f)
{
	uint32_t	v;

	return (reg32(f, VFIO_PCI_CONFIG_REGION_INDEX, PCI_CLASS_REVISION,
	    &v, 0) == 0 && (v >> 8) == XHCI_CLASS);
}

/*
 * The reset when VFIO cannot reset a slot's functions one by one: the
 * hot reset; when it reaches none, and the slot is one xHCI (n its
 * functions, f0 the first), the class reset.
 */
static int
reset_hard(const struct vfio_fn *f0, int n, const char *why)
{
	int	rv;

	if ((rv = hot_reset(f0, why)) != VMM_EXIT_GPU_RESET || n != 1 ||
	    !is_xhci(f0))
		return (rv);
	return (xhci_reset(f0));
}

/*
 * The reset before start, a device at a time in slot order:
 * VFIO_DEVICE_RESET of each of its functions in -A's order when VFIO reset
 * each at its open (VFIO_DEVICE_FLAGS_RESET); else, or when one fails,
 * reset_hard.
 */
static int
reset_slot(int slot)
{
	struct timespec	 t0;
	struct vfio_fn	*f0 = NULL;
	int		 i, n = 0, alone = 1;

	for (i = 0; i < vf.nfn; i++) {
		if (vf.fn[i].slot != slot)
			continue;
		if (f0 == NULL)
			f0 = &vf.fn[i];
		n++;
		if (!(vf.fn[i].info.flags & VFIO_DEVICE_FLAGS_RESET))
			alone = 0;
	}
	if (!alone)
		return (reset_hard(f0, n, "a function VFIO cannot reset "
		    "alone"));
	for (i = 0; i < vf.nfn; i++) {
		if (vf.fn[i].slot != slot)
			continue;
		(void)clock_gettime(CLOCK_MONOTONIC, &t0);
		if (ioctl(vf.fn[i].fd, VFIO_DEVICE_RESET) != 0) {
			warn("vfio: %s: VFIO_DEVICE_RESET", vf.fn[i].addr);
			return (reset_hard(f0, n, "a VFIO_DEVICE_RESET "
			    "failed"));
		}
		warnx("vfio: %s VFIO_DEVICE_RESET ok, %lld ms", vf.fn[i].addr,
		    ms_since(&t0));
	}
	return (0);
}

static int
reset(void)
{
	int	s, rv;

	for (s = VFIO_SLOT; s < VFIO_SLOT + vf.nslot; s++)
		if ((rv = reset_slot(s)) != 0)
			return (rv);
	return (0);
}

/*
 * A function's config space, whole, through its config region, after
 * the reset: the copy holds nothing a former guest left.
 */
static int
cfg_read(struct vfio_fn *f)
{
	const struct vfio_region_info	*r;
	ssize_t				 n;
	size_t				 got;

	r = &f->region[VFIO_PCI_CONFIG_REGION_INDEX];
	f->cfg_len = r->size < VFIO_CFG_MAX ? (size_t)r->size : VFIO_CFG_MAX;
	if (f->cfg_len < PCI_STD_HEADER_SIZEOF) {
		warnx("vfio: %s: config space of %zu bytes", f->addr,
		    f->cfg_len);
		return (VMM_EXIT_GPU);
	}
	for (got = 0; got < f->cfg_len; got += (size_t)n) {
		n = pread(f->fd, f->cfg + got, f->cfg_len - got,
		    (off_t)(r->offset + got));
		if (n < 0 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n <= 0) {
			warnx("vfio: %s: config space read: %s", f->addr,
			    n < 0 ? strerror(errno) : "short");
			return (VMM_EXIT_GPU);
		}
	}
	return (0);
}

/*
 * ATS on is the gate's check 8 refused at attach: the device would cache
 * the IOMMU's translations and send requests the IOMMU does not check
 * again.  The kernel turns it on when it attaches a paging domain
 * (intel/iommu.c, domain_context_mapping), which VFIO_SET_IOMMU did;
 * VFIO passes the capability's reads through (vfio_pci_config.c).  The
 * walk is bounded: each capability is past the last and in the space.
 */
static int
ats_off(const struct vfio_fn *f)
{
	uint32_t	hdr;
	size_t		off = VFIO_ECAP_START, prev = 0;

	while (off >= VFIO_ECAP_START && off > prev &&
	    off + PCI_ATS_CTRL + 2 <= f->cfg_len) {
		hdr = cfg32(f, off);
		if (hdr == 0 || hdr == 0xffffffffU)
			break;
		if (PCI_EXT_CAP_ID(hdr) == PCI_EXT_CAP_ID_ATS &&
		    (cfg16(f, off + PCI_ATS_CTRL) & PCI_ATS_CTRL_ENABLE)) {
			warnx("vfio: %s: ATS is on after the attach (the "
			    "gate's check 8)", f->addr);
			return (VMM_EXIT_GPU_ATS);
		}
		prev = off;
		off = PCI_EXT_CAP_NEXT(hdr);
	}
	return (0);
}

/*
 * Guest RAM mapped for the device's DMA, once: IOVA 0 to its end, read
 * and write.  The map pins every page (vfio_pin_pages_remote), so it
 * takes the time to fault in all of guest RAM; said.
 */
static int
dma_map(struct vm *vm, int container)
{
	struct vfio_iommu_type1_dma_map	map;
	struct timespec			t0;

	memset(&map, 0, sizeof(map));
	map.argsz = sizeof(map);
	map.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
	map.vaddr = (uint64_t)(uintptr_t)vm->ram;
	map.iova = 0;
	map.size = vm->ram_size;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	if (ioctl(container, VFIO_IOMMU_MAP_DMA, &map) != 0) {
		warn("vfio: VFIO_IOMMU_MAP_DMA of guest RAM");
		return (VMM_EXIT_GPU);
	}
	warnx("vfio: guest RAM mapped for DMA, IOVA 0 to 0x%llx, %zu MiB, "
	    "pinned in %lld ms", (unsigned long long)(vm->ram_size - 1),
	    vm->ram_size >> 20, ms_since(&t0));
	return (0);
}

/*
 * A capability of the device's in config space's first 256 bytes, by
 * its id: its offset, or 0.  The walk is bounded: each pointer past the
 * header, inside the 256 bytes, at most VFIO_CAP_TTL of them.
 */
static size_t
cap_find(const struct vfio_fn *f, uint8_t id)
{
	size_t	at;
	int	hops;

	if (!(cfg16(f, PCI_STATUS) & PCI_STATUS_CAP_LIST))
		return (0);
	at = f->cfg[PCI_CAPABILITY_LIST] & ~3U;
	for (hops = 0; hops < VFIO_CAP_TTL && at >= PCI_STD_HEADER_SIZEOF &&
	    at + 2 <= PCI_CFG_SPACE_SIZE; hops++) {
		if (f->cfg[at] == id)
			return (at);
		at = f->cfg[at + PCI_CAP_LIST_NEXT] & ~3U;
	}
	return (0);
}

/*
 * The PCI Express capability the guest sees: the device's, as a
 * root-complex integrated endpoint with no link, no slot and no port
 * registers; Device Capabilities without FLR, so the guest cannot reset
 * the function through config space; Device Control and Device Control 2
 * the guest's to write in the bus's copy, the FLR bit never; the status
 * registers 0.  Its length, or 0 when the device has none.
 */
static size_t
pcie_cap(struct vfio_fn *f)
{
	size_t		at, len;
	uint16_t	flags;
	uint32_t	devcap;

	if ((at = cap_find(f, PCI_CAP_ID_EXP)) == 0)
		return (0);
	flags = cfg16(f, at + PCI_EXP_FLAGS);
	len = (flags & PCI_EXP_FLAGS_VERS) >= 2 ?
	    PCI_CAP_EXP_RC_ENDPOINT_SIZEOF_V2 :
	    PCI_CAP_EXP_RC_ENDPOINT_SIZEOF_V1;
	if (at + len > PCI_CFG_SPACE_SIZE)
		return (0);
	memset(f->pcie, 0, sizeof(f->pcie));
	memset(f->pcie_wm, 0, sizeof(f->pcie_wm));
	memcpy(f->pcie, f->cfg + at, PCI_EXP_LNKCAP);
	put16(f->pcie, PCI_EXP_FLAGS, (uint16_t)((flags & PCI_EXP_FLAGS_VERS) |
	    PCI_EXP_TYPE_RC_END << 4));
	devcap = cfg32(f, at + PCI_EXP_DEVCAP) & ~(uint32_t)PCI_EXP_DEVCAP_FLR;
	put32(f->pcie, PCI_EXP_DEVCAP, devcap);
	put16(f->pcie, PCI_EXP_DEVSTA, 0);
	put16(f->pcie_wm, PCI_EXP_DEVCTL,
	    (uint16_t)~PCI_EXP_DEVCTL_BCR_FLR);
	if (len == PCI_CAP_EXP_RC_ENDPOINT_SIZEOF_V2) {
		put32(f->pcie, PCI_EXP_DEVCAP2, cfg32(f, at + PCI_EXP_DEVCAP2));
		put16(f->pcie, PCI_EXP_DEVCTL2, cfg16(f, at + PCI_EXP_DEVCTL2));
		put16(f->pcie_wm, PCI_EXP_DEVCTL2, 0xffff);
	}
	return (len);
}

/*
 * The device's MSI-X capability, read once: its table and its PBA, each
 * inside its BAR, else -1; a mapped BAR's pages that hold them trapped,
 * whole pages, so they exit even when the BAR is mapped; and, when VFIO
 * offers the index, the bus's MSI-X where the device has it, the table's
 * vectors up to PCI_MSIX_MAX, inside the pages trapped, the guest told of
 * no more: VFIO's count is the table's size (vfio_pci_get_irq_count).
 */
static int
msix_traps(const struct vfio_fn *f, struct pci_func *pf)
{
	struct pci_range	*t;
	uint64_t		 off, len, end;
	uint32_t		 reg;
	size_t			 at;
	int			 n, k, bir;

	if ((at = cap_find(f, PCI_CAP_ID_MSIX)) == 0 ||
	    at + PCI_CAP_MSIX_SIZEOF > PCI_CFG_SPACE_SIZE)
		return (0);
	n = (cfg16(f, at + PCI_MSIX_FLAGS) & PCI_MSIX_FLAGS_QSIZE) + 1;
	for (k = 0; k < PCI_TRAP_MAX; k++) {
		reg = cfg32(f, at + (k == 0 ? PCI_MSIX_TABLE : PCI_MSIX_PBA));
		bir = (int)(reg & PCI_MSIX_TABLE_BIR);
		off = reg & PCI_MSIX_TABLE_OFFSET;
		if (k == 0) {
			pf->msix_bar = bir;
			pf->msix_tab = off;
		} else {
			pf->msix_pba_bar = bir;
			pf->msix_pba = off;
		}
		len = k == 0 ? (uint64_t)n * PCI_MSIX_ENTRY_SIZE :
		    (uint64_t)(n + 63) / 64 * 8;
		end = (off + len + PCI_BAR_MIN - 1) & ~(PCI_BAR_MIN - 1);
		off &= ~(PCI_BAR_MIN - 1);
		if (bir >= PCI_BAR_MAX || end > pf->bar[bir].size) {
			warnx("vfio: %s: MSI-X %s outside BAR %d", f->addr,
			    k == 0 ? "table" : "PBA", bir);
			return (-1);
		}
		if (pf->bar[bir].host == NULL)
			continue;
		t = &pf->bar[bir].trap[k];
		t->off = off;
		t->len = end - off;
	}
	if (f->irq[VFIO_PCI_MSIX_IRQ_INDEX].count != 0)
		pf->nvec = n > PCI_MSIX_MAX ? PCI_MSIX_MAX : n;
	return (0);
}

/*
 * A memory BAR VFIO lets the VMM map, mapped whole, shared, read-write,
 * from the device's descriptor, at a host address aligned to its size
 * up to 1 GiB: an address range reserved PROT_NONE, the BAR mapped over
 * it, the slack on each side unmapped, so no read-write memory is left
 * beside it.  The host and the guest address then agree at 2 MiB and
 * 1 GiB, and VFIO inserts large pages (vfio_pci_core.c,
 * vfio_pci_mmap_huge_fault) where the kernel has them.  Whole means
 * NVIDIA's config mirror in BAR0 too: the guest's, unfiltered.
 */
static int
bar_map(struct vfio_fn *f, int i, uint64_t size)
{
	uint8_t		*resv, *p;
	uintptr_t	 a;
	uint64_t	 align;

	align = size < (1ULL << 30) ? size : 1ULL << 30;
	resv = mmap(NULL, size + align, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (resv == MAP_FAILED) {
		warn("vfio: %s: BAR %d: reserving %llu bytes", f->addr, i,
		    (unsigned long long)(size + align));
		return (VMM_EXIT_GPU);
	}
	a = ((uintptr_t)resv + align - 1) & ~(uintptr_t)(align - 1);
	p = mmap((void *)a, size, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_FIXED, f->fd, (off_t)f->region[i].offset);
	if (p == MAP_FAILED) {
		warn("vfio: %s: BAR %d: mmap", f->addr, i);
		(void)munmap(resv, size + align);
		return (VMM_EXIT_GPU);
	}
	if ((uint8_t *)a > resv)
		(void)munmap(resv, (size_t)((uint8_t *)a - resv));
	if (resv + size + align > p + size)
		(void)munmap(p + size, (size_t)(resv + size + align -
		    (p + size)));
	f->map[i] = p;
	f->map_len[i] = size;
	return (0);
}

/*
 * A function's BARs, as the guest gets them: each memory BAR at the
 * device's size, a page at least, its type the device's; a BAR VFIO
 * lets the VMM map is mapped, the rest exit to bar_io.  A port BAR is
 * hidden: it reads 0 and sizes to 0.  The ROM BAR is never one.
 */
static int
bars(struct vfio_fn *f, struct pci_func *pf)
{
	const struct vfio_region_info	*r;
	uint64_t			 size;
	uint32_t			 reg;
	int				 i, rv, is64;

	for (i = 0; i < PCI_BAR_MAX; i++) {
		reg = cfg32(f, PCI_BASE_ADDRESS_0 + 4 * (size_t)i);
		r = &f->region[i];
		if ((reg & PCI_BASE_ADDRESS_SPACE_IO) || r->size == 0)
			continue;
		is64 = (reg & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
		    PCI_BASE_ADDRESS_MEM_TYPE_64;
		size = r->size < PCI_BAR_MIN ? PCI_BAR_MIN : r->size;
		if ((size & (size - 1)) != 0 ||
		    (is64 && i + 1 == PCI_BAR_MAX)) {
			warnx("vfio: %s: BAR %d of %llu bytes", f->addr, i,
			    (unsigned long long)r->size);
			return (VMM_EXIT_GPU);
		}
		pf->bar[i].size = size;
		pf->bar[i].is64 = is64;
		pf->bar[i].prefetch =
		    (reg & PCI_BASE_ADDRESS_MEM_PREFETCH) != 0;
		if ((r->flags & VFIO_REGION_INFO_FLAG_MMAP) &&
		    (rv = bar_map(f, i, size)) != 0)
			return (rv);
		pf->bar[i].host = f->map[i];
		if (is64)
			i++;
	}
	return (msix_traps(f, pf) == 0 ? 0 : VMM_EXIT_GPU);
}

/*
 * A BAR access that exits, a trapped page's or an unmapped BAR's: the
 * device's region, read or written at the offset with preadv or pwritev.
 * Past the device's own size (a BAR under a page, given a page), or when
 * the region refuses, a read is all ones and a write is dropped; the
 * first refusal said.
 */
static void
bar_io(struct vm *vm, void *arg, int bar, uint64_t off, uint32_t len,
    uint8_t *data, int is_write)
{
	struct vfio_fn		*f = arg;
	const struct vfio_region_info *r = &f->region[bar];
	struct iovec		 iov;
	ssize_t			 n = -1;
	int			 in;

	(void)vm;
	iov.iov_base = data;
	iov.iov_len = len;
	if ((in = off < r->size && len <= r->size - off))
		n = is_write ? pwritev(f->fd, &iov, 1, (off_t)(r->offset +
		    off)) : preadv(f->fd, &iov, 1, (off_t)(r->offset + off));
	if (n == (ssize_t)len)
		return;
	if (!is_write)
		memset(data, 0xff, len);
	/* Any vcpu's, outside the bus lock: the latch is atomic. */
	if (!__atomic_exchange_n(&f->said, 1, __ATOMIC_RELAXED))
		warnx("vfio: %s: BAR %d at 0x%llx, %u bytes: %s", f->addr, bar,
		    (unsigned long long)off, len, !in ?
		    "past the device's BAR" : n < 0 ? strerror(errno) :
		    "short");
}

/*
 * The command register's three bits, for the device, through its config
 * region; the rest of the register is the device's as read after the
 * reset.  A write VFIO refuses leaves the bus's copy and the device
 * apart: the VMM's failure.
 */
static void
cmd_set(struct vm *vm, void *arg, uint16_t cmd)
{
	struct vfio_fn	*f = arg;
	struct iovec	 iov;
	uint8_t		 b[2];

	put16(b, 0, (uint16_t)(f->cmd | (cmd & VFIO_CMD_FWD)));
	iov.iov_base = b;
	iov.iov_len = sizeof(b);
	if (pwritev(f->fd, &iov, 1, (off_t)(f->region[
	    VFIO_PCI_CONFIG_REGION_INDEX].offset + PCI_COMMAND)) !=
	    (ssize_t)sizeof(b)) {
		warn("vfio: %s: the command register", f->addr);
		vm_halt(vm, VMM_HALT_FAILURE);
	}
}

/*
 * VFIO_DEVICE_SET_IRQS on a function's interrupt index for VFIO's action:
 * n eventfds from efd, or with n 0 none, which for the trigger turns the
 * index off (vfio_pci_set_intx_trigger, vfio_pci_set_msi_trigger).
 */
static int
irq_set(struct vfio_fn *f, uint32_t index, uint32_t action, int n,
    const int *efd)
{
	union {
		struct vfio_irq_set	s;
		char			b[sizeof(struct vfio_irq_set) +
					    PCI_MSIX_MAX * sizeof(int32_t)];
	}			 u;
	struct vfio_irq_set	*s = &u.s;
	int32_t			 fd;
	int			 i;

	if (n < 0 || n > PCI_MSIX_MAX)
		return (-1);
	memset(&u, 0, sizeof(u));
	s->argsz = (uint32_t)(sizeof(*s) + (size_t)n * sizeof(fd));
	s->flags = (n == 0 ? VFIO_IRQ_SET_DATA_NONE :
	    VFIO_IRQ_SET_DATA_EVENTFD) | action;
	s->index = index;
	s->start = 0;
	s->count = (uint32_t)n;
	for (i = 0; i < n; i++) {
		fd = efd[i];
		memcpy(s->data + (size_t)i * sizeof(fd), &fd, sizeof(fd));
	}
	return (ioctl(f->fd, VFIO_DEVICE_SET_IRQS, s));
}

/*
 * INTx's irqfd on the function's GSI with its resample eventfd (on 1),
 * or taken off, which lowers the GSI when it was the line's last
 * (virt/kvm/eventfd.c, irqfd_resampler_shutdown).
 */
static int
resample(struct vm *vm, struct vfio_fn *f, int on)
{
	struct kvm_irqfd	irqfd;

	memset(&irqfd, 0, sizeof(irqfd));
	irqfd.fd = (uint32_t)f->intx_efd;
	irqfd.gsi = (uint32_t)f->gsi;
	if (on) {
		irqfd.flags = KVM_IRQFD_FLAG_RESAMPLE;
		irqfd.resamplefd = (uint32_t)f->intx_rfd;
	} else
		irqfd.flags = KVM_IRQFD_FLAG_DEASSIGN;
	return (ioctl(vm->vm_fd, KVM_IRQFD, &irqfd));
}

/*
 * A function's INTx line, wired in the host kernel: KVM raises its GSI
 * when VFIO writes the trigger eventfd, and writes the resample eventfd
 * when the guest ends the interrupt, which VFIO takes as its unmask.
 * VFIO masks the line at each interrupt, so a level the guest has not
 * ended never storms the host.  The resample needs the full in-kernel
 * irqchip (arch_vm_init).  The irqfd first, so no interrupt VFIO sends
 * finds no line; three calls.  Returns 0, or -1.
 */
static int
intx_on(struct vm *vm, struct vfio_fn *f)
{
	if (resample(vm, f, 1) != 0) {
		warn("vfio: %s: KVM_IRQFD on GSI %d", f->addr, f->gsi);
		return (-1);
	}
	if (irq_set(f, VFIO_PCI_INTX_IRQ_INDEX, VFIO_IRQ_SET_ACTION_TRIGGER,
	    1, &f->intx_efd) != 0 || irq_set(f, VFIO_PCI_INTX_IRQ_INDEX,
	    VFIO_IRQ_SET_ACTION_UNMASK, 1, &f->intx_rfd) != 0) {
		warn("vfio: %s: VFIO refuses INTx", f->addr);
		return (-1);
	}
	return (0);
}

/*
 * The line made at setup: its two eventfds, then wired.  A line VFIO
 * refuses is never declared unwired: the VMM ends.
 */
static int
intx(struct vm *vm, struct vfio_fn *f)
{
	if (f->pci == NULL || (f->gsi = pci_intx(f->pci)) < 0)
		return (0);
	if ((f->intx_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0 ||
	    (f->intx_rfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) {
		warn("vfio: %s: eventfd", f->addr);
		return (VMM_EXIT_GPU);
	}
	return (intx_on(vm, f) != 0 ? VMM_EXIT_GPU : 0);
}

/* VFIO's interrupt index of a mode. */
static uint32_t
irq_index(int mode)
{
	return (mode == PCI_IRQ_MSIX ? VFIO_PCI_MSIX_IRQ_INDEX :
	    mode == PCI_IRQ_MSI ? VFIO_PCI_MSI_IRQ_INDEX :
	    VFIO_PCI_INTX_IRQ_INDEX);
}

/*
 * The guest has switched the function's interrupts to mode, n vectors at
 * efd (pci.c, mirror).  VFIO takes one kind at a time, so the old one
 * goes first: MSI or MSI-X off, or INTx's line off and its resample
 * irqfd taken off, which lowers the GSI.  Then the new one: MSI's or
 * MSI-X's vectors all at once, each eventfd VFIO's trigger, so a later
 * unmask costs the host no interrupt setup; or INTx's line again.  A
 * function with no line has no INTx to turn off or on.  The calls made,
 * each a change of the budget's, in *calls; returns 0, or -1: the
 * VMM's failure.
 */
static int
irq_mode(struct vm *vm, void *arg, int mode, int n, const int *efd,
    uint32_t *calls)
{
	struct vfio_fn	*f = arg;

	*calls = 0;
	if (f->mode != PCI_IRQ_INTX) {
		(*calls)++;
		if (irq_set(f, irq_index(f->mode), VFIO_IRQ_SET_ACTION_TRIGGER,
		    0, NULL) != 0) {
			warn("vfio: %s: VFIO_DEVICE_SET_IRQS %s off", f->addr,
			    f->mode == PCI_IRQ_MSIX ? "MSI-X" : "MSI");
			return (-1);
		}
	} else if (f->intx_efd >= 0) {
		*calls += 2;
		if (irq_set(f, VFIO_PCI_INTX_IRQ_INDEX,
		    VFIO_IRQ_SET_ACTION_TRIGGER, 0, NULL) != 0 ||
		    resample(vm, f, 0) != 0) {
			warn("vfio: %s: INTx off", f->addr);
			return (-1);
		}
	}
	f->mode = PCI_IRQ_INTX;
	if (mode != PCI_IRQ_INTX) {
		(*calls)++;
		if (irq_set(f, irq_index(mode), VFIO_IRQ_SET_ACTION_TRIGGER, n,
		    efd) != 0) {
			warn("vfio: %s: VFIO_DEVICE_SET_IRQS %s, %d vector%s",
			    f->addr, mode == PCI_IRQ_MSIX ? "MSI-X" : "MSI", n,
			    n == 1 ? "" : "s");
			return (-1);
		}
	} else if (f->intx_efd >= 0) {
		*calls += 3;
		if (intx_on(vm, f) != 0)
			return (-1);
	}
	f->mode = mode;
	return (0);
}

/*
 * The device's plain MSI as the guest gets it, the VMM's own
 * capability on the bus's vectors (pci.c), offered when the device has
 * the capability and VFIO the index: VFIO's count of vectors, 1 <<
 * QMASK (vfio_pci_get_irq_count), 64-bit and masking as the device's.
 * MSI-X is msix_traps'.
 */
static void
vecs(const struct vfio_fn *f, struct pci_func *pf)
{
	uint16_t	flags;
	size_t		at;

	if ((at = cap_find(f, PCI_CAP_ID_MSI)) == 0 ||
	    at + PCI_MSI_FLAGS + 2 > PCI_CFG_SPACE_SIZE ||
	    f->irq[VFIO_PCI_MSI_IRQ_INDEX].count == 0)
		return;
	flags = cfg16(f, at + PCI_MSI_FLAGS);
	pf->msi = (int)f->irq[VFIO_PCI_MSI_IRQ_INDEX].count;
	pf->msi64 = (flags & PCI_MSI_FLAGS_64BIT) != 0;
	pf->msi_mask = (flags & PCI_MSI_FLAGS_MASKBIT) != 0;
}

/*
 * Slot s's functions on bus 0, at their places (vfio_place: the host's
 * function numbers less the lowest, so function 0 is there), in function
 * order, as the bus asks: its ids, its BARs, of the device's
 * capabilities its PCI Express alone, rewritten, and the VMM's own MSI
 * and MSI-X in place of the device's, an INTx line when it has a pin
 * and VFIO offers the index, and the multifunction bit when the device
 * has more than one.
 */
static int
slot_add(struct vm *vm, int s)
{
	struct pci_func	 pf;
	struct pci_cap	 cap;
	struct vfio_fn	*f, *by_fn[VFIO_FN_MAX] = { NULL };
	int		 i, n, nf = 0, rv;

	for (i = 0; i < vf.nfn; i++)
		if (vf.fn[i].slot == s) {
			by_fn[vf.fn[i].fn] = &vf.fn[i];
			nf++;
		}
	for (n = 0; n < VFIO_FN_MAX; n++) {
		if ((f = by_fn[n]) == NULL)
			continue;
		memset(&pf, 0, sizeof(pf));
		pf.dev = (uint8_t)s;
		pf.fn = (uint8_t)n;
		pf.vendor = cfg16(f, PCI_VENDOR_ID);
		pf.device = cfg16(f, PCI_DEVICE_ID);
		pf.subvendor = cfg16(f, PCI_SUBSYSTEM_VENDOR_ID);
		pf.subdevice = cfg16(f, PCI_SUBSYSTEM_ID);
		pf.revision = f->cfg[PCI_REVISION_ID];
		pf.class = cfg32(f, PCI_CLASS_REVISION) >> 8;
		pf.multi = nf > 1;
		pf.io = bar_io;
		pf.arg = f;
		pf.cmd = cmd_set;
		pf.irq = irq_mode;
		pf.intx = f->cfg[PCI_INTERRUPT_PIN] != 0 &&
		    f->irq[VFIO_PCI_INTX_IRQ_INDEX].count == 1;
		if ((cap.len = (uint8_t)pcie_cap(f)) != 0) {
			cap.data = f->pcie;
			cap.wmask = f->pcie_wm;
			pf.cap = &cap;
			pf.ncap = 1;
		}
		f->cmd = cfg16(f, PCI_COMMAND) &
		    ~(PCI_COMMAND_IO | VFIO_CMD_FWD);
		if ((rv = bars(f, &pf)) != 0)
			return (rv);
		vecs(f, &pf);
		if ((f->pci = pci_add(vm, &pf)) == NULL) {
			warnx("vfio: %s: not on the bus", f->addr);
			return (VMM_EXIT_GPU);
		}
		warnx("vfio: %s is 00:%02x.%d, INTx %s, MSI %d, MSI-X %d",
		    f->addr, s, n, pci_intx(f->pci) < 0 ? "none" :
		    "on its own GSI", pf.msi, pf.nvec);
	}
	return (0);
}

/* Each device on the bus, a slot each from VFIO_SLOT, in slot order. */
static int
bus_add(struct vm *vm)
{
	int	s, rv;

	for (s = VFIO_SLOT; s < VFIO_SLOT + vf.nslot; s++)
		if ((rv = slot_add(vm, s)) != 0)
			return (rv);
	return (0);
}

/* One eventfd on a function's interrupt index, VFIO's to write. */
static int
signal_set(struct vfio_fn *f, uint32_t index, int *efd)
{
	if ((*efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) {
		warn("vfio: %s: eventfd", f->addr);
		return (VMM_EXIT_GPU);
	}
	if (irq_set(f, index, VFIO_IRQ_SET_ACTION_TRIGGER, 1, efd) != 0) {
		warn("vfio: %s: VFIO_DEVICE_SET_IRQS %s", f->addr,
		    index == VFIO_PCI_ERR_IRQ_INDEX ? "error" : "request");
		return (VMM_EXIT_GPU);
	}
	return (0);
}

/*
 * The error and request signals' thread.  An error is a notice after the
 * fact: VFIO's handler signals and answers that the device can recover
 * (vfio_pci_core_aer_err_detected), and the host's recovery goes on
 * without waiting for this thread, so the link may be reset already.  The
 * VM is stopped when the thread sees it; the reset at its end, and the
 * card held until power-off, are the boundary.  A request (the host
 * unbinding the device) stops it clean, and the VMM's exit closes the
 * device so the unbind goes on.  Each fire is said once, with its
 * function, and read to zero.  No guest-written data is parsed here.
 */
static void *
signal_thread(void *arg)
{
	struct pollfd	pfd[VFIO_POLL_MAX];
	struct vfio_fn	*f;
	uint64_t	n;
	int		i, k, np, why;

	(void)arg;
	for (;;) {
		np = 0;
		pfd[np].fd = vf.stop_efd;
		pfd[np++].events = POLLIN;
		for (i = 0; i < vf.nfn; i++) {
			pfd[np].fd = vf.fn[i].err_efd;
			pfd[np++].events = POLLIN;
			pfd[np].fd = vf.fn[i].req_efd;
			pfd[np++].events = POLLIN;
		}
		if (poll(pfd, (nfds_t)np, -1) < 0) {
			if (errno == EINTR)
				continue;
			warn("vfio: poll");
			return (NULL);
		}
		if (pfd[0].revents != 0)
			return (NULL);
		for (k = 1; k < np; k++) {
			if (!(pfd[k].revents & POLLIN))
				continue;
			f = &vf.fn[(k - 1) / 2];
			why = (k - 1) % 2 == 0 ? VMM_HALT_GPU_ERROR :
			    VMM_HALT_GPU_TAKEN;
			if (read(pfd[k].fd, &n, sizeof(n)) != sizeof(n))
				continue;
			warnx("vfio: %s: %s", f->addr,
			    why == VMM_HALT_GPU_ERROR ? "a device error, the "
			    "host's PCIe recovery" : "the host asks for the "
			    "device back");
			vm_halt(vf.vm, why);
		}
	}
}

/*
 * Each function's request eventfd, and its error eventfd when it is
 * PCIe (VFIO offers the error index on PCIe alone), then the thread,
 * before the filter.
 */
static int
signals(void)
{
	struct vfio_fn	*f;
	int		 i, rv;

	for (i = 0; i < vf.nfn; i++) {
		f = &vf.fn[i];
		if (f->irq[VFIO_PCI_REQ_IRQ_INDEX].count != 1) {
			warnx("vfio: %s: VFIO offers no request signal",
			    f->addr);
			return (VMM_EXIT_GPU);
		}
		if ((rv = signal_set(f, VFIO_PCI_REQ_IRQ_INDEX,
		    &f->req_efd)) != 0)
			return (rv);
		if (f->irq[VFIO_PCI_ERR_IRQ_INDEX].count == 1 &&
		    (rv = signal_set(f, VFIO_PCI_ERR_IRQ_INDEX,
		    &f->err_efd)) != 0)
			return (rv);
	}
	if ((vf.stop_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) {
		warn("vfio: eventfd");
		return (VMM_EXIT_GPU);
	}
	if ((rv = vm_io_thread(&vf.thread, signal_thread, NULL)) != 0) {
		warnx("vfio: pthread_create: %s", strerror(rv));
		return (VMM_EXIT_GPU);
	}
	vf.running = 1;
	return (0);
}

int
vfio_start(struct vm *vm, int container, const int *group, int ngroup)
{
	int	i, rv;

	vf.vm = vm;
	vf.group = group;
	vf.ngroup = ngroup;
	vf.kvm_dev = vf.stop_efd = -1;
	vf.running = 0;
	vm->vfio = 1;
	for (i = 0; i < VFIO_FN_MAX; i++) {
		vf.fn[i].fd = vf.fn[i].err_efd = vf.fn[i].req_efd = -1;
		vf.fn[i].intx_efd = vf.fn[i].intx_rfd = vf.fn[i].gsi = -1;
		vf.fn[i].mode = PCI_IRQ_INTX;
		vf.fn[i].pci = NULL;
		vf.fn[i].said = 0;
		memset(vf.fn[i].map, 0, sizeof(vf.fn[i].map));
	}
	if (ngroup < 1 || ngroup > VFIO_GROUP_MAX) {
		warnx("vfio: %d groups", ngroup);
		rv = VMM_EXIT_FAILURE;
		goto out;
	}
	if ((rv = attach(container)) != 0 ||
	    (rv = iova_ok(vm, container)) != 0 ||
	    (rv = limit_ok(vm)) != 0 ||
	    (rv = kvm_vfio(vm, container)) != 0)
		goto out;
	for (i = 0; i < vf.nfn; i++)
		if ((rv = fn_open(&vf.fn[i])) != 0)
			goto out;
	if ((rv = reset()) != 0)
		goto out;
	for (i = 0; i < vf.nfn; i++)
		if ((rv = cfg_read(&vf.fn[i])) != 0 ||
		    (rv = ats_off(&vf.fn[i])) != 0)
			goto out;
	if ((rv = dma_map(vm, container)) != 0 ||
	    (rv = bus_add(vm)) != 0)
		goto out;
	for (i = 0; i < vf.nfn; i++)
		if ((rv = intx(vm, &vf.fn[i])) != 0)
			goto out;
	if ((rv = signals()) != 0)
		goto out;
	warnx("vfio: the group%s and the container closed; %d device "
	    "descriptor%s kept", ngroup == 1 ? "" : "s", vf.nfn,
	    vf.nfn == 1 ? "" : "s");
out:
	/*
	 * Whatever the outcome: from here no ioctl reaches a group or a
	 * container, so the VMM can map, unmap or hot-reset nothing more.
	 */
	for (i = 0; i < ngroup && i < VFIO_GROUP_MAX; i++)
		(void)close(group[i]);
	vf.group = NULL;
	vf.ngroup = 0;
	(void)close(container);
	if (rv != 0)
		vfio_stop();
	return (rv);
}

int
vfio_fds(int *fd, int max)
{
	int	i, n = 0;

	for (i = 0; i < vf.nfn && n < max; i++)
		if (vf.fn[i].fd >= 0)
			fd[n++] = vf.fn[i].fd;
	return (n);
}

void
vfio_stop(void)
{
	uint64_t	one = 1;
	int		i, b;

	if (vf.vm == NULL)
		return;		/* never started: nothing is open */
	if (vf.running) {
		(void)write(vf.stop_efd, &one, sizeof(one));
		(void)pthread_join(vf.thread, NULL);
		vf.running = 0;
	}
	for (i = 0; i < VFIO_FN_MAX; i++) {
		close_fd(&vf.fn[i].err_efd);
		close_fd(&vf.fn[i].req_efd);
		close_fd(&vf.fn[i].intx_efd);
		close_fd(&vf.fn[i].intx_rfd);
		for (b = 0; b < PCI_BAR_MAX; b++)
			if (vf.fn[i].map[b] != NULL) {
				(void)munmap(vf.fn[i].map[b],
				    vf.fn[i].map_len[b]);
				vf.fn[i].map[b] = NULL;
			}
		close_fd(&vf.fn[i].fd);
	}
	close_fd(&vf.stop_efd);
	close_fd(&vf.kvm_dev);
}
