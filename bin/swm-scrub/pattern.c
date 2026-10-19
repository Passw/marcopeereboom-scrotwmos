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
 * pattern.c -- the pattern through the window's write-combined map
 * (doc/design-gpu-scrub.md, "Reaching every byte: why BAR1").  The write
 * stores each 64-byte line's eight words in order, which the CPU combines
 * into one line, and fences at the end.  The read takes each line with
 * MOVNTDQA, four 16-byte loads, as i915 reads its GPU's WC memory
 * (drivers/gpu/drm/i915/i915_memcpy.c): an ordinary load from WC memory
 * waits for each word alone.  A range is 8-byte aligned; its lines are
 * 64-byte aligned when off and len are, as every backend's are, and a
 * word before or after a whole line is taken alone.
 */

#include <smmintrin.h>

#include "scrub.h"

#define LINE	64

void
scrub_fill(volatile void *p, uint64_t len, uint64_t va,
    const struct scrub_key *k)
{
	volatile uint64_t	*w = p;
	uint64_t		 i, n = len / 8;

	for (i = 0; i < n; i++)
		w[i] = scrub_word(k, va + i * 8);
	__asm__ volatile("sfence" ::: "memory");
}

__attribute__((target("sse4.1")))
uint64_t
scrub_check(const volatile void *p, uint64_t len, uint64_t va,
    const struct scrub_key *k, uint64_t *first)
{
	const volatile uint64_t	*w = p;
	uint64_t		 i, j, n = len / 8, bad = 0, got[8];
	__m128i			*l;
	__m128i			 x[4];

	for (i = 0; i < n; ) {
		if (((uintptr_t)&w[i] % LINE) == 0 && n - i >= 8) {
			l = (__m128i *)(uintptr_t)&w[i];
			x[0] = _mm_stream_load_si128(l);
			x[1] = _mm_stream_load_si128(l + 1);
			x[2] = _mm_stream_load_si128(l + 2);
			x[3] = _mm_stream_load_si128(l + 3);
			_mm_storeu_si128((__m128i *)&got[0], x[0]);
			_mm_storeu_si128((__m128i *)&got[2], x[1]);
			_mm_storeu_si128((__m128i *)&got[4], x[2]);
			_mm_storeu_si128((__m128i *)&got[6], x[3]);
			for (j = 0; j < 8; j++, i++)
				if (got[j] != scrub_word(k, va + i * 8) &&
				    bad++ == 0)
					*first = va + i * 8;
			continue;
		}
		if (w[i] != scrub_word(k, va + i * 8) && bad++ == 0)
			*first = va + i * 8;
		i++;
	}
	return (bad);
}
