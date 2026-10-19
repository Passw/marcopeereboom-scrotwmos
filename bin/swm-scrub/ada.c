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
 * ada.c -- the RTX 2000 Ada's backend (doc/design-gpu-scrub.md, "The
 * Ada's backend").  No GSP, no vendor firmware, no allocator: the CPU
 * writes BAR1's page tables itself through PRAMIN, in the first 2 MiB of
 * VRAM (region T), turns BAR1's translation on, writes every mapped word
 * of VRAM through BAR1, flushes the hub and the L2, reads every word
 * back, turns BAR1 off, then writes and reads region T, and a top that
 * is not a whole 2 MiB page, through PRAMIN.  VRAM larger than BAR1 goes
 * in parts, each with its own tables.
 *
 * Every register is nouveau's (Linux, drivers/gpu/drm/nouveau/nvkm):
 * PRAMIN's window instmem/nv50.c; BAR1's bind bar/tu102.c; the hub flush
 * bar/g84.c; the L2 ltc/gf100.c; the TLB mmu/vmmtu102.c; the tables and
 * the instance block mmu/vmmgp100.c, vmmgf100.c, vmmgv100.c; devinit
 * devinit/tu102.c; the size fb/ga102.c; WPR2 gsp/tu102.c; VPR
 * fb/tu102.c; MMU_LOCK gsp/tu102.c.  Nothing here writes BAR0 0x88000 to
 * 0x8bfff, the functions' config mirrors, and nothing touches a locked
 * range.
 */

#include <string.h>

#include "scrub.h"

#define R_WINDOW		0x001700	/* PRAMIN: VRAM >> 16 */
#define R_PRAMIN		0x700000	/* 1 MiB of VRAM */
#define R_HUB_FLUSH		0x070000	/* write 1, bit 1 clears */
#define R_L2_INVALIDATE		0x070004	/* write 1, bits 1:0 clear */
#define R_L2_FLUSH		0x070010
#define R_BAR1_BIND		0xb80f40	/* inst >> 12, bit 31 on */
#define R_BAR1_WAIT		0xb80f50	/* bits 1:0 clear */
#define R_TLB_PDB		0xb830a0
#define R_TLB_PDB_HI		0xb830a4
#define R_TLB_CMD		0xb830b0	/* bit 31 clears */
#define R_DEVINIT		0x118128	/* bit 0 */
#define R_DEVINIT_DONE		0x118234	/* low byte 0xff */
#define R_VRAM_MB		0x1183a4
#define R_WPR2_HI		0x1fa828
#define R_VPR			0x1fa80c	/* bit 4: locked */
#define R_LOCK_PLM		0x1fa7c8	/* bit 0: bounds readable */
#define R_LOCK_LO		0x1fa82c
#define R_LOCK_HI		0x1fa830

#define BIND_ON			0x80000000U
/* The TLB: PAGE_ALL, HUB_ONLY, every PDB, as tu102_vmm_flush for BAR1. */
#define TLB_ALL			0x80000007U
#define WAIT_MS			2000		/* nouveau's, each wait */
#define DEVINIT_MS		4000

#define MIB			(1ULL << 20)
#define PAGE			(2 * MIB)	/* a PD0 entry's page */
#define T			PAGE		/* region T */
#define PD0_SPAN		(256 * PAGE)	/* 512 MiB a PD0 table */

/* Region T: the instance block, then a table a 4 KiB page, the PD0s. */
#define T_INST			0x0000
#define T_PD3			0x1000
#define T_PD2			0x2000
#define T_PD1			0x3000
#define T_PD0			0x4000
#define T_PD0_MAX		((T - T_PD0) / 0x1000)

/* A PDE's VRAM aperture (bits 2:1, 1); a PTE's valid bit, VRAM 0. */
#define PDE_VRAM		(1ULL << 1)
#define PTE_VALID		(1ULL << 0)
/* The instance block's root: VER2 and 64 KiB big pages, VRAM 0. */
#define ROOT_VER2		(1ULL << 10)
#define ROOT_BIG64K		(1ULL << 11)

struct ada {
	struct scrub_run	*run;
	const struct scrub_io	*io;
	uint64_t		 win;		/* PRAMIN's, ~0 not set */
	uint64_t		 size;		/* the card's */
	uint64_t		 top;		/* the lock, or the size */
	uint64_t		 bar1;		/* BAR1's length */
	uint32_t		 reason;
};

static uint32_t
rd(struct ada *a, uint32_t r)
{
	return (a->io->rd(a->io->arg, r));
}

static void
wr(struct ada *a, uint32_t r, uint32_t v)
{
	a->io->wr(a->io->arg, r, v);
}

static uint64_t
now(struct ada *a)
{
	return (a->io->ms(a->io->arg));
}

/*
 * Wait for r's bits in mask to clear; else the run ends why: "flush" for
 * the hub, the L2 and the TLB, "bar1" for the bind.
 */
static int
wait_clear(struct ada *a, uint32_t r, uint32_t mask, uint32_t why)
{
	uint64_t	t0 = now(a);

	while ((rd(a, r) & mask) != 0)
		if (now(a) - t0 > WAIT_MS) {
			if (a->reason == SCRUB_R_OK)
				a->reason = why;
			return (-1);
		}
	return (0);
}

static void
pramin_at(struct ada *a, uint64_t va)
{
	uint64_t	base = va & ~(MIB - 1);

	if (a->win != base) {
		wr(a, R_WINDOW, (uint32_t)(base >> 16));
		a->win = base;
	}
}

static void
pramin_wr32(struct ada *a, uint64_t va, uint32_t v)
{
	pramin_at(a, va);
	wr(a, R_PRAMIN + (uint32_t)(va & (MIB - 1)), v);
}

static uint32_t
pramin_rd32(struct ada *a, uint64_t va)
{
	pramin_at(a, va);
	return (rd(a, R_PRAMIN + (uint32_t)(va & (MIB - 1))));
}

static void
pramin_wr64(struct ada *a, uint64_t va, uint64_t v)
{
	pramin_wr32(a, va, (uint32_t)v);
	pramin_wr32(a, va + 4, (uint32_t)(v >> 32));
}

static uint64_t
pramin_rd64(struct ada *a, uint64_t va)
{
	uint64_t	lo;

	lo = pramin_rd32(a, va);
	return (lo | (uint64_t)pramin_rd32(a, va + 4) << 32);
}

static int
hub_flush(struct ada *a)
{
	wr(a, R_HUB_FLUSH, 1);
	return (wait_clear(a, R_HUB_FLUSH, 0x2, SCRUB_R_FLUSH));
}

/* The L2 flushed, then dropped: so a read is VRAM's own. */
static int
l2_flush(struct ada *a)
{
	uint64_t	t0 = now(a);
	int		rc;

	wr(a, R_L2_FLUSH, 1);
	rc = wait_clear(a, R_L2_FLUSH, 0x3, SCRUB_R_FLUSH);
	if (rc == 0) {
		wr(a, R_L2_INVALIDATE, 1);
		rc = wait_clear(a, R_L2_INVALIDATE, 0x3, SCRUB_R_FLUSH);
	}
	a->run->rep->ms[SCRUB_T_L2] += (uint32_t)(now(a) - t0);
	return (rc);
}

/*
 * Whether the 2 MiB page at VRAM va is BAR1's to map: above region T,
 * wholly below the top (the lock, or the size).
 */
static int
mapped(struct ada *a, uint64_t va)
{
	return (va >= T && va + PAGE <= a->top);
}

/* The 4 KiB at off in region T, from buf. */
static void
table_put(struct ada *a, uint64_t off, const uint32_t *buf)
{
	size_t	i;

	for (i = 0; i < 0x1000 / 4; i++)
		pramin_wr32(a, off + i * 4, buf[i]);
}

static void
put64(uint32_t *buf, size_t off, uint64_t v)
{
	buf[off / 4] = (uint32_t)v;
	buf[off / 4 + 1] = (uint32_t)(v >> 32);
}

/*
 * The tables of part base: BAR1 address o reaches VRAM base + o.  The
 * instance block has every field gv100_vmm_join writes: gp100's root and
 * limit, then 0x21c, the 64 subcontexts (the first the root, the others
 * 1) and the valid mask.  PD3 and PD2 name one table each; PD1 a PD0 for
 * each 512 MiB of BAR1; each PD0 entry a 2 MiB page, its low 8 bytes the
 * PTE: VRAM, kind 0, valid, not volatile, privileged or read-only.
 */
static void
tables(struct ada *a, uint64_t base, uint64_t span)
{
	uint32_t	buf[0x1000 / 4];
	uint64_t	root, va, pte;
	size_t		i, j, n0;

	n0 = (size_t)((span + PD0_SPAN - 1) / PD0_SPAN);
	root = T_PD3 | ROOT_VER2 | ROOT_BIG64K;
	memset(buf, 0, sizeof(buf));
	put64(buf, 0x200, root);
	put64(buf, 0x208, a->bar1 - 1);
	buf[0x21c / 4] = 0;
	for (i = 0; i < 64; i++) {
		if (i == 0)
			put64(buf, 0x2a0, root);
		else {
			buf[(0x2a0 + i * 0x10) / 4] = 1;
			buf[(0x2a4 + i * 0x10) / 4] = 1;
		}
		buf[(0x2a8 + i * 0x10) / 4] = 0;
	}
	buf[0x298 / 4] = 1;
	buf[0x29c / 4] = 0;
	table_put(a, T_INST, buf);

	memset(buf, 0, sizeof(buf));
	put64(buf, 0, (T_PD2 >> 4) | PDE_VRAM);
	table_put(a, T_PD3, buf);
	memset(buf, 0, sizeof(buf));
	put64(buf, 0, (T_PD1 >> 4) | PDE_VRAM);
	table_put(a, T_PD2, buf);
	memset(buf, 0, sizeof(buf));
	for (j = 0; j < n0; j++)
		put64(buf, j * 8, ((T_PD0 + j * 0x1000) >> 4) | PDE_VRAM);
	table_put(a, T_PD1, buf);

	for (j = 0; j < n0; j++) {
		memset(buf, 0, sizeof(buf));
		for (i = 0; i < 256; i++) {
			va = base + j * PD0_SPAN + i * PAGE;
			if (j * PD0_SPAN + i * PAGE >= span || !mapped(a, va))
				continue;
			pte = (va >> 4) | PTE_VALID;
			put64(buf, i * 16, pte);
		}
		table_put(a, T_PD0 + j * 0x1000, buf);
	}
}

static int
bar1_on(struct ada *a)
{
	if (hub_flush(a) != 0)
		return (-1);
	wr(a, R_BAR1_BIND, BIND_ON | (T_INST >> 12));
	if (wait_clear(a, R_BAR1_WAIT, 0x3, SCRUB_R_BAR1) != 0)
		return (-1);
	wr(a, R_TLB_PDB, T_PD3 >> 8);
	wr(a, R_TLB_PDB_HI, 0);
	wr(a, R_TLB_CMD, TLB_ALL);
	return (wait_clear(a, R_TLB_CMD, BIND_ON, SCRUB_R_FLUSH));
}

static void
bar1_off(struct ada *a)
{
	wr(a, R_BAR1_BIND, rd(a, R_BAR1_BIND) & ~BIND_ON);
	(void)wait_clear(a, R_BAR1_WAIT, 0x3, SCRUB_R_BAR1);
}

/*
 * The bind check: a word written through PRAMIN at the part's first
 * mapped page reads back through BAR1, and the bind reads back on.
 */
static int
bar1_check(struct ada *a, uint64_t base, uint64_t off)
{
	const struct scrub_io	*io = a->io;
	uint64_t		 first;

	pramin_wr64(a, base + off, scrub_word(&a->run->key, base + off));
	if (hub_flush(a) != 0 || l2_flush(a) != 0)
		return (-1);
	if ((rd(a, R_BAR1_BIND) & BIND_ON) == 0 ||
	    io->check(io->arg, off, 8, base + off, &a->run->key, &first) != 0) {
		a->reason = SCRUB_R_BAR1;
		return (-1);
	}
	return (0);
}

/*
 * The runs of mapped pages in the part, through BAR1: each written, or
 * read back when check.
 */
static void
pass(struct ada *a, uint64_t base, uint64_t span, int check)
{
	const struct scrub_io	*io = a->io;
	struct scrub_report	*rep = a->run->rep;
	uint64_t		 o, s, first, bad;

	for (o = 0; o < span; ) {
		if (!mapped(a, base + o)) {
			o += PAGE;
			continue;
		}
		for (s = o; o < span && mapped(a, base + o); o += PAGE)
			;
		if (check) {
			bad = io->check(io->arg, s, o - s, base + s,
			    &a->run->key, &first);
			if (bad != 0 && rep->mismatched == 0)
				rep->first = first;
			rep->mismatched += bad;
			rep->verified += o - s;
		} else if (SCRUB_WRITES) {
			io->fill(io->arg, s, o - s, base + s, &a->run->key);
			rep->written += o - s;
		}
	}
}

/*
 * One part: its tables, BAR1 on and checked, the two passes, BAR1 off.
 * The part maps a page: ada_run starts none that does not.
 */
static int
part(struct ada *a, uint64_t base)
{
	struct scrub_report	*rep = a->run->rep;
	uint64_t		 span, o, t0;
	int			 rc = -1;

	span = a->top - base < a->bar1 ? a->top - base : a->bar1;
	for (o = 0; !mapped(a, base + o); o += PAGE)
		;
	t0 = now(a);
	tables(a, base, span);
	rep->ms[SCRUB_T_TABLES] += (uint32_t)(now(a) - t0);
	if (bar1_on(a) != 0 || bar1_check(a, base, o) != 0)
		goto off;
	t0 = now(a);
	pass(a, base, span, 0);
	if (hub_flush(a) != 0)
		goto off;
	rep->ms[SCRUB_T_WRITE] += (uint32_t)(now(a) - t0);
	if (l2_flush(a) != 0)
		goto off;
	t0 = now(a);
	pass(a, base, span, 1);
	rep->ms[SCRUB_T_READ] += (uint32_t)(now(a) - t0);
	rc = 0;
off:
	bar1_off(a);
	return (rc);
}

/*
 * What BAR1 did not map, through PRAMIN once BAR1 is off: region T, and
 * the top's last part of a 2 MiB page.  Written, flushed and dropped
 * from the L2, read back.
 */
static int
pramin_pass(struct ada *a)
{
	struct scrub_report	*rep = a->run->rep;
	uint64_t		 r[2][2], va, t0, w;
	int			 i;

	r[0][0] = 0;
	r[0][1] = T;
	r[1][0] = a->top & ~(PAGE - 1);
	r[1][1] = a->top;
	t0 = now(a);
	for (i = 0; i < 2 && SCRUB_WRITES; i++)
		for (va = r[i][0]; va < r[i][1]; va += 8) {
			pramin_wr64(a, va, scrub_word(&a->run->key, va));
			rep->written += 8;
		}
	if (hub_flush(a) != 0)
		return (-1);
	rep->ms[SCRUB_T_REGION_T] += (uint32_t)(now(a) - t0);
	if (l2_flush(a) != 0)
		return (-1);
	t0 = now(a);
	for (i = 0; i < 2; i++)
		for (va = r[i][0]; va < r[i][1]; va += 8) {
			w = pramin_rd64(a, va);
			if (w != scrub_word(&a->run->key, va) &&
			    rep->mismatched++ == 0)
				rep->first = va;
			rep->verified += 8;
		}
	rep->ms[SCRUB_T_REGION_T] += (uint32_t)(now(a) - t0);
	return (0);
}

/*
 * The locks, read raw into the REPORT: WPR2 or VPR set, or MMU_LOCK's
 * bounds not readable, is not clean.  Its bounds decoded as nouveau's
 * ga100_gsp_mmu_lock_lo: a low bound of 0, or a high bound below the
 * low, is no lock.  A lock below the size is the remainder, from its low
 * bound to the size, and the top is its low bound; a lock whose high
 * bound's page ends below the size leaves VRAM above it that a guest
 * writes: "MMU_LOCK ends below the size".  A top that leaves no 2 MiB
 * page above region T: "size".
 */
static void
locks(struct ada *a)
{
	struct scrub_report	*rep = a->run->rep;
	uint64_t		 lo, hi;

	rep->locks[0] = rd(a, R_WPR2_HI);
	rep->locks[1] = rd(a, R_VPR);
	rep->locks[2] = rd(a, R_LOCK_PLM);
	rep->locks[3] = rd(a, R_LOCK_LO);
	rep->locks[4] = rd(a, R_LOCK_HI);
	a->top = a->size;
	if (rep->locks[0] != 0)
		a->reason = SCRUB_R_WPR2;
	else if (rep->locks[1] & 0x10)
		a->reason = SCRUB_R_VPR;
	else if ((rep->locks[2] & 0x1) == 0)
		a->reason = SCRUB_R_LOCK;
	if (a->reason != SCRUB_R_OK)
		return;
	lo = (uint64_t)(rep->locks[3] >> 4) << 12;
	hi = (uint64_t)(rep->locks[4] >> 4) << 12;
	if (lo != 0 && hi >= lo && lo < a->size) {
		if (hi + 0x1000 < a->size) {
			a->reason = SCRUB_R_LOCK_TOP;
			return;
		}
		a->top = lo;
		rep->left[0].off = lo;
		rep->left[0].len = a->size - lo;
		rep->left[0].kind = SCRUB_K_MMU_LOCK;
	}
	if (a->top < T + PAGE)
		a->reason = SCRUB_R_SIZE;
}

static int
devinit(struct ada *a)
{
	uint64_t	t0 = now(a);

	while ((rd(a, R_DEVINIT) & 0x1) == 0 ||
	    (rd(a, R_DEVINIT_DONE) & 0xff) != 0xff) {
		if (now(a) - t0 > DEVINIT_MS) {
			a->reason = SCRUB_R_DEVINIT;
			return (-1);
		}
		a->io->nap(a->io->arg, 1);
	}
	a->run->rep->ms[SCRUB_T_DEVINIT] = (uint32_t)(now(a) - t0);
	return (0);
}

/* The scratch registers back to their cold values, each read back. */
static void
scratch(struct ada *a)
{
	struct scrub_run	*run = a->run;
	size_t			 i;

	for (i = 0; i < run->nregs && i < 64; i++) {
		wr(a, run->regs[i].off, run->regs[i].cold);
		run->rep->regs_written |= 1ULL << i;
		if (rd(a, run->regs[i].off) == run->regs[i].cold)
			run->rep->regs_verified |= 1ULL << i;
	}
}

void
ada_run(struct scrub_run *run)
{
	struct scrub_report	*rep = run->rep;
	struct ada		 a;
	uint64_t		 base;

	memset(&a, 0, sizeof(a));
	a.run = run;
	a.io = run->io;
	a.win = ~0ULL;
	a.bar1 = run->io->win_len;

	/* The reset before start reached the card. */
	if ((rd(&a, R_BAR1_BIND) & BIND_ON) != 0 ||
	    rd(&a, R_WINDOW) != 0) {
		rep->reason = SCRUB_R_RESET;
		return;
	}
	a.win = 0;
	if (devinit(&a) != 0)
		goto out;
	a.size = (uint64_t)rd(&a, R_VRAM_MB) << 20;
	rep->size = a.size;
	if (a.size == 0 || a.size > SCRUB_SIZE_MAX) {
		a.reason = SCRUB_R_SIZE;
		goto out;
	}
	if (run->said_size(run) != 0)
		goto out;
	locks(&a);
	if (a.reason == SCRUB_R_OK && (a.bar1 < T + PAGE || a.bar1 % PAGE ||
	    (a.bar1 + PD0_SPAN - 1) / PD0_SPAN > T_PD0_MAX))
		a.reason = SCRUB_R_BAR1;
	if (a.reason != SCRUB_R_OK)
		goto out;

	for (base = 0; base + PAGE <= a.top; base += a.bar1) {
		rep->parts++;
		if (part(&a, base) != 0)
			goto out;
	}
	if (pramin_pass(&a) != 0)
		goto out;
	scratch(&a);
out:
	wr(&a, R_WINDOW, 0);
	rep->reason = a.reason;
}

/* Each address below the size, outside the remainder, read fresh. */
void
ada_answer(struct scrub_run *run, const uint64_t *addr, uint64_t *word)
{
	struct scrub_report	*rep = run->rep;
	struct ada		 a;
	size_t			 i;
	uint64_t		 top;

	memset(&a, 0, sizeof(a));
	a.run = run;
	a.io = run->io;
	a.win = ~0ULL;
	top = rep->left[0].len != 0 ? rep->left[0].off : rep->size;
	for (i = 0; i < SCRUB_WORDS; i++) {
		word[i] = 0;
		if (addr[i] % 8 == 0 && addr[i] < top)
			word[i] = pramin_rd64(&a, addr[i]);
	}
	wr(&a, R_WINDOW, 0);
}
