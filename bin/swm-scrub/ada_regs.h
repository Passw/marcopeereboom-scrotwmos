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
 * ada_regs.h -- the RTX 2000 Ada's registers and region T's layout, as
 * the scrub's backend (ada.c) and its probe (regress/scrub_probe.c) use
 * them.  Every register is nouveau's: see ada.c's head.
 */

#ifndef _ADA_REGS_H_
#define _ADA_REGS_H_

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

#endif
