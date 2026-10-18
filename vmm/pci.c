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
 *
 * Capabilities.  The list runs from PCI_CAP_START: the function's own,
 * read-only, then MSI-X's, each 4-byte aligned, the bus writing each
 * next pointer.
 *
 * MSI-X.  A function with vectors has the capability last in its list,
 * its table and PBA in a BAR the bus serves itself.  Each vector is an
 * eventfd and an irqfd on a GSI of its own, made at pci_add; a device
 * raises it by writing the eventfd, and KVM delivers it in the kernel.
 * A vector is deliverable while MSI-X is enabled and neither the
 * function nor the vector is masked.  Its route goes to KVM only when it
 * becomes deliverable with an entry that differs from the one last
 * checked, and only for an address and data on the allowlist (msi_ok):
 * a write to an entry's address or data sends nothing, masked or not,
 * and neither does a mask.  KVM_SET_GSI_ROUTING replaces the whole
 * table, so the bus keeps it as KVM has it: KVM_CREATE_IRQCHIP's 40
 * entries, then one a routed vector.  A device fires only through
 * pci_msix_fire: nothing without Bus Master Enable or with MSI-X off,
 * the PBA bit while masked, the eventfd while routed.  None of what the
 * guest gets wrong here is hostile: it reaches no one but that guest.
 *
 * The locks, in the order taken: the bus lock; the device's own (struct
 * pci_func's lock), around what the device must see whole; the vector
 * lock, one a function, which guards its table, PBA, eventfds, the
 * entries last checked, and the mirror of Bus Master Enable, MSI-X
 * Enable and the Function Mask, copied from config space by the write
 * that changes them; the route lock, one a VM, around the route table
 * and its commit.  The fire path and the device's DMA check read the
 * mirror under the vector lock alone, never config space.
 */

#include "vmm/pci.h"

#include <sys/eventfd.h>
#include <sys/ioctl.h>

#include <err.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Refusals: counted, the first of each kind said, one line. */
#define PCI_SAID_WINDOW		0x1	/* a BAR outside its window */
#define PCI_SAID_OVERLAP	0x2	/* two BARs over each other */
#define PCI_SAID_ACCESS		0x4	/* a bad width, or across the end */
#define PCI_SAID_TABLE		0x8	/* the MSI-X table's or PBA's */
#define PCI_SAID_ROUTE		0x10	/* an entry off the allowlist */
#define PCI_SAID_BUDGET		0x20	/* past the commit budget */

#define PCI_BAR_REG(i)		(PCI_BASE_ADDRESS_0 + 4 * (i))
#define PCI_CMD_WRITABLE	(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | \
				 PCI_COMMAND_INTX_DISABLE)

/* The ECAM's offset to a function: device and function, 8 bits. */
#define ECAM_DEVFN(o)		(((o) >> 12) & 0xff)
#define ECAM_REG(o)		((o) & (PCI_CFG_SIZE - 1))

/*
 * The capability list's start, past the type 0 header, and the offset
 * past a capability of len bytes at at, 4-byte aligned; the commits a
 * function makes in a second before each is counted and said; the
 * routes, KVM's own 40 and one a vector.
 */
#define PCI_CAP_START		0x40
#define PCI_CAP_NEXT(at, len)	(((at) + (len) + 3) & ~3U)
#define PCI_COMMIT_BUDGET	100
#define PCI_ROUTE_IRQCHIP	40
#define PCI_ROUTE_MAX		(PCI_ROUTE_IRQCHIP + PCI_GSI_MAX)

_Static_assert(PCI_ECAM_SIZE == 1ULL << 20, "the ECAM is bus 0's alone");
_Static_assert(PCI_GSI_BASE + PCI_GSI_MAX <= 4096,
    "the GSIs pass KVM's routes (KVM_MAX_IRQ_ROUTES)");

/*
 * A vector: its eventfd, bound by an irqfd to its GSI; and the entry
 * last checked at a commit, routed when it passed the allowlist.
 */
struct pci_vec {
	int		efd;
	uint32_t	gsi;
	int		checked;
	int		routed;
	uint32_t	addr_lo;
	uint32_t	addr_hi;
	uint32_t	data;
};

/* A function's vectors, under mtx, the vector lock. */
struct pci_msix {
	pthread_mutex_t	 mtx;
	pthread_mutex_t	*dev;		/* the device's, taken before mtx */
	int		 nvec;		/* 0: no MSI-X */
	int		 bar;
	uint32_t	 cap;		/* the capability's offset */
	int		 master;	/* the mirror of config space */
	int		 enable;
	int		 fmask;
	uint32_t	 tab[PCI_MSIX_MAX][PCI_MSIX_ENTRY_SIZE / 4];
	uint64_t	 pba[PCI_MSIX_MAX / 64];
	struct pci_vec	 v[PCI_MSIX_MAX];
	time_t		 sec;		/* the budget's second */
	uint32_t	 commits;	/* and the commits made in it */
	uint32_t	 said;
	uint64_t	 refused;	/* bad accesses, entries not routed */
	uint64_t	 lost;		/* fires with nothing to deliver */
	uint64_t	 over;		/* commits past the budget */
};

struct pci_fn {
	uint8_t		devfn;
	uint8_t		cfg[PCI_CFG_SIZE];
	uint8_t		wmask[PCI_CFG_SIZE];
	struct pci_bar	bar[PCI_BAR_MAX];
	uint32_t	refusing[PCI_BAR_MAX];	/* PCI_SAID_*, now */
	pci_io		io;
	pci_master_fn	master;
	void		*arg;
	uint32_t	said;
	uint64_t	refused;
	struct pci_msix	m;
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
	int		ngsi;		/* vectors made, a GSI each */
	pthread_mutex_t	rmtx;		/* the route lock */
	union {
		struct kvm_irq_routing	r;
		uint8_t			b[sizeof(struct kvm_irq_routing) +
					    PCI_ROUTE_MAX * sizeof(struct
					    kvm_irq_routing_entry)];
	} rt;				/* the routes as KVM has them */
} bus = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.next32 = PCI_MEM32_BASE,
	.next64 = PCI_MEM64_BASE,
	.rmtx = PTHREAD_MUTEX_INITIALIZER,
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

static uint16_t
get16(const uint8_t *p, uint32_t off)
{
	uint16_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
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
 * KVM_CREATE_IRQCHIP's routes, as KVM makes them
 * (arch/x86/kvm/irq.c, default_routing): GSIs 0 to 15 to the IOAPIC's
 * pin and the PIC's, 16 to 23 to the IOAPIC's alone.  Every table the
 * bus sends begins with them, so the IOAPIC lines keep working whatever
 * the guest writes to MSI-X.
 */
static void
route_init(void)
{
	struct kvm_irq_routing_entry	*e = bus.rt.r.entries;
	uint32_t			 gsi;
	int				 n = 0;

	memset(&bus.rt, 0, sizeof(bus.rt));
	for (gsi = 0; gsi < 24; gsi++) {
		e[n].gsi = gsi;
		e[n].type = KVM_IRQ_ROUTING_IRQCHIP;
		e[n].u.irqchip.irqchip = KVM_IRQCHIP_IOAPIC;
		e[n++].u.irqchip.pin = gsi;
		if (gsi >= 16)
			continue;
		e[n].gsi = gsi;
		e[n].type = KVM_IRQ_ROUTING_IRQCHIP;
		e[n].u.irqchip.irqchip = gsi < 8 ? KVM_IRQCHIP_PIC_MASTER :
		    KVM_IRQCHIP_PIC_SLAVE;
		e[n++].u.irqchip.pin = gsi % 8;
	}
	bus.rt.r.nr = (uint32_t)n;
}

/*
 * The allowlist.  The address: the LAPIC's range 0xfee00000 to
 * 0xfeefffff, its high word 0, bits 0 and 1 zero, no remappable format
 * (bit 4), no extended destination (bits 5 to 11: the VMM offers no
 * x2APIC API).  The data: fixed or lowest-priority delivery, edge, a
 * vector past the CPU's exceptions, 0x10 to 0xfe.  KVM builds the MSI
 * from what the route says, so anything else -- an SMI, an NMI, an
 * INIT, a start-up, an ExtINT, a level -- never reaches it.
 */
static int
msi_ok(uint32_t lo, uint32_t hi, uint32_t data)
{
	uint32_t	mode = (data >> 8) & 7, vec = data & 0xff;

	return ((lo >> 20) == 0xfee && hi == 0 && (lo & 0xff3) == 0 &&
	    (mode == 0 || mode == 1) && (data & 0x8000) == 0 &&
	    vec >= 0x10 && vec <= 0xfe);
}

/* A vector-locked refusal: counted; the first of each kind said. */
static int
msix_said(struct pci_msix *m, uint32_t kind)
{
	if (m->said & kind)
		return (1);
	m->said |= kind;
	return (0);
}

/*
 * The commit, under the vector lock, when vector v has become
 * deliverable: nothing when its entry is the one last checked; else the
 * entry checked against the allowlist, and the route table, with its
 * route in, changed or taken out, sent whole.  An entry refused with no
 * route before sends nothing.  A table KVM refuses is the VMM's failure,
 * not the guest's: every entry in it passed the allowlist.
 */
static void
commit(struct vm *vm, struct pci_fn *f, int v)
{
	struct pci_msix			*m = &f->m;
	struct pci_vec			*e = &m->v[v];
	struct kvm_irq_routing_entry	*r = bus.rt.r.entries;
	struct timespec			 ts;
	uint32_t			 lo, hi, data, i;
	int				 ok, had, rv;

	lo = m->tab[v][PCI_MSIX_ENTRY_LOWER_ADDR / 4];
	hi = m->tab[v][PCI_MSIX_ENTRY_UPPER_ADDR / 4];
	data = m->tab[v][PCI_MSIX_ENTRY_DATA / 4];
	if (e->checked && e->addr_lo == lo && e->addr_hi == hi &&
	    e->data == data)
		return;
	ok = msi_ok(lo, hi, data);
	had = e->routed;
	e->checked = 1;
	e->addr_lo = lo;
	e->addr_hi = hi;
	e->data = data;
	e->routed = ok;
	if (!ok) {
		m->refused++;
		if (!msix_said(m, PCI_SAID_ROUTE))
			warnx("pci: 00:%02x.%x: vector %d not routed: address "
			    "0x%08x%08x, data 0x%08x", f->devfn >> 3,
			    f->devfn & 7, v, hi, lo, data);
		if (!had)
			return;
	}

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	if (ts.tv_sec != m->sec) {
		m->sec = ts.tv_sec;
		m->commits = 0;
	}
	if (++m->commits > PCI_COMMIT_BUDGET) {
		m->over++;
		if (!msix_said(m, PCI_SAID_BUDGET))
			warnx("pci: 00:%02x.%x: past %d route commits a second",
			    f->devfn >> 3, f->devfn & 7, PCI_COMMIT_BUDGET);
	}

	(void)pthread_mutex_lock(&bus.rmtx);
	for (i = PCI_ROUTE_IRQCHIP; i < bus.rt.r.nr; i++)
		if (r[i].gsi == e->gsi)
			break;
	if (!ok)
		r[i] = r[--bus.rt.r.nr];
	else {
		if (i == bus.rt.r.nr)
			bus.rt.r.nr++;
		memset(&r[i], 0, sizeof(r[i]));
		r[i].gsi = e->gsi;
		r[i].type = KVM_IRQ_ROUTING_MSI;
		r[i].u.msi.address_lo = lo;
		r[i].u.msi.address_hi = hi;
		r[i].u.msi.data = data;
	}
	rv = ioctl(vm->vm_fd, KVM_SET_GSI_ROUTING, &bus.rt.r);
	(void)pthread_mutex_unlock(&bus.rmtx);
	if (rv != 0) {
		warn("pci: KVM_SET_GSI_ROUTING");
		vm_halt(vm, VMM_HALT_FAILURE);
	}
}

static int
masked(const struct pci_msix *m, int v)
{
	return (m->tab[v][PCI_MSIX_ENTRY_VECTOR_CTRL / 4] &
	    PCI_MSIX_ENTRY_CTRL_MASKBIT);
}

static int
deliverable(const struct pci_msix *m, int v)
{
	return (m->enable && !m->fmask && !masked(m, v));
}

/* Vector v raised, under the vector lock. */
static void
fire(struct pci_msix *m, int v)
{
	uint64_t	one = 1;

	if (!m->master || !m->enable) {
		m->lost++;
		return;
	}
	if (m->fmask || masked(m, v)) {
		m->pba[v / 64] |= 1ULL << (v % 64);
		return;
	}
	if (!m->v[v].routed) {
		m->lost++;
		return;
	}
	(void)write(m->v[v].efd, &one, sizeof(one));
}

/*
 * Vector v has just become deliverable: its route committed if its
 * entry changed, then, if it was raised while it could not be
 * delivered, it fires and its PBA bit clears.
 */
static void
arm(struct vm *vm, struct pci_fn *f, int v)
{
	struct pci_msix	*m = &f->m;
	uint64_t	 bit = 1ULL << (v % 64);

	commit(vm, f, v);
	if (m->pba[v / 64] & bit) {
		m->pba[v / 64] &= ~bit;
		fire(m, v);
	}
}

/*
 * The mirror, after a config write to the command register or the
 * control word, under the bus lock: Bus Master Enable, MSI-X Enable and
 * the Function Mask copied under the device's lock and the vector lock,
 * and each vector that this write made deliverable armed, in order;
 * then, the vector lock dropped, the device told of a change of Bus
 * Master Enable, under its own.
 */
static void
mirror(struct vm *vm, struct pci_fn *f)
{
	struct pci_msix	*m = &f->m;
	uint16_t	 ctl = 0;
	int		 was, was_master, changed, on, v;

	if (m->nvec != 0)
		ctl = get16(f->cfg, m->cap + PCI_MSIX_FLAGS);
	if (m->dev != NULL)
		(void)pthread_mutex_lock(m->dev);
	(void)pthread_mutex_lock(&m->mtx);
	was = m->enable && !m->fmask;
	was_master = m->master;
	m->master = (f->cfg[PCI_COMMAND] & PCI_COMMAND_MASTER) != 0;
	m->enable = (ctl & PCI_MSIX_FLAGS_ENABLE) != 0;
	m->fmask = (ctl & PCI_MSIX_FLAGS_MASKALL) != 0;
	for (v = 0; !was && v < m->nvec; v++)
		if (deliverable(m, v))
			arm(vm, f, v);
	changed = was_master != m->master;
	on = m->master;
	(void)pthread_mutex_unlock(&m->mtx);
	if (changed && f->master != NULL)
		f->master(vm, f->arg, on);
	if (m->dev != NULL)
		(void)pthread_mutex_unlock(m->dev);
}

/*
 * The guest at the MSI-X BAR, under the device's lock and the vector
 * lock: 4 or 8 bytes, aligned to the width, inside the table or the
 * PBA; anything else reads all ones and its write is dropped, counted.
 * A write to an entry's address or data changes the bus's copy alone;
 * one that unmasks a vector that is then deliverable arms it.  The PBA
 * is read-only.
 */
static void
msix_io(struct vm *vm, struct pci_fn *f, uint64_t off, uint32_t len,
    uint8_t *data, int is_write)
{
	struct pci_msix	*m = &f->m;
	uint64_t	 tab = (uint64_t)m->nvec * PCI_MSIX_ENTRY_SIZE;
	uint64_t	 pba = (uint64_t)(m->nvec + 63) / 64 * 8;
	uint32_t	 val, *w;
	uint64_t	 k;
	int		 v, was;

	if (m->dev != NULL)
		(void)pthread_mutex_lock(m->dev);
	(void)pthread_mutex_lock(&m->mtx);
	if ((len != 4 && len != 8) || (off & (len - 1)) != 0 ||
	    (off + len > tab && (off < PCI_MSIX_PBA_OFF ||
	    off + len > PCI_MSIX_PBA_OFF + pba))) {
		m->refused++;
		if (!msix_said(m, PCI_SAID_TABLE))
			warnx("pci: 00:%02x.%x: MSI-X table or PBA accessed "
			    "at 0x%llx, %u bytes", f->devfn >> 3, f->devfn & 7,
			    (unsigned long long)off, len);
		if (!is_write)
			memset(data, 0xff, len);
	} else if (off >= PCI_MSIX_PBA_OFF) {
		if (!is_write)
			memcpy(data, (uint8_t *)m->pba + off -
			    PCI_MSIX_PBA_OFF, len);
	} else if (!is_write)
		memcpy(data, (uint8_t *)m->tab + off, len);
	else
		for (k = 0; k < len; k += 4) {
			v = (int)((off + k) / PCI_MSIX_ENTRY_SIZE);
			w = &m->tab[v][(off + k) % PCI_MSIX_ENTRY_SIZE / 4];
			memcpy(&val, data + k, sizeof(val));
			if (w != &m->tab[v][PCI_MSIX_ENTRY_VECTOR_CTRL / 4]) {
				*w = val;
				continue;
			}
			was = deliverable(m, v);
			*w = val & PCI_MSIX_ENTRY_CTRL_MASKBIT;
			if (!was && deliverable(m, v))
				arm(vm, f, v);
		}
	(void)pthread_mutex_unlock(&m->mtx);
	if (m->dev != NULL)
		(void)pthread_mutex_unlock(m->dev);
}

void
pci_msix_fire(struct pci_fn *f, int v)
{
	if (v < 0 || v >= f->m.nvec)
		return;
	(void)pthread_mutex_lock(&f->m.mtx);
	fire(&f->m, v);
	(void)pthread_mutex_unlock(&f->m.mtx);
}

int
pci_master(struct pci_fn *f)
{
	int	on;

	(void)pthread_mutex_lock(&f->m.mtx);
	on = f->m.master;
	(void)pthread_mutex_unlock(&f->m.mtx);
	return (on);
}

int
pci_msix(void)
{
	int	any;

	(void)pthread_mutex_lock(&bus.mtx);
	any = bus.ngsi != 0;
	(void)pthread_mutex_unlock(&bus.mtx);
	return (any);
}

/*
 * A function's vectors, at pci_add: KVM's routing and irqfds checked for
 * once a VM, the route table begun with KVM's own; then for each vector
 * an eventfd and its irqfd on the next GSI, the vector masked; then the
 * capability at at, linked from the next pointer at link, its Enable and
 * Function Mask the guest's to write.  Returns 0, or -1 with the reason
 * said and every eventfd closed.
 */
static int
msix_add(struct vm *vm, struct pci_fn *f, const struct pci_func *pf,
    uint32_t at, uint32_t link)
{
	struct pci_msix		*m = &f->m;
	struct kvm_irqfd	 irqfd;
	int			 v;

	if (bus.ngsi == 0) {
		if (ioctl(vm->vm_fd, KVM_CHECK_EXTENSION, KVM_CAP_IRQFD) <= 0 ||
		    ioctl(vm->vm_fd, KVM_CHECK_EXTENSION,
		    KVM_CAP_IRQ_ROUTING) <= 0) {
			warnx("pci: KVM has no irqfd or no GSI routing");
			return (-1);
		}
		route_init();
	}
	for (v = 0; v < pf->nvec; v++) {
		m->v[v].gsi = (uint32_t)(PCI_GSI_BASE + bus.ngsi + v);
		if ((m->v[v].efd = eventfd(0, EFD_CLOEXEC |
		    EFD_NONBLOCK)) == -1) {
			warn("pci: eventfd");
			break;
		}
		memset(&irqfd, 0, sizeof(irqfd));
		irqfd.fd = (uint32_t)m->v[v].efd;
		irqfd.gsi = m->v[v].gsi;
		if (ioctl(vm->vm_fd, KVM_IRQFD, &irqfd) != 0) {
			warn("pci: KVM_IRQFD");
			(void)close(m->v[v].efd);
			break;
		}
		m->tab[v][PCI_MSIX_ENTRY_VECTOR_CTRL / 4] =
		    PCI_MSIX_ENTRY_CTRL_MASKBIT;
	}
	if (v < pf->nvec) {
		while (v-- > 0)
			(void)close(m->v[v].efd);
		return (-1);
	}
	m->nvec = pf->nvec;
	m->bar = pf->msix_bar;
	m->cap = at;
	bus.ngsi += pf->nvec;

	f->cfg[link] = (uint8_t)at;
	put16(f->cfg, PCI_STATUS, PCI_STATUS_CAP_LIST);
	f->cfg[at] = PCI_CAP_ID_MSIX;
	put16(f->cfg, at + PCI_MSIX_FLAGS, (uint16_t)(pf->nvec - 1));
	put16(f->wmask, at + PCI_MSIX_FLAGS, PCI_MSIX_FLAGS_ENABLE |
	    PCI_MSIX_FLAGS_MASKALL);
	put32(f->cfg, at + PCI_MSIX_TABLE, (uint32_t)pf->msix_bar);
	put32(f->cfg, at + PCI_MSIX_PBA, (uint32_t)PCI_MSIX_PBA_OFF |
	    (uint32_t)pf->msix_bar);
	return (0);
}

/* The write at reg, len bytes, touches the two bytes at at. */
static int
touches(uint32_t reg, uint32_t len, uint32_t at)
{
	return (reg < at + 2 && at < reg + len);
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
	if (touches(reg, len, PCI_COMMAND) || (f->m.nvec != 0 &&
	    touches(reg, len, f->m.cap + PCI_MSIX_FLAGS)))
		mirror(vm, f);
}

/*
 * Where a function's own capabilities end, MSI-X's going there; 0 for a
 * list pci_add refuses: more than PCI_CAP_MAX, one shorter than its id
 * and next pointer, or MSI-X's past config space's first 256 bytes.
 * The placement in pci_add takes the same steps.
 */
static uint32_t
cap_end(const struct pci_func *pf)
{
	uint32_t	at = PCI_CAP_START;
	int		i;

	if (pf->ncap < 0 || pf->ncap > PCI_CAP_MAX)
		return (0);
	for (i = 0; i < pf->ncap; i++) {
		if (pf->cap[i].len < 2)
			return (0);
		at = PCI_CAP_NEXT(at, pf->cap[i].len);
	}
	if (at + (pf->nvec != 0 ? PCI_CAP_MSIX_SIZEOF : 0) >
	    PCI_CFG_SPACE_SIZE)
		return (0);
	return (at);
}

struct pci_fn *
pci_add(struct vm *vm, const struct pci_func *pf)
{
	struct pci_fn	*f, *rv = NULL;
	uint8_t		 devfn = (uint8_t)(pf->dev << 3 | pf->fn);
	uint64_t	 size, a, mask, next32, next64;
	uint32_t	 lo, at, link;
	int		 i;

	if (pf->dev > 31 || pf->fn > 7 || devfn == 0) {
		warnx("pci: no function at 00:%02x.%x", pf->dev, pf->fn);
		return (NULL);
	}
	if (cap_end(pf) == 0) {
		warnx("pci: 00:%02x.%x: %d capabilities refused", pf->dev,
		    pf->fn, pf->ncap);
		return (NULL);
	}
	if (pf->nvec < 0 || pf->nvec > PCI_MSIX_MAX || (pf->nvec != 0 &&
	    (pf->msix_bar < 0 || pf->msix_bar >= PCI_BAR_MAX ||
	    pf->bar[pf->msix_bar].size != PCI_MSIX_BAR ||
	    pf->bar[pf->msix_bar].is64))) {
		warnx("pci: 00:%02x.%x: %d MSI-X vectors in BAR %d refused",
		    pf->dev, pf->fn, pf->nvec, pf->msix_bar);
		return (NULL);
	}
	for (i = 0; i < PCI_BAR_MAX; i++) {
		size = pf->bar[i].size;
		if (size == 0)
			continue;
		if ((pf->io == NULL && (pf->nvec == 0 || i != pf->msix_bar)) ||
		    !pow2(size) || size < PCI_BAR_MIN ||
		    size > PCI_BAR_TOP || (size >= (1ULL << 32) &&
		    !pf->bar[i].is64) ||
		    (pf->bar[i].is64 && (i + 1 == PCI_BAR_MAX ||
		    pf->bar[i + 1].size != 0))) {
			warnx("pci: 00:%02x.%x: BAR %d of 0x%llx bytes "
			    "refused", pf->dev, pf->fn, i,
			    (unsigned long long)size);
			return (NULL);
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
	if (bus.ngsi + pf->nvec > PCI_GSI_MAX) {
		warnx("pci: 00:%02x.%x: past %d MSI-X vectors a VM", pf->dev,
		    pf->fn, PCI_GSI_MAX);
		goto out;
	}
	f = &bus.fn[bus.nfn];
	memset(f, 0, sizeof(*f));
	f->devfn = devfn;
	f->io = pf->io;
	f->master = pf->master;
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
	f->m.dev = pf->lock;
	(void)pthread_mutex_init(&f->m.mtx, NULL);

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
	/* The function's own capabilities, linked in order; MSI-X's last. */
	at = PCI_CAP_START;
	link = PCI_CAPABILITY_LIST;
	for (i = 0; i < pf->ncap; i++) {
		f->cfg[link] = (uint8_t)at;
		memcpy(f->cfg + at, pf->cap[i].data, pf->cap[i].len);
		f->cfg[at + PCI_CAP_LIST_NEXT] = 0;
		link = at + PCI_CAP_LIST_NEXT;
		at = PCI_CAP_NEXT(at, pf->cap[i].len);
	}
	if (pf->ncap != 0)
		put16(f->cfg, PCI_STATUS, PCI_STATUS_CAP_LIST);
	if (pf->nvec != 0 && msix_add(vm, f, pf, at, link) != 0)
		goto out;
	bus.next32 = next32;
	bus.next64 = next64;
	bus.nfn++;
	rv = f;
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
	if (d.f->m.nvec != 0 && d.bar == d.f->m.bar)
		msix_io(vm, d.f, addr - d.base, len, data, is_write);
	else
		d.f->io(vm, d.f->arg, d.bar, addr - d.base, len, data,
		    is_write);
	return (1);
}

void
pci_stop(void)
{
	struct pci_fn	*f;
	int		 i, v;

	(void)pthread_mutex_lock(&bus.mtx);
	for (i = 0; i < bus.nfn; i++) {
		f = &bus.fn[i];
		if (f->refused != 0)
			warnx("pci: 00:%02x.%x: %llu refused in all",
			    f->devfn >> 3, f->devfn & 7,
			    (unsigned long long)f->refused);
		if (f->m.refused != 0 || f->m.lost != 0 || f->m.over != 0)
			warnx("pci: 00:%02x.%x: MSI-X: %llu refused, %llu "
			    "fires lost, %llu commits past the budget",
			    f->devfn >> 3, f->devfn & 7,
			    (unsigned long long)f->m.refused,
			    (unsigned long long)f->m.lost,
			    (unsigned long long)f->m.over);
		for (v = 0; v < f->m.nvec; v++)
			(void)close(f->m.v[v].efd);
		(void)pthread_mutex_destroy(&f->m.mtx);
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
	bus.ngsi = 0;
	(void)pthread_mutex_unlock(&bus.mtx);
}
