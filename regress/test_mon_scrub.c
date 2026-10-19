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
 * test_mon_scrub -- the monitor's checks of a GPU scrub
 * (doc/design-gpu-scrub.md: lib/libsession/gpu_scrub.c, no
 * caller yet): the records off the bus, whole, one each, in order, this
 * run's, zeros past their fields, a record cut short or bytes past the
 * ANSWER malformed; the REPORT's fields each off by one against the row
 * and BAR1, each its reason; the challenge's addresses below the size,
 * outside the remainder, words; the ANSWER's words; the deadlines; the
 * VMM's exits and the gate's refused bits; the verdict's order; the
 * reasons' words.
 */

#include "lib/libsession/gpu_scrub.h"

#include <sys/wait.h>

#include <stdio.h>
#include <string.h>

#include "vmm/vmm_exit.h"

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

#define S	(64ULL << 20)		/* the size */
#define LEFT	(1ULL << 20)		/* MMU_LOCK's, at the top */
#define LO	(S - LEFT)

static const uint8_t	seed[SCRUB_SEED_LEN] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
	17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32
};
static const struct scrub_row	row = { S, 2 * LEFT, 3 };

/* A good REPORT: every byte but MMU_LOCK's top MiB, the masks whole. */
static void
good(struct scrub_report *r)
{
	memset(r, 0, sizeof(*r));
	scrub_hdr_set(r, SCRUB_REPORT);
	memcpy(r->seed, seed, sizeof(seed));
	r->size = S;
	r->written = r->verified = S - LEFT;
	r->first = ~0ULL;
	r->left[0].off = LO;
	r->left[0].len = LEFT;
	r->left[0].kind = SCRUB_K_MMU_LOCK;
	r->regs_written = r->regs_verified = 7;
	r->locks[2] = 1;				/* the PLM's bit 0 */
	r->locks[3] = (uint32_t)((LO >> 12) << 4);
	r->locks[4] = (uint32_t)(((S - 0x1000) >> 12) << 4);
	r->parts = 1;
}

static int
rcheck(const struct scrub_report *r)
{
	return (scrub_report_check(r, seed, S, &row, S));
}

static void
size_rec(uint8_t *rec, uint64_t size)
{
	struct scrub_size	s;

	memset(&s, 0, sizeof(s));
	scrub_hdr_set(&s, SCRUB_SIZE);
	memcpy(s.seed, seed, sizeof(seed));
	s.size = size;
	memcpy(rec, &s, SCRUB_REC);
}

/* rec put in pieces of piece bytes; the last event. */
static int
put(struct scrub_rx *rx, const void *rec, size_t len, size_t piece)
{
	const uint8_t	*p = rec;
	size_t		 off, n;
	int		 ev = SCRUB_RX_MORE;

	for (off = 0; off < len; off += n) {
		n = len - off < piece ? len - off : piece;
		if (scrub_rx_put(rx, p + off, n) == SCRUB_RX_BAD)
			return (SCRUB_RX_BAD);
		if ((ev = scrub_rx_next(rx)) != SCRUB_RX_MORE)
			return (ev);
	}
	return (ev);
}

static void
test_reader(void)
{
	struct scrub_rx		rx;
	struct scrub_report	r;
	struct scrub_answer	a;
	uint8_t			sz[SCRUB_REC], two[2 * SCRUB_REC];

	printf("the records off the bus:\n");
	good(&r);
	size_rec(sz, S);
	memset(&a, 0, sizeof(a));
	scrub_hdr_set(&a, SCRUB_ANSWER);
	memcpy(a.seed, seed, sizeof(seed));

	scrub_rx_init(&rx, seed);
	check(put(&rx, sz, SCRUB_REC, 1) == SCRUB_RX_SIZE && rx.size == S,
	    "SIZE taken a byte at a time, its size kept");
	check(put(&rx, &r, SCRUB_REC, 100) == SCRUB_RX_REPORT &&
	    rx.report.written == S - LEFT, "REPORT taken in three reads");
	check(put(&rx, &a, SCRUB_REC, SCRUB_REC) == SCRUB_RX_BAD,
	    "an ANSWER before the CHALLENGE: malformed");

	scrub_rx_init(&rx, seed);
	memcpy(two, sz, SCRUB_REC);
	memcpy(two + SCRUB_REC, &r, SCRUB_REC);
	check(scrub_rx_put(&rx, two, SCRUB_REC) == SCRUB_RX_MORE &&
	    scrub_rx_put(&rx, two + SCRUB_REC, SCRUB_REC) == SCRUB_RX_MORE &&
	    scrub_rx_next(&rx) == SCRUB_RX_SIZE &&
	    scrub_rx_next(&rx) == SCRUB_RX_REPORT &&
	    scrub_rx_next(&rx) == SCRUB_RX_MORE,
	    "SIZE and REPORT in one buffer: each taken whole, in order");
	scrub_rx_asked(&rx);
	check(put(&rx, &a, SCRUB_REC, 7) == SCRUB_RX_ANSWER &&
	    scrub_rx_eof(&rx) == SCRUB_RX_MORE,
	    "the ANSWER after the CHALLENGE, then a clean end");
	check(scrub_rx_put(&rx, "x", 1) == SCRUB_RX_MORE &&
	    scrub_rx_next(&rx) == SCRUB_RX_BAD,
	    "a byte past the ANSWER: malformed");

	scrub_rx_init(&rx, seed);
	check(scrub_rx_put(&rx, two, SCRUB_REC + 1) == SCRUB_RX_BAD,
	    "a read past SCRUB_REC bytes: malformed");
	scrub_rx_init(&rx, seed);
	check(put(&rx, &r, SCRUB_REC, SCRUB_REC) == SCRUB_RX_BAD,
	    "a REPORT first: malformed");
	scrub_rx_init(&rx, seed);
	(void)put(&rx, sz, SCRUB_REC, SCRUB_REC);
	(void)put(&rx, &r, SCRUB_REC, SCRUB_REC);
	scrub_rx_asked(&rx);
	check(put(&rx, &r, SCRUB_REC, SCRUB_REC) == SCRUB_RX_BAD,
	    "a second REPORT: malformed");
	scrub_rx_init(&rx, seed);
	check(put(&rx, sz, SCRUB_REC - 1, SCRUB_REC) == SCRUB_RX_MORE &&
	    scrub_rx_eof(&rx) == SCRUB_RX_BAD,
	    "a record cut short at the VMM's end: malformed");
	scrub_rx_init(&rx, seed);
	sz[8] ^= 1;
	check(put(&rx, sz, SCRUB_REC, SCRUB_REC) == SCRUB_RX_BAD,
	    "a SIZE of another seed: malformed");
	sz[8] ^= 1;
	scrub_rx_init(&rx, seed);
	sz[SCRUB_REC - 1] = 1;
	check(put(&rx, sz, SCRUB_REC, SCRUB_REC) == SCRUB_RX_BAD,
	    "a byte set past SIZE's fields: malformed");
	sz[SCRUB_REC - 1] = 0;
	scrub_rx_init(&rx, seed);
	sz[4] = 9;			/* the type */
	check(put(&rx, sz, SCRUB_REC, SCRUB_REC) == SCRUB_RX_BAD,
	    "an unknown type: malformed");
}

/* r with mut applied: its check's reason is want. */
#define OFF(what, want, mut) do {					\
		good(&r);						\
		mut;							\
		check(rcheck(&r) == (want), what);			\
	} while (0)

static void
test_report(void)
{
	struct scrub_report	r;

	printf("the REPORT against the row and BAR1:\n");
	good(&r);
	check(rcheck(&r) == SCRUB_W_CLEAN, "a good REPORT: clean");
	OFF("the guest's reason (WPR2 locked)", SCRUB_W_GUEST,
	    r.reason = SCRUB_R_WPR2);
	OFF("a size one more than SIZE's and the row's", SCRUB_W_SIZE,
	    r.size++);
	OFF("a size one less", SCRUB_W_SIZE, r.size--);
	check(scrub_report_check((good(&r), &r), seed, S, &row, S - 1) ==
	    SCRUB_W_SIZE, "BAR1 a byte short of the size, one part: size");
	check(scrub_report_check((good(&r), r.parts = 2, &r), seed, S, &row,
	    S / 2) == SCRUB_W_CLEAN, "two parts of BAR1's length: clean");
	OFF("no parts", SCRUB_W_SIZE, r.parts = 0);
	OFF("written one more", SCRUB_W_MISMATCH, r.written++);
	OFF("verified one less", SCRUB_W_MISMATCH, r.verified--);
	OFF("both one less", SCRUB_W_MISMATCH, (r.written--, r.verified--));
	OFF("a word mismatched", SCRUB_W_MISMATCH,
	    (r.mismatched = 1, r.first = 0x1000));
	OFF("a first mismatch with none counted", SCRUB_W_MISMATCH,
	    r.first = 0);
	OFF("a scratch register not written", SCRUB_W_SCRATCH,
	    r.regs_written = 3);
	OFF("a scratch register not verified", SCRUB_W_SCRATCH,
	    r.regs_verified = 5);
	OFF("a scratch register more than the row's", SCRUB_W_SCRATCH,
	    (r.regs_written = r.regs_verified = 15));
	OFF("a remainder over the row's scrub_left", SCRUB_W_REMAINDER,
	    (r.left[0].off = S - 3 * LEFT, r.left[0].len = 3 * LEFT,
	    r.locks[3] = (uint32_t)(((S - 3 * LEFT) >> 12) << 4),
	    r.written = r.verified = S - 3 * LEFT));
	OFF("MMU_LOCK's range not at the top", SCRUB_W_REMAINDER,
	    (r.left[0].off = 0, r.locks[3] = 0));
	OFF("MMU_LOCK's raw high bound short of the size", SCRUB_W_REMAINDER,
	    r.locks[4] = (uint32_t)(((S - 0x3000) >> 12) << 4));
	OFF("MMU_LOCK's range not its raw low bound", SCRUB_W_REMAINDER,
	    r.locks[3] -= 0x10);
	OFF("an unknown kind", SCRUB_W_REMAINDER, r.left[0].kind = 7);
	OFF("overlapping ranges", SCRUB_W_REMAINDER,
	    (r.left[1] = r.left[0], r.written = r.verified = S - 2 * LEFT));
	OFF("an unused range not all zero", SCRUB_W_REMAINDER,
	    r.left[2].kind = SCRUB_K_MMU_LOCK);
	OFF("a range past the size", SCRUB_W_REMAINDER, r.left[0].len++);
	OFF("another seed", SCRUB_W_MALFORMED, r.seed[0] ^= 1);
}

static void
test_challenge(void)
{
	struct scrub_report	r;
	struct scrub_answer	a;
	struct scrub_key	k;
	uint64_t		addr[SCRUB_WORDS];
	uint8_t			rnd[SCRUB_WORDS * 8];
	int			i, ok;

	printf("the challenge and the ANSWER:\n");
	good(&r);
	for (i = 0; i < (int)sizeof(rnd); i++)
		rnd[i] = (uint8_t)(i * 37 + 11);
	memset(rnd, 0xff, 8);			/* the last word at most */
	check(scrub_challenge_make(&r, rnd, addr) == 0, "24 addresses made");
	for (ok = 1, i = 0; i < SCRUB_WORDS; i++)
		if (addr[i] % 8 != 0 || addr[i] >= LO)
			ok = 0;
	check(ok, "each a multiple of 8, below the size, outside the "
	    "remainder");
	/* A remainder at the bottom: every address above it. */
	r.left[0].off = 0;
	for (i = 0; i < 64; i++) {
		memset(rnd, (uint8_t)i, 8);
		(void)scrub_challenge_make(&r, rnd, addr);
		if (addr[0] < LEFT || addr[0] >= S)
			break;
	}
	check(i == 64, "a remainder at the bottom: none inside it");
	good(&r);
	r.left[0].off = 0;
	r.left[0].len = S;
	check(scrub_challenge_make(&r, rnd, addr) == -1,
	    "a remainder of the whole size: no address, refused");

	good(&r);
	(void)scrub_challenge_make(&r, rnd, addr);
	memset(&a, 0, sizeof(a));
	scrub_hdr_set(&a, SCRUB_ANSWER);
	memcpy(a.seed, seed, sizeof(seed));
	scrub_keys(seed, &k);
	for (i = 0; i < SCRUB_WORDS; i++)
		a.word[i] = scrub_word(&k, addr[i]);
	check(scrub_answer_ok(&a, seed, addr), "the right words: held");
	a.word[13] ^= 1;
	check(!scrub_answer_ok(&a, seed, addr), "one word wrong: refused");
	a.word[13] ^= 1;
	a.seed[31] ^= 1;
	check(!scrub_answer_ok(&a, seed, addr), "another seed: refused");
}

static void
test_exits(void)
{
	uint16_t	ref;

	printf("the deadlines and the VMM's exit:\n");
	check(scrub_report_ms(8ULL << 30) == 8 * SCRUB_MS_PER_GIB +
	    SCRUB_TAIL_MS && scrub_report_ms((8ULL << 30) + 1) ==
	    9 * SCRUB_MS_PER_GIB + SCRUB_TAIL_MS,
	    "the REPORT's deadline: SCRUB_MS_PER_GIB a GiB, rounded up, "
	    "and the tail");
	check(scrub_exit_why(0, 1, &ref) == SCRUB_W_CLEAN && ref == 0,
	    "exit 0: clean");
	check(scrub_exit_why(VMM_EXIT_FAILURE << 8, 0, &ref) ==
	    SCRUB_W_SETUP && scrub_exit_why(VMM_EXIT_FAILURE << 8, 1, &ref) ==
	    SCRUB_W_CRASH, "exit 1: setup before SIZE, a crash after");
	check(scrub_exit_why(VMM_EXIT_HOSTILE << 8, 1, &ref) ==
	    SCRUB_W_CRASH && scrub_exit_why(VMM_EXIT_CRASH << 8, 0, &ref) ==
	    SCRUB_W_CRASH && scrub_exit_why(VMM_EXIT_REBOOT << 8, 1, &ref) ==
	    SCRUB_W_CRASH, "exit 2, 3, 4: crash");
	check(scrub_exit_why(SIGKILL, 1, &ref) == SCRUB_W_CRASH,
	    "a signal: crash");
	check(scrub_exit_why(VMM_EXIT_GPU_ERROR << 8, 1, &ref) ==
	    SCRUB_W_DEVICE, "exit 9: device error");
	check(scrub_exit_why(VMM_EXIT_GPU_IR << 8, 0, &ref) == SCRUB_W_SETUP &&
	    ref == 1U << 3, "exit 6: setup, check 3 refused");
	check(scrub_exit_why(VMM_EXIT_GPU_RESET << 8, 0, &ref) ==
	    SCRUB_W_SETUP && ref == 1U << 5, "exit 7: check 5 refused");
	check(scrub_exit_why(VMM_EXIT_GPU_ATS << 8, 0, &ref) ==
	    SCRUB_W_SETUP && ref == 1U << 8, "exit 8: check 8 refused");
	check(scrub_exit_why(VMM_EXIT_GPU_TAKEN << 8, 0, &ref) ==
	    SCRUB_W_SETUP && ref == 0, "exit 10 before SIZE: setup");
	check(SCRUB_PROVEN == (1U << 3 | 1U << 5 | 1U << 8),
	    "a clean run proves checks 3, 5 and 8");
}

static void
test_verdict(void)
{
	struct scrub_seen	s, g;

	printf("the verdict, the first that failed:\n");
	memset(&g, 0, sizeof(g));
	g.signature = g.handoff = g.exited = g.sized = g.answered = 1;
	g.reset = 1;
	g.report = SCRUB_W_CLEAN;
	s = g;
	check(scrub_verdict(&s) == SCRUB_W_CLEAN, "every step held: clean");
	s = g;
	s.signature = 0;
	s.handoff = 0;
	check(scrub_verdict(&s) == SCRUB_W_SIGNATURE,
	    "the blob refused, nothing bound: signature first");
	s = g;
	s.handoff = 0;
	check(scrub_verdict(&s) == SCRUB_W_HANDOFF, "hand-off");
	s = g;
	s.sized = 0;
	s.status = VMM_EXIT_GPU_RESET << 8;
	s.report = -1;
	check(scrub_verdict(&s) == SCRUB_W_SETUP,
	    "exit 7 before SIZE: setup, before the missing REPORT");
	s = g;
	s.status = VMM_EXIT_GPU_ERROR << 8;
	s.timeout = 1;
	check(scrub_verdict(&s) == SCRUB_W_DEVICE, "exit 9: device error, "
	    "before a timeout");
	s = g;
	s.timeout = 1;
	s.status = SIGKILL;
	check(scrub_verdict(&s) == SCRUB_W_TIMEOUT,
	    "a deadline missed, killed: timeout, not crash");
	s = g;
	s.status = VMM_EXIT_REBOOT << 8;
	s.malformed = 1;
	check(scrub_verdict(&s) == SCRUB_W_CRASH, "a panic: crash, before "
	    "malformed");
	s = g;
	s.malformed = 1;
	s.report = SCRUB_W_SIZE;
	check(scrub_verdict(&s) == SCRUB_W_MALFORMED, "malformed, before "
	    "the REPORT's checks");
	s = g;
	s.report = -1;
	check(scrub_verdict(&s) == SCRUB_W_MALFORMED,
	    "exit 0 with no REPORT: malformed");
	s = g;
	s.report = SCRUB_W_MISMATCH;
	s.answered = 0;
	check(scrub_verdict(&s) == SCRUB_W_MISMATCH,
	    "mismatch, before the challenge");
	s = g;
	s.report = SCRUB_W_SCRATCH;
	s.answered = 0;
	check(scrub_verdict(&s) == SCRUB_W_CHALLENGE,
	    "the challenge, before scratch");
	s = g;
	s.report = SCRUB_W_REMAINDER;
	s.reset = 0;
	check(scrub_verdict(&s) == SCRUB_W_REMAINDER,
	    "remainder, before reset");
	s = g;
	s.reset = 0;
	check(scrub_verdict(&s) == SCRUB_W_RESET, "reset last");
	s = g;
	s.exited = 0;
	check(scrub_verdict(&s) == SCRUB_W_TIMEOUT, "never reaped: timeout");
}

static void
test_words(void)
{
	int		i, ok;
	uint32_t	g;

	printf("the reasons' words:\n");
	for (ok = 1, i = SCRUB_W_CLEAN; i <= SCRUB_W_LEFT; i++)
		if (strcmp(scrub_why_words(i, 0), "?") == 0)
			ok = 0;
	check(ok, "every reason has its word");
	for (ok = 1, g = SCRUB_R_OK; g <= SCRUB_R_LOCK_TOP; g++)
		if (strcmp(scrub_why_words(SCRUB_W_GUEST, g),
		    "the guest's own") == 0)
			ok = 0;
	check(ok, "every guest reason has its word");
	check(strcmp(scrub_why_words(SCRUB_W_GUEST, SCRUB_R_LOCK_TOP),
	    "MMU_LOCK ends below the size") == 0 &&
	    strcmp(scrub_why_words(SCRUB_W_LEFT, 0), "left on vfio-pci") == 0,
	    "the design's words");
}

int
main(void)
{
	printf("the monitor's checks of a GPU scrub:\n");
	test_reader();
	test_report();
	test_challenge();
	test_exits();
	test_verdict();
	test_words();
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
