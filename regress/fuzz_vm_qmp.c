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
 * fuzz_vm_qmp -- QMP's lines as swmtool vm reads them (installer/vm_qmp.c)
 * under libFuzzer: the input is one line, in a buffer of its exact
 * length, read with a desc's room of 64 bytes and of 1.  It must never
 * read out of bounds or crash (its nesting is bounded), and keep its
 * promises: a kind it knows, a desc NUL ended in its room, printable
 * ASCII alone, and empty but for an error.  Its corpus is qemu's own
 * lines: the greeting, a return, an error, an event, query-blockstats'
 * return.  swmtool vm top's counters from the same line: a line that
 * is no return gives none, and 0s.
 */

#include "installer/vm.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* One read, its promises checked: a broken one is a bug, abort() says so. */
static void
once(const char *b, size_t n, size_t cap)
{
	enum qmp_kind	k;
	char		desc[64];
	size_t		i;

	memset(desc, 'z', sizeof(desc));
	k = qmp_msg(b, n, desc, cap);
	if (k < QMP_BAD || k > QMP_EVENT)
		abort();
	if (memchr(desc, '\0', cap) == NULL)
		abort();
	for (i = 0; desc[i] != '\0'; i++)
		if (desc[i] < 0x20 || desc[i] > 0x7e)
			abort();
	if (k != QMP_ERROR && desc[0] != '\0')
		abort();
}

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	uint64_t	rd, wr;
	char		*b;

	if ((b = malloc(size != 0 ? size : 1)) == NULL)
		abort();
	memcpy(b, data, size);
	once(b, size, 64);
	once(b, size, 1);
	if (qmp_blockstats(b, size, &rd, &wr) == 0 ?
	    qmp_msg(b, size, NULL, 0) != QMP_RETURN : rd != 0 || wr != 0)
		abort();
	free(b);
	return (0);
}
