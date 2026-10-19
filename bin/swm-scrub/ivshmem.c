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
 * ivshmem.c -- the test build's backend (doc/design-gpu-scrub.md,
 * "check-scrub"): QEMU's ivshmem-plain, whose BAR2, a file on the host,
 * is the "VRAM", reached with no tables; the challenge read through BAR2
 * too.  Only the test build's table names it (scrub.c), so the program
 * that ships has none of it.
 */

#include "scrub.h"

void
ivshmem_run(struct scrub_run *run)
{
	const struct scrub_io	*io = run->io;
	struct scrub_report	*rep = run->rep;
	uint64_t		 t0, first;

	rep->size = io->win_len;
	if (rep->size == 0 || rep->size % 64 != 0 ||
	    rep->size > SCRUB_SIZE_MAX) {
		rep->reason = SCRUB_R_SIZE;
		return;
	}
	if (run->said_size(run) != 0)
		return;
	rep->parts = 1;
	t0 = io->ms(io->arg);
	if (SCRUB_WRITES) {
		io->fill(io->arg, 0, rep->size, 0, &run->key);
		rep->written = rep->size;
	}
	rep->ms[SCRUB_T_WRITE] = (uint32_t)(io->ms(io->arg) - t0);
	t0 = io->ms(io->arg);
	rep->mismatched = io->check(io->arg, 0, rep->size, 0, &run->key,
	    &first);
	if (rep->mismatched != 0)
		rep->first = first;
	rep->verified = rep->size;
	rep->ms[SCRUB_T_READ] = (uint32_t)(io->ms(io->arg) - t0);
}

void
ivshmem_answer(struct scrub_run *run, const uint64_t *addr, uint64_t *word)
{
	const struct scrub_io	*io = run->io;
	size_t			 i;

	for (i = 0; i < SCRUB_WORDS; i++)
		word[i] = addr[i] % 8 == 0 && addr[i] < run->rep->size ?
		    io->peek(io->arg, addr[i]) : 0;
}
