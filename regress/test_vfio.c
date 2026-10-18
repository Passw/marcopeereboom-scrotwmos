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
 * test_vfio — a whole GPU's setup (vmm/vfio.c, doc/design-vm-vfio.md)
 * on a fake VFIO and a fake KVM that record each call, with real
 * eventfds and each function's config space in a memfd its descriptor
 * reads.  The setup's order: the group, the container, the IOMMU, its
 * ranges, the limit, KVM's VFIO device and its file, the functions,
 * the reset, the config read, ATS, the map, the error and request
 * eventfds, the close; no map before the reset or the ATS check.  Each
 * refusal with its code and line: a group not viable, an IOVA range
 * that misses RAM, a limit one page short, a function that is not PCI
 * (VMM_EXIT_GPU); EPERM at VFIO_SET_IOMMU (VMM_EXIT_GPU_IR); ATS Enable
 * set (VMM_EXIT_GPU_ATS).  The map: one, IOVA 0 to RAM's end, read and
 * write, at the VMM's RAM.  The reset: every function reset by VFIO at
 * open gives a VFIO_DEVICE_RESET each in -A's order; one function
 * without, or a reset that fails, gives the hot reset with the group; a
 * device the probe lists outside -A refused with its name; no probe
 * answer, or one that lists more devices than fit, VMM_EXIT_GPU_RESET;
 * the line names the call and never a method.  The config read after
 * the reset: ATS that reads on before the reset and off after passes.
 * The container and the group closed whatever the outcome.  A write to
 * the error eventfd ends the run with VMM_EXIT_GPU_ERROR, to the request
 * eventfd with VMM_EXIT_GPU_TAKEN.  -A's list: 1 to 8 functions on one
 * slot, each 0000:bb:dd.f.  And the filter with -V: madvise
 * MADV_DONTNEED answered, MADV_REMOVE kills; without, MADV_REMOVE
 * answered.
 */

#define _GNU_SOURCE	/* memfd_create, MADV_REMOVE */

#include "vmm/vmm.h"

#include <linux/pci_regs.h>
#include <linux/vfio.h>

#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WATCHDOG_S	60
#define RAM		(4ULL << 20)	/* the fake guest's RAM */
#define CFG_OFF		0x10000ULL	/* the config region's, in a memfd */
#define ATS_AT		0x110		/* the fake's ATS capability */

static int	tests_run, tests_passed;

#define CHECK(cond, name) do {						\
	tests_run++;							\
	if (cond) {							\
		tests_passed++;						\
		printf("  ok: %s\n", (name));				\
	} else {							\
		printf("  FAIL: %s\n", (name));				\
	}								\
} while (0)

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

#define DEV_MAX	VFIO_FN_MAX

struct fdev {
	const char	*addr;
	int		 nopci;		/* VFIO_DEVICE_GET_INFO: not PCI */
	int		 noreset;	/* no VFIO_DEVICE_FLAGS_RESET */
	int		 reset_fails;	/* VFIO_DEVICE_RESET: EIO */
	int		 ats_before;	/* ATS Enable before the reset */
	int		 ats_after;	/* and after */
	int		 pcie;		/* has the error index */
	int		 fd;		/* its descriptor, once opened */
	int		 efd[VFIO_PCI_NUM_IRQS];	/* SET_IRQS' eventfds */
};

static struct {
	int				 nonviable;
	int				 eperm;		/* VFIO_SET_IOMMU */
	uint64_t			 iova_start;
	int				 noprobe;	/* hot reset info */
	int				 hot_many;	/* lists 40: ENOSPC */
	int				 hot_extra;	/* lists 01:00.7 */
	int				 container, group;
	struct fdev			 dev[DEV_MAX];
	int				 ndev;
	char				 log[2048];
	int				 nmap;
	struct vfio_iommu_type1_dma_map	 map;
	int				 hot_group, hot_count;
	int				 kvm_dev;
} fk;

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

/* A function's config space, written into its memfd: ATS on or off. */
static void
cfg_write(struct fdev *d, int ats)
{
	uint8_t		cfg[4096];
	uint32_t	hdr;
	uint16_t	ctl;

	memset(cfg, 0, sizeof(cfg));
	cfg[0] = 0xde;
	cfg[1] = 0x10;
	cfg[2] = 0x28;
	cfg[3] = 0x28;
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

static int
fake_hot_info(struct vfio_pci_hot_reset_info *hi)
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

static int
fake_device_fd(const char *addr)
{
	struct fdev	*d = NULL;
	int		 i;

	for (i = 0; i < fk.ndev; i++)
		if (strcmp(fk.dev[i].addr, addr) == 0)
			d = &fk.dev[i];
	logs("open:%s", addr);
	if (d == NULL)
		return (fail(ENODEV));
	if ((d->fd = memfd_create("fakedev", MFD_CLOEXEC)) == -1)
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
	r->size = r->index == VFIO_PCI_CONFIG_REGION_INDEX ? 4096 : 0;
	r->offset = r->index == VFIO_PCI_CONFIG_REGION_INDEX ? CFG_OFF :
	    (uint64_t)r->index << 40;
	return (0);
}

static int
fake_irq(struct fdev *d, struct vfio_irq_info *q)
{
	switch (q->index) {
	case VFIO_PCI_ERR_IRQ_INDEX:
		q->count = d->pcie ? 1 : 0;
		break;
	case VFIO_PCI_MSIX_IRQ_INDEX:
		q->count = 0;
		break;
	default:
		q->count = 1;
	}
	q->flags = VFIO_IRQ_INFO_EVENTFD;
	return (0);
}

static int
fake_set_irqs(struct fdev *d, struct vfio_irq_set *s)
{
	int32_t	fd;

	logs("irqs:%s:%u", d->addr, s->index);
	if (s->count != 1 || s->start != 0 || s->index >= VFIO_PCI_NUM_IRQS ||
	    s->flags != (VFIO_IRQ_SET_DATA_EVENTFD |
	    VFIO_IRQ_SET_ACTION_TRIGGER))
		return (fail(EINVAL));
	memcpy(&fd, s->data, sizeof(fd));
	d->efd[s->index] = fd;
	return (0);
}

int
ioctl(int fd, unsigned long req, ...)
{
	struct vfio_device_info		*di;
	struct vfio_group_status	*gs;
	struct kvm_create_device	*cd;
	struct kvm_device_attr		*at;
	struct vfio_pci_hot_reset	*hr;
	struct fdev			*d;
	va_list				 ap;
	void				*arg;
	int				 i;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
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
		    *(int32_t *)(uintptr_t)at->addr != fk.group)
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
		if (fd != fk.group)
			return (fail(ENOTTY));
		gs->flags = fk.nonviable ? 0 : VFIO_GROUP_FLAGS_VIABLE;
		return (0);
	case VFIO_GROUP_SET_CONTAINER:
		logs("container");
		return (fd == fk.group && *(int *)arg == fk.container ? 0 :
		    fail(EINVAL));
	case VFIO_SET_IOMMU:
		logs("iommu");
		if ((int)(uintptr_t)arg != VFIO_TYPE1v2_IOMMU)
			return (fail(EINVAL));
		return (fk.eperm ? fail(EPERM) : 0);
	case VFIO_GROUP_GET_DEVICE_FD:
		return (fd == fk.group ? fake_device_fd(arg) : fail(ENOTTY));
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
		return (fake_hot_info(arg));
	case VFIO_DEVICE_PCI_HOT_RESET:
		hr = arg;
		logs("hotreset");
		fk.hot_count = (int)hr->count;
		fk.hot_group = hr->group_fds[0];
		for (i = 0; i < fk.ndev; i++)
			cfg_write(&fk.dev[i], fk.dev[i].ats_after);
		return (0);
	case VFIO_DEVICE_SET_IRQS:
		return (fake_set_irqs(d, arg));
	}
	return (fail(ENOTTY));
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

/*
 * A fresh fake with n functions on 01:00, each reset by VFIO at open,
 * PCIe, ATS off, and the container and group as two descriptors.
 */
static void
fresh(int n)
{
	static const char	*addrs[] = { "0000:01:00.0", "0000:01:00.1",
				    "0000:01:00.2" };
	int			 i, j;

	memset(&fk, 0, sizeof(fk));
	fk.ndev = n;
	for (i = 0; i < n; i++) {
		fk.dev[i].addr = addrs[i];
		fk.dev[i].pcie = 1;
		fk.dev[i].fd = -1;
		for (j = 0; j < VFIO_PCI_NUM_IRQS; j++)
			fk.dev[i].efd[j] = -1;
	}
	fk.kvm_dev = -1;
	if ((fk.container = eventfd(0, EFD_CLOEXEC)) == -1 ||
	    (fk.group = eventfd(0, EFD_CLOEXEC)) == -1)
		err(1, "eventfd");
	vmm_halt = 0;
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
	rv = vfio_start(&vm, fk.container, fk.group);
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

static void
test_addrs(void)
{
	printf("-A: the functions\n");
	CHECK(vfio_addrs("0000:01:00.0") == NULL &&
	    vfio_addrs("0000:01:00.0,0000:01:00.1,0000:01:00.2,0000:01:00.3,"
	    "0000:01:00.4,0000:01:00.5,0000:01:00.6,0000:01:00.7") == NULL &&
	    vfio_addrs("0000:ff:1f.7") == NULL,
	    "one to eight on one slot, 0000:bb:dd.f");
	CHECK(vfio_addrs("0000:01:00.0,0000:01:00.1,0000:01:00.2,0000:01:00.3,"
	    "0000:01:00.4,0000:01:00.5,0000:01:00.6,0000:01:00.7,"
	    "0000:01:00.7") != NULL, "nine: refused");
	CHECK(vfio_addrs("0000:01:00.0,0000:01:01.0") != NULL &&
	    vfio_addrs("0000:01:00.0,0000:02:00.1") != NULL &&
	    vfio_addrs("0000:01:00.0,0001:01:00.1") != NULL,
	    "two slots, buses or domains: refused");
	CHECK(vfio_addrs("0000:01:00.0,0000:01:00.0") != NULL,
	    "a function twice: refused");
	CHECK(vfio_addrs("") != NULL && vfio_addrs("0000:01:00.0,") != NULL &&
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
	    "irqs:0000:01:00.0:%u irqs:0000:01:00.0:%u "
	    "irqs:0000:01:00.1:%u irqs:0000:01:00.1:%u",
	    VFIO_PCI_REQ_IRQ_INDEX, VFIO_PCI_ERR_IRQ_INDEX,
	    VFIO_PCI_REQ_IRQ_INDEX, VFIO_PCI_ERR_IRQ_INDEX);
	CHECK(rv == 0, "two functions set up");
	CHECK(strcmp(fk.log, want) == 0, "group, container, IOMMU, its "
	    "ranges, KVM's device and its file, the functions, the reset "
	    "in -A's order, the map, the error and request eventfds");
	if (strcmp(fk.log, want) != 0)
		printf("    got:  %s\n    want: %s\n", fk.log, want);
	CHECK(fk.nmap == 1 && fk.map.iova == 0 && fk.map.size == RAM &&
	    fk.map.vaddr == (uintptr_t)ram && fk.map.flags ==
	    (VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE),
	    "one map: IOVA 0 to RAM's end, at the VMM's RAM, read and write");
	CHECK(strstr(said, "vfio: 0000:01:00.0 VFIO_DEVICE_RESET ok, ") !=
	    NULL && strstr(said, "vfio: 0000:01:00.1 VFIO_DEVICE_RESET ok, ") !=
	    NULL && strstr(said, "FLR") == NULL && strstr(said, "flr") ==
	    NULL && strstr(said, "bus reset") == NULL &&
	    strstr(said, "function-level") == NULL,
	    "the reset's lines name the call, its answer, never a method");
	CHECK(strstr(said, "pinned in ") != NULL &&
	    strstr(said, "IOVA 0 to 0x3fffff, 4 MiB") != NULL,
	    "the map's line: its range, size and time");
	gone = closed(fk.container) && closed(fk.group);
	CHECK(gone, "the container and the group closed by the setup");
	CHECK(!closed(fk.dev[0].fd) && !closed(fk.dev[1].fd) &&
	    !closed(fk.kvm_dev),
	    "the device descriptors and KVM's device kept");
	vfio_stop();
	CHECK(closed(fk.dev[0].fd) && closed(fk.dev[1].fd) &&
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
	CHECK(rv == code && strstr(said, line) != NULL, what);
	if (rv != code || strstr(said, line) == NULL)
		printf("    exit %d, said: %s", rv, said);
	(void)snprintf(what, sizeof(what), "%s: no map, the container and "
	    "the group closed", name);
	CHECK(fk.nmap == 0 && closed(fk.container) && closed(fk.group), what);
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
	CHECK(strstr(fk.log, "kvmdev") == NULL,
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
	CHECK(strstr(fk.log, "reset:0000:01:00.1") != NULL,
	    "ATS: checked after the reset, before the map");
	fresh(1);
	fk.dev[0].ats_before = 1;
	CHECK(setup() == 0, "the config read after the reset: ATS on before "
	    "it and off after passes");
	vfio_stop();
}

static void
test_reset(void)
{
	printf("the reset before start\n");
	(void)limit(RAM);
	fresh(2);
	fk.dev[1].noreset = 1;
	CHECK(setup() == 0 && strstr(fk.log, "reset:") == NULL &&
	    strstr(fk.log, "hotinfo hotreset map") != NULL &&
	    fk.hot_count == 1 && fk.hot_group == fk.group,
	    "one function VFIO cannot reset: the hot reset with the group, "
	    "before the map");
	CHECK(strstr(said, "vfio: VFIO_DEVICE_PCI_HOT_RESET ok, 2 devices, ")
	    != NULL && strstr(said, "FLR") == NULL &&
	    strstr(said, "bus reset") == NULL,
	    "the hot reset's line: the call, its devices, never a method");
	vfio_stop();
	fresh(2);
	fk.dev[0].reset_fails = 1;
	CHECK(setup() == 0 && strstr(fk.log, "reset:0000:01:00.0 hotinfo "
	    "hotreset map") != NULL, "a VFIO_DEVICE_RESET that fails: the "
	    "hot reset");
	vfio_stop();
	fresh(2);
	fk.dev[1].noreset = 1;
	fk.hot_extra = 1;
	refused("the hot reset reaches a device outside -A",
	    VMM_EXIT_GPU_RESET, "reaches 0000:01:00.7, not one of -A's");
	CHECK(strstr(fk.log, "hotreset") == NULL,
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
	vfio_stop();
	said_end();
	return (rv);
}

static void
test_signals(void)
{
	printf("the error and request signals\n");
	CHECK(fire(VFIO_PCI_ERR_IRQ_INDEX) == VMM_EXIT_GPU_ERROR &&
	    strstr(said, "vfio: 0000:01:00.0: a device error") != NULL,
	    "an error eventfd write: VMM_EXIT_GPU_ERROR, the function named");
	CHECK(fire(VFIO_PCI_REQ_IRQ_INDEX) == VMM_EXIT_GPU_TAKEN &&
	    strstr(said, "vfio: 0000:01:00.0: the host asks for the device "
	    "back") != NULL,
	    "a request eventfd write: VMM_EXIT_GPU_TAKEN, the function named");
	(void)limit(RAM);
	fresh(1);
	fk.dev[0].pcie = 0;
	CHECK(setup() == 0 && fk.dev[0].efd[VFIO_PCI_ERR_IRQ_INDEX] == -1 &&
	    fk.dev[0].efd[VFIO_PCI_REQ_IRQ_INDEX] >= 0,
	    "a function that is not PCIe: a request eventfd, no error one");
	vfio_stop();
}

/* A child under the filter: madvise with advice adv, 1 when answered. */
static int
madvised(int vfio, int adv)
{
	pid_t	pid;
	void	*p;
	int	st;

	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED)
			_exit(2);
		if (vmm_seccomp_install(0, -1, 0, vfio) != 0)
			_exit(3);
		(void)madvise(p, 4096, adv);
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
	CHECK(madvised(1, MADV_DONTNEED), "with -V: MADV_DONTNEED answered");
	CHECK(!madvised(1, MADV_REMOVE), "with -V: MADV_REMOVE kills");
	CHECK(madvised(0, MADV_REMOVE) && madvised(0, MADV_DONTNEED),
	    "without: MADV_REMOVE answered, the balloon's");
}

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
	(void)signal(SIGALRM, fatal_handler);
	(void)alarm(WATCHDOG_S);
	ram = mmap(NULL, RAM, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (ram == MAP_FAILED)
		err(1, "mmap");
	vm.vm_fd = -1;
	vm.ram = ram;
	vm.ram_size = RAM;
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
	test_signals();
	test_filter();

	printf("--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed == tests_run ? 0 : 1);
}
