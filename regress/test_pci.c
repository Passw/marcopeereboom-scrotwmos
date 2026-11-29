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
 * test_pci — the PCI bus's config space and BARs, on fake functions, with
 * no KVM.  The test plays the guest through pci_mmio, as an MMIO exit
 * would: the ECAM's decode of device, function and register; every
 * header offset read 1, 2 and 4 bytes wide against a model built here;
 * 3 and 8 bytes and misaligned accesses all ones, their writes dropped,
 * counted, one line said; an empty slot; function 1 hidden while
 * function 0 says it is alone; read-only ids; the command register's
 * writable bits; Interrupt Pin 0, Line kept; the ROM BAR 0; sizing of a
 * 4 KiB and a 1 MiB 32-bit BAR and of an 8 GiB 64-bit BAR through both
 * registers.  Decode: a BAR the VMM placed reaches its function once
 * decode is on; a moved BAR at its new place and not its old; a BAR
 * outside its window, across its end, between the windows, in a 64-bit
 * window the VM does not have: not decoded, counted, one line a
 * function a kind; decode off: not decoded and not counted, as the
 * guest's sizing does it; two BARs over each other, in either order of
 * writes: neither decoded, and the other decoded again once one moves
 * away or stops decoding; a BAR access of 3 or 5 bytes, or across its
 * end; the table full at 96.  And pci_add's bounds, a BAR with no
 * handler among them.  INTx: a pin of its own for each of a slot's
 * functions, INTA to INTD, a fifth refused; a GSI each from 16, a
 * ninth line refused; the _PRT naming each.
 *
 * MSI-X, on a fake KVM that records each ioctl and real eventfds: the
 * capability and its control word's writable bits; the table's fields
 * at 4 and 8 bytes, and its accesses of another width, misaligned, past
 * its end or across two entries, all ones and dropped; the PBA's writes
 * dropped; a fire with the vector or the function masked sets its PBA
 * bit and writes no eventfd, and the unmask fires it once; a fire with
 * Bus Master Enable clear or MSI-X off does nothing, counted; Linux's
 * sequence sends no table until the first unmask, then one of 41
 * entries, KVM's 40 first, and one commit a vector; a write to an
 * entry's address or data, a mask, a Function Mask set, MSI-X disabled
 * and an unmask of an unchanged entry send nothing; the allowlist, each
 * entry off it not routed and its old route taken out; the vectors a VM
 * bounded; the budget's line, and no debt on the bus's own function,
 * whose count starts again each second; a table KVM refuses halts the
 * VM as the VMM's failure; KVM without irqfds refused; the filter's route
 * rule only with MSI-X.  A function's own capabilities linked before
 * MSI-X's, read-only, the mirror following MSI-X's where it moved, and
 * the lists pci_add refuses; Bus Master Enable's hook told each change
 * once, under the device's lock.  Under check-tsan, four threads fire
 * vectors and check Bus Master Enable as a device's DMA does, two under
 * the device's lock and two under the vector lock alone, while a fifth
 * writes the table, masks and unmasks, and toggles Bus Master Enable,
 * whose hook reads the mirror, and MSI-X Enable through config space.
 */

#define _GNU_SOURCE	/* memfd_create */

#include "vmm/pci.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <linux/pci_regs.h>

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
#define ONES		0xffffffffU


static struct vm	vm;

/* --- the fake KVM: what the bus asks of it, recorded --- */

#define ROUTES_MAX	(40 + PCI_GSI_MAX)

static struct {
	int				caps;	/* KVM_CHECK_EXTENSION's */
	int				refuse;	/* KVM_SET_GSI_ROUTING fails */
	int				nirqfd;
	struct kvm_irqfd		irqfd[PCI_GSI_MAX];
	int				commits;
	uint32_t			nr;	/* the last table's entries */
	struct kvm_irq_routing_entry	e[ROUTES_MAX];
	int				other;	/* any other KVM request */
	int				halted;
} kvm = { .caps = 1 };

int
ioctl(int fd, unsigned long req, ...)
{
	struct kvm_irq_routing	*r;
	va_list			 ap;
	void			*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (_IOC_TYPE(req) != KVMIO)
		return ((int)syscall(SYS_ioctl, fd, req, arg));
	switch (req) {
	case KVM_CHECK_EXTENSION:
		return (kvm.caps);
	case KVM_IRQFD:
		if (kvm.nirqfd < PCI_GSI_MAX)
			memcpy(&kvm.irqfd[kvm.nirqfd++], arg,
			    sizeof(kvm.irqfd[0]));
		return (0);
	case KVM_SET_GSI_ROUTING:
		r = arg;
		kvm.commits++;
		kvm.nr = r->nr;
		if (r->nr <= ROUTES_MAX)
			memcpy(kvm.e, r->entries, r->nr * sizeof(kvm.e[0]));
		if (kvm.refuse) {
			errno = EINVAL;
			return (-1);
		}
		return (0);
	}
	kvm.other++;
	errno = ENOTTY;
	return (-1);
}

/* kvm.c's: a commit KVM refused ends the VM. */
void
vm_halt(struct vm *v, int why)
{
	(void)v;
	kvm.halted = why;
}

/* The last BAR access a fake function served. */
static struct {
	int		n;
	void		*arg;
	int		bar;
	uint64_t	off;
	uint32_t	len;
	int		is_write;
} last;

static void
fake_io(struct vm *v, void *arg, int bar, uint64_t off, uint32_t len,
    uint8_t *data, int is_write)
{
	(void)v;
	last.n++;
	last.arg = arg;
	last.bar = bar;
	last.off = off;
	last.len = len;
	last.is_write = is_write;
	if (!is_write)
		memset(data, 0xa5, len);
}

/* The fakes' arguments: which function a BAR access reached. */
static int	tag[PCI_FN_MAX + 1];

/* --- what the bus says, caught off stderr --- */

static int	said_fd = -1, saved_fd = -1;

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

/* The lines said since said_begin; the text into buf. */
static int
said_end(char *buf, size_t n)
{
	ssize_t	r;
	int	lines = 0;
	char	*p;

	(void)fflush(stderr);
	if (dup2(saved_fd, STDERR_FILENO) == -1)
		err(1, "dup2");
	(void)close(saved_fd);
	r = pread(said_fd, buf, n - 1, 0);
	(void)close(said_fd);
	buf[r < 0 ? 0 : r] = '\0';
	for (p = buf; (p = strchr(p, '\n')) != NULL; p++)
		lines++;
	return (lines);
}

/* --- the guest's side --- */

static uint64_t
ecam(int dev, int fn, uint32_t reg)
{
	return (PCI_ECAM_BASE | (uint64_t)dev << 15 | (uint64_t)fn << 12 |
	    reg);
}

static uint32_t
cfg_rd(int dev, int fn, uint32_t reg, uint32_t len)
{
	uint8_t		data[8];
	uint32_t	v = 0;

	memset(data, 0x5a, sizeof(data));
	if (pci_mmio(&vm, ecam(dev, fn, reg), len, data, 0) != 1)
		errx(1, "config read 0x%x not the bus's", reg);
	memcpy(&v, data, len > 4 ? 4 : len);
	return (v);
}

static void
cfg_wr(int dev, int fn, uint32_t reg, uint32_t len, uint64_t v)
{
	uint8_t	data[8];

	memcpy(data, &v, sizeof(data));
	if (pci_mmio(&vm, ecam(dev, fn, reg), len, data, 1) != 1)
		errx(1, "config write 0x%x not the bus's", reg);
}

/* A BAR access: 1 when the bus took it; the fake's answer in *v. */
static int
bar_rd(uint64_t addr, uint32_t len, uint64_t *v)
{
	uint8_t	data[8];
	int	r;

	memset(data, 0, sizeof(data));
	r = pci_mmio(&vm, addr, len, data, 0);
	*v = 0;
	memcpy(v, data, len);
	return (r);
}

/* The bus took the access at addr and the fake at arg, BAR bar, served it. */
static int
reaches(uint64_t addr, void *arg, int bar, uint64_t off)
{
	uint64_t	v;
	int		n = last.n;

	return (bar_rd(addr, 4, &v) == 1 && last.n == n + 1 &&
	    last.arg == arg && last.bar == bar && last.off == off &&
	    last.len == 4 && v == 0xa5a5a5a5U);
}

static void
setbar(int dev, int fn, int bar, uint64_t a)
{
	cfg_wr(dev, fn, PCI_BASE_ADDRESS_0 + 4 * bar, 4, (uint32_t)a);
}

static void
setbar64(int dev, int fn, int bar, uint64_t a)
{
	cfg_wr(dev, fn, PCI_BASE_ADDRESS_0 + 4 * bar, 4, (uint32_t)a);
	cfg_wr(dev, fn, PCI_BASE_ADDRESS_0 + 4 * (bar + 1), 4, a >> 32);
}

static void
decode_on(int dev, int fn, int on)
{
	cfg_wr(dev, fn, PCI_COMMAND, 2, on ? PCI_COMMAND_MEMORY : 0);
}

/* --- the fakes --- */

/*
 * A: 00:03.0, with more functions; a 4 KiB, a 1 MiB, an 8 GiB 64-bit
 * prefetchable and a 32 MiB BAR.  B: 00:03.1.  C: 00:04.0, alone.  D:
 * 00:04.1, which C hides.
 */
static struct pci_func
fake(int dev, int fn, uint16_t device, int multi, int *arg)
{
	struct pci_func	f;

	memset(&f, 0, sizeof(f));
	f.dev = (uint8_t)dev;
	f.fn = (uint8_t)fn;
	f.vendor = 0x1af4;
	f.device = device;
	f.subvendor = 0x1af4;
	f.subdevice = 0x0001;
	f.revision = 2;
	f.class = 0xff0000;
	f.multi = multi;
	f.bar[0].size = 0x1000;
	f.io = fake_io;
	f.arg = arg;
	return (f);
}

static struct pci_func
fake_a(void)
{
	struct pci_func	f;

	f = fake(3, 0, 0x10f0, 1, &tag[0]);
	f.bar[1].size = 1ULL << 20;
	f.bar[2].size = 8ULL << 30;
	f.bar[2].is64 = 1;
	f.bar[2].prefetch = 1;
	f.bar[4].size = 32ULL << 20;
	return (f);
}

/*
 * Where pci_add puts A's BARs, largest first, each aligned to its size
 * from its window's base: the prefetchable 64-bit one above 64 GiB, the
 * rest below 4 GiB.
 */
#define A_BAR2		PCI_MEM64_BASE
#define A_BAR4		(PCI_MEM32_BASE + (16ULL << 20))
#define A_BAR1		(A_BAR4 + (32ULL << 20))
#define A_BAR0		(A_BAR1 + (1ULL << 20))
#define B_BAR0		(A_BAR0 + 0x1000)
#define C_BAR0		(B_BAR0 + 0x1000)

static void
put(uint8_t *h, uint32_t off, uint32_t v, uint32_t len)
{
	memcpy(h + off, &v, len);
}

/* A's header as the spec and the design say it reads. */
static void
model_a(uint8_t *h)
{
	memset(h, 0, PCI_STD_HEADER_SIZEOF);
	put(h, PCI_VENDOR_ID, 0x1af4, 2);
	put(h, PCI_DEVICE_ID, 0x10f0, 2);
	put(h, PCI_CLASS_REVISION, 0xff000002, 4);
	h[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_MFD;
	put(h, PCI_BASE_ADDRESS_0, (uint32_t)A_BAR0, 4);
	put(h, PCI_BASE_ADDRESS_1, (uint32_t)A_BAR1, 4);
	put(h, PCI_BASE_ADDRESS_2, (uint32_t)A_BAR2 |
	    PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH, 4);
	put(h, PCI_BASE_ADDRESS_3, (uint32_t)(A_BAR2 >> 32), 4);
	put(h, PCI_BASE_ADDRESS_4, (uint32_t)A_BAR4, 4);
	put(h, PCI_SUBSYSTEM_VENDOR_ID, 0x1af4, 2);
	put(h, PCI_SUBSYSTEM_ID, 0x0001, 2);
}

static int
add4(void)
{
	struct pci_func	f;

	f = fake_a();
	if (pci_add(&vm, &f) == NULL)
		return (0);
	f = fake(3, 1, 0x10f1, 0, &tag[1]);
	if (pci_add(&vm, &f) == NULL)
		return (0);
	f = fake(4, 0, 0x10f2, 0, &tag[2]);
	if (pci_add(&vm, &f) == NULL)
		return (0);
	f = fake(4, 1, 0x10f3, 0, &tag[3]);
	return (pci_add(&vm, &f) != NULL);
}

static void
test_add(void)
{
	struct pci_func	f;
	char		buf[4096];
	int		ok = 1;

	printf("pci_add's bounds\n");
	said_begin();
	f = fake(0, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == NULL;		/* 00:00.0 */
	f = fake(32, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == NULL;
	f = fake(3, 0, 0x10f0, 0, &tag[0]);
	f.bar[0].size = 0x1800;
	ok = ok && pci_add(&vm, &f) == NULL;		/* not a power of 2 */
	f.bar[0].size = 0x800;
	ok = ok && pci_add(&vm, &f) == NULL;		/* under a page */
	f.bar[0].size = 4ULL << 30;
	ok = ok && pci_add(&vm, &f) == NULL;		/* 4 GiB, 32-bit */
	f.bar[0].size = 512ULL << 30;
	f.bar[0].is64 = 1;
	ok = ok && pci_add(&vm, &f) == NULL;		/* past 256 GiB */
	f.bar[0].size = 0x1000;
	f.bar[1].size = 0x1000;
	ok = ok && pci_add(&vm, &f) == NULL;		/* high half taken */
	f.bar[0].size = 0;
	f.bar[1].size = 0;
	f.bar[5].size = 0x1000;
	f.bar[5].is64 = 1;
	ok = ok && pci_add(&vm, &f) == NULL;		/* no high half */
	f.bar[5].is64 = 0;
	f.bar[0].size = 256ULL << 20;
	f.bar[0].is64 = 0;
	ok = ok && pci_add(&vm, &f) == NULL;		/* no room, 32-bit */
	f = fake(4, 0, 0x10f2, 0, &tag[2]);
	ok = ok && pci_add(&vm, &f) != NULL;
	f = fake(3, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == NULL;		/* out of slot order */
	f = fake(4, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == NULL;		/* taken */
	f = fake(5, 0, 0x10f0, 0, &tag[0]);
	f.io = NULL;
	ok = ok && pci_add(&vm, &f) == NULL;		/* a BAR, no handler */
	pci_stop();
	tally_check(ok && said_end(buf, sizeof(buf)) == 12,
	    "add: 00:00.0, a bad BAR, no handler, no room, slot order: said");

	/*
	 * A prefetchable 64-bit BAR goes in the 64-bit window; one that is
	 * not prefetchable only below 4 GiB, where 256 MiB has no room.
	 */
	f = fake(1, 0, 0x10f0, 0, &tag[0]);
	f.bar[0].size = 256ULL << 20;
	f.bar[0].is64 = 1;
	f.bar[0].prefetch = 1;
	tally_check(pci_add(&vm, &f) != NULL &&
	    cfg_rd(1, 0, PCI_BASE_ADDRESS_1, 4) == PCI_MEM64_BASE >> 32 &&
	    cfg_rd(1, 0, PCI_BASE_ADDRESS_0, 4) == 0xc,
	    "add: a prefetchable 64-bit BAR goes above 64 GiB");
	pci_stop();
	f.bar[0].prefetch = 0;
	said_begin();
	tally_check(pci_add(&vm, &f) == NULL && said_end(buf,
	    sizeof(buf)) == 1 &&
	    strstr(buf, "no room for BAR 0 of 0x10000000 bytes in the "
	    "32-bit window") != NULL,
	    "add: one not prefetchable with no room below 4 GiB: refused, "
	    "the window named");
	pci_stop();
	f.bar[0].size = 16ULL << 20;
	tally_check(pci_add(&vm, &f) != NULL &&
	    cfg_rd(1, 0, PCI_BASE_ADDRESS_0, 4) == (PCI_MEM32_BASE | 0x4) &&
	    cfg_rd(1, 0, PCI_BASE_ADDRESS_1, 4) == 0,
	    "add: a 64-bit BAR not prefetchable goes below 4 GiB");
	pci_stop();
	f.bar[0].prefetch = 1;
	f.bar[0].size = 256ULL << 20;
	vm.mem64_end = 0;
	said_begin();
	tally_check(pci_add(&vm, &f) == NULL && said_end(buf, sizeof(buf)) == 1,
	    "add: and with no 64-bit window, no room, refused");
	vm.mem64_end = PCI_MEM64_END;
	pci_stop();
}

static void
test_config(void)
{
	static const uint32_t	bad[][2] = {
		{ 0, 3 }, { 0, 8 }, { 1, 2 }, { 2, 4 }, { 3, 2 }, { 5, 4 },
		{ 0xfff, 2 }, { 0xffe, 4 }, { PCI_COMMAND, 3 },
		{ PCI_COMMAND + 1, 2 }, { PCI_LATENCY_TIMER, 4 },
		{ PCI_INTERRUPT_LINE, 8 } };
	uint8_t		h[PCI_STD_HEADER_SIZEOF];
	uint32_t	reg, len, v;
	char		buf[4096];
	size_t		k;
	int		ok;

	printf("config space\n");
	tally_check(add4(), "config: four fakes added");
	model_a(h);

	tally_check(cfg_rd(3, 0, PCI_VENDOR_ID, 4) == 0x10f01af4 &&
	    cfg_rd(3, 1, PCI_VENDOR_ID, 4) == 0x10f11af4 &&
	    cfg_rd(4, 0, PCI_VENDOR_ID, 4) == 0x10f21af4 &&
	    cfg_rd(3, 0, PCI_DEVICE_ID, 2) == 0x10f0 &&
	    cfg_rd(3, 0, PCI_CLASS_DEVICE + 1, 1) == 0xff,
	    "ECAM: device, function and register decoded");
	{
		uint8_t	data[4];

		tally_check(pci_mmio(&vm, PCI_ECAM_BASE + PCI_ECAM_SIZE, 4,
		    data,
		    0) == 0 && pci_mmio(&vm, PCI_ECAM_BASE - 4, 4, data,
		    0) == 0, "ECAM: bus 1 and below it are not the bus's");
	}

	ok = 1;
	for (len = 1; len <= 4; len *= 2)
		for (reg = 0; reg < PCI_STD_HEADER_SIZEOF; reg += len) {
			v = 0;
			memcpy(&v, h + reg, len);
			if (cfg_rd(3, 0, reg, len) != v) {
				printf("    0x%02x/%u: 0x%x, not 0x%x\n", reg,
				    len, cfg_rd(3, 0, reg, len), v);
				ok = 0;
			}
		}
	tally_check(ok,
	    "header: every offset at 1, 2 and 4 bytes as the model");
	tally_check(cfg_rd(3, 0, PCI_STD_HEADER_SIZEOF, 4) == 0 &&
	    cfg_rd(3, 0, 0x100, 4) == 0 && cfg_rd(3, 0, 0xffc, 4) == 0,
	    "config: past the header, and the extended space, read 0");

	said_begin();
	ok = 1;
	for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
		uint8_t	data[8];

		memset(data, 0xff, sizeof(data));
		ok = ok && pci_mmio(&vm, ecam(3, 0, bad[k][0]), bad[k][1],
		    data, 1) == 1;
		memset(data, 0, sizeof(data));
		ok = ok && pci_mmio(&vm, ecam(3, 0, bad[k][0]), bad[k][1],
		    data, 0) == 1;
		for (len = 0; len < bad[k][1]; len++)
			ok = ok && data[len] == 0xff;
	}
	tally_check(ok && said_end(buf, sizeof(buf)) == 1,
	    "config: 3 and 8 bytes and misaligned read all ones, one line");
	tally_check(cfg_rd(3, 0, PCI_VENDOR_ID, 4) == 0x10f01af4 &&
	    cfg_rd(3, 0, PCI_COMMAND, 2) == 0 &&
	    cfg_rd(3, 0, PCI_LATENCY_TIMER, 1) == 0 &&
	    cfg_rd(3, 0, PCI_INTERRUPT_LINE, 1) == 0,
	    "config: and their writes dropped");

	cfg_wr(5, 0, PCI_COMMAND, 2, 0xffff);
	tally_check(cfg_rd(5, 0, PCI_VENDOR_ID, 4) == ONES &&
	    cfg_rd(5, 0, PCI_COMMAND, 2) == 0xffff &&
	    cfg_rd(31, 7, 0xffc, 4) == ONES,
	    "config: an empty slot reads all ones, its writes vanish");
	tally_check(cfg_rd(4, 1, PCI_VENDOR_ID, 4) == ONES &&
	    cfg_rd(4, 0, PCI_HEADER_TYPE, 1) == 0 &&
	    cfg_rd(3, 0, PCI_HEADER_TYPE, 1) == PCI_HEADER_TYPE_MFD,
	    "config: function 1 hidden while function 0 is alone");
	cfg_wr(3, 0, PCI_HEADER_TYPE, 1, 0);
	cfg_wr(4, 0, PCI_HEADER_TYPE, 1, PCI_HEADER_TYPE_MFD);
	tally_check(cfg_rd(3, 1, PCI_VENDOR_ID, 2) == 0x1af4 &&
	    cfg_rd(4, 1, PCI_VENDOR_ID, 4) == ONES,
	    "config: the multifunction bit is not the guest's");

	cfg_wr(3, 0, PCI_VENDOR_ID, 4, ONES);
	cfg_wr(3, 0, PCI_CLASS_REVISION, 4, ONES);
	cfg_wr(3, 0, PCI_SUBSYSTEM_VENDOR_ID, 4, ONES);
	cfg_wr(3, 0, PCI_STATUS, 2, 0xffff);
	tally_check(cfg_rd(3, 0, PCI_VENDOR_ID, 4) == 0x10f01af4 &&
	    cfg_rd(3, 0, PCI_CLASS_REVISION, 4) == 0xff000002 &&
	    cfg_rd(3, 0, PCI_SUBSYSTEM_VENDOR_ID, 4) == 0x00011af4 &&
	    cfg_rd(3, 0, PCI_STATUS, 2) == 0,
	    "config: ids, class, revision, subsystem and status read-only");

	cfg_wr(3, 0, PCI_COMMAND, 2, 0xffff);
	tally_check(cfg_rd(3, 0, PCI_COMMAND, 2) == (PCI_COMMAND_MEMORY |
	    PCI_COMMAND_MASTER | PCI_COMMAND_INTX_DISABLE),
	    "config: command: memory, bus master and INTx disable alone");
	cfg_wr(3, 0, PCI_COMMAND, 2, 0);
	tally_check(cfg_rd(3, 0, PCI_COMMAND, 2) == 0,
	    "config: and cleared again");

	cfg_wr(3, 0, PCI_INTERRUPT_LINE, 2, 0xffff);
	tally_check(cfg_rd(3, 0, PCI_INTERRUPT_LINE, 2) == 0x00ff,
	    "config: Interrupt Line kept, Interrupt Pin 0");
	cfg_wr(3, 0, PCI_CACHE_LINE_SIZE, 2, 0x4010);
	tally_check(cfg_rd(3, 0, PCI_CACHE_LINE_SIZE, 2) == 0x4010,
	    "config: cache line size and latency timer kept");
	cfg_wr(3, 0, PCI_ROM_ADDRESS, 4, ONES);
	cfg_wr(3, 0, PCI_CAPABILITY_LIST, 1, 0xff);
	tally_check(cfg_rd(3, 0, PCI_ROM_ADDRESS, 4) == 0 &&
	    cfg_rd(3, 0, PCI_CAPABILITY_LIST, 1) == 0,
	    "config: the ROM BAR and the capability pointer read 0");

	cfg_wr(3, 0, PCI_BASE_ADDRESS_0, 4, ONES);
	cfg_wr(3, 0, PCI_BASE_ADDRESS_1, 4, ONES);
	tally_check(cfg_rd(3, 0, PCI_BASE_ADDRESS_0, 4) == 0xfffff000 &&
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_1, 4) == 0xfff00000,
	    "sizing: a 4 KiB and a 1 MiB 32-bit BAR");
	cfg_wr(3, 0, PCI_BASE_ADDRESS_2, 4, ONES);
	cfg_wr(3, 0, PCI_BASE_ADDRESS_3, 4, ONES);
	tally_check(cfg_rd(3, 0, PCI_BASE_ADDRESS_2, 4) ==
	    (PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH) &&
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_3, 4) == 0xfffffffe,
	    "sizing: an 8 GiB 64-bit BAR through both registers");
	cfg_wr(3, 0, PCI_BASE_ADDRESS_2, 2, 0x5678);
	cfg_wr(3, 0, PCI_BASE_ADDRESS_2 + 2, 1, 0x34);
	tally_check(cfg_rd(3, 0, PCI_BASE_ADDRESS_2, 4) ==
	    (PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH),
	    "sizing: its low register's address bits stay 0, any width");
	setbar(3, 0, 0, A_BAR0);
	setbar(3, 0, 1, A_BAR1);
	setbar64(3, 0, 2, A_BAR2);
	model_a(h);
	tally_check(memcmp(h + PCI_BASE_ADDRESS_0, (uint32_t[]){
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_0, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_1, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_2, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_3, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_4, 4) }, 20) == 0,
	    "sizing: the placement written back reads as placed");

	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 24 config accesses refused in all") != NULL,
	    "config: the refused accesses counted, said at the end");
}

static void
test_decode(void)
{
	struct pci_func	f;
	uint64_t	v;
	char		buf[4096];
	int		n;

	printf("decode\n");
	f = fake_a();
	tally_check(pci_add(&vm, &f) != NULL, "decode: A added");
	tally_check(bar_rd(A_BAR0, 4, &v) == 0 && bar_rd(A_BAR2, 4, &v) == 0,
	    "decode: placed, decode off: not the bus's");
	decode_on(3, 0, 1);
	tally_check(reaches(A_BAR0 + 0x10, &tag[0], 0, 0x10) &&
	    reaches(A_BAR1 + 0xffffc, &tag[0], 1, 0xffffc) &&
	    reaches(A_BAR2 + (8ULL << 30) - 4, &tag[0], 2,
	    (8ULL << 30) - 4) && reaches(A_BAR4, &tag[0], 4, 0),
	    "decode: on, each placed BAR reaches A at its offset");
	{
		uint8_t	data[8];

		n = last.n;
		memset(data, 0x11, sizeof(data));
		tally_check(pci_mmio(&vm, A_BAR0 + 8, 8, data, 1) == 1 &&
		    last.n == n + 1 && last.is_write && last.len == 8 &&
		    last.off == 8, "decode: an 8-byte write reaches it whole");
	}

	setbar(3, 0, 0, 0xe5000000);
	tally_check(bar_rd(A_BAR0, 4, &v) == 0 &&
	    reaches(0xe5000000 + 4, &tag[0], 0, 4),
	    "decode: moved, at its new place and not its old");
	setbar(3, 0, 0, A_BAR0);

	said_begin();
	n = last.n;
	tally_check(bar_rd(A_BAR0 + 0xffc, 8, &v) == 1 && v == ~0ULL &&
	    last.n == n, "decode: an access across a BAR's end, all ones");
	{
		uint8_t	data[8];

		memset(data, 0x11, sizeof(data));
		tally_check(bar_rd(A_BAR0 + 0x10, 3, &v) == 1 &&
		    v == 0xffffff &&
		    pci_mmio(&vm, A_BAR0 + 0x20, 5, data, 1) == 1 &&
		    last.n == n, "decode: 3 and 5 bytes inside it, all ones, "
		    "the function not reached");
	}
	tally_check(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:03.0: BAR 0 at 0xe4100000 accessed at a bad width or "
	    "across its end") != NULL, "decode: one line for both");

	said_begin();
	setbar(3, 0, 0, VCON_MMIO_BASE);
	tally_check(bar_rd(VCON_MMIO_BASE, 4, &v) == 0,
	    "window: a BAR below the 32-bit window not decoded");
	setbar(3, 0, 4, 0xfe000000);
	tally_check(bar_rd(0xfe000000, 4, &v) == 0 && bar_rd(A_BAR4, 4,
	    &v) == 0,
	    "window: a BAR across the 32-bit window's end not decoded");
	setbar64(3, 0, 2, VGPU_HV_BASE);
	tally_check(bar_rd(VGPU_HV_BASE, 4, &v) == 0,
	    "window: a 64-bit BAR between the windows not decoded");
	setbar64(3, 0, 2, PCI_MEM64_END);
	tally_check(bar_rd(PCI_MEM64_END, 4, &v) == 0,
	    "window: a 64-bit BAR past the 64-bit window not decoded");
	tally_check(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:03.0: BAR 0 at 0xd0000000 not decoded: outside its "
	    "window") != NULL, "window: one line for the function");

	setbar(3, 0, 0, A_BAR0);
	setbar(3, 0, 4, A_BAR4);
	setbar64(3, 0, 2, A_BAR2);
	tally_check(reaches(A_BAR0, &tag[0], 0, 0) && reaches(A_BAR4, &tag[0],
	    4,
	    0) && reaches(A_BAR2, &tag[0], 2, 0),
	    "window: put back, decoded again");
	vm.mem64_end = 0;
	setbar64(3, 0, 2, A_BAR2);
	tally_check(bar_rd(A_BAR2, 4, &v) == 0 && reaches(A_BAR0, &tag[0], 0,
	    0),
	    "window: a VM with no 64-bit window decodes no BAR there");
	vm.mem64_end = PCI_MEM64_END;
	setbar64(3, 0, 2, A_BAR2);
	tally_check(reaches(A_BAR2, &tag[0], 2, 0),
	    "window: and with it, again");

	decode_on(3, 0, 0);
	setbar(3, 0, 0, VCON_MMIO_BASE);
	setbar(3, 0, 0, ONES);
	tally_check(bar_rd(A_BAR0, 4, &v) == 0 && bar_rd(A_BAR1, 4, &v) == 0,
	    "decode off: nothing decoded");

	/*
	 * Seven: the access across the end, the two of a bad width, BAR 0,
	 * BAR 4, BAR 2 between the windows and in none; past the window it
	 * was refused already.
	 */
	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 00:03.0: 7 refused in all") != NULL,
	    "decode: each refusal counted once, none with decode off");
}

static void
test_overlap(void)
{
	struct pci_func	f;
	uint64_t	v;
	char		buf[4096];

	printf("overlap\n");
	f = fake(3, 0, 0x10f0, 0, &tag[0]);
	tally_check(pci_add(&vm, &f) != NULL, "overlap: A added");
	f = fake(4, 0, 0x10f2, 0, &tag[2]);
	tally_check(pci_add(&vm, &f) != NULL, "overlap: C added");
	decode_on(3, 0, 1);
	decode_on(4, 0, 1);
	tally_check(reaches(PCI_MEM32_BASE, &tag[0], 0, 0) &&
	    reaches(PCI_MEM32_BASE + 0x1000, &tag[2], 0, 0),
	    "overlap: apart, both decoded");

	said_begin();
	setbar(3, 0, 0, PCI_MEM32_BASE + 0x1000);
	tally_check(bar_rd(PCI_MEM32_BASE + 0x1000, 4, &v) == 0 &&
	    bar_rd(PCI_MEM32_BASE, 4, &v) == 0,
	    "overlap: A moved over C: neither decoded");
	setbar(3, 0, 0, PCI_MEM32_BASE);
	tally_check(reaches(PCI_MEM32_BASE, &tag[0], 0, 0) &&
	    reaches(PCI_MEM32_BASE + 0x1000, &tag[2], 0, 0),
	    "overlap: A moved away: both decoded again");
	setbar(4, 0, 0, PCI_MEM32_BASE);
	tally_check(bar_rd(PCI_MEM32_BASE, 4, &v) == 0 &&
	    bar_rd(PCI_MEM32_BASE + 0x1000, 4, &v) == 0,
	    "overlap: C moved over A, the other order: neither decoded");
	setbar(4, 0, 0, PCI_MEM32_BASE + 0x1000);
	tally_check(reaches(PCI_MEM32_BASE, &tag[0], 0, 0) &&
	    reaches(PCI_MEM32_BASE + 0x1000, &tag[2], 0, 0),
	    "overlap: C moved away: both decoded again");
	setbar(3, 0, 0, PCI_MEM32_BASE + 0x1000);
	tally_check(bar_rd(PCI_MEM32_BASE + 0x1000, 4, &v) == 0,
	    "overlap: over each other again: neither");
	decode_on(4, 0, 0);
	tally_check(reaches(PCI_MEM32_BASE + 0x1000, &tag[0], 0, 0),
	    "overlap: C stops decoding: A decoded where C was");
	tally_check(said_end(buf, sizeof(buf)) == 2 && strstr(buf,
	    "pci: 00:03.0: BAR 0 at 0xe1001000 not decoded: over another") !=
	    NULL && strstr(buf, "pci: 00:04.0: BAR 0 at 0xe1001000 not "
	    "decoded: over another") != NULL,
	    "overlap: one line a function");

	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 2 &&
	    strstr(buf, "pci: 00:03.0: 3 refused in all") != NULL &&
	    strstr(buf, "pci: 00:04.0: 3 refused in all") != NULL,
	    "overlap: each counted");
}

static void
test_full(void)
{
	struct pci_func	f;
	char		buf[4096];
	int		i, j, ok = 1;

	printf("the table full\n");
	for (i = 0; i < PCI_FN_MAX; i++) {
		f = fake(i + 1, 0, 0x10f0, 0, &tag[i]);
		for (j = 0; j < PCI_BAR_MAX; j++)
			f.bar[j].size = 0x1000;
		ok = ok && pci_add(&vm, &f) != NULL;
	}
	tally_check(ok, "full: 16 functions of 6 BARs added");
	said_begin();
	f = fake(PCI_FN_MAX + 1, 0, 0x10f0, 0, &tag[PCI_FN_MAX]);
	tally_check(pci_add(&vm, &f) == NULL && said_end(buf, sizeof(buf)) == 1,
	    "full: a 17th refused");
	for (i = 0; i < PCI_FN_MAX; i++)
		decode_on(i + 1, 0, 1);
	for (i = 0; i < PCI_FN_MAX; i++)
		for (j = 0; j < PCI_BAR_MAX; j++)
			ok = ok && reaches(PCI_MEM32_BASE +
			    (uint64_t)(i * PCI_BAR_MAX + j) * 0x1000 + 0x40,
			    &tag[i], j, 0x40);
	tally_check(ok, "full: all 96 BARs decoded, each reaching its own");
	pci_stop();
}

/* --- MSI-X --- */

#define NV		4		/* X's vectors */
#define X_CAP		0x40
#define X_CTL		(X_CAP + PCI_MSIX_FLAGS)
#define ENABLE		PCI_MSIX_FLAGS_ENABLE
#define MASKALL		PCI_MSIX_FLAGS_MASKALL
#define FOUR_N		2000

static pthread_mutex_t	xlock = PTHREAD_MUTEX_INITIALIZER;
static struct pci_fn	*xf;
static uint64_t		 xtab;		/* X's table, where the VMM put it */

/*
 * X's Bus Master Enable hook: each call's bit, and whether X's lock was
 * held, as the bus says it is.  It reads the bus's mirror, as a device
 * that serves held work does, so check-tsan runs the bus, device and
 * vector locks in the hook's order.
 */
static struct {
	int	n;
	int	on[8];
	int	unlocked;
	int	mirror;		/* calls whose bit pci_master did not say */
} hook;

static void
x_master(struct vm *v, void *arg, int on)
{
	(void)v;
	(void)arg;
	if (pthread_mutex_trylock(&xlock) == 0) {
		hook.unlocked++;
		(void)pthread_mutex_unlock(&xlock);
	}
	if (pci_master(xf) != on)
		hook.mirror++;
	if (hook.n < 8)
		hook.on[hook.n] = on;
	hook.n++;
}

/*
 * X: 00:02.0, a 16 KiB BAR its own, and nvec vectors whose table and PBA
 * are in BAR 2, which the bus serves.
 */
static struct pci_func
fake_x(int dev, int nvec)
{
	struct pci_func	f;

	f = fake(dev, 0, 0x10f8, 0, &tag[0]);
	f.bar[0].size = 0x4000;
	f.bar[2].size = PCI_MSIX_BAR;
	f.nvec = nvec;
	f.msix_bar = 2;
	f.lock = &xlock;
	f.master = x_master;
	return (f);
}

/* X added afresh, its decode and Bus Master Enable on; 0 if refused. */
static int
x_up(void)
{
	struct pci_func	f;

	memset(&kvm, 0, sizeof(kvm));
	kvm.caps = 1;
	f = fake_x(2, NV);
	if ((xf = pci_add(&vm, &f)) == NULL)
		return (0);
	xtab = cfg_rd(2, 0, PCI_BASE_ADDRESS_2, 4) & PCI_BASE_ADDRESS_MEM_MASK;
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	return (1);
}

static void
tab_wr(uint64_t off, uint32_t len, uint64_t v)
{
	uint8_t	data[8];

	memcpy(data, &v, sizeof(data));
	if (pci_mmio(&vm, xtab + off, len, data, 1) != 1)
		errx(1, "a table write at 0x%llx not the bus's",
		    (unsigned long long)off);
}

static uint64_t
tab_rd(uint64_t off, uint32_t len)
{
	uint64_t	v;

	if (bar_rd(xtab + off, len, &v) != 1)
		errx(1, "a table read at 0x%llx not the bus's",
		    (unsigned long long)off);
	return (v);
}

static void
ctl(uint32_t v)
{
	cfg_wr(2, 0, X_CTL, 2, v);
}

static void
vmask(int v, int on)
{
	tab_wr((uint64_t)v * 16 + PCI_MSIX_ENTRY_VECTOR_CTRL, 4, on);
}

/* An entry as Linux writes it: three 4-byte stores. */
static void
entry(int v, uint32_t lo, uint32_t hi, uint32_t data)
{
	tab_wr((uint64_t)v * 16 + PCI_MSIX_ENTRY_LOWER_ADDR, 4, lo);
	tab_wr((uint64_t)v * 16 + PCI_MSIX_ENTRY_UPPER_ADDR, 4, hi);
	tab_wr((uint64_t)v * 16 + PCI_MSIX_ENTRY_DATA, 4, data);
}

/* Linux's entry for vector v: the LAPIC of id v, fixed, edge. */
#define GOOD_LO(v)	(0xfee00000U | (uint32_t)(v) << 12)
#define GOOD_DATA(v)	(0x30U + (uint32_t)(v))

/* What vector v's eventfd has been written since it was last read. */
static uint64_t
fired(int v)
{
	uint64_t	n;

	if (read(kvm.irqfd[v].fd, &n, sizeof(n)) != sizeof(n))
		return (0);
	return (n);
}

static int
pending(int v)
{
	return ((tab_rd(PCI_MSIX_PBA_OFF, 8) >> v) & 1);
}

/*
 * Linux's sequence (drivers/pci/msi/msi.c): Enable with the Function
 * Mask set, every vector masked, the Function Mask cleared; then each
 * entry written while masked and unmasked.
 */
static void
linux_up(void)
{
	int	v;

	ctl(ENABLE | MASKALL);
	for (v = 0; v < NV; v++)
		vmask(v, 1);
	ctl(ENABLE);
	for (v = 0; v < NV; v++) {
		entry(v, GOOD_LO(v), 0, GOOD_DATA(v));
		vmask(v, 0);
	}
}

/* The last table's first 40 entries: KVM_CREATE_IRQCHIP's, as KVM's. */
static int
defaults_ok(void)
{
	struct kvm_irq_routing_entry	*e = kvm.e;
	uint32_t			 g;
	int				 n = 0;

	if (kvm.nr < 40)
		return (0);
	for (g = 0; g < 24; g++) {
		if (e[n].gsi != g || e[n].type != KVM_IRQ_ROUTING_IRQCHIP ||
		    e[n].flags != 0 ||
		    e[n].u.irqchip.irqchip != KVM_IRQCHIP_IOAPIC ||
		    e[n].u.irqchip.pin != g)
			return (0);
		n++;
		if (g >= 16)
			continue;
		if (e[n].gsi != g || e[n].type != KVM_IRQ_ROUTING_IRQCHIP ||
		    e[n].u.irqchip.irqchip != (g < 8 ? KVM_IRQCHIP_PIC_MASTER :
		    KVM_IRQCHIP_PIC_SLAVE) || e[n].u.irqchip.pin != g % 8)
			return (0);
		n++;
	}
	return (n == 40);
}

/* The last table routes gsi to lo, hi and data; or, with lo 0, not. */
static int
routes(uint32_t gsi, uint32_t lo, uint32_t hi, uint32_t data)
{
	uint32_t	i;

	for (i = 40; i < kvm.nr; i++)
		if (kvm.e[i].gsi == gsi)
			return (lo != 0 &&
			    kvm.e[i].type == KVM_IRQ_ROUTING_MSI &&
			    kvm.e[i].u.msi.address_lo == lo &&
			    kvm.e[i].u.msi.address_hi == hi &&
			    kvm.e[i].u.msi.data == data);
	return (lo == 0);
}

static void
test_msix_cap(void)
{
	char	buf[4096];
	int	v, ok;

	printf("MSI-X: the capability\n");
	tally_check(pci_msix() == 0,
	    "cap: no function, no MSI-X: no route rule");
	memset(&kvm, 0, sizeof(kvm));
	kvm.caps = 1;
	tally_check(x_up(), "cap: X added");
	tally_check(pci_msix() == 1,
	    "cap: a function with MSI-X: the route rule");
	tally_check((cfg_rd(2, 0, PCI_STATUS, 2) & PCI_STATUS_CAP_LIST) &&
	    cfg_rd(2, 0, PCI_CAPABILITY_LIST, 1) == X_CAP &&
	    cfg_rd(2, 0, X_CAP, 2) == PCI_CAP_ID_MSIX &&
	    cfg_rd(2, 0, X_CTL, 2) == NV - 1 &&
	    cfg_rd(2, 0, X_CAP + PCI_MSIX_TABLE, 4) == 2 &&
	    cfg_rd(2, 0, X_CAP + PCI_MSIX_PBA, 4) == (PCI_MSIX_PBA_OFF | 2),
	    "cap: the list at 0x40, MSI-X, its size, table and PBA in BAR 2");
	ctl(0xffff);
	tally_check(cfg_rd(2, 0, X_CTL, 2) == (ENABLE | MASKALL | (NV - 1)),
	    "cap: Enable and the Function Mask writable, the size not");
	ctl(0);
	cfg_wr(2, 0, X_CAP, 2, 0xffff);
	cfg_wr(2, 0, X_CAP + PCI_MSIX_TABLE, 4, ONES);
	cfg_wr(2, 0, X_CAP + PCI_MSIX_PBA, 4, ONES);
	cfg_wr(2, 0, PCI_STATUS, 2, 0);
	cfg_wr(2, 0, PCI_CAPABILITY_LIST, 1, 0);
	tally_check(cfg_rd(2, 0, X_CTL, 2) == NV - 1 &&
	    cfg_rd(2, 0, X_CAP, 2) == PCI_CAP_ID_MSIX &&
	    cfg_rd(2, 0, X_CAP + PCI_MSIX_TABLE, 4) == 2 &&
	    cfg_rd(2, 0, X_CAP + PCI_MSIX_PBA, 4) == (PCI_MSIX_PBA_OFF | 2) &&
	    (cfg_rd(2, 0, PCI_STATUS, 2) & PCI_STATUS_CAP_LIST) &&
	    cfg_rd(2, 0, PCI_CAPABILITY_LIST, 1) == X_CAP,
	    "cap: the rest read-only");
	ok = kvm.nirqfd == NV;
	for (v = 0; ok && v < NV; v++)
		ok = kvm.irqfd[v].gsi == (uint32_t)(PCI_GSI_BASE + v) &&
		    kvm.irqfd[v].flags == 0 &&
		    (fcntl((int)kvm.irqfd[v].fd, F_GETFL) & O_NONBLOCK) &&
		    (fcntl((int)kvm.irqfd[v].fd, F_GETFD) & FD_CLOEXEC) &&
		    (v == 0 || kvm.irqfd[v].fd != kvm.irqfd[v - 1].fd);
	tally_check(ok, "cap: an eventfd and an irqfd a vector, GSIs from 24");
	ok = 1;
	for (v = 0; v < NV; v++)
		ok = ok && tab_rd((uint64_t)v * 16 +
		    PCI_MSIX_ENTRY_VECTOR_CTRL, 4) == 1;
	tally_check(ok && kvm.commits == 0, "cap: each vector starts masked, "
	    "nothing sent");
	tally_check(reaches(PCI_MEM32_BASE + 0x10, &tag[0], 0, 0x10),
	    "cap: X's own BAR reaches X");
	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 0 &&
	    fcntl((int)kvm.irqfd[0].fd, F_GETFD) == -1 && errno == EBADF,
	    "cap: the eventfds closed at the end");
}

static void
test_msix_table(void)
{
	static const uint32_t	bad[][2] = {
		{ NV * 16, 4 }, { NV * 16, 8 }, { NV * 16 - 4, 8 },
		{ 12, 8 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 4, 2 }, { 2, 4 },
		{ PCI_MSIX_PBA_OFF - 4, 4 }, { PCI_MSIX_PBA_OFF + 8, 4 },
		{ PCI_MSIX_PBA_OFF + 4, 8 }, { 0xffc, 4 } };
	char		buf[4096];
	uint64_t	v;
	size_t		k;
	int		ok;

	printf("MSI-X: the table and PBA\n");
	tally_check(x_up(), "table: X added");
	entry(1, 0x11223344, 0x55667788, 0x99aabbcc);
	tally_check(tab_rd(16, 4) == 0x11223344 && tab_rd(20,
	    4) == 0x55667788 &&
	    tab_rd(24, 4) == 0x99aabbcc && tab_rd(28, 4) == 1 &&
	    tab_rd(16, 8) == 0x5566778811223344ULL,
	    "table: the fields at 4 bytes, read at 4 and 8");
	tab_wr(32, 8, 0x0123456789abcdefULL);
	tab_wr(40, 8, 0xfffffffe00000042ULL);
	tally_check(tab_rd(32, 4) == 0x89abcdef && tab_rd(36,
	    4) == 0x01234567 &&
	    tab_rd(40, 8) == 0x42,
	    "table: 8-byte writes, two fields each; the mask cleared");
	tab_wr(44, 4, ONES);
	tally_check(tab_rd(44, 4) == 1, "table: vector control's reserved bits "
	    "read 0");

	said_begin();
	ok = 1;
	for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
		tab_wr(bad[k][0], bad[k][1], ~0ULL);
		v = tab_rd(bad[k][0], bad[k][1]);
		ok = ok && v == (bad[k][1] == 8 ? ~0ULL :
		    (1ULL << (8 * bad[k][1])) - 1);
	}
	tally_check(ok, "table: past its end, across two entries, 1, 2 and 3 "
	    "bytes, misaligned, past the PBA: all ones");
	tally_check(tab_rd(0, 8) == 0 && tab_rd(8, 8) == 1ULL << 32 &&
	    tab_rd(16, 4) == 0x11223344 && tab_rd(PCI_MSIX_PBA_OFF, 8) == 0,
	    "table: and their writes dropped");
	/* 3 bytes the bus refuses before the table: its line, its count. */
	tally_check(said_end(buf, sizeof(buf)) == 2 && strstr(buf,
	    "pci: 00:02.0: "
	    "MSI-X table or PBA accessed at 0x40, 4 bytes") != NULL,
	    "table: one line said");
	tab_wr(PCI_MSIX_PBA_OFF, 8, ~0ULL);
	tab_wr(PCI_MSIX_PBA_OFF, 4, ONES);
	tally_check(tab_rd(PCI_MSIX_PBA_OFF, 8) == 0 &&
	    tab_rd(PCI_MSIX_PBA_OFF + 4, 4) == 0, "PBA: its writes dropped");
	tally_check(kvm.commits == 0, "table: with MSI-X off, nothing sent");
	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 2 && strstr(buf,
	    "pci: 00:02.0: "
	    "vectors: 24 refused, 0 fires lost, 0 changes past the budget") !=
	    NULL && strstr(buf, "pci: 00:02.0: 2 refused in all") != NULL,
	    "table: each counted, said at the end");
}

static void
test_msix_fire(void)
{
	char	buf[4096];
	int	v, n, ok;

	printf("MSI-X: firing and committing\n");
	tally_check(x_up(), "fire: X added");
	ctl(ENABLE | MASKALL);
	for (v = 0; v < NV; v++)
		vmask(v, 1);
	ctl(ENABLE);
	entry(0, GOOD_LO(0), 0, GOOD_DATA(0));
	tally_check(kvm.commits == 0, "linux: enable, masks, the Function Mask "
	    "cleared, an entry written: nothing sent");
	vmask(0, 0);
	tally_check(kvm.commits == 1 && kvm.nr == 41 && defaults_ok() &&
	    routes(PCI_GSI_BASE, GOOD_LO(0), 0, GOOD_DATA(0)),
	    "linux: the first unmask: one table of 41, KVM's 40 first");
	for (v = 1; v < NV; v++) {
		entry(v, GOOD_LO(v), 0, GOOD_DATA(v));
		vmask(v, 0);
	}
	ok = kvm.commits == NV && kvm.nr == 40 + NV && defaults_ok();
	for (v = 0; v < NV; v++)
		ok = ok && routes(PCI_GSI_BASE + (uint32_t)v, GOOD_LO(v), 0,
		    GOOD_DATA(v));
	tally_check(ok, "linux: one commit a vector, every route in");

	pci_msix_fire(xf, 0);
	tally_check(fired(0) == 1 && fired(1) == 0, "fire: deliverable: its "
	    "eventfd, once");
	vmask(0, 1);
	pci_msix_fire(xf, 0);
	pci_msix_fire(xf, 0);
	tally_check(fired(0) == 0 && pending(0),
	    "fire: masked: its PBA bit, no "
	    "eventfd");
	n = kvm.commits;
	vmask(0, 0);
	tally_check(fired(0) == 1 && !pending(0) && kvm.commits == n,
	    "fire: the unmask fires it once, clears the bit, sends nothing");
	ctl(ENABLE | MASKALL);
	pci_msix_fire(xf, 1);
	tally_check(fired(1) == 0 && pending(1) && kvm.commits == n,
	    "fire: the Function Mask: the PBA bit; the mask sent nothing");
	ctl(ENABLE);
	tally_check(fired(1) == 1 && !pending(1) && kvm.commits == n,
	    "fire: the Function Mask cleared: fired once, nothing sent");

	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	tally_check(pci_master(xf) == 0,
	    "fire: Bus Master Enable clear, mirrored");
	pci_msix_fire(xf, 0);
	tally_check(fired(0) == 0 && !pending(0),
	    "fire: with Bus Master Enable "
	    "clear, nothing");
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	tally_check(pci_master(xf) == 1 && fired(0) == 0,
	    "fire: set again, nothing pending");
	ctl(0);
	pci_msix_fire(xf, 2);
	tally_check(fired(2) == 0 && !pending(2) && kvm.commits == n,
	    "fire: MSI-X off: no PBA bit; disabling sent nothing");
	ctl(ENABLE);
	tally_check(fired(2) == 0 && kvm.commits == n,
	    "fire: enabled again: nothing fires, an unchanged table nothing "
	    "sent");

	entry(0, GOOD_LO(3), 0, GOOD_DATA(9));
	tally_check(kvm.commits == n,
	    "commit: an unmasked entry rewritten: nothing "
	    "sent");
	pci_msix_fire(xf, 0);
	tally_check(fired(0) == 1, "commit: it fires on the route it had");
	vmask(0, 1);
	vmask(0, 0);
	tally_check(kvm.commits == n + 1 && routes(PCI_GSI_BASE, GOOD_LO(3), 0,
	    GOOD_DATA(9)), "commit: masked and unmasked: the new entry sent");
	vmask(1, 1);
	for (v = 0; v < 1000; v++)
		entry(1, GOOD_LO(v & 0xff), 0, GOOD_DATA(v & 0x7f));
	entry(1, GOOD_LO(1), 0, GOOD_DATA(1));
	tally_check(kvm.commits == n + 1,
	    "commit: a loop of writes to a masked "
	    "entry: nothing sent");
	vmask(1, 0);
	tally_check(kvm.commits == n + 1,
	    "commit: unmasked with its entry as it "
	    "was: nothing sent");
	vmask(1, 1);
	ctl(ENABLE | MASKALL);
	ctl(0);
	tally_check(kvm.commits == n + 1,
	    "commit: a mask, the Function Mask and "
	    "MSI-X off: nothing sent");
	tally_check(kvm.other == 0 && kvm.halted == 0,
	    "commit: no other KVM call, no halt");
	pci_msix_fire(xf, 7);
	pci_msix_fire(xf, -1);
	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:02.0: "
	    "vectors: 0 refused, 2 fires lost, 0 changes past the budget") !=
	    NULL, "fire: the two lost counted, said at the end");
}

static void
test_msix_allow(void)
{
	static const uint32_t	bad[][3] = {
		{ 0xfed00000, 0, 0x30 },	/* below the LAPIC's range */
		{ 0xfef00000, 0, 0x30 },	/* above it */
		{ 0xfee00000, 1, 0x30 },	/* a high word */
		{ 0xfee00001, 0, 0x30 },	/* bit 0 */
		{ 0xfee00002, 0, 0x30 },	/* bit 1 */
		{ 0xfee00010, 0, 0x30 },	/* the remappable format */
		{ 0xfee00020, 0, 0x30 },	/* an extended destination */
		{ 0xfee00fe0, 0, 0x30 },
		{ 0xfee00000, 0, 0x230 },	/* SMI */
		{ 0xfee00000, 0, 0x430 },	/* NMI */
		{ 0xfee00000, 0, 0x530 },	/* INIT */
		{ 0xfee00000, 0, 0x630 },	/* start-up */
		{ 0xfee00000, 0, 0x730 },	/* ExtINT */
		{ 0xfee00000, 0, 0x8030 },	/* level */
		{ 0xfee00000, 0, 0x0f },	/* an exception's vector */
		{ 0xfee00000, 0, 0xff },
	};
	static const uint32_t	good[][3] = {
		{ 0xfeeff00c, 0, 0x10 },	/* dest 0xff, logical, hint */
		{ 0xfee00000, 0, 0x1fe },	/* lowest priority */
		{ 0xfee01000, 0, 0x4030 },	/* level assert bit, edge */
	};
	char	buf[4096];
	size_t	k;
	int	n, ok = 1;

	printf("MSI-X: the allowlist\n");
	tally_check(x_up(), "allow: X added");
	linux_up();
	said_begin();
	for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
		n = kvm.commits;
		vmask(0, 1);
		entry(0, bad[k][0], bad[k][1], bad[k][2]);
		vmask(0, 0);
		pci_msix_fire(xf, 0);
		ok = ok && kvm.commits == n + 1 && kvm.nr == 40 + NV - 1 &&
		    defaults_ok() && routes(PCI_GSI_BASE, 0, 0, 0) &&
		    fired(0) == 0;
		if (!ok) {
			printf("    0x%08x 0x%08x 0x%08x\n", bad[k][0],
			    bad[k][1], bad[k][2]);
			break;
		}
		vmask(0, 1);
		entry(0, GOOD_LO(0), 0, GOOD_DATA(0));
		vmask(0, 0);
		ok = ok && kvm.commits == n + 2 && kvm.nr == 40 + NV &&
		    routes(PCI_GSI_BASE, GOOD_LO(0), 0, GOOD_DATA(0));
	}
	tally_check(ok,
	    "allow: each entry off the list not routed, its old route "
	    "taken out, its fire lost; routed again once right");
	n = kvm.commits;
	vmask(0, 1);
	entry(0, bad[0][0], 0, 0x30);
	vmask(0, 0);
	vmask(0, 1);
	entry(0, bad[1][0], 0, 0x30);
	vmask(0, 0);
	tally_check(kvm.commits == n + 1,
	    "allow: refused with no route before: "
	    "nothing sent");
	tally_check(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:02.0: "
	    "vector 0 not routed: address 0x00000000fed00000, data "
	    "0x00000030") != NULL, "allow: one line a function");
	ok = 1;
	for (k = 0; k < sizeof(good) / sizeof(good[0]); k++) {
		n = kvm.commits;
		vmask(1, 1);
		entry(1, good[k][0], good[k][1], good[k][2]);
		vmask(1, 0);
		pci_msix_fire(xf, 1);
		ok = ok && kvm.commits == n + 1 && routes(PCI_GSI_BASE + 1,
		    good[k][0], good[k][1], good[k][2]) && fired(1) == 1;
	}
	tally_check(ok, "allow: a full destination, logical, lowest priority, "
	    "vectors 0x10 and 0xfe: routed");
	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:02.0: "
	    "vectors: 18 refused, 16 fires lost, 0 changes past the budget") !=
	    NULL, "allow: each counted, said at the end");
}

/* Spin until the monotonic clock's second turns. */
static void
next_second(void)
{
	struct timespec	a, b;

	(void)clock_gettime(CLOCK_MONOTONIC, &a);
	do
		(void)clock_gettime(CLOCK_MONOTONIC, &b);
	while (b.tv_sec == a.tv_sec);
}

static void
test_msix_bounds(void)
{
	struct pci_func	f;
	char		buf[4096];
	int		i, n, ok;

	printf("MSI-X: bounds\n");
	memset(&kvm, 0, sizeof(kvm));
	kvm.caps = 1;
	said_begin();
	f = fake_x(2, PCI_MSIX_MAX + 1);
	ok = pci_add(&vm, &f) == NULL;
	f = fake_x(2, -1);
	ok = ok && pci_add(&vm, &f) == NULL;
	f = fake_x(2, NV);
	f.bar[2].size = 0x2000;
	ok = ok && pci_add(&vm, &f) == NULL;	/* the BAR not 4 KiB */
	f = fake_x(2, NV);
	f.msix_bar = 6;
	ok = ok && pci_add(&vm, &f) == NULL;
	f = fake_x(2, NV);
	f.msix_bar = 1;				/* no BAR there */
	ok = ok && pci_add(&vm, &f) == NULL;
	tally_check(ok && kvm.nirqfd == 0 && said_end(buf, sizeof(buf)) == 5,
	    "bounds: past 128 vectors, a table BAR not 4 KiB or none: refused");
	f = fake_x(2, NV);
	f.bar[0].size = 0;
	f.io = NULL;
	tally_check(pci_add(&vm, &f) != NULL,
	    "bounds: a function whose only BAR is "
	    "its table's needs no handler");
	pci_stop();

	said_begin();
	kvm.caps = 0;
	kvm.nirqfd = 0;
	f = fake_x(2, NV);
	tally_check(pci_add(&vm, &f) == NULL && kvm.nirqfd == 0 &&
	    said_end(buf, sizeof(buf)) == 1 && strstr(buf, "no irqfd") != NULL,
	    "bounds: KVM without irqfds or routing: refused");
	kvm.caps = 1;
	f = fake_x(2, PCI_MSIX_MAX);
	ok = pci_add(&vm, &f) != NULL;
	f = fake_x(3, PCI_MSIX_MAX);
	ok = ok && pci_add(&vm, &f) != NULL;
	said_begin();
	f = fake_x(4, 1);
	ok = ok && pci_add(&vm, &f) == NULL && said_end(buf, sizeof(buf)) == 1;
	tally_check(ok && kvm.nirqfd == PCI_GSI_MAX &&
	    kvm.irqfd[PCI_GSI_MAX - 1].gsi == PCI_GSI_BASE + PCI_GSI_MAX - 1,
	    "bounds: 256 vectors a VM, GSIs 24 to 279; the 257th refused");
	pci_stop();

	tally_check(x_up(), "budget: X added");
	linux_up();
	next_second();
	said_begin();
	n = kvm.commits;
	for (i = 0; i < 100; i++) {
		vmask(0, 1);
		entry(0, GOOD_LO(0), 0, GOOD_DATA(1 + (i & 1)));
		vmask(0, 0);
	}
	ok = kvm.commits == n + 100;
	vmask(0, 1);
	entry(0, GOOD_LO(0), 0, GOOD_DATA(3));
	vmask(0, 0);
	vmask(0, 1);
	entry(0, GOOD_LO(0), 0, GOOD_DATA(4));
	vmask(0, 0);
	tally_check(ok && kvm.commits == n + 102 &&
	    said_end(buf, sizeof(buf)) == 1 && strstr(buf, "pci: 00:02.0: "
	    "past 100 interrupt changes a second") != NULL,
	    "budget: the 101st commit in a second said, once; still sent");
	for (i = 102; i < 300; i++) {
		vmask(0, 1);
		entry(0, GOOD_LO(0), 0, GOOD_DATA(1 + (i & 1)));
		vmask(0, 0);
	}
	next_second();
	next_second();
	vmask(0, 1);
	entry(0, GOOD_LO(0), 0, GOOD_DATA(3));
	vmask(0, 0);
	tally_check(kvm.commits == n + 301,
	    "budget: 300 commits in a second, then "
	    "one two seconds later: each sent");
	kvm.refuse = 1;
	vmask(0, 1);
	entry(0, GOOD_LO(0), 0, GOOD_DATA(5));
	said_begin();
	vmask(0, 0);
	tally_check(kvm.halted == VMM_HALT_FAILURE && said_end(buf,
	    sizeof(buf)) ==
	    1, "commit: a table KVM refuses: the VMM's failure, said");
	said_begin();
	pci_stop();
	tally_check(said_end(buf, sizeof(buf)) == 1 && strstr(buf, "vectors: 0 "
	    "refused, 0 fires lost, 200 changes past the budget") != NULL,
	    "budget: counted, said at the end; an own function carries no "
	    "debt, so the commit two seconds on is not past it");
}

/*
 * A function's own capabilities: linked from 0x40 in order, each 4-byte
 * aligned, MSI-X's last, the next pointers the bus's, all read-only but
 * MSI-X's Enable and Function Mask, which the mirror reads where MSI-X's
 * capability moved to.  The lists pci_add refuses: past PCI_CAP_MAX, a
 * capability shorter than its id and next pointer, and one that leaves
 * no room for MSI-X's in the first 256 bytes, which without MSI-X fits.
 * Bus Master Enable's hook: told once each way, under the device's lock,
 * after the mirror; not on a command write that leaves the bit.
 */
static void
test_caps(void)
{
	static const uint8_t	c0[] = { PCI_CAP_ID_VNDR, 0xee, 6, 1, 2, 3 };
	static const uint8_t	c1[] = { PCI_CAP_ID_VNDR, 0xee, 3 };
	static uint8_t		big[0xb8];
	struct pci_cap		cap[PCI_CAP_MAX + 1];
	struct pci_func		f;
	char			buf[4096];
	int			i, ok;

	printf("capabilities and Bus Master Enable's hook\n");
	memset(&kvm, 0, sizeof(kvm));
	kvm.caps = 1;
	memset(cap, 0, sizeof(cap));
	for (i = 0; i <= PCI_CAP_MAX; i++) {
		cap[i].data = c0;
		cap[i].len = sizeof(c0);
	}
	said_begin();
	f = fake_x(2, NV);
	f.cap = cap;
	f.ncap = PCI_CAP_MAX + 1;
	ok = pci_add(&vm, &f) == NULL;
	f.ncap = -1;
	ok = ok && pci_add(&vm, &f) == NULL;
	cap[1].len = 1;
	f.ncap = 2;
	ok = ok && pci_add(&vm, &f) == NULL;
	big[0] = PCI_CAP_ID_VNDR;
	cap[0].data = big;
	cap[0].len = sizeof(big);	/* to 0xf8: MSI-X's 12 pass 0x100 */
	f.ncap = 1;
	ok = ok && pci_add(&vm, &f) == NULL;
	tally_check(ok && kvm.nirqfd == 0 && said_end(buf, sizeof(buf)) == 4,
	    "caps: past 8, a negative count, one of 1 byte, no room for "
	    "MSI-X's: refused, said");
	f = fake_x(2, 0);
	f.bar[2].size = 0;
	f.cap = cap;
	f.ncap = 1;
	tally_check(pci_add(&vm, &f) != NULL && cfg_rd(2, 0, 0xf8, 4) == 0 &&
	    cfg_rd(2, 0, PCI_CAPABILITY_LIST, 1) == 0x40 &&
	    cfg_rd(2, 0, 0x40, 2) == PCI_CAP_ID_VNDR,
	    "caps: the same one without MSI-X fits, the list's last");
	pci_stop();

	memset(&kvm, 0, sizeof(kvm));
	kvm.caps = 1;
	cap[0].data = c0;
	cap[0].len = sizeof(c0);
	cap[1].data = c1;
	cap[1].len = sizeof(c1);
	f = fake_x(2, NV);
	f.cap = cap;
	f.ncap = 2;
	tally_check((xf = pci_add(&vm, &f)) != NULL,
	    "caps: X with two of its own");
	xtab = cfg_rd(2, 0, PCI_BASE_ADDRESS_2, 4) & PCI_BASE_ADDRESS_MEM_MASK;
	tally_check((cfg_rd(2, 0, PCI_STATUS, 2) & PCI_STATUS_CAP_LIST) &&
	    cfg_rd(2, 0, PCI_CAPABILITY_LIST, 1) == 0x40 &&
	    cfg_rd(2, 0, 0x40, 4) == 0x01064809U &&
	    cfg_rd(2, 0, 0x44, 2) == 0x0302 &&
	    cfg_rd(2, 0, 0x48, 4) == 0x00034c09U &&
	    cfg_rd(2, 0, 0x4c, 1) == PCI_CAP_ID_MSIX &&
	    cfg_rd(2, 0, 0x4d, 1) == 0 &&
	    cfg_rd(2, 0, 0x4c + PCI_MSIX_FLAGS, 2) == NV - 1 &&
	    cfg_rd(2, 0, 0x4c + PCI_MSIX_TABLE, 4) == 2,
	    "caps: 0x40, 0x48 aligned, MSI-X's last at 0x4c, each next "
	    "the bus's");
	cfg_wr(2, 0, 0x40, 4, ONES);
	cfg_wr(2, 0, 0x44, 4, ONES);
	cfg_wr(2, 0, 0x48, 4, ONES);
	cfg_wr(2, 0, 0x4c, 2, 0xffff);
	tally_check(cfg_rd(2, 0, 0x40, 4) == 0x01064809U &&
	    cfg_rd(2, 0, 0x44, 2) == 0x0302 &&
	    cfg_rd(2, 0, 0x48, 4) == 0x00034c09U &&
	    cfg_rd(2, 0, 0x4c, 2) == PCI_CAP_ID_MSIX,
	    "caps: read-only, their next pointers too");

	memset(&hook, 0, sizeof(hook));
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	cfg_wr(2, 0, 0x4c + PCI_MSIX_FLAGS, 2, ENABLE);
	pci_msix_fire(xf, 1);
	tally_check(cfg_rd(2, 0, 0x4c + PCI_MSIX_FLAGS,
	    2) == (ENABLE | (NV - 1)) &&
	    pending(1) && fired(1) == 0,
	    "caps: Enable written where MSI-X's moved to, and the mirror "
	    "reads it there: a masked fire pends");
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
	    PCI_COMMAND_INTX_DISABLE);
	cfg_wr(2, 0, 0x4c + PCI_MSIX_FLAGS, 2, ENABLE | MASKALL);
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
	cfg_wr(2, 0, PCI_COMMAND, 1, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	tally_check(hook.n == 3 && hook.on[0] == 1 && hook.on[1] == 0 &&
	    hook.on[2] == 1 && hook.unlocked == 0 && hook.mirror == 0,
	    "hook: on, off, on, each once, under the device's lock, after "
	    "the mirror; not for a write that leaves the bit");
	pci_stop();
}

#ifndef PCI_TSAN
/*
 * The VMM's filter: KVM_SET_GSI_ROUTING answered by the kernel with a
 * function that has MSI-X, a kill without one.
 */
static int
filter_routes(int msix)
{
	pid_t	pid;
	int	p[2], st;
	char	c = 0;

	if (pipe(p) != 0)
		err(1, "pipe");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		(void)close(p[0]);
		if (vmm_seccomp_install(0, -1, -1, NULL, 0, msix, NULL, 0) != 0)
			_exit(2);
		if (syscall(SYS_ioctl, -1, KVM_SET_GSI_ROUTING, NULL) == -1 &&
		    errno == EBADF)
			(void)write(p[1], "1", 1);
		_exit(0);
	}
	(void)close(p[1]);
	(void)read(p[0], &c, 1);
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid)
		err(1, "waitpid");
	if (msix)
		return (c == '1' && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	return (c == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS);
}
#endif

static void
test_msix_filter(void)
{
	printf("MSI-X: the filter\n");
#ifdef PCI_TSAN
	printf("  skip: the VMM's filter: not under ThreadSanitizer\n");
#else
	tally_check(filter_routes(1), "filter: with MSI-X, KVM_SET_GSI_ROUTING "
	    "answered by the kernel");
	tally_check(filter_routes(0), "filter: without, it kills");
#endif
}

/* --- four vcpus and a device at once --- */

static uint64_t	dma[4];		/* what each device thread wrote */

/*
 * A device's thread: the DMA it makes only with Bus Master Enable set,
 * and a vector fired.  Threads 0 and 2 do it under X's lock; 1 and 3
 * under none, as a function registered with no lock of its own, so the
 * vector lock alone keeps them from the guest and from each other.
 */
static void *
four_dev(void *arg)
{
	int	i, k = (int)(intptr_t)arg;

	for (i = 0; i < FOUR_N; i++) {
		if ((k & 1) == 0)
			(void)pthread_mutex_lock(&xlock);
		if (pci_master(xf))
			dma[k]++;
		pci_msix_fire(xf, (i + k) % NV);
		if ((k & 1) == 0)
			(void)pthread_mutex_unlock(&xlock);
	}
	return (NULL);
}

/*
 * The guest's: each entry rewritten, masked and unmasked, Bus Master
 * Enable and MSI-X Enable toggled, the Function Mask set and cleared.
 */
static void *
four_guest(void *arg)
{
	int	i, v;

	(void)arg;
	for (i = 0; i < FOUR_N; i++) {
		v = i % NV;
		vmask(v, 1);
		entry(v, GOOD_LO(i & 7), 0, GOOD_DATA(i & 0x3f));
		vmask(v, 0);
		cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY |
		    (i & 1 ? 0 : PCI_COMMAND_MASTER));
		ctl(i & 2 ? ENABLE | MASKALL : i & 4 ? 0 : ENABLE);
		(void)pending(v);
	}
	cfg_wr(2, 0, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	ctl(ENABLE);
	return (NULL);
}

static void
test_four(void)
{
	pthread_t	t[5];
	char		buf[4096];
	int		i, n = 0, v, ok;

	printf("MSI-X: four device threads and the guest at once\n");
	tally_check(x_up(), "four: X added");
	linux_up();
	said_begin();
	for (i = 0; i < 4; i++)
		if (pthread_create(&t[n], NULL, four_dev,
		    (void *)(intptr_t)i) == 0)
			n++;
	if (pthread_create(&t[n], NULL, four_guest, NULL) == 0)
		n++;
	for (i = 0; i < n; i++)
		(void)pthread_join(t[i], NULL);
	for (v = 0; v < NV; v++)
		(void)fired(v);
	ok = 1;
	for (v = 0; v < NV; v++) {
		pci_msix_fire(xf, v);
		ok = ok && fired(v) == 1;
	}
	tally_check(n == 5 && ok && kvm.halted == 0 && kvm.nr == 40 + NV &&
	    defaults_ok(), "four: all ran; every vector delivers after; KVM's "
	    "40 kept");
	pci_stop();
	(void)said_end(buf, sizeof(buf));
}

/*
 * INTx: four functions of one slot take INTA to INTD and GSIs 16 to 19,
 * a fifth on the slot is refused; four more on another slot take GSIs
 * 20 to 23, and a ninth line in the VM is refused, the VM's bound said
 * first when a function passes both; the _PRT names the eight.
 */
static void
test_intx(void)
{
	struct acpi_prt	prt[ACPI_PRT_MAX];
	struct pci_func	f;
	char		buf[4096];
	int		i, n, ok = 1;

	printf("INTx: a pin a slot's function, a GSI a function\n");
	for (i = 0; i < 4; i++) {
		f = fake(1, i, 0x10f0, i == 0, &tag[i]);
		f.intx = 1;
		ok = ok && pci_add(&vm, &f) != NULL &&
		    cfg_rd(1, i, PCI_INTERRUPT_PIN, 1) == (uint32_t)(i + 1);
	}
	tally_check(ok, "intx: four on one slot: INTA to INTD");
	said_begin();
	f = fake(1, 4, 0x10f0, 0, &tag[4]);
	f.intx = 1;
	tally_check(pci_add(&vm, &f) == NULL && said_end(buf,
	    sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 00:01.4: past 4 INTx pins a slot") != NULL &&
	    strstr(buf, "a VM") == NULL,
	    "intx: a fifth pin on the slot: refused, the slot's bound said");
	for (i = 0; i < 4; i++) {
		f = fake(2, i, 0x10f0, i == 0, &tag[4 + i]);
		f.intx = 1;
		ok = ok && pci_add(&vm, &f) != NULL;
	}
	tally_check(ok, "intx: four more on another slot");
	said_begin();
	f = fake(2, 4, 0x10f0, 0, &tag[8]);
	f.intx = 1;
	tally_check(pci_add(&vm, &f) == NULL && said_end(buf,
	    sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 00:02.4: past 8 INTx lines a VM") != NULL &&
	    strstr(buf, "a slot") == NULL,
	    "intx: a fifth pin on a slot and a ninth line: the VM's bound "
	    "said, not the slot's");
	said_begin();
	f = fake(3, 0, 0x10f0, 0, &tag[8]);
	f.intx = 1;
	tally_check(pci_add(&vm, &f) == NULL && said_end(buf,
	    sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 00:03.0: past 8 INTx lines a VM") != NULL &&
	    strstr(buf, "a slot") == NULL,
	    "intx: a ninth line in the VM: refused, the VM's bound said");
	n = pci_prt(prt, ACPI_PRT_MAX);
	for (ok = n == PCI_INTX_MAX, i = 0; ok && i < n; i++)
		ok = prt[i].slot == 1 + i / 4 && prt[i].pin == i % 4 &&
		    prt[i].gsi == PCI_INTX_BASE + i;
	tally_check(ok, "intx: the _PRT: eight lines, GSIs 16 to 23 in order");
	pci_stop();
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

int
main(void)
{
	tally_unplanned();
	(void)signal(SIGALRM, fatal_handler);
	(void)alarm(WATCHDOG_S);
	vm.mem64_end = PCI_MEM64_END;

	test_add();
	test_config();
	test_decode();
	test_overlap();
	test_full();
	test_msix_cap();
	test_msix_table();
	test_msix_fire();
	test_msix_allow();
	test_msix_bounds();
	test_caps();
	test_msix_filter();
	test_four();
	test_intx();

	return (tally_done());
}
