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
 * pci — the VM's PCI bus: config space and BARs (doc/design-vm-pci.md).
 *
 * The guest finds bus 0 through the ACPI tables alone (acpi.c) and
 * reaches each function's config space through the ECAM, one MMIO exit
 * an access.  A function's config space is two arrays: its value, and a
 * mask of the bits the guest may write.  A write changes only those
 * bits; everything the guest may not change is the value pci_add wrote.
 * A BAR is sized by the same mask: its address bits below its size are
 * not writable, so a write of all ones reads back the size.
 *
 * The decode table is a function of config space alone.  A BAR is a
 * candidate when its function's Memory Space Enable is set and it lies
 * whole inside a window: a 32-bit BAR in the 32-bit window, a 64-bit BAR
 * in either.  A candidate is decoded when it overlaps no other; two that
 * overlap are both refused.  The table is built again whole after every
 * config write to a command register or a BAR, so no order of writes
 * changes it, and a BAR refused while another sat over it is decoded
 * once that one moves away or stops decoding.  A BAR not decoded reaches
 * nothing: its range goes the unclaimed path, all ones.  None of this is
 * hostile: the guest sizes BARs with decode off, and a guest kernel that
 * places one wrong loses that device and nothing else.
 *
 * Every access is served on the vcpu that took the exit.  The bus lock
 * guards the function table, every config space and the decode table; a
 * BAR access takes it to find the BAR, and the function's handler runs
 * after it is dropped.  An access looked up before a concurrent move is
 * so ordered before that config write, as on hardware; the handler only
 * indexes its own BAR's state by an offset the lookup bounded, and no
 * function goes while the VM runs.
 */

#include "vmm/pci.h"

#include <linux/pci_regs.h>

#include <err.h>
#include <pthread.h>
#include <string.h>

/* Refusals: counted, the first of each kind said, one line. */
#define PCI_SAID_WINDOW		0x1	/* a BAR outside its window */
#define PCI_SAID_OVERLAP	0x2	/* two BARs over each other */
#define PCI_SAID_ACCESS		0x4	/* a bad width, or across the end */

#define PCI_BAR_REG(i)		(PCI_BASE_ADDRESS_0 + 4 * (i))
#define PCI_CMD_WRITABLE	(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | \
				 PCI_COMMAND_INTX_DISABLE)

/* The ECAM's offset to a function: device and function, 8 bits. */
#define ECAM_DEVFN(o)		(((o) >> 12) & 0xff)
#define ECAM_REG(o)		((o) & (PCI_CFG_SIZE - 1))

_Static_assert(PCI_ECAM_SIZE == 1ULL << 20, "the ECAM is bus 0's alone");

struct pci_fn {
	uint8_t		devfn;
	uint8_t		cfg[PCI_CFG_SIZE];
	uint8_t		wmask[PCI_CFG_SIZE];
	struct pci_bar	bar[PCI_BAR_MAX];
	uint32_t	refusing[PCI_BAR_MAX];	/* PCI_SAID_*, now */
	pci_io		io;
	void		*arg;
	uint32_t	said;
	uint64_t	refused;
};

/* A decoded BAR. */
struct pci_dec {
	struct pci_fn	*f;
	int		 bar;
	uint64_t	 base;
	uint64_t	 size;
};

static struct {
	pthread_mutex_t	mtx;		/* any vcpu's access */
	struct pci_fn	fn[PCI_FN_MAX];
	int		nfn;
	struct pci_dec	dec[PCI_DECODE_MAX];
	int		ndec;
	uint64_t	next32;		/* placement: the windows' free ends */
	uint64_t	next64;
	int		said;
	uint64_t	refused;	/* config accesses of a bad width */
} bus = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.next32 = PCI_MEM32_BASE,
	.next64 = PCI_MEM64_BASE,
};

static void
put16(uint8_t *p, uint32_t off, uint16_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

static int
pow2(uint64_t n)
{
	return (n != 0 && (n & (n - 1)) == 0);
}

/* A function's refusal: counted; the first of each kind said. */
static void
refuse(struct pci_fn *f, uint32_t kind, const char *what, int bar,
    uint64_t base)
{
	f->refused++;
	if (f->said & kind)
		return;
	f->said |= kind;
	warnx("pci: 00:%02x.%x: BAR %d at 0x%llx %s", f->devfn >> 3,
	    f->devfn & 7, bar, (unsigned long long)base, what);
}

/*
 * The function at devfn, as the guest sees it: none when nothing sits
 * there, and none above function 0 while function 0 of its slot does
 * not say it has more.
 */
static struct pci_fn *
fn_find(uint8_t devfn)
{
	struct pci_fn	*f = NULL;
	int		 i;

	for (i = 0; i < bus.nfn; i++)
		if (bus.fn[i].devfn == devfn)
			f = &bus.fn[i];
	if (f == NULL || (devfn & 7) == 0)
		return (f);
	for (i = 0; i < bus.nfn; i++)
		if (bus.fn[i].devfn == (devfn & ~7) &&
		    (bus.fn[i].cfg[PCI_HEADER_TYPE] & PCI_HEADER_TYPE_MFD))
			return (f);
	return (NULL);
}

/* A BAR's address as config space holds it now. */
static uint64_t
bar_base(const struct pci_fn *f, int i)
{
	uint64_t	base;

	base = get32(f->cfg, PCI_BAR_REG(i)) & PCI_BASE_ADDRESS_MEM_MASK;
	if (f->bar[i].is64)
		base |= (uint64_t)get32(f->cfg, PCI_BAR_REG(i + 1)) << 32;
	return (base);
}

/* base .. base + size whole inside lo .. end. */
static int
inside(uint64_t base, uint64_t size, uint64_t lo, uint64_t end)
{
	return (base >= lo && base < end && size <= end - base);
}

static int
in_window(const struct vm *vm, const struct pci_bar *b, uint64_t base)
{
	if (inside(base, b->size, PCI_MEM32_BASE,
	    PCI_MEM32_BASE + PCI_MEM32_SIZE))
		return (1);
	return (b->is64 && vm->mem64_end != 0 &&
	    inside(base, b->size, PCI_MEM64_BASE, vm->mem64_end));
}

/*
 * The decode table, built again whole from config space: every
 * candidate, then each kept that overlaps no other.  A BAR newly refused,
 * or refused now for another reason, is counted, its kind said once a
 * function; one still refused for the same reason is not counted again.
 */
static void
decode(const struct vm *vm)
{
	struct pci_dec	 cand[PCI_DECODE_MAX];
	uint32_t	 now[PCI_FN_MAX][PCI_BAR_MAX];
	struct pci_fn	*f;
	int		 n = 0, i, j, k;
	uint64_t	 base;

	memset(now, 0, sizeof(now));
	for (i = 0; i < bus.nfn; i++) {
		f = &bus.fn[i];
		if (!(f->cfg[PCI_COMMAND] & PCI_COMMAND_MEMORY))
			continue;
		for (j = 0; j < PCI_BAR_MAX; j++) {
			if (f->bar[j].size == 0)
				continue;
			base = bar_base(f, j);
			if (!in_window(vm, &f->bar[j], base)) {
				now[i][j] = PCI_SAID_WINDOW;
				continue;
			}
			cand[n].f = f;
			cand[n].bar = j;
			cand[n].base = base;
			cand[n].size = f->bar[j].size;
			n++;
		}
	}
	bus.ndec = 0;
	for (j = 0; j < n; j++) {
		for (k = 0; k < n; k++)
			if (k != j && cand[k].base < cand[j].base +
			    cand[j].size && cand[j].base < cand[k].base +
			    cand[k].size)
				break;
		if (k == n) {
			bus.dec[bus.ndec++] = cand[j];
			continue;
		}
		now[cand[j].f - bus.fn][cand[j].bar] = PCI_SAID_OVERLAP;
	}
	for (i = 0; i < bus.nfn; i++) {
		f = &bus.fn[i];
		for (j = 0; j < PCI_BAR_MAX; j++) {
			if (now[i][j] != 0 && f->refusing[j] != now[i][j])
				refuse(f, now[i][j], now[i][j] ==
				    PCI_SAID_WINDOW ? "not decoded: outside "
				    "its window" : "not decoded: over another",
				    j, bar_base(f, j));
			f->refusing[j] = now[i][j];
		}
	}
}

/*
 * A config access, under the bus lock: 1, 2 or 4 bytes, aligned, as the
 * ECAM's rule asks; anything else reads all ones and its write is
 * dropped, counted.  No function there reads all ones too, and its
 * write vanishes, which is how the guest sees an empty slot.
 */
static void
cfg_access(struct vm *vm, uint64_t off, uint32_t len, uint8_t *data,
    int is_write)
{
	struct pci_fn	*f;
	uint32_t	 reg = ECAM_REG(off), k;

	if ((len != 1 && len != 2 && len != 4) || (reg & (len - 1)) != 0) {
		bus.refused++;
		if (!bus.said) {
			bus.said = 1;
			warnx("pci: a config access of %u bytes at 0x%x "
			    "refused", len, reg);
		}
		f = NULL;
	} else
		f = fn_find(ECAM_DEVFN(off));
	if (f == NULL) {
		if (!is_write)
			memset(data, 0xff, len);
		return;
	}
	if (!is_write) {
		memcpy(data, f->cfg + reg, len);
		return;
	}
	for (k = 0; k < len; k++)
		f->cfg[reg + k] = (f->cfg[reg + k] & ~f->wmask[reg + k]) |
		    (data[k] & f->wmask[reg + k]);
	if (reg < PCI_BAR_REG(PCI_BAR_MAX) && reg + len > PCI_COMMAND)
		decode(vm);
}

int
pci_add(struct vm *vm, const struct pci_func *pf)
{
	struct pci_fn	*f;
	uint8_t		 devfn = (uint8_t)(pf->dev << 3 | pf->fn);
	uint64_t	 size, a, mask, next32, next64;
	uint32_t	 lo;
	int		 i, rv = -1;

	if (pf->dev > 31 || pf->fn > 7 || devfn == 0) {
		warnx("pci: no function at 00:%02x.%x", pf->dev, pf->fn);
		return (-1);
	}
	for (i = 0; i < PCI_BAR_MAX; i++) {
		size = pf->bar[i].size;
		if (size == 0)
			continue;
		if (pf->io == NULL || !pow2(size) || size < PCI_BAR_MIN ||
		    size > PCI_BAR_TOP || (size >= (1ULL << 32) &&
		    !pf->bar[i].is64) ||
		    (pf->bar[i].is64 && (i + 1 == PCI_BAR_MAX ||
		    pf->bar[i + 1].size != 0))) {
			warnx("pci: 00:%02x.%x: BAR %d of 0x%llx bytes "
			    "refused", pf->dev, pf->fn, i,
			    (unsigned long long)size);
			return (-1);
		}
		if (pf->bar[i].is64)
			i++;
	}

	(void)pthread_mutex_lock(&bus.mtx);
	if (bus.nfn == PCI_FN_MAX ||
	    (bus.nfn > 0 && bus.fn[bus.nfn - 1].devfn >= devfn)) {
		warnx("pci: 00:%02x.%x: past %d functions, or out of slot "
		    "order", pf->dev, pf->fn, PCI_FN_MAX);
		goto out;
	}
	f = &bus.fn[bus.nfn];
	memset(f, 0, sizeof(*f));
	f->devfn = devfn;
	f->io = pf->io;
	f->arg = pf->arg;
	memcpy(f->bar, pf->bar, sizeof(f->bar));
	put16(f->cfg, PCI_VENDOR_ID, pf->vendor);
	put16(f->cfg, PCI_DEVICE_ID, pf->device);
	put32(f->cfg, PCI_CLASS_REVISION, pf->class << 8 | pf->revision);
	f->cfg[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL |
	    (pf->multi ? PCI_HEADER_TYPE_MFD : 0);
	put16(f->cfg, PCI_SUBSYSTEM_VENDOR_ID, pf->subvendor);
	put16(f->cfg, PCI_SUBSYSTEM_ID, pf->subdevice);
	put16(f->wmask, PCI_COMMAND, PCI_CMD_WRITABLE);
	f->wmask[PCI_CACHE_LINE_SIZE] = 0xff;
	f->wmask[PCI_LATENCY_TIMER] = 0xff;
	f->wmask[PCI_INTERRUPT_LINE] = 0xff;

	/*
	 * Each BAR at its place, in the order the functions come, and the
	 * address bits below its size read-only zero: the size mask a
	 * write of all ones reads back.  The windows' free ends move only
	 * once every BAR has its place.
	 */
	next32 = bus.next32;
	next64 = bus.next64;
	for (i = 0; i < PCI_BAR_MAX; i++) {
		size = f->bar[i].size;
		if (size == 0)
			continue;
		a = (next32 + size - 1) & ~(size - 1);
		if (inside(a, size, PCI_MEM32_BASE,
		    PCI_MEM32_BASE + PCI_MEM32_SIZE))
			next32 = a + size;
		else {
			a = (next64 + size - 1) & ~(size - 1);
			if (!f->bar[i].is64 || vm->mem64_end == 0 ||
			    !inside(a, size, PCI_MEM64_BASE, vm->mem64_end)) {
				warnx("pci: 00:%02x.%x: no room for BAR %d of "
				    "0x%llx bytes", pf->dev, pf->fn, i,
				    (unsigned long long)size);
				goto out;
			}
			next64 = a + size;
		}
		mask = ~(size - 1);
		lo = (uint32_t)a | (f->bar[i].is64 ?
		    PCI_BASE_ADDRESS_MEM_TYPE_64 : 0) |
		    (f->bar[i].prefetch ? PCI_BASE_ADDRESS_MEM_PREFETCH : 0);
		put32(f->cfg, PCI_BAR_REG(i), lo);
		put32(f->wmask, PCI_BAR_REG(i),
		    (uint32_t)mask & PCI_BASE_ADDRESS_MEM_MASK);
		if (f->bar[i].is64) {
			i++;
			put32(f->cfg, PCI_BAR_REG(i), (uint32_t)(a >> 32));
			put32(f->wmask, PCI_BAR_REG(i),
			    (uint32_t)(mask >> 32));
		}
	}
	bus.next32 = next32;
	bus.next64 = next64;
	bus.nfn++;
	rv = 0;
out:
	(void)pthread_mutex_unlock(&bus.mtx);
	return (rv);
}

int
pci_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	struct pci_dec	 d;
	int		 i;

	if (addr >= PCI_ECAM_BASE && addr - PCI_ECAM_BASE < PCI_ECAM_SIZE) {
		(void)pthread_mutex_lock(&bus.mtx);
		cfg_access(vm, addr - PCI_ECAM_BASE, len, data, is_write);
		(void)pthread_mutex_unlock(&bus.mtx);
		return (1);
	}
	(void)pthread_mutex_lock(&bus.mtx);
	for (i = 0; i < bus.ndec; i++)
		if (addr >= bus.dec[i].base &&
		    addr - bus.dec[i].base < bus.dec[i].size)
			break;
	if (i == bus.ndec) {
		(void)pthread_mutex_unlock(&bus.mtx);
		return (0);
	}
	/*
	 * The handler gets 1, 2, 4 or 8 bytes inside its BAR.  KVM splits
	 * an access that crosses a page into exits of any width up to 8, so
	 * the width is checked here.  A BAR ends on a page, so no KVM exit
	 * crosses its end: that bound is for a caller that is not KVM.
	 */
	d = bus.dec[i];
	if ((len != 1 && len != 2 && len != 4 && len != 8) ||
	    len > d.size - (addr - d.base)) {
		refuse(d.f, PCI_SAID_ACCESS, "accessed at a bad width or "
		    "across its end", d.bar, d.base);
		(void)pthread_mutex_unlock(&bus.mtx);
		if (!is_write)
			memset(data, 0xff, len);
		return (1);
	}
	(void)pthread_mutex_unlock(&bus.mtx);
	d.f->io(vm, d.f->arg, d.bar, addr - d.base, len, data, is_write);
	return (1);
}

void
pci_stop(void)
{
	struct pci_fn	*f;
	int		 i;

	(void)pthread_mutex_lock(&bus.mtx);
	for (i = 0; i < bus.nfn; i++) {
		f = &bus.fn[i];
		if (f->refused != 0)
			warnx("pci: 00:%02x.%x: %llu refused in all",
			    f->devfn >> 3, f->devfn & 7,
			    (unsigned long long)f->refused);
	}
	if (bus.refused != 0)
		warnx("pci: %llu config accesses refused in all",
		    (unsigned long long)bus.refused);
	bus.nfn = 0;
	bus.ndec = 0;
	bus.next32 = PCI_MEM32_BASE;
	bus.next64 = PCI_MEM64_BASE;
	bus.said = 0;
	bus.refused = 0;
	(void)pthread_mutex_unlock(&bus.mtx);
}
