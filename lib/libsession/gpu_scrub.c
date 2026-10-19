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

#include "lib/libsession/gpu_scrub.h"

#include <sys/wait.h>

#include <string.h>

#include "vmm/vmm_exit.h"

#define GIB		(1ULL << 30)
#define PAGE_4K		0x1000ULL

static const char *const	why_words[] = {
	[SCRUB_W_CLEAN] = "clean",
	[SCRUB_W_SIGNATURE] = "signature",
	[SCRUB_W_HANDOFF] = "hand-off",
	[SCRUB_W_SETUP] = "setup",
	[SCRUB_W_DEVICE] = "device error",
	[SCRUB_W_TIMEOUT] = "timeout",
	[SCRUB_W_CRASH] = "crash",
	[SCRUB_W_MALFORMED] = "malformed",
	[SCRUB_W_GUEST] = "the guest's",
	[SCRUB_W_SIZE] = "size",
	[SCRUB_W_MISMATCH] = "mismatch",
	[SCRUB_W_CHALLENGE] = "challenge",
	[SCRUB_W_SCRATCH] = "scratch",
	[SCRUB_W_REMAINDER] = "remainder",
	[SCRUB_W_RESET] = "reset",
	[SCRUB_W_LEFT] = "left on vfio-pci",
};

static const char *const	guest_words[] = {
	[SCRUB_R_OK] = "none",
	[SCRUB_R_SEED] = "seed",
	[SCRUB_R_NO_BACKEND] = "no backend",
	[SCRUB_R_MAP] = "map",
	[SCRUB_R_RESET] = "reset incomplete",
	[SCRUB_R_DEVINIT] = "devinit",
	[SCRUB_R_SIZE] = "size",
	[SCRUB_R_WPR2] = "WPR2 locked",
	[SCRUB_R_VPR] = "VPR locked",
	[SCRUB_R_LOCK] = "lock unreadable",
	[SCRUB_R_BAR1] = "bar1",
	[SCRUB_R_FLUSH] = "flush",
	[SCRUB_R_LOCK_TOP] = "MMU_LOCK ends below the size",
};

const char *
scrub_why_words(int why, uint32_t guest)
{
	if (why == SCRUB_W_GUEST)
		return (guest < sizeof(guest_words) / sizeof(guest_words[0]) &&
		    guest_words[guest] != NULL ? guest_words[guest] :
		    "the guest's own");
	if (why < 0 || (size_t)why >= sizeof(why_words) / sizeof(why_words[0]))
		return ("?");
	return (why_words[why]);
}

void
scrub_rx_init(struct scrub_rx *rx, const uint8_t seed[SCRUB_SEED_LEN])
{
	memset(rx, 0, sizeof(*rx));
	memcpy(rx->seed, seed, SCRUB_SEED_LEN);
	rx->want = SCRUB_SIZE;
}

int
scrub_rx_put(struct scrub_rx *rx, const void *p, size_t n)
{
	if (rx->bad || n > SCRUB_REC || rx->n + n > sizeof(rx->buf)) {
		rx->bad = 1;
		return (SCRUB_RX_BAD);
	}
	memcpy(rx->buf + rx->n, p, n);
	rx->n += n;
	return (SCRUB_RX_MORE);
}

void
scrub_rx_asked(struct scrub_rx *rx)
{
	rx->asked = 1;
}

/* Bytes from..SCRUB_REC of rec all zero. */
static int
zero_from(const uint8_t *rec, size_t from)
{
	size_t	i;

	for (i = from; i < SCRUB_REC; i++)
		if (rec[i] != 0)
			return (0);
	return (1);
}

int
scrub_rx_next(struct scrub_rx *rx)
{
	const uint8_t	*rec = rx->buf;
	int		 got;

	if (rx->bad)
		return (SCRUB_RX_BAD);
	/* Nothing may come past the ANSWER, nor an ANSWER unasked. */
	if (rx->n > 0 && (rx->want == 0 ||
	    (rx->want == SCRUB_ANSWER && !rx->asked)))
		goto bad;
	if (rx->n < SCRUB_REC)
		return (SCRUB_RX_MORE);
	if (!scrub_hdr_ok(rec, (uint16_t)rx->want) ||
	    memcmp(rec + sizeof(struct scrub_hdr), rx->seed,
	    SCRUB_SEED_LEN) != 0)
		goto bad;
	switch (rx->want) {
	case SCRUB_SIZE:
		if (!zero_from(rec, offsetof(struct scrub_size, zero)))
			goto bad;
		memcpy(&rx->size, rec + offsetof(struct scrub_size, size),
		    sizeof(rx->size));
		rx->want = SCRUB_REPORT;
		got = SCRUB_RX_SIZE;
		break;
	case SCRUB_REPORT:
		if (!zero_from(rec, offsetof(struct scrub_report, zero)))
			goto bad;
		memcpy(&rx->report, rec, SCRUB_REC);
		rx->want = SCRUB_ANSWER;
		got = SCRUB_RX_REPORT;
		break;
	default:
		if (!zero_from(rec, offsetof(struct scrub_answer, zero)))
			goto bad;
		memcpy(&rx->answer, rec, SCRUB_REC);
		rx->want = 0;
		got = SCRUB_RX_ANSWER;
		break;
	}
	memmove(rx->buf, rx->buf + SCRUB_REC, rx->n - SCRUB_REC);
	rx->n -= SCRUB_REC;
	return (got);
bad:
	rx->bad = 1;
	return (SCRUB_RX_BAD);
}

int
scrub_rx_eof(struct scrub_rx *rx)
{
	if (rx->bad || rx->n != 0) {
		rx->bad = 1;
		return (SCRUB_RX_BAD);
	}
	return (SCRUB_RX_MORE);
}

/*
 * The remainder's ranges: each used one (length not 0) of a known kind,
 * inside the size, at its kind's place -- MMU_LOCK's from its decoded low
 * bound to the size, its raw high bound's 4 KiB page reaching the size
 * (0x1fa82c and 0x1fa830, shifted right by 4, then left by 12) -- no two
 * overlapping; an unused one all zero.  The total into *left: 0, or -1.
 */
static int
ranges_ok(const struct scrub_report *r, uint64_t *left)
{
	const struct scrub_range	*a, *b;
	uint64_t			 lo, hi;
	int				 i, j;

	*left = 0;
	for (i = 0; i < SCRUB_RANGES; i++) {
		a = &r->left[i];
		if (a->len == 0) {
			if (a->off != 0 || a->kind != 0)
				return (-1);
			continue;
		}
		if (a->off > r->size || a->len > r->size - a->off)
			return (-1);
		if (a->kind != SCRUB_K_MMU_LOCK)
			return (-1);
		lo = (uint64_t)(r->locks[3] >> 4) << 12;
		hi = (uint64_t)(r->locks[4] >> 4) << 12;
		if (a->off != lo || a->off + a->len != r->size ||
		    hi + PAGE_4K < r->size)
			return (-1);
		for (j = 0; j < i; j++) {
			b = &r->left[j];
			if (b->len != 0 && a->off < b->off + b->len &&
			    b->off < a->off + a->len)
				return (-1);
		}
		*left += a->len;
	}
	return (0);
}

int
scrub_report_check(const struct scrub_report *r, const uint8_t *seed,
    uint64_t size, const struct scrub_row *row, uint64_t bar1)
{
	uint64_t	left, mask;
	int		ranges;

	if (memcmp(r->seed, seed, SCRUB_SEED_LEN) != 0)
		return (SCRUB_W_MALFORMED);
	if (r->reason != SCRUB_R_OK)
		return (SCRUB_W_GUEST);
	/* The size: SIZE's, the row's, within the guest's bound and BAR1's. */
	if (r->size == 0 || r->size != size || r->size != row->size ||
	    r->size > SCRUB_SIZE_MAX || r->parts == 0 || bar1 == 0 ||
	    r->size / r->parts > bar1 ||
	    (r->size / r->parts == bar1 && r->size % r->parts != 0))
		return (SCRUB_W_SIZE);
	ranges = ranges_ok(r, &left);
	/* The sums: every word matched, written and verified the rest. */
	if (r->mismatched != 0 || r->first != ~0ULL ||
	    r->written != r->verified ||
	    (ranges == 0 && r->written != r->size - left))
		return (SCRUB_W_MISMATCH);
	mask = row->regs >= 64 ? ~0ULL : (1ULL << row->regs) - 1;
	if (r->regs_written != mask || r->regs_verified != mask)
		return (SCRUB_W_SCRATCH);
	if (ranges != 0 || left > row->left)
		return (SCRUB_W_REMAINDER);
	return (SCRUB_W_CLEAN);
}

int
scrub_challenge_make(const struct scrub_report *r,
    const uint8_t rnd[SCRUB_WORDS * 8], uint64_t addr[SCRUB_WORDS])
{
	uint64_t	from[SCRUB_RANGES + 1], to[SCRUB_RANGES + 1];
	uint64_t	words, k, x, lo, cut, nw;
	int		i, j, n;

	/*
	 * The words outside the remainder: [0, size) less each used range,
	 * in order of offset (the REPORT's checks hold them apart), each
	 * piece's words whole.
	 */
	n = 0;
	lo = 0;
	for (;;) {
		cut = r->size;
		for (j = 0; j < SCRUB_RANGES; j++)
			if (r->left[j].len != 0 && r->left[j].off >= lo &&
			    r->left[j].off < cut)
				cut = r->left[j].off;
		from[n] = (lo + 7) & ~7ULL;
		to[n] = cut & ~7ULL;
		if (to[n] > from[n])
			n++;
		if (cut >= r->size || n > SCRUB_RANGES)
			break;
		for (j = 0; j < SCRUB_RANGES; j++)
			if (r->left[j].len != 0 && r->left[j].off == cut)
				lo = cut + r->left[j].len;
		if (lo <= cut)
			break;
	}
	for (words = 0, i = 0; i < n; i++)
		words += (to[i] - from[i]) / 8;
	if (words == 0)
		return (-1);
	for (i = 0; i < SCRUB_WORDS; i++) {
		memcpy(&x, rnd + 8 * i, sizeof(x));
		k = x % words;
		for (j = 0; j < n; j++) {
			nw = (to[j] - from[j]) / 8;
			if (k < nw)
				break;
			k -= nw;
		}
		addr[i] = from[j] + k * 8;
	}
	return (0);
}

int
scrub_answer_ok(const struct scrub_answer *a, const uint8_t *seed,
    const uint64_t addr[SCRUB_WORDS])
{
	struct scrub_key	k;
	int			i;

	if (memcmp(a->seed, seed, SCRUB_SEED_LEN) != 0)
		return (0);
	scrub_keys(seed, &k);
	for (i = 0; i < SCRUB_WORDS; i++)
		if (a->word[i] != scrub_word(&k, addr[i]))
			return (0);
	return (1);
}

uint64_t
scrub_report_ms(uint64_t size)
{
	return ((size + GIB - 1) / GIB * SCRUB_MS_PER_GIB + SCRUB_TAIL_MS);
}

int
scrub_exit_why(int status, int sized, uint16_t *refused)
{
	int	code;

	*refused = 0;
	if (!WIFEXITED(status))
		return (SCRUB_W_CRASH);
	code = WEXITSTATUS(status);
	switch (code) {
	case VMM_EXIT_CLEAN:
		return (SCRUB_W_CLEAN);
	case VMM_EXIT_GPU_ERROR:
		return (SCRUB_W_DEVICE);
	case VMM_EXIT_HOSTILE:
	case VMM_EXIT_CRASH:
	case VMM_EXIT_REBOOT:		/* a panic, under panic=-1 */
		return (SCRUB_W_CRASH);
	case VMM_EXIT_GPU_IR:
		*refused = 1U << 3;
		break;
	case VMM_EXIT_GPU_RESET:
		*refused = 1U << 5;
		break;
	case VMM_EXIT_GPU_ATS:
		*refused = 1U << 8;
		break;
	case VMM_EXIT_FAILURE:
	case VMM_EXIT_GPU:
	case VMM_EXIT_GPU_TAKEN:
		break;
	default:
		return (SCRUB_W_CRASH);
	}
	return (sized ? SCRUB_W_CRASH : SCRUB_W_SETUP);
}

int
scrub_verdict(const struct scrub_seen *s)
{
	uint16_t	refused;
	int		e = SCRUB_W_CLEAN;

	if (!s->signature)
		return (SCRUB_W_SIGNATURE);
	if (!s->handoff)
		return (SCRUB_W_HANDOFF);
	if (s->exited) {
		e = scrub_exit_why(s->status, s->sized, &refused);
		if (e == SCRUB_W_SETUP || e == SCRUB_W_DEVICE)
			return (e);
	}
	if (s->timeout || !s->exited)
		return (SCRUB_W_TIMEOUT);
	if (e == SCRUB_W_CRASH)
		return (SCRUB_W_CRASH);
	if (s->malformed || s->report < 0)
		return (SCRUB_W_MALFORMED);
	if (s->report == SCRUB_W_GUEST || s->report == SCRUB_W_SIZE ||
	    s->report == SCRUB_W_MISMATCH || s->report == SCRUB_W_MALFORMED)
		return (s->report);
	if (!s->answered)
		return (SCRUB_W_CHALLENGE);
	if (s->report != SCRUB_W_CLEAN)
		return (s->report);
	if (!s->reset)
		return (SCRUB_W_RESET);
	return (SCRUB_W_CLEAN);
}
