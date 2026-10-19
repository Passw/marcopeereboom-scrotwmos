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
 * test_scrub -- swm-scrub on fakes (doc/design-gpu-scrub.md, Tests).
 *
 * The Ada's backend (bin/swm-scrub/ada.c), as it ships, on a fake Ada: a
 * register file and a VRAM array in memory.  The fake models PRAMIN's
 * window; BAR1's bind and its instance block, which it refuses without
 * every field gv100_vmm_join writes; a TLB that keeps the map it walked
 * from gp100's tables until an invalidate that names their root, and
 * that refuses a PDE or PTE that is not VRAM, kind 0, and neither
 * volatile, privileged nor read-only; the waits on the hub, the L2, the
 * bind and the TLB, any of which can be made to stay busy; the hub,
 * which a write passes before the L2; a write-back L2 that a flush
 * writes out, an invalidate drops, and a reset loses; devinit's two
 * registers; the size; WPR2, VPR, MMU_LOCK and its PLM.  It counts every
 * word each path writes and reads, and fails a run that reads a line the
 * L2 holds dirty, reads before the L2 was flushed and dropped, binds or
 * invalidates the TLB before the hub's flush or the bind's wait, touches
 * BAR1 while it is off or a page it does not map, writes region T
 * through PRAMIN while BAR1 is on, touches a locked range, or writes the
 * config mirrors or a register the backend has no business with.
 *
 * Then the pattern through memory (pattern.c), the test build's ivshmem
 * backend on a memory window, the program's SEED, its function and
 * backend (scrub.c), and a whole run over a socket pair as the monitor
 * will drive it.  A bench notes scrub_word's words a second.
 */

#include <sys/socket.h>
#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bin/swm-scrub/scrub.h"
#include "tally.h"

#define MIB		(1ULL << 20)
#define PAGE		(2 * MIB)
#define T		PAGE
#define LINE		64
#define VSIZE		(32 * MIB)
#define BIND_ON		0x80000000U

/* What the fake does wrong, on purpose. */
struct faults {
	int		 bind_dead;	/* the bind reads on, nothing maps */
	int64_t		 drop_page;	/* VRAM page whose writes are lost */
	int		 drop_bar1;	/* every BAR1 write lost */
	int64_t		 alias_from;	/* BAR1 writes to this page ... */
	int64_t		 alias_to;	/* ... land on this one */
	int		 devinit_never;
	uint32_t	 inst_off;	/* a field of the block made wrong */
	uint64_t	 pde_bits;	/* into the root's PDE */
	uint64_t	 pte_bits;	/* into the first PTE it maps */
	int		 l2_noop;	/* a flush that writes nothing out */
	uint32_t	 ro_reg;	/* a scratch register that keeps */
	uint32_t	 stuck;		/* a wait register that stays busy */
	int		 bind_lost;	/* the bind maps, reads back off */
	int		 tlb_once;	/* only the first invalidate runs */
};

struct fake {
	uint64_t	 vsize;
	uint64_t	 bar1_len;
	uint8_t		*vram;
	uint8_t		*l2;
	uint8_t		*dirty;		/* per line */
	uint64_t	 ndirty;
	int		 hub_pending;
	int		 flushed;	/* since the last write */
	int		 l2_ok;		/* flushed, then invalidated */
	uint32_t	 bind;
	uint32_t	 window;
	int		 bound;
	int		 binds;		/* writes of the bind, bit 31 set */
	int		 bind_busy;	/* reads of 0xb80f50 still busy */
	uint64_t	 pd3;		/* the bound instance block's root */
	uint32_t	 pdb;		/* 0xb830a0 */
	int		 tlbs;		/* invalidates run */
	int64_t		*map;		/* the TLB: BAR1 page to VRAM, or -1 */
	int		 nwr;		/* register writes */
	uint32_t	 size_mb;
	uint32_t	 wpr2, vpr, plm, lock_lo, lock_hi;
	uint64_t	 locked;	/* VRAM from here is the lock's */
	uint32_t	 scratch[64];	/* 0x1400 .. 0x14fc */
	uint64_t	 us;
	uint8_t		*bw, *br;	/* BAR1, a word */
	uint8_t		*pw, *pr;	/* PRAMIN, 4 bytes */
	int		 mut_pte_done;
	int		 refused;	/* the walk or the block refused */
	struct faults	 f;
	int		 nerr;
	char		 err[256];
};

static struct fake	fk;

static void
ferr(const char *fmt, ...)
{
	va_list	ap;

	if (fk.nerr++ == 0) {
		va_start(ap, fmt);
		(void)vsnprintf(fk.err, sizeof(fk.err), fmt, ap);
		va_end(ap);
	}
}

/* The TLB empty: no BAR1 page maps. */
static void
tlb_drop(void)
{
	size_t	p;

	for (p = 0; p < VSIZE / PAGE * 4; p++)
		fk.map[p] = -1;
}

static void
fake_init(uint64_t vsize, uint64_t bar1_len)
{
	static int	once;

	if (!once) {
		fk.vram = calloc(1, VSIZE);
		fk.l2 = calloc(1, VSIZE);
		fk.dirty = calloc(1, VSIZE / LINE);
		fk.bw = calloc(1, VSIZE / 8);
		fk.br = calloc(1, VSIZE / 8);
		fk.pw = calloc(1, VSIZE / 4);
		fk.pr = calloc(1, VSIZE / 4);
		fk.map = calloc(VSIZE / PAGE * 4, sizeof(*fk.map));
		if (fk.vram == NULL || fk.l2 == NULL || fk.dirty == NULL ||
		    fk.bw == NULL || fk.br == NULL || fk.pw == NULL ||
		    fk.pr == NULL || fk.map == NULL)
			err(1, "calloc");
		once = 1;
	}
	memset(fk.vram, 0xa5, VSIZE);
	memset(fk.dirty, 0, VSIZE / LINE);
	memset(fk.bw, 0, VSIZE / 8);
	memset(fk.br, 0, VSIZE / 8);
	memset(fk.pw, 0, VSIZE / 4);
	memset(fk.pr, 0, VSIZE / 4);
	fk.vsize = vsize;
	fk.bar1_len = bar1_len;
	fk.ndirty = 0;
	fk.hub_pending = fk.flushed = fk.l2_ok = 0;
	fk.bind = fk.window = 0;
	fk.bound = fk.binds = fk.bind_busy = fk.tlbs = fk.nwr = 0;
	fk.pd3 = fk.pdb = 0;
	tlb_drop();
	fk.size_mb = (uint32_t)(vsize >> 20);
	fk.wpr2 = 0;
	fk.vpr = 0;
	fk.plm = 1;
	fk.lock_lo = fk.lock_hi = 0;	/* at reset: no lock */
	fk.locked = vsize;
	memset(fk.scratch, 0xee, sizeof(fk.scratch));
	fk.us = 0;
	fk.mut_pte_done = 0;
	fk.refused = 0;
	memset(&fk.f, 0, sizeof(fk.f));
	fk.f.drop_page = fk.f.alias_from = fk.f.alias_to = -1;
	fk.nerr = 0;
	fk.err[0] = '\0';
}

/* The fake's MMU_LOCK from lo to the end of hi's 4 KiB page. */
static void
fake_lock(uint64_t lo, uint64_t hi)
{
	fk.lock_lo = (uint32_t)((lo >> 12) << 4);
	fk.lock_hi = (uint32_t)((hi >> 12) << 4);
	fk.locked = lo;
}

/*
 * The reset after: the L2's lines and the TLB lost, BAR1 off, the window
 * 0.
 */
static void
fake_reset(void)
{
	memset(fk.dirty, 0, VSIZE / LINE);
	fk.ndirty = 0;
	fk.hub_pending = fk.flushed = fk.l2_ok = 0;
	fk.bind = fk.window = 0;
	fk.bound = fk.bind_busy = 0;
	tlb_drop();
}

/* The coherent view the MMU walks: the L2's line, else VRAM. */
static uint64_t
view64(uint64_t a)
{
	uint64_t	v;

	if (a + 8 > fk.vsize) {
		ferr("the walk read past VRAM at 0x%llx",
		    (unsigned long long)a);
		return (0);
	}
	memcpy(&v, (fk.dirty[a / LINE] ? fk.l2 : fk.vram) + a, 8);
	return (v);
}

static void
store(uint64_t a, const void *p, size_t n)
{
	uint64_t	l = a / LINE;

	if (a + n > fk.vsize) {
		ferr("a write past VRAM at 0x%llx", (unsigned long long)a);
		return;
	}
	if (a + n > fk.locked) {
		ferr("a write into the locked range at 0x%llx",
		    (unsigned long long)a);
		return;
	}
	if (fk.f.drop_page >= 0 && a / PAGE == (uint64_t)fk.f.drop_page)
		return;
	if (!fk.dirty[l]) {
		memcpy(fk.l2 + l * LINE, fk.vram + l * LINE, LINE);
		fk.dirty[l] = 1;
		fk.ndirty++;
	}
	memcpy(fk.l2 + a, p, n);
	fk.hub_pending = 1;
	fk.flushed = fk.l2_ok = 0;
}

/* A read of the program's: VRAM itself, never the L2's dirty line. */
static void
load(uint64_t a, void *p, size_t n)
{
	if (a + n > fk.vsize || a + n > fk.locked) {
		ferr("a read past VRAM or in the lock at 0x%llx",
		    (unsigned long long)a);
		memset(p, 0, n);
		return;
	}
	if (fk.dirty[a / LINE])
		ferr("a read from a line the L2 holds dirty, 0x%llx",
		    (unsigned long long)a);
	else if (!fk.l2_ok)
		ferr("a read before the L2 was flushed and dropped, 0x%llx",
		    (unsigned long long)a);
	memcpy(p, fk.vram + a, n);
}

static void
l2_flush(void)
{
	uint64_t	l;

	if (fk.hub_pending)
		ferr("an L2 flush with writes still in the hub");
	if (!fk.f.l2_noop)
		for (l = 0; fk.ndirty != 0 && l < fk.vsize / LINE; l++)
			if (fk.dirty[l]) {
				memcpy(fk.vram + l * LINE, fk.l2 + l * LINE,
				    LINE);
				fk.dirty[l] = 0;
				fk.ndirty--;
			}
	fk.flushed = fk.ndirty == 0;
}

/*
 * A word of the instance block, the one fk.f.inst_off names made wrong:
 * as a program that left that field out would leave it.
 */
static uint32_t
inst32(uint64_t inst, uint32_t off)
{
	uint64_t	w = view64(inst + (off & ~7U));
	uint32_t	v = (uint32_t)(off & 4 ? w >> 32 : w);

	return (fk.f.inst_off != 0 && off == fk.f.inst_off ? v ^ 1 : v);
}

/* The instance block at inst holds every field of gv100_vmm_join. */
static int
inst_ok(uint64_t inst, uint64_t *pd3)
{
	uint64_t	root;
	uint32_t	i, s;

	root = inst32(inst, 0x200) | (uint64_t)inst32(inst, 0x204) << 32;
	if ((root & 0x3) != 0 || (root & (1 << 10)) == 0 ||
	    (root & (1 << 11)) == 0 ||
	    (inst32(inst, 0x208) | (uint64_t)inst32(inst, 0x20c) << 32) !=
	    fk.bar1_len - 1 || inst32(inst, 0x21c) != 0 ||
	    inst32(inst, 0x298) != 1 || inst32(inst, 0x29c) != 0)
		return (0);
	for (i = 0; i < 64; i++) {
		s = 0x2a0 + i * 0x10;
		if (inst32(inst, s) != (i == 0 ? (uint32_t)root : 1) ||
		    inst32(inst, s + 4) != (i == 0 ? (uint32_t)(root >> 32) :
		    1) || inst32(inst, s + 8) != 0)
			return (0);
	}
	*pd3 = root & ~0xfffULL;
	return (1);
}

/* A PDE's table: VRAM aperture alone among its flags; else refused. */
static int
pde(uint64_t e, uint64_t *next)
{
	if (e == 0)
		return (0);
	if ((e & 0xff) != 0x2) {
		ferr("a PDE not VRAM, or with a flag: 0x%llx",
		    (unsigned long long)e);
		fk.refused = 1;
		return (0);
	}
	*next = (e & ~0xffULL) << 4;
	return (1);
}

/*
 * The bind: the instance block read, its root kept for the TLB's walk.
 * It walks nothing: the TLB keeps the map it had.
 */
static void
bar1_bind(uint32_t v)
{
	if (fk.hub_pending)
		ferr("a bind with the tables still in the hub");
	if (fk.bind_busy)
		ferr("a bind before the last one's wait");
	fk.bind = v;
	fk.bind_busy = 2;
	if (v & BIND_ON)
		fk.binds++;
	fk.bound = (v & BIND_ON) != 0 && !fk.f.bind_dead;
	if (fk.bound && !inst_ok((uint64_t)(v & 0x0fffffff) << 12, &fk.pd3)) {
		ferr("an instance block without every field of "
		    "gv100_vmm_join");
		fk.refused = 1;
		fk.bound = 0;
	}
}

/*
 * The TLB invalidate: BAR1's map walked again from the bound root, which
 * 0xb830a0 must name, as the MMU walks.
 */
static void
walk(void)
{
	uint64_t	pd2, pd1, pd0, va, e, hi, a;
	uint64_t	p;

	if (fk.hub_pending || fk.bind_busy)
		ferr("a TLB invalidate before the hub's flush or the bind's "
		    "wait");
	if ((uint64_t)fk.pdb << 8 != fk.pd3) {
		ferr("a TLB invalidate of another root: 0x%x", fk.pdb);
		return;
	}
	if (fk.f.tlb_once && fk.tlbs != 0)
		return;
	fk.tlbs++;
	tlb_drop();
	for (p = 0; p < fk.bar1_len / PAGE; p++) {
		va = p * PAGE;
		e = view64(fk.pd3 + ((va >> 47) & 3) * 8) | fk.f.pde_bits;
		if (!pde(e, &pd2) ||
		    !pde(view64(pd2 + ((va >> 38) & 0x1ff) * 8), &pd1) ||
		    !pde(view64(pd1 + ((va >> 29) & 0x1ff) * 8), &pd0))
			continue;
		e = view64(pd0 + ((va >> 21) & 0xff) * 16);
		hi = view64(pd0 + ((va >> 21) & 0xff) * 16 + 8);
		if (!fk.mut_pte_done && e != 0) {
			e |= fk.f.pte_bits;
			fk.mut_pte_done = 1;
		}
		if (hi != 0)
			ferr("a PD0 entry with a small-page table");
		if (e == 0)
			continue;
		if ((e & 0x6f) != 0x1 || (e >> 56) != 0) {
			ferr("a PTE not valid VRAM kind 0, or volatile, "
			    "privileged or read-only: 0x%llx",
			    (unsigned long long)e);
			fk.refused = 1;
			continue;
		}
		a = (e & 0x00ffffffffffff00ULL) << 4;
		if (a % PAGE != 0 || a + PAGE > fk.vsize) {
			ferr("a PTE past VRAM: 0x%llx", (unsigned long long)e);
			continue;
		}
		fk.map[p] = (int64_t)a;
	}
}

static uint64_t
pramin_addr(uint32_t off)
{
	return (((uint64_t)fk.window << 16) + (off - 0x700000));
}

static uint32_t
f_rd(void *arg, uint32_t off)
{
	uint64_t	a;
	uint32_t	v;

	(void)arg;
	if (off >= 0x700000 && off < 0x800000) {
		a = pramin_addr(off);
		load(a, &v, 4);
		if (a / 4 < VSIZE / 4)
			fk.pr[a / 4]++;
		return (v);
	}
	if (off >= 0x1400 && off < 0x1500)
		return (fk.scratch[(off - 0x1400) / 4]);
	switch (off) {
	case 0xb80f40:
		return (fk.f.bind_lost ? fk.bind & ~BIND_ON : fk.bind);
	case 0x001700:
		return (fk.window);
	case 0xb80f50:
		if (fk.bind_busy > 0 && off != fk.f.stuck) {
			fk.bind_busy--;
			return (0x3);
		}
		/* FALLTHROUGH */
	case 0x070000:
	case 0x070004:
	case 0x070010:
	case 0xb830b0:
		if (off != fk.f.stuck)
			return (0);
		return (off == 0xb830b0 ? BIND_ON : 0x3);
	case 0x118128:
		return (fk.f.devinit_never ? 0 : 1);
	case 0x118234:
		return (fk.f.devinit_never ? 0 : 0xff);
	case 0x1183a4:
		return (fk.size_mb);
	case 0x1fa828:
		return (fk.wpr2);
	case 0x1fa80c:
		return (fk.vpr);
	case 0x1fa7c8:
		return (fk.plm);
	case 0x1fa82c:
		return (fk.lock_lo);
	case 0x1fa830:
		return (fk.lock_hi);
	}
	ferr("a read of a register the backend has no use for: 0x%x", off);
	return (0);
}

static void
f_wr(void *arg, uint32_t off, uint32_t v)
{
	uint64_t	a;

	(void)arg;
	fk.nwr++;
	if (off >= 0x88000 && off < 0x8c000) {
		ferr("a write into the config mirrors: 0x%x", off);
		return;
	}
	if (off >= 0x700000 && off < 0x800000) {
		a = pramin_addr(off);
		if ((fk.bound || fk.bind_busy) && a < T)
			ferr("region T written through PRAMIN with BAR1 on, "
			    "or before the unbind's wait");
		store(a, &v, 4);
		if (a / 4 < VSIZE / 4)
			fk.pw[a / 4]++;
		return;
	}
	if (off >= 0x1400 && off < 0x1500) {
		if (off != fk.f.ro_reg)
			fk.scratch[(off - 0x1400) / 4] = v;
		return;
	}
	switch (off) {
	case 0x001700:
		fk.window = v;
		return;
	case 0x070000:
		fk.hub_pending = 0;
		return;
	case 0x070010:
		l2_flush();
		return;
	case 0x070004:
		fk.l2_ok = fk.flushed && !fk.hub_pending;
		return;
	case 0xb80f40:
		bar1_bind(v);
		return;
	case 0xb830a0:
		fk.pdb = v;
		return;
	case 0xb830a4:
		if (v != 0)
			ferr("a TLB root above 4 GiB: 0x%x", v);
		return;
	case 0xb830b0:
		if ((v & BIND_ON) && fk.bound)
			walk();
		return;
	}
	ferr("a write of a register the backend has no use for: 0x%x", off);
}

/* A BAR1 offset to VRAM, or -1 with the fault said. */
static int64_t
bar1(uint64_t o, const char *what)
{
	if (!fk.bound || fk.bind_busy) {
		ferr("a BAR1 %s with BAR1 off, or before the bind's wait",
		    what);
		return (-1);
	}
	if (o >= fk.bar1_len || fk.map[o / PAGE] < 0) {
		ferr("a BAR1 %s to a page it does not map: 0x%llx", what,
		    (unsigned long long)o);
		return (-1);
	}
	return (fk.map[o / PAGE] + (int64_t)(o % PAGE));
}

static void
f_fill(void *arg, uint64_t off, uint64_t len, uint64_t va,
    const struct scrub_key *k)
{
	uint64_t	i, w;
	int64_t		a;

	(void)arg;
	for (i = 0; i < len; i += 8) {
		if ((a = bar1(off + i, "write")) < 0)
			return;
		if ((uint64_t)a != va + i)
			ferr("the pattern of 0x%llx written at 0x%llx",
			    (unsigned long long)(va + i), (long long)a);
		if (fk.f.alias_from >= 0 &&
		    (uint64_t)a / PAGE == (uint64_t)fk.f.alias_from)
			a = fk.f.alias_to * (int64_t)PAGE + a % PAGE;
		fk.bw[a / 8]++;
		if (fk.f.drop_bar1)
			continue;
		w = scrub_word(k, va + i);
		store((uint64_t)a, &w, 8);
	}
}

static uint64_t
f_check(void *arg, uint64_t off, uint64_t len, uint64_t va,
    const struct scrub_key *k, uint64_t *first)
{
	uint64_t	i, w, bad = 0;
	int64_t		a;

	(void)arg;
	for (i = 0; i < len; i += 8) {
		if ((a = bar1(off + i, "read")) < 0) {
			w = ~0ULL;
		} else {
			fk.br[a / 8]++;
			load((uint64_t)a, &w, 8);
		}
		if (w != scrub_word(k, va + i) && bad++ == 0)
			*first = va + i;
	}
	return (bad);
}

static uint64_t
f_peek(void *arg, uint64_t off)
{
	(void)arg;
	ferr("the Ada's backend peeked at its window: 0x%llx",
	    (unsigned long long)off);
	return (0);
}

static uint64_t
f_ms(void *arg)
{
	(void)arg;
	return (fk.us++ / 1000);
}

static void
f_nap(void *arg, unsigned int ms)
{
	(void)arg;
	fk.us += (uint64_t)ms * 1000;
}

static const struct scrub_io	fake_io = {
	&fk, 0, f_rd, f_wr, f_fill, f_check, f_peek, f_ms, f_nap
};

static struct scrub_report	rep;
static struct scrub_key		key = { 0x0123456789abcdefULL,
				    0xfedcba9876543210ULL };
static int			sized;

static int
f_said(struct scrub_run *run)
{
	(void)run;
	sized++;
	return (0);
}

/* A run of the Ada's backend on the fake, with regs. */
static void
ada(const struct scrub_reg *regs, size_t nregs)
{
	struct scrub_io		io = fake_io;
	struct scrub_run	run;

	io.win_len = fk.bar1_len;
	memset(&rep, 0, sizeof(rep));
	rep.first = ~0ULL;
	memset(&run, 0, sizeof(run));
	run.io = &io;
	run.key = key;
	run.rep = &rep;
	run.regs = regs;
	run.nregs = nregs;
	run.said_size = f_said;
	sized = 0;
	ada_run(&run);
}

/*
 * After the reset: every word of VRAM below lim holds the pattern, but
 * those in [skip_lo, skip_hi): the number that do not.
 */
static uint64_t
vram_stale(uint64_t lim, uint64_t skip_lo, uint64_t skip_hi)
{
	uint64_t	a, w, bad = 0;

	for (a = 0; a < lim; a += 8) {
		if (a >= skip_lo && a < skip_hi)
			continue;
		memcpy(&w, fk.vram + a, 8);
		if (w != scrub_word(&key, a))
			bad++;
	}
	return (bad);
}

/*
 * Every word below top was written once and read once, through BAR1
 * outside region T and the last part of a page, through PRAMIN inside
 * them (each half once), but the bind check's word, which BAR1 reads
 * twice: 1, else the first word that was not.
 */
static int
counts_ok(uint64_t top, uint64_t *bad)
{
	uint64_t	a, tail = top & ~(PAGE - 1);
	int		pr;

	for (a = 0; a < top; a += 8) {
		pr = a < T || a >= tail;
		if (pr && fk.bw[a / 8] == 0 && fk.br[a / 8] == 0 &&
		    fk.pr[a / 4] == 1 && fk.pr[a / 4 + 1] == 1 &&
		    fk.pw[a / 4] >= 1)
			continue;
		if (!pr && fk.bw[a / 8] == 1 && fk.br[a / 8] == 1 &&
		    fk.pr[a / 4] == 0)
			continue;
		if (!pr && fk.bw[a / 8] == 1 && fk.br[a / 8] == 2 &&
		    a % fk.bar1_len == (a < fk.bar1_len ? T : 0))
			continue;
		*bad = a;
		return (0);
	}
	return (1);
}

static int
clean(void)
{
	if (fk.nerr != 0)
		tally_detail("the fake: %s (%d)", fk.err, fk.nerr);
	return (fk.nerr == 0);
}

static void
test_clean(void)
{
	uint64_t	bad = 0;
	int		ok;

	fake_init(VSIZE, VSIZE);
	ada(NULL, 0);
	ok = clean() && rep.reason == SCRUB_R_OK && sized == 1 &&
	    rep.size == VSIZE && rep.parts == 1 && rep.written == VSIZE &&
	    rep.verified == VSIZE && rep.mismatched == 0 &&
	    rep.left[0].len == 0;
	tally_check(ok, "a clean run on the fake: every byte written and "
	    "verified, no mismatch, no remainder, one part, SIZE once");
	if (!ok)
		tally_detail("reason %u written %llu verified %llu mism %llu",
		    rep.reason, (unsigned long long)rep.written,
		    (unsigned long long)rep.verified,
		    (unsigned long long)rep.mismatched);
	ok = counts_ok(VSIZE, &bad);
	tally_check(ok, "every word written once and read once (the fake "
	    "counts), region T through PRAMIN alone, after BAR1 is off");
	if (!ok)
		tally_detail("word 0x%llx: bar1 w%u r%u, pramin w%u r%u",
		    (unsigned long long)bad, fk.bw[bad / 8], fk.br[bad / 8],
		    fk.pw[bad / 4], fk.pr[bad / 4]);
	tally_check(clean() && (fk.bind & BIND_ON) == 0 && fk.window == 0 &&
	    fk.ndirty == 0, "at its end BAR1 is off, the window 0, and no "
	    "dirty line waits in the L2 for the reset");
	fake_reset();
	bad = vram_stale(VSIZE, 0, 0);
	tally_check(bad == 0, "after the reset drops the L2, VRAM holds the "
	    "run's pattern at every word");
	if (bad != 0)
		tally_detail("%llu words stale", (unsigned long long)bad);
}

static void
test_mmu(void)
{
	static const uint32_t	fields[] = { 0x200, 0x208, 0x21c, 0x298,
	    0x2a0, 0x2b0, 0x2a8 };
	static const struct {
		uint64_t	 bits;
		const char	*what;
	} pte[] = {
		{ 1ULL << 2, "aperture" }, { 1ULL << 3, "volatile" },
		{ 1ULL << 5, "privileged" }, { 1ULL << 6, "read-only" },
		{ 1ULL << 56, "kind" },
	};
	static const struct {
		uint32_t	 reg;
		uint32_t	 why;
	} stuck[] = {
		{ 0x070000, SCRUB_R_FLUSH }, { 0x070010, SCRUB_R_FLUSH },
		{ 0x070004, SCRUB_R_FLUSH }, { 0xb830b0, SCRUB_R_FLUSH },
		{ 0xb80f50, SCRUB_R_BAR1 },
	};
	static const uint64_t	bar1[] = { 2 * MIB, 5 * MIB,
	    509 * 512 * MIB };
	size_t	i;
	int	ok = 1;

	/* The fake itself refuses what the program must not write. */
	for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		fake_init(VSIZE, VSIZE);
		fk.f.inst_off = fields[i];
		ada(NULL, 0);
		if (!fk.refused || rep.reason != SCRUB_R_BAR1)
			ok = 0;
	}
	tally_check(ok, "the fake refuses an instance block without a field "
	    "of gv100_vmm_join, and the run ends \"bar1\"");
	ok = 1;
	for (i = 0; i < sizeof(pte) / sizeof(pte[0]); i++) {
		fake_init(VSIZE, VSIZE);
		fk.f.pte_bits = pte[i].bits;
		ada(NULL, 0);
		if (!fk.refused) {
			tally_detail("a PTE's %s was taken", pte[i].what);
			ok = 0;
		}
	}
	fake_init(VSIZE, VSIZE);
	fk.f.pde_bits = 1ULL << 2;	/* aperture 3 */
	ada(NULL, 0);
	tally_check(ok && fk.refused && rep.reason == SCRUB_R_BAR1,
	    "the fake refuses a PDE or PTE not VRAM, kind not 0, volatile, "
	    "privileged or read-only");

	fake_init(VSIZE, VSIZE);
	fk.f.bind_dead = 1;
	ada(NULL, 0);
	tally_check(rep.reason == SCRUB_R_BAR1 && rep.written == 0 &&
	    (fk.bind & BIND_ON) == 0 && fk.window == 0,
	    "a bind that does not take: \"bar1\", nothing written, BAR1 off");

	fake_init(VSIZE, VSIZE);
	fk.f.bind_lost = 1;
	ada(NULL, 0);
	tally_check(rep.reason == SCRUB_R_BAR1 && rep.written == 0 &&
	    (fk.bind & BIND_ON) == 0 && fk.window == 0,
	    "a bind that maps but reads back with bit 31 clear: \"bar1\", "
	    "nothing written, BAR1 off");

	ok = 1;
	for (i = 0; i < sizeof(stuck) / sizeof(stuck[0]); i++) {
		fake_init(VSIZE, VSIZE);
		fk.f.stuck = stuck[i].reg;
		ada(NULL, 0);
		if (rep.reason != stuck[i].why || rep.written != 0 ||
		    (fk.bind & BIND_ON) != 0 || fk.window != 0 ||
		    fk.us < 2000 * 1000) {
			tally_detail("0x%x stuck: reason %u written %llu, "
			    "%llu us", stuck[i].reg, rep.reason,
			    (unsigned long long)rep.written,
			    (unsigned long long)fk.us);
			ok = 0;
		}
	}
	tally_check(ok, "the hub, an L2 flush, an L2 invalidate or the TLB "
	    "busy past 2 s of the fake clock: \"flush\"; the bind's wait: "
	    "\"bar1\"; each with nothing written, BAR1 off, the window 0");

	ok = 1;
	for (i = 0; i < sizeof(bar1) / sizeof(bar1[0]); i++) {
		fake_init(VSIZE, bar1[i]);
		ada(NULL, 0);
		if (rep.reason != SCRUB_R_BAR1 || rep.written != 0 ||
		    fk.binds != 0 || fk.nerr != 0)
			ok = 0;
	}
	tally_check(ok, "a BAR1 of 2 MiB, of 5 MiB, or wanting 509 PD0 "
	    "tables: \"bar1\", no table written, no bind");

	fake_init(VSIZE, VSIZE);
	fk.bind = BIND_ON;
	ada(NULL, 0);
	ok = rep.reason == SCRUB_R_RESET && sized == 0 && fk.nwr == 0;
	fake_init(VSIZE, VSIZE);
	fk.window = 3;
	ada(NULL, 0);
	tally_check(ok && rep.reason == SCRUB_R_RESET && fk.window == 3 &&
	    fk.nwr == 0, "0xb80f40 bit 31 set, or 0x1700 nonzero, at start: "
	    "\"reset incomplete\", and no register written");
}

static void
test_faults(void)
{
	uint64_t	words = PAGE / 8, mapped;
	int		ok;

	fake_init(VSIZE, VSIZE);
	fk.f.drop_page = 5;
	ada(NULL, 0);
	tally_check(fk.nerr == 0 && rep.reason == SCRUB_R_OK &&
	    rep.mismatched == words && rep.first == 5 * PAGE,
	    "a card that drops one 2 MiB page's writes: its words "
	    "mismatched, the first address right");

	fake_init(VSIZE, VSIZE);
	fk.f.alias_from = 7;
	fk.f.alias_to = 3;
	ada(NULL, 0);
	ok = rep.reason == SCRUB_R_OK && rep.mismatched == 2 * words &&
	    rep.first == 3 * PAGE;
	tally_check(ok, "a card that maps two pages to one: mismatches at "
	    "both");
	if (!ok)
		tally_detail("mismatched %llu first 0x%llx",
		    (unsigned long long)rep.mismatched,
		    (unsigned long long)rep.first);

	/* Seed A's pattern in VRAM, every BAR1 write lost. */
	mapped = (VSIZE - T - 0) / 8;
	fake_init(VSIZE, VSIZE);
	key.k0 ^= 0x5555;
	ada(NULL, 0);
	key.k0 ^= 0x5555;
	fake_reset();
	fk.f.drop_bar1 = 1;
	memset(fk.bw, 0, VSIZE / 8);
	ada(NULL, 0);
	ok = rep.mismatched == mapped - 1 && rep.first == T + 8;
	fake_reset();
	fk.f.drop_bar1 = 1;
	key.k0 ^= 0x5555;
	ada(NULL, 0);
	key.k0 ^= 0x5555;
	tally_check(ok && rep.reason == SCRUB_R_OK && rep.mismatched == 0,
	    "VRAM with seed A's pattern, every write lost: seed B finds "
	    "every word (but the bind check's), seed A none (why the seed is "
	    "new each run)");

	fake_init(VSIZE, VSIZE);
	fk.f.l2_noop = 1;
	ada(NULL, 0);
	tally_check(fk.nerr != 0 && strstr(fk.err, "dirty") != NULL,
	    "control: an L2 flush the card ignores, and the fake sees the "
	    "read come from a dirty line");
}

static void
test_locks(void)
{
	static const struct {
		uint32_t	lo;
		uint32_t	hi;
	} none[] = {
		{ 0, 0 }, { 0, (VSIZE - 0x1000) >> 8 }, { 0x10, 0 },
		{ VSIZE >> 8, VSIZE >> 8 },
	};
	size_t		i;
	uint64_t	lo = 29 * MIB, bad = 0;
	int		ok;

	fake_init(VSIZE, VSIZE);
	fk.wpr2 = 0x1234;
	ada(NULL, 0);
	ok = rep.reason == SCRUB_R_WPR2 && rep.locks[0] == 0x1234 &&
	    rep.written == 0 && fk.nerr == 0;
	fake_init(VSIZE, VSIZE);
	fk.vpr = 0x10;
	ada(NULL, 0);
	ok = ok && rep.reason == SCRUB_R_VPR && rep.locks[1] == 0x10 &&
	    rep.written == 0 && fk.nerr == 0;
	fake_init(VSIZE, VSIZE);
	fk.plm = 0;
	ada(NULL, 0);
	ok = ok && rep.reason == SCRUB_R_LOCK && rep.left[0].len == 0;
	tally_check(ok && rep.written == 0 && fk.nerr == 0,
	    "WPR2 set: \"WPR2 locked\"; VPR locked: \"VPR locked\"; "
	    "MMU_LOCK's PLM clear: \"lock unreadable\"; nothing written");

	fake_init(VSIZE, VSIZE);
	fake_lock(lo, VSIZE - 0x1000);
	ada(NULL, 0);
	ok = clean() && rep.reason == SCRUB_R_OK &&
	    rep.left[0].off == lo && rep.left[0].len == VSIZE - lo &&
	    rep.left[0].kind == SCRUB_K_MMU_LOCK && rep.left[1].len == 0 &&
	    rep.written == lo && rep.verified == lo &&
	    rep.mismatched == 0 && counts_ok(lo, &bad);
	fake_reset();
	tally_check(ok && vram_stale(lo, 0, 0) == 0,
	    "MMU_LOCK set: its range the remainder, MMU_LOCK at the top, "
	    "never touched; the last part of a page below it through "
	    "PRAMIN");
	if (!ok)
		tally_detail("left 0x%llx+0x%llx written %llu bad 0x%llx",
		    (unsigned long long)rep.left[0].off,
		    (unsigned long long)rep.left[0].len,
		    (unsigned long long)rep.written,
		    (unsigned long long)bad);

	/*
	 * No lock: nouveau's, a low bound of 0 or a high bound below it;
	 * the design's, a low bound at the size.
	 */
	ok = 1;
	for (i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
		fake_init(VSIZE, VSIZE);
		fk.lock_lo = none[i].lo;
		fk.lock_hi = none[i].hi;
		ada(NULL, 0);
		if (!clean() || rep.reason != SCRUB_R_OK ||
		    rep.left[0].len != 0 || rep.written != VSIZE ||
		    rep.mismatched != 0)
			ok = 0;
	}
	tally_check(ok, "MMU_LOCK's bounds both 0, the low 0 with a high, "
	    "a high below the low, or a low at the size: no lock, every byte "
	    "written, clean");

	fake_init(VSIZE, VSIZE);
	fake_lock(lo, VSIZE - 2 * 0x1000);
	ada(NULL, 0);
	tally_check(rep.reason == SCRUB_R_LOCK_TOP && rep.written == 0 &&
	    rep.left[0].len == 0 && fk.binds == 0 && fk.nerr == 0,
	    "MMU_LOCK whose high bound's page ends 4 KiB below the size: "
	    "\"MMU_LOCK ends below the size\", nothing written");

	fake_init(VSIZE, VSIZE);
	fk.f.devinit_never = 1;
	ada(NULL, 0);
	tally_check(rep.reason == SCRUB_R_DEVINIT && sized == 0 &&
	    fk.us >= 4000 * 1000 && fk.us < 4100 * 1000,
	    "devinit never done: \"devinit\" after 4 s of the fake clock");

	fake_init(VSIZE, VSIZE);
	fk.size_mb = 0;
	ada(NULL, 0);
	ok = rep.reason == SCRUB_R_SIZE;
	fake_init(VSIZE, VSIZE);
	fk.size_mb = 64 * 1024 + 1;
	ada(NULL, 0);
	tally_check(ok && rep.reason == SCRUB_R_SIZE && rep.written == 0 &&
	    fk.nerr == 0, "a size of 0, or above 64 GiB: \"size\"");
}

static void
test_parts(void)
{
	uint64_t	bad = 0;
	int		ok;

	fake_init(VSIZE, VSIZE / 2);
	ada(NULL, 0);
	ok = clean() && rep.reason == SCRUB_R_OK && rep.parts == 2 &&
	    fk.binds == 2 && fk.tlbs == 2 &&
	    rep.written == VSIZE && rep.verified == VSIZE &&
	    rep.mismatched == 0 && counts_ok(VSIZE, &bad);
	fake_reset();
	tally_check(ok && vram_stale(VSIZE, 0, 0) == 0,
	    "VRAM larger than BAR1: one pass a part, each with its tables, "
	    "every byte once");
	if (!ok)
		tally_detail("parts %u, word 0x%llx", rep.parts,
		    (unsigned long long)bad);

	/* A BAR1 that does not divide the top: no part without a page. */
	fake_init(VSIZE, 10 * MIB);
	fake_lock(31 * MIB, VSIZE - 0x1000);
	ada(NULL, 0);
	ok = clean() && rep.reason == SCRUB_R_OK && rep.parts == 3 &&
	    fk.binds == 3 && rep.written == 31 * MIB &&
	    rep.verified == 31 * MIB && rep.mismatched == 0 &&
	    counts_ok(31 * MIB, &bad);
	fake_reset();
	tally_check(ok && vram_stale(31 * MIB, 0, 0) == 0,
	    "a BAR1 of 10 MiB under a top of 31 MiB: three parts, each bound "
	    "once, the last MiB through PRAMIN, every byte once");
	if (!ok)
		tally_detail("parts %u binds %d, word 0x%llx", rep.parts,
		    fk.binds, (unsigned long long)bad);

	fake_init(VSIZE, VSIZE / 2);
	fk.f.tlb_once = 1;
	ada(NULL, 0);
	tally_check(rep.reason == SCRUB_R_BAR1 && rep.parts == 2 &&
	    rep.written == VSIZE / 2 - T && (fk.bind & BIND_ON) == 0,
	    "control: a TLB that keeps part 1's map after part 2's "
	    "invalidate, and part 2's bind check fails, \"bar1\"");
}

static void
test_scratch(void)
{
	static const struct scrub_reg	regs[] = {
		{ 0x1400, 0 }, { 0x1404, 0x5a5a5a5a }, { 0x14fc, 7 },
	};
	int				ok;

	fake_init(VSIZE, VSIZE);
	ada(regs, 3);
	ok = clean() && rep.regs_written == 0x7 &&
	    rep.regs_verified == 0x7 && fk.scratch[0] == 0 &&
	    fk.scratch[1] == 0x5a5a5a5a && fk.scratch[63] == 7;
	fake_init(VSIZE, VSIZE);
	fk.f.ro_reg = 0x1404;
	ada(regs, 3);
	tally_check(ok && rep.regs_written == 0x7 &&
	    rep.regs_verified == 0x5,
	    "the scratch registers on the list written to their cold values "
	    "and read back; one that keeps its value is not verified");
}

static void
test_challenge(void)
{
	struct scrub_io		io = fake_io;
	struct scrub_run	run;
	uint64_t		addr[SCRUB_WORDS], word[SCRUB_WORDS];
	uint64_t		lo = 29 * MIB;
	unsigned int		before[SCRUB_WORDS];
	size_t			i;
	int			ok = 1;

	fake_init(VSIZE, VSIZE);
	fake_lock(lo, VSIZE - 0x1000);
	ada(NULL, 0);
	for (i = 0; i < SCRUB_WORDS; i++) {
		addr[i] = (i * 0x123456ULL * 8 + 8) % lo & ~7ULL;
		before[i] = fk.pr[addr[i] / 4];
	}
	addr[SCRUB_WORDS - 1] = lo + 8;	/* in the remainder */
	io.win_len = fk.bar1_len;
	memset(&run, 0, sizeof(run));
	run.io = &io;
	run.key = key;
	run.rep = &rep;
	ada_answer(&run, addr, word);
	for (i = 0; i < SCRUB_WORDS - 1; i++)
		if (word[i] != scrub_word(&key, addr[i]) ||
		    fk.pr[addr[i] / 4] != before[i] + 1)
			ok = 0;
	tally_check(ok && clean() && word[SCRUB_WORDS - 1] == 0 &&
	    fk.window == 0, "the challenge: each word read fresh through "
	    "PRAMIN, none in the remainder, the window 0 after");
}

/* The pattern through memory: pattern.c as it reads BAR1's map. */
static void
test_pattern(void)
{
	uint64_t	*m, first = 0, bad;
	size_t		 n = 4096;
	int		 ok;

	if ((m = aligned_alloc(64, n * 8)) == NULL)
		err(1, "aligned_alloc");
	scrub_fill(m + 1, (n - 2) * 8, 0x1008, &key);
	ok = m[1] == scrub_word(&key, 0x1008) &&
	    m[n - 2] == scrub_word(&key, 0x1008 + (n - 3) * 8) &&
	    scrub_check(m + 1, (n - 2) * 8, 0x1008, &key, &first) == 0;
	m[1000] ^= 1;
	m[n - 2] ^= 4;
	bad = scrub_check(m + 1, (n - 2) * 8, 0x1008, &key, &first);
	tally_check(ok && bad == 2 && first == 0x1008 + 999 * 8,
	    "pattern.c: the fill's words are scrub_word's, its MOVNTDQA "
	    "read counts each word that is not, the first's address right");
	free(m);
}

static uint8_t	*mem_win;

static void
m_fill(void *arg, uint64_t off, uint64_t len, uint64_t va,
    const struct scrub_key *k)
{
	(void)arg;
	scrub_fill(mem_win + off, len, va, k);
}

static uint64_t
m_check(void *arg, uint64_t off, uint64_t len, uint64_t va,
    const struct scrub_key *k, uint64_t *first)
{
	(void)arg;
	return (scrub_check(mem_win + off, len, va, k, first));
}

static uint64_t
m_peek(void *arg, uint64_t off)
{
	uint64_t	w;

	(void)arg;
	memcpy(&w, mem_win + off, 8);
	return (w);
}

static void
test_ivshmem(void)
{
	struct scrub_io		io = fake_io;
	struct scrub_run	run;
	uint64_t		addr[SCRUB_WORDS], word[SCRUB_WORDS], a;
	size_t			i, len = 4 * MIB;
	int			ok = 1;

	if ((mem_win = aligned_alloc(64, len)) == NULL)
		err(1, "aligned_alloc");
	memset(mem_win, 0x5c, len);
	io.win_len = len;
	io.fill = m_fill;
	io.check = m_check;
	io.peek = m_peek;
	memset(&rep, 0, sizeof(rep));
	memset(&run, 0, sizeof(run));
	run.io = &io;
	run.key = key;
	run.rep = &rep;
	run.said_size = f_said;
	sized = 0;
	ivshmem_run(&run);
	for (a = 0; a < len; a += 8)
		if (m_peek(NULL, a) != scrub_word(&key, a))
			ok = 0;
	for (i = 0; i < SCRUB_WORDS; i++)
		addr[i] = i * 8 * 4099;
	ivshmem_answer(&run, addr, word);
	for (i = 0; i < SCRUB_WORDS; i++)
		if (word[i] != scrub_word(&key, addr[i]))
			ok = 0;
	tally_check(ok && sized == 1 && rep.reason == 0 &&
	    rep.written == len && rep.verified == len &&
	    rep.mismatched == 0, "the test build's ivshmem backend: its "
	    "window the VRAM, every word the pattern, the challenge read "
	    "through it");
	free(mem_win);
}

/* The fake sysfs: one function each, under dir/sys/bus/pci/devices. */
static char	sysroot[256];

static void
put(const char *fn, const char *name, const char *v)
{
	char	p[512];
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/sys/bus/pci/devices/%s/%s", sysroot,
	    fn, name);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0 ||
	    write(fd, v, strlen(v)) != (ssize_t)strlen(v))
		err(1, "%s", p);
	(void)close(fd);
}

static void
function(const char *fn, const char *cls, const char *ven,
    const char *dev)
{
	char	p[512];

	(void)snprintf(p, sizeof(p), "%s/sys/bus/pci/devices/%s", sysroot, fn);
	if (mkdir(p, 0755) != 0)
		err(1, "%s", p);
	put(fn, "class", cls);
	put(fn, "vendor", ven);
	put(fn, "device", dev);
}

static void
sys_clear(void)
{
	char	cmd[600];

	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s/sys' && mkdir -p "
	    "'%s/sys/bus/pci/devices'", sysroot, sysroot);
	if (system(cmd) != 0)
		errx(1, "%s", cmd);
}

static void
test_find(void)
{
	char				 dir[512];
	const struct scrub_backend	*b;
	int				 ok;

	sys_clear();
	function("0000:00:01.0", "0x078000\n", "0x1af4\n", "0x1043\n");
	ok = scrub_find(sysroot, dir, sizeof(dir)) == NULL;
	function("0000:00:02.0", "0x030200\n", "0x10de\n", "0x28b8\n");
	b = scrub_find(sysroot, dir, sizeof(dir));
	tally_check(ok && b != NULL && b->run == ada_run &&
	    strstr(dir, "0000:00:02.0") != NULL,
	    "no display or accelerator function: none; the Ada's: its "
	    "backend and its directory");
	sys_clear();
	function("0000:00:02.0", "0x120000\n", "0x10de\n", "0x2684\n");
	ok = scrub_find(sysroot, dir, sizeof(dir)) == NULL;
	function("0000:00:03.0", "0x030200\n", "0x10de\n", "0x28b8\n");
	tally_check(ok && scrub_find(sysroot, dir, sizeof(dir)) == NULL,
	    "an accelerator of an unknown id: no backend; two GPU "
	    "functions: none");
}

static int
f_open(const struct scrub_backend *b, const char *dir, struct scrub_io *io)
{
	(void)b;
	(void)dir;
	*io = fake_io;
	io->win_len = fk.bar1_len;
	return (0);
}

/* One record off the monitor's end, its type: 0 for none. */
static int
take(int fd, void *rec)
{
	ssize_t	n = recv(fd, rec, SCRUB_REC, MSG_DONTWAIT | MSG_WAITALL);
	int	t;

	if (n != SCRUB_REC)
		return (0);
	for (t = 1; t <= SCRUB_ANSWER; t++)
		if (scrub_hdr_ok(rec, (uint16_t)t))
			return (t);
	return (0);
}

/* The program on a socket pair, the SEED and CHALLENGE sent first. */
static void
test_serve(void)
{
	struct scrub_seed	s;
	struct scrub_challenge	ch;
	union {
		struct scrub_size	sz;
		struct scrub_report	r;
		struct scrub_answer	a;
		uint8_t			b[SCRUB_REC];
	}			in;
	struct scrub_key	k;
	int			sv[2], ok, i, v, refused[2];

	sys_clear();
	function("0000:00:02.0", "0x030200\n", "0x10de\n", "0x28b8\n");

	/* One byte short: "seed", after the rest's wait. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	memset(&s, 0, sizeof(s));
	scrub_hdr_set(&s, SCRUB_SEED);
	memset(s.seed, 0x42, sizeof(s.seed));
	if (write(sv[0], &s, sizeof(s) - 1) != (ssize_t)sizeof(s) - 1)
		err(1, "write");
	fake_init(VSIZE, VSIZE);
	scrub_serve(sv[1], sysroot, f_open, 50);
	ok = take(sv[0], &in) == SCRUB_SIZE && take(sv[0], &in) ==
	    SCRUB_REPORT && in.r.reason == SCRUB_R_SEED && fk.us == 0;
	/* The REPORT as bytes: its reason at 240, its tail 0. */
	ok = ok && in.b[240] == SCRUB_R_SEED && in.b[241] == 0 &&
	    in.b[242] == 0 && in.b[243] == 0;
	for (i = 244; i < SCRUB_REC; i++)
		if (in.b[i] != 0)
			ok = 0;
	ok = ok && take(sv[0], &in) == 0;
	(void)close(sv[0]);
	(void)close(sv[1]);

	/*
	 * A byte of the SEED's tail set: "seed".  A CHALLENGE follows, so a
	 * program that took the SEED does not wait for one.
	 */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	memset(&ch, 0, sizeof(ch));
	scrub_hdr_set(&ch, SCRUB_CHALLENGE);
	memcpy(ch.seed, s.seed, sizeof(ch.seed));
	s.zero[sizeof(s.zero) - 1] = 1;
	if (write(sv[0], &s, sizeof(s)) != (ssize_t)sizeof(s) ||
	    write(sv[0], &ch, sizeof(ch)) != (ssize_t)sizeof(ch))
		err(1, "write");
	s.zero[sizeof(s.zero) - 1] = 0;
	scrub_serve(sv[1], sysroot, f_open, 50);
	ok = ok && take(sv[0], &in) == SCRUB_SIZE &&
	    take(sv[0], &in) == SCRUB_REPORT && in.r.reason == SCRUB_R_SEED &&
	    fk.us == 0;
	(void)close(sv[0]);
	(void)close(sv[1]);

	/* A wrong magic: "seed". */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	s.hdr.magic ^= 1;
	if (write(sv[0], &s, sizeof(s)) != (ssize_t)sizeof(s))
		err(1, "write");
	s.hdr.magic ^= 1;
	scrub_serve(sv[1], sysroot, f_open, 50);
	tally_check(ok && take(sv[0], &in) == SCRUB_SIZE &&
	    take(sv[0], &in) == SCRUB_REPORT && in.r.reason == SCRUB_R_SEED,
	    "a SEED one byte short, with a byte of its tail set, or with a "
	    "wrong magic: SIZE, then a REPORT \"seed\" (its reason at byte "
	    "240, its tail 0), and the card untouched");
	(void)close(sv[0]);
	(void)close(sv[1]);

	/* An unknown id: "no backend". */
	sys_clear();
	function("0000:00:02.0", "0x030000\n", "0x1002\n", "0x7480\n");
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	if (write(sv[0], &s, sizeof(s)) != (ssize_t)sizeof(s))
		err(1, "write");
	scrub_serve(sv[1], sysroot, f_open, 50);
	ok = take(sv[0], &in) == SCRUB_SIZE && take(sv[0], &in) ==
	    SCRUB_REPORT && in.r.reason == SCRUB_R_NO_BACKEND &&
	    memcmp(in.r.seed, s.seed, sizeof(s.seed)) == 0;
	(void)close(sv[0]);
	(void)close(sv[1]);
	sys_clear();
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	if (write(sv[0], &s, sizeof(s)) != (ssize_t)sizeof(s))
		err(1, "write");
	scrub_serve(sv[1], sysroot, f_open, 50);
	tally_check(ok && take(sv[0], &in) == SCRUB_SIZE &&
	    take(sv[0], &in) == SCRUB_REPORT &&
	    in.r.reason == SCRUB_R_NO_BACKEND,
	    "an unknown id, or no display or accelerator function: "
	    "\"no backend\"");
	(void)close(sv[0]);
	(void)close(sv[1]);

	/*
	 * The whole run: SIZE, REPORT, then the ANSWER to the CHALLENGE;
	 * then a CHALLENGE of another seed, and one with a byte of its tail
	 * set, which get none.
	 */
	function("0000:00:02.0", "0x030200\n", "0x10de\n", "0x28b8\n");
	scrub_keys(s.seed, &k);
	for (v = 0; v < 3; v++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			err(1, "socketpair");
		memset(&ch, 0, sizeof(ch));
		scrub_hdr_set(&ch, SCRUB_CHALLENGE);
		memcpy(ch.seed, s.seed, sizeof(ch.seed));
		for (i = 0; i < SCRUB_WORDS; i++)
			ch.addr[i] = (uint64_t)i * 0x10008;
		if (v == 1)
			ch.seed[7] ^= 1;
		else if (v == 2)
			ch.zero[sizeof(ch.zero) - 1] = 1;
		if (write(sv[0], &s, sizeof(s)) != (ssize_t)sizeof(s) ||
		    write(sv[0], &ch, sizeof(ch)) != (ssize_t)sizeof(ch))
			err(1, "write");
		fake_init(VSIZE, VSIZE);
		scrub_serve(sv[1], sysroot, f_open, 50);
		ok = take(sv[0], &in) == SCRUB_SIZE && in.sz.size == VSIZE &&
		    memcmp(in.sz.seed, s.seed, sizeof(s.seed)) == 0 &&
		    take(sv[0], &in) == SCRUB_REPORT &&
		    in.r.reason == SCRUB_R_OK && in.r.written == VSIZE &&
		    in.r.mismatched == 0 &&
		    memcmp(in.r.seed, s.seed, sizeof(s.seed)) == 0 && clean();
		if (v == 0) {
			ok = ok && take(sv[0], &in) == SCRUB_ANSWER &&
			    memcmp(in.a.seed, s.seed, sizeof(s.seed)) == 0;
			for (i = 0; ok && i < SCRUB_WORDS; i++)
				if (in.a.word[i] != scrub_word(&k, ch.addr[i]))
					ok = 0;
			tally_check(ok && take(sv[0], &in) == 0,
			    "a whole run over the bus: SIZE, REPORT and "
			    "ANSWER, each with the seed, the ANSWER the "
			    "monitor's own words, nothing after");
		} else
			refused[v - 1] = ok && take(sv[0], &in) == 0;
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
	tally_check(refused[0] && refused[1], "a CHALLENGE of another seed, "
	    "or with a byte of its tail set: a clean REPORT, then no ANSWER");
}

static void
test_wire(void)
{
	struct scrub_report	r;
	uint8_t			seed[SCRUB_SEED_LEN];
	struct scrub_key	a, b;

	memset(seed, 0, sizeof(seed));
	scrub_keys(seed, &a);
	seed[31] = 1;
	scrub_keys(seed, &b);
	scrub_hdr_set(&r, SCRUB_REPORT);
	/* Each record's length and offsets are the build's: _Static_assert. */
	tally_check(scrub_hdr_ok(&r, SCRUB_REPORT) &&
	    !scrub_hdr_ok(&r, SCRUB_SIZE) && a.k1 != b.k1 &&
	    scrub_word(&a, 0) != scrub_word(&a, 8),
	    "scrub_wire.h: a header of one type is not another's; a byte of "
	    "the seed's last word changes a key, an address the word");
}

/* scrub_word's words a second on this core, beside BAR1's write rate. */
static void
bench(void)
{
	struct timespec	t0, t1;
	uint64_t	i, n = 1ULL << 26, acc = 0;
	double		s;

	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < n; i++)
		acc ^= scrub_word(&key, i * 8);
	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	s = (double)(t1.tv_sec - t0.tv_sec) +
	    (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
	/* A note, not an assert; the xor keeps the loop from being dropped. */
	tally_detail("bench: scrub_word makes %.0f M words a second on this "
	    "core (%.2f GiB/s of pattern; xor 0x%llx)", (double)n / s / 1e6,
	    (double)n * 8 / s / (1ULL << 30), (unsigned long long)acc);
}

int
main(void)
{
	const char	*tmp = getenv("TMPDIR");

	tally_plan(35);
	(void)snprintf(sysroot, sizeof(sysroot), "%s/test_scrub.XXXXXX",
	    tmp != NULL && *tmp != '\0' ? tmp : "/tmp");
	if (mkdtemp(sysroot) == NULL)
		err(1, "mkdtemp");
	test_wire();
	test_pattern();
	test_clean();
	test_mmu();
	test_faults();
	test_locks();
	test_parts();
	test_scratch();
	test_challenge();
	test_ivshmem();
	test_find();
	test_serve();
	bench();
	{
		char	cmd[300];

		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", sysroot);
		(void)system(cmd);
	}
	return (tally_done());
}
