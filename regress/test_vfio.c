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
 * test_vfio — a whole GPU's setup and its function on the bus (vmm/vfio.c,
 * vmm/pci.c; doc/design-vm-vfio.md) on a fake VFIO and a
 * fake KVM that record each call, with real eventfds and each function's
 * regions in a memfd its descriptor reads, maps and writes.  The fake
 * device is the Ada's shape: its ids, a 16 MiB BAR 0 below 4 GiB, an 8
 * GiB and a 32 MiB prefetchable 64-bit BAR, a port BAR, a pin, power
 * management, MSI, PCI Express with FLR and a vendor capability, and
 * ATS among its extended ones.
 *
 * The setup: its order, the group, the container, the IOMMU, its
 * ranges, the limit, KVM's VFIO device and its file, the functions, the
 * reset, the config read, ATS, the map, the bus, INTx, the error and
 * request eventfds, the close; no map before the reset or the ATS
 * check.  Each refusal with its code and line: a group not viable, an
 * IOVA range that misses RAM, a limit one page short, a function that
 * is not PCI (VMM_EXIT_GPU); EPERM at VFIO_SET_IOMMU (VMM_EXIT_GPU_IR);
 * ATS Enable set (VMM_EXIT_GPU_ATS).  The map: one, IOVA 0 to RAM's end,
 * read and write, at the VMM's RAM.  The reset: every function reset by
 * VFIO at open gives a VFIO_DEVICE_RESET each in -A's order; one function
 * without, or a reset that fails, gives the hot reset with the group; a
 * device the probe lists outside -A refused with its name; no probe
 * answer, or one that lists more devices than fit, VMM_EXIT_GPU_RESET;
 * the line names the call and never a method.  The config read after
 * the reset: ATS that reads on before the reset and off after passes.
 * The container and the group closed whatever the outcome.  A write to
 * the error eventfd ends the run with VMM_EXIT_GPU_ERROR, to the request
 * eventfd with VMM_EXIT_GPU_TAKEN.  -A's list: 1 to 8 functions, each
 * 0000:bb:dd.f, a device a slot.  Two devices in two groups (the net
 * VM's NICs): each group attached, the IOMMU set once, KVM told each,
 * each function from the group that has it, a reset a device, a slot a
 * device; the hot reset with the groups of the devices it reaches, no
 * more (the fake refuses more, as the kernel); a function neither
 * group has, and a device without its function 0, refused.
 *
 * The function on the bus, read through the ECAM as the guest
 * reads it: the device's ids and class, Status's Capabilities List
 * alone, the ROM BAR 0, the port BAR reading 0 and sizing to 0, the
 * PCI Express capability alone, as a root-complex integrated endpoint
 * with no link and FLR clear, its Device Control the guest's but the FLR
 * bit, the extended space 0.  Command writes: of every write the guest
 * makes, only Memory Space Enable, Bus Master Enable and INTx Disable
 * reach the device's config region, over the rest of its register as
 * read after the reset; each BAR's memslots come after a Memory Space
 * Enable set reaches the device and go before a clear does, and move
 * with the BAR.  The BARs: the Ada's three placed (8 GiB at 64 GiB, 32
 * MiB at 72 GiB, 16 MiB below 4 GiB); a 64-bit BAR not prefetchable
 * below 4 GiB; one too large refused, its window named; each host
 * mapping aligned to its size up to 1 GiB, its reservation's slack
 * unmapped; an MSI-X table and PBA in the middle of a BAR: three
 * memslots around them, their pages served by the region; a BAR of
 * 256 bytes read across its end: all ones, said as past it.  INTx: four
 * functions INTA to INTD and GSIs 16 to 19, the _PRT naming the pin
 * the guest reads, an irqfd with a resample eventfd, VFIO's trigger the
 * irqfd's eventfd and its unmask the resample; Interrupt Pin and Line
 * never written to the device; a function with no INTx index no pin
 * and no _PRT entry; VFIO refusing INTx, -A without function 0, a fifth
 * INTx function on the slot and a ninth INTx line in the VM:
 * VMM_EXIT_GPU, the last two before any irqfd or SET_IRQS.  A
 * KVM_RUN EFAULT with a GPU passed through: exit 3, KVM_RUN once.  And
 * the filter with -V: madvise MADV_DONTNEED and KVM_SET_USER_MEMORY_REGION
 * answered, MADV_REMOVE kills; without, MADV_REMOVE answered.
 */

#define _GNU_SOURCE	/* memfd_create, MADV_REMOVE */

#include "vmm/pci.h"
#include "tally.h"
#include "lib/libcompat/le.h"

#include <linux/pci_regs.h>
#include <linux/vfio.h>

#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WATCHDOG_S	90
#define RAM		(4ULL << 20)	/* the fake guest's RAM */
#define CFG_OFF		0x10000ULL	/* the config region's, in a memfd */
#define BAR_OFF(i)	((uint64_t)((i) + 1) << 40)	/* a BAR region's */
#define MEMFD_SIZE	BAR_OFF(PCI_BAR_MAX + 1)
#define ATS_AT		0x110		/* the fake's ATS capability */
#define PCIE_AT		0x78		/* and its PCI Express one */
#define MSIX_AT		0xc8		/* and MSI-X, when it has it */
#define MSI_AT		0x6c		/* the guest's MSI, past PCI Express */
#define MSIX_GUEST	0x7c		/* and its MSI-X, past that */
#define DEV_CMD		PCI_COMMAND_SERR	/* its command, reset */
#define ECAM_AT(s, fn, reg) \
	(PCI_ECAM_BASE | (uint64_t)((s) << 3 | (fn)) << 12 | (reg))
#define ECAM(fn, reg)	ECAM_AT(2, fn, reg)


/* kvm.c's: the stop signal, main's; the arch backend, never reached. */
volatile sig_atomic_t	vmm_stop;

int
arch_vm_init(struct vm *v)
{
	(void)v;
	return (-1);
}

int
arch_handle_exit(struct vcpu *v)
{
	(void)v;
	return (-1);
}

/* --- the fake VFIO and KVM --- */

#define DEV_MAX		VFIO_FN_MAX
#define IRQFD_MAX	64
#define GSI_END		(PCI_GSI_BASE + PCI_GSI_MAX)
#define SLOT_MAX	(PCI_SLOT_BASE + PCI_SLOT_FNS * PCI_SLOT_FN)

/* A BAR of the fake's: its size, its type bits, VFIO lets it be mapped. */
struct fbar {
	uint64_t	size;
	uint32_t	type;
	int		mmap;
};

struct fdev {
	const char	*addr;
	int		 nopci;		/* VFIO_DEVICE_GET_INFO: not PCI */
	int		 noreset;	/* no VFIO_DEVICE_FLAGS_RESET */
	int		 reset_fails;	/* VFIO_DEVICE_RESET: EIO */
	int		 ats_before;	/* ATS Enable before the reset */
	int		 ats_after;	/* and after */
	int		 pcie;		/* has the error index */
	int		 intx0;		/* no INTx index: count 0 */
	int		 g;		/* the group that has it, of fk.group */
	int		 fd;		/* its descriptor, once opened */
	int		 efd[VFIO_PCI_NUM_IRQS];	/* the first trigger */
	int		 nefd[VFIO_PCI_NUM_IRQS];	/* and their number */
	int		 unmask;	/* INTx's unmask eventfd */
	int		 type;		/* VFIO's interrupt index on, or -1 */
};

/* A memslot as the fake KVM has it. */
struct fslot {
	uint64_t	gpa;
	uint64_t	size;
	uint64_t	host;
};

static struct {
	int				 nonviable;
	int				 eperm;		/* VFIO_SET_IOMMU */
	uint64_t			 iova_start;
	int				 noprobe;	/* hot reset info */
	int				 hot_many;	/* lists 40: ENOSPC */
	int				 hot_extra;	/* lists 01:00.7 */
	int				 nointx;	/* INTx refused */
	int				 msix;		/* MSI-X vectors */
	int				 msi_n;		/* VFIO's MSI count */
	int				 msi_mask;	/* MSI masks */
	struct fbar			 bar[PCI_BAR_MAX];
	int				 container, group[2];
	int				 ngroup;	/* -V's */
	struct fdev			 dev[DEV_MAX];
	int				 ndev;
	char				 log[4096];
	int				 nmap;
	struct vfio_iommu_type1_dma_map	 map;
	int				 hot_group[2], hot_count;
	int				 kvm_dev;
	struct fslot			 slot[SLOT_MAX];
	int				 nirqfd;	/* irqfds, last kept */
	int				 nunirqfd;	/* irqfds taken off */
	struct kvm_irqfd		 irqfd[IRQFD_MAX];
	int				 on[GSI_END];	/* its irqfd, or -1 */
	int				 nroute;	/* route tables sent */
	struct kvm_irq_routing_entry	 route[GSI_END];
	int				 nr;		/* and the last table */
	int				 nppoll;
	int				 ppoll_wait;	/* a ppoll that waits */
	int				 nsleep;	/* clock_nanosleep */
	clockid_t			 sleep_clock;
	int				 sleep_flags;
	struct timespec			 sleep_at;
	int				 sleep_items;	/* items() then */
	int				 sleep_held;	/* a lock held then */
	int				 nrun;		/* KVM_RUNs */
	int				 run_errno;
	int				 nbario;	/* BAR region I/O */
} fk;

static int	vmfd = -1, vcpufd = -1;	/* the fake KVM's VM and vcpu */

static void	logs(const char *, ...)
	__attribute__((__format__(__printf__, 1, 2)));

static void
logs(const char *fmt, ...)
{
	va_list	ap;
	size_t	n = strlen(fk.log);

	if (n > 0 && n < sizeof(fk.log) - 1)
		fk.log[n++] = ' ';
	va_start(ap, fmt);
	(void)vsnprintf(fk.log + n, sizeof(fk.log) - n, fmt, ap);
	va_end(ap);
}

static struct fdev *
dev_of(int fd)
{
	int	i;

	for (i = 0; fd >= 0 && i < fk.ndev; i++)
		if (fk.dev[i].fd == fd)
			return (&fk.dev[i]);
	return (NULL);
}

/*
 * A function's config space, written into its memfd: the Ada's ids and
 * BAR types, a pin, power management at 0x60, MSI at 0x68, PCI Express
 * at PCIE_AT (v2, an endpoint with a link, FLR), a vendor capability at
 * 0xb4, MSI-X at MSIX_AT when the fake has it (4 vectors, the table at
 * 0x2000 and the PBA at 0x8000 of BAR 0); then a vendor extended
 * capability and ATS, on or off.
 */
static void
cfg_write(struct fdev *d, int ats)
{
	uint8_t		cfg[4096];
	uint32_t	hdr;
	uint16_t	ctl;
	int		i;

	memset(cfg, 0, sizeof(cfg));
	le_put16(cfg + PCI_VENDOR_ID, 0x10de);
	le_put16(cfg + PCI_DEVICE_ID, 0x28b8);
	le_put16(cfg + PCI_COMMAND, DEV_CMD);
	le_put16(cfg + PCI_STATUS, PCI_STATUS_CAP_LIST |
	    PCI_STATUS_REC_MASTER_ABORT);
	le_put32(cfg + PCI_CLASS_REVISION, 0x030200a1);
	cfg[PCI_HEADER_TYPE] = fk.ndev > 1 ? PCI_HEADER_TYPE_MFD : 0;
	for (i = 0; i < PCI_BAR_MAX; i++)
		le_put32(cfg + PCI_BASE_ADDRESS_0 + 4 * i, fk.bar[i].type);
	le_put16(cfg + PCI_SUBSYSTEM_VENDOR_ID, 0x17aa);
	le_put16(cfg + PCI_SUBSYSTEM_ID, 0x22e9);
	le_put32(cfg + PCI_ROM_ADDRESS, 0xfff00001);
	cfg[PCI_CAPABILITY_LIST] = 0x60;
	cfg[PCI_INTERRUPT_LINE] = 0xff;
	cfg[PCI_INTERRUPT_PIN] = 1;
	cfg[0x60] = PCI_CAP_ID_PM;
	cfg[0x61] = 0x68;
	le_put16(cfg + 0x62, 0x0003);
	cfg[0x68] = PCI_CAP_ID_MSI;
	cfg[0x69] = PCIE_AT;
	le_put16(cfg + 0x6a, (uint16_t)(PCI_MSI_FLAGS_64BIT |
	    __builtin_ctz((unsigned)fk.msi_n) << 1 |
	    (fk.msi_mask ? PCI_MSI_FLAGS_MASKBIT : 0)));
	cfg[PCIE_AT] = PCI_CAP_ID_EXP;
	cfg[PCIE_AT + 1] = 0xb4;
	le_put16(cfg + PCIE_AT + PCI_EXP_FLAGS, 2 | PCI_EXP_TYPE_ENDPOINT << 4 |
	    PCI_EXP_FLAGS_SLOT);
	le_put32(cfg + PCIE_AT + PCI_EXP_DEVCAP,
	    0x00008fe1 | PCI_EXP_DEVCAP_FLR);
	le_put16(cfg + PCIE_AT + PCI_EXP_DEVCTL, 0x2810);
	le_put16(cfg + PCIE_AT + PCI_EXP_DEVSTA, 0x0004);
	le_put32(cfg + PCIE_AT + PCI_EXP_LNKCAP, 0x00411c43);
	le_put16(cfg + PCIE_AT + PCI_EXP_LNKSTA, 0x1043);
	le_put32(cfg + PCIE_AT + PCI_EXP_DEVCAP2, 0x00000802);
	cfg[0xb4] = PCI_CAP_ID_VNDR;
	cfg[0xb5] = fk.msix ? MSIX_AT : 0;
	cfg[0xb6] = 0x14;
	if (fk.msix) {
		cfg[MSIX_AT] = PCI_CAP_ID_MSIX;
		le_put16(cfg + MSIX_AT + PCI_MSIX_FLAGS,
		    (uint16_t)(fk.msix - 1));
		le_put32(cfg + MSIX_AT + PCI_MSIX_TABLE, 0x2000);
		le_put32(cfg + MSIX_AT + PCI_MSIX_PBA, 0x8000);
	}
	/* A vendor capability first, then ATS, the list's end. */
	hdr = PCI_EXT_CAP_ID_VNDR | 1 << 16 | (uint32_t)ATS_AT << 20;
	memcpy(cfg + 0x100, &hdr, 4);
	hdr = PCI_EXT_CAP_ID_ATS | 1 << 16;
	memcpy(cfg + ATS_AT, &hdr, 4);
	ctl = ats ? PCI_ATS_CTRL_ENABLE : 0;
	memcpy(cfg + ATS_AT + PCI_ATS_CTRL, &ctl, 2);
	if (pwrite(d->fd, cfg, sizeof(cfg), (off_t)CFG_OFF) != sizeof(cfg))
		err(1, "pwrite");
}

/* The Ada's BARs: 16 MiB, 8 GiB and 32 MiB of memory, a port BAR. */
static void
ada_bars(void)
{
	memset(fk.bar, 0, sizeof(fk.bar));
	fk.bar[0].size = 16ULL << 20;
	fk.bar[0].mmap = 1;
	fk.bar[1].size = 8ULL << 30;
	fk.bar[1].type = PCI_BASE_ADDRESS_MEM_TYPE_64 |
	    PCI_BASE_ADDRESS_MEM_PREFETCH;
	fk.bar[1].mmap = 1;
	fk.bar[3].size = 32ULL << 20;
	fk.bar[3].type = PCI_BASE_ADDRESS_MEM_TYPE_64 |
	    PCI_BASE_ADDRESS_MEM_PREFETCH;
	fk.bar[3].mmap = 1;
	fk.bar[5].size = 128;
	fk.bar[5].type = PCI_BASE_ADDRESS_SPACE_IO;
}

static int
fail(int e)
{
	errno = e;
	return (-1);
}

static int
fake_iommu_info(struct vfio_iommu_type1_info *info)
{
	struct vfio_iommu_type1_info_cap_iova_range	*r;
	size_t						 need;

	logs("info");
	need = sizeof(*info) + sizeof(*r) + 2 * sizeof(r->iova_ranges[0]);
	if (info->argsz < need) {
		info->argsz = (uint32_t)need;
		info->flags = VFIO_IOMMU_INFO_PGSIZES | VFIO_IOMMU_INFO_CAPS;
		info->cap_offset = 0;
		return (0);
	}
	info->flags = VFIO_IOMMU_INFO_PGSIZES | VFIO_IOMMU_INFO_CAPS;
	info->iova_pgsizes = 0x40201000ULL;
	info->cap_offset = sizeof(*info);
	r = (void *)((uint8_t *)info + sizeof(*info));
	r->header.id = VFIO_IOMMU_TYPE1_INFO_CAP_IOVA_RANGE;
	r->header.version = 1;
	r->header.next = 0;
	r->nr_iovas = 2;
	r->iova_ranges[0].start = fk.iova_start;
	r->iova_ranges[0].end = 0xfedfffffULL;
	r->iova_ranges[1].start = 0xfef00000ULL;
	r->iova_ranges[1].end = (1ULL << 39) - 1;
	return (0);
}

/* Whether o is on d's bus, where a bus reset from d reaches. */
static int
same_bus(const struct fdev *d, const struct fdev *o)
{
	return (strncmp(d->addr, o->addr, sizeof("0000:00") - 1) == 0);
}

/* The devices a bus reset from d reaches: their number. */
static int
reached(const struct fdev *d)
{
	int	i, n = 0;

	for (i = 0; i < fk.ndev; i++)
		n += same_bus(d, &fk.dev[i]);
	return (n);
}

/* The probe from d: each device on its bus, and 01:00.7 with hot_extra. */
static int
fake_hot_info(const struct fdev *d, struct vfio_pci_hot_reset_info *hi)
{
	unsigned	seg, bus, dv, fn;
	int		i, n = 0;

	logs("hotinfo");
	if (fk.noprobe)
		return (fail(ENODEV));
	/* More than argsz holds: the count alone (vfio_pci_core.c). */
	if (fk.hot_many) {
		hi->count = 40;
		return (fail(ENOSPC));
	}
	for (i = 0; i < fk.ndev; i++) {
		if (!same_bus(d, &fk.dev[i]))
			continue;
		if (sscanf(fk.dev[i].addr, "%x:%x:%x.%x", &seg, &bus, &dv,
		    &fn) != 4)
			return (fail(EINVAL));
		hi->devices[n].group_id = 7;
		hi->devices[n].segment = (uint16_t)seg;
		hi->devices[n].bus = (uint8_t)bus;
		hi->devices[n++].devfn = (uint8_t)(dv << 3 | fn);
	}
	if (fk.hot_extra) {
		hi->devices[n].group_id = 8;
		hi->devices[n].segment = 0;
		hi->devices[n].bus = 1;
		hi->devices[n++].devfn = 0 << 3 | 7;
	}
	hi->count = (uint32_t)n;
	return (0);
}

/* Which of -V's groups fd is, or -1. */
static int
group_of(int fd)
{
	int	g;

	for (g = 0; g < fk.ngroup; g++)
		if (fd >= 0 && fd == fk.group[g])
			return (g);
	return (-1);
}

/*
 * Group g's device by its name: ENODEV, and nothing logged, when the
 * group has no device by that name, as VFIO answers.
 */
static int
fake_device_fd(const char *addr, int g)
{
	struct fdev	*d = NULL;
	int		 i;

	for (i = 0; i < fk.ndev; i++)
		if (strcmp(fk.dev[i].addr, addr) == 0 && fk.dev[i].g == g)
			d = &fk.dev[i];
	if (d == NULL)
		return (fail(ENODEV));
	logs("open:%s", addr);
	if ((d->fd = memfd_create("fakedev", MFD_CLOEXEC)) == -1 ||
	    ftruncate(d->fd, (off_t)MEMFD_SIZE) != 0)
		err(1, "memfd_create");
	cfg_write(d, d->ats_before);
	return (d->fd);
}

static int
fake_region(struct vfio_region_info *r)
{
	/* No VGA region without VFIO_PCI_VGA, which the host pins off. */
	if (r->index >= VFIO_PCI_VGA_REGION_INDEX)
		return (fail(EINVAL));
	r->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE;
	r->size = 0;
	r->offset = BAR_OFF(r->index);
	if (r->index == VFIO_PCI_CONFIG_REGION_INDEX) {
		r->size = 4096;
		r->offset = CFG_OFF;
	} else if (r->index < PCI_BAR_MAX) {
		r->size = fk.bar[r->index].size;
		if (fk.bar[r->index].mmap)
			r->flags |= VFIO_REGION_INFO_FLAG_MMAP;
	}
	return (0);
}

static int
fake_irq(struct fdev *d, struct vfio_irq_info *q)
{
	switch (q->index) {
	case VFIO_PCI_ERR_IRQ_INDEX:
		/* PCIe alone: else EINVAL (vfio_pci_ioctl_get_irq_info). */
		if (!d->pcie)
			return (fail(EINVAL));
		q->count = 1;
		break;
	case VFIO_PCI_MSIX_IRQ_INDEX:
		q->count = (uint32_t)fk.msix;
		break;
	case VFIO_PCI_MSI_IRQ_INDEX:
		q->count = (uint32_t)fk.msi_n;
		break;
	case VFIO_PCI_INTX_IRQ_INDEX:
		q->count = d->intx0 ? 0 : 1;
		break;
	default:
		q->count = 1;
	}
	q->flags = VFIO_IRQ_INFO_EVENTFD;
	return (0);
}

/*
 * VFIO_DEVICE_SET_IRQS as VFIO takes it (vfio_pci_intrs.c): an index's
 * trigger with eventfds turns INTx, MSI or MSI-X on, one kind at a time,
 * so another kind on is EINVAL; with no data and a count of 0 it turns
 * the kind that is on off; INTx's unmask takes an eventfd while INTx is
 * on; the error and request indexes take one eventfd each.  Logged
 * "irqs:<function>:<index>", "off:..." or "unmask:...".
 */
static int
fake_set_irqs(struct fdev *d, struct vfio_irq_set *s)
{
	uint32_t	action = s->flags & VFIO_IRQ_SET_ACTION_TYPE_MASK;
	uint32_t	data = s->flags & VFIO_IRQ_SET_DATA_TYPE_MASK;
	int32_t		fd;
	int		kind;

	kind = s->index <= VFIO_PCI_MSIX_IRQ_INDEX;
	if (data == VFIO_IRQ_SET_DATA_NONE && s->count == 0 &&
	    action == VFIO_IRQ_SET_ACTION_TRIGGER) {
		logs("off:%s:%u", d->addr, s->index);
		if (!kind || d->type != (int)s->index)
			return (fail(EINVAL));
		d->type = -1;
		d->efd[s->index] = -1;
		d->nefd[s->index] = 0;
		if (s->index == VFIO_PCI_INTX_IRQ_INDEX)
			d->unmask = -1;
		return (0);
	}
	logs("%s:%s:%u", action == VFIO_IRQ_SET_ACTION_UNMASK ? "unmask" :
	    "irqs", d->addr, s->index);
	if (s->count < 1 || s->start != 0 || s->index >= VFIO_PCI_NUM_IRQS ||
	    data != VFIO_IRQ_SET_DATA_EVENTFD ||
	    (s->count != 1 && s->index != VFIO_PCI_MSI_IRQ_INDEX &&
	    s->index != VFIO_PCI_MSIX_IRQ_INDEX) ||
	    s->argsz < sizeof(*s) + s->count * sizeof(fd))
		return (fail(EINVAL));
	if (s->index == VFIO_PCI_INTX_IRQ_INDEX && fk.nointx)
		return (fail(EINVAL));
	memcpy(&fd, s->data, sizeof(fd));
	if (action == VFIO_IRQ_SET_ACTION_TRIGGER) {
		if (kind && d->type != -1 && d->type != (int)s->index)
			return (fail(EINVAL));
		if (kind)
			d->type = (int)s->index;
		d->efd[s->index] = fd;
		d->nefd[s->index] = (int)s->count;
	} else if (action == VFIO_IRQ_SET_ACTION_UNMASK &&
	    s->index == VFIO_PCI_INTX_IRQ_INDEX &&
	    d->type == VFIO_PCI_INTX_IRQ_INDEX)
		d->unmask = fd;
	else
		return (fail(EINVAL));
	return (0);
}

/*
 * The VM's own requests: a memslot made or taken; an irqfd put on a GSI
 * or taken off it, each logged "irqfd:<gsi>" or "unirqfd:<gsi>", one a
 * GSI; a route table, logged "route", kept; KVM's answer to a check.
 */
static int
fake_vm(unsigned long req, void *arg)
{
	struct kvm_userspace_memory_region	*r;
	struct kvm_irq_routing			*rt;
	struct kvm_irqfd			*q;

	switch (req) {
	case KVM_CHECK_EXTENSION:
		return (1);
	case KVM_SET_USER_MEMORY_REGION:
		r = arg;
		if (r->slot < PCI_SLOT_BASE || r->slot >= SLOT_MAX)
			return (fail(EINVAL));
		if (r->memory_size == 0) {
			logs("unslot:%u", r->slot);
			if (fk.slot[r->slot].size == 0)
				return (fail(EINVAL));
		} else {
			logs("slot:%u", r->slot);
			if (fk.slot[r->slot].size != 0)
				return (fail(EEXIST));
		}
		fk.slot[r->slot].gpa = r->guest_phys_addr;
		fk.slot[r->slot].size = r->memory_size;
		fk.slot[r->slot].host = r->userspace_addr;
		return (0);
	case KVM_IRQFD:
		q = arg;
		if (q->gsi >= GSI_END)
			return (fail(EINVAL));
		if (q->flags & KVM_IRQFD_FLAG_DEASSIGN) {
			logs("unirqfd:%u", q->gsi);
			if (fk.on[q->gsi] != (int)q->fd)
				return (fail(ENOENT));
			fk.on[q->gsi] = -1;
			fk.nunirqfd++;
			return (0);
		}
		logs("irqfd:%u", q->gsi);
		if (fk.on[q->gsi] != -1)
			return (fail(EEXIST));
		fk.on[q->gsi] = (int)q->fd;
		fk.irqfd[fk.nirqfd % IRQFD_MAX] = *q;
		fk.nirqfd++;
		return (0);
	case KVM_SET_GSI_ROUTING:
		rt = arg;
		logs("route");
		if (rt->nr > GSI_END)
			return (fail(EINVAL));
		fk.nroute++;
		fk.nr = (int)rt->nr;
		memcpy(fk.route, rt->entries, rt->nr * sizeof(fk.route[0]));
		return (0);
	}
	return (fail(ENOTTY));
}

static int
fake_ioctl(int fd, unsigned long req, void *arg)
{
	struct vfio_device_info		*di;
	struct vfio_group_status	*gs;
	struct kvm_create_device	*cd;
	struct kvm_device_attr		*at;
	struct vfio_pci_hot_reset	*hr;
	struct fdev			*d;
	int				 i;

	if (fd == vmfd && vmfd >= 0 && req != KVM_CREATE_DEVICE)
		return (fake_vm(req, arg));
	if (fd == vcpufd && vcpufd >= 0) {
		if (req != KVM_RUN)
			return (fail(ENOTTY));
		fk.nrun++;
		return (fail(fk.run_errno));
	}
	d = dev_of(fd);
	switch (req) {
	case KVM_CREATE_DEVICE:
		cd = arg;
		logs("kvmdev");
		if (cd->type != KVM_DEV_TYPE_VFIO)
			return (fail(EINVAL));
		if ((fk.kvm_dev = eventfd(0, EFD_CLOEXEC)) == -1)
			err(1, "eventfd");
		cd->fd = (uint32_t)fk.kvm_dev;
		return (0);
	case KVM_SET_DEVICE_ATTR:
		at = arg;
		logs("fileadd");
		if (fd != fk.kvm_dev || at->group != KVM_DEV_VFIO_FILE ||
		    at->attr != KVM_DEV_VFIO_FILE_ADD ||
		    group_of(*(int32_t *)(uintptr_t)at->addr) < 0)
			return (fail(EINVAL));
		return (0);
	case VFIO_GET_API_VERSION:
		return (fd == fk.container ? VFIO_API_VERSION : fail(ENOTTY));
	case VFIO_CHECK_EXTENSION:
		if (fd != fk.container)
			return (fail(ENOTTY));
		return ((int)(uintptr_t)arg == VFIO_TYPE1v2_IOMMU ? 1 : 0);
	case VFIO_GROUP_GET_STATUS:
		gs = arg;
		logs("status");
		if (group_of(fd) < 0)
			return (fail(ENOTTY));
		gs->flags = fk.nonviable ? 0 : VFIO_GROUP_FLAGS_VIABLE;
		return (0);
	case VFIO_GROUP_SET_CONTAINER:
		logs("container");
		return (group_of(fd) >= 0 && *(int *)arg == fk.container ? 0 :
		    fail(EINVAL));
	case VFIO_SET_IOMMU:
		logs("iommu");
		if ((int)(uintptr_t)arg != VFIO_TYPE1v2_IOMMU)
			return (fail(EINVAL));
		return (fk.eperm ? fail(EPERM) : 0);
	case VFIO_GROUP_GET_DEVICE_FD:
		return (group_of(fd) >= 0 ? fake_device_fd(arg, group_of(fd)) :
		    fail(ENOTTY));
	}
	/*
	 * The container's requests, by its descriptor: VFIO's numbers repeat
	 * across kinds, VFIO_IOMMU_GET_INFO is the device's hot reset info's,
	 * VFIO_IOMMU_MAP_DMA its hot reset's (include/uapi/linux/vfio.h).
	 */
	if (fd == fk.container && req == VFIO_IOMMU_GET_INFO)
		return (fake_iommu_info(arg));
	if (fd == fk.container && req == VFIO_IOMMU_MAP_DMA) {
		logs("map");
		fk.nmap++;
		memcpy(&fk.map, arg, sizeof(fk.map));
		return (0);
	}
	if (d == NULL)
		return ((int)syscall(SYS_ioctl, fd, req, arg));
	switch (req) {
	case VFIO_DEVICE_GET_INFO:
		di = arg;
		di->flags = (d->nopci ? 0 : VFIO_DEVICE_FLAGS_PCI) |
		    (d->noreset ? 0 : VFIO_DEVICE_FLAGS_RESET);
		di->num_regions = VFIO_PCI_NUM_REGIONS;
		di->num_irqs = VFIO_PCI_NUM_IRQS;
		return (0);
	case VFIO_DEVICE_GET_REGION_INFO:
		return (fake_region(arg));
	case VFIO_DEVICE_GET_IRQ_INFO:
		return (fake_irq(d, arg));
	case VFIO_DEVICE_RESET:
		logs("reset:%s", d->addr);
		if (d->reset_fails)
			return (fail(EIO));
		cfg_write(d, d->ats_after);
		return (0);
	case VFIO_DEVICE_GET_PCI_HOT_RESET_INFO:
		return (fake_hot_info(d, arg));
	case VFIO_DEVICE_PCI_HOT_RESET:
		hr = arg;
		logs("hotreset");
		fk.hot_count = (int)hr->count;
		fk.hot_group[0] = hr->group_fds[0];
		fk.hot_group[1] = hr->count > 1 ? hr->group_fds[1] : -1;
		/*
		 * More groups than devices reached: EINVAL, as the kernel
		 * (vfio_pci_ioctl_pci_hot_reset_groups).
		 */
		if ((int)hr->count > reached(d))
			return (fail(EINVAL));
		for (i = 0; i < fk.ndev; i++)
			if (same_bus(d, &fk.dev[i]))
				cfg_write(&fk.dev[i], fk.dev[i].ats_after);
		return (0);
	case VFIO_DEVICE_SET_IRQS:
		return (fake_set_irqs(d, arg));
	}
	return (fail(ENOTTY));
}

/* The fake kernel's own lock: its state is any vcpu's to change. */
static pthread_mutex_t	fkmtx = PTHREAD_MUTEX_INITIALIZER;

int
ioctl(int fd, unsigned long req, ...)
{
	va_list	ap;
	void	*arg;
	int	rv;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	(void)pthread_mutex_lock(&fkmtx);
	rv = fake_ioctl(fd, req, arg);
	(void)pthread_mutex_unlock(&fkmtx);
	return (rv);
}
/*
 * The device's regions as vfio.c writes and reads them after setup: a
 * config write logged with its register and value, a BAR access counted.
 * One iovec, as vfio.c gives.
 */
ssize_t
pwritev(int fd, const struct iovec *iov, int n, off_t off)
{
	struct fdev	*d;
	uint16_t	 v = 0;

	(void)pthread_mutex_lock(&fkmtx);
	d = dev_of(fd);
	if (d != NULL && n == 1 && (uint64_t)off >= CFG_OFF &&
	    (uint64_t)off < CFG_OFF + 4096) {
		if (iov[0].iov_len == 2)
			memcpy(&v, iov[0].iov_base, sizeof(v));
		logs("cfgwr:%llx:%04x", (unsigned long long)(off - CFG_OFF),
		    v);
	} else if (d != NULL)
		fk.nbario++;
	(void)pthread_mutex_unlock(&fkmtx);
	if (n != 1)
		return (fail(EINVAL));
	return (pwrite(fd, iov[0].iov_base, iov[0].iov_len, off));
}

ssize_t
preadv(int fd, const struct iovec *iov, int n, off_t off)
{
	(void)pthread_mutex_lock(&fkmtx);
	if (dev_of(fd) != NULL)
		fk.nbario++;
	(void)pthread_mutex_unlock(&fkmtx);
	if (n != 1)
		return (fail(EINVAL));
	return (pread(fd, iov[0].iov_base, iov[0].iov_len, off));
}

/* --- what the VMM says, caught off stderr --- */

static int	said_fd = -1, saved_fd = -1;
static char	said[8192];

static void
said_begin(void)
{
	(void)fflush(stderr);
	if ((said_fd = memfd_create("said", 0)) == -1)
		err(1, "memfd_create");
	if ((saved_fd = dup(STDERR_FILENO)) == -1 ||
	    dup2(said_fd, STDERR_FILENO) == -1)
		err(1, "dup");
}

static void
said_end(void)
{
	ssize_t	r;

	(void)fflush(stderr);
	if (dup2(saved_fd, STDERR_FILENO) == -1)
		err(1, "dup2");
	(void)close(saved_fd);
	r = pread(said_fd, said, sizeof(said) - 1, 0);
	(void)close(said_fd);
	said[r < 0 ? 0 : r] = '\0';
}

/* --- the VM and a run --- */

static struct vm	 vm;
static struct kvm_run	 run;
static uint8_t		*ram;

static int
closed(int fd)
{
	return (fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

/* The bus and the GPU gone, as main's exit takes them. */
static void
teardown(void)
{
	pci_stop();
	vfio_stop();
}

/*
 * A fresh fake with n functions on 01:00, each reset by VFIO at open,
 * PCIe, ATS off, the Ada's BARs, and the container and group as two
 * descriptors.
 */
static void
fresh(int n)
{
	static const char	*addrs[] = { "0000:01:00.0", "0000:01:00.1",
				    "0000:01:00.2", "0000:01:00.3",
				    "0000:01:00.4", "0000:01:00.5",
				    "0000:01:00.6", "0000:01:00.7" };
	int			 i, j;

	pci_stop();
	memset(&fk, 0, sizeof(fk));
	ada_bars();
	fk.ndev = n;
	for (i = 0; i < n; i++) {
		fk.dev[i].addr = addrs[i];
		fk.dev[i].pcie = 1;
		fk.dev[i].fd = -1;
		fk.dev[i].unmask = -1;
		fk.dev[i].type = -1;
		for (j = 0; j < VFIO_PCI_NUM_IRQS; j++)
			fk.dev[i].efd[j] = -1;
	}
	for (i = 0; i < GSI_END; i++)
		fk.on[i] = -1;
	fk.msi_n = 1;
	fk.kvm_dev = -1;
	fk.run_errno = EFAULT;
	if ((fk.container = eventfd(0, EFD_CLOEXEC)) == -1 ||
	    (fk.group[0] = eventfd(0, EFD_CLOEXEC)) == -1)
		err(1, "eventfd");
	fk.group[1] = -1;
	fk.ngroup = 1;
	vmm_halt = 0;
	vm.vfio = 0;
}

/*
 * fresh(2) with its second function a device of its own, 0000:02:00.0,
 * in a second group: two -V, two slots.
 */
static void
fresh_two(void)
{
	fresh(2);
	fk.dev[1].addr = "0000:02:00.0";
	fk.dev[1].g = 1;
	if ((fk.group[1] = eventfd(0, EFD_CLOEXEC)) == -1)
		err(1, "eventfd");
	fk.ngroup = 2;
}

/* -A's list for the fake's functions, then the setup, its lines caught. */
static int
setup(void)
{
	char		list[128];
	int		i, rv;

	list[0] = '\0';
	for (i = 0; i < fk.ndev; i++) {
		if (i > 0)
			(void)strlcat(list, ",", sizeof(list));
		(void)strlcat(list, fk.dev[i].addr, sizeof(list));
	}
	if (vfio_addrs(list) != NULL)
		errx(1, "vfio_addrs %s", list);
	said_begin();
	rv = vfio_start(&vm, fk.container, fk.group, fk.ngroup);
	said_end();
	return (rv);
}

static int
limit(uint64_t bytes)
{
	struct rlimit	rl;

	if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0)
		return (-1);
	if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < bytes)
		return (-1);
	rl.rlim_cur = bytes;
	return (setrlimit(RLIMIT_MEMLOCK, &rl));
}

/* A config read or write of the guest's at function fn of slot 2. */
static uint32_t
cfg_rd(int fn, uint32_t reg, uint32_t len)
{
	uint32_t	v = 0;

	if (pci_mmio(&vm, ECAM(fn, reg), len, (uint8_t *)&v, 0) != 1)
		return (0xdeadbeef);
	return (v);
}

static void
cfg_wr(int fn, uint32_t reg, uint32_t len, uint32_t v)
{
	(void)pci_mmio(&vm, ECAM(fn, reg), len, (uint8_t *)&v, 1);
}

/* A BAR's address as the guest's config space holds it, its type off. */
static uint64_t
bar_at(int fn, int i, int is64)
{
	uint64_t	a;

	a = cfg_rd(fn, PCI_BASE_ADDRESS_0 + 4 * (uint32_t)i, 4) &
	    PCI_BASE_ADDRESS_MEM_MASK;
	if (is64)
		a |= (uint64_t)cfg_rd(fn, PCI_BASE_ADDRESS_0 + 4 *
		    (uint32_t)i + 4, 4) << 32;
	return (a);
}

/* The device's config space as its memfd holds it now. */
static void
dev_cfg(int i, uint8_t *cfg)
{
	if (pread(fk.dev[i].fd, cfg, 4096, (off_t)CFG_OFF) != 4096)
		err(1, "pread");
}

/* The memslots the fake KVM has: their count. */
static int
nslots(void)
{
	int	i, n = 0;

	for (i = PCI_SLOT_BASE; i < SLOT_MAX; i++)
		if (fk.slot[i].size != 0)
			n++;
	return (n);
}

/* A memslot at gpa of size, over host + off: its number, or -1. */
static int
slot_at(uint64_t gpa, uint64_t size)
{
	int	i;

	for (i = PCI_SLOT_BASE; i < SLOT_MAX; i++)
		if (fk.slot[i].size == size && fk.slot[i].gpa == gpa)
			return (i);
	return (-1);
}

/*
 * ppoll, as pci.c polls a masked vector's eventfd for its pending bit:
 * counted, and whether it would wait; the kernel's answer.
 */
int
ppoll(struct pollfd *fds, nfds_t n, const struct timespec *t,
    const sigset_t *mask)
{
	(void)pthread_mutex_lock(&fkmtx);
	fk.nppoll++;
	if (t == NULL || t->tv_sec != 0 || t->tv_nsec != 0)
		fk.ppoll_wait++;
	(void)pthread_mutex_unlock(&fkmtx);
	return ((int)syscall(SYS_ppoll, fds, n, t, mask, sizeof(sigset_t) / 8));
}

/*
 * Another thread at the bus while a vcpu sleeps: a config read, which
 * takes the bus lock, and with MSI-X a read of its table, which takes the
 * vector lock.
 */
static void *
probe(void *arg)
{
	uint32_t	v;

	(void)arg;
	(void)cfg_rd(0, PCI_VENDOR_ID, 4);
	if (fk.msix)
		(void)pci_mmio(&vm, bar_at(0, 0, 0) + 0x2000, 4, (uint8_t *)&v,
		    0);
	return (NULL);
}

/* The changes KVM was asked for: the budget's items, VFIO's calls aside. */
static int
items(void)
{
	return (fk.nroute + fk.nirqfd + fk.nunirqfd);
}

/*
 * The budget's clock in test_budget and test_debt: the monotonic clock
 * the test's, each read a microsecond past the last, a sleep to a time
 * there at once, so the seconds the budget counts are the test's, not
 * those of a busy host.  Otherwise the kernel's.
 */
static int		fake;
static struct timespec	fake_now;

static void
fake_on(int on)
{
	fake = 0;
	if (on)
		(void)clock_gettime(CLOCK_MONOTONIC, &fake_now);
	fake = on;
}

int
clock_gettime(clockid_t clock, struct timespec *t)
{
	if (!fake || clock != CLOCK_MONOTONIC)
		return ((int)syscall(SYS_clock_gettime, clock, t));
	fake_now.tv_nsec += 1000;
	if (fake_now.tv_nsec >= 1000000000L) {
		fake_now.tv_sec++;
		fake_now.tv_nsec -= 1000000000L;
	}
	*t = fake_now;
	return (0);
}

/*
 * The budget's sleep, recorded: its clock, flags and time, the changes
 * KVM was asked for before it (routes sent, irqfds put on and taken
 * off), and whether the bus could be reached meanwhile, which it cannot
 * while the sleeper holds the bus lock or a vector lock.  Then slept, as
 * the exit that found the budget spent checks it again after; on the
 * test's clock, to its time at once.
 */
int
clock_nanosleep(clockid_t clock, int flags, const struct timespec *t,
    struct timespec *rem)
{
	struct timespec	ts;
	pthread_t	th;

	__atomic_fetch_add(&fk.nsleep, 1, __ATOMIC_RELEASE);
	fk.sleep_items = items();
	fk.sleep_clock = clock;
	fk.sleep_flags = flags;
	fk.sleep_at = *t;
	if (pthread_create(&th, NULL, probe, NULL) != 0)
		err(1, "pthread_create");
	(void)clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 5;
	if (pthread_timedjoin_np(th, NULL, &ts) != 0)
		fk.sleep_held++;	/* the probe is left stuck */
	if (fake && clock == CLOCK_MONOTONIC && (flags & TIMER_ABSTIME)) {
		if (t->tv_sec > fake_now.tv_sec || (t->tv_sec ==
		    fake_now.tv_sec && t->tv_nsec > fake_now.tv_nsec))
			fake_now = *t;
		return (0);
	}
	if (syscall(SYS_clock_nanosleep, clock, flags, t, rem) != 0)
		return (errno);
	return (0);
}

static void
test_addrs(void)
{
	printf("-A: the functions\n");
	tally_check(vfio_addrs("0000:01:00.0") == NULL &&
	    vfio_addrs("0000:01:00.0,0000:01:00.1,0000:01:00.2,0000:01:00.3,"
	    "0000:01:00.4,0000:01:00.5,0000:01:00.6,0000:01:00.7") == NULL &&
	    vfio_addrs("0000:ff:1f.7") == NULL,
	    "one to eight on one slot, 0000:bb:dd.f");
	tally_check(vfio_addrs("0000:01:00.0,0000:01:00.1,0000:01:00.2,0000:01:00.3,"
	    "0000:01:00.4,0000:01:00.5,0000:01:00.6,0000:01:00.7,"
	    "0000:01:00.7") != NULL, "nine: refused");
	tally_check(vfio_addrs("0000:01:00.0,0000:01:01.0") == NULL &&
	    vfio_addrs("0000:01:00.0,0000:02:00.1") == NULL &&
	    vfio_addrs("0000:01:00.0,0001:01:00.1") == NULL &&
	    vfio_addrs("0000:02:00.0,0000:03:00.0,0000:02:00.1") == NULL,
	    "devices on other slots, buses or domains, a slot each: taken");
	tally_check(vfio_addrs("0000:01:00.0,0000:01:00.1,0000:02:00.0,"
	    "0000:03:00.0,0000:04:00.0,0000:05:00.0,0000:06:00.0,"
	    "0000:07:00.0,0000:08:00.0") != NULL,
	    "nine over several devices: refused");
	tally_check(vfio_addrs("0000:01:00.0,0000:01:00.0") != NULL &&
	    vfio_addrs("0000:01:00.0,0000:02:00.0,0000:01:00.0") != NULL,
	    "a function twice, next to itself or not: refused");
	tally_check(vfio_addrs("") != NULL &&
	    vfio_addrs("0000:01:00.0,") != NULL &&
	    vfio_addrs("0000:01:00.8") != NULL &&
	    vfio_addrs("0000:01:20.0") != NULL &&
	    vfio_addrs("0000:0A:00.0") != NULL &&
	    vfio_addrs("01:00.0") != NULL &&
	    vfio_addrs("0000:01:00.0 ") != NULL &&
	    vfio_addrs("0000-01:00.0") != NULL,
	    "empty, a trailing comma, function 8, device 32, upper case, no "
	    "domain, a space, another separator: refused");
}

static void
test_order(void)
{
	char	want[1024];
	int	rv, gone;

	printf("setup: the order, the map, the close\n");
	fresh(2);
	(void)limit(RAM);
	rv = setup();
	(void)snprintf(want, sizeof(want), "status container iommu info info "
	    "kvmdev fileadd open:0000:01:00.0 open:0000:01:00.1 "
	    "reset:0000:01:00.0 reset:0000:01:00.1 map "
	    "irqfd:16 irqs:0000:01:00.0:%u unmask:0000:01:00.0:%u "
	    "irqfd:17 irqs:0000:01:00.1:%u unmask:0000:01:00.1:%u "
	    "irqs:0000:01:00.0:%u irqs:0000:01:00.0:%u "
	    "irqs:0000:01:00.1:%u irqs:0000:01:00.1:%u",
	    VFIO_PCI_INTX_IRQ_INDEX, VFIO_PCI_INTX_IRQ_INDEX,
	    VFIO_PCI_INTX_IRQ_INDEX, VFIO_PCI_INTX_IRQ_INDEX,
	    VFIO_PCI_REQ_IRQ_INDEX, VFIO_PCI_ERR_IRQ_INDEX,
	    VFIO_PCI_REQ_IRQ_INDEX, VFIO_PCI_ERR_IRQ_INDEX);
	tally_check(rv == 0, "two functions set up");
	tally_check(strcmp(fk.log, want) == 0, "group, container, IOMMU, its "
	    "ranges, KVM's device and its file, the functions, the reset "
	    "in -A's order, the map, INTx, the error and request eventfds");
	if (strcmp(fk.log, want) != 0)
		printf("    got:  %s\n    want: %s\n", fk.log, want);
	tally_check(fk.nmap == 1 && fk.map.iova == 0 && fk.map.size == RAM &&
	    fk.map.vaddr == (uintptr_t)ram && fk.map.flags ==
	    (VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE),
	    "one map: IOVA 0 to RAM's end, at the VMM's RAM, read and write");
	tally_check(strstr(said, "vfio: 0000:01:00.0 VFIO_DEVICE_RESET ok, ") !=
	    NULL && strstr(said, "vfio: 0000:01:00.1 VFIO_DEVICE_RESET ok, ") !=
	    NULL && strstr(said, "FLR") == NULL && strstr(said, "flr") ==
	    NULL && strstr(said, "bus reset") == NULL &&
	    strstr(said, "function-level") == NULL,
	    "the reset's lines name the call, its answer, never a method");
	tally_check(strstr(said, "pinned in ") != NULL &&
	    strstr(said, "IOVA 0 to 0x3fffff, 4 MiB") != NULL,
	    "the map's line: its range, size and time");
	gone = closed(fk.container) && closed(fk.group[0]);
	tally_check(gone, "the container and the group closed by the setup");
	tally_check(!closed(fk.dev[0].fd) && !closed(fk.dev[1].fd) &&
	    !closed(fk.kvm_dev),
	    "the device descriptors and KVM's device kept");
	tally_check(vm.vfio, "the VM knows a GPU is passed through");
	teardown();
	tally_check(closed(fk.dev[0].fd) && closed(fk.dev[1].fd) &&
	    closed(fk.kvm_dev), "vfio_stop closes them");
}

/* name: the setup with fk as the caller set it: rv, the line, no map. */
static void
refused(const char *name, int code, const char *line)
{
	char	what[256];
	int	rv;

	rv = setup();
	(void)snprintf(what, sizeof(what), "%s: exit %d, said", name, code);
	tally_check(rv == code && strstr(said, line) != NULL, "%s", what);
	if (rv != code || strstr(said, line) == NULL)
		printf("    exit %d, said: %s", rv, said);
	(void)snprintf(what, sizeof(what), "%s: no map, the container and "
	    "the group closed", name);
	tally_check(fk.nmap == 0 && closed(fk.container) && closed(fk.group[0]),
	    "%s", what);
	pci_stop();
}

/*
 * name: a refusal after the map, at the bus or INTx: rv and the line, the
 * container and the group closed, the device descriptors too.
 */
static void
late(const char *name, int code, const char *line)
{
	char	what[256];
	int	rv;

	rv = setup();
	(void)snprintf(what, sizeof(what), "%s: exit %d, said", name, code);
	tally_check(rv == code && strstr(said, line) != NULL, "%s", what);
	if (rv != code || strstr(said, line) == NULL)
		printf("    exit %d, said: %s", rv, said);
	(void)snprintf(what, sizeof(what), "%s: the container, the group "
	    "and the device closed", name);
	tally_check(closed(fk.container) && closed(fk.group[0]) &&
	    closed(fk.dev[0].fd), "%s", what);
	pci_stop();
}

static void
test_refusals(void)
{
	printf("setup: each refusal, its code and line\n");
	(void)limit(RAM);
	fresh(1);
	fk.nonviable = 1;
	refused("a group not viable", VMM_EXIT_GPU, "the group is not viable");
	fresh(1);
	fk.eperm = 1;
	refused("EPERM at VFIO_SET_IOMMU", VMM_EXIT_GPU_IR,
	    "no interrupt remapping (the gate's check 3)");
	fresh(1);
	fk.iova_start = 0x1000;
	refused("an IOVA range that misses RAM", VMM_EXIT_GPU,
	    "lies outside the IOMMU's IOVA ranges");
	fresh(1);
	(void)limit(RAM - 4096);
	refused("a limit one page short", VMM_EXIT_GPU,
	    "RLIMIT_MEMLOCK 4190208 is below guest RAM 4194304");
	tally_check(strstr(fk.log, "kvmdev") == NULL,
	    "a limit one page short: before KVM's device");
	(void)limit(RAM);
	fresh(1);
	fk.dev[0].nopci = 1;
	refused("a function that is not PCI", VMM_EXIT_GPU,
	    "0000:01:00.0: not a PCI device");
	fresh(2);
	fk.dev[1].ats_before = fk.dev[1].ats_after = 1;
	refused("ATS Enable set", VMM_EXIT_GPU_ATS,
	    "0000:01:00.1: ATS is on after the attach (the gate's check 8)");
	tally_check(strstr(fk.log, "reset:0000:01:00.1") != NULL,
	    "ATS: checked after the reset, before the map");
	fresh(1);
	fk.dev[0].ats_before = 1;
	tally_check(setup() == 0,
	    "the config read after the reset: ATS on before "
	    "it and off after passes");
	teardown();
}

static void
test_reset(void)
{
	printf("the reset before start\n");
	(void)limit(RAM);
	fresh(2);
	fk.dev[1].noreset = 1;
	tally_check(setup() == 0 && strstr(fk.log, "reset:") == NULL &&
	    strstr(fk.log, "hotinfo hotreset map") != NULL &&
	    fk.hot_count == 1 && fk.hot_group[0] == fk.group[0] &&
	    fk.hot_group[1] == -1,
	    "one function VFIO cannot reset: the hot reset with the group, "
	    "before the map");
	tally_check(strstr(said,
	    "vfio: VFIO_DEVICE_PCI_HOT_RESET ok, 2 devices, ")
	    != NULL && strstr(said, "FLR") == NULL &&
	    strstr(said, "bus reset") == NULL,
	    "the hot reset's line: the call, its devices, never a method");
	teardown();
	fresh(2);
	fk.dev[0].reset_fails = 1;
	tally_check(setup() == 0 && strstr(fk.log, "reset:0000:01:00.0 hotinfo "
	    "hotreset map") != NULL, "a VFIO_DEVICE_RESET that fails: the "
	    "hot reset");
	teardown();
	fresh(2);
	fk.dev[1].noreset = 1;
	fk.hot_extra = 1;
	refused("the hot reset reaches a device outside -A",
	    VMM_EXIT_GPU_RESET, "reaches 0000:01:00.7, not one of -A's");
	tally_check(strstr(fk.log, "hotreset") == NULL,
	    "a device outside -A: no hot reset asked");
	fresh(1);
	fk.dev[0].noreset = 1;
	fk.noprobe = 1;
	refused("no probe answer", VMM_EXIT_GPU_RESET,
	    "no reset: 0000:01:00.0: VFIO_DEVICE_GET_PCI_HOT_RESET_INFO");
	fresh(1);
	fk.dev[0].noreset = 1;
	fk.hot_many = 1;
	refused("a probe that lists more than fit", VMM_EXIT_GPU_RESET,
	    "no reset: the hot reset reaches 40 devices, more than 32");
}

/*
 * Two devices, each in a group of its own (the net VM's two NICs): each
 * group attached, the IOMMU set once, KVM told each, each function from
 * the group that has it, a reset a device, a slot a device in -A's
 * order; the hot reset with the groups of the devices it reaches; a
 * function neither group has refused; a device without its function 0
 * set up, its lowest at function 0.
 */
static void
test_groups(void)
{
	static const char	 want[] = "status container status container "
				    "iommu info info kvmdev fileadd fileadd "
				    "open:0000:01:00.0 open:0000:02:00.0 "
				    "reset:0000:01:00.0 reset:0000:02:00.0 map ";
	uint32_t		 v = 0;

	printf("two devices, two groups\n");
	(void)limit(RAM);
	fresh_two();
	tally_check(setup() == 0, "two devices in two groups set up");
	tally_check(strncmp(fk.log, want, sizeof(want) - 1) == 0,
	    "each group's status and container, the IOMMU once, KVM told "
	    "each, each function from its group, a reset a device, the map");
	if (strncmp(fk.log, want, sizeof(want) - 1) != 0)
		printf("    got:  %s\n    want: %s\n", fk.log, want);
	tally_check(strstr(said, "vfio: 0000:01:00.0 is 00:02.0,") != NULL &&
	    strstr(said, "vfio: 0000:02:00.0 is 00:03.0,") != NULL,
	    "a device a slot, in -A's order");
	(void)pci_mmio(&vm, ECAM_AT(3, 0, PCI_VENDOR_ID), 4, (uint8_t *)&v, 0);
	tally_check(v == 0x28b810de && v == cfg_rd(0, PCI_VENDOR_ID, 4),
	    "the second device's ids at 00:03.0");
	tally_check(strstr(said, "has the groups;") != NULL &&
	    strstr(said, "the groups and the container closed; 2 device "
	    "descriptors kept") != NULL, "the lines say groups");
	tally_check(closed(fk.container) && closed(fk.group[0]) &&
	    closed(fk.group[1]), "both groups and the container closed");
	teardown();
	tally_check(closed(fk.dev[0].fd) && closed(fk.dev[1].fd),
	    "vfio_stop closes both devices");

	fresh_two();
	fk.dev[1].noreset = 1;
	tally_check(setup() == 0 && strstr(fk.log, "reset:0000:01:00.0 "
	    "hotinfo hotreset map") != NULL && fk.hot_count == 1 &&
	    fk.hot_group[0] == fk.group[1],
	    "a device VFIO cannot reset alone, alone on its bus: the other "
	    "reset by VFIO, it by the hot reset, with its group alone");
	teardown();

	fresh_two();
	fk.dev[1].addr = "0000:01:01.0";
	fk.dev[1].noreset = 1;
	tally_check(setup() == 0 && strstr(fk.log, "reset:0000:01:00.0 "
	    "hotinfo hotreset map") != NULL && fk.hot_count == 2 &&
	    fk.hot_group[0] == fk.group[0] && fk.hot_group[1] == fk.group[1],
	    "two devices of two groups on one bus: the hot reset with both "
	    "groups");
	tally_check(strstr(said, "vfio: 0000:01:01.0 is 00:03.0,") != NULL,
	    "the second device on the bus's next slot, 00:03");
	teardown();

	fresh_two();
	fk.dev[1].g = 2;
	refused("a function neither group has", VMM_EXIT_GPU,
	    "0000:02:00.0: VFIO_GROUP_GET_DEVICE_FD");
	tally_check(closed(fk.group[1]), "a function neither group has: "
	    "the second group closed");

	fresh_two();
	fk.dev[1].addr = "0000:02:00.3";
	tally_check(setup() == 0 && strstr(said,
	    "vfio: 0000:02:00.3 is 00:03.0,") != NULL,
	    "a device without its function 0, the NUC's Wi-Fi at .3 alone: "
	    "set up, at 00:03.0");
	teardown();
}

/*
 * The function as the guest reads it: the device's ids and class,
 * Status's Capabilities List alone, the BARs the VMM placed, the port
 * BAR and the ROM BAR 0, the pin, the PCI Express capability alone and
 * rewritten, the extended space 0.
 */
static void
test_config(void)
{
	uint32_t	at, v;
	int		ok, n;

	printf("the function on the bus: config space\n");
	(void)limit(RAM);
	fresh(1);
	tally_check(setup() == 0 && strstr(said,
	    "vfio: 0000:01:00.0 is 00:02.0, "
	    "INTx on its own GSI") != NULL, "the Ada set up, at 00:02.0");
	tally_check(cfg_rd(0, PCI_VENDOR_ID, 4) == 0x28b810de &&
	    cfg_rd(0, PCI_CLASS_REVISION, 4) == 0x030200a1 &&
	    cfg_rd(0, PCI_SUBSYSTEM_VENDOR_ID, 4) == 0x22e917aa &&
	    cfg_rd(0, PCI_HEADER_TYPE, 1) == 0,
	    "ids, class, revision, subsystem: the device's; one function");
	tally_check(cfg_rd(0, PCI_COMMAND, 2) == 0 &&
	    cfg_rd(0, PCI_STATUS, 2) == PCI_STATUS_CAP_LIST,
	    "command 0; Status: Capabilities List, no error bit");
	tally_check(bar_at(0, 0, 0) == PCI_MEM32_BASE &&
	    cfg_rd(0, PCI_BASE_ADDRESS_0, 4) == PCI_MEM32_BASE &&
	    bar_at(0, 1, 1) == PCI_MEM64_BASE &&
	    (cfg_rd(0, PCI_BASE_ADDRESS_1, 4) & 0xf) == 0xc &&
	    bar_at(0, 3, 1) == PCI_MEM64_BASE + (8ULL << 30) &&
	    (cfg_rd(0, PCI_BASE_ADDRESS_3, 4) & 0xf) == 0xc,
	    "BARs: 16 MiB at the 32-bit window's base, 8 GiB at 64 GiB, 32 "
	    "MiB at 72 GiB, prefetchable 64-bit");
	cfg_wr(0, PCI_BASE_ADDRESS_5, 4, 0xffffffff);
	cfg_wr(0, PCI_ROM_ADDRESS, 4, 0xffffffff);
	tally_check(cfg_rd(0, PCI_BASE_ADDRESS_5, 4) == 0 &&
	    cfg_rd(0, PCI_ROM_ADDRESS, 4) == 0,
	    "the port BAR and the ROM BAR read 0 and size to 0");
	cfg_wr(0, PCI_BASE_ADDRESS_0, 4, 0xffffffff);
	tally_check(cfg_rd(0, PCI_BASE_ADDRESS_0, 4) == 0xff000000,
	    "BAR 0 sizes to the device's 16 MiB");
	cfg_wr(0, PCI_BASE_ADDRESS_0, 4, (uint32_t)PCI_MEM32_BASE);
	tally_check(cfg_rd(0, PCI_INTERRUPT_PIN, 1) == 1,
	    "Interrupt Pin: INTA");

	at = cfg_rd(0, PCI_CAPABILITY_LIST, 1);
	v = cfg_rd(0, at + PCI_EXP_FLAGS, 2);
	tally_check(at == 0x40 && cfg_rd(0, at, 1) == PCI_CAP_ID_EXP &&
	    cfg_rd(0, at + 1, 1) == MSI_AT && cfg_rd(0, MSI_AT, 1) ==
	    PCI_CAP_ID_MSI && cfg_rd(0, MSI_AT + 1, 1) == 0,
	    "capabilities: PCI Express, then the VMM's MSI; no power "
	    "management or vendor one");
	tally_check(cfg_rd(0, MSI_AT + PCI_MSI_FLAGS, 2) == PCI_MSI_FLAGS_64BIT,
	    "MSI: one vector, 64-bit, no mask, off, as the Ada's");
	tally_check((v & PCI_EXP_FLAGS_VERS) == 2 &&
	    ((v & PCI_EXP_FLAGS_TYPE) >> 4) == PCI_EXP_TYPE_RC_END &&
	    !(v & PCI_EXP_FLAGS_SLOT) &&
	    cfg_rd(0, at + PCI_EXP_DEVCAP, 4) == 0x00008fe1 &&
	    cfg_rd(0, at + PCI_EXP_DEVCTL, 2) == 0x2810 &&
	    cfg_rd(0, at + PCI_EXP_DEVSTA, 2) == 0 &&
	    cfg_rd(0, at + PCI_EXP_LNKCAP, 4) == 0 &&
	    cfg_rd(0, at + PCI_EXP_LNKSTA, 2) == 0 &&
	    cfg_rd(0, at + PCI_EXP_DEVCAP2, 4) == 0x802,
	    "PCI Express: a root-complex integrated endpoint, no slot, no "
	    "link, FLR clear, Device Control the device's");
	cfg_wr(0, at + PCI_EXP_DEVCTL, 2, 0xffff);
	cfg_wr(0, at + PCI_EXP_DEVCAP, 4, 0xffffffff);
	tally_check(cfg_rd(0, at + PCI_EXP_DEVCTL, 2) == 0x7fff &&
	    cfg_rd(0, at + PCI_EXP_DEVCAP, 4) == 0x00008fe1,
	    "Device Control the guest's to write, never its FLR bit; Device "
	    "Capabilities read-only");
	for (ok = 1, n = 0x100; n < 4096; n += 4)
		ok = ok && cfg_rd(0, (uint32_t)n, 4) == 0;
	tally_check(ok, "the extended space reads 0: no ATS, no extended "
	    "capability");
	teardown();
}

/*
 * Of everything the guest writes to config space, the device hears the
 * command register's three bits alone, over the rest of its register;
 * the BARs' memslots come after Memory Space Enable reaches it and go
 * before, and move with a BAR.
 */
static void
test_command(void)
{
	uint8_t		before[4096], after[4096];
	uint32_t	reg;
	uint64_t	host;
	char		*p, *q;
	int		ok, k, k1;

	printf("the function on the bus: the command register, memslots\n");
	(void)limit(RAM);
	fresh(1);
	if (setup() != 0)
		errx(1, "setup");
	dev_cfg(0, before);
	fk.log[0] = '\0';
	for (reg = 0; reg < 4096; reg += 4)
		if (reg != PCI_COMMAND && (reg < PCI_BASE_ADDRESS_0 ||
		    reg > PCI_BASE_ADDRESS_5))
			cfg_wr(0, reg, 4, 0xffffffff);
	cfg_wr(0, PCI_STATUS, 2, 0xffff);
	cfg_wr(0, PCI_COMMAND, 2, 0xffff);
	dev_cfg(0, after);
	ok = memcmp(before, after, PCI_COMMAND) == 0 &&
	    memcmp(before + PCI_COMMAND + 2, after + PCI_COMMAND + 2,
	    sizeof(before) - PCI_COMMAND - 2) == 0;
	tally_check(ok && (after[PCI_COMMAND] | after[PCI_COMMAND + 1] << 8) ==
	    (DEV_CMD | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
	    PCI_COMMAND_INTX_DISABLE), "every register written all ones: the "
	    "device hears Memory Space, Bus Master and INTx Disable alone, "
	    "over the rest of its command register");
	p = strstr(fk.log, "cfgwr:4:0506");
	q = strstr(fk.log, "slot:4098");
	tally_check(p != NULL && q != NULL && p < q &&
	    strstr(fk.log, "cfgwr:") == p && nslots() == 3,
	    "Memory Space Enable set: the device first, then a memslot "
	    "each mapped BAR");
	tally_check(slot_at(PCI_MEM32_BASE, 16ULL << 20) >= 0 &&
	    slot_at(PCI_MEM64_BASE, 8ULL << 30) >= 0 &&
	    slot_at(PCI_MEM64_BASE + (8ULL << 30), 32ULL << 20) >= 0,
	    "the memslots: each BAR whole, where the guest has it");
	k = slot_at(PCI_MEM32_BASE, 16ULL << 20);
	k1 = slot_at(PCI_MEM64_BASE, 8ULL << 30);
	tally_check(k >= 0 && k1 >= 0 && fk.slot[k].host % (16ULL << 20) == 0 &&
	    fk.slot[k1].host % (1ULL << 30) == 0, "each host mapping "
	    "aligned to its size, up to 1 GiB");

	host = fk.slot[4098].host;
	fk.log[0] = '\0';
	cfg_wr(0, PCI_BASE_ADDRESS_0, 4, (uint32_t)PCI_MEM32_BASE +
	    (16U << 20));
	tally_check(strcmp(fk.log, "unslot:4098 slot:4098") == 0 &&
	    slot_at(PCI_MEM32_BASE + (16ULL << 20), 16ULL << 20) == 4098 &&
	    fk.slot[4098].host == host,
	    "a BAR moved: its memslot taken, then made at the new address");
	fk.log[0] = '\0';
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MASTER);
	p = strstr(fk.log, "cfgwr:4:0104");
	q = strstr(fk.log, "unslot:");
	tally_check(p != NULL && q != NULL && q < p && nslots() == 0,
	    "Memory Space Enable cleared: the memslots go first, then the "
	    "device");
	fk.log[0] = '\0';
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MASTER);
	cfg_wr(0, PCI_CACHE_LINE_SIZE, 1, 0x10);
	tally_check(fk.log[0] == '\0',
	    "a write that changes none of the three: "
	    "the device hears nothing");
	teardown();
}

/* /proc/self/maps' line that begins at a, its end and permissions. */
static int
mapping(uintptr_t a, uintptr_t *end, char *perm, uintptr_t *prev_end,
    char *prev_perm)
{
	FILE		*f;
	char		 line[512], pp[8] = "";
	unsigned long	 s, e, pe = 0;
	int		 found = 0;

	if ((f = fopen("/proc/self/maps", "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "%lx-%lx %4s", &s, &e, perm) != 3)
			continue;
		if (s == a) {
			*end = e;
			*prev_end = pe;
			memcpy(prev_perm, pp, sizeof(pp));
			found = 1;
			break;
		}
		pe = e;
		memcpy(pp, perm, sizeof(pp));
	}
	(void)fclose(f);
	return (found);
}

/*
 * The BARs: the window rule, a BAR too large, the host mapping's
 * reservation, and an MSI-X table and PBA in the middle of a BAR.
 */
static void
test_bars(void)
{
	uintptr_t	host, end = 0, pend, nend;
	char		perm[8], pperm[8], nperm[8];
	uint8_t		data[4];
	int		ok, k, n;

	printf("the function on the bus: BARs\n");
	(void)limit(RAM);
	fresh(1);
	fk.bar[3].type = PCI_BASE_ADDRESS_MEM_TYPE_64;
	tally_check(setup() == 0 && bar_at(0, 3, 1) == PCI_MEM32_BASE +
	    (16ULL << 20) && bar_at(0, 0, 0) == PCI_MEM32_BASE + (48ULL << 20),
	    "a 64-bit BAR not prefetchable: below 4 GiB, the largest first");
	teardown();

	fresh(1);
	fk.bar[0].size = 512ULL << 20;
	late("a BAR past its window", VMM_EXIT_GPU,
	    "no room for BAR 0 of 0x20000000 bytes in the 32-bit window");

	fresh(1);
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	k = slot_at(PCI_MEM64_BASE, 8ULL << 30);
	ok = k >= 0;
	host = ok ? (uintptr_t)fk.slot[k].host : 0;
	ok = ok && mapping(host, &end, perm, &pend, pperm);
	tally_check(ok && end == host + (8ULL << 30) && strcmp(perm,
	    "rw-s") == 0 &&
	    (pend != host || strcmp(pperm, "---p") != 0),
	    "BAR 1's mapping: 8 GiB, shared, read-write, no reservation left "
	    "below it");
	tally_check(!mapping(end, &nend, nperm, &pend, pperm) ||
	    strcmp(nperm, "---p") != 0, "and none left above it");
	teardown();

	fresh(1);
	fk.msix = 4;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	n = nslots();
	tally_check(n == 5 && slot_at(PCI_MEM32_BASE, 0x2000) == 4098 &&
	    slot_at(PCI_MEM32_BASE + 0x3000, 0x5000) == 4099 &&
	    slot_at(PCI_MEM32_BASE + 0x9000, 0x7000) == 4100 &&
	    fk.slot[4099].host == fk.slot[4098].host + 0x3000,
	    "an MSI-X table at 0x2000 and a PBA at 0x8000 of BAR 0: three "
	    "memslots around their pages");
	tally_check(cfg_rd(0, PCI_CAPABILITY_LIST, 1) == 0x40 &&
	    cfg_rd(0, 0x41, 1) == MSI_AT && cfg_rd(0, MSI_AT + 1, 1) ==
	    MSIX_GUEST && cfg_rd(0, MSIX_GUEST, 1) == PCI_CAP_ID_MSIX &&
	    cfg_rd(0, MSIX_GUEST + 1, 1) == 0 &&
	    cfg_rd(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2) == 3 &&
	    cfg_rd(0, MSIX_GUEST + PCI_MSIX_TABLE, 4) == 0x2000 &&
	    cfg_rd(0, MSIX_GUEST + PCI_MSIX_PBA, 4) == 0x8000,
	    "MSI-X: the VMM's capability last, 4 vectors, its table and PBA "
	    "where the device has them");
	fk.nbario = 0;
	memset(data, 0, sizeof(data));
	tally_check(pci_mmio(&vm, PCI_MEM32_BASE + 0x200c, 4, data, 0) == 1 &&
	    memcmp(data, "\1\0\0\0", 4) == 0 &&
	    pci_mmio(&vm, PCI_MEM32_BASE + 0x8004, 4, data, 1) == 1 &&
	    fk.nbario == 0, "the table and the PBA: the bus's, each vector "
	    "masked");
	tally_check(pci_mmio(&vm, PCI_MEM32_BASE + 0x2040, 4, data, 0) == 1 &&
	    pci_mmio(&vm, PCI_MEM32_BASE + 0x8008, 4, data, 1) == 1 &&
	    fk.nbario == 2, "the rest of their pages: served by the region");
	teardown();

	fresh(1);
	fk.bar[0].size = 256;
	fk.bar[0].mmap = 0;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	fk.nbario = 0;
	memset(data, 0, sizeof(data));
	said_begin();
	errno = EBADMSG;
	n = pci_mmio(&vm, bar_at(0, 0, 0) + 0xfe, 4, data, 0);
	said_end();
	tally_check(n == 1 && fk.nbario == 0 && memcmp(data, "\xff\xff\xff\xff",
	    4) == 0 && strstr(said, "vfio: 0000:01:00.0: BAR 0 at 0xfe, 4 "
	    "bytes: past the device's BAR") != NULL,
	    "a BAR of 256 bytes, read across its end: all ones, said as past "
	    "it, no stale error");
	if (strstr(said, "past the device's BAR") == NULL)
		printf("    said: %s", said);
	teardown();
}

/*
 * INTx.  Four functions on the slot, each device saying INTA: INTA to
 * INTD in function order and GSIs 16 to 19, each function's _PRT entry
 * its slot and the pin the guest reads, no slot and pin or GSI twice;
 * each an irqfd with a resample eventfd that is VFIO's unmask, its
 * eventfd VFIO's trigger.  Interrupt Pin and Line are the VMM's copy:
 * the pin read-only, neither written to the device.  A function whose
 * INTx index VFIO does not offer: no pin, no _PRT entry, no irqfd, and
 * the next function the next pin.  VFIO refusing INTx, -A without
 * function 0, a fifth function with a pin on the slot and a ninth INTx
 * line in the VM each end the setup with exit 5; the last two before
 * any irqfd or VFIO_DEVICE_SET_IRQS.
 */

/* name: nothing of INTx wired, no irqfd and no VFIO_DEVICE_SET_IRQS. */
static void
unwired(const char *name)
{
	char	what[256];

	(void)snprintf(what, sizeof(what), "%s: refused before any irqfd or "
	    "VFIO_DEVICE_SET_IRQS", name);
	tally_check(fk.nirqfd == 0 && strstr(fk.log, "irqfd:") == NULL &&
	    strstr(fk.log, "irqs:") == NULL &&
	    strstr(fk.log, "unmask:") == NULL, "%s", what);
}

static void
test_intx(void)
{
	struct acpi_prt	prt[ACPI_PRT_MAX];
	struct pci_func	pf;
	uint8_t		before[4096], after[4096];
	uint32_t	pin;
	int		n, i, ok;

	printf("the function on the bus: INTx\n");
	(void)limit(RAM);
	fresh(4);
	tally_check(setup() == 0 && cfg_rd(0, PCI_HEADER_TYPE, 1) ==
	    PCI_HEADER_TYPE_MFD, "four functions: 00:02.0 says it has more");
	n = pci_prt(prt, ACPI_PRT_MAX);
	for (ok = n == 4, i = 0; ok && i < n; i++) {
		pin = cfg_rd(i, PCI_INTERRUPT_PIN, 1);
		ok = prt[i].slot == 2 && pin == (uint32_t)(i + 1) &&
		    prt[i].pin == pin - 1 && prt[i].gsi == PCI_INTX_BASE + i;
	}
	tally_check(ok, "four functions, each device saying INTA: INTA to INTD "
	    "and GSIs 16 to 19, each _PRT entry the pin the guest reads, so "
	    "no slot and pin, no GSI twice");
	for (ok = fk.nirqfd == 4, i = 0; ok && i < 4; i++)
		ok = fk.irqfd[i].flags == KVM_IRQFD_FLAG_RESAMPLE &&
		    fk.irqfd[i].gsi == (uint32_t)(PCI_INTX_BASE + i) &&
		    (int)fk.irqfd[i].fd ==
		    fk.dev[i].efd[VFIO_PCI_INTX_IRQ_INDEX] &&
		    (int)fk.irqfd[i].resamplefd == fk.dev[i].unmask &&
		    fk.dev[i].unmask >= 0;
	tally_check(ok,
	    "each an irqfd on its GSI with a resample eventfd: VFIO's "
	    "trigger is its eventfd, VFIO's unmask its resample");
	dev_cfg(0, before);
	fk.log[0] = '\0';
	cfg_wr(0, PCI_INTERRUPT_LINE, 1, 0x0b);
	cfg_wr(0, PCI_INTERRUPT_PIN, 1, 0x03);
	cfg_wr(1, PCI_INTERRUPT_LINE, 2, 0x0405);
	dev_cfg(0, after);
	tally_check(cfg_rd(0, PCI_INTERRUPT_LINE, 1) == 0x0b &&
	    cfg_rd(0, PCI_INTERRUPT_PIN, 1) == 1 &&
	    cfg_rd(1, PCI_INTERRUPT_LINE, 1) == 0x05 &&
	    cfg_rd(1, PCI_INTERRUPT_PIN, 1) == 2 &&
	    memcmp(before, after, sizeof(before)) == 0 &&
	    strstr(fk.log, "cfgwr:") == NULL,
	    "Interrupt Line the guest's in the copy, Interrupt Pin read-only; "
	    "neither written to the device");
	teardown();

	fresh(3);
	fk.dev[1].intx0 = 1;
	tally_check(setup() == 0 && strstr(said,
	    "vfio: 0000:01:00.1 is 00:02.1, "
	    "INTx none") != NULL, "a function VFIO offers no INTx index: set "
	    "up, with no line");
	n = pci_prt(prt, ACPI_PRT_MAX);
	tally_check(n == 2 && cfg_rd(0, PCI_INTERRUPT_PIN, 1) == 1 &&
	    cfg_rd(1, PCI_INTERRUPT_PIN, 1) == 0 &&
	    cfg_rd(2, PCI_INTERRUPT_PIN, 1) == 2 && prt[0].slot == 2 &&
	    prt[0].pin == 0 && prt[0].gsi == PCI_INTX_BASE &&
	    prt[1].slot == 2 && prt[1].pin == 1 &&
	    prt[1].gsi == PCI_INTX_BASE + 1, "it: no pin and no _PRT entry; "
	    "00:02.2 INTB on GSI 17");
	tally_check(fk.nirqfd == 2 && fk.dev[1].efd[VFIO_PCI_INTX_IRQ_INDEX] ==
	    -1 && fk.dev[1].unmask == -1, "it: no irqfd, no INTx trigger or "
	    "unmask");
	teardown();

	fresh(1);
	fk.nointx = 1;
	late("VFIO refusing INTx", VMM_EXIT_GPU, "VFIO refuses INTx");
	fresh(1);
	fk.dev[0].addr = "0000:01:00.3";
	tally_check(setup() == 0 && strstr(said,
	    "vfio: 0000:01:00.3 is 00:02.0,") != NULL,
	    "-A without function 0: its .3 at 00:02.0");
	tally_check(cfg_rd(0, PCI_VENDOR_ID, 4) == 0x28b810de,
	    "it: the guest reads its ids at 00:02.0");
	teardown();
	fresh(2);
	fk.dev[0].addr = "0000:01:00.2";
	fk.dev[1].addr = "0000:01:00.5";
	tally_check(setup() == 0 && strstr(said,
	    "vfio: 0000:01:00.2 is 00:02.0,") != NULL && strstr(said,
	    "vfio: 0000:01:00.5 is 00:02.3,") != NULL,
	    "-A of .2 and .5: 00:02.0 and 00:02.3, the lowest at 0");
	teardown();

	fresh(5);
	late("a fifth INTx function on the slot", VMM_EXIT_GPU,
	    "pci: 00:02.4: past 4 INTx pins a slot");
	tally_check(strstr(said, "lines a VM") == NULL,
	    "a fifth INTx function on the slot: the slot's bound alone said");
	unwired("a fifth INTx function on the slot");
	for (ok = 1, i = 0; i < 5; i++)
		ok = ok && closed(fk.dev[i].fd);
	tally_check(ok,
	    "a fifth INTx function on the slot: every device closed");

	/* Eight lines on slots 0 and 1 first: 00:00.1 to .4, 00:01.0 to .3. */
	fresh(1);
	for (ok = 1, i = 0; i < PCI_INTX_MAX; i++) {
		memset(&pf, 0, sizeof(pf));
		pf.dev = (uint8_t)(i / PCI_PIN_MAX);
		pf.fn = (uint8_t)(i % PCI_PIN_MAX + (pf.dev == 0));
		pf.vendor = 0x1af4;
		pf.device = 0x10f0;
		pf.class = 0xff0000;
		pf.multi = 1;
		pf.intx = 1;
		ok = ok && pci_add(&vm, &pf) != NULL;
	}
	tally_check(ok, "eight INTx lines on slots 0 and 1");
	late("a ninth INTx line in the VM", VMM_EXIT_GPU,
	    "pci: 00:02.0: past 8 INTx lines a VM");
	tally_check(strstr(said, "pins a slot") == NULL,
	    "a ninth INTx line in the VM: the VM's bound alone said");
	unwired("a ninth INTx line in the VM");
}

/*
 * MSI and MSI-X.  The guest's MSI, MSI-X table and PBA, and their
 * GSIs: MSI's vector first, then MSI-X's.
 */
#define MSI_FLAGS	(MSI_AT + PCI_MSI_FLAGS)
#define MSI_LO		(MSI_AT + PCI_MSI_ADDRESS_LO)
#define MSI_HI		(MSI_AT + PCI_MSI_ADDRESS_HI)
#define MSI_DATA	(MSI_AT + PCI_MSI_DATA_64)
#define MSI_MASK	(MSI_AT + PCI_MSI_MASK_64)
#define MSI_PEND	(MSI_AT + PCI_MSI_PENDING_64)
#define MSI_GSI		PCI_GSI_BASE
#define TAB(v, reg)	(PCI_MEM32_BASE + 0x2000 + 16 * (v) + (reg))
#define PBA		(PCI_MEM32_BASE + 0x8000)
#define MSIX_GSI(v)	(PCI_GSI_BASE + 1 + (v))
#define I_INTX		VFIO_PCI_INTX_IRQ_INDEX
#define I_MSI		VFIO_PCI_MSI_IRQ_INDEX
#define I_MSIX		VFIO_PCI_MSIX_IRQ_INDEX

/* The route KVM has for gsi, its address and data; 0 without one. */
static int
route_of(uint32_t gsi, uint32_t *lo, uint32_t *hi, uint32_t *data)
{
	int	i;

	for (i = 0; i < fk.nr; i++)
		if (fk.route[i].gsi == gsi &&
		    fk.route[i].type == KVM_IRQ_ROUTING_MSI) {
			*lo = fk.route[i].u.msi.address_lo;
			*hi = fk.route[i].u.msi.address_hi;
			*data = fk.route[i].u.msi.data;
			return (1);
		}
	return (0);
}

/* The guest at a BAR, 4 bytes. */
static uint32_t
bar_rd(uint64_t a)
{
	uint32_t	v = 0;

	if (pci_mmio(&vm, a, 4, (uint8_t *)&v, 0) != 1)
		return (0xdeadbeef);
	return (v);
}

static void
bar_wr(uint64_t a, uint32_t v)
{
	(void)pci_mmio(&vm, a, 4, (uint8_t *)&v, 1);
}

/* An eventfd's count, read: what VFIO wrote that no one has taken. */
static uint64_t
count_of(int efd)
{
	uint64_t	n = 0;

	if (read(efd, &n, sizeof(n)) != sizeof(n))
		return (0);
	return (n);
}

/* What VFIO does at an interrupt: its trigger eventfd written. */
static void
raise_efd(int efd)
{
	uint64_t	one = 1;

	if (write(efd, &one, sizeof(one)) != sizeof(one))
		err(1, "write");
}

/* fk.log is want; else both said. */
static int
logged(const char *want)
{
	if (strcmp(fk.log, want) == 0)
		return (1);
	printf("    got:  %s\n    want: %s\n", fk.log, want);
	return (0);
}

/*
 * Plain MSI, the Ada's: one vector, 64-bit, no mask.  Enable turns
 * VFIO's INTx off and takes its resample irqfd off, then MSI on, the
 * vector routed and its irqfd on first; a data write while enabled
 * commits once at each width; an address write alone, and a flags
 * write that keeps Enable, commit nothing; Linux's two-step move commits
 * twice; Enable cleared puts VFIO's MSI off, then the resample irqfd and
 * INTx back.  Then a maskable MSI: Enable with the vector masked routes
 * nothing; an interrupt while masked counts in its eventfd, and the
 * pending bit is a ppoll with no wait; the unmask commits and puts the
 * irqfd back, and reads and writes no eventfd; a data write while
 * unmasked commits nothing; the mask takes the irqfd off.  Then four
 * vectors that mask, with MSI-X too: the guest may mask four alone;
 * Enable takes the number the guest asked for, no more than four, and
 * hands VFIO that many eventfds; each vector's route is the data with
 * its number in the low bits, on its own GSI, masked and unmasked
 * alone; MSI-X's Enable while MSI is on puts MSI off in VFIO and MSI-X
 * on, with no INTx between, then MSI's irqfds off.
 */
static void
test_msi(void)
{
	char		 want[256];
	struct kvm_irqfd	*q;
	uint32_t	 lo = 0, hi = 0, data = 0;
	int		 n, a, b, c, np, efd, i, ok;

	printf("MSI: the Ada's, one vector, no mask\n");
	(void)limit(RAM);
	fresh(1);
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, MSI_LO, 4, 0xfee00000);
	cfg_wr(0, MSI_HI, 4, 0);
	cfg_wr(0, MSI_DATA, 2, 0x41);
	tally_check(fk.nroute == 0 && fk.on[MSI_GSI] == -1,
	    "the address and data "
	    "written with Enable off: nothing routed, no irqfd");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
	(void)snprintf(want, sizeof(want), "route irqfd:%d off:0000:01:00.0:%u "
	    "unirqfd:16 irqs:0000:01:00.0:%u", MSI_GSI, I_INTX, I_MSI);
	tally_check(logged(want),
	    "Enable: the vector's route and irqfd, then VFIO's "
	    "INTx off and INTx's resample irqfd off, then VFIO's MSI on");
	tally_check(fk.dev[0].type == (int)I_MSI &&
	    fk.dev[0].nefd[I_MSI] == 1 &&
	    fk.dev[0].efd[I_MSI] == fk.on[MSI_GSI] && fk.on[16] == -1,
	    "VFIO's MSI trigger is the irqfd's eventfd on GSI 24; GSI 16 has "
	    "no irqfd");
	tally_check(route_of(MSI_GSI, &lo, &hi, &data) && lo == 0xfee00000 &&
	    hi == 0 && data == 0x41, "the route: the guest's address and data");

	n = fk.nroute;
	cfg_wr(0, MSI_DATA, 1, 0x42);
	a = fk.nroute - n;
	cfg_wr(0, MSI_DATA, 2, 0x43);
	b = fk.nroute - n - a;
	cfg_wr(0, MSI_DATA, 4, 0x44);
	c = fk.nroute - n - a - b;
	tally_check(a == 1 && b == 1 && c == 1 && route_of(MSI_GSI, &lo, &hi,
	    &data) && data == 0x44, "a data write while enabled commits once, "
	    "at width 1, 2 and 4");
	n = fk.nroute;
	cfg_wr(0, MSI_LO, 4, 0xfee01000);
	cfg_wr(0, MSI_HI, 4, 0);
	tally_check(fk.nroute == n, "an address write alone commits nothing");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
	cfg_wr(0, MSI_AT, 4, (uint32_t)PCI_MSI_FLAGS_ENABLE << 16);
	tally_check(fk.nroute == n && fk.log[0] == '\0',
	    "a flags write that keeps "
	    "Enable commits nothing, and VFIO hears nothing");
	cfg_wr(0, MSI_LO, 4, 0xfee00000);
	cfg_wr(0, MSI_HI, 4, 0);
	cfg_wr(0, MSI_DATA, 2, 0x51);
	cfg_wr(0, MSI_LO, 4, 0xfee02000);
	cfg_wr(0, MSI_HI, 4, 0);
	cfg_wr(0, MSI_DATA, 2, 0x51);
	tally_check(fk.nroute - n == 2 && route_of(MSI_GSI, &lo, &hi, &data) &&
	    lo == 0xfee02000 && data == 0x51, "Linux's two-step move: two "
	    "commits, the second's routed");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_FLAGS, 2, 0);
	(void)snprintf(want, sizeof(want), "off:0000:01:00.0:%u irqfd:16 "
	    "irqs:0000:01:00.0:%u unmask:0000:01:00.0:%u unirqfd:%d", I_MSI,
	    I_INTX, I_INTX, MSI_GSI);
	tally_check(logged(want), "Enable cleared: VFIO's MSI off, then INTx's "
	    "resample irqfd and VFIO's INTx back, then the vector's irqfd off");
	q = &fk.irqfd[(fk.nirqfd - 1) % IRQFD_MAX];
	tally_check(fk.dev[0].type == (int)I_INTX && fk.on[16] ==
	    fk.dev[0].efd[I_INTX] && q->flags == KVM_IRQFD_FLAG_RESAMPLE &&
	    (int)q->resamplefd == fk.dev[0].unmask, "INTx back as at setup: "
	    "its irqfd with the resample VFIO unmasks by");
	teardown();

	printf("MSI: one that masks\n");
	fresh(1);
	fk.msi_mask = 1;
	if (setup() != 0)
		errx(1, "setup");
	tally_check(cfg_rd(0, MSI_FLAGS, 2) == (PCI_MSI_FLAGS_64BIT |
	    PCI_MSI_FLAGS_MASKBIT), "the capability masks, as the device's");
	cfg_wr(0, MSI_LO, 4, 0xfee00000);
	cfg_wr(0, MSI_DATA, 2, 0x61);
	cfg_wr(0, MSI_MASK, 4, 1);
	fk.log[0] = '\0';
	cfg_wr(0, MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
	(void)snprintf(want, sizeof(want), "off:0000:01:00.0:%u unirqfd:16 "
	    "irqs:0000:01:00.0:%u", I_INTX, I_MSI);
	tally_check(logged(want) && fk.nroute == 0,
	    "Enable with the vector masked: "
	    "VFIO's MSI on, no route and no irqfd");
	efd = fk.dev[0].efd[I_MSI];
	raise_efd(efd);
	np = fk.nppoll;
	tally_check(cfg_rd(0, MSI_PEND, 4) == 1 && fk.nppoll == np + 1 &&
	    fk.ppoll_wait == 0, "an interrupt while masked: pending, read by "
	    "one ppoll with no wait");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_MASK, 4, 0);
	(void)snprintf(want, sizeof(want), "route irqfd:%d", MSI_GSI);
	tally_check(logged(want) && fk.on[MSI_GSI] == efd,
	    "the unmask: the commit, "
	    "then the irqfd back");
	tally_check(count_of(efd) == 1,
	    "the unmask reads and writes no eventfd: "
	    "the count stays for KVM's assign");
	n = fk.nroute;
	cfg_wr(0, MSI_DATA, 2, 0x62);
	tally_check(fk.nroute == n,
	    "a data write while unmasked commits nothing: "
	    "the next unmask does");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_MASK, 4, 1);
	(void)snprintf(want, sizeof(want), "unirqfd:%d", MSI_GSI);
	tally_check(logged(want), "the mask: the irqfd off, and nothing else");
	teardown();

	printf("MSI: four vectors that mask, and MSI-X\n");
	fresh(1);
	fk.msi_n = 4;
	fk.msi_mask = 1;
	fk.msix = 4;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	tally_check(cfg_rd(0, MSI_FLAGS, 2) == (PCI_MSI_FLAGS_64BIT |
	    PCI_MSI_FLAGS_MASKBIT | 2 << 1), "four vectors offered, as VFIO "
	    "counts them");
	cfg_wr(0, MSI_MASK, 4, 0xffffffff);
	tally_check(cfg_rd(0, MSI_MASK, 4) == 0xf, "the guest masks the four "
	    "alone");
	cfg_wr(0, MSI_LO, 4, 0xfee00000);
	cfg_wr(0, MSI_DATA, 2, 0x5f);
	cfg_wr(0, MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE | 2 << 4);
	tally_check(fk.dev[0].type == (int)I_MSI &&
	    fk.dev[0].nefd[I_MSI] == 4 &&
	    fk.nroute == 0, "Enable with four asked, all masked: four "
	    "eventfds to VFIO, nothing routed");
	cfg_wr(0, MSI_MASK, 4, 0);
	for (ok = 1, i = 0; ok && i < 4; i++)
		ok = route_of(MSI_GSI + (uint32_t)i, &lo, &hi, &data) &&
		    lo == 0xfee00000 && hi == 0 &&
		    data == (0x5cU | (uint32_t)i) && fk.on[MSI_GSI + i] != -1;
	tally_check(ok,
	    "the unmask: a route and an irqfd on each of GSIs 24 to "
	    "27, the data's low two bits the vector's number");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_MASK, 4, 1 << 2);
	(void)snprintf(want, sizeof(want), "unirqfd:%d", MSI_GSI + 2);
	tally_check(logged(want), "vector 2 masked: its irqfd alone off");
	fk.log[0] = '\0';
	cfg_wr(0, MSI_MASK, 4, 0);
	(void)snprintf(want, sizeof(want), "irqfd:%d", MSI_GSI + 2);
	tally_check(logged(want),
	    "and unmasked: its irqfd alone back, its route "
	    "unchanged");
	/* MSI-X's past MSI's, which is longer when it masks. */
	n = (int)cfg_rd(0, MSI_AT + PCI_CAP_LIST_NEXT, 1);
	fk.log[0] = '\0';
	cfg_wr(0, (uint32_t)n + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	(void)snprintf(want, sizeof(want), "off:0000:01:00.0:%u "
	    "irqs:0000:01:00.0:%u unirqfd:%d unirqfd:%d unirqfd:%d "
	    "unirqfd:%d", I_MSI, I_MSIX, MSI_GSI, MSI_GSI + 1, MSI_GSI + 2,
	    MSI_GSI + 3);
	tally_check(cfg_rd(0, (uint32_t)n, 1) == PCI_CAP_ID_MSIX &&
	    logged(want) &&
	    fk.dev[0].type == (int)I_MSIX &&
	    fk.dev[0].nefd[I_MSIX] == 4, "MSI-X's Enable while MSI is on: "
	    "VFIO's MSI off, its MSI-X on, no INTx between, then MSI's four "
	    "irqfds off");
	teardown();

	fresh(1);
	fk.msi_n = 4;
	fk.msi_mask = 1;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE | 5 << 4);
	tally_check(fk.dev[0].nefd[I_MSI] == 4, "Enable with 32 asked of four: "
	    "four eventfds to VFIO");
	teardown();
}

/*
 * MSI-X, a card's that has it: Enable with every vector masked turns
 * VFIO's INTx off and its resample irqfd, then every vector on in VFIO
 * at once, routing nothing; an unmask commits and puts the irqfd on, the
 * mask takes it off; an interrupt while masked counts in the eventfd,
 * the PBA read is one ppoll with no wait, and the unmask puts the irqfd
 * back and nothing more; the Function Mask takes every irqfd off and
 * back; Enable cleared puts MSI-X off in VFIO and INTx back.
 */
static void
test_msix(void)
{
	char		want[256];
	uint32_t	lo = 0, hi = 0, data = 0;
	int		np, efd;

	printf("MSI-X: a card's that has it\n");
	(void)limit(RAM);
	fresh(1);
	fk.msix = 4;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_LOWER_ADDR), 0xfee00000);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_UPPER_ADDR), 0);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_DATA), 0x71);
	fk.log[0] = '\0';
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	(void)snprintf(want, sizeof(want), "off:0000:01:00.0:%u unirqfd:16 "
	    "irqs:0000:01:00.0:%u", I_INTX, I_MSIX);
	tally_check(logged(want) && fk.dev[0].nefd[I_MSIX] == 4 &&
	    fk.nroute == 0,
	    "Enable with every vector masked: VFIO's INTx off and its "
	    "resample irqfd, then all 4 vectors on in VFIO, nothing routed");
	efd = fk.dev[0].efd[I_MSIX];
	fk.log[0] = '\0';
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
	(void)snprintf(want, sizeof(want), "route irqfd:%d", MSIX_GSI(0));
	tally_check(logged(want) && fk.on[MSIX_GSI(0)] == efd &&
	    route_of(MSIX_GSI(0), &lo, &hi, &data) && lo == 0xfee00000 &&
	    data == 0x71, "an unmask: the route, then the irqfd, on VFIO's "
	    "eventfd for the vector");
	fk.log[0] = '\0';
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 1);
	(void)snprintf(want, sizeof(want), "unirqfd:%d", MSIX_GSI(0));
	tally_check(logged(want),
	    "masking takes the irqfd off, and nothing else");
	raise_efd(efd);
	np = fk.nppoll;
	tally_check(bar_rd(PBA) == 1 && bar_rd(PBA + 4) == 0 &&
	    fk.nppoll == np + 2 &&
	    fk.ppoll_wait == 0, "an interrupt while masked: its PBA bit set, "
	    "a PBA read a ppoll with no wait");
	fk.log[0] = '\0';
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
	(void)snprintf(want, sizeof(want), "irqfd:%d", MSIX_GSI(0));
	tally_check(logged(want) && count_of(efd) == 1,
	    "unmask puts the irqfd back "
	    "and nothing more: no commit, no eventfd read or written, the "
	    "count left for KVM's assign");
	fk.log[0] = '\0';
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE |
	    PCI_MSIX_FLAGS_MASKALL);
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	(void)snprintf(want, sizeof(want), "unirqfd:%d irqfd:%d", MSIX_GSI(0),
	    MSIX_GSI(0));
	tally_check(logged(want),
	    "the Function Mask: the irqfd off, and back when "
	    "it clears");
	fk.log[0] = '\0';
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, 0);
	(void)snprintf(want, sizeof(want), "off:0000:01:00.0:%u irqfd:16 "
	    "irqs:0000:01:00.0:%u unmask:0000:01:00.0:%u unirqfd:%d", I_MSIX,
	    I_INTX, I_INTX, MSIX_GSI(0));
	tally_check(logged(want),
	    "Enable cleared: VFIO's MSI-X off, INTx back, the "
	    "vector's irqfd off");
	teardown();
}

/* The start of the kth second of the budget's clock from now, 20 ms in. */
static void
second(int k)
{
	struct timespec	t, d;

	if (fake) {
		fake_now.tv_sec += k;
		fake_now.tv_nsec = 20000000L;
		return;
	}
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	d.tv_sec = k - 1;
	d.tv_nsec = 1000000000L - t.tv_nsec + 20000000L;
	if (d.tv_nsec >= 1000000000L) {
		d.tv_sec++;
		d.tv_nsec -= 1000000000L;
	}
	(void)nanosleep(&d, NULL);
}

/*
 * After an exit that found the budget spent: one sleep, to the start of
 * second at, in which the debt is paid, on the monotonic clock,
 * absolute, with no lock held, before the exit asked KVM for anything
 * (had, items() as it began); then the exit done.  Before it, no sleep.
 */
static int
slept(int before, int s0, time_t at, int had)
{
	return (before == s0 && fk.nsleep == s0 + 1 &&
	    fk.sleep_clock == CLOCK_MONOTONIC &&
	    fk.sleep_flags == TIMER_ABSTIME && fk.sleep_at.tv_sec == at &&
	    fk.sleep_at.tv_nsec == 0 && fk.sleep_held == 0 &&
	    fk.sleep_items == had && items() > had);
}

/*
 * The budget: 100 changes a function a second, and the vcpu whose exit
 * would make the 101st sleeps to the second's end first, holding no
 * lock: the 101st a commit (an MSI data write), an irqfd change (an
 * MSI-X mask) or a VFIO_DEVICE_SET_IRQS (MSI-X's Enable cleared).  An
 * exit begun under the budget is made whole: a Function Mask cleared
 * at the 92nd arms all PCI_MSIX_MAX vectors, and the next exit sleeps
 * before it makes one, until the seconds after have paid the debt.
 */
static void
test_budget(void)
{
	struct timespec	t;
	int		i, s0, before, had, n;

	printf("the budget\n");
	(void)limit(RAM);
	fresh(1);
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, MSI_LO, 4, 0xfee00000);
	cfg_wr(0, MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
	second(1);
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	s0 = fk.nsleep;
	for (i = 0; i < 100; i++)
		cfg_wr(0, MSI_DATA, 2, (uint32_t)(0x30 + i % 2));
	before = fk.nsleep;
	had = items();
	cfg_wr(0, MSI_DATA, 2, 0x40);
	tally_check(slept(before, s0, t.tv_sec + 1, had),
	    "the 101st commit in a "
	    "second: the vcpu sleeps to its end, absolute, monotonic, holding "
	    "no lock");
	teardown();

	fresh(1);
	fk.msix = 4;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_LOWER_ADDR), 0xfee00000);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_DATA), 0x71);
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
	second(1);
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	s0 = fk.nsleep;
	for (i = 0; i < 100; i++)
		bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), (uint32_t)(~i & 1));
	before = fk.nsleep;
	had = items();
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 1);
	tally_check(slept(before, s0, t.tv_sec + 1, had),
	    "the 101st irqfd change "
	    "in a second: the vcpu sleeps to its end, holding no lock");
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
	second(1);
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	s0 = fk.nsleep;
	for (i = 0; i < 100; i++)
		bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), (uint32_t)(~i & 1));
	before = fk.nsleep;
	had = items();
	fk.log[0] = '\0';
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, 0);
	tally_check(strncmp(fk.log, "off:", 4) == 0 &&
	    slept(before, s0, t.tv_sec + 1, had), "the 101st a "
	    "VFIO_DEVICE_SET_IRQS of an Enable cleared: the vcpu sleeps, "
	    "once, first");
	teardown();

	fresh(1);
	fk.msix = PCI_MSIX_MAX;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	for (i = 0; i < PCI_MSIX_MAX; i++) {
		bar_wr(TAB(i, PCI_MSIX_ENTRY_LOWER_ADDR), 0xfee00000);
		bar_wr(TAB(i, PCI_MSIX_ENTRY_DATA), (uint32_t)(0x40 + i));
	}
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
	second(1);
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	s0 = fk.nsleep;
	had = items();
	for (i = 0; i < 90; i++)
		bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), (uint32_t)(~i & 1));
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE |
	    PCI_MSIX_FLAGS_MASKALL);
	for (i = 1; i < PCI_MSIX_MAX; i++)
		bar_wr(TAB(i, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	n = items() - had;
	tally_check(fk.nsleep == s0 && n == 91 + 2 * PCI_MSIX_MAX - 1 &&
	    n < PCI_BUDGET + 2 * PCI_MSIX_MAX, "the Function Mask cleared at "
	    "the 92nd change: all the vectors armed in one exit, no sleep, "
	    "under 100 and one exit's two a vector");
	before = fk.nsleep;
	had = items();
	bar_wr(TAB(5, PCI_MSIX_ENTRY_VECTOR_CTRL), 1);
	tally_check(slept(before, s0, t.tv_sec + 3, had) && items() == had + 1,
	    "the next exit, a mask: the vcpu sleeps before any route or "
	    "irqfd change, past the next second, still owed, to the third, "
	    "in which the 246 past the budget are paid, then takes the "
	    "irqfd off");
	teardown();
}

/*
 * One exit of test_debt's loop: the Function Mask's word (cfg) or vector
 * 0's control written v, its changes added to *n.  Returns 0, nothing
 * added, when it began at second end or later, or slept to it: its
 * changes fall past the seconds counted.
 */
static int
debt_exit(time_t end, int *n, int cfg, uint32_t v)
{
	struct timespec	t;
	int		before, had;

	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	if (t.tv_sec >= end)
		return (0);
	before = fk.nsleep;
	had = items();
	if (cfg)
		cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, v);
	else
		bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), v);
	if (fk.nsleep != before && fk.sleep_at.tv_sec >= end)
		return (0);
	*n += items() - had;
	return (1);
}

/*
 * A function of PCI_MSIX_MAX vectors, each with an entry, Enable and the
 * Function Mask set, every vector unmasked: none armed yet.
 */
static void
debt_setup(void)
{
	int	i;

	fresh(1);
	fk.msix = PCI_MSIX_MAX;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	for (i = 0; i < PCI_MSIX_MAX; i++) {
		bar_wr(TAB(i, PCI_MSIX_ENTRY_LOWER_ADDR), 0xfee00000);
		bar_wr(TAB(i, PCI_MSIX_ENTRY_DATA), (uint32_t)(0x40 + i));
	}
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE |
	    PCI_MSIX_FLAGS_MASKALL);
	for (i = 0; i < PCI_MSIX_MAX; i++)
		bar_wr(TAB(i, PCI_MSIX_ENTRY_VECTOR_CTRL), 0);
}

/*
 * The debt (decision 8): what an exit begun under the budget makes past
 * it, the seconds after pay, PCI_BUDGET each.  The worst case: all
 * PCI_MSIX_MAX vectors unmasked at the 99th change, the Function Mask
 * set takes every irqfd off in one exit, no sleep; cleared, the exit
 * sleeps first, past the next second, to the one in which the debt is
 * paid, then puts them back; and the next exit sleeps again.  The line
 * is said once, and the changes past the budget counted on the VMM's
 * last line.  Then a loop that sets and clears the Function Mask, 98
 * changes of a vector's mask between, makes at most PCI_BUDGET a second
 * and one PCI_BURST in T_DEBT seconds; with the count set to 0 at each
 * second, as before the debt, it makes about 200 a second, past it.
 */
#ifndef T_DEBT
#define T_DEBT	4
#endif

static void
test_debt(void)
{
	struct timespec	 t;
	time_t		 end;
	const char	*p;
	int		 i, s0, before, had, n;

	printf("the debt\n");
	(void)limit(RAM);
	debt_setup();
	said_begin();
	/*
	 * The Function Mask cleared at a second's start arms every vector,
	 * 156 past the budget; a mask then sleeps two seconds, to 56, and
	 * makes one more; the second after, the count is 0.
	 */
	second(1);
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 1);
	second(1);
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	s0 = fk.nsleep;
	had = items();
	for (i = 0; i < 99; i++)
		bar_wr(TAB(0, PCI_MSIX_ENTRY_VECTOR_CTRL), (uint32_t)(i & 1));
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE |
	    PCI_MSIX_FLAGS_MASKALL);
	n = items() - had;
	tally_check(fk.nsleep == s0 && n == 99 + PCI_MSIX_MAX,
	    "the Function Mask "
	    "set at the 100th change, all the vectors unmasked: every irqfd "
	    "off in one exit, no sleep");
	before = fk.nsleep;
	had = items();
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	tally_check(slept(before, s0, t.tv_sec + 2, had) &&
	    items() == had + PCI_MSIX_MAX && n <= PCI_BUDGET + PCI_BURST,
	    "cleared: the vcpu sleeps first, past the next second, still "
	    "owed, to the one after, in which the 127 past the budget are "
	    "paid; "
	    "then every irqfd back; the first second under 100 and a burst");
	before = fk.nsleep;
	had = items();
	bar_wr(TAB(5, PCI_MSIX_ENTRY_VECTOR_CTRL), 1);
	tally_check(slept(before, before, t.tv_sec + 3, had) &&
	    items() == had + 1, "the next exit, a mask: the vcpu sleeps "
	    "again, the 55 past the budget paid a second later");
	teardown();
	said_end();
	for (n = 0, p = said; (p = strstr(p, "past 100 interrupt changes a "
	    "second")) != NULL; p++)
		n++;
	tally_check(n == 1 && strstr(said,
	    " 338 changes past the budget") != NULL,
	    "the line said once; the 156, 127 and 55 past the budget counted "
	    "on the last line");

	debt_setup();
	second(1);
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	end = t.tv_sec + T_DEBT;
	s0 = fk.nsleep;
	for (n = 0;;) {
		if (!debt_exit(end, &n, 1, PCI_MSIX_FLAGS_ENABLE))
			break;
		for (i = 0; i < 98; i++)
			if (!debt_exit(end, &n, 0, (uint32_t)(~i & 1)))
				break;
		if (i < 98 || !debt_exit(end, &n, 1, PCI_MSIX_FLAGS_ENABLE |
		    PCI_MSIX_FLAGS_MASKALL))
			break;
	}
	tally_check(fk.nsleep > s0 && n > 2 * PCI_MSIX_MAX &&
	    n <= PCI_BUDGET * T_DEBT + PCI_BURST, "the Function Mask set and "
	    "cleared for 4 seconds, 98 masks between: at most 100 a second "
	    "and one burst");
	teardown();
}

/*
 * check-tsan: four vcpus take BAR exits (the table page past the table,
 * the PBA) and config writes, while a fifth moves BAR 0 and toggles
 * Memory Space Enable, and a sixth toggles a vector's mask past the
 * budget; the sleep's probe finds no lock held.
 */
#ifndef T_ROUNDS
#define T_ROUNDS	2000
#endif

static void *
t_vcpu(void *arg)
{
	uint64_t	v;
	int		i, k = (int)(intptr_t)arg;

	for (i = 0; i < T_ROUNDS; i++) {
		(void)pci_mmio(&vm, bar_at(0, 0, 0) + 0x2040, 4, (uint8_t *)&v,
		    0);
		(void)pci_mmio(&vm, bar_at(0, 0, 0) + 0x8000, 8, (uint8_t *)&v,
		    0);
		cfg_wr(0, PCI_INTERRUPT_LINE, 1, (uint32_t)(k + i));
		(void)cfg_rd(0, PCI_COMMAND, 2);
	}
	return (NULL);
}

static void *
t_mover(void *arg)
{
	int	i;

	(void)arg;
	for (i = 0; i < T_ROUNDS; i++) {
		cfg_wr(0, PCI_BASE_ADDRESS_0, 4, (uint32_t)PCI_MEM32_BASE +
		    (i & 1 ? 0x10000U : 0));
		cfg_wr(0, PCI_COMMAND, 2, i & 2 ? 0 : PCI_COMMAND_MEMORY);
	}
	cfg_wr(0, PCI_BASE_ADDRESS_0, 4, (uint32_t)PCI_MEM32_BASE);
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	return (NULL);
}

static void *
t_budget(void *arg)
{
	int	i;

	(void)arg;
	/*
	 * A toggle counts only while BAR 0 is decoded where bar_at found
	 * it, so while t_mover runs most go nowhere: on, past T_ROUNDS,
	 * until one has slept, as one must once BAR 0 stays put.
	 */
	for (i = 0; i < T_ROUNDS ||
	    __atomic_load_n(&fk.nsleep, __ATOMIC_ACQUIRE) == 0; i++)
		bar_wr(bar_at(0, 0, 0) + 0x200c, (uint32_t)(i & 1));
	return (NULL);
}

static void
test_threads(void)
{
	pthread_t	th[6];
	int		i, ok = 1;

	printf("six vcpus at once\n");
	(void)limit(RAM);
	fresh(1);
	fk.msix = 4;
	fk.bar[0].size = 64 << 10;
	if (setup() != 0)
		errx(1, "setup");
	cfg_wr(0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_LOWER_ADDR), 0xfee00000);
	bar_wr(TAB(0, PCI_MSIX_ENTRY_DATA), 0x71);
	cfg_wr(0, MSIX_GUEST + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
	said_begin();
	for (i = 0; i < 4; i++)
		ok = ok && pthread_create(&th[i], NULL, t_vcpu,
		    (void *)(intptr_t)i) == 0;
	ok = ok && pthread_create(&th[4], NULL, t_mover, NULL) == 0;
	ok = ok && pthread_create(&th[5], NULL, t_budget, NULL) == 0;
	if (!ok)
		errx(1, "pthread_create");
	for (i = 0; i < 6; i++)
		(void)pthread_join(th[i], NULL);
	said_end();
	tally_check(fk.nsleep > 0 && fk.sleep_held == 0 && vmm_halt == 0,
	    "BAR exits, config writes, a BAR moved and decoded on and off, "
	    "and a vcpu past the budget at once: it slept with no lock held, "
	    "nothing failed");
	tally_check(nslots() == 5 && slot_at(PCI_MEM32_BASE, 0x2000) >= 0,
	    "after: BAR 0 decoded where it was put back, its three memslots "
	    "and the other BARs' two");
	teardown();
}

/* A KVM_RUN that fails EFAULT: with a GPU, the guest's crash, once. */
static void
test_efault(void)
{
	int	rv;

	printf("KVM_RUN's EFAULT\n");
	fresh(1);
	vm.vcpu[0].fd = vcpufd;
	vm.vfio = 1;
	said_begin();
	rv = vm_run(&vm);
	said_end();
	tally_check(rv == VMM_EXIT_CRASH && fk.nrun == 1,
	    "with a GPU passed through: exit 3, KVM_RUN not retried");
	fresh(1);
	vm.vfio = 0;
	said_begin();
	rv = vm_run(&vm);
	said_end();
	tally_check(rv == -1 && fk.nrun == 1,
	    "without: the VMM's failure (-1, exit 1), as before");
	vm.vcpu[0].fd = -1;
}

/* The signal on index ix of the first function, and the run's code. */
static int
fire(unsigned ix)
{
	struct timespec	ts = { 0, 1000000 };
	uint64_t	one = 1;
	int		i, rv;

	(void)limit(RAM);
	fresh(1);
	if (setup() != 0 || fk.dev[0].efd[ix] < 0)
		return (-1);
	said_begin();
	if (write(fk.dev[0].efd[ix], &one, sizeof(one)) != sizeof(one))
		err(1, "write");
	for (i = 0; i < 2000 && __atomic_load_n(&vmm_halt,
	    __ATOMIC_ACQUIRE) == 0; i++)
		(void)nanosleep(&ts, NULL);
	rv = vm_run(&vm);
	teardown();
	said_end();
	return (rv);
}

static void
test_signals(void)
{
	printf("the error and request signals\n");
	tally_check(fire(VFIO_PCI_ERR_IRQ_INDEX) == VMM_EXIT_GPU_ERROR &&
	    strstr(said, "vfio: 0000:01:00.0: a device error") != NULL,
	    "an error eventfd write: VMM_EXIT_GPU_ERROR, the function named");
	tally_check(fire(VFIO_PCI_REQ_IRQ_INDEX) == VMM_EXIT_GPU_TAKEN &&
	    strstr(said, "vfio: 0000:01:00.0: the host asks for the device "
	    "back") != NULL,
	    "a request eventfd write: VMM_EXIT_GPU_TAKEN, the function named");
	(void)limit(RAM);
	fresh(1);
	fk.dev[0].pcie = 0;
	tally_check(setup() == 0 &&
	    fk.dev[0].efd[VFIO_PCI_ERR_IRQ_INDEX] == -1 &&
	    fk.dev[0].efd[VFIO_PCI_REQ_IRQ_INDEX] >= 0,
	    "a function that is not PCIe: a request eventfd, no error one");
	teardown();
}

#ifndef VFIO_TSAN
/* A child under seccomp: no ThreadSanitizer runtime can run there. */

/*
 * What a child under the filter tries: madvise with an advice of 0 or
 * more, or one of these.
 */
#define F_SLOT		-1	/* the memslot's request */
#define F_IRQFD		-2	/* KVM_IRQFD */
#define F_IRQS		-3	/* VFIO_DEVICE_SET_IRQS on the device's */
#define F_IRQS_OTHER	-4	/* and on another descriptor */
#define F_SLEEP		-5	/* clock_nanosleep, monotonic, absolute */
#define F_SLEEP_REL	-6	/* and relative */

/*
 * A child under the filter, with -V a descriptor of its own as the
 * device's: op, each request on a descriptor that is no KVM's or VFIO's,
 * so the kernel answers ENOTTY when the filter lets it by; 1 when
 * answered.
 */
static int
filtered(int vfio, int op)
{
	struct timespec	ts = { 0, 0 };
	pid_t		pid;
	void		*p;
	int		st, dev;

	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED || (dev = open("/dev/null", O_RDONLY)) < 0)
			_exit(2);
		if (vmm_seccomp_install(0, -1, NULL, 0, 0, vfio ? &dev : NULL,
		    vfio ? 1 : 0) != 0)
			_exit(3);
		switch (op) {
		case F_SLOT:
			(void)syscall(SYS_ioctl, STDIN_FILENO,
			    KVM_SET_USER_MEMORY_REGION, NULL);
			break;
		case F_IRQFD:
			(void)syscall(SYS_ioctl, STDIN_FILENO, KVM_IRQFD, NULL);
			break;
		case F_IRQS:
			(void)syscall(SYS_ioctl, dev, VFIO_DEVICE_SET_IRQS,
			    NULL);
			break;
		case F_IRQS_OTHER:
			(void)syscall(SYS_ioctl, STDIN_FILENO,
			    VFIO_DEVICE_SET_IRQS, NULL);
			break;
		case F_SLEEP:
			(void)syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC,
			    TIMER_ABSTIME, &ts, NULL);
			break;
		case F_SLEEP_REL:
			(void)syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0,
			    &ts, NULL);
			break;
		default:
			(void)madvise(p, 4096, op);
		}
		_exit(0);
	}
	if (waitpid(pid, &st, 0) != pid)
		err(1, "waitpid");
	if (WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS)
		return (0);
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void
test_filter(void)
{
	printf("the filter\n");
	tally_check(filtered(1, MADV_DONTNEED),
	    "with -V: MADV_DONTNEED answered");
	tally_check(!filtered(1, MADV_REMOVE), "with -V: MADV_REMOVE kills");
	tally_check(filtered(1, F_SLOT), "with -V: KVM_SET_USER_MEMORY_REGION "
	    "answered, for the BARs' memslots");
	tally_check(filtered(1, F_IRQFD), "with -V: KVM_IRQFD answered, for a "
	    "vector's mask and the INTx switch");
	tally_check(filtered(1, F_IRQS) && !filtered(1, F_IRQS_OTHER),
	    "with -V: VFIO_DEVICE_SET_IRQS answered on the device's "
	    "descriptor, and kills on another");
	tally_check(filtered(1, F_SLEEP) && !filtered(1, F_SLEEP_REL),
	    "with -V: clock_nanosleep answered on the monotonic clock to an "
	    "absolute time, and kills relative");
	tally_check(filtered(0, MADV_REMOVE) && filtered(0, MADV_DONTNEED),
	    "without: MADV_REMOVE answered, the balloon's");
	tally_check(!filtered(0, F_SLOT) && !filtered(0, F_IRQFD) &&
	    !filtered(0, F_SLEEP), "without: no memslot request, irqfd or "
	    "sleep");
}
#endif

static void
fatal_handler(int sig)
{
	(void)sig;
	(void)write(STDOUT_FILENO, "FAIL: watchdog\n", 15);
	_exit(1);
}

int
main(void)
{
	tally_unplanned();
	(void)signal(SIGALRM, fatal_handler);
	(void)alarm(WATCHDOG_S);
	ram = mmap(NULL, RAM, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (ram == MAP_FAILED)
		err(1, "mmap");
	if ((vmfd = eventfd(0, EFD_CLOEXEC)) == -1 ||
	    (vcpufd = eventfd(0, EFD_CLOEXEC)) == -1)
		err(1, "eventfd");
	vm.vm_fd = vmfd;
	vm.ram = ram;
	vm.ram_size = RAM;
	vm.mem64_end = PCI_MEM64_END;
	vm.nvcpu = 1;
	vm.vcpu[0].vm = &vm;
	vm.vcpu[0].run = &run;
	vm.vcpu[0].fd = -1;
	if (pthread_mutex_init(&vm.lock, NULL) != 0)
		errx(1, "mutex");

	test_addrs();
	test_order();
	test_refusals();
	test_reset();
	test_groups();
	test_config();
	test_command();
	test_bars();
	test_intx();
	test_msi();
	test_msix();
	fake_on(1);
	test_budget();
	test_debt();
	fake_on(0);
	test_threads();
	test_efault();
	test_signals();
#ifndef VFIO_TSAN
	test_filter();
#endif

	return (tally_done());
}
