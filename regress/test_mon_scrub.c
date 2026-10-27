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
 * test_mon_scrub -- the monitor's GPU scrub (doc/design-gpu-scrub.md).
 * Its checks (lib/libsession/gpu_scrub.c): the records off the
 * bus, whole, one each, in order, this run's, zeros past their fields, a
 * record cut short or bytes past the ANSWER malformed; the REPORT's
 * fields each off by one against the row and BAR1, each its reason; the
 * challenge's addresses below the size, outside the remainder, words;
 * the ANSWER's words; the deadlines; the VMM's exits and the gate's
 * refused bits; the verdict's order; the reasons' words.  Its routine
 * (lib/libsession/mon_scrub.c), on a fake sysroot whose writes a
 * fake kernel takes, a fake clock, a fake launch whose VMM is this test
 * on a real socketpair, and real take and hold children: the order, each
 * reason, the deadlines, the hold, the states, the alerts, F9's words.
 */

#define _GNU_SOURCE	/* mkdtemp, symlink, nftw */

#include "lib/libsession/gpu_scrub.h"
#include "lib/libsession/mon_scrub.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/helper.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"
#include "lib/libdigest/sha256.h"
#include "vmm/vmm_exit.h"

#include <linux/vfio.h>

static int	tests, failures;

static void	dump_lines(void);
static void	fds_note(void);

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok) {
		failures++;
		dump_lines();
	}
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

/* ------------------------------------------------------------------ */
/* The routine                                                        */
/* ------------------------------------------------------------------ */

#define GPU0	"0000:01:00.0"
#define AUD0	"0000:01:00.1"
#define BRIDGE	"0000:00:01.0"
#define GROUP	14
#define VMPID	424242		/* the fake launch's VMM */

/* The fake world: its roots, the kernel's faults, what was seen. */
static char	root[64], sysr[96], devr[96], wlog[128];
static uint64_t	clk;			/* the fake clock, ms */
static int	f_files = 0;		/* the image refused */
static int	f_bind = 0;		/* a bind not taken */
static int	f_unbind = 0;		/* vfio-pci's unbinds not taken */
static int	f_reset = 0;		/* a reset refused */
static int	f_hang = 0;		/* the take hangs at its override */
static int	f_hold_hang = 0;	/* the hold hangs at its reset */
static int	f_launch = 0;		/* the launch fails */
static int	f_nokill = 0;		/* a child SIGKILL does not end */
static int	f_busy = 0;		/* the group's open says EBUSY */
static int	f_eagain = 0;		/* the bus reset's EAGAINs first */
static struct gpu_rom_note	notes[4];	/* the notes written */
static int	nnote, ndrop;
static struct gpu_rom_rec	recorded;	/* F9's approval, written */
static int	nrecord, f_record;	/* written; the write fails */
static int	vmm_end = -1;		/* the fake VMM's end of the bus */
static int	launched, closed_copies, cleaned, killed_vmm;
static int	got_container, got_group, forks;
static uint32_t	alerts[8];
static size_t	nalert;
static char	lines[64][1600];
static size_t	nline;

/* A failed leg's lines, for its reader. */
static void
dump_lines(void)
{
	size_t	i;

	for (i = 0; i < nline; i++)
		fprintf(stderr, "    | %.300s\n", lines[i]);
}

static uint64_t
fk_now(void)
{
	return (clk);
}

/* The seed this test's records carry; the challenge's bytes. */
static int
fk_rnd(void *buf, size_t n)
{
	size_t	i;

	if (n == SCRUB_SEED_LEN)
		memcpy(buf, seed, n);
	else
		for (i = 0; i < n; i++)
			((uint8_t *)buf)[i] = (uint8_t)(i * 37 + 11);
	return (0);
}

static pid_t	last_child = -1;

static pid_t
fk_fork(void)
{
	pid_t	pid;

	forks++;
	if ((pid = fork()) > 0)
		last_child = pid;
	return (pid);
}

static int
fk_kill(pid_t pid, int sig)
{
	if (pid == VMPID) {
		killed_vmm = 1;
		return (0);
	}
	if (f_nokill)
		return (0);	/* a child the kernel holds: no end */
	return (kill(pid, sig));
}

/* One line onto the write log: its writer's pid, the file, the value. */
static void
wlog_add(const char *rel, const char *val)
{
	FILE	*f;

	if ((f = fopen(wlog, "a")) != NULL) {
		fprintf(f, "%d %s %s\n", (int)getpid(), rel, val);
		(void)fclose(f);
	}
}

/* A reset's file: a function's reset, or a bridge's. */
static int
is_reset(const char *rel)
{
	size_t	n = strlen(rel);

	return ((n > 6 && strcmp(rel + n - 6, "/reset") == 0) ||
	    strstr(rel, "/reset_subordinate") != NULL);
}

/*
 * The fake kernel: a bind links the function to its driver when its
 * override names it, an unbind unlinks it; every other file is written
 * as it is.  Each write logged first.
 */
static int
fk_write(const char *sysroot, const char *rel, const char *val)
{
	char		 path[PATH_MAX], drv[64], ov[64], lnk[PATH_MAX];
	const char	*p;
	FILE		*f;
	size_t		 n;

	wlog_add(rel, val);
	fds_note();
	if (strncmp(rel, "bus/pci/drivers/", 16) == 0 &&
	    (p = strchr(rel + 16, '/')) != NULL) {
		n = (size_t)(p - (rel + 16));
		if (n >= sizeof(drv))
			return (-1);
		memcpy(drv, rel + 16, n);
		drv[n] = '\0';
		(void)snprintf(lnk, sizeof(lnk), "%s/bus/pci/devices/%s/driver",
		    sysroot, val);
		if (strcmp(p, "/bind") == 0) {
			(void)snprintf(path, sizeof(path),
			    "%s/bus/pci/devices/%s/driver_override", sysroot,
			    val);
			ov[0] = '\0';
			if ((f = fopen(path, "r")) != NULL) {
				if (fgets(ov, sizeof(ov), f) == NULL)
					ov[0] = '\0';
				(void)fclose(f);
			}
			ov[strcspn(ov, "\n")] = '\0';
			if (strcmp(ov, drv) != 0)
				return (-1);
			if (f_bind)
				return (0);	/* taken, and ignored */
			(void)snprintf(path, sizeof(path),
			    "../../../../bus/pci/drivers/%s", drv);
			return (symlink(path, lnk));
		}
		if (strcmp(p, "/unbind") == 0) {
			if (strcmp(drv, "vfio-pci") == 0 && f_unbind > 0) {
				f_unbind--;
				return (0);
			}
			return (unlink(lnk));
		}
	}
	if (f_hang && strstr(rel, "driver_override") != NULL &&
	    strcmp(val, "vfio-pci") == 0)
		for (;;)
			(void)pause();
	if (f_hold_hang && is_reset(rel))
		for (;;)
			(void)pause();
	if (f_reset && is_reset(rel))
		return (-1);
	if (f_eagain > 0 && strstr(rel, "/reset_subordinate") != NULL) {
		f_eagain--;
		errno = EAGAIN;
		return (-1);
	}
	(void)snprintf(path, sizeof(path), "%s/%s", sysroot, rel);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	fprintf(f, "%s\n", val);
	return (fclose(f) == 0 ? 0 : -1);
}

static int
fk_files(struct session_config *cfg, char *errbuf, size_t len)
{
	if (f_files) {
		(void)snprintf(errbuf, len, "scrub: not the digest the signed "
		    "index names");
		return (-1);
	}
	return (0);
}

static void
fk_files_close(struct session_config *cfg)
{
	if (cfg->vfio_container > 0 || cfg->vfio_group > 0)
		closed_copies++;
	session_vm_files_close(cfg);
}

/* The VMM's: the container and group are the fake /dev's, the bus made. */
static pid_t
fk_launch(struct session_config *cfg)
{
	struct stat	a, b;
	char		p[PATH_MAX];
	int		sv[2];

	launched++;
	(void)snprintf(p, sizeof(p), "%s/vfio/vfio", devr);
	got_container = fstat(cfg->vfio_container, &a) == 0 &&
	    stat(p, &b) == 0 && a.st_ino == b.st_ino;
	(void)snprintf(p, sizeof(p), "%s/vfio/%d", devr, GROUP);
	got_group = fstat(cfg->vfio_group, &a) == 0 && stat(p, &b) == 0 &&
	    a.st_ino == b.st_ino;
	if (f_launch || !cfg->scrub || strcmp(cfg->vfio_fns, GPU0 "," AUD0) ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	cfg->bus_fd = sv[0];
	vmm_end = sv[1];
	return (VMPID);
}

static void
fk_cleanup(void)
{
	cleaned++;
}

static void
fk_alert(uint32_t code, size_t g)
{
	if (nalert < sizeof(alerts) / sizeof(alerts[0]))
		alerts[nalert++] = code;
}

static void
fk_say(const char *line)
{
	if (nline < sizeof(lines) / sizeof(lines[0]))
		(void)strlcpy(lines[nline++], line, sizeof(lines[0]));
}

/*
 * The fake VFIO: a viable group, an attach, a device for each function
 * with its reset flag, a hot reset that reaches the card alone, a config
 * region and a ROM of fk_rom's bytes; each fault a flag.
 */
#define CFG_OFF		0x100000
#define ROM_OFF		0x200000
#define ROM_LEN		(64 * 1024)
static uint8_t	fk_romb[ROM_LEN];
static uint64_t	f_romsize = ROM_LEN;	/* the ROM region's size */
static int	f_eperm, f_noreset, f_hot_other, f_romshort, f_viable = 1;
static int	f_probe_hang, f_romerr;
static int	fk_set, fk_iommu;	/* the attach's order, a child's */
/* The record's answer: rc, its digest one bit off, a note. */
static int	f_rec_rc, f_rec_off, f_note;
static uint32_t	f_rec_src = GPU_ROM_SRC_CARD;

/* The descriptors this process holds, onto root/fds: "pid count". */
static void
fds_note(void)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[160];
	FILE		*f;
	int		 n = 0;

	if ((d = opendir("/proc/self/fd")) == NULL)
		return;
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.')
			n++;
	(void)closedir(d);
	(void)snprintf(p, sizeof(p), "%s/fds", root);
	if ((f = fopen(p, "a")) != NULL) {
		fprintf(f, "%d %d\n", (int)getpid(), n - 1);	/* not d's */
		(void)fclose(f);
	}
}

/* The most descriptors any child noted: stdio, its end, two of VFIO. */
static int
fds_most(void)
{
	char	p[160];
	FILE	*f;
	int	pid, n, most = -1;

	(void)snprintf(p, sizeof(p), "%s/fds", root);
	if ((f = fopen(p, "r")) == NULL)
		return (-1);
	while (fscanf(f, "%d %d", &pid, &n) == 2)
		if (n > most)
			most = n;
	(void)fclose(f);
	return (most);
}

/* A call out of the kernel's order or convention: logged, refused. */
static int
violation(const char *what)
{
	wlog_add("VIOLATION", what);
	errno = EINVAL;
	return (-1);
}

static int
fk_ioctl(int fd, unsigned long req, void *arg)
{
	struct vfio_group_status		*st = arg;
	struct vfio_device_info			*di = arg;
	struct vfio_region_info			*ri = arg;
	struct vfio_pci_hot_reset_info		*hi = arg;

	if (f_probe_hang)
		for (;;)
			(void)pause();
	switch (req) {
	case VFIO_GROUP_GET_STATUS:
		fds_note();
		st->flags = f_viable ? VFIO_GROUP_FLAGS_VIABLE : 0;
		return (0);
	case VFIO_GROUP_SET_CONTAINER:
		/* The group's, a pointer to the container's descriptor. */
		if (fd != 5 || *(int *)arg != 4)
			return (violation("SET_CONTAINER"));
		fk_set = 1;
		return (0);
	case VFIO_GROUP_UNSET_CONTAINER:
		if (fd != 5 || !fk_set)
			return (violation("UNSET_CONTAINER"));
		return (0);
	case VFIO_SET_IOMMU:
		/* The container's, after the attach, the type by value. */
		if (fd != 4 || !fk_set ||
		    (uintptr_t)arg != VFIO_TYPE1v2_IOMMU)
			return (violation("SET_IOMMU"));
		if (f_eperm) {
			errno = EPERM;
			return (-1);
		}
		fk_iommu = 1;
		return (0);
	case VFIO_GROUP_GET_DEVICE_FD:
		if (fd != 5 || !fk_iommu || (strcmp(arg, GPU0) != 0 &&
		    strcmp(arg, AUD0) != 0))
			return (violation("GET_DEVICE_FD"));
		return (open("/dev/null", O_RDWR | O_CLOEXEC));
	case VFIO_DEVICE_GET_INFO:
		di->flags = f_noreset ? 0 : VFIO_DEVICE_FLAGS_RESET;
		return (0);
	case VFIO_DEVICE_GET_PCI_HOT_RESET_INFO:
		hi->count = f_hot_other ? 2 : 1;
		hi->devices[0].group_id = GROUP;
		hi->devices[0].segment = 0;
		hi->devices[0].bus = 1;
		hi->devices[0].devfn = 0;
		hi->devices[1].group_id = GROUP + 1;
		hi->devices[1].bus = 2;
		hi->devices[1].devfn = 0;
		return (0);
	case VFIO_DEVICE_GET_REGION_INFO:
		if (ri->argsz < sizeof(*ri))
			return (violation("GET_REGION_INFO argsz"));
		if (f_romerr && ri->index == VFIO_PCI_ROM_REGION_INDEX) {
			errno = EIO;
			return (-1);
		}
		if (ri->index == VFIO_PCI_CONFIG_REGION_INDEX) {
			ri->offset = CFG_OFF;
			ri->size = 256;
			ri->flags = VFIO_REGION_INFO_FLAG_READ;
		} else if (ri->index == VFIO_PCI_ROM_REGION_INDEX) {
			ri->offset = ROM_OFF;
			ri->size = f_romsize;
			ri->flags = f_romsize != 0 ?
			    VFIO_REGION_INFO_FLAG_READ : 0;
		} else
			return (-1);
		return (0);
	default:
		errno = ENOTTY;
		return (-1);
	}
}

static ssize_t
fk_pread(int fd, void *buf, size_t n, off_t off)
{
	if (off >= CFG_OFF && off < CFG_OFF + 256) {
		memset(buf, 0, n);
		return ((ssize_t)n);
	}
	off -= ROM_OFF;
	if (off < 0 || (uint64_t)off >= f_romsize ||
	    (f_romshort && off >= ROM_LEN / 2))
		return (0);
	if ((uint64_t)off + n > ROM_LEN)
		n = off < ROM_LEN ? ROM_LEN - (size_t)off : 0;
	if (n == 0)
		return (0);
	memcpy(buf, fk_romb + off, n);
	return ((ssize_t)n);
}

static ssize_t
fk_pwrite(int fd, const void *buf, size_t n, off_t off)
{
	return ((ssize_t)n);
}

static const struct mon_vfio_ops	fk_vfio = {
	.ioctl = fk_ioctl,
	.pread = fk_pread,
	.pwrite = fk_pwrite,
};

/* The ROM: one image of 32 KiB that says it is the last, then 0xff. */
static void
fk_rom_init(void)
{
	memset(fk_romb, 0xff, sizeof(fk_romb));
	memset(fk_romb, 0x11, 32 * 1024);
	fk_romb[0] = 0x55;
	fk_romb[1] = 0xaa;
	fk_romb[0x18] = 0x1c;
	fk_romb[0x19] = 0;
	memcpy(fk_romb + 0x1c, "PCIR", 4);
	fk_romb[0x1c + 0x0a] = 0x18;
	fk_romb[0x1c + 0x0b] = 0;
	fk_romb[0x1c + 0x10] = 64;		/* 64 sectors: 32 KiB */
	fk_romb[0x1c + 0x11] = 0;
	fk_romb[0x1c + 0x15] = 0x80;
}

/* The record, as the world approved the fake ROM, or not. */
static int
fk_rom_read(const struct gpu_rom_id *id, struct gpu_rom_rec *rec,
    struct gpu_rom_note *note, int *has_note)
{
	memset(rec, 0, sizeof(*rec));
	rec->id = *id;
	rec->src = f_rec_src;
	if (f_rec_src != GPU_ROM_SRC_NONE) {
		rec->len = ROM_LEN;
		rec->watched = 32 * 1024;
		sha256(fk_romb, ROM_LEN, rec->sha);
	}
	rec->sha[0] ^= (uint8_t)f_rec_off;
	*has_note = f_note;
	if (f_note) {
		memset(note, 0, sizeof(*note));
		note->id = *id;
		(void)strlcpy(note->session, "work", sizeof(note->session));
	}
	return (f_rec_rc);
}

static void
fk_note(const struct gpu_rom_note *n)
{
	if (nnote < (int)(sizeof(notes) / sizeof(notes[0])))
		notes[nnote++] = *n;
}

static void
fk_note_drop(const struct gpu_rom_id *id)
{
	ndrop++;
}

static int
fk_record(const struct gpu_rom_rec *rec)
{
	if (f_record)
		return (-1);
	recorded = *rec;
	nrecord++;
	return (0);
}

/* The hold child's open of the group: EBUSY when a descriptor lives. */
static int
fk_open(const char *path, int flags)
{
	if (f_busy) {
		errno = EBUSY;
		return (-1);
	}
	return (open(path, flags));
}

static const struct mon_scrub_ops	fk_ops = {
	.now = fk_now,
	.rnd = fk_rnd,
	.fork = fk_fork,
	.kill = fk_kill,
	.write = fk_write,
	.files = fk_files,
	.files_close = fk_files_close,
	.launch = fk_launch,
	.cleanup = fk_cleanup,
	.alert = fk_alert,
	.say = fk_say,
	.vfio = &fk_vfio,
	.rom_read = fk_rom_read,
	.note = fk_note,
	.note_drop = fk_note_drop,
	.record = fk_record,
	.open = fk_open,
};

static int
rm_one(const char *p, const struct stat *st, int fl, struct FTW *ftw)
{
	return (remove(p));
}

/* A file under the root, its dirs made, holding val. */
static int
mkfile(const char *dir, const char *rel, const char *val)
{
	char	p[PATH_MAX], *q;
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, rel);
	for (q = p + 1; (q = strchr(q, '/')) != NULL; q++) {
		*q = '\0';
		if (mkdir(p, 0755) != 0 && errno != EEXIST)
			return (-1);
		*q = '/';
	}
	if ((f = fopen(p, "w")) == NULL)
		return (-1);
	fputs(val, f);
	return (fclose(f));
}

/*
 * A function's config space: 256 bytes, the capability list on, its PCI
 * Express capability at 0x40 with errs in Device Status.
 */
static void
cfg_make(const char *addr, uint16_t errs)
{
	uint8_t	c[256];
	char	p[PATH_MAX];
	FILE	*f;

	memset(c, 0, sizeof(c));
	c[0x06] = 0x10;
	c[0x34] = 0x40;
	c[0x40] = 0x10;
	c[0x41] = 0;
	c[0x4a] = (uint8_t)errs;
	c[0x4b] = 0xc0;		/* a mark the write-back of two bytes clears */
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/config", sysr,
	    addr);
	if ((f = fopen(p, "w")) != NULL) {
		(void)fwrite(c, 1, sizeof(c), f);
		(void)fclose(f);
	}
}

/* Device Status as last written: the bits written back, the mark gone. */
static int
cfg_errs(const char *addr)
{
	uint8_t	c[256];
	char	p[PATH_MAX];
	FILE	*f;
	int	v = -1;

	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/config", sysr,
	    addr);
	if ((f = fopen(p, "r")) != NULL) {
		if (fread(c, 1, sizeof(c), f) == sizeof(c))
			v = c[0x4a] | c[0x4b] << 8;
		(void)fclose(f);
	}
	return (v);
}

/*
 * A fresh world: the GPU on pci-stub, its audio on none, both overridden
 * pci-stub, FLR on each, BAR1 256 MiB; the fake /dev; the faults off.
 */
static void
world(void)
{
	char	p[PATH_MAX], t[PATH_MAX];

	if (root[0] != '\0')
		(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	(void)strlcpy(root, "/tmp/test_mon_scrub.XXXXXX", sizeof(root));
	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		exit(1);
	}
	(void)snprintf(sysr, sizeof(sysr), "%s/sys", root);
	(void)snprintf(devr, sizeof(devr), "%s/dev", root);
	(void)snprintf(wlog, sizeof(wlog), "%s/writes", root);
	(void)mkfile(sysr, "bus/pci/drivers/pci-stub/unbind", "");
	(void)mkfile(sysr, "bus/pci/drivers/vfio-pci/unbind", "");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/driver_override",
	    "pci-stub\n");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/reset_method",
	    "flr bus\n");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource",
	    "0x0000000083000000 0x0000000083ffffff 0x0000000000040200\n"
	    "0x0000006000000000 0x000000600fffffff 0x000000000014220c\n"
	    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
	    "0x0000000084000000 0x000000008407ffff 0x0000000000046200\n");
	(void)mkfile(sysr, "bus/pci/devices/" AUD0 "/driver_override",
	    "pci-stub\n");
	(void)mkfile(sysr, "bus/pci/devices/" AUD0 "/reset_method",
	    "af_flr\n");
	(void)mkfile(sysr, "bus/pci/devices/" BRIDGE "/reset_subordinate",
	    "0\n");
	cfg_make(GPU0, 0x5);
	cfg_make(BRIDGE, 0);
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/" GPU0 "/driver",
	    sysr);
	(void)snprintf(t, sizeof(t), "../../../../bus/pci/drivers/pci-stub");
	(void)symlink(t, p);
	(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/devices/" GPU0,
	    GROUP);
	(void)mkfile(sysr, t, "");
	(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/devices/" AUD0,
	    GROUP);
	(void)mkfile(sysr, t, "");
	(void)mkfile(sysr, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "N\n");
	(void)mkfile(devr, "vfio/vfio", "");
	(void)snprintf(t, sizeof(t), "vfio/%d", GROUP);
	(void)mkfile(devr, t, "");
	(void)mkfile(root, "writes", "");
	clk = 1000;
	launched = closed_copies = cleaned = killed_vmm = 0;
	got_container = got_group = forks = 0;
	nalert = nline = 0;
	if (vmm_end >= 0)
		(void)close(vmm_end);
	vmm_end = -1;
}

/* The fake kernel's faults off. */
static void
faults_off(void)
{
	f_files = f_bind = f_unbind = f_reset = f_hang = f_hold_hang = 0;
	f_launch = 0;
	f_eperm = f_noreset = f_hot_other = f_romshort = f_probe_hang = 0;
	f_romerr = 0;
	f_nokill = 0;
	f_busy = f_eagain = 0;
	nnote = ndrop = 0;
	nrecord = f_record = 0;
	f_viable = 1;
	f_romsize = ROM_LEN;
	f_rec_rc = f_rec_off = f_note = 0;
	f_rec_src = GPU_ROM_SRC_CARD;
	fk_rom_init();
}

/* The writes so far, in order, "rel val" a line, and whether any was ours. */
static int
writes(char *buf, size_t len, int *mine)
{
	char	line[512], *sp;
	FILE	*f;
	int	n = 0;

	buf[0] = '\0';
	*mine = 0;
	if ((f = fopen(wlog, "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (atoi(line) == (int)getpid())
			*mine = 1;
		if ((sp = strchr(line, ' ')) != NULL)
			(void)strlcat(buf, sp + 1, len);
		n++;
	}
	(void)fclose(f);
	return (n);
}

/* What the fake VMM does: its faults, by stage. */
struct vm {
	int	silent;		/* sends nothing */
	int	exit_first;	/* exits at once with status */
	int	status;		/* its exit's */
	uint64_t size;		/* SIZE's and the REPORT's */
	int	no_report;
	int	no_answer;
	int	no_exit;
	int	bad_word;
	int	junk;		/* bytes past the ANSWER */
	int	two_reports;
	int	cut;		/* half a REPORT, then its end */
	int	mute_after;	/* the guest says it is done: no ANSWER */
	void	(*mut)(struct scrub_report *);
};

/* The fake VMM's turn: what came in, answered as v says. */
static int
vm_turn(const struct vm *v, int *stage)
{
	struct scrub_report	r;
	struct scrub_answer	a;
	struct scrub_key	k;
	uint8_t			rec[SCRUB_REC];
	struct scrub_challenge	c;
	ssize_t			n;
	int			i;

	if (vmm_end < 0)
		return (0);
	if ((n = recv(vmm_end, rec, sizeof(rec), MSG_DONTWAIT | MSG_WAITALL))
	    != SCRUB_REC)
		return (0);
	if (*stage == 0 && scrub_hdr_ok(rec, SCRUB_SEED)) {
		*stage = 1;
		if (v->silent || v->exit_first)
			return (v->exit_first);
		size_rec(rec, v->size);
		(void)send(vmm_end, rec, SCRUB_REC, MSG_NOSIGNAL);
		if (v->no_report)
			return (0);
		good(&r);
		r.size = v->size;
		if (v->mut != NULL)
			v->mut(&r);
		if (v->cut) {
			(void)send(vmm_end, &r, SCRUB_REC / 2, MSG_NOSIGNAL);
			return (1);
		}
		(void)send(vmm_end, &r, SCRUB_REC, MSG_NOSIGNAL);
		if (v->two_reports)
			(void)send(vmm_end, &r, SCRUB_REC, MSG_NOSIGNAL);
		if (v->two_reports || v->mute_after)
			return (1);
		return (0);
	}
	if (*stage == 1 && scrub_hdr_ok(rec, SCRUB_CHALLENGE)) {
		*stage = 2;
		if (v->no_answer)
			return (0);
		memcpy(&c, rec, sizeof(c));
		memset(&a, 0, sizeof(a));
		scrub_hdr_set(&a, SCRUB_ANSWER);
		memcpy(a.seed, seed, sizeof(seed));
		scrub_keys(seed, &k);
		for (i = 0; i < SCRUB_WORDS; i++)
			a.word[i] = scrub_word(&k, c.addr[i]);
		if (v->bad_word)
			a.word[5] ^= 1;
		(void)send(vmm_end, &a, SCRUB_REC, MSG_NOSIGNAL);
		if (v->junk)
			(void)send(vmm_end, "xyz", 3, MSG_NOSIGNAL);
		return (!v->no_exit);
	}
	return (0);
}

/* Children reaped, each told to the routine; the VMM's when it ends. */
static void
reap(struct mon_scrub *s)
{
	pid_t	pid;
	int	st;

	while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
		(void)mon_scrub_reaped(s, pid, st);
}

/*
 * One run to its end: the routine stepped as the monitor's loop would,
 * the fake VMM answering, the clock moved on 500 ms whenever nothing is
 * ready.  The GPU's state after.
 */
static int
drive(struct mon_scrub *s, const struct vm *v)
{
	struct pollfd	pfd[3];
	int		i, stage = 0, ended = 0, rc, ch, bus;

	for (i = 0; i < 2000 && s->phase != MON_SCRUB_IDLE; i++) {
		pfd[0].fd = mon_scrub_ch(s);
		pfd[1].fd = mon_scrub_bus(s);
		pfd[2].fd = ended ? -1 : vmm_end;
		pfd[0].events = pfd[1].events = pfd[2].events = POLLIN;
		pfd[0].revents = pfd[1].revents = pfd[2].revents = 0;
		rc = poll(pfd, 3, 20);
		reap(s);
		if (pfd[2].revents != 0 && !ended && vm_turn(v, &stage)) {
			/* Its end: the reap may come before the last read. */
			ended = 1;
			(void)mon_scrub_reaped(s, VMPID, v->exit_first ?
			    v->status : v->status);
		}
		ch = pfd[0].fd >= 0 && pfd[0].revents != 0;
		bus = pfd[1].fd >= 0 && pfd[1].revents != 0;
		(void)mon_scrub_step(s, ch, bus);
		if (killed_vmm && !ended) {
			ended = 1;
			killed_vmm = 0;
			(void)mon_scrub_reaped(s, VMPID, SIGKILL);
		}
		/*
		 * The clock moves on only while no child of the hand-off
		 * works, or one is meant to hang: a slow fork is not a
		 * deadline missed.
		 */
		if (rc == 0 && (s->child == -1 || f_hang || f_hold_hang ||
		    f_probe_hang))
			clk += 500;
	}
	reap(s);
	/* The fake VMM's end goes with its run: the next starts with none. */
	if (vmm_end >= 0)
		(void)close(vmm_end);
	vmm_end = -1;
	return (s->phase == MON_SCRUB_IDLE);
}

static struct mon_scrub_job	job;
static struct gpu_one		one;

/* A job of the fake card: both functions, FLR, the test's row. */
static void
job_set(void)
{
	memset(&job, 0, sizeof(job));
	(void)strlcpy(job.fn[0], GPU0, sizeof(job.fn[0]));
	(void)strlcpy(job.fn[1], AUD0, sizeof(job.fn[1]));
	job.nfn = 2;
	job.group = GROUP;
	job.flr = 1;
	(void)strlcpy(job.bridge, BRIDGE, sizeof(job.bridge));
	(void)strlcpy(job.root, BRIDGE, sizeof(job.root));
	job.win = 1;
	job.row = row;
	memset(&one, 0, sizeof(one));
}

/* A run of v on a fresh world: started, driven to its end. */
static int
run(struct mon_scrub *s, const struct vm *v)
{
	world();
	job_set();
	mon_scrub_init(s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	if (mon_scrub_start(s, &job, &one, 3) != 0)
		return (0);
	return (drive(s, v));
}

/* Whether any line said holds w. */
static int
said(const char *w)
{
	size_t	i;

	for (i = 0; i < nline; i++)
		if (strstr(lines[i], w) != NULL)
			return (1);
	return (0);
}

/* The driver function addr has now: "" none. */
static const char *
drv_of(const char *addr)
{
	static char	d[64];

	gpu_driver(sysr, addr, d, sizeof(d));
	return (d);
}

static void	mut_left(struct scrub_report *r)
{
	r->left[0].off = S - 3 * LEFT;
	r->left[0].len = 3 * LEFT;
	r->written = r->verified = S - 3 * LEFT;
	r->locks[3] = (uint32_t)(((S - 3 * LEFT) >> 12) << 4);
}
static void	mut_regs(struct scrub_report *r) { r->regs_verified = 3; }
static void	mut_all_left(struct scrub_report *r)
{
	r->left[0].off = 0;
	r->left[0].len = S;
	r->written = r->verified = 0;
	r->locks[3] = 0;
}
static void	mut_guest(struct scrub_report *r)
{
	r->reason = SCRUB_R_WPR2;
}
static void	mut_mism(struct scrub_report *r)
{
	r->mismatched = 1;
	r->verified -= 8;
	r->first = 0x1000;
}

static void	box_of(struct gpu_box *, struct gpu_fn *, size_t);

static void
test_routine(void)
{
	struct mon_scrub	s;
	struct vm		v;
	struct pollfd		pfd;
	char			w[4096], exp[1024];
	int			mine, n;

	printf("the routine:\n");
	faults_off();
	memset(&v, 0, sizeof(v));
	v.size = S;
	check(run(&s, &v) && one.scrub == GPU_SCRUB_CLEAN &&
	    one.scrub_why == SCRUB_W_CLEAN, "a good run: clean");
	n = writes(w, sizeof(w), &mine);
	(void)snprintf(exp, sizeof(exp),
	    "bus/pci/devices/%s/reset_method flr\n"
	    "bus/pci/devices/%s/reset_method af_flr\n"
	    "bus/pci/devices/%s/driver_override vfio-pci\n"
	    "bus/pci/drivers/pci-stub/unbind %s\n"
	    "bus/pci/drivers/vfio-pci/bind %s\n"
	    "bus/pci/devices/%s/driver_override vfio-pci\n"
	    "bus/pci/drivers/vfio-pci/bind %s\n"
	    "bus/pci/devices/%s/reset 1\n"
	    "bus/pci/devices/%s/reset 1\n"
	    "bus/pci/devices/%s/reset_subordinate 1\n"
	    "bus/pci/devices/%s/driver_override pci-stub\n"
	    "bus/pci/drivers/vfio-pci/unbind %s\n"
	    "bus/pci/devices/%s/driver_override pci-stub\n"
	    "bus/pci/drivers/vfio-pci/unbind %s\n",
	    GPU0, AUD0, GPU0, GPU0, GPU0, AUD0, AUD0, GPU0, AUD0, BRIDGE,
	    GPU0, GPU0, AUD0, AUD0);
	check(strcmp(w, exp) == 0, "the order: reset_method's word, override, "
	    "unbind, bind; then FLR, the bus reset (the probe found the card "
	    "alone), override pci-stub, unbind");
	if (strcmp(w, exp) != 0)
		fprintf(stderr, "    the writes:\n%s", w);
	check(n == 14 && !mine, "no sysfs write in the loop's own process");
	check(said(GPU0 " errors 0x5 cleared") && said(BRIDGE " errors 0;") &&
	    cfg_errs(GPU0) == 0x0005 && cfg_errs(BRIDGE) == 0xc000,
	    "the error bits: the GPU's and its root port's read, set ones "
	    "written back to clear");
	check(launched == 1 && got_container && got_group &&
	    closed_copies >= 1 && cleaned == 1, "the launch on the take's "
	    "container and group; the monitor's copies closed; the cgroup "
	    "ended");
	check(said("driver_override <- vfio-pci 0 ms") &&
	    said("reset <- 1 0 ms"), "each write's time in a gpu: line");
	check(said("SIZE 67108864 bytes") && said("the CHALLENGE sent") &&
	    said("every word holds") && said("the VMM exited 0") &&
	    said("clean; ") && said("seed 0102030405"),
	    "a gpu: line a step, and the run's with the seed");
	check(one.scrub_at.proven == SCRUB_PROVEN &&
	    one.scrub_at.refused == 0 && nalert == 0,
	    "clean: checks 3, 5 and 8 proven, no alert");
	check(strcmp(drv_of(GPU0), "") == 0 && strcmp(drv_of(AUD0), "") == 0,
	    "held again: no driver bound, overrides pci-stub");

	/* Each REPORT the monitor finds not clean, by its reason. */
#define NOT(what, want, set) do {					\
		faults_off();						\
		memset(&v, 0, sizeof(v));				\
		v.size = S;						\
		set;							\
		check(run(&s, &v) && one.scrub == GPU_SCRUB_DIRTY &&	\
		    one.scrub_why == (want) && nalert == 1 &&		\
		    alerts[0] == ALERT_GPU_SCRUB(want), what);		\
	} while (0)
	NOT("a size other than the row's: \"size\"", SCRUB_W_SIZE,
	    v.size = S + 0x1000);
	NOT("a remainder over the row's: \"remainder\"", SCRUB_W_REMAINDER,
	    v.mut = mut_left);
	NOT("a scratch mask short: \"scratch\"", SCRUB_W_SCRATCH,
	    v.mut = mut_regs);
	NOT("one ANSWER word wrong: \"challenge\"", SCRUB_W_CHALLENGE,
	    v.bad_word = 1);
	memset(&v, 0, sizeof(v));
	v.size = S;
	v.mut = mut_all_left;
	faults_off();
	check(run(&s, &v) && one.scrub == GPU_SCRUB_DIRTY &&
	    one.scrub_why != SCRUB_W_TIMEOUT &&
	    said("no CHALLENGE could go out"), "a REPORT with no word to "
	    "challenge: the VMM ended at once, its own reason, no timeout");
	NOT("the guest's own reason: its words", SCRUB_W_GUEST,
	    (v.mut = mut_guest, v.mute_after = 1));
	check(one.scrub_guest == SCRUB_R_WPR2, "the REPORT's reason kept");
	NOT("a mismatch: \"mismatch\"", SCRUB_W_MISMATCH,
	    (v.mut = mut_mism, v.mute_after = 1));
	NOT("a second REPORT: \"malformed\"", SCRUB_W_MALFORMED,
	    v.two_reports = 1);
	NOT("bytes past the ANSWER: \"malformed\"", SCRUB_W_MALFORMED,
	    v.junk = 1);
	NOT("a record cut short: \"malformed\"", SCRUB_W_MALFORMED,
	    v.cut = 1);

	/* The deadlines: SIGKILL, "timeout". */
	NOT("no SIZE in SCRUB_BOOT_MS: killed, \"timeout\"", SCRUB_W_TIMEOUT,
	    v.silent = 1);
	NOT("no REPORT by its deadline: killed, \"timeout\"",
	    SCRUB_W_TIMEOUT, v.no_report = 1);
	NOT("no ANSWER: killed, \"timeout\"", SCRUB_W_TIMEOUT,
	    v.no_answer = 1);
	NOT("no exit after the ANSWER: killed, \"timeout\"", SCRUB_W_TIMEOUT,
	    v.no_exit = 1);
	check(said("a deadline passed") && cleaned == 1,
	    "the kill said, the reap after it");
	faults_off();
	memset(&v, 0, sizeof(v));
	v.size = S;
	v.silent = 1;
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	(void)mon_scrub_start(&s, &job, &one, 3);
	for (n = 0; n < 400 && s.phase != MON_SCRUB_VMM_REAP; n++) {
		pfd.fd = mon_scrub_ch(&s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		(void)poll(&pfd, 1, 5);
		reap(&s);
		(void)mon_scrub_step(&s, pfd.fd >= 0 && pfd.revents != 0, 0);
		if (s.phase == MON_SCRUB_RUN)
			clk += 1000;
	}
	check(s.phase == MON_SCRUB_VMM_REAP && mon_scrub_step(&s, 0, 0) ==
	    1000, "a kill's reap awaited: the loop's poll not spun");
	(void)mon_scrub_reaped(&s, VMPID, SIGKILL);
	check(drive(&s, &v) && one.scrub_why == SCRUB_W_TIMEOUT,
	    "then the hold, \"timeout\"");

	/* The VMM's exits. */
	NOT("exit 1 before SIZE: \"setup\"", SCRUB_W_SETUP,
	    (v.exit_first = 1, v.status = 1 << 8));
	NOT("exit 9: \"device error\"", SCRUB_W_DEVICE,
	    (v.exit_first = 1, v.status = 9 << 8));
	NOT("exit 4, a panic: \"crash\"", SCRUB_W_CRASH,
	    (v.mute_after = 1, v.status = 4 << 8));
	NOT("a signal: \"crash\"", SCRUB_W_CRASH,
	    (v.mute_after = 1, v.status = SIGSEGV));
	NOT("exit 7 before SIZE: \"setup\"", SCRUB_W_SETUP,
	    (v.exit_first = 1, v.status = 7 << 8));
	check(one.scrub_at.refused == 1U << 5 && one.scrub_at.proven == 0,
	    "exit 7: check 5 refused");
	NOT("exit 6: \"setup\"", SCRUB_W_SETUP,
	    (v.exit_first = 1, v.status = 6 << 8));
	check(one.scrub_at.refused == 1U << 3, "exit 6: check 3 refused");
	NOT("exit 8: \"setup\"", SCRUB_W_SETUP,
	    (v.exit_first = 1, v.status = 8 << 8));
	check(one.scrub_at.refused == 1U << 8, "exit 8: check 8 refused");

	/* The image, the take, the hold. */
	world();
	job_set();
	faults_off();
	f_files = 1;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 &&
	    s.phase == MON_SCRUB_IDLE && one.scrub == GPU_SCRUB_DIRTY &&
	    one.scrub_why == SCRUB_W_SIGNATURE && forks == 0 &&
	    writes(w, sizeof(w), &mine) == 0 && nalert == 1 &&
	    alerts[0] == ALERT_GPU_SCRUB(SCRUB_W_SIGNATURE),
	    "a blob the index refuses: \"signature\", no child, no write");

	NOT("a bind that does not read back: \"hand-off\", then the hold",
	    SCRUB_W_HANDOFF, f_bind = 1);
	check(launched == 0 && strstr((writes(w, sizeof(w), &mine), w),
	    "driver_override pci-stub") != NULL, "no launch; held again");
	NOT("a take child past SCRUB_HAND_MS: killed, \"hand-off\"",
	    SCRUB_W_HANDOFF, f_hang = 1);
	check(launched == 0 && said("the take child gave no answer") &&
	    strcmp(drv_of(GPU0), "pci-stub") == 0, "no launch; the hold "
	    "after the reap: still on pci-stub, never bound");
	memset(&v, 0, sizeof(v));
	v.size = S;
	world();
	job_set();
	faults_off();
	f_hold_hang = 1;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.scrub == GPU_SCRUB_LEFT && said("the hold child gave no "
	    "answer") && nalert == 1, "a hold child past SCRUB_HAND_MS: "
	    "killed, the card read back: \"left on vfio-pci\"");
	NOT("a reset that fails: \"reset\"", SCRUB_W_RESET, f_reset = 1);
	NOT("the launch fails: \"setup\"", SCRUB_W_SETUP, f_launch = 1);

	memset(&v, 0, sizeof(v));
	v.size = S;
	world();
	job_set();
	faults_off();
	f_unbind = 1;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.scrub == GPU_SCRUB_CLEAN && said("; again; "),
	    "an unbind that reads back at its retry: held, clean");

	world();
	job_set();
	faults_off();
	f_unbind = 99;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.scrub == GPU_SCRUB_LEFT && one.scrub_why == SCRUB_W_LEFT &&
	    nalert == 1 && alerts[0] == ALERT_GPU_SCRUB(SCRUB_W_LEFT) &&
	    (one.fails & (1U << GPU_GATE_HELD)) &&
	    one.first == GPU_GATE_HELD,
	    "an unbind that does not read back twice: \"left on vfio-pci\", "
	    "its alert, check 1 failed");
	check(mon_scrub_start(&s, &job, &one, 3) == -1 &&
	    one.hand == GPU_HAND_HELD && one.hand_why == GPU_HELD_LEFT &&
	    !mon_scrub_hand_ok(one.hand, 0) && !mon_scrub_hand_ok(one.hand,
	    1), "left: held for the boot, no later hand-off, scrub or guest");

	/* The next GPU's run carries nothing of this one's. */
	{
		struct gpu_box	box;
		struct gpu_fn	fn[1];

		box_of(&box, fn, 1);
		fn[0].group = -1;
		nalert = 0;
		forks = 0;
		check(mon_scrub_tick(&s, &box, 0, 0) >= 0 &&
		    s.phase == MON_SCRUB_IDLE && forks == 0 &&
		    box.g[0].hand == GPU_HAND_HELD &&
		    box.g[0].hand_why == GPU_HELD_GATE &&
		    box.g[0].hand_check == box.g[0].first &&
		    box.g[0].scrub == GPU_SCRUB_NOT &&
		    box.g[0].scrub_at.refused == 0 && nalert == 1 &&
		    alerts[0] == ALERT_GPU_CHECK(box.g[0].first),
		    "a card with no group after one left: the gate before the "
		    "take holds it, its check's alert, no child, none "
		    "of the last run's state");
	}

	faults_off();
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr, "");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 &&
	    one.scrub_why == SCRUB_W_SETUP && forks == 0 &&
	    writes(w, sizeof(w), &mine) == 0, "no VMM: \"setup\", the card "
	    "never taken");
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
#undef NOT
}

/*
 * A probe's leg: faults set on a fresh world, the cycle driven to its
 * end; the GPU held with why, alert the first raised.
 */
#define PROBE(what, set, why, alert) do {				\
		faults_off();						\
		memset(&v, 0, sizeof(v));				\
		v.size = S;						\
		world();						\
		job_set();						\
		set;							\
		mon_scrub_init(&s, &fk_ops, sysr, devr,			\
		    "/usr/bin/swm-vmm");					\
		check(mon_scrub_start(&s, &job, &one, 3) == 0 &&	\
		    drive(&s, &v) && one.hand == GPU_HAND_HELD &&	\
		    one.hand_why == (why) && nalert >= 1 &&		\
		    alerts[0] == (alert) && launched == 0 &&		\
		    one.scrub == GPU_SCRUB_NOT &&			\
		    strstr((writes(w, sizeof(w), &mine), w),		\
		    "driver_override pci-stub") != NULL && !mine, what);	\
	} while (0)

/* The ROM BAR's resource line, the seventh: start 0, the boot copy. */
static void
boot_copy(void)
{
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource",
	    "0x83000000 0x83ffffff 0x40200\n"
	    "0x6000000000 0x600fffffff 0x14220c\n"
	    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
	    "0x0000000000000000 0x000000000007ffff 0x0\n");
}

/* The ROM BAR as x86's video fixup leaves it: the shadow at 0xc0000. */
static void
shadow_copy(void)
{
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource",
	    "0x83000000 0x83ffffff 0x40200\n"
	    "0x6000000000 0x600fffffff 0x14220c\n"
	    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
	    "0x00000000000c0000 0x00000000000dffff 0x0000000000000202\n");
}

static void
test_probe(void)
{
	struct mon_scrub	s;
	struct vm		v;
	char			w[4096], t[128];
	int			mine, st;

	printf("the probe and the ROM:\n");
	PROBE("no record: \"no recorded ROM\", its alert, no scrub, held "
	    "again", f_rec_rc = 1, GPU_HELD_NO_RECORD, ALERT_GPU_ROM_NEW);
	PROBE("a record that does not open: its own reason, apart",
	    f_rec_rc = -1, GPU_HELD_RECORD_BAD, ALERT_GPU_RECORD_BAD);
	PROBE("a digest one bit off: \"ROM changed\"", f_rec_off = 1,
	    GPU_HELD_ROM_CHANGED, ALERT_GPU_ROM_CHANGED);
	PROBE("with a note: \"ROM changed after\" its guest",
	    (f_rec_off = 1, f_note = 1), GPU_HELD_ROM_CHANGED_VM,
	    ALERT_GPU_ROM_CHANGED_VM);
	PROBE("EPERM at the attach: check 3 refused", f_eperm = 1,
	    GPU_HELD_REFUSED, ALERT_GPU_CHECK(3));
	check(one.hand_check == 3 && (one.hand_at.refused & (1U << 3)),
	    "its gpu_attach: check 3 refused");
	PROBE("allow_unsafe_interrupts Y after the attach: check 3 refused",
	    (void)mkfile(sysr, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "Y\n"), GPU_HELD_REFUSED,
	    ALERT_GPU_CHECK(3));
	PROBE("no reset flag after the open, with FLR: check 5 refused",
	    f_noreset = 1, GPU_HELD_REFUSED, ALERT_GPU_CHECK(5));
	PROBE("bus only, a hot reset that reaches another device: check 5 "
	    "refused", (f_hot_other = 1, job.flr = 0), GPU_HELD_REFUSED,
	    ALERT_GPU_CHECK(5));
	PROBE("a member of the group not the card's: refused", {
		(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/devices/"
		    "0000:01:00.2", GROUP);
		(void)mkfile(sysr, t, "");
		(void)mkfile(sysr, "bus/pci/devices/0000:01:00.2/class",
		    "0x040300\n");
	}, GPU_HELD_REFUSED, ALERT_GPU_CHECK(7));
	PROBE("ROM size 0 against a card's record: changed", f_romsize = 0,
	    GPU_HELD_ROM_CHANGED, ALERT_GPU_ROM_CHANGED);
	PROBE("a ROM BAR start of 0, the boot copy, against a card's record: "
	    "changed", boot_copy(), GPU_HELD_ROM_CHANGED,
	    ALERT_GPU_ROM_CHANGED);
	PROBE("the shadowed ROM (IORESOURCE_ROM_SHADOW): the boot copy, "
	    "against a card's record: changed", shadow_copy(),
	    GPU_HELD_ROM_CHANGED, ALERT_GPU_ROM_CHANGED);
	PROBE("no resource line for the ROM BAR: \"ROM unreadable\"",
	    (void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource", "0 0 0\n"),
	    GPU_HELD_ROM_UNREAD, ALERT_GPU_ROM_UNREAD);
	PROBE("the ROM region's info refused: \"ROM unreadable\", not \"no "
	    "image\"", (f_romerr = 1, f_rec_src = GPU_ROM_SRC_NONE),
	    GPU_HELD_ROM_UNREAD, ALERT_GPU_ROM_UNREAD);
	PROBE("a ROM past 16 MiB: \"ROM unreadable\"",
	    f_romsize = GPU_ROM_MAX + 4096, GPU_HELD_ROM_UNREAD,
	    ALERT_GPU_ROM_UNREAD);
	PROBE("a short read: \"ROM unreadable\"", f_romshort = 1,
	    GPU_HELD_ROM_UNREAD, ALERT_GPU_ROM_UNREAD);

	/* Each source matches its own record: the scrub goes on. */
	faults_off();
	memset(&v, 0, sizeof(v));
	v.size = S;
	world();
	job_set();
	f_romsize = 0;
	f_rec_src = GPU_ROM_SRC_NONE;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.hand == GPU_HAND_CLEAN && launched == 1,
	    "no ROM image against a record of none: scrubbed");
	faults_off();
	world();
	job_set();
	boot_copy();
	f_rec_src = GPU_ROM_SRC_BOOT;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.hand == GPU_HAND_CLEAN && one.rom.src == GPU_ROM_SRC_BOOT,
	    "the boot copy against a record of it: scrubbed");

	/* The cycle: the first probe, the scrub, the second, ready. */
	faults_off();
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.hand == GPU_HAND_CLEAN && one.scrub == GPU_SCRUB_CLEAN &&
	    one.rom.watched == 32 * 1024 && one.rom.len == ROM_LEN &&
	    (one.hand_at.proven & (1U << 3)) && (one.hand_at.proven &
	    (1U << 5)) && one.hand_at.refused == 0,
	    "the first probe matches: scrubbed clean on its descriptors; "
	    "checks 3 and 5 proven, the walk's 32 KiB of 64");
	launched = 0;
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.hand == GPU_HAND_READY && launched == 0 &&
	    fcntl(one.ready[0], F_GETFD) != -1 &&
	    fcntl(one.ready[1], F_GETFD) != -1 &&
	    strcmp(drv_of(GPU0), "vfio-pci") == 0,
	    "the second probe, the same: ready, the container and the group "
	    "kept, vfio-pci bound, no launch");
	check(!mon_scrub_hand_ok(one.hand, 0) && mon_scrub_hand_ok(one.hand,
	    1), "ready: a guest's, never taken again by the monitor");
	check(strstr((writes(w, sizeof(w), &mine), w), "VIOLATION") == NULL,
	    "the probe's VFIO calls in the kernel's order and conventions");
	check(fds_most() >= 4 && fds_most() <= 6, "every child holds stdio, "
	    "its answer's end and, the probe, the container and the group: "
	    "none of the monitor's");
	(void)close(one.ready[0]);
	(void)close(one.ready[1]);

	faults_off();
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	(void)mon_scrub_start(&s, &job, &one, 3);
	(void)drive(&s, &v);
	fk_romb[100] ^= 1;		/* served from state a guest can write */
	nalert = 0;
	check(one.hand == GPU_HAND_CLEAN && mon_scrub_start(&s, &job, &one,
	    3) == 0 && drive(&s, &v) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_ROM_CHANGED && nalert == 1 &&
	    alerts[0] == ALERT_GPU_ROM_CHANGED,
	    "a second probe whose digest is not the first's: \"ROM changed\","
	    " held, no ready");

	/* A probe past its deadline; one the kernel never lets go. */
	PROBE("a probe past SCRUB_HAND_MS: killed, its descriptors closed, "
	    "the hold after its reap", f_probe_hang = 1, GPU_HELD_HANDOFF,
	    ALERT_GPU_SCRUB(SCRUB_W_HANDOFF));
	faults_off();
	world();
	job_set();
	f_probe_hang = 1;
	f_nokill = 1;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s, &v) &&
	    one.hand == GPU_HAND_HELD && one.hand_why == GPU_HELD_WEDGED &&
	    nalert == 1 && alerts[0] == ALERT_GPU_WEDGED &&
	    (one.boot_fails & (1U << GPU_GATE_HELD)) &&
	    said("wedged"), "a child that does not end after its SIGKILL: "
	    "\"hand-off wedged\" at HAND_REAP_MS, held for the boot");
	check(mon_scrub_start(&s, &job, &one, 3) == -1,
	    "wedged: no further child for it");
	if (last_child > 0) {
		(void)kill(last_child, SIGKILL);
		(void)waitpid(last_child, &st, 0);
	}
	reap(&s);
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

/* A box of n held GPUs on the Ada's row, the gate passed. */
static void
box_of(struct gpu_box *box, struct gpu_fn *fn, size_t n)
{
	size_t	i, r;

	memset(box, 0, sizeof(*box));
	memset(fn, 0, n * sizeof(*fn));
	box->fn = fn;
	box->n = n;
	box->disp = -1;
	box->box = GPU_BOX_READ;
	box->ng = n;
	for (i = 0; i < n; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr),
		    "0000:0%zu:00.0", i + 1);
		fn[i].vendor = PCI_VENDOR_NVIDIA;
		fn[i].device = 0x28b8;
		fn[i].cls = 0x030000;
		fn[i].cls_ok = 1;
		fn[i].group = (int)(20 + i);
		fn[i].parent = GPU_PARENT_ROOT;
		fn[i].held = 1;
		box->g[i].fi = i;
		box->g[i].where = GPU_SECOND;
	}
	for (r = 0; r < gpu_nrows; r++)
		if ((gpu_rows[r].paths & GPU_VFIO) &&
		    gpu_rows[r].state == GPU_ALLOWED)
			break;
	for (i = 0; i < n; i++) {
		box->g[i].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
		box->g[i].first = 0;
	}
}

/* The fake card as the monitor's box holds it, its GPU ready. */
static struct gpu_box	hbox;
static struct gpu_fn	hfn[3];

/*
 * The GPU, its audio and their bridge, the GPU's VFIO row allowed and its
 * gate passed; both functions on vfio-pci, as "ready" leaves them; its
 * container and group two of the fake /dev's.  After world().
 */
static void
hand_box(void)
{
	char	p[PATH_MAX], t[PATH_MAX];
	size_t	r, i;

	memset(&hbox, 0, sizeof(hbox));
	memset(hfn, 0, sizeof(hfn));
	(void)strlcpy(hfn[0].addr, GPU0, sizeof(hfn[0].addr));
	hfn[0].vendor = PCI_VENDOR_NVIDIA;
	hfn[0].device = 0x28b8;
	hfn[0].cls = 0x030000;
	(void)strlcpy(hfn[1].addr, AUD0, sizeof(hfn[1].addr));
	hfn[1].vendor = PCI_VENDOR_NVIDIA;
	hfn[1].device = 0x22be;
	hfn[1].cls = 0x040300;
	for (i = 0; i < 2; i++) {
		hfn[i].cls_ok = 1;
		hfn[i].group = GROUP;
		hfn[i].parent = 2;
		hfn[i].held = 1;
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/driver",
		    sysr, hfn[i].addr);
		(void)unlink(p);
		(void)symlink("../../../../bus/pci/drivers/vfio-pci", p);
		(void)snprintf(t, sizeof(t), "bus/pci/devices/%s/"
		    "driver_override", hfn[i].addr);
		(void)mkfile(sysr, t, "vfio-pci\n");
	}
	(void)strlcpy(hfn[2].addr, BRIDGE, sizeof(hfn[2].addr));
	hfn[2].vendor = 0x8086;
	hfn[2].cls = 0x060400;
	hfn[2].cls_ok = 1;
	hfn[2].group = 1;
	hfn[2].parent = GPU_PARENT_ROOT;
	hbox.fn = hfn;
	hbox.n = 3;
	hbox.disp = -1;
	hbox.box = GPU_BOX_READ;
	hbox.ng = 1;
	hbox.g[0].fi = 0;
	hbox.g[0].where = GPU_SECOND;
	for (r = 0; r < gpu_nrows; r++)
		if ((gpu_rows[r].paths & GPU_VFIO) &&
		    gpu_rows[r].state == GPU_ALLOWED)
			break;
	hbox.g[0].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	hbox.g[0].facts.nbr = 1;
	(void)strlcpy(hbox.g[0].facts.br[0].addr, BRIDGE,
	    sizeof(hbox.g[0].facts.br[0].addr));
	hbox.g[0].alone = 1;
	hbox.g[0].hand = GPU_HAND_READY;
	(void)snprintf(p, sizeof(p), "%s/vfio/vfio", devr);
	hbox.g[0].ready[0] = open(p, O_RDWR | O_CLOEXEC);
	(void)snprintf(p, sizeof(p), "%s/vfio/%d", devr, GROUP);
	hbox.g[0].ready[1] = open(p, O_RDWR | O_CLOEXEC);
	(void)strlcpy(hbox.g[0].rom.id.addr, GPU0,
	    sizeof(hbox.g[0].rom.id.addr));
	hbox.g[0].rom.id.vendor = PCI_VENDOR_NVIDIA;
	hbox.g[0].rom.id.device = 0x28b8;
}

/* How often needle is in w. */
static int
count_in(const char *w, const char *needle)
{
	int	n = 0;

	while ((w = strstr(w, needle)) != NULL) {
		n++;
		w += strlen(needle);
	}
	return (n);
}

/* One tick of the cycle on the box, then its steps to idle. */
static int
tick_run(struct mon_scrub *s)
{
	struct pollfd	pfd;
	int		i, rc;

	(void)mon_scrub_tick(s, &hbox, 0, 0);
	for (i = 0; i < 2000 && s->phase != MON_SCRUB_IDLE; i++) {
		pfd.fd = mon_scrub_ch(s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 20);
		reap(s);
		(void)mon_scrub_step(s, pfd.fd >= 0 && pfd.revents != 0, 0);
		if (rc == 0 && s->child == -1)
			clk += 500;
	}
	reap(s);
	return (s->phase == MON_SCRUB_IDLE);
}

/* A fresh world, the box's GPU ready, given to "work", then ended. */
static int
hand_ended(struct mon_scrub *s, int status)
{
	uint32_t	alert;
	char		fns[64];
	int		c = -1, g = -1, why, chk;

	world();
	hand_box();
	mon_scrub_init(s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	if (mon_scrub_give(s, &hbox, 0, "work", 1234, &c, &g, fns,
	    sizeof(fns)) != 0)
		return (0);
	(void)close(c);
	(void)close(g);
	why = mon_scrub_end_why(status, &chk, &alert);
	mon_scrub_end(&hbox, 0, why, chk, alert);
	return (tick_run(s));
}

static void
test_hand(void)
{
	static const struct {
		int		 status;
		int		 why, check;
		uint32_t	 alert;
	} ends[] = {
		{ VMM_EXIT_CLEAN << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_FAILURE << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_HOSTILE << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_CRASH << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_REBOOT << 8, GPU_HELD_NONE, 0, 0 },
		{ SIGKILL, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_GPU << 8, GPU_HELD_SETUP, 0,
		    ALERT_GPU_SETUP_FAILED },
		{ VMM_EXIT_GPU_IR << 8, GPU_HELD_REFUSED, 3,
		    ALERT_GPU_CHECK(3) },
		{ VMM_EXIT_GPU_RESET << 8, GPU_HELD_REFUSED, 5,
		    ALERT_GPU_CHECK(5) },
		{ VMM_EXIT_GPU_ATS << 8, GPU_HELD_REFUSED, 8,
		    ALERT_GPU_CHECK(8) },
		{ VMM_EXIT_GPU_ERROR << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_GPU_TAKEN << 8, GPU_HELD_TAKEN, 0,
		    ALERT_GPU_HAND_TAKEN },
	};
	struct mon_scrub	 s;
	struct vm		 v;
	struct stat		 a, b;
	uint32_t		 alert;
	char			 fns[64], w[4096], p[PATH_MAX];
	size_t			 i;
	int			 c, g, why, chk, ok, mine;

	printf("the guest's hand-off:\n");
	faults_off();
	world();
	hand_box();
	check(gpu_name(&hbox, GPU_ROLE_GUEST) == 0 &&
	    gpu_name(&hbox, GPU_ROLE_NET) == -1 &&
	    gpu_name(&hbox, GPU_ROLE_SCRUB) == -1 &&
	    gpu_name(&hbox, GPU_ROLE_GFX) == -1,
	    "a guest VM is named the ready GPU; the net, scrub and gfx VMs "
	    "never");
	hbox.g[0].hand = GPU_HAND_SCRUBBING;
	check(gpu_name(&hbox, GPU_ROLE_GUEST) == -1, "a GPU not ready is "
	    "named for no VM");
	hbox.g[0].hand = GPU_HAND_READY;
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	c = g = -1;
	(void)snprintf(p, sizeof(p), "%s/vfio/%d", devr, GROUP);
	ok = mon_scrub_give(&s, &hbox, 0, "work", 1234, &c, &g, fns,
	    sizeof(fns)) == 0;
	check(ok && strcmp(fns, GPU0 "," AUD0) == 0 && fstat(g, &a) == 0 &&
	    stat(p, &b) == 0 && a.st_ino == b.st_ino &&
	    hbox.g[0].ready[0] == -1 && hbox.g[0].ready[1] == -1 &&
	    hbox.g[0].hand == GPU_HAND_IN_USE,
	    "given: the container and group move out, its functions, \"in "
	    "use\"; the monitor keeps no copy");
	check(nnote == 1 && strcmp(notes[0].session, "work") == 0 &&
	    notes[0].when == 1234 && !notes[0].changed &&
	    strcmp(notes[0].id.addr, GPU0) == 0,
	    "its note: the guest's name and the time of the give");
	gpu_hand_line(&hbox.g[0], w, sizeof(w));
	check(strcmp(w, "in use by work") == 0, "F9: \"in use by work\"");
	check(mon_scrub_give(&s, &hbox, 0, "other", 1, &c, &g, fns,
	    sizeof(fns)) == -1 && gpu_name(&hbox, GPU_ROLE_GUEST) == -1,
	    "in use: named for no other VM, never given twice");
	(void)close(c);
	(void)close(g);

	ok = 1;
	for (i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
		why = mon_scrub_end_why(ends[i].status, &chk, &alert);
		if (why != ends[i].why || chk != ends[i].check ||
		    alert != ends[i].alert) {
			fprintf(stderr, "    status %#x: %d %d %#x\n",
			    (unsigned)ends[i].status, why, chk,
			    (unsigned)alert);
			ok = 0;
		}
	}
	check(ok, "the end's table: 0 to 4, 9 and a signal the full cycle; "
	    "5 setup failed; 6, 7, 8 checks 3, 5, 8 refused; 10 taken");

	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	(void)writes(w, sizeof(w), &mine);
	check(ok && hbox.g[0].hand == GPU_HAND_CHECK && nalert == 0 &&
	    said("held again after work") && !mine &&
	    strstr(w, GPU0 "/reset 1") != NULL &&
	    strstr(w, AUD0 "/reset 1") != NULL &&
	    strstr(w, BRIDGE "/reset_subordinate 1") != NULL &&
	    strstr(w, "vfio-pci/unbind " GPU0) != NULL &&
	    strstr(w, "vfio-pci/bind") == NULL &&
	    strcmp(drv_of(GPU0), "") == 0 && strcmp(drv_of(AUD0), "") == 0,
	    "a clean end: the hold (FLR, the bus reset, pci-stub), no take, "
	    "then \"to check\" for the full cycle");
	hbox.g[0].hand = GPU_HAND_ENDED;
	hbox.g[0].fails = 1U << GPU_GATE_HELD;
	check(mon_scrub_pick(&hbox) == 0, "an ended GPU's hold first, "
	    "whatever its gate says");

	ok = hand_ended(&s, VMM_EXIT_GPU_IR << 8);
	gpu_hand_line(&hbox.g[0], w, sizeof(w));
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_REFUSED &&
	    hbox.g[0].hand_check == 3 &&
	    (hbox.g[0].hand_at.refused & (1U << 3)) && nalert == 1 &&
	    alerts[0] == ALERT_GPU_CHECK(3) && strcmp(drv_of(GPU0), "") == 0 &&
	    strncmp(w, "held: 3: ", 9) == 0 &&
	    strstr(w, "refused at attach") != NULL,
	    "exit 6: held on pci-stub for the boot, check 3 refused at "
	    "attach, its alert after the hold");
	check(mon_scrub_pick(&hbox) == -1, "held for the boot: never taken "
	    "again");

	f_busy = 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	(void)writes(w, sizeof(w), &mine);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_FD_LIVES && nalert == 1 &&
	    alerts[0] == ALERT_GPU_FD_LIVES && w[0] == '\0' &&
	    strcmp(drv_of(GPU0), "vfio-pci") == 0 &&
	    (hbox.g[0].boot_fails & (1U << GPU_GATE_HELD)) &&
	    mon_scrub_pick(&hbox) == -1,
	    "a descriptor lives (EBUSY): no reset, no unbind, left on "
	    "vfio-pci, held for the boot, its alert");
	f_busy = 0;

	f_reset = 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_RESET && nalert == 1 &&
	    alerts[0] == ALERT_GPU_RESET_FAILED &&
	    strcmp(drv_of(GPU0), "") == 0,
	    "a reset that fails: held on pci-stub for the boot, \"reset "
	    "failed\", its alert");
	f_reset = 0;

	f_eagain = HAND_EAGAIN_TRIES - 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	(void)writes(w, sizeof(w), &mine);
	check(ok && hbox.g[0].hand == GPU_HAND_CHECK &&
	    count_in(w, "reset_subordinate") == HAND_EAGAIN_TRIES, "the bus reset's EAGAIN tried again: "
	    "taken on its last try");
	f_eagain = HAND_EAGAIN_TRIES;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_RESET,
	    "EAGAIN past its tries: \"reset failed\"");
	f_eagain = 0;

	/* F9's approval: a GPU held for its ROM, its reading recorded. */
	world();
	hand_box();
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	hbox.g[0].hand = GPU_HAND_HELD;
	hbox.g[0].hand_why = GPU_HELD_NO_RECORD;
	hbox.g[0].rom.src = GPU_ROM_SRC_CARD;
	hbox.g[0].rom.len = 65536;
	hbox.g[0].rom.watched = 32768;
	hbox.g[0].rom.sha[0] = 0xab;
	check(mon_scrub_approve(&s, &hbox, "0000:09:00.0", 7) ==
	    HELPER_APPROVE_NONE && nrecord == 0, "approve: no such GPU");
	ok = mon_scrub_approve(&s, &hbox, GPU0, 1793000000) ==
	    HELPER_APPROVE_OK;
	check(ok && nrecord == 1 && strcmp(recorded.id.addr, GPU0) == 0 &&
	    recorded.src == GPU_ROM_SRC_CARD && recorded.len == 65536 &&
	    recorded.watched == 32768 && recorded.sha[0] == 0xab &&
	    recorded.when == 1793000000 && hbox.g[0].hand == GPU_HAND_CHECK &&
	    hbox.g[0].hand_why == GPU_HELD_NONE && mon_scrub_pick(&hbox) == 0,
	    "approve: its last reading recorded, as of now; to check, "
	    "for the full cycle");
	check(mon_scrub_approve(&s, &hbox, GPU0, 8) ==
	    HELPER_APPROVE_NOT_ROM && nrecord == 1,
	    "approve: a GPU not held for its ROM: refused");
	hbox.g[0].hand = GPU_HAND_HELD;
	hbox.g[0].hand_why = GPU_HELD_ROM_CHANGED_VM;
	check(mon_scrub_approve(&s, &hbox, GPU0, 8) ==
	    HELPER_APPROVE_AFTER_VM && nrecord == 1,
	    "approve: changed after a guest: refused in this boot");
	hbox.g[0].hand_why = GPU_HELD_RESET;
	check(mon_scrub_approve(&s, &hbox, GPU0, 8) ==
	    HELPER_APPROVE_NOT_ROM, "approve: held for its reset: refused");
	hbox.g[0].hand_why = GPU_HELD_ROM_CHANGED;
	f_record = 1;
	check(mon_scrub_approve(&s, &hbox, GPU0, 8) == HELPER_APPROVE_WRITE &&
	    hbox.g[0].hand == GPU_HAND_HELD, "approve: the record not "
	    "written: still held");
	f_record = 0;
	{
		struct mon_scrub_ops	no = fk_ops;

		no.record = NULL;
		mon_scrub_init(&s, &no, sysr, devr, "/usr/bin/swm-vmm");
		check(mon_scrub_approve(&s, &hbox, GPU0, 8) ==
		    HELPER_APPROVE_NO_WORLD, "approve: no world: refused");
	}
	if (hbox.g[0].ready[0] >= 0)
		(void)close(hbox.g[0].ready[0]);
	if (hbox.g[0].ready[1] >= 0)
		(void)close(hbox.g[0].ready[1]);

	/* The DMAR table's flags byte, for the boot's line. */
	world();
	check(gpu_dmar_flags(sysr) == -1, "no DMAR table: -1");
	memset(w, 0, 38);
	memcpy(w, "DMAR", 4);
	w[37] = (char)(GPU_DMAR_OPT_IN | 0x01);
	(void)snprintf(p, sizeof(p), "%s/firmware/acpi/tables/DMAR", sysr);
	(void)mkfile(sysr, "firmware/acpi/tables/DMAR", "");
	ok = (c = open(p, O_WRONLY | O_TRUNC)) >= 0 &&
	    write(c, w, 38) == 38;
	(void)close(c);
	check(ok && gpu_dmar_flags(sysr) == (GPU_DMAR_OPT_IN | 0x01),
	    "the DMAR table's flags byte, the opt-in among them");
	ok = (c = open(p, O_WRONLY | O_TRUNC)) >= 0 && write(c, w, 37) == 37;
	(void)close(c);
	check(ok && gpu_dmar_flags(sysr) == -1, "a short table: -1");
	w[0] = 'X';
	ok = (c = open(p, O_WRONLY | O_TRUNC)) >= 0 && write(c, w, 38) == 38;
	(void)close(c);
	check(ok && gpu_dmar_flags(sysr) == -1, "another table's signature: "
	    "-1");

	/* The note at the first probe: removed when the ROM matches. */
	faults_off();
	f_note = 1;
	memset(&v, 0, sizeof(v));
	v.size = S;
	check(run(&s, &v) && one.scrub == GPU_SCRUB_CLEAN && ndrop == 1 &&
	    nnote == 0, "the first probe after a guest matches: its note "
	    "removed");
	faults_off();
	f_note = 1;
	f_rec_off = 1;
	memset(&v, 0, sizeof(v));
	v.size = S;
	ok = run(&s, &v);
	gpu_hand_line(&one, w, sizeof(w));
	check(ok && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_ROM_CHANGED_VM && ndrop == 0 &&
	    nnote == 1 && notes[0].changed &&
	    strcmp(notes[0].session, "work") == 0 &&
	    strcmp(w, "held: ROM changed after work: power off, then "
	    "approve") == 0,
	    "a ROM changed after a guest: its note written again with the "
	    "change, F9 names the guest");
	faults_off();
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

static void
test_pick(void)
{
	struct gpu_box		box;
	struct gpu_fn		fn[3];
	struct mon_scrub_job	j;
	struct mon_scrub	s;
	struct gpu_one		o;

	printf("which GPU, and who may have it:\n");
	faults_off();
	box_of(&box, fn, 3);
	check(box.g[0].row[gpu_path_slot(GPU_VFIO)] != NULL &&
	    mon_scrub_pick(&box) == 0, "a held GPU, its gate passed, its "
	    "VFIO row allowed: scrubbed");
	box.g[0].hand = GPU_HAND_SCRUBBING;
	check(mon_scrub_pick(&box) == 1, "the next waits its turn");
	box.g[0].hand = GPU_HAND_READY;
	box.g[1].fails = 1U << GPU_GATE_IRQ;
	box.g[1].first = GPU_GATE_IRQ;
	check(mon_scrub_pick(&box) == 2, "a GPU that failed the gate: never "
	    "scrubbed");
	box.g[2].first = GPU_GATE_NOT_RUN;
	check(mon_scrub_pick(&box) == -1, "the gate not run: never scrubbed");
	box.g[2].first = 0;
	box.g[2].row[gpu_path_slot(GPU_VFIO)] = NULL;
	check(mon_scrub_pick(&box) == -1, "no allowed VFIO row: never "
	    "scrubbed");
	box.g[2].hand = GPU_HAND_HELD;
	box.box = GPU_BOX_NO_STUB;
	check(mon_scrub_pick(&box) == -1, "a box not read: none");

	box_of(&box, fn, 1);
	check(mon_scrub_job_of(&box, 0, &j) == 0 && j.nfn == 1 &&
	    strcmp(j.fn[0], "0000:01:00.0") == 0 && j.group == 20 &&
	    j.flr && j.win == 1 && j.bridge[0] == '\0' &&
	    j.row.size == 0 && j.row.left == 0 && j.row.regs == 0,
	    "its job: the card, its group, FLR, BAR1, the Ada row's fields");
	box.g[0].unproven = 1U << GPU_GATE_RESET;
	check(mon_scrub_job_of(&box, 0, &j) == 0 && !j.flr,
	    "check 5 unproven: the bridge's reset");
	fn[0].group = -1;
	check(mon_scrub_job_of(&box, 0, &j) == -1, "no group: no job");

	check(mon_scrub_hand_ok(GPU_HAND_CHECK, 0) &&
	    mon_scrub_hand_ok(GPU_HAND_CLEAN, 0) &&
	    !mon_scrub_hand_ok(GPU_HAND_CHECK, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_CLEAN, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_SCRUBBING, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_PROBING, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_SCRUBBING, 0) &&
	    mon_scrub_hand_ok(GPU_HAND_READY, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_READY, 0) &&
	    !mon_scrub_hand_ok(GPU_HAND_HELD, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_HELD, 0),
	    "a guest VM only on \"ready\", refused on \"to check\", "
	    "\"probing\" and \"scrubbing\"; the take only to check or clean");
	memset(&o, 0, sizeof(o));
	o.hand = GPU_HAND_SCRUBBING;
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr, "/usr/bin/swm-vmm");
	check(mon_scrub_start(&s, &job, &o, 0) == -1 && forks == 0,
	    "a GPU scrubbing: no second hand-off");
	o.hand = GPU_HAND_CHECK;
	s.phase = MON_SCRUB_RUN;
	check(mon_scrub_start(&s, &job, &o, 0) == -1 && forks == 0,
	    "one GPU at a time");
	s.phase = MON_SCRUB_IDLE;
	box_of(&box, fn, 1);
	box.g[0].hand = GPU_HAND_HELD;
	box.g[0].hand_why = GPU_HELD_NOT_CLEAN;
	check(mon_scrub_pick(&box) == -1, "not clean: held for the boot, "
	    "never scrubbed again");
	box.g[0].hand = GPU_HAND_CLEAN;
	check(mon_scrub_pick(&box) == 0, "clean: taken again for its "
	    "second probe");
	box.g[0].boot_fails = 1U << GPU_GATE_HELD;
	check(mon_scrub_pick(&box) == -1, "failed for the boot: never "
	    "taken");
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

static void
test_f9(void)
{
	struct helper_gpu_status	st;
	struct helper_gpu		*h;
	char				 b[128];
	size_t				 r;
	int				 ok;

	printf("helper_gpu and F9's words:\n");
	check(sizeof(struct helper_gpu) == 108 &&
	    offsetof(struct helper_gpu, scrub) == 52 &&
	    offsetof(struct helper_gpu, scrub_ms) == 56 &&
	    offsetof(struct helper_gpu, hand) == 60 &&
	    offsetof(struct helper_gpu, user) == 76,
	    "helper_gpu: the scrub's three bytes, the class and its time; "
	    "the hand-off's 48");
	for (r = 0; r < gpu_nrows; r++)
		if ((gpu_rows[r].paths & GPU_VFIO) &&
		    gpu_rows[r].state == GPU_ALLOWED)
			break;
	memset(&st, 0, sizeof(st));
	st.n = 1;
	st.box = GPU_BOX_READ;
	h = &st.g[0];
	(void)strlcpy(h->addr, "0000:01:00.0", sizeof(h->addr));
	h->where = GPU_SECOND;
	h->held = 1;
	h->paths = GPU_VFIO;
	h->row[0] = h->row[1] = GPU_ROW_NONE;
	h->row[2] = (uint16_t)r;
	h->cls = GPU_CLASS_DISPLAY;
	gpu_scrub_line(h, b, sizeof(b));
	check(strcmp(b, "not scrubbed") == 0 && gpu_status_check(&st) == 0,
	    "a GPU the scrub takes: \"not scrubbed\"");
	h->scrub = GPU_SCRUB_RUNNING;
	gpu_scrub_line(h, b, sizeof(b));
	check(strcmp(b, "scrubbing") == 0, "\"scrubbing\"");
	h->scrub = GPU_SCRUB_CLEAN;
	h->scrub_ms = 31400;
	gpu_scrub_line(h, b, sizeof(b));
	check(strncmp(b, "scrubbed clean, ", 16) == 0 &&
	    strstr(b, " MiB in 31.4 s") != NULL && gpu_status_check(&st) == 0,
	    "\"scrubbed clean, <MiB> MiB in <s> s\"");
	h->scrub = GPU_SCRUB_DIRTY;
	h->scrub_why = SCRUB_W_GUEST;
	h->scrub_guest = SCRUB_R_WPR2;
	gpu_scrub_line(h, b, sizeof(b));
	check(strcmp(b, "held: scrub not clean (WPR2 locked)") == 0 &&
	    gpu_status_check(&st) == 0, "\"held: scrub not clean (<reason>)\"");
	h->scrub_why = SCRUB_W_TIMEOUT;
	check(gpu_status_check(&st) != 0, "the guest's reason without "
	    "\"guest\": refused");
	h->scrub_guest = 0;
	h->scrub = GPU_SCRUB_LEFT;
	check(gpu_status_check(&st) != 0, "left without its reason: refused");
	h->scrub_why = SCRUB_W_LEFT;
	h->fails = 1U << GPU_GATE_HELD;
	h->first = GPU_GATE_HELD;
	gpu_scrub_line(h, b, sizeof(b));
	check(strcmp(b, "held: left on vfio-pci") == 0 &&
	    gpu_status_check(&st) == 0, "\"held: left on vfio-pci\"");
	h->scrub = GPU_SCRUB_NOT;
	h->scrub_why = 0;
	gpu_scrub_line(h, b, sizeof(b));
	check(b[0] == '\0', "a GPU that failed the gate, not scrubbed: no "
	    "words");
	gpu_hand_status_line(h, b, sizeof(b));
	check(b[0] == '\0', "a GPU that failed the gate, never in the "
	    "cycle: no hand-off words");

	/* The hand-off's words in F9, and what GPU_STATUS may carry. */
	h->fails = 0;
	h->first = 0;
	h->scrub = GPU_SCRUB_CLEAN;
	h->scrub_why = SCRUB_W_CLEAN;
	h->hand = GPU_HAND_READY;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "ready") == 0 && gpu_status_check(&st) == 0,
	    "\"ready\"");
	h->hand = GPU_HAND_IN_USE;
	(void)strlcpy(h->user, "work", sizeof(h->user));
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "in use by work") == 0 && gpu_status_check(&st) == 0,
	    "\"in use by work\"");
	h->hand = GPU_HAND_PROBING;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "checking") == 0, "the take, the probe, the hold: "
	    "\"checking\"");
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	h->rom_src = GPU_ROM_SRC_CARD;
	h->rom_kib = 62;
	h->bar_kib = 1024;
	h->user[0] = '\0';
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: no recorded ROM (Enter to approve); ROM "
	    "watched: 62 of 1024 KiB") == 0 && gpu_status_check(&st) == 0,
	    "no record: what an approval records, the card's ROM watched");
	(void)strlcpy(h->user, "work", sizeof(h->user));
	h->hand_why = GPU_HELD_ROM_CHANGED;
	h->rom_src = GPU_ROM_SRC_BOOT;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: ROM changed (Enter to approve); boot copy: "
	    "checked once a boot; last given to work") == 0,
	    "a changed ROM, the boot copy: its words, the last guest named");
	h->hand_why = GPU_HELD_ROM_CHANGED_VM;
	h->rom_src = GPU_ROM_SRC_NONE;
	h->rom_kib = 0;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: ROM changed after work: power off, then "
	    "approve; no ROM image: firmware not watched") == 0,
	    "changed after a guest: power off first; no ROM image");
	h->hand_why = GPU_HELD_REFUSED;
	h->hand_check = GPU_GATE_ATS;
	h->refused = 1U << GPU_GATE_ATS;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strncmp(b, "held: 8: ", 9) == 0 &&
	    strstr(b, ", refused at attach") != NULL &&
	    gpu_status_check(&st) == 0, "\"held: <check> refused at "
	    "attach\"");
	h->hand_why = GPU_HELD_FD_LIVES;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: a descriptor outlives its VM") == 0,
	    "\"held: a descriptor outlives its VM\"");
	h->hand_why = GPU_HELD_TAKEN;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: taken by another") == 0,
	    "\"held: taken by another\"");
#define REFUSED(what, set, unset) do {					\
		set;							\
		check(gpu_status_check(&st) != 0, what);		\
		unset;							\
	} while (0)
	REFUSED("a hand-off state out of range: refused",
	    h->hand = GPU_HAND_ENDED + 1, h->hand = GPU_HAND_HELD);
	REFUSED("a reason out of range: refused",
	    h->hand_why = GPU_HELD_MAX + 1, h->hand_why = GPU_HELD_TAKEN);
	REFUSED("a check out of range: refused",
	    h->hand_check = GPU_GATE_ATS + 1, h->hand_check = GPU_GATE_ATS);
	REFUSED("a source out of range: refused",
	    h->rom_src = GPU_ROM_SRC_BOOT + 1, h->rom_src = 0);
	REFUSED("a check both proven and refused: refused",
	    h->proven = 1U << GPU_GATE_ATS, h->proven = 0);
	REFUSED("watched past the ROM region: refused",
	    h->rom_kib = 2048, h->rom_kib = 0);
	REFUSED("a name with no NUL: refused",
	    memset(h->user, 'a', sizeof(h->user)), h->user[0] = '\0');
#undef REFUSED
	check(gpu_status_check(&st) == 0, "and back: taken");
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	ok = gpu_approvable(h);
	h->hand_why = GPU_HELD_RECORD_BAD;
	ok = ok && gpu_approvable(h);
	h->hand_why = GPU_HELD_ROM_CHANGED_VM;
	ok = ok && !gpu_approvable(h);
	h->hand_why = GPU_HELD_RESET;
	ok = ok && !gpu_approvable(h);
	h->hand = GPU_HAND_READY;
	h->hand_why = GPU_HELD_NONE;
	check(ok && !gpu_approvable(h) &&
	    strncmp(gpu_approve_words(HELPER_APPROVE_OK), "approved", 8) == 0 &&
	    strstr(gpu_approve_words(HELPER_APPROVE_AFTER_VM), "power off") !=
	    NULL && strcmp(gpu_approve_words(99), "not approved: no answer") ==
	    0, "F9 asks only for a GPU held for its ROM (none after a guest); "
	    "each answer in words");
	memset(h->user, 0, sizeof(h->user));
	h->hand = 0;
	h->hand_why = h->hand_check = 0;
	h->refused = 0;
	h->bar_kib = 0;
	h->scrub = 5;
	check(gpu_status_check(&st) != 0, "a state out of range: refused");
	h->scrub = 0;
	h->cls = 0x04;
	check(gpu_status_check(&st) != 0, "a class not a GPU's: refused");
	check(alert_obj_is_gpu(ALERT_GPU_SCRUB(SCRUB_W_TIMEOUT)) &&
	    alert_obj_is_gpu(ALERT_GPU_CHECK(1)) &&
	    !alert_obj_is_gpu(ALERT_GPU_LOST), "alert_obj_is_gpu: the gate's "
	    "class and the scrub's");
	check(SCRUB_VMM_S * 1000 == SCRUB_MAX_MS, "the VMM's -t is "
	    "SCRUB_MAX_MS");
}

int
main(void)
{
	printf("the monitor's GPU scrub:\n");
	test_reader();
	test_report();
	test_challenge();
	test_exits();
	test_verdict();
	test_words();
	test_routine();
	test_probe();
	test_pick();
	test_hand();
	test_f9();
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
