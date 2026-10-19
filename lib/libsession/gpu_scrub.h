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

#ifndef _SESSION_GPU_SCRUB_H_
#define _SESSION_GPU_SCRUB_H_

/*
 * gpu_scrub -- what the monitor checks of a GPU scrub
 * (doc/design-gpu-scrub.md, "The channel and the report", "How the
 * monitor checks the report"): the records off its end of the bus, each
 * whole and this run's; the REPORT's sums against the row; the
 * challenge's addresses and the ANSWER's words; the deadlines; the VMM's
 * exit; and the verdict, the first reason that failed.  No I/O, no
 * clock, no allocation: the hand-off routine (privsep.c) gives the bytes,
 * the times and the random bytes.
 */

#include <stddef.h>
#include <stdint.h>

#include "vmm/scrub_wire.h"

/* The deadlines and the bound (doc/design-gpu-scrub.md, "Bounds"). */
#define SCRUB_HAND_MS		10000	/* each hand-off child */
#define SCRUB_BOOT_MS		10000	/* the launch to SIZE */
#define SCRUB_MS_PER_GIB	4000	/* SIZE to REPORT, a GiB */
#define SCRUB_TAIL_MS		5000	/* the ANSWER, the exit */
#define SCRUB_MAX_MS		600000	/* the launch to the REPORT; -t */

/*
 * Why a run is not clean, in the order the design checks them: the first
 * that failed is the one said.  SCRUB_W_GUEST is the REPORT's own
 * reason (SCRUB_R_*).  SCRUB_W_LEFT is the hold's last word: the GPU
 * stays on vfio-pci.
 */
#define SCRUB_W_CLEAN		0
#define SCRUB_W_SIGNATURE	1
#define SCRUB_W_HANDOFF		2
#define SCRUB_W_SETUP		3
#define SCRUB_W_DEVICE		4	/* exit 9: an AER or DPC event */
#define SCRUB_W_TIMEOUT		5
#define SCRUB_W_CRASH		6
#define SCRUB_W_MALFORMED	7
#define SCRUB_W_GUEST		8
#define SCRUB_W_SIZE		9
#define SCRUB_W_MISMATCH	10
#define SCRUB_W_CHALLENGE	11
#define SCRUB_W_SCRATCH		12
#define SCRUB_W_REMAINDER	13
#define SCRUB_W_RESET		14
#define SCRUB_W_LEFT		15

/* A reason in words; guest the REPORT's reason, for SCRUB_W_GUEST. */
const char	*scrub_why_words(int why, uint32_t guest);

/*
 * The row's three fields (doc/gpu.md): the VRAM size the scrub takes,
 * the most it may leave, and its backend's scratch registers' count.
 */
struct scrub_row {
	uint64_t	size;
	uint64_t	left;
	unsigned int	regs;
};

/*
 * The monitor's end: at most SCRUB_REC bytes a read into a buffer of two
 * records, a record taken only whole.  One SIZE, then one REPORT, then,
 * once the CHALLENGE is out, one ANSWER, each carrying the run's seed
 * and nothing but zeros past its fields; anything else is malformed.
 */
#define SCRUB_RX_MORE		0	/* no whole record yet */
#define SCRUB_RX_SIZE		1
#define SCRUB_RX_REPORT		2
#define SCRUB_RX_ANSWER		3
#define SCRUB_RX_BAD		(-1)	/* malformed, for good */

struct scrub_rx {
	uint8_t			seed[SCRUB_SEED_LEN];
	uint8_t			buf[2 * SCRUB_REC];
	size_t			n;
	int			want;		/* the next record's type */
	int			asked;		/* the CHALLENGE sent */
	int			bad;
	uint64_t		size;		/* SIZE's */
	struct scrub_report	report;
	struct scrub_answer	answer;
};

void	scrub_rx_init(struct scrub_rx *, const uint8_t seed[SCRUB_SEED_LEN]);
/* n bytes read, at most SCRUB_REC: SCRUB_RX_MORE, or SCRUB_RX_BAD. */
int	scrub_rx_put(struct scrub_rx *, const void *, size_t);
/* The next whole record taken, SCRUB_RX_SIZE to ANSWER; MORE; or BAD. */
int	scrub_rx_next(struct scrub_rx *);
/* The CHALLENGE went out: an ANSWER may come now, and only then. */
void	scrub_rx_asked(struct scrub_rx *);
/* The VMM's end closed: BAD when a record is cut short. */
int	scrub_rx_eof(struct scrub_rx *);

/*
 * The REPORT against the row and BAR1's length, in the design's order:
 * the guest's reason (SCRUB_W_GUEST), the size, the sums (mismatch),
 * the scratch masks, the remainder.  SCRUB_W_CLEAN, or the reason.
 */
int	scrub_report_check(const struct scrub_report *, const uint8_t *seed,
	    uint64_t size, const struct scrub_row *, uint64_t bar1);

/*
 * The CHALLENGE's addresses: SCRUB_WORDS of them from rnd, 8 random
 * bytes each, every one a multiple of 8, below the size and outside the
 * REPORT's remainder.  0, or -1 when no word is outside it.
 */
int	scrub_challenge_make(const struct scrub_report *,
	    const uint8_t rnd[SCRUB_WORDS * 8], uint64_t addr[SCRUB_WORDS]);
/* The ANSWER's words, each scrub_word's for its address: 1 they are. */
int	scrub_answer_ok(const struct scrub_answer *, const uint8_t *seed,
	    const uint64_t addr[SCRUB_WORDS]);

/* The REPORT's deadline after SIZE, for size bytes, ms. */
uint64_t	scrub_report_ms(uint64_t size);

/*
 * The VMM's wait status: SCRUB_W_CLEAN for exit 0, else its reason,
 * sized tells whether a SIZE came first (setup before it, a crash
 * after).  *refused gets the gate's checks an exit refused: exit 6 check
 * 3, exit 7 check 5, exit 8 check 8, as bits.
 */
int	scrub_exit_why(int status, int sized, uint16_t *refused);
/* The checks a clean run proved on the card: 3, 5 and 8, as bits. */
#define SCRUB_PROVEN	((uint16_t)(1U << 3 | 1U << 5 | 1U << 8))

/*
 * What the hand-off routine saw, for the verdict: each step's result as
 * it found it, with the reason of the first that failed.
 */
struct scrub_seen {
	int	signature;	/* the blob through the signed index */
	int	handoff;	/* the take child's bind and opens */
	int	timeout;	/* a deadline missed, SIGKILL sent */
	int	exited;		/* the VMM reaped */
	int	status;		/* its wait status */
	int	sized;		/* a SIZE came */
	int	malformed;	/* the reader said BAD */
	int	report;		/* scrub_report_check's, or -1: none came */
	int	answered;	/* an ANSWER came and held */
	int	reset;		/* the hold's reset and unbind read back */
};

/* The first reason that failed, in the design's order: CLEAN when none. */
int	scrub_verdict(const struct scrub_seen *);

#endif /* _SESSION_GPU_SCRUB_H_ */
