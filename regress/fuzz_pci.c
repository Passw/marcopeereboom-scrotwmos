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
 * fuzz_pci -- libFuzzer harness for the PCI bus's config space and BARs
 * (vmm/pci.c; doc/design-vm-pci.md): a run of config and BAR
 * accesses on a bus of two fake functions and a virtio one, made through
 * pci_mmio as the guest's MMIO exits make them.  A: 00:01.0, with more
 * functions; a 4 KiB, a 1 MiB, a 64 MiB 64-bit prefetchable and a 16 KiB
 * 64-bit BAR.  B: 00:01.1; a 128 MiB 64-bit, a 4 KiB, a 2 MiB 64-bit and
 * an 8 KiB BAR.  Between them every BAR register is a BAR's, and the
 * last, 0x24, is both a 64-bit BAR's high half and a 32-bit BAR.  V:
 * 00:03.0, the virtio-pci transport (vmm/virtio_pci.c) with a device of
 * the harness's own on it, below.
 *
 * An input is a byte that names the guest's address width, as KVM's
 * leaf 0x80000008 gives it -- 0 39 bits, 1 46 bits, 2 38
 * bits, 3 36 bits and no 64-bit window, modulo 4 -- then a run of
 * records, each one access, on a bus started afresh:
 *
 *	u8	op	bit 0: a write; bit 1: the address the anchor's,
 *			plus delta, else the ECAM's, at devfn and reg;
 *			bit 2: the value the anchor's, plus delta, else
 *			value; bit 3: that value's high word; bit 4:
 *			a vector fired, the rest ignored (MSI-X, below);
 *			bit 5: value stored in guest RAM at delta, the
 *			rest ignored (V, below)
 *	u8	len	1 + len % 8 bytes
 *	u8	anchor	anchor % NANCHOR: a BAR's address as config space
 *			holds it now (A's six registers, B's, then P's), or a
 *			fixed one: a window's ends, the ECAM's, the
 *			console's MMIO base, where RAM must end, the pixel
 *			window, the host-visible region, the LAPIC, 0;
 *			then V's BAR 0 and BAR 2
 *	u8	devfn	the ECAM's function
 *	u16	reg	the ECAM's register, reg % 4096
 *	s32	delta
 *	u64	value
 *
 * The anchors let a short input place a BAR over another's, across a
 * window's end, or between the windows, which a random 32-bit value
 * would seldom do.
 *
 * The harness keeps its own model of each function's config space: what
 * the VMM wrote, read back once after pci_add, and a mask of the bits
 * the design says the guest may write (the command's Memory Space, Bus
 * Master and INTx Disable; the cache line size, latency timer and
 * interrupt line; each BAR's address bits at and above its size).  A
 * config access is checked against it: 1, 2 or 4 bytes aligned to a
 * function reads the model and writes it through the mask, anything else
 * reads all ones and changes nothing.  From the model alone, as the
 * design's rule says, it builds the decode table: a BAR a candidate with
 * Memory Space Enable set and whole in its window (a 32-bit BAR the
 * 32-bit window, a 64-bit BAR either), decoded when it overlaps no other
 * candidate.  The windows are the design's map in numbers of the
 * harness's own, not vmm.h's, so a wrong constant pci.c builds with is a
 * difference too.
 *
 * After each record the bus must agree with the model.  Each function's
 * header, the 64 bytes that hold every register the guest may write, is
 * read back and must be the model's; a write anywhere else must change
 * nothing, which a read of it checks.  The decode table is hidden in
 * pci.c, so the harness reads it as the guest would: a 4-byte read at
 * each BAR's first and last word, and just before and just past it, at
 * the address config space holds; and after a config write that moved a
 * BAR, the same at the address it held before.  The bus's table is built
 * from config space, so each of its entries starts and ends at a BAR's
 * address as config space holds it, or held it before a write that
 * failed to build the table again; these points find any difference:
 * each must reach the function and BAR the model names, at the offset it
 * names, or nothing.  The model's table has no two entries over each
 * other and each whole in its window by its making; it must also lie
 * over no fixed range, as the VMM names them -- RAM, the virtio-mmio
 * pages, the ECAM's room, the APICs, KVM's TSS pages, the pixel window,
 * the host-visible region.  The record's own access must do what the
 * model says: a BAR access of 1, 2, 4 or 8 bytes inside a decoded BAR
 * reaches its function at its offset; one of another width or across the
 * BAR's end reads all ones and reaches nothing; an address no BAR
 * decodes is not the bus's.  Anything else is a bug, and BUG says what
 * before abort(), on a copy of stderr that -close_fd_mask=2, which
 * quiets pci.c's lines, leaves open.
 *
 * MSI-X: A has 3 vectors, their table and PBA in its BAR 0; B 65, in its
 * BAR 2, so its PBA takes two words.  The bus serves those BARs itself,
 * and the harness models them: each vector's entry and mask, the PBA,
 * and the entry last checked at a commit, as the design's rules say.  A
 * table or PBA access of 4 or 8 bytes, aligned, inside one reads the
 * model; any other reads all ones and changes nothing; a write to an
 * entry's address or data changes the model alone; an unmask, or a
 * config write that sets Enable or clears the Function Mask, arms each
 * vector it makes deliverable: a commit if its entry is not the one
 * last checked and is on the allowlist or had a route, then its PBA bit
 * fired.  A record with op bit 4 fires a vector, anchor % its count, of
 * the function devfn % 2, as the device would: nothing without Bus
 * Master Enable or with MSI-X off, the PBA bit while masked, its
 * eventfd while routed.  The fake KVM checks each table the bus sends:
 * KVM_CREATE_IRQCHIP's 40 entries first, as KVM makes them, then MSI
 * routes alone, each on a GSI of 24 to 279 that only one has, each on
 * the harness's own allowlist.  After each record the bus's commits are
 * the model's in number, the last table routes what the model routes,
 * and each vector's eventfd holds the fires the model delivered.
 *
 * V: the transport's function as vpci_add registers it, its three
 * vendor capabilities read-only before MSI-X's, which the model follows
 * to where it moved; 2 vectors in BAR 2.  BAR 0 reaches the transport's
 * parser: the common configuration at every offset and width, the
 * notify, the ISR.  Its device walks the ring through virtqueue.c, as
 * the entropy device does, in a guest RAM of RAM_SIZE bytes the records
 * of bit 5 write, and fills each buffer; the transport fires the queue's
 * vector, which the model then fires.  After each record: the device
 * ran only with the bus's Bus Master Enable mirror set, which is the
 * model's; each buffer it was handed lies inside guest RAM, and RAM is
 * a heap block of its own, so a write past it is the address checker's;
 * msix_config and the queue's vector are each 0, 1 or 0xffff.  A ring
 * that lies halts the guest as hostile, which is no bug; any other halt
 * is.  V sits at 00:03.0, past P.
 *
 * P: a device passed through (vmm/vfio.c; doc/design-vm-vfio.md),
 * which vfio_start puts at 00:02.0 from a fake VFIO of the
 * harness's: the device's config space in a memfd its descriptor reads
 * and writes, with a pin, power management, PCI Express with FLR,
 * MSI-X of 4 vectors, its table and PBA in the middle of BAR 0, and a
 * maskable 64-bit MSI of 4; BAR 0 of 64 KiB, BAR 2 of 1 MiB,
 * prefetchable 64-bit, both mapped, and a port BAR.  The model holds the
 * guest's view as the design gives it: PCI Express at 0x40, its Device
 * Control writable but the FLR bit, and Device Control 2; then the
 * VMM's MSI and MSI-X, whose table and PBA in BAR 0 are the bus's, the
 * rest of their pages the device's; the port BAR none.  P's vectors are
 * the device's to fire, so the model fires none, and its PBA and MSI's
 * pending bits read 0; a vector it makes deliverable is committed as a
 * fake's is, and has its irqfd while it stays deliverable.  MSI takes
 * the vectors its Enable asks for, the data's low bits each one's
 * number.  The fake VFIO takes one kind of interrupt on at a time, the
 * kind on off before another, and the fake KVM an irqfd on a GSI with
 * none, on the eventfd it first had, off only when on; the budget's
 * sleep is cut short, as a signal would, so a run's changes go on.
 * After each record the device's config space in the memfd is as it was
 * set up but for its command register, which holds the device's own
 * bits and the model's Memory Space Enable, Bus Master Enable and INTx
 * Disable: no other config write reaches the device, and its table and
 * PBA stay as they were: no table write reaches them.  Each of P's
 * vectors has its irqfd exactly while the model has it deliverable;
 * VFIO has the model's mode on, MSI-X, MSI or INTx, with its vectors'
 * eventfds, and INTx's irqfd is on in INTx alone.
 * The fake KVM's memslots are the model's: each piece of P's mapped
 * BARs, around the table's and the PBA's pages, at the address the
 * model decodes it at, while it decodes it, and nothing else; a memslot
 * made over one that exists, or one taken that does not, is a bug.
 */

#define _GNU_SOURCE	/* memfd_create */

#include "vmm/pci.h"
#include "vmm/acpi.h"
#include "vmm/virtio_pci.h"

#include <linux/vfio.h>

#include <sys/eventfd.h>
#include <sys/mman.h>

#include <sys/ioctl.h>
#include <sys/syscall.h>

#include <linux/pci_regs.h>

#include <err.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NFAKE		2	/* A and B */
#define PFN		NFAKE	/* P, after them */
#define VFN		(NFAKE + 1)	/* V, the model's last */
#define NFN		(NFAKE + 2)
#define NBARFN		(NFAKE + 1)	/* the functions whose BARs anchor */
#define REC		18
#define OP_WRITE	0x01
#define OP_ANCHOR	0x02
#define OP_VANCHOR	0x04
#define OP_HIGH		0x08
#define OP_FIRE		0x10
#define OP_RAM		0x20
#define NFIXED		12	/* the fixed anchors */
#define NANCHOR		(NBARFN * PCI_BAR_MAX + NFIXED + 2)
#define CFG_OWN		256	/* what a function of the VMM's own fills */
#define BAR_REG(i)	(PCI_BASE_ADDRESS_0 + 4 * (i))

/*
 * MSI-X as the design gives it: the capability, first in a list with
 * none of the function's own, the table, the PBA.
 */
#define NVEC_MAX	65
#define NMSI_MAX	4	/* P's plain MSI */
#define MSIX_CAP	0x40
#define MSIX_CTL(m)	((m)->xcap + 2)
#define MSIX_ENABLE	0x8000
#define MSIX_MASKALL	0x4000
#define PBA_OFF		0x800
#define ROUTES		(40 + 256)

/*
 * V as the design gives it: 00:02.0, the entropy device's id, a queue of
 * 64; the vendor capabilities' lengths and types (common, notify, ISR)
 * and where each puts its structure in BAR 0; the guest's RAM.
 */
#define V_DEV		3
#define V_QMAX		64
#define V_NCAP		3
#define V_NSEGS		V_QMAX
#define V_FILL		0xc3
#define NOVEC		0xffff
#define RAM_SIZE	0x10000
#define NOWED		4

static const uint8_t	vcap_len[V_NCAP] = { 16, 20, 16 };
static const uint8_t	vcap_type[V_NCAP] = { 1, 2, 3 };
static const uint32_t	vcap_off[V_NCAP] = { 0x0000, 0x3000, 0x1000 };

/* The windows as the design's map gives them. */
#define MAP32_BASE	0xe1000000ULL
#define MAP32_END	0xfec00000ULL
#define MAP64_BASE	(64ULL << 30)
#define MAP64_END	(512ULL << 30)

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_pci: %s\n", (s));			\
	abort();							\
} while (0)

int	LLVMFuzzerInitialize(int *, char ***);
int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

/*
 * KVM's leaf 0x80000008, EAX -- 39 bits, 46 bits, 38 bits, 36 bits -- and
 * where the design's 64-bit window ends for each, 0 for none.
 */
static const struct {
	uint32_t	eax;
	uint64_t	end;
} widths[] = {
	{ 0x00273027, MAP64_END },
	{ 0x002e302e, MAP64_END },
	{ 0x00260026, 256ULL << 30 },
	{ 0x00240024, 0 }
};

/* Ranges no BAR may cover, as the VMM names them: base, size. */
static const uint64_t	fixed[][2] = {
	{ 0, VCON_MMIO_BASE },
	{ VCON_MMIO_BASE, VGPU_MMIO_BASE + VGPU_MMIO_SIZE - VCON_MMIO_BASE },
	{ PCI_ECAM_BASE, PCI_ECAM_ROOM },
	{ IOAPIC_ADDR, 0x1000 },
	{ LAPIC_ADDR, 0x1000 },
	{ VMM_TSS_ADDR, VMM_TSS_SIZE },
	{ VMM_FB_BASE, BUS_SHM_REGION_SIZE },
	{ VGPU_HV_BASE, VGPU_HV_SIZE },
};

static struct vm	vm;
static int		tag[NFN];
static int		errfd = STDERR_FILENO;	/* stderr, kept open */
static const char	*forcebug;	/* SWM_FUZZ_BUG: BUG on each input */

/*
 * A vector as the model holds it: its entry and vector control, the
 * GSI, the entry last checked at a commit and whether it was routed,
 * the fires its eventfd owes since the harness last read it, and the
 * eventfd.
 */
struct mvec {
	uint32_t	tab[4];
	uint32_t	gsi;
	int		checked;
	int		routed;
	uint32_t	lo;
	uint32_t	hi;
	uint32_t	data;
	uint64_t	due;
	int		efd;
};

/* The model of each function: its BARs, config space and mask, MSI-X. */
static struct mfn {
	uint8_t		 devfn;
	struct pci_bar	 bar[PCI_BAR_MAX];
	uint8_t		 cfg[PCI_CFG_SIZE];
	uint8_t		 wmask[PCI_CFG_SIZE];
	struct pci_fn	*fn;		/* the bus's handle */
	int		 passed;	/* P: irqfds while deliverable */
	int		 nvec;
	int		 xbar;		/* the table's BAR, the PBA's too */
	uint64_t	 xtab;		/* the table's offset in it */
	uint64_t	 xpba;		/* and the PBA's */
	uint32_t	 xcap;		/* the MSI-X capability */
	uint64_t	 pba[2];
	struct mvec	 v[NVEC_MAX];
	int		 nmsi;		/* P's plain MSI, 0: none */
	uint32_t	 mcap;		/* its capability */
	int		 msi_n;		/* the vectors its Enable took */
	struct mvec	 mv[NMSI_MAX];
} mfn[NFN];

/*
 * What the fake KVM was told: each vector GSI's irqfd now and the
 * eventfd its first had; and the commits the model makes.
 */
static struct {
	int				fd[256];	/* GSI 24 on, -1 */
	int				first[256];	/* its first's */
	int				commits;
	uint32_t			nr;
	struct kvm_irq_routing_entry	e[ROUTES];
} kvm;
static int	mcommits;

/* A decoded BAR, the model's. */
struct ent {
	int		fn;
	int		bar;
	uint64_t	base;
	uint64_t	size;
};

static struct ent	mdec[NFN * PCI_BAR_MAX];
static int		nmdec;

/* The last BAR access a fake served. */
static struct {
	uint64_t	n;
	void		*arg;
	int		bar;
	uint64_t	off;
	uint32_t	len;
	int		is_write;
} last;

/* What a fake's read answers: its function and BAR in every byte. */
static uint8_t
fill(int fn, int bar)
{
	return ((uint8_t)(0x80 | fn << 4 | bar));
}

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
		memset(data, fill((int *)arg - tag, bar), len);
}

static struct pci_func
fake(int fn)
{
	struct pci_func	f;

	memset(&f, 0, sizeof(f));
	f.dev = 1;
	f.fn = (uint8_t)fn;
	f.vendor = 0x1af4;
	f.device = (uint16_t)(0x10f0 + fn);
	f.subvendor = 0x1af4;
	f.subdevice = 1;
	f.class = 0xff0000;
	f.io = fake_io;
	f.arg = &tag[fn];
	if (fn == 0) {
		f.multi = 1;
		f.bar[0].size = 0x1000;
		f.nvec = 3;
		f.msix_bar = 0;
		f.bar[1].size = 1ULL << 20;
		f.bar[2].size = 64ULL << 20;
		f.bar[2].is64 = 1;
		f.bar[2].prefetch = 1;
		f.bar[4].size = 0x4000;
		f.bar[4].is64 = 1;
	} else {
		f.bar[0].size = 128ULL << 20;
		f.bar[0].is64 = 1;
		f.bar[2].size = 0x1000;
		f.nvec = NVEC_MAX;
		f.msix_bar = 2;
		f.bar[3].size = 2ULL << 20;
		f.bar[3].is64 = 1;
		f.bar[5].size = 0x2000;
	}
	return (f);
}

/*
 * The allowlist, the design's, in the harness's own words: the address
 * in the LAPIC's 1 MiB, its high word 0, no bit 0, 1 or 4, no extended
 * destination; the data fixed or lowest priority, edge, a vector of
 * 0x10 to 0xfe.
 */
static int
allowed(uint32_t lo, uint32_t hi, uint32_t data)
{
	uint32_t	mode = (data >> 8) & 7, vec = data & 0xff;

	if (lo < 0xfee00000U || lo > 0xfeefffffU || hi != 0)
		return (0);
	if ((lo & 0x13) != 0 || ((lo >> 5) & 0x7f) != 0)
		return (0);
	return ((mode == 0 || mode == 1) && !(data & (1U << 15)) &&
	    vec >= 0x10 && vec <= 0xfe);
}

/*
 * A table the bus sent: KVM's own 40 first, as arch/x86/kvm/irq.c makes
 * them (GSIs 0 to 15 to the IOAPIC and the PIC, 16 to 23 to the IOAPIC),
 * then MSI routes, one a GSI of 24 to 279, each on the allowlist.
 */
static void
table_check(const struct kvm_irq_routing *r)
{
	const struct kvm_irq_routing_entry	*e = r->entries;
	uint32_t				 g, i, j;
	int					 n = 0;

	if (r->nr < 40 || r->nr > ROUTES || r->flags != 0)
		BUG("a route table of the wrong size");
	for (g = 0; g < 24; g++) {
		if (e[n].gsi != g || e[n].type != KVM_IRQ_ROUTING_IRQCHIP ||
		    e[n].flags != 0 ||
		    e[n].u.irqchip.irqchip != KVM_IRQCHIP_IOAPIC ||
		    e[n].u.irqchip.pin != g)
			BUG("KVM's IOAPIC routes not first");
		n++;
		if (g >= 16)
			continue;
		if (e[n].gsi != g || e[n].type != KVM_IRQ_ROUTING_IRQCHIP ||
		    e[n].flags != 0 || e[n].u.irqchip.irqchip != (g < 8 ?
		    KVM_IRQCHIP_PIC_MASTER : KVM_IRQCHIP_PIC_SLAVE) ||
		    e[n].u.irqchip.pin != g % 8)
			BUG("KVM's PIC routes not first");
		n++;
	}
	for (i = 40; i < r->nr; i++) {
		if (e[i].type != KVM_IRQ_ROUTING_MSI || e[i].flags != 0 ||
		    e[i].gsi < 24 || e[i].gsi >= 24 + 256)
			BUG("a route not an MSI on a GSI of 24 to 279");
		if (!allowed(e[i].u.msi.address_lo, e[i].u.msi.address_hi,
		    e[i].u.msi.data))
			BUG("a route off the allowlist sent");
		for (j = 40; j < i; j++)
			if (e[j].gsi == e[i].gsi)
				BUG("two routes on one GSI");
	}
}

/*
 * P's device, the fake VFIO's: its descriptor, a memfd holding its
 * config space at P_CFG_OFF and its BARs from P_BAR_OFF; the container
 * and the group; its config space as set up; the fake KVM's memslots,
 * which only P's BARs make; its INTx irqfd; VFIO's interrupt kind on,
 * with its eventfds.
 */
#define P_ADDR		"0000:01:00.0"
#define P_CMD		PCI_COMMAND_SERR	/* the device's own bits */
#define P_FWD		(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | \
			 PCI_COMMAND_INTX_DISABLE)
#define P_CFG_OFF	0x10000ULL
#define P_BAR_OFF(i)	((uint64_t)((i) + 1) << 32)
#define P_EXP		0x50		/* its PCI Express capability */
#define P_GUEST_EXP	0x40		/* and the guest's */
#define P_NPIECE	4		/* BAR 0's three, BAR 2's one */
#define P_MSIX		0x90		/* its MSI-X capability */
#define P_MSI		0xa0		/* and its MSI's */
#define P_NMSIX		4		/* MSI-X's vectors, */
#define P_NMSI		NMSI_MAX	/* MSI's */
#define P_TAB		0x2000		/* the table, in BAR 0 */
#define P_PBA		0x8000		/* and the PBA */

static const struct pci_range	p_piece[P_NPIECE] = {
	{ 0, 0x2000 }, { 0x3000, 0x5000 }, { 0x9000, 0x7000 }, { 0, 1 << 20 }
};
static const int		p_piece_bar[P_NPIECE] = { 0, 0, 0, 2 };

static struct {
	int		 dev;
	int		 container, group;
	uint8_t		 cfg[PCI_CFG_SIZE];
	struct {
		uint64_t	gpa;
		uint64_t	size;
	}		 slot[PCI_SLOT_END];
	int		 nslot;
	int		 intx;		/* INTx's irqfd on */
	int		 kind;		/* VFIO's index on, -1 none */
	int		 nkefd;		/* and its eventfds */
	int32_t		 kefd[P_NMSIX];
} pk = { .dev = -1, .container = -1, .group = -1 };

/* The fake KVM's memslots: made over none, taken only when made. */
static int
fake_slot(const struct kvm_userspace_memory_region *r)
{
	uint32_t	i;

	if (r->slot < PCI_SLOT_BASE || r->slot >= PCI_SLOT_END)
		BUG("a memslot outside the BARs' numbers");
	if (r->memory_size == 0) {
		if (pk.slot[r->slot].size == 0)
			BUG("a memslot taken that was not made");
		pk.slot[r->slot].size = 0;
		pk.nslot--;
		return (0);
	}
	if (pk.slot[r->slot].size != 0)
		BUG("a memslot made over one that is there");
	for (i = PCI_SLOT_BASE; i < PCI_SLOT_END; i++)
		if (pk.slot[i].size != 0 && r->guest_phys_addr <
		    pk.slot[i].gpa + pk.slot[i].size && pk.slot[i].gpa <
		    r->guest_phys_addr + r->memory_size)
			BUG("two memslots over each other");
	pk.slot[r->slot].gpa = r->guest_phys_addr;
	pk.slot[r->slot].size = r->memory_size;
	pk.nslot++;
	return (0);
}

/*
 * VFIO_DEVICE_SET_IRQS as VFIO takes it (vfio_pci_intrs.c): INTx, MSI or
 * MSI-X on with eventfds, the index's count at most, one kind at a time;
 * the kind that is on off, with no data and a count of 0; INTx's unmask
 * while INTx is on; the error and request indexes' one eventfd each.
 */
static int
fake_irqs(const struct vfio_irq_set *s)
{
	uint32_t	action = s->flags & VFIO_IRQ_SET_ACTION_TYPE_MASK;
	uint32_t	data = s->flags & VFIO_IRQ_SET_DATA_TYPE_MASK;
	uint32_t	max;

	if (s->index == VFIO_PCI_ERR_IRQ_INDEX ||
	    s->index == VFIO_PCI_REQ_IRQ_INDEX) {
		if (action != VFIO_IRQ_SET_ACTION_TRIGGER || s->count != 1 ||
		    data != VFIO_IRQ_SET_DATA_EVENTFD)
			BUG("a signal VFIO refuses");
		return (0);
	}
	if (s->index > VFIO_PCI_MSIX_IRQ_INDEX)
		BUG("an interrupt index P does not have");
	if (action == VFIO_IRQ_SET_ACTION_UNMASK) {
		if (s->index != VFIO_PCI_INTX_IRQ_INDEX ||
		    pk.kind != VFIO_PCI_INTX_IRQ_INDEX || s->count != 1 ||
		    data != VFIO_IRQ_SET_DATA_EVENTFD)
			BUG("INTx's unmask while INTx is not on");
		return (0);
	}
	if (action != VFIO_IRQ_SET_ACTION_TRIGGER)
		BUG("an interrupt action vfio.c does not take");
	if (data == VFIO_IRQ_SET_DATA_NONE && s->count == 0) {
		if (pk.kind != (int)s->index)
			BUG("an interrupt kind put off that is not on");
		pk.kind = -1;
		pk.nkefd = 0;
		return (0);
	}
	max = s->index == VFIO_PCI_MSIX_IRQ_INDEX ? P_NMSIX :
	    s->index == VFIO_PCI_MSI_IRQ_INDEX ? P_NMSI : 1;
	if (data != VFIO_IRQ_SET_DATA_EVENTFD || s->start != 0 ||
	    s->count < 1 || s->count > max)
		BUG("an interrupt trigger VFIO refuses");
	if (pk.kind != -1)
		BUG("a kind of interrupt on over one that is on");
	pk.kind = (int)s->index;
	pk.nkefd = (int)s->count;
	memcpy(pk.kefd, s->data, s->count * sizeof(pk.kefd[0]));
	return (0);
}

/* The fake VFIO: P's container, group and device, as vfio.c asks. */
static int
fake_vfio(int fd, unsigned long req, void *arg)
{
	struct vfio_iommu_type1_info			*info;
	struct vfio_iommu_type1_info_cap_iova_range	*r;
	struct vfio_device_info				*di;
	struct vfio_region_info				*ri;
	struct vfio_irq_info				*q;
	struct vfio_group_status			*gs;
	size_t						 need;

	switch (req) {
	case VFIO_GET_API_VERSION:
		return (VFIO_API_VERSION);
	case VFIO_CHECK_EXTENSION:
		return ((int)(uintptr_t)arg == VFIO_TYPE1v2_IOMMU);
	case VFIO_GROUP_GET_STATUS:
		gs = arg;
		gs->flags = VFIO_GROUP_FLAGS_VIABLE;
		return (0);
	case VFIO_GROUP_SET_CONTAINER:
	case VFIO_SET_IOMMU:
		return (0);
	case VFIO_GROUP_GET_DEVICE_FD:
		if (strcmp(arg, P_ADDR) != 0)
			BUG("a device that is not P's");
		return (pk.dev);
	}
	if (fd == pk.container && req == VFIO_IOMMU_GET_INFO) {
		info = arg;
		need = sizeof(*info) + sizeof(*r) + sizeof(r->iova_ranges[0]);
		info->flags = VFIO_IOMMU_INFO_PGSIZES | VFIO_IOMMU_INFO_CAPS;
		info->iova_pgsizes = 0x1000;
		if (info->argsz < need) {
			info->argsz = (uint32_t)need;
			info->cap_offset = 0;
			return (0);
		}
		info->cap_offset = sizeof(*info);
		r = (void *)((uint8_t *)info + sizeof(*info));
		memset(r, 0, sizeof(*r));
		r->header.id = VFIO_IOMMU_TYPE1_INFO_CAP_IOVA_RANGE;
		r->nr_iovas = 1;
		r->iova_ranges[0].end = 0xfedfffffULL;
		return (0);
	}
	if (fd == pk.container && req == VFIO_IOMMU_MAP_DMA)
		return (0);
	if (fd != pk.dev)
		BUG("a VFIO request on no descriptor of P's");
	switch (req) {
	case VFIO_DEVICE_GET_INFO:
		di = arg;
		di->flags = VFIO_DEVICE_FLAGS_PCI | VFIO_DEVICE_FLAGS_RESET;
		di->num_regions = VFIO_PCI_NUM_REGIONS;
		di->num_irqs = VFIO_PCI_NUM_IRQS;
		return (0);
	case VFIO_DEVICE_GET_REGION_INFO:
		ri = arg;
		ri->flags = VFIO_REGION_INFO_FLAG_READ |
		    VFIO_REGION_INFO_FLAG_WRITE;
		ri->offset = P_BAR_OFF(ri->index);
		ri->size = 0;
		if (ri->index == VFIO_PCI_CONFIG_REGION_INDEX) {
			ri->offset = P_CFG_OFF;
			ri->size = PCI_CFG_SIZE;
		} else if (ri->index == 0 || ri->index == 2) {
			ri->size = ri->index == 0 ? 64 << 10 : 1 << 20;
			ri->flags |= VFIO_REGION_INFO_FLAG_MMAP;
		} else if (ri->index == 4)
			ri->size = 32;
		return (0);
	case VFIO_DEVICE_GET_IRQ_INFO:
		q = arg;
		q->flags = VFIO_IRQ_INFO_EVENTFD;
		q->count = q->index == VFIO_PCI_MSIX_IRQ_INDEX ? P_NMSIX :
		    q->index == VFIO_PCI_MSI_IRQ_INDEX ? P_NMSI : 1;
		return (0);
	case VFIO_DEVICE_RESET:
		return (0);
	case VFIO_DEVICE_SET_IRQS:
		return (fake_irqs(arg));
	}
	BUG("a VFIO request vfio.c does not make");
}

/*
 * The fake KVM and VFIO: routing, irqfds and memslots, each checked.  An
 * irqfd is put on a vector's GSI only when it has none, always with the
 * eventfd it first had, and taken off only when on; INTx's, with its
 * resample, likewise on GSI 16.
 */
int
ioctl(int fd, unsigned long req, ...)
{
	struct kvm_irqfd	*q;
	struct kvm_irq_routing	*r;
	struct kvm_create_device *cd;
	va_list			 ap;
	void			*arg;
	uint32_t		 g;
	int			 efd;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (_IOC_TYPE(req) == VFIO_TYPE)
		return (fake_vfio(fd, req, arg));
	if (_IOC_TYPE(req) != KVMIO)
		return ((int)syscall(SYS_ioctl, fd, req, arg));
	switch (req) {
	case KVM_CHECK_EXTENSION:
		return (1);
	case KVM_CREATE_DEVICE:
		cd = arg;
		if ((efd = eventfd(0, EFD_CLOEXEC)) == -1)
			err(1, "eventfd");
		cd->fd = (uint32_t)efd;
		return (0);
	case KVM_SET_DEVICE_ATTR:
		return (0);
	case KVM_SET_USER_MEMORY_REGION:
		return (fake_slot(arg));
	case KVM_IRQFD:
		q = arg;
		if (q->flags == KVM_IRQFD_FLAG_RESAMPLE ||
		    (q->flags == KVM_IRQFD_FLAG_DEASSIGN &&
		    q->gsi == PCI_INTX_BASE)) {
			if (q->gsi != PCI_INTX_BASE)
				BUG("an INTx irqfd not P's, on GSI 16");
			if (pk.intx == (q->flags == KVM_IRQFD_FLAG_RESAMPLE))
				BUG("INTx's irqfd put on twice, or taken off "
				    "when off");
			pk.intx = q->flags == KVM_IRQFD_FLAG_RESAMPLE;
			return (0);
		}
		g = q->gsi - 24;
		if (q->gsi < 24 || g >= 256 ||
		    (q->flags & ~(uint32_t)KVM_IRQFD_FLAG_DEASSIGN) != 0)
			BUG("an irqfd off the vectors' GSIs");
		if (q->flags == KVM_IRQFD_FLAG_DEASSIGN) {
			if (kvm.fd[g] != (int)q->fd)
				BUG("an irqfd taken off that is not on");
			kvm.fd[g] = -1;
			return (0);
		}
		if (kvm.fd[g] != -1)
			BUG("an irqfd put on twice");
		if (kvm.first[g] != -1 && kvm.first[g] != (int)q->fd)
			BUG("a GSI's irqfd on another eventfd");
		kvm.fd[g] = kvm.first[g] = (int)q->fd;
		return (0);
	case KVM_SET_GSI_ROUTING:
		r = arg;
		table_check(r);
		kvm.commits++;
		kvm.nr = r->nr;
		memcpy(kvm.e, r->entries, r->nr * sizeof(kvm.e[0]));
		return (0);
	}
	BUG("a KVM request the bus does not make");
}

/*
 * kvm.c's: a ring that lies halts the guest as hostile (vq_wedge); no
 * other halt, when KVM takes every table.
 */
void
vm_halt(struct vm *v, int why)
{
	(void)v;
	if (why != VMM_HALT_HOSTILE)
		BUG("the VM halted");
}

/*
 * V: the transport, its device the harness's, and the queue's vectors
 * the transport fired in the record now, which the model fires once it
 * has the record's config write.
 */
static struct vpci	vt;
static struct vq_seg	vsegs[V_NSEGS];
static uint16_t		owed[NOWED];
static int		nowed;

/*
 * V's device, as the entropy device serves: one ring's worth a pass,
 * each chain's buffers device-writable, filled, the length said in the
 * used ring, then the queue's vector.  Only with Bus Master Enable set,
 * and only inside guest RAM.
 */
static void
vserve(struct vm *v, struct vpci *t)
{
	struct vq	*q = &t->q;
	uint32_t	 k, n, i, len;
	uint16_t	 head;
	int		 rv, irq = 0;

	if (!pci_master(t->fn))
		BUG("V served without Bus Master Enable");
	for (k = 0; k < q->num && vq_live(q, t->status); k++) {
		rv = vq_peek(v, q, &head);
		if (rv < 0)
			vpci_wedge(v, t, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(v, q, head, vsegs, V_NSEGS, &n) != 0) {
			vpci_wedge(v, t, "descriptor chain");
			break;
		}
		for (i = 0; i < n && vsegs[i].write; i++)
			;
		if (i < n) {
			vpci_wedge(v, t, "readable buffer");
			break;
		}
		for (i = 0, len = 0; i < n; i++) {
			if (vsegs[i].p < v->ram || vsegs[i].len >
			    v->ram_size - (size_t)(vsegs[i].p - v->ram))
				BUG("a buffer outside guest RAM");
			memset(vsegs[i].p, V_FILL, vsegs[i].len);
			len += vsegs[i].len;
		}
		rv = vq_used(v, q, head, len);
		if (rv < 0) {
			vpci_wedge(v, t, "used ring");
			break;
		}
		irq |= rv;
	}
	if (!irq)
		return;
	vpci_fire(t);
	if (t->queue_vec != NOVEC) {
		if (nowed == NOWED)
			BUG("V fired past what a record can");
		owed[nowed++] = t->queue_vec;
	}
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static uint16_t
get16(const uint8_t *p, uint32_t off)
{
	uint16_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

/* Enable set and the Function Mask clear, in the model's config space. */
static int
mon(const struct mfn *m)
{
	return ((get16(m->cfg, MSIX_CTL(m)) & (MSIX_ENABLE | MSIX_MASKALL)) ==
	    MSIX_ENABLE);
}

static int
mdeliverable(const struct mfn *m, int v)
{
	return (mon(m) && !(m->v[v].tab[3] & 1));
}

/*
 * P's MSI vector i deliverable: Enable set, MSI-X's not, one of the
 * vectors Enable took, unmasked.
 */
static int
mmsi_deliverable(const struct mfn *m, int i)
{
	return (m->nmsi != 0 &&
	    (get16(m->cfg, m->mcap + PCI_MSI_FLAGS) & PCI_MSI_FLAGS_ENABLE) &&
	    !(get16(m->cfg, MSIX_CTL(m)) & MSIX_ENABLE) && i < m->msi_n &&
	    !(get32(m->cfg, m->mcap + PCI_MSI_MASK_64) >> i & 1));
}

/* Vector v raised, as the design says the device's fire goes. */
static void
mfire(struct mfn *m, int v)
{
	if (!(m->cfg[PCI_COMMAND] & PCI_COMMAND_MASTER) ||
	    !(get16(m->cfg, MSIX_CTL(m)) & MSIX_ENABLE))
		return;
	if (!mdeliverable(m, v)) {
		m->pba[v / 64] |= 1ULL << (v % 64);
		return;
	}
	if (m->v[v].routed)
		m->v[v].due++;
}

/*
 * A vector e has become deliverable with the entry lo, hi, data: a
 * commit when it is not the one last checked and either passes or takes
 * a route out.
 */
static void
mcommit(struct mvec *e, uint32_t lo, uint32_t hi, uint32_t data)
{
	int	ok;

	if (e->checked && e->lo == lo && e->hi == hi && e->data == data)
		return;
	ok = allowed(lo, hi, data);
	if (ok || e->routed)
		mcommits++;
	e->checked = 1;
	e->routed = ok;
	e->lo = lo;
	e->hi = hi;
	e->data = data;
}

/*
 * MSI-X's vector v has become deliverable: its commit; then, but for
 * P's, whose vectors the device fires, its PBA bit fired.
 */
static void
marm(struct mfn *m, int v)
{
	struct mvec	*e = &m->v[v];

	mcommit(e, e->tab[0], e->tab[1], e->tab[2]);
	if (!m->passed && m->pba[v / 64] & 1ULL << (v % 64)) {
		m->pba[v / 64] &= ~(1ULL << (v % 64));
		mfire(m, v);
	}
}

/*
 * P's MSI vector i has become deliverable: its commit, the capability's
 * address and its data with the vector's number in the bits Enable
 * gave the device.
 */
static void
msi_marm(struct mfn *m, int i)
{
	uint32_t	data;

	data = get16(m->cfg, m->mcap + PCI_MSI_DATA_64);
	data = (data & ~(uint32_t)(m->msi_n - 1)) | (uint32_t)i;
	mcommit(&m->mv[i], get32(m->cfg, m->mcap + PCI_MSI_ADDRESS_LO),
	    get32(m->cfg, m->mcap + PCI_MSI_ADDRESS_HI), data);
}

static uint64_t
tab_len(const struct mfn *m)
{
	return ((uint64_t)m->nvec * 16);
}

static uint64_t
pba_len(const struct mfn *m)
{
	return ((uint64_t)(m->nvec + 63) / 64 * 8);
}

/*
 * An access at off, len bytes, in the table's BAR, that the bus serves
 * as MSI-X's: a fake's or V's anywhere in it; P's where it touches the
 * table or the PBA, the rest the device's.
 */
static int
mhit(const struct mfn *m, uint64_t off, uint32_t len)
{
	return (!m->passed || (off < m->xtab + tab_len(m) &&
	    m->xtab < off + len) || (off < m->xpba + pba_len(m) &&
	    m->xpba < off + len));
}

/*
 * An access at off in the table's BAR, the bus's answer in got: 4 or 8
 * bytes, aligned, inside the table or the PBA, as the model says; else
 * all ones and nothing changed.
 */
static void
msix_access(struct mfn *m, uint64_t off, uint32_t len, const uint8_t *data,
    const uint8_t *got, int is_write)
{
	uint64_t	t;
	uint32_t	val, k;
	int		v, was, in_tab, in_pba;

	in_tab = off >= m->xtab && off - m->xtab + len <= tab_len(m);
	in_pba = off >= m->xpba && off - m->xpba + len <= pba_len(m);
	if ((len != 4 && len != 8) || (off & (len - 1)) != 0 ||
	    (!in_tab && !in_pba)) {
		for (k = 0; !is_write && k < len; k++)
			if (got[k] != 0xff)
				BUG("a bad table access not all ones");
		return;
	}
	if (!is_write) {
		t = off - m->xtab;
		if (memcmp(got, !in_tab ? (uint8_t *)m->pba + off - m->xpba :
		    (uint8_t *)m->v[t / 16].tab + t % 16, len) != 0)
			BUG("a table or PBA read not the model's");
		return;
	}
	if (!in_tab)
		return;
	for (k = 0; k < len; k += 4) {
		t = off - m->xtab + k;
		v = (int)(t / 16);
		memcpy(&val, data + k, sizeof(val));
		if (t % 16 != 12) {
			m->v[v].tab[t % 16 / 4] = val;
			continue;
		}
		was = mdeliverable(m, v);
		m->v[v].tab[3] = val & 1;
		if (!was && mdeliverable(m, v))
			marm(m, v);
	}
}

/*
 * A vector after a record: its eventfd holding what the model delivered,
 * P's none, the device's to write; routed, in the last table with its
 * entry, counted in routed.
 */
static void
check_vec(struct mvec *e, uint32_t *routed)
{
	uint64_t	n = 0;
	uint32_t	i;

	if (e->efd != -1 && read(e->efd, &n, sizeof(n)) != sizeof(n))
		n = 0;
	if (n != e->due)
		BUG("a vector's eventfd not what the model delivered");
	e->due = 0;
	if (!e->routed)
		return;
	(*routed)++;
	for (i = 40; i < kvm.nr; i++)
		if (kvm.e[i].gsi == e->gsi)
			break;
	if (i == kvm.nr || kvm.e[i].u.msi.address_lo != e->lo ||
	    kvm.e[i].u.msi.address_hi != e->hi ||
	    kvm.e[i].u.msi.data != e->data)
		BUG("a routed vector not in the last table");
}

/*
 * After each record: the bus's commits the model's, the last table's
 * routes the model's, and each eventfd holding what the model delivered.
 */
static void
check_msix(void)
{
	struct mfn	*m;
	uint32_t	 routed = 0;
	int		 f, v;

	if (kvm.commits != mcommits)
		BUG("the commits not the model's");
	for (f = 0; f < NFN; f++) {
		m = &mfn[f];
		for (v = 0; v < m->nvec; v++)
			check_vec(&m->v[v], &routed);
		for (v = 0; v < m->nmsi; v++)
			check_vec(&m->mv[v], &routed);
	}
	if (kvm.commits != 0 && kvm.nr != 40 + routed)
		BUG("the last table routes what the model does not");
}

/* A BAR's address in the model's config space. */
static uint64_t
mbase(const struct mfn *m, int i)
{
	uint64_t	base;

	base = get32(m->cfg, BAR_REG(i)) & PCI_BASE_ADDRESS_MEM_MASK;
	if (m->bar[i].is64)
		base |= (uint64_t)get32(m->cfg, BAR_REG(i + 1)) << 32;
	return (base);
}

/* base .. base + size whole inside lo .. end, with no wrap. */
static int
inside(uint64_t base, uint64_t size, uint64_t lo, uint64_t end)
{
	return (base >= lo && base <= end && size <= end - base);
}

static int
overlap(uint64_t a, uint64_t as, uint64_t b, uint64_t bs)
{
	return (a < b + bs && b < a + as);
}

/* Whole inside a window of the design's map. */
static int
in_window(uint64_t base, uint64_t size, int is64)
{
	if (inside(base, size, MAP32_BASE, MAP32_END))
		return (1);
	return (is64 && vm.mem64_end != 0 &&
	    inside(base, size, MAP64_BASE, vm.mem64_end));
}

/*
 * The model's decode table, from its config space alone: every
 * candidate, then those over no other.  A candidate lies whole inside a
 * window, so none wraps and the overlap test is exact.
 */
static void
model_decode(void)
{
	struct ent	 cand[NFN * PCI_BAR_MAX];
	struct mfn	*m;
	int		 n = 0, i, j, k;

	for (i = 0; i < NFN; i++) {
		m = &mfn[i];
		if (!(m->cfg[PCI_COMMAND] & PCI_COMMAND_MEMORY))
			continue;
		for (j = 0; j < PCI_BAR_MAX; j++) {
			if (m->bar[j].size == 0 ||
			    !in_window(mbase(m, j), m->bar[j].size,
			    m->bar[j].is64))
				continue;
			cand[n].fn = i;
			cand[n].bar = j;
			cand[n].base = mbase(m, j);
			cand[n].size = m->bar[j].size;
			n++;
		}
	}
	nmdec = 0;
	for (j = 0; j < n; j++) {
		for (k = 0; k < n; k++)
			if (k != j && overlap(cand[j].base, cand[j].size,
			    cand[k].base, cand[k].size))
				break;
		if (k == n)
			mdec[nmdec++] = cand[j];
	}
}

/* The model's decoded BAR that holds addr, or NULL. */
static const struct ent *
model_find(uint64_t addr)
{
	int	i;

	for (i = 0; i < nmdec; i++)
		if (addr >= mdec[i].base && addr - mdec[i].base < mdec[i].size)
			return (&mdec[i]);
	return (NULL);
}

static struct mfn *
model_fn(uint8_t devfn)
{
	int	i;

	for (i = 0; i < NFN; i++)
		if (mfn[i].devfn == devfn)
			return (&mfn[i]);
	return (NULL);
}

/*
 * V added afresh through vpci_add, as the entropy device adds itself
 * but at 00:03.0, after the fakes and P, so their BARs keep their
 * places; its BARs as the design gives them, into f.
 */
static struct pci_fn *
vadd(struct pci_func *f)
{
	memset(&vt, 0, sizeof(vt));
	vt.name = "fuzz-vpci";
	vt.slot = V_DEV;
	vt.id = 4;
	vt.queue_max = V_QMAX;
	vt.serve = vserve;
	if (vpci_add(&vm, &vt) != 0)
		return (NULL);
	memset(f, 0, sizeof(*f));
	f->dev = V_DEV;
	f->bar[0].size = 0x4000;
	f->bar[2].size = 0x1000;
	f->nvec = 2;
	f->msix_bar = 2;
	return (vt.fn);
}

/*
 * The capability list as the design gives it: a fake's MSI-X alone at
 * 0x40; V's three vendor capabilities from 0x40, each 4-byte aligned,
 * each its type's structure in BAR 0, then MSI-X's.  Where MSI-X's is,
 * or 0 if the list is not that.
 */
static uint32_t
caps(const struct mfn *m, int i)
{
	const uint8_t	*c;
	uint32_t	 at = MSIX_CAP, k;

	if (m->cfg[PCI_CAPABILITY_LIST] != MSIX_CAP ||
	    !(get16(m->cfg, PCI_STATUS) & PCI_STATUS_CAP_LIST))
		return (0);
	for (k = 0; i == VFN && k < V_NCAP; k++) {
		c = m->cfg + at;
		if (c[0] != PCI_CAP_ID_VNDR || c[2] != vcap_len[k] ||
		    c[3] != vcap_type[k] || c[4] != 0 ||
		    get32(c, 8) != vcap_off[k])
			return (0);
		at = (at + vcap_len[k] + 3) & ~3U;
		if (c[1] != at)
			return (0);
	}
	return (at);
}

static void
put16(uint8_t *p, uint32_t off, uint16_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

/*
 * P's device as the fake VFIO hands it over: its config space, as it
 * reads after the reset, into its memfd, with power management, PCI
 * Express, MSI-X and a maskable 64-bit MSI; then vfio_start, which puts
 * P on the bus at 00:02.0, its INTx on.  Into f, P's BARs and vectors as
 * the guest gets them.
 */
static void
pstart(struct pci_func *f)
{
	uint8_t	*c = pk.cfg;

	memset(c, 0, sizeof(pk.cfg));
	put16(c, PCI_VENDOR_ID, 0x10de);
	put16(c, PCI_DEVICE_ID, 0x28b8);
	put16(c, PCI_COMMAND, P_CMD);
	put16(c, PCI_STATUS, PCI_STATUS_CAP_LIST);
	put32(c, PCI_CLASS_REVISION, 0x030200a1);
	put32(c, PCI_BASE_ADDRESS_2, PCI_BASE_ADDRESS_MEM_TYPE_64 |
	    PCI_BASE_ADDRESS_MEM_PREFETCH);
	put32(c, PCI_BASE_ADDRESS_4, PCI_BASE_ADDRESS_SPACE_IO);
	c[PCI_CAPABILITY_LIST] = 0x40;
	c[PCI_INTERRUPT_PIN] = 1;
	c[0x40] = PCI_CAP_ID_PM;
	c[0x41] = P_EXP;
	c[P_EXP] = PCI_CAP_ID_EXP;
	c[P_EXP + 1] = P_MSIX;
	put16(c, P_EXP + PCI_EXP_FLAGS, 2 | PCI_EXP_TYPE_ENDPOINT << 4);
	put32(c, P_EXP + PCI_EXP_DEVCAP, 0x8fe1 | PCI_EXP_DEVCAP_FLR);
	put16(c, P_EXP + PCI_EXP_DEVCTL, 0x2810);
	put32(c, P_EXP + PCI_EXP_LNKCAP, 0x00411c43);
	c[P_MSIX] = PCI_CAP_ID_MSIX;
	c[P_MSIX + 1] = P_MSI;
	put16(c, P_MSIX + PCI_MSIX_FLAGS, P_NMSIX - 1);
	put32(c, P_MSIX + PCI_MSIX_TABLE, P_TAB);
	put32(c, P_MSIX + PCI_MSIX_PBA, P_PBA);
	c[P_MSI] = PCI_CAP_ID_MSI;
	put16(c, P_MSI + PCI_MSI_FLAGS, (uint16_t)(PCI_MSI_FLAGS_64BIT |
	    PCI_MSI_FLAGS_MASKBIT | __builtin_ctz(P_NMSI) << 1));
	if ((pk.dev = memfd_create("fuzz-p", MFD_CLOEXEC)) == -1 ||
	    ftruncate(pk.dev, (off_t)P_BAR_OFF(PCI_BAR_MAX)) != 0 ||
	    pwrite(pk.dev, c, sizeof(pk.cfg), (off_t)P_CFG_OFF) !=
	    (ssize_t)sizeof(pk.cfg))
		err(1, "P's memfd");
	if ((pk.container = eventfd(0, EFD_CLOEXEC)) == -1 ||
	    (pk.group = eventfd(0, EFD_CLOEXEC)) == -1)
		err(1, "eventfd");
	memset(pk.slot, 0, sizeof(pk.slot));
	pk.nslot = pk.intx = pk.nkefd = 0;
	pk.kind = -1;
	if (vfio_addrs(P_ADDR) != NULL ||
	    vfio_start(&vm, pk.container, pk.group, 0) != 0)
		BUG("vfio_start refused P");
	if (!pk.intx || pk.kind != VFIO_PCI_INTX_IRQ_INDEX)
		BUG("P's INTx not on after vfio_start");
	memset(f, 0, sizeof(*f));
	f->dev = 2;
	f->bar[0].size = 64 << 10;
	f->bar[2].size = 1 << 20;
	f->bar[2].is64 = 1;
	f->bar[2].prefetch = 1;
	f->nvec = P_NMSIX;
	f->msix_bar = 0;
	f->msi = P_NMSI;
}

/*
 * After each record: P's interrupts as the model has them.  Each vector
 * has its irqfd while deliverable, and only then; VFIO has the model's
 * mode on, MSI-X, MSI or INTx, with that many eventfds, each the one
 * its vector's irqfd was given; INTx's irqfd is on in INTx alone; and
 * no table or PBA write reached the device's own.
 */
static void
check_pirq(const struct mfn *m)
{
	uint8_t		 dev[P_NMSIX * 16 + 8];
	uint32_t	 g;
	int		 v, kind, n;

	for (v = 0; v < m->nvec; v++)
		if ((kvm.fd[m->v[v].gsi - 24] != -1) != mdeliverable(m, v))
			BUG("an irqfd of P's MSI-X not as the model has it");
	for (v = 0; v < m->nmsi; v++)
		if ((kvm.fd[m->mv[v].gsi - 24] != -1) != mmsi_deliverable(m, v))
			BUG("an irqfd of P's MSI not as the model has it");
	kind = VFIO_PCI_INTX_IRQ_INDEX;
	n = 1;
	if (get16(m->cfg, MSIX_CTL(m)) & MSIX_ENABLE) {
		kind = VFIO_PCI_MSIX_IRQ_INDEX;
		n = m->nvec;
	} else if (get16(m->cfg, m->mcap + PCI_MSI_FLAGS) &
	    PCI_MSI_FLAGS_ENABLE) {
		kind = VFIO_PCI_MSI_IRQ_INDEX;
		n = m->msi_n;
	}
	if (pk.kind != kind || pk.nkefd != n)
		BUG("VFIO's interrupts not the model's mode");
	if (pk.intx != (kind == VFIO_PCI_INTX_IRQ_INDEX))
		BUG("INTx's irqfd on outside INTx, or off in it");
	for (v = 0; kind != VFIO_PCI_INTX_IRQ_INDEX && v < n; v++) {
		g = (kind == VFIO_PCI_MSIX_IRQ_INDEX ? m->v[v].gsi :
		    m->mv[v].gsi) - 24;
		if (kvm.first[g] != -1 && kvm.first[g] != pk.kefd[v])
			BUG("VFIO's eventfd not its vector's irqfd's");
	}
	if (pread(pk.dev, dev, P_NMSIX * 16, (off_t)(P_BAR_OFF(0) + P_TAB)) !=
	    P_NMSIX * 16 || pread(pk.dev, dev + P_NMSIX * 16, 8,
	    (off_t)(P_BAR_OFF(0) + P_PBA)) != 8)
		err(1, "pread");
	for (v = 0; v < (int)sizeof(dev); v++)
		if (dev[v] != 0)
			BUG("a table or PBA write reached P's device");
}

/*
 * After each record: P's device as it was set up but for its command
 * register, which holds its own bits and the model's three; the
 * memslots each piece of P's decoded BARs, at the model's address; and
 * its interrupts.
 */
static void
check_p(void)
{
	const struct mfn	*m = &mfn[PFN];
	uint8_t			 cfg[PCI_CFG_SIZE];
	uint64_t		 gpa;
	uint32_t		 s;
	int			 i, k, n = 0;

	if (pread(pk.dev, cfg, sizeof(cfg), (off_t)P_CFG_OFF) !=
	    (ssize_t)sizeof(cfg))
		err(1, "pread");
	if (memcmp(cfg, pk.cfg, PCI_COMMAND) != 0 ||
	    memcmp(cfg + PCI_COMMAND + 2, pk.cfg + PCI_COMMAND + 2,
	    sizeof(cfg) - PCI_COMMAND - 2) != 0)
		BUG("a config write reached P's device past its command");
	if (get16(cfg, PCI_COMMAND) != (P_CMD | (get16(m->cfg, PCI_COMMAND) &
	    P_FWD)))
		BUG("P's device's command not the model's three bits");
	for (i = 0; i < nmdec; i++) {
		if (mdec[i].fn != PFN)
			continue;
		for (k = 0; k < P_NPIECE; k++) {
			if (p_piece_bar[k] != mdec[i].bar)
				continue;
			gpa = mdec[i].base + p_piece[k].off;
			for (s = PCI_SLOT_BASE; s < PCI_SLOT_END; s++)
				if (pk.slot[s].size == p_piece[k].len &&
				    pk.slot[s].gpa == gpa)
					break;
			if (s == PCI_SLOT_END)
				BUG("a piece of P's decoded BAR with no "
				    "memslot");
			n++;
		}
	}
	if (n != pk.nslot)
		BUG("a memslot where the model decodes no BAR of P's");
	check_pirq(m);
}

/*
 * P's capabilities as the design gives them: PCI Express at 0x40, a
 * root-complex integrated endpoint without FLR, its Device Control and
 * Device Control 2 the guest's to write but the FLR bit; then the VMM's
 * MSI, the device's four vectors, 64-bit and masking, Enable off, its
 * Enable, the vectors asked, the address, 16 bits of data and the four
 * mask bits the guest's; then the VMM's MSI-X, the device's four
 * vectors, the table and the PBA where the device has them; each
 * 4-byte aligned, after the one before.  Into the model's mask; its pin
 * INTA.
 */
static void
pcaps(struct mfn *m)
{
	const uint8_t	*c = m->cfg + P_GUEST_EXP;
	uint32_t	 mc, xc;

	mc = c[1];
	xc = m->cfg[mc + 1];
	if (m->cfg[PCI_CAPABILITY_LIST] != P_GUEST_EXP ||
	    c[0] != PCI_CAP_ID_EXP ||
	    (get16(c, PCI_EXP_FLAGS) & PCI_EXP_FLAGS_TYPE) >> 4 !=
	    PCI_EXP_TYPE_RC_END ||
	    (get32(c, PCI_EXP_DEVCAP) & PCI_EXP_DEVCAP_FLR) ||
	    get32(c, PCI_EXP_LNKCAP) != 0 ||
	    m->cfg[PCI_INTERRUPT_PIN] != 1)
		BUG("P's capabilities or pin not the design's");
	if (mc <= P_GUEST_EXP || (mc & 3) != 0 || xc < mc + 0x18 ||
	    (xc & 3) != 0 || xc + 12 > CFG_OWN ||
	    m->cfg[mc] != PCI_CAP_ID_MSI ||
	    get16(m->cfg, mc + PCI_MSI_FLAGS) != (PCI_MSI_FLAGS_64BIT |
	    PCI_MSI_FLAGS_MASKBIT | __builtin_ctz(P_NMSI) << 1) ||
	    m->cfg[xc] != PCI_CAP_ID_MSIX || m->cfg[xc + 1] != 0 ||
	    get16(m->cfg, xc + PCI_MSIX_FLAGS) != P_NMSIX - 1 ||
	    get32(m->cfg, xc + PCI_MSIX_TABLE) != P_TAB ||
	    get32(m->cfg, xc + PCI_MSIX_PBA) != P_PBA)
		BUG("P's MSI or MSI-X not the design's");
	m->mcap = mc;
	m->xcap = xc;
	put16(m->wmask, P_GUEST_EXP + PCI_EXP_DEVCTL,
	    (uint16_t)~PCI_EXP_DEVCTL_BCR_FLR);
	put16(m->wmask, P_GUEST_EXP + PCI_EXP_DEVCTL2, 0xffff);
	put16(m->wmask, mc + PCI_MSI_FLAGS, PCI_MSI_FLAGS_ENABLE |
	    PCI_MSI_FLAGS_QSIZE);
	put32(m->wmask, mc + PCI_MSI_ADDRESS_LO, 0xfffffffc);
	put32(m->wmask, mc + PCI_MSI_ADDRESS_HI, 0xffffffff);
	put16(m->wmask, mc + PCI_MSI_DATA_64, 0xffff);
	put32(m->wmask, mc + PCI_MSI_MASK_64, (1U << P_NMSI) - 1);
}

/*
 * The functions added, each header read back as the VMM wrote it -- a
 * function of the VMM's own fills only its first 256 bytes, the rest 0
 * -- and the mask of what the guest may write built from the design's
 * rules.  Each BAR placed by the VMM is aligned to its size, whole in its
 * window, and over no other.
 */
static void
model_init(void)
{
	struct pci_func	 f;
	struct mfn	*m;
	struct mvec	*e;
	uint64_t	 size, base;
	uint32_t	 reg;
	uint8_t		 data[4];
	int		 i, j, k, l, ngsi = 0;

	memset(&kvm, 0, sizeof(kvm));
	for (j = 0; j < 256; j++)
		kvm.fd[j] = kvm.first[j] = -1;
	mcommits = 0;
	nowed = 0;
	for (i = 0; i < NFN; i++) {
		m = &mfn[i];
		memset(m, 0, sizeof(*m));
		if (i < NFAKE) {
			f = fake(i);
			m->fn = pci_add(&vm, &f);
		} else if (i == PFN)
			pstart(&f);
		else
			m->fn = vadd(&f);
		if (m->fn == NULL && i != PFN)
			BUG("pci_add refused a function");
		m->nvec = f.nvec;
		m->xbar = f.msix_bar;
		m->xpba = PBA_OFF;
		if (i == PFN) {
			m->passed = 1;
			m->xtab = P_TAB;
			m->xpba = P_PBA;
			m->nmsi = f.msi;
		}
		/*
		 * The GSIs in the order the vectors were made, P's MSI
		 * before its MSI-X; an irqfd on each from pci_add but P's,
		 * which have none until they are deliverable.
		 */
		for (j = 0; j < m->nmsi + m->nvec; j++) {
			e = j < m->nmsi ? &m->mv[j] : &m->v[j - m->nmsi];
			e->tab[3] = 1;
			e->gsi = (uint32_t)(24 + ngsi);
			e->efd = kvm.fd[ngsi++];
			if ((e->efd == -1) != m->passed)
				BUG("a vector's irqfd not as pci_add makes it");
		}
		m->devfn = (uint8_t)(f.dev << 3 | f.fn);
		memcpy(m->bar, f.bar, sizeof(m->bar));
		for (reg = 0; reg < CFG_OWN; reg += 4) {
			if (pci_mmio(&vm, PCI_ECAM_BASE |
			    (uint64_t)m->devfn << 12 | reg, 4, data, 0) != 1)
				BUG("the ECAM not the bus's");
			memcpy(m->cfg + reg, data, 4);
		}
		if (i != PFN && (m->xcap = caps(m, i)) == 0)
			BUG("the capability list not the design's");
		if (i == PFN)
			pcaps(m);
		m->wmask[PCI_COMMAND] = PCI_COMMAND_MEMORY |
		    PCI_COMMAND_MASTER;
		m->wmask[PCI_COMMAND + 1] = PCI_COMMAND_INTX_DISABLE >> 8;
		m->wmask[PCI_CACHE_LINE_SIZE] = 0xff;
		m->wmask[PCI_LATENCY_TIMER] = 0xff;
		m->wmask[PCI_INTERRUPT_LINE] = 0xff;
		m->wmask[MSIX_CTL(m) + 1] = (MSIX_ENABLE | MSIX_MASKALL) >> 8;
		if (i != PFN && (m->cfg[m->xcap] != PCI_CAP_ID_MSIX ||
		    m->cfg[m->xcap + 1] != 0 ||
		    get16(m->cfg, MSIX_CTL(m)) != m->nvec - 1 ||
		    get32(m->cfg, m->xcap + 4) != (uint32_t)m->xbar ||
		    get32(m->cfg, m->xcap + 8) !=
		    (uint32_t)(PBA_OFF | m->xbar)))
			BUG("the MSI-X capability not the design's");
		for (j = 0; j < PCI_BAR_MAX; j++) {
			size = m->bar[j].size;
			if (size == 0)
				continue;
			put32(m->wmask, BAR_REG(j), (uint32_t)~(size - 1) &
			    PCI_BASE_ADDRESS_MEM_MASK);
			if (m->bar[j].is64)
				put32(m->wmask, BAR_REG(j + 1),
				    (uint32_t)(~(size - 1) >> 32));
			base = mbase(m, j);
			if ((base & (size - 1)) != 0 ||
			    !in_window(base, size, m->bar[j].is64))
				BUG("a BAR placed unaligned or outside a "
				    "window");
			if ((get32(m->cfg, BAR_REG(j)) &
			    ~PCI_BASE_ADDRESS_MEM_MASK) != ((m->bar[j].is64 ?
			    PCI_BASE_ADDRESS_MEM_TYPE_64 : 0) |
			    (m->bar[j].prefetch ?
			    PCI_BASE_ADDRESS_MEM_PREFETCH : 0)))
				BUG("a BAR's type bits not its own");
			for (k = 0; k <= i; k++)
				for (l = 0; l < PCI_BAR_MAX; l++)
					if ((k != i || l != j) &&
					    mfn[k].bar[l].size != 0 &&
					    overlap(base, size,
					    mbase(&mfn[k], l),
					    mfn[k].bar[l].size))
						BUG("two BARs placed over each "
						    "other");
		}
	}
	for (j = ngsi; j < 256; j++)
		if (kvm.fd[j] != -1)
			BUG("an irqfd on a GSI no vector has");
	model_decode();
}

/* An anchor's address, as config space and the VM hold it now. */
static uint64_t
anchor(uint8_t a)
{
	const uint64_t	fixed_anchor[] = {
		MAP32_BASE, MAP32_END, MAP64_BASE, vm.mem64_end, MAP64_END,
		PCI_ECAM_BASE, PCI_ECAM_BASE + PCI_ECAM_SIZE,
		VCON_MMIO_BASE, VMM_FB_BASE, VGPU_HV_BASE, LAPIC_ADDR, 0
	};
	struct mfn	*m;
	int		 i = a % NANCHOR;

	_Static_assert(sizeof(fixed_anchor) / sizeof(fixed_anchor[0]) ==
	    NFIXED, "an anchor each");
	if (i >= NBARFN * PCI_BAR_MAX + NFIXED)
		return (mbase(&mfn[VFN], i == NANCHOR - 1 ? 2 : 0));
	if (i >= NBARFN * PCI_BAR_MAX)
		return (fixed_anchor[i - NBARFN * PCI_BAR_MAX]);
	m = &mfn[i / PCI_BAR_MAX];
	i %= PCI_BAR_MAX;
	if (m->bar[i].size == 0)
		return (0);
	return (mbase(m, i));
}

static void	edges(uint64_t, uint64_t);

/* The queue's vectors V fired in this record, fired in the model now. */
static void
fire_owed(void)
{
	int	k;

	for (k = 0; k < nowed; k++)
		mfire(&mfn[VFN], owed[k]);
	nowed = 0;
}

/*
 * After each record: V's mirror of Bus Master Enable the model's, and
 * the driver's vector numbers each one of the table's or the refusal.
 */
static void
check_v(void)
{
	if (nowed != 0)
		BUG("a fire of V's the model did not take");
	if (pci_master(vt.fn) !=
	    !!(mfn[VFN].cfg[PCI_COMMAND] & PCI_COMMAND_MASTER))
		BUG("V's Bus Master Enable not the model's");
	if ((vt.queue_vec >= VPCI_NVEC && vt.queue_vec != NOVEC) ||
	    (vt.msix_config >= VPCI_NVEC && vt.msix_config != NOVEC))
		BUG("a vector number past the table kept");
}

/*
 * A config access through the ECAM at off: the bus's answer against the
 * model's; a write into the model through its mask, its decode table
 * built again, and the bus read where each BAR it moved was.
 */
static void
config(uint64_t off, uint32_t len, uint8_t *data, int is_write)
{
	struct mfn	*m;
	uint64_t	 old[PCI_BAR_MAX];
	uint8_t		 got[8], xwas[NVEC_MAX], mwas[NMSI_MAX];
	uint32_t	 reg = off & (PCI_CFG_SIZE - 1), k;
	uint16_t	 mf;
	int		 j, v, was;

	memcpy(got, data, sizeof(got));
	if (pci_mmio(&vm, PCI_ECAM_BASE + off, len, got, is_write) != 1)
		BUG("an ECAM access not the bus's");
	m = NULL;
	if ((len == 1 || len == 2 || len == 4) && (reg & (len - 1)) == 0)
		m = model_fn((uint8_t)(off >> 12));
	if (m == NULL) {
		for (k = 0; !is_write && k < len; k++)
			if (got[k] != 0xff)
				BUG("an empty slot or a bad access not all "
				    "ones");
		return;
	}
	if (!is_write) {
		if (memcmp(got, m->cfg + reg, len) != 0)
			BUG("a config read not the model's");
		return;
	}
	for (j = 0; j < PCI_BAR_MAX; j++)
		old[j] = mbase(m, j);
	for (v = 0; v < m->nvec; v++)
		xwas[v] = (uint8_t)mdeliverable(m, v);
	for (v = 0; v < m->nmsi; v++)
		mwas[v] = (uint8_t)mmsi_deliverable(m, v);
	was = m->nmsi != 0 &&
	    (get16(m->cfg, m->mcap + PCI_MSI_FLAGS) & PCI_MSI_FLAGS_ENABLE);
	for (k = 0; k < len; k++)
		m->cfg[reg + k] = (m->cfg[reg + k] & ~m->wmask[reg + k]) |
		    (data[k] & m->wmask[reg + k]);
	/* MSI's vectors are fixed at Enable: as many as asked, if offered. */
	if (m->nmsi != 0 && !was && ((mf = get16(m->cfg, m->mcap +
	    PCI_MSI_FLAGS)) & PCI_MSI_FLAGS_ENABLE)) {
		m->msi_n = 1 << ((mf & PCI_MSI_FLAGS_QSIZE) >> 4);
		if (m->msi_n > m->nmsi)
			m->msi_n = m->nmsi;
	}
	for (v = 0; v < m->nvec; v++)
		if (!xwas[v] && mdeliverable(m, v))
			marm(m, v);
	for (v = 0; v < m->nmsi; v++)
		if (!mwas[v] && mmsi_deliverable(m, v))
			msi_marm(m, v);
	fire_owed();
	model_decode();
	for (j = 0; j < PCI_BAR_MAX; j++)
		if (m->bar[j].size != 0 && mbase(m, j) != old[j])
			edges(old[j], m->bar[j].size);
}

/*
 * A BAR access at addr: what the model's table says, the bus did.  A
 * read the bus took fills data.
 */
static void
bar_access(uint64_t addr, uint32_t len, uint8_t *data, int is_write)
{
	const struct ent	*e;
	uint64_t		 n = last.n;
	uint32_t		 k;
	int			 r;

	e = model_find(addr);
	r = pci_mmio(&vm, addr, len, data, is_write);
	if (e == NULL) {
		if (r != 0 || last.n != n)
			BUG("an address no BAR decodes taken");
		return;
	}
	if (r != 1)
		BUG("a decoded BAR not the bus's");
	if ((len != 1 && len != 2 && len != 4 && len != 8) ||
	    len > e->size - (addr - e->base)) {
		if (last.n != n)
			BUG("a bad width or an access across the end served");
		for (k = 0; !is_write && k < len; k++)
			if (data[k] != 0xff)
				BUG("a refused BAR read not all ones");
		return;
	}
	if (e->bar == mfn[e->fn].xbar &&
	    mhit(&mfn[e->fn], addr - e->base, len)) {
		if (last.n != n)
			BUG("the MSI-X table's BAR reached its function");
		msix_access(&mfn[e->fn], addr - e->base, len, data, data,
		    is_write);
		return;
	}
	if (e->fn == PFN) {
		if (last.n != n)
			BUG("P's BAR reached a fake");
		return;
	}
	if (e->fn == VFN) {
		if (last.n != n)
			BUG("V's BAR 0 reached a fake");
		fire_owed();
		return;
	}
	if (last.n != n + 1 || last.arg != &tag[e->fn] ||
	    last.bar != e->bar || last.off != addr - e->base ||
	    last.len != len || last.is_write != is_write)
		BUG("a BAR access not served where the model decodes it");
	for (k = 0; !is_write && k < len; k++)
		if (data[k] != fill(e->fn, e->bar))
			BUG("a BAR read not the function's answer");
}

/* A 4-byte read at p, checked; the ECAM's own pages are config's. */
static void
probe(uint64_t p)
{
	uint8_t	data[8];

	if (p >= PCI_ECAM_BASE && p - PCI_ECAM_BASE < PCI_ECAM_SIZE)
		return;
	memset(data, 0, sizeof(data));
	bar_access(p, 4, data, 0);
}

/* A BAR at base read at its first and last word, and just before and past. */
static void
edges(uint64_t base, uint64_t size)
{
	uint64_t	end = base + size;

	if (base >= 4)
		probe(base - 4);
	probe(base);
	if (end > base) {
		probe(end - 4);
		probe(end);
	}
}

/*
 * The bus against the model: config space read back, the decode table
 * read at every BAR's edges, and what the model decodes held off the
 * fixed ranges.
 */
static void
check_table(void)
{
	struct mfn	*m;
	uint8_t		 data[8];
	uint32_t	 reg;
	size_t		 k;
	int		 i, j;

	memset(data, 0, sizeof(data));
	for (i = 0; i < NFN; i++) {
		m = &mfn[i];
		for (reg = 0; reg < PCI_STD_HEADER_SIZEOF; reg += 4)
			config((uint64_t)m->devfn << 12 | reg, 4, data, 0);
		for (j = 0; j < PCI_BAR_MAX; j++)
			if (m->bar[j].size != 0)
				edges(mbase(m, j), m->bar[j].size);
	}
	for (i = 0; i < nmdec; i++)
		for (k = 0; k < sizeof(fixed) / sizeof(fixed[0]); k++)
			if (overlap(mdec[i].base, mdec[i].size, fixed[k][0],
			    fixed[k][1]))
				BUG("a decoded BAR over a fixed range");
}

/*
 * The budget's sleep (pci.c, pay), on the monotonic clock to an absolute
 * time: cut short at once, as a signal would, so the exit goes on as the
 * model has it; a run makes P's changes far faster than 100 a second.
 * Any other sleep, libFuzzer's, is slept.
 */
int
clock_nanosleep(clockid_t clock, int flags, const struct timespec *t,
    struct timespec *rem)
{
	if (clock == CLOCK_MONOTONIC && flags == TIMER_ABSTIME)
		return (EINTR);
	if (syscall(SYS_clock_nanosleep, clock, flags, t, rem) != 0)
		return (errno);
	return (0);
}

/*
 * libFuzzer's -close_fd_mask=2 puts /dev/null over stderr once this
 * returns, to quiet pci.c's lines; BUG's go to a copy made first.
 */
int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
	(void)argc;
	(void)argv;
	if ((errfd = dup(STDERR_FILENO)) == -1)
		err(1, "dup");
	forcebug = getenv("SWM_FUZZ_BUG");
	return (0);
}

int
LLVMFuzzerTestOneInput(const uint8_t *in, size_t size)
{
	const uint8_t	*r;
	uint64_t	 addr, v;
	uint32_t	 len, delta;
	uint16_t	 reg;
	uint8_t		 data[8], op;
	struct mfn	*m;

	if (forcebug != NULL)
		BUG(forcebug);

	if (size < 1)
		return (0);
	vm.mem64_end = pci_mem64_end(widths[in[0] % 4].eax);
	if (vm.mem64_end != widths[in[0] % 4].end)
		BUG("the 64-bit window's end not the design's");
	if ((vm.ram = aligned_alloc(4096, RAM_SIZE)) == NULL)
		err(1, "aligned_alloc");
	memset(vm.ram, 0, RAM_SIZE);
	vm.ram_size = RAM_SIZE;
	model_init();
	check_table();
	check_msix();
	check_v();
	check_p();
	for (r = in + 1; r + REC <= in + size; r += REC) {
		op = r[0];
		if (op & OP_FIRE) {
			m = &mfn[r[3] % NFAKE];
			pci_msix_fire(m->fn, r[2] % m->nvec);
			mfire(m, r[2] % m->nvec);
			check_msix();
			check_p();
			continue;
		}
		len = 1 + r[1] % 8;
		memcpy(&reg, r + 4, sizeof(reg));
		memcpy(&delta, r + 6, sizeof(delta));
		memcpy(&v, r + 10, sizeof(v));
		if (op & OP_RAM) {
			memcpy(vm.ram + delta % (RAM_SIZE - sizeof(v) + 1), &v,
			    sizeof(v));
			continue;
		}
		if (op & OP_VANCHOR) {
			v = anchor(r[2]) + (uint64_t)(int64_t)(int32_t)delta;
			if (op & OP_HIGH)
				v >>= 32;
		}
		memcpy(data, &v, sizeof(data));
		if (op & OP_ANCHOR)
			addr = anchor(r[2]) +
			    (uint64_t)(int64_t)(int32_t)delta;
		else
			addr = PCI_ECAM_BASE | (uint64_t)r[3] << 12 |
			    (reg % PCI_CFG_SIZE);
		if (addr >= PCI_ECAM_BASE &&
		    addr - PCI_ECAM_BASE < PCI_ECAM_SIZE)
			config(addr - PCI_ECAM_BASE, len, data, op & OP_WRITE);
		else
			bar_access(addr, len, data, op & OP_WRITE);
		check_table();
		check_msix();
		check_v();
		check_p();
	}
	pci_stop();
	vfio_stop();		/* closes P's device, pk.dev */
	pk.dev = -1;
	(void)pthread_mutex_destroy(&vt.mtx);
	free(vm.ram);
	vm.ram = NULL;
	return (0);
}
