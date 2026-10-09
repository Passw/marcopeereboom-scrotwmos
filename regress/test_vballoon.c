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
 * virtio-balloon device test: play the driver against vbal_mmio() with
 * no KVM.  The interrupt line is interposed (ioctl), guest RAM is a real
 * memfd mapping between guard pages, and the reporting queue is
 * driven through the register block.  The point the device exists for is
 * checked directly: a reported range is discarded, so memory the driver
 * hands back reads as zero afterwards -- MADV_REMOVE on the memfd guest
 * RAM is exactly that.  A range outside guest RAM is refused by the
 * ring walk and wedges the guest; a notify on the idle inflate/deflate
 * queues does nothing.
 */

#define _GNU_SOURCE

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <linux/kvm.h>

#include <err.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(16ULL << 20)
#define QNUM		VBAL_QUEUE_MAX
#define WATCHDOG_S	60
#define NOT_SERVED	0xffffffffU

/* Guest layout: the reporting ring in three pages, the reported region above. */
#define Q_DESC		0x10000ULL
#define Q_AVAIL		0x11000ULL
#define Q_USED		0x12000ULL
#define REPORT_BUF	0x40000ULL	/* page-aligned, what we hand back */
#define REPORT_BUF2	0x50000ULL

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			 VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)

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

static struct vm	vm;
static uint16_t		avail_idx;
static uint16_t		next_used;
static int		halts;
static int		stopping;

int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	__atomic_store_n(&vmm_halt, why, __ATOMIC_RELEASE);
	halts++;
}

int
vm_stopping(void)
{
	return (stopping);
}

static int	line;		/* the interrupt line, as the device set it */
static int	line_sets;

int
ioctl(int fd, unsigned long req, ...)
{
	struct kvm_irq_level	*il;
	va_list			 ap;

	if (fd != -1 || req != KVM_IRQ_LINE)
		errx(1, "unexpected ioctl 0x%lx on fd %d", req, fd);
	va_start(ap, req);
	il = va_arg(ap, struct kvm_irq_level *);
	va_end(ap);
	if (il->irq != VBAL_IRQ)
		errx(1, "unexpected irq %u", il->irq);
	line = (int)il->level;
	line_sets++;
	return (0);
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* --- register block --- */

static uint32_t
reg_read_len(uint64_t off, uint32_t len)
{
	uint8_t		data[8];
	uint32_t	v;

	memset(data, 0x5a, sizeof(data));
	if (vbal_mmio(&vm, VBAL_MMIO_BASE + off, len, data, 0) != 1)
		errx(1, "read 0x%llx not ours", (unsigned long long)off);
	v = 0;
	memcpy(&v, data, len);
	return (v);
}

static uint32_t
reg_read(uint64_t off)
{
	return (reg_read_len(off, 4));
}

static void
reg_write_len(uint64_t off, uint32_t v, uint32_t len)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (vbal_mmio(&vm, VBAL_MMIO_BASE + off, len, data, 1) != 1)
		errx(1, "write 0x%llx not ours", (unsigned long long)off);
}

static void
reg_write(uint64_t off, uint32_t v)
{
	reg_write_len(off, v, 4);
}

/* --- guest memory --- */

static uint8_t *
gpa(uint64_t addr)
{
	return (vm.ram + addr);
}

static void
st16(uint64_t addr, uint16_t v)
{
	__atomic_store_n((uint16_t *)gpa(addr), v, __ATOMIC_RELEASE);
}

static uint16_t
ld16(uint64_t addr)
{
	return (__atomic_load_n((uint16_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

static void
desc_set(uint16_t i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(gpa(Q_DESC + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static void
avail_push(uint16_t head)
{
	st16(Q_AVAIL + VRING_AVAIL_RING(avail_idx % QNUM), head);
	avail_idx++;
	st16(Q_AVAIL + VRING_AVAIL_IDX, avail_idx);
}

static uint16_t
used_idx(void)
{
	return (ld16(Q_USED + VRING_USED_IDX));
}

/* --- driver setup --- */

static uint32_t
dev_feat(uint32_t sel)
{
	reg_write(R_DEV_FEAT_SEL, sel);
	return (reg_read(R_DEV_FEAT));
}

static uint32_t
negotiate(uint32_t feat_lo, uint32_t feat_hi)
{
	reg_write(R_STATUS, 0);
	memset(gpa(Q_DESC), 0, 0x1000);
	memset(gpa(Q_AVAIL), 0, 0x1000);
	memset(gpa(Q_USED), 0, 0x1000);
	avail_idx = 0;
	next_used = 0;
	vmm_halt = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, feat_hi);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, feat_lo);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	return (reg_read(R_STATUS));
}

/* Set the reporting queue (index 2) up at the sane layout, driver live. */
static void
driver_up(void)
{
	(void)negotiate(dev_feat(0), dev_feat(1));
	reg_write(R_QUEUE_SEL, 2);	/* the reporting queue */
	reg_write(R_QUEUE_NUM, QNUM);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)Q_DESC);
	reg_write(R_QUEUE_DESC_HI, (uint32_t)(Q_DESC >> 32));
	reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL);
	reg_write(R_QUEUE_DRV_HI, (uint32_t)(Q_AVAIL >> 32));
	reg_write(R_QUEUE_DEV_LO, (uint32_t)Q_USED);
	reg_write(R_QUEUE_DEV_HI, (uint32_t)(Q_USED >> 32));
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_STATUS, STATUS_LIVE);
}

/* Post the chain at descriptor 0 on the given queue and kick. */
static int
report(uint32_t notify_q)
{
	uint16_t	want = (uint16_t)(next_used + 1);

	avail_push(0);
	line = 0;
	reg_write(R_QUEUE_NOTIFY, notify_q);
	if (used_idx() != want)
		return (0);
	next_used = want;
	return (1);
}

/* Is [addr, addr+len) all bytes b? */
static int
all_bytes(uint64_t addr, uint32_t len, uint8_t b)
{
	uint32_t	i;

	for (i = 0; i < len; i++)
		if (gpa(addr)[i] != b)
			return (0);
	return (1);
}


/* Two vcpus at once: a one-page report, the chain at descriptor 0. */
static void
two_vcpus_post(void)
{
	avail_push(0);
}

static void
two_vcpus_notify(void)
{
	reg_write(R_QUEUE_NOTIFY, 2);		/* the reporting queue */
}

static uint16_t
two_vcpus_used(void)
{
	return (used_idx());
}

#include "two_vcpus.h"

static void
test_two_vcpus(void)
{
	desc_set(0, REPORT_BUF, (uint32_t)sysconf(_SC_PAGESIZE), DESC_F_WRITE,
	    0);
	CHECK(two_vcpus(),
	    "two vcpus at the device at once, every chain served");
	next_used = used_idx();
}

int
main(void)
{
	long	pg = sysconf(_SC_PAGESIZE);
	uint8_t	*map;
	int	fd;

	(void)signal(SIGSEGV, fatal_handler);
	(void)signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);

	/*
	 * Guest RAM as the VMM has it, a shared memfd mapping (kvm.c
	 * vm_ram), between guard pages: the balloon's MADV_REMOVE frees a
	 * memfd's pages, and refuses an anonymous private mapping.
	 */
	map = mmap(NULL, RAM_SIZE + 2 * (size_t)pg, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		err(1, "mmap ram");
	if ((fd = memfd_create("test-ram", MFD_CLOEXEC)) == -1 ||
	    ftruncate(fd, RAM_SIZE) != 0)
		err(1, "memfd ram");
	if (mmap(map + pg, RAM_SIZE, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
		err(1, "mmap ram");
	vm.ram = map + pg;
	vm.ram_size = RAM_SIZE;
	vm.vm_fd = -1;		/* the interposed ioctl expects this */

	printf("=== virtio-balloon device tests ===\n");

	if (vbal_start(&vm) != 0)
		errx(1, "vbal_start");

	/* Identity: the registers the driver reads to know what we are. */
	CHECK(reg_read(R_MAGIC) == VMMIO_MAGIC, "magic is 'virt'");
	CHECK(reg_read(R_VERSION) == VMMIO_VERSION, "version is 2");
	CHECK(reg_read(R_DEVICE_ID) == VMMIO_ID_BALLOON,
	    "device id is the balloon's (5)");

	/* Features: page reporting in the low word, VERSION_1 in the high. */
	CHECK(dev_feat(0) == VBAL_F_PAGE_REPORTING,
	    "offers page reporting, and only that, in the low word");
	CHECK(dev_feat(1) == VF_VERSION_1, "offers VERSION_1 in the high word");

	/* FEATURES_OK only when the driver takes exactly what we offered. */
	CHECK((negotiate(VBAL_F_PAGE_REPORTING, VF_VERSION_1) &
	    VIRTIO_S_FEATURES_OK) != 0,
	    "FEATURES_OK when the driver accepts page reporting and VERSION_1");
	CHECK((negotiate(0, VF_VERSION_1) & VIRTIO_S_FEATURES_OK) == 0,
	    "no FEATURES_OK when the driver drops page reporting");
	CHECK((negotiate(VBAL_F_PAGE_REPORTING, 0) & VIRTIO_S_FEATURES_OK) == 0,
	    "no FEATURES_OK when the driver drops VERSION_1");

	/* The whole point: a reported range is discarded -- reads as zero. */
	driver_up();
	memset(gpa(REPORT_BUF), 0xa5, 2 * (uint32_t)pg);
	desc_set(0, REPORT_BUF, 2 * (uint32_t)pg, DESC_F_WRITE, 0);
	CHECK(report(2) == 1 && !WEDGED && halts == 0,
	    "a report on the reporting queue is consumed and answered");
	CHECK(all_bytes(REPORT_BUF, 2 * (uint32_t)pg, 0x00),
	    "the reported range is discarded: it reads back as zero");
	test_two_vcpus();
	CHECK(line == 1, "the used-buffer interrupt is raised");

	/* A two-descriptor chain: both ranges discarded. */
	memset(gpa(REPORT_BUF), 0xa5, (uint32_t)pg);
	memset(gpa(REPORT_BUF2), 0xa5, (uint32_t)pg);
	desc_set(0, REPORT_BUF, (uint32_t)pg, DESC_F_WRITE | DESC_F_NEXT, 1);
	desc_set(1, REPORT_BUF2, (uint32_t)pg, DESC_F_WRITE, 0);
	CHECK(report(2) == 1 && !WEDGED,
	    "a chained report of two ranges is consumed");
	CHECK(all_bytes(REPORT_BUF, (uint32_t)pg, 0x00) &&
	    all_bytes(REPORT_BUF2, (uint32_t)pg, 0x00),
	    "both ranges in the chain are discarded");

	/* A range outside guest RAM is refused by the ring walk: wedged. */
	driver_up();
	desc_set(0, RAM_SIZE, (uint32_t)pg, DESC_F_WRITE, 0);
	avail_push(0);
	reg_write(R_QUEUE_NOTIFY, 2);
	CHECK(WEDGED, "a reported range past the end of RAM wedges the guest");

	/* A range that straddles the end of RAM is refused too. */
	driver_up();
	desc_set(0, RAM_SIZE - (uint32_t)pg, 2 * (uint32_t)pg, DESC_F_WRITE, 0);
	avail_push(0);
	reg_write(R_QUEUE_NOTIFY, 2);
	CHECK(WEDGED, "a reported range straddling the end of RAM wedges too");

	/* Notify on the idle inflate/deflate queues does nothing. */
	driver_up();
	memset(gpa(REPORT_BUF), 0xa5, (uint32_t)pg);
	desc_set(0, REPORT_BUF, (uint32_t)pg, DESC_F_WRITE, 0);
	avail_push(0);
	reg_write(R_QUEUE_NOTIFY, 0);
	CHECK(used_idx() == 0 && all_bytes(REPORT_BUF, (uint32_t)pg, 0xa5) &&
	    !WEDGED, "a notify on the inflate queue does nothing");
	reg_write(R_QUEUE_NOTIFY, 1);
	CHECK(used_idx() == 0 && all_bytes(REPORT_BUF, (uint32_t)pg, 0xa5),
	    "a notify on the deflate queue does nothing");

	/* Out of our window is not ours; an odd width is handled but inert. */
	{
		uint8_t	d[4];

		memset(d, 0, sizeof(d));
		CHECK(vbal_mmio(&vm, VBAL_MMIO_BASE - 1, 4, d, 0) == 0,
		    "an access below the window is not ours");
		CHECK(vbal_mmio(&vm, VBAL_MMIO_BASE + VBAL_MMIO_SIZE, 4, d, 0)
		    == 0, "an access past the window is not ours");
		CHECK(reg_read_len(R_MAGIC, 2) == 0,
		    "a two-byte read reads as zero (32-bit registers only)");
	}

	vbal_stop();
	printf("--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed == tests_run ? 0 : 1);
}
