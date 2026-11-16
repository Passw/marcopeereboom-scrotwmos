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
 * tpm2_rng for a process (swmtool, the tests): the kernel's random bytes,
 * getentropy(2), 256 at a time.  Not in tpm2.c: the stub links that, and
 * has no kernel; its own is bin/swmstub/rng.c.
 */
#include <unistd.h>

#include "lib/libtpm/tpm2.h"

int
tpm2_rng_os(uint8_t *buf, size_t n)
{
	size_t	k;

	for (; n > 0; buf += k, n -= k) {
		k = n < 256 ? n : 256;
		if (getentropy(buf, k) != 0)
			return (-1);
	}
	return (0);
}
