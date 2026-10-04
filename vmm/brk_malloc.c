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
 * The pieces of the brk heap that are ours (brk_malloc.h says why the
 * heap exists): how it moves the break, aligned_alloc, which dlmalloc
 * 2.8.6 predates, and musl's internal __libc_calloc.  Without the last
 * two here, a static musl link would pull musl's own, and with them
 * musl's allocator, which maps memory.
 */

#include "vmm/brk_malloc.h"

#include <sys/syscall.h>

#include <stdlib.h>
#include <unistd.h>

void	*memalign(size_t, size_t);

/*
 * The heap's footer check value, from the kernel's generator.  No
 * fallback: a heap whose check value can be guessed checks nothing, so
 * a VMM that cannot have one does not start.  Called once, by
 * dlmalloc's first initialization, which may come after the seccomp
 * filter is up (the filter allows getrandom, which getentropy is).
 * write and abort, not err: the heap is not ready and stdio may want
 * it.
 */
size_t
brk_malloc_seed(void)
{
	static const char	 msg[] =
	    "swm-vmm: no entropy for the heap's check value\n";
	size_t			 seed;

	if (getentropy(&seed, sizeof(seed)) != 0) {
		(void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
		abort();
	}
	return (seed);
}

/*
 * Move the break by inc and return where it was, or BRK_MFAIL.  The
 * break is asked of the kernel every time, never cached: libc may
 * move it too, and dlmalloc checks the answer to MORECORE(0) against
 * the end of its top segment before it grows it in place or trims
 * it.  dlmalloc calls this under its global lock.
 */
void *
brk_morecore(intptr_t inc)
{
	uintptr_t	cur, want;

	cur = (uintptr_t)syscall(SYS_brk, 0);
	if (inc == 0)
		return ((void *)cur);
	if (inc > 0 && cur > UINTPTR_MAX - (uintptr_t)inc)
		return (BRK_MFAIL);
	if (inc < 0 && cur < (uintptr_t)0 - (uintptr_t)inc)
		return (BRK_MFAIL);
	want = cur + (uintptr_t)inc;
	/* brk returns the new break, or the old one if it refused. */
	if ((uintptr_t)syscall(SYS_brk, want) != want)
		return (BRK_MFAIL);
	return ((void *)cur);
}

void *
aligned_alloc(size_t align, size_t size)
{
	return (memalign(align, size));
}

/*
 * The calloc musl keeps for itself: atexit(3) takes a block from it
 * once its 32 built-in slots are used.  The reference is linked
 * whether or not the block is ever taken, and musl's __libc_calloc
 * calls __libc_malloc, musl's allocator, which maps memory.  Here it
 * is the brk heap's calloc.  The name is musl's, not an API: a musl
 * that renames it links its allocator again, and the nm checks
 * (Makefile, regress/test_vmm_brk_musl.sh) refuse the binary.
 */
void *
__libc_calloc(size_t nmemb, size_t size)
{
	return (calloc(nmemb, size));
}
