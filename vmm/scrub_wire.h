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
 * scrub_wire -- the records between the monitor and swm-scrub, the GPU
 * scrub VM's /init (doc/design-gpu-scrub.md, "The channel and the
 * report"), one header both sides include, as vgpu_wire.h is for
 * vmm-gfx.
 *
 * The bus of the scrub VM, a SOCK_STREAM socket pair whose other end the
 * monitor keeps.  Every record is SCRUB_REC bytes, little-endian, every
 * field naturally aligned, so no compiler adds padding; the offsets are
 * asserted below.  Each begins with scrub_hdr: a magic, a type and a
 * version.  The monitor sends SEED, then CHALLENGE after a REPORT; the
 * guest sends SIZE, REPORT and ANSWER, one each, each carrying the
 * run's seed back.
 *
 * The pattern: the word at VRAM byte address a, a multiple of 8, holds
 * scrub_word(k, a), from two keys the seed gives (scrub_keys).  A VM that
 * ran before cannot know the seed, so a word that kept an old value, or
 * that another address's write reached, reads as a mismatch.
 */

#ifndef _SCRUB_WIRE_H_
#define _SCRUB_WIRE_H_

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define SCRUB_MAGIC		0x42524353U	/* "SCRB" */
#define SCRUB_VERSION		1
#define SCRUB_REC		256

#define SCRUB_SEED		1	/* monitor */
#define SCRUB_SIZE		2	/* guest */
#define SCRUB_REPORT		3	/* guest */
#define SCRUB_CHALLENGE		4	/* monitor */
#define SCRUB_ANSWER		5	/* guest */

#define SCRUB_SEED_LEN		32
#define SCRUB_WORDS		24	/* a CHALLENGE's addresses */
#define SCRUB_RANGES		4	/* a REPORT's remainder ranges */
#define SCRUB_LOCKS		5	/* the raw lock registers */
#define SCRUB_TIMES		6

/* The size a guest takes, at most. */
#define SCRUB_SIZE_MAX		(64ULL << 30)

/*
 * A REPORT's reason: 0 the run went to its end; else the first step that
 * stopped it.  doc/design-gpu-scrub.md names each in "The Ada's backend"
 * and "Inside the guest".
 */
#define SCRUB_R_OK		0
#define SCRUB_R_SEED		1	/* SEED short, or not one */
#define SCRUB_R_NO_BACKEND	2	/* no one function, or no backend */
#define SCRUB_R_MAP		3	/* its enable, or a BAR's map */
#define SCRUB_R_RESET		4	/* reset incomplete */
#define SCRUB_R_DEVINIT		5
#define SCRUB_R_SIZE		6
#define SCRUB_R_WPR2		7	/* WPR2 locked */
#define SCRUB_R_VPR		8	/* VPR locked */
#define SCRUB_R_LOCK		9	/* MMU_LOCK's PLM: lock unreadable */
#define SCRUB_R_BAR1		10	/* BAR1's bind did not take */
#define SCRUB_R_FLUSH		11	/* a flush or invalidate never done */
#define SCRUB_R_LOCK_TOP	12	/* MMU_LOCK ends below the size */

/* A remainder range's kind. */
#define SCRUB_K_MMU_LOCK	1

/*
 * The times a REPORT carries, ms, by index; no two overlap.  WRITE: the
 * passes' writes through BAR1 and the hub flush after them; READ: their
 * reads; DEVINIT: the wait for it; TABLES: their writes through PRAMIN;
 * REGION_T: region T's and the top's writes, their hub flush and their
 * reads, through PRAMIN; L2: every L2 flush and invalidate.
 */
#define SCRUB_T_WRITE		0
#define SCRUB_T_READ		1
#define SCRUB_T_DEVINIT		2
#define SCRUB_T_TABLES		3
#define SCRUB_T_REGION_T	4
#define SCRUB_T_L2		5

struct scrub_hdr {
	uint32_t	magic;
	uint16_t	type;
	uint16_t	version;
};

struct scrub_range {
	uint64_t	off;
	uint64_t	len;
	uint64_t	kind;
};

struct scrub_seed {
	struct scrub_hdr	hdr;
	uint8_t			seed[SCRUB_SEED_LEN];
	uint8_t			zero[216];
};

struct scrub_size {
	struct scrub_hdr	hdr;
	uint8_t			seed[SCRUB_SEED_LEN];
	uint64_t		size;		/* bytes */
	uint8_t			zero[208];
};

/*
 * The counts are the program's: written and verified in
 * bytes, every byte of the size but the remainder; mismatched in words,
 * first the address of the first, or ~0 for none.  The masks have bit i
 * for the backend's scratch register i.
 */
struct scrub_report {
	struct scrub_hdr	hdr;
	uint8_t			seed[SCRUB_SEED_LEN];
	uint64_t		size;
	uint64_t		written;
	uint64_t		verified;
	uint64_t		mismatched;
	uint64_t		first;
	struct scrub_range	left[SCRUB_RANGES];
	uint64_t		regs_written;
	uint64_t		regs_verified;
	uint32_t		locks[SCRUB_LOCKS];
	uint32_t		ms[SCRUB_TIMES];
	uint32_t		parts;
	uint32_t		reason;
	uint8_t			zero[12];
};

struct scrub_challenge {
	struct scrub_hdr	hdr;
	uint8_t			seed[SCRUB_SEED_LEN];
	uint64_t		addr[SCRUB_WORDS];
	uint8_t			zero[24];
};

struct scrub_answer {
	struct scrub_hdr	hdr;
	uint8_t			seed[SCRUB_SEED_LEN];
	uint64_t		word[SCRUB_WORDS];
	uint8_t			zero[24];
};

_Static_assert(sizeof(struct scrub_hdr) == 8 &&
    sizeof(struct scrub_range) == 24 &&
    sizeof(struct scrub_seed) == SCRUB_REC &&
    sizeof(struct scrub_size) == SCRUB_REC &&
    sizeof(struct scrub_report) == SCRUB_REC &&
    sizeof(struct scrub_challenge) == SCRUB_REC &&
    sizeof(struct scrub_answer) == SCRUB_REC,
    "a scrub_wire record is not its documented length");
_Static_assert(offsetof(struct scrub_seed, seed) == 8 &&
    offsetof(struct scrub_size, size) == 40 &&
    offsetof(struct scrub_report, size) == 40 &&
    offsetof(struct scrub_report, written) == 48 &&
    offsetof(struct scrub_report, verified) == 56 &&
    offsetof(struct scrub_report, mismatched) == 64 &&
    offsetof(struct scrub_report, first) == 72 &&
    offsetof(struct scrub_report, left) == 80 &&
    offsetof(struct scrub_report, regs_written) == 176 &&
    offsetof(struct scrub_report, regs_verified) == 184 &&
    offsetof(struct scrub_report, locks) == 192 &&
    offsetof(struct scrub_report, ms) == 212 &&
    offsetof(struct scrub_report, parts) == 236 &&
    offsetof(struct scrub_report, reason) == 240 &&
    offsetof(struct scrub_challenge, addr) == 40 &&
    offsetof(struct scrub_answer, word) == 40,
    "a scrub_wire field is not at its documented offset");

struct scrub_key {
	uint64_t	k0;
	uint64_t	k1;
};

/* The two keys of a seed: its four words, folded in pairs. */
static inline void
scrub_keys(const uint8_t *seed, struct scrub_key *k)
{
	uint64_t	w[4];

	memcpy(w, seed, sizeof(w));
	k->k0 = w[0] ^ w[2];
	k->k1 = w[1] ^ w[3];
}

/*
 * The word at VRAM address a: splitmix64's mixing step over k0 plus the
 * address times its increment, then k1.
 */
static inline uint64_t
scrub_word(const struct scrub_key *k, uint64_t a)
{
	uint64_t	z;

	z = k->k0 + a * 0x9e3779b97f4a7c15ULL;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return ((z ^ (z >> 31)) ^ k->k1);
}

/* A record's header: 1 when it is type t of this version. */
static inline int
scrub_hdr_ok(const void *rec, uint16_t t)
{
	struct scrub_hdr	h;

	memcpy(&h, rec, sizeof(h));
	return (h.magic == SCRUB_MAGIC && h.type == t &&
	    h.version == SCRUB_VERSION);
}

static inline void
scrub_hdr_set(void *rec, uint16_t t)
{
	struct scrub_hdr	h;

	h.magic = SCRUB_MAGIC;
	h.type = t;
	h.version = SCRUB_VERSION;
	memcpy(rec, &h, sizeof(h));
}

#endif
