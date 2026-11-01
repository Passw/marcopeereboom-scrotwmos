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
 * test_vrng — the entropy device on virtio-pci, on the PCI bus, without
 * KVM (doc/design-vm-pci.md).  The test plays Linux's virtio-pci
 * driver, as test_vblk plays the virtio-mmio one: its accesses go through
 * pci_mmio, as an MMIO exit's would, to the function's config space, to
 * BAR 0's registers and to BAR 2's MSI-X table; the split ring lies in
 * "guest" RAM between two PROT_NONE guard pages.  A fake KVM records the
 * irqfds and the route tables; the eventfds are real, so a vector that
 * fires is a count on its eventfd.  getrandom is a fake too, which fills
 * with one byte, and can come back short or with EINTR.
 *
 * The function: its ids, its vendor capabilities (common, notify, ISR) at
 * their offsets in BAR 0, then MSI-X, its table in BAR 2.  The features:
 * FEATURES_OK only for VERSION_1 alone.  The vector numbers the driver
 * writes to msix_config and queue_msix_vector read back, 0xffff for one
 * past the table.  A chain of 4096 bytes filled whole, one of 8192 filled
 * to 4096 and that length said; a short getrandom, and one that EINTRs,
 * still fill the chain.  A vector each, one vector shared, and 0xffff for
 * the queue: the chosen vector fires once an answer, and 0xffff fires
 * nothing.  A chain with a buffer the device would read, and a buffer
 * outside RAM: hostile, nothing written.  A status write of 0 drops the
 * queue.  Bus Master Enable cleared with a chain on the ring: nothing
 * written, nothing fired, the queue and status kept; set again, the
 * chain is served.
 */

#define _GNU_SOURCE

#include "vmm/virtio_pci.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>

#include <linux/pci_regs.h>
#include <linux/virtio_pci.h>

#include <err.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(16ULL << 20)
#define WATCHDOG_S	60
#define QNUM		64		/* the device's most, taken whole */
#define SLOT		1

/* Guest layout: the rings in one page, buffers above. */
#define Q_DESC		0x10000ULL
#define Q_AVAIL		0x10800ULL
#define Q_USED		0x10c00ULL
#define BUF		0x20000ULL
#define SENTINEL	0x5a
#define RANDOM		0xc3		/* what the fake getrandom gives */

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define NOVEC		0xffff
#define GOOD_LO(v)	(0xfee00000U | (uint32_t)(v) << 12)
#define GOOD_DATA(v)	(0x30U + (uint32_t)(v))

int	vmm_halt;


static struct vm	vm;
static uint16_t		avail_idx;
static uint64_t		bar0, bar2;	/* where the VMM placed them */

/* --- the VMM core and the fake KVM --- */

static int	halts, halt_why;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	halts++;
	halt_why = why;
}

int
vm_stopping(void)
{
	return (0);
}

static struct {
	int			nirqfd;
	struct kvm_irqfd	irqfd[VPCI_NVEC];
	int			commits;
} kvm;

int
ioctl(int fd, unsigned long req, ...)
{
	va_list	 ap;
	void	*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (_IOC_TYPE(req) != KVMIO)
		return ((int)syscall(SYS_ioctl, fd, req, arg));
	switch (req) {
	case KVM_CHECK_EXTENSION:
		return (1);
	case KVM_IRQFD:
		if (kvm.nirqfd < VPCI_NVEC)
			memcpy(&kvm.irqfd[kvm.nirqfd++], arg,
			    sizeof(kvm.irqfd[0]));
		return (0);
	case KVM_SET_GSI_ROUTING:
		kvm.commits++;
		return (0);
	}
	errno = ENOTTY;
	return (-1);
}

/*
 * getrandom: RANDOM in every byte.  short_max, when set, cuts each call
 * to that many bytes; eintr, when set, fails every other call with EINTR
 * as a pending signal does.
 */
static struct {
	uint32_t	short_max;
	int		eintr;
	int		calls;
	int		fails;
} rnd;

ssize_t
getrandom(void *buf, size_t len, unsigned int flags)
{
	(void)flags;
	rnd.calls++;
	if (rnd.eintr && rnd.calls % 2 == 1) {
		rnd.fails++;
		errno = EINTR;
		return (-1);
	}
	if (rnd.short_max != 0 && len > rnd.short_max)
		len = rnd.short_max;
	memset(buf, RANDOM, len);
	return ((ssize_t)len);
}

/* What vector v's eventfd has been written since it was last read. */
static uint64_t
fired(int v)
{
	uint64_t	n;

	if (read(kvm.irqfd[v].fd, &n, sizeof(n)) != sizeof(n))
		return (0);
	return (n);
}

/* --- the guest's accesses --- */

static uint64_t
ecam(uint32_t reg)
{
	return (PCI_ECAM_BASE | (uint64_t)SLOT << 15 | reg);
}

static uint32_t
cfg_rd(uint32_t reg, uint32_t len)
{
	uint8_t		data[4];
	uint32_t	v = 0;

	if (pci_mmio(&vm, ecam(reg), len, data, 0) != 1)
		errx(1, "config read 0x%x not the bus's", reg);
	memcpy(&v, data, len);
	return (v);
}

static void
cfg_wr(uint32_t reg, uint32_t len, uint32_t v)
{
	uint8_t	data[4];

	memcpy(data, &v, sizeof(data));
	if (pci_mmio(&vm, ecam(reg), len, data, 1) != 1)
		errx(1, "config write 0x%x not the bus's", reg);
}

static uint32_t
mm_rd(uint64_t addr, uint32_t len)
{
	uint8_t		data[8];
	uint32_t	v = 0;

	memset(data, 0x77, sizeof(data));
	if (pci_mmio(&vm, addr, len, data, 0) != 1)
		errx(1, "read 0x%llx not the bus's", (unsigned long long)addr);
	memcpy(&v, data, len > 4 ? 4 : len);
	return (v);
}

static void
mm_wr(uint64_t addr, uint32_t len, uint32_t v)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (pci_mmio(&vm, addr, len, data, 1) != 1)
		errx(1, "write 0x%llx not the bus's", (unsigned long long)addr);
}

/* The common configuration's field at off, at its own width. */
static uint32_t
com_rd(uint64_t off, uint32_t len)
{
	return (mm_rd(bar0 + VPCI_COMMON + off, len));
}

static void
com_wr(uint64_t off, uint32_t len, uint32_t v)
{
	mm_wr(bar0 + VPCI_COMMON + off, len, v);
}

static void
notify(void)
{
	mm_wr(bar0 + VPCI_NOTIFY, 2, 0);
}

static void
command(uint32_t v)
{
	cfg_wr(PCI_COMMAND, 2, v);
}

/* --- guest memory, as the driver lays it out --- */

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

static uint32_t
ld32(uint64_t addr)
{
	return (__atomic_load_n((uint32_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

static void
desc_set(uint16_t i, uint64_t addr, uint32_t len, uint16_t flags,
    uint16_t next)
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

/* The used element for the answer n (0 the first since bring-up). */
static uint32_t
used_len(uint16_t n)
{
	return (ld32(Q_USED + VRING_USED_ELEM(n % QNUM) +
	    offsetof(struct vring_used_elem, len)));
}

/* len bytes at addr all c. */
static int
all(uint64_t addr, uint32_t len, uint8_t c)
{
	uint32_t	i;

	for (i = 0; i < len; i++)
		if (gpa(addr)[i] != c)
			return (0);
	return (1);
}

/* --- bring-up, as Linux's driver does it --- */

/* The MSI-X table's entry v, as Linux writes it, then unmasked. */
static void
entry(int v)
{
	uint64_t	e = bar2 + (uint64_t)v * PCI_MSIX_ENTRY_SIZE;

	mm_wr(e + PCI_MSIX_ENTRY_LOWER_ADDR, 4, GOOD_LO(v));
	mm_wr(e + PCI_MSIX_ENTRY_UPPER_ADDR, 4, 0);
	mm_wr(e + PCI_MSIX_ENTRY_DATA, 4, GOOD_DATA(v));
	mm_wr(e + PCI_MSIX_ENTRY_VECTOR_CTRL, 4, 0);
}

/* The MSI-X capability's offset, by the list. */
static uint32_t
msix_cap(void)
{
	uint32_t	at;
	int		n;

	at = cfg_rd(PCI_CAPABILITY_LIST, 1);
	for (n = 0; at != 0 && n < 16; n++, at = cfg_rd(at + 1, 1))
		if (cfg_rd(at, 1) == PCI_CAP_ID_MSIX)
			return (at);
	return (0);
}

/*
 * The driver's whole dance: decode and bus master on, reset, the
 * features, MSI-X with cfg and qv as the configuration's and the queue's
 * vectors, the queue, DRIVER_OK.  The ring zeroed first.
 */
static void
bring_up(uint16_t cfg, uint16_t qv)
{
	uint32_t	ctl = msix_cap() + PCI_MSIX_FLAGS;

	memset(gpa(Q_DESC), 0, 0x1000);
	avail_idx = 0;
	command(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, 0);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, VIRTIO_S_ACKNOWLEDGE |
	    VIRTIO_S_DRIVER);
	com_wr(VIRTIO_PCI_COMMON_GFSELECT, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_GF, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
	com_wr(VIRTIO_PCI_COMMON_GF, 4, VF_VERSION_1);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, VIRTIO_S_ACKNOWLEDGE |
	    VIRTIO_S_DRIVER | VIRTIO_S_FEATURES_OK);
	cfg_wr(ctl, 2, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
	cfg_wr(ctl, 2, PCI_MSIX_FLAGS_ENABLE);
	com_wr(VIRTIO_PCI_COMMON_MSIX, 2, cfg);
	com_wr(VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
	com_wr(VIRTIO_PCI_COMMON_Q_SIZE, 2, QNUM);
	com_wr(VIRTIO_PCI_COMMON_Q_DESCLO, 4, (uint32_t)Q_DESC);
	com_wr(VIRTIO_PCI_COMMON_Q_DESCHI, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_Q_AVAILLO, 4, (uint32_t)Q_AVAIL);
	com_wr(VIRTIO_PCI_COMMON_Q_AVAILHI, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_Q_USEDLO, 4, (uint32_t)Q_USED);
	com_wr(VIRTIO_PCI_COMMON_Q_USEDHI, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_Q_MSIX, 2, qv);
	entry(0);
	entry(1);
	com_wr(VIRTIO_PCI_COMMON_Q_ENABLE, 2, 1);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, STATUS_LIVE);
	(void)fired(0);
	(void)fired(1);
}

/* One writable buffer of len bytes at BUF as the next chain, notified. */
static uint16_t
one(uint32_t len)
{
	uint16_t	u = used_idx();

	memset(gpa(BUF), SENTINEL, 2 * 8192);
	desc_set(0, BUF, len, DESC_F_WRITE, 0);
	avail_push(0);
	notify();
	return (u);
}

/* --- the tests --- */

static void
test_function(void)
{
	uint32_t	at, type, seen = 0, mult = 0;
	int		n, ok = 1;

	printf("the function\n");
	tally_check(cfg_rd(PCI_VENDOR_ID, 2) == 0x1af4 &&
	    cfg_rd(PCI_DEVICE_ID, 2) == 0x1044 &&
	    cfg_rd(PCI_REVISION_ID, 1) == 1 &&
	    cfg_rd(PCI_SUBSYSTEM_VENDOR_ID, 2) == 0x1af4 &&
	    cfg_rd(PCI_SUBSYSTEM_ID, 2) == 4 &&
	    (cfg_rd(PCI_CLASS_REVISION, 4) >> 8) == 0x00ff00 &&
	    cfg_rd(PCI_INTERRUPT_PIN, 1) == 0,
	    "ids: 1af4:1044, revision 1, subsystem 1af4:0004, class 00ff00, "
	    "no pin");
	tally_check(bar0 == PCI_MEM32_BASE &&
	    bar2 == PCI_MEM32_BASE + VPCI_BAR_SIZE,
	    "BARs: 0 and 2 placed in the 32-bit window, in order");
	command(0);			/* sized as Linux does, decode off */
	cfg_wr(PCI_BASE_ADDRESS_0, 4, 0xffffffff);
	cfg_wr(PCI_BASE_ADDRESS_2, 4, 0xffffffff);
	tally_check(cfg_rd(PCI_BASE_ADDRESS_0,
	    4) == (uint32_t)~(VPCI_BAR_SIZE - 1) &&
	    cfg_rd(PCI_BASE_ADDRESS_2, 4) == (uint32_t)~(PCI_MSIX_BAR - 1) &&
	    cfg_rd(PCI_BASE_ADDRESS_1, 4) == 0,
	    "BARs: 16 KiB and 4 KiB, 32-bit, and no other");
	cfg_wr(PCI_BASE_ADDRESS_0, 4, (uint32_t)bar0);
	cfg_wr(PCI_BASE_ADDRESS_2, 4, (uint32_t)bar2);
	command(PCI_COMMAND_MEMORY);

	at = cfg_rd(PCI_CAPABILITY_LIST, 1);
	tally_check((cfg_rd(PCI_STATUS, 2) & PCI_STATUS_CAP_LIST) && at == 0x40,
	    "caps: the list from 0x40");
	for (n = 0; n < 3; n++, at = cfg_rd(at + PCI_CAP_LIST_NEXT, 1)) {
		if (at == 0 || (at & 3) != 0 ||
		    cfg_rd(at, 1) != PCI_CAP_ID_VNDR ||
		    cfg_rd(at + VIRTIO_PCI_CAP_BAR, 1) != 0) {
			ok = 0;
			break;
		}
		type = cfg_rd(at + VIRTIO_PCI_CAP_CFG_TYPE, 1);
		seen |= 1U << type;
		switch (type) {
		case VIRTIO_PCI_CAP_COMMON_CFG:
			ok = ok && n == 0 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_LEN, 1) == 16 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_OFFSET, 4) == 0 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_LENGTH, 4) == 0x38;
			break;
		case VIRTIO_PCI_CAP_NOTIFY_CFG:
			mult = cfg_rd(at + VIRTIO_PCI_NOTIFY_CAP_MULT, 4);
			ok = ok && n == 1 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_LEN, 1) == 20 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_OFFSET, 4) == 0x3000 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_LENGTH, 4) == 4;
			break;
		case VIRTIO_PCI_CAP_ISR_CFG:
			ok = ok && n == 2 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_OFFSET, 4) == 0x1000 &&
			    cfg_rd(at + VIRTIO_PCI_CAP_LENGTH, 4) == 1;
			break;
		default:
			ok = 0;
		}
	}
	tally_check(ok && mult == 4 &&
	    seen == (1U << VIRTIO_PCI_CAP_COMMON_CFG |
	    1U << VIRTIO_PCI_CAP_NOTIFY_CFG | 1U << VIRTIO_PCI_CAP_ISR_CFG),
	    "caps: common at 0x0, notify at 0x3000 (multiplier 4), ISR at "
	    "0x1000, all in BAR 0");
	tally_check(at != 0 && at == msix_cap() &&
	    cfg_rd(at + PCI_CAP_LIST_NEXT, 1) == 0 &&
	    cfg_rd(at + PCI_MSIX_FLAGS, 2) == VPCI_NVEC - 1 &&
	    cfg_rd(at + PCI_MSIX_TABLE, 4) == VPCI_MSIX_BAR &&
	    cfg_rd(at + PCI_MSIX_PBA, 4) == (PCI_MSIX_PBA_OFF | VPCI_MSIX_BAR),
	    "caps: then MSI-X, last, two vectors, the table and PBA in BAR 2");
	cfg_wr(0x40 + VIRTIO_PCI_CAP_OFFSET, 4, 0x2000);
	tally_check(cfg_rd(0x40 + VIRTIO_PCI_CAP_OFFSET, 4) == 0,
	    "caps: read-only");
	tally_check(kvm.nirqfd == VPCI_NVEC && kvm.commits == 0,
	    "vectors: an irqfd each, nothing routed yet");
}

static void
test_features(void)
{
	uint32_t	st = VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER;

	printf("features\n");
	command(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	com_wr(VIRTIO_PCI_COMMON_DFSELECT, 4, 0);
	tally_check(com_rd(VIRTIO_PCI_COMMON_DF, 4) == 0,
	    "offered: no low bit");
	com_wr(VIRTIO_PCI_COMMON_DFSELECT, 4, 1);
	tally_check(com_rd(VIRTIO_PCI_COMMON_DF, 4) == VF_VERSION_1,
	    "offered: VERSION_1");
	com_wr(VIRTIO_PCI_COMMON_DFSELECT, 4, 2);
	tally_check(com_rd(VIRTIO_PCI_COMMON_DF, 4) == 0,
	    "offered: nothing above");
	tally_check(com_rd(VIRTIO_PCI_COMMON_NUMQ, 2) == 1, "one queue");

	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, 0);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, st);
	com_wr(VIRTIO_PCI_COMMON_GFSELECT, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_GF, 4, 1U << 5);
	com_wr(VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
	com_wr(VIRTIO_PCI_COMMON_GF, 4, VF_VERSION_1);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, st | VIRTIO_S_FEATURES_OK);
	tally_check(com_rd(VIRTIO_PCI_COMMON_STATUS, 1) == st,
	    "accepted: a bit not offered, no FEATURES_OK");
	com_wr(VIRTIO_PCI_COMMON_GFSELECT, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_GF, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
	com_wr(VIRTIO_PCI_COMMON_GF, 4, 0);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, st | VIRTIO_S_FEATURES_OK);
	tally_check(com_rd(VIRTIO_PCI_COMMON_STATUS, 1) == st,
	    "accepted: no VERSION_1, no FEATURES_OK");
	com_wr(VIRTIO_PCI_COMMON_GF, 4, VF_VERSION_1);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, st | VIRTIO_S_FEATURES_OK);
	tally_check(com_rd(VIRTIO_PCI_COMMON_STATUS, 1) ==
	    (st | VIRTIO_S_FEATURES_OK),
	    "accepted: VERSION_1 alone, FEATURES_OK");
	tally_check(com_rd(VIRTIO_PCI_COMMON_STATUS, 2) == 0 &&
	    com_rd(VIRTIO_PCI_COMMON_GF, 2) == 0,
	    "a field at another width: 0");
	tally_check(mm_rd(bar0 + VPCI_ISR, 1) == 0, "the ISR: 0, no INTx");
}

static void
test_vectors(void)
{
	printf("the driver's vectors\n");
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, 0);
	tally_check(com_rd(VIRTIO_PCI_COMMON_MSIX, 2) == NOVEC &&
	    com_rd(VIRTIO_PCI_COMMON_Q_MSIX, 2) == NOVEC,
	    "after a reset: no vector chosen");
	com_wr(VIRTIO_PCI_COMMON_MSIX, 2, 1);
	com_wr(VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
	com_wr(VIRTIO_PCI_COMMON_Q_MSIX, 2, 0);
	tally_check(com_rd(VIRTIO_PCI_COMMON_MSIX, 2) == 1 &&
	    com_rd(VIRTIO_PCI_COMMON_Q_MSIX, 2) == 0,
	    "msix_config and queue_msix_vector read back");
	com_wr(VIRTIO_PCI_COMMON_MSIX, 2, 2);
	com_wr(VIRTIO_PCI_COMMON_Q_MSIX, 2, 2);
	tally_check(com_rd(VIRTIO_PCI_COMMON_MSIX, 2) == NOVEC &&
	    com_rd(VIRTIO_PCI_COMMON_Q_MSIX, 2) == NOVEC,
	    "a number at the table's size: 0xffff, refused");
	com_wr(VIRTIO_PCI_COMMON_Q_MSIX, 2, 1);
	com_wr(VIRTIO_PCI_COMMON_Q_SELECT, 2, 1);
	tally_check(com_rd(VIRTIO_PCI_COMMON_Q_MSIX, 2) == NOVEC &&
	    com_rd(VIRTIO_PCI_COMMON_Q_SIZE, 2) == 0,
	    "a queue past the one: no size, no vector");
	com_wr(VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
	tally_check(com_rd(VIRTIO_PCI_COMMON_Q_SIZE, 2) == QNUM,
	    "the queue's size: 64");
}

static void
test_serve(void)
{
	uint16_t	u;

	printf("requests\n");
	bring_up(0, 1);
	u = one(4096);
	tally_check(used_idx() == (uint16_t)(u + 1) && used_len(u) == 4096 &&
	    all(BUF, 4096, RANDOM) && gpa(BUF)[4096] == SENTINEL,
	    "a chain of 4096 bytes: filled whole, its length said");
	tally_check(fired(1) == 1 && fired(0) == 0,
	    "a vector each: the queue's fired once, msix_config's not "
	    "(no configuration interrupt exists)");
	u = one(8192);
	tally_check(used_idx() == (uint16_t)(u + 1) && used_len(u) == 4096 &&
	    all(BUF, 4096, RANDOM) && all(BUF + 4096, 4096, SENTINEL),
	    "a chain of 8192: filled to 4096, that length said");
	tally_check(fired(1) == 1, "and fired once");

	rnd.short_max = 100;
	u = one(4096);
	tally_check(used_len(u) == 4096 && all(BUF, 4096, RANDOM),
	    "getrandom short: the chain filled whole all the same");
	rnd.short_max = 0;
	rnd.eintr = 1;
	rnd.calls = 0;
	rnd.fails = 0;
	u = one(4096);
	tally_check(rnd.fails > 0 && used_len(u) == 4096 && all(BUF, 4096,
	    RANDOM),
	    "getrandom EINTR: called again, the chain filled whole");
	rnd.eintr = 0;
	(void)fired(1);

	bring_up(0, 0);
	u = one(512);
	tally_check(used_idx() == (uint16_t)(u + 1) && used_len(u) == 512 &&
	    fired(0) == 1 && fired(1) == 0,
	    "one vector shared: the queue fires it, once");
	bring_up(0, NOVEC);
	u = one(512);
	tally_check(used_idx() == (uint16_t)(u + 1) && fired(0) == 0 &&
	    fired(1) == 0, "the queue's 0xffff: answered, nothing fired");
	tally_check(halts == 0, "nothing hostile so far");
}

static void
test_master(void)
{
	uint16_t	u;

	printf("Bus Master Enable\n");
	bring_up(0, 1);
	command(PCI_COMMAND_MEMORY);
	u = one(4096);
	tally_check(used_idx() == u && all(BUF, 8192, SENTINEL) &&
	    fired(1) == 0,
	    "cleared, a chain notified: nothing written, nothing fired");
	tally_check(com_rd(VIRTIO_PCI_COMMON_STATUS, 1) == STATUS_LIVE &&
	    com_rd(VIRTIO_PCI_COMMON_Q_ENABLE, 2) == 1 &&
	    com_rd(VIRTIO_PCI_COMMON_Q_MSIX, 2) == 1,
	    "cleared: not a reset, the queue and status kept");
	command(PCI_COMMAND_MEMORY);
	tally_check(used_idx() == u,
	    "a write that leaves it clear serves nothing");
	command(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	tally_check(used_idx() == (uint16_t)(u + 1) && used_len(u) == 4096 &&
	    all(BUF, 4096, RANDOM) && fired(1) == 1,
	    "set again: the held chain served, fired once");
	command(PCI_COMMAND_MEMORY);
	command(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
	tally_check(used_idx() == (uint16_t)(u + 1) && fired(1) == 0,
	    "set again with nothing held: nothing");
}

static void
test_reset(void)
{
	uint16_t	u;

	printf("reset\n");
	bring_up(0, 1);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, 0);
	tally_check(com_rd(VIRTIO_PCI_COMMON_STATUS, 1) == 0 &&
	    com_rd(VIRTIO_PCI_COMMON_Q_ENABLE, 2) == 0 &&
	    com_rd(VIRTIO_PCI_COMMON_Q_DESCLO, 4) == 0 &&
	    com_rd(VIRTIO_PCI_COMMON_Q_SIZE, 2) == QNUM &&
	    com_rd(VIRTIO_PCI_COMMON_Q_MSIX, 2) == NOVEC,
	    "status 0: the queue dropped, its size the most again");
	u = one(4096);
	tally_check(used_idx() == u && all(BUF, 4096, SENTINEL) &&
	    fired(1) == 0,
	    "status 0: a notify serves nothing");
}

static void
test_hostile(void)
{
	uint16_t	u;

	printf("hostile\n");
	bring_up(0, 1);
	memset(gpa(BUF), SENTINEL, 8192);
	u = used_idx();
	desc_set(0, BUF, 16, DESC_F_NEXT, 1);
	desc_set(1, BUF + 4096, 4096, DESC_F_WRITE, 0);
	avail_push(0);
	notify();
	tally_check(halts == 1 && halt_why == VMM_HALT_HOSTILE &&
	    used_idx() == u &&
	    all(BUF, 8192, SENTINEL) && fired(1) == 0 &&
	    (com_rd(VIRTIO_PCI_COMMON_STATUS, 1) & VIRTIO_S_NEEDS_RESET),
	    "a chain with a buffer to read: hostile, nothing written");
	bring_up(0, 1);
	u = used_idx();
	desc_set(0, RAM_SIZE - 100, 4096, DESC_F_WRITE, 0);
	avail_push(0);
	notify();
	tally_check(halts == 2 && halt_why == VMM_HALT_HOSTILE &&
	    used_idx() == u &&
	    fired(1) == 0, "a buffer outside RAM: hostile");
	bring_up(0, 1);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, 0);
	com_wr(VIRTIO_PCI_COMMON_STATUS, 1, VIRTIO_S_ACKNOWLEDGE);
	com_wr(VIRTIO_PCI_COMMON_Q_SIZE, 2, QNUM);
	com_wr(VIRTIO_PCI_COMMON_Q_DESCLO, 4, (uint32_t)Q_DESC + 1);
	com_wr(VIRTIO_PCI_COMMON_Q_ENABLE, 2, 1);
	tally_check(halts == 3 && com_rd(VIRTIO_PCI_COMMON_Q_ENABLE, 2) == 0,
	    "a ring misaligned at enable: hostile, the queue not enabled");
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
	long	 pg = sysconf(_SC_PAGESIZE);
	uint8_t	*map;

	tally_unplanned();
	(void)signal(SIGSEGV, fatal_handler);
	(void)signal(SIGBUS, fatal_handler);
	(void)signal(SIGALRM, fatal_handler);
	(void)alarm(WATCHDOG_S);

	map = mmap(NULL, RAM_SIZE + 2 * (size_t)pg, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		err(1, "mmap ram");
	if (mprotect(map + pg, RAM_SIZE, PROT_READ | PROT_WRITE) != 0)
		err(1, "mprotect ram");
	vm.ram = map + pg;
	vm.ram_size = RAM_SIZE;
	vm.vm_fd = -1;
	vm.mem64_end = PCI_MEM64_END;

	printf("--- test_vrng ---\n");
	if (vrng_start(&vm) != 0)
		errx(1, "the entropy device was refused");
	bar0 = cfg_rd(PCI_BASE_ADDRESS_0, 4) & PCI_BASE_ADDRESS_MEM_MASK;
	bar2 = cfg_rd(PCI_BASE_ADDRESS_2, 4) & PCI_BASE_ADDRESS_MEM_MASK;
	command(PCI_COMMAND_MEMORY);

	test_function();
	test_features();
	test_vectors();
	test_serve();
	test_master();
	test_reset();
	test_hostile();
	tally_check(pci_msix() == 1, "the filter gets the route rule");
	pci_stop();

	return (tally_done());
}
