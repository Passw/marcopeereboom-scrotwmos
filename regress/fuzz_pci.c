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
 * accesses on a bus of two fake functions, made through pci_mmio as the
 * guest's MMIO exits make them.  A: 00:01.0, with more functions; a
 * 4 KiB, a 1 MiB, a 64 MiB 64-bit prefetchable and a 16 KiB 64-bit BAR.
 * B: 00:01.1; a 128 MiB 64-bit, a 4 KiB, a 2 MiB 64-bit and an 8 KiB
 * BAR.  Between them every BAR register is a BAR's, and the last, 0x24,
 * is both a 64-bit BAR's high half and a 32-bit BAR.
 *
 * An input is a byte that names the guest's address width, as KVM's
 * leaf 0x80000008 gives it -- 0 39 bits, 1 46 bits, 2 38
 * bits, 3 36 bits and no 64-bit window, modulo 4 -- then a run of
 * records, each one access, on a bus started afresh:
 *
 *	u8	op	bit 0: a write; bit 1: the address the anchor's,
 *			plus delta, else the ECAM's, at devfn and reg;
 *			bit 2: the value the anchor's, plus delta, else
 *			value; bit 3: that value's high word
 *	u8	len	1 + len % 8 bytes
 *	u8	anchor	anchor % NANCHOR: a BAR's address as config space
 *			holds it now (A's six registers, then B's), or a
 *			fixed one: a window's ends, the ECAM's, the
 *			console's MMIO base, where RAM must end, the pixel
 *			window, the host-visible region, the LAPIC, 0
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
 */

#include "vmm/pci.h"
#include "vmm/acpi.h"

#include <linux/pci_regs.h>

#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NFN		2
#define REC		18
#define OP_WRITE	0x01
#define OP_ANCHOR	0x02
#define OP_VANCHOR	0x04
#define OP_HIGH		0x08
#define NANCHOR		(NFN * PCI_BAR_MAX + 12)
#define CFG_OWN		256	/* what a function of the VMM's own fills */
#define BAR_REG(i)	(PCI_BASE_ADDRESS_0 + 4 * (i))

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

/* The model of each function: its BARs, config space and mask. */
static struct mfn {
	uint8_t		devfn;
	struct pci_bar	bar[PCI_BAR_MAX];
	uint8_t		cfg[PCI_CFG_SIZE];
	uint8_t		wmask[PCI_CFG_SIZE];
} mfn[NFN];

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
		f.bar[3].size = 2ULL << 20;
		f.bar[3].is64 = 1;
		f.bar[5].size = 0x2000;
	}
	return (f);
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
	uint64_t	 size, base;
	uint32_t	 reg;
	uint8_t		 data[4];
	int		 i, j, k, l;

	for (i = 0; i < NFN; i++) {
		f = fake(i);
		if (pci_add(&vm, &f) != 0)
			BUG("pci_add refused a fake");
		m = &mfn[i];
		memset(m, 0, sizeof(*m));
		m->devfn = (uint8_t)(f.dev << 3 | f.fn);
		memcpy(m->bar, f.bar, sizeof(m->bar));
		for (reg = 0; reg < CFG_OWN; reg += 4) {
			if (pci_mmio(&vm, PCI_ECAM_BASE |
			    (uint64_t)m->devfn << 12 | reg, 4, data, 0) != 1)
				BUG("the ECAM not the bus's");
			memcpy(m->cfg + reg, data, 4);
		}
		m->wmask[PCI_COMMAND] = PCI_COMMAND_MEMORY |
		    PCI_COMMAND_MASTER;
		m->wmask[PCI_COMMAND + 1] = PCI_COMMAND_INTX_DISABLE >> 8;
		m->wmask[PCI_CACHE_LINE_SIZE] = 0xff;
		m->wmask[PCI_LATENCY_TIMER] = 0xff;
		m->wmask[PCI_INTERRUPT_LINE] = 0xff;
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
	    NANCHOR - NFN * PCI_BAR_MAX, "an anchor each");
	if (i >= NFN * PCI_BAR_MAX)
		return (fixed_anchor[i - NFN * PCI_BAR_MAX]);
	m = &mfn[i / PCI_BAR_MAX];
	i %= PCI_BAR_MAX;
	if (m->bar[i].size == 0)
		return (0);
	return (mbase(m, i));
}

static void	edges(uint64_t, uint64_t);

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
	uint8_t		 got[8];
	uint32_t	 reg = off & (PCI_CFG_SIZE - 1), k;
	int		 j;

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
	for (k = 0; k < len; k++)
		m->cfg[reg + k] = (m->cfg[reg + k] & ~m->wmask[reg + k]) |
		    (data[k] & m->wmask[reg + k]);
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

	if (size < 1)
		return (0);
	vm.mem64_end = pci_mem64_end(widths[in[0] % 4].eax);
	if (vm.mem64_end != widths[in[0] % 4].end)
		BUG("the 64-bit window's end not the design's");
	model_init();
	check_table();
	for (r = in + 1; r + REC <= in + size; r += REC) {
		op = r[0];
		len = 1 + r[1] % 8;
		memcpy(&reg, r + 4, sizeof(reg));
		memcpy(&delta, r + 6, sizeof(delta));
		memcpy(&v, r + 10, sizeof(v));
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
	}
	pci_stop();
	return (0);
}
