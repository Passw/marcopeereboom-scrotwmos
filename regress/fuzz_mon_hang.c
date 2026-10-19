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
 * fuzz_mon_hang -- GPU hang blame's parser and join under libFuzzer
 * (lib/libsession/mon_hang.c; doc/design-gpu-blame.md).  The input
 * is records as /dev/kmsg gives them, split at each NUL byte; each is
 * parsed from the display GPU's address and i915, in a buffer of its
 * exact length, and fed to the join in turn.  It must never read out of
 * bounds, never crash, and keep its promises: a kind it knows, a pid
 * only on an H or an N and never past PID_MAX_LIMIT, a record of
 * another facility never a hang record, the join's counts in bounds.
 * Its corpus is the fixture records of regress/mon_hang/.
 */

#include "lib/libsession/mon_hang.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ADDR	"0000:00:02.0"

/* A parse checked again: a promise broken is a bug, and abort() says so. */
static void
again(const char *b, size_t n, const struct mon_hang_rec *r)
{
	if (r->kind < MON_HANG_NONE || r->kind > MON_HANG_BAD)
		abort();
	if (r->pid > MON_HANG_PID_MAX)
		abort();
	if (r->pid != 0 && r->kind != MON_HANG_H && r->kind != MON_HANG_N)
		abort();
	if (r->kind == MON_HANG_N && r->pid == 0)
		abort();
	if (r->kind != MON_HANG_NONE && !mon_hang_kernel(b, n))
		abort();
}

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct mon_hang_join	j;
	struct mon_hang_ev	ev[MON_HANG_EV_MAX];
	struct mon_hang_rec	r;
	const uint8_t		*p = data, *end = data + size, *z;
	char			*b;
	size_t			n, k, i;

	memset(&j, 0, sizeof(j));
	while (p < end) {
		z = memchr(p, '\0', (size_t)(end - p));
		n = (size_t)((z != NULL ? z : end) - p);
		/* Exactly n bytes, so a read past the record is caught. */
		if ((b = malloc(n != 0 ? n : 1)) == NULL)
			abort();
		memcpy(b, p, n);
		(void)mon_hang_parse(b, n, ADDR, "i915", &r);
		again(b, n, &r);
		free(b);
		k = mon_hang_join(&j, &r, ev);
		if (k > MON_HANG_EV_MAX || j.n > MON_HANG_WAIT_MAX)
			abort();
		for (i = 0; i < k; i++)
			if (ev[i].what != MON_HANG_HANG &&
			    ev[i].what != MON_HANG_WEDGE)
				abort();
		p += n + (z != NULL);
	}
	k = mon_hang_expire(&j, UINT64_MAX, ev);
	if (k > MON_HANG_WAIT_MAX || j.n != 0)
		abort();
	return (0);
}
