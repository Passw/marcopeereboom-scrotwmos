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
 * The heap the VMM keeps under a filter that refuses mmap: Doug Lea's
 * malloc (VENDOR/malloc-2.8.6.c, unedited), set up here and
 * force-included when that file compiles.  It replaces the libc
 * malloc family by name, so libc's own allocations land here too.
 *
 * Each setting and why:
 *
 * HAVE_MMAP 0, HAVE_MREMAP 0: the heap grows and shrinks with brk
 *	alone, however large the request.  The filter allows brk.
 * MORECORE brk_morecore: musl's sbrk(n) refuses every n != 0 with
 *	ENOMEM, so the heap asks the kernel directly (brk_malloc.c).
 * USE_SPIN_LOCKS 0: the spin lock yields with sched_yield, which
 *	the filter refuses.  A pthread mutex waits on futex, which it
 *	allows.  The VMM has several threads, so the locks stay on.
 * FOOTERS 1: each chunk records its owner, so free() of a pointer
 *	the heap never handed out aborts instead of corrupting it.
 * NO_MALLOC_STATS 1: malloc_stats() prints with stdio, and musl's
 *	stdio writes with writev, which the filter refuses.
 * DEFAULT_GRANULARITY 64 KiB: one brk per 64 KiB of growth, not
 *	one per page.
 * time() is not dlmalloc's to call: the footer check value (the
 *	magic FOOTERS xors into every chunk) is time(0) ^ 0x55555555
 *	there, which anyone who knows when the VMM started can
 *	predict, and its /dev/urandom option falls back to time()
 *	without a word when the open fails.  In that file time() is
 *	brk_malloc_seed(), getentropy(3) or abort, and the build
 *	refuses an object that still calls time().
 * INSECURE 0, PROCEED_ON_ERROR 0, ABORT_ON_ASSERT_FAILURE 1,
 *	USE_DEV_RANDOM 0: the checks the footer backs (address, next,
 *	in-use, the unlinks) stay on, corruption aborts instead of
 *	carrying on, and the check value is never read from a file whose
 *	open may fail back to time().  dlmalloc's defaults today; pinned
 *	so nothing passed in turns them.
 */

#ifndef _BRK_MALLOC_H_
#define _BRK_MALLOC_H_

#include <stddef.h>
#include <stdint.h>

#define HAVE_MMAP		0
#define HAVE_MREMAP		0
#define HAVE_MORECORE		1
#define MORECORE		brk_morecore
#define MORECORE_CONTIGUOUS	1
#define USE_LOCKS		1
#define USE_SPIN_LOCKS		0
#define FOOTERS			1
#undef INSECURE
#define INSECURE		0
#undef PROCEED_ON_ERROR
#define PROCEED_ON_ERROR	0
#undef ABORT_ON_ASSERT_FAILURE
#define ABORT_ON_ASSERT_FAILURE	1
#undef USE_DEV_RANDOM
#define USE_DEV_RANDOM		0
#define NO_MALLOC_STATS		1
#define DEFAULT_GRANULARITY	((size_t)64U * (size_t)1024U)

/* What MORECORE returns when the kernel will not move the break. */
#define BRK_MFAIL		((void *)~(uintptr_t)0)

void	*brk_morecore(intptr_t);
size_t	 brk_malloc_seed(void);
void	*__libc_calloc(size_t, size_t);	/* musl's own, ours here */

#ifdef BRK_DLMALLOC_TU
#include <time.h>	/* its prototype first, then the name is ours */
#define time(t)		brk_malloc_seed()
#endif

/* The allocator's own gauges, for the tests. */
size_t	 malloc_footprint(void);
size_t	 malloc_max_footprint(void);
int	 malloc_trim(size_t);

/*
 * viofs_start pins glibc's malloc to brk with two mallopt calls.  On
 * the brk heap that pin is the build itself: dlmalloc's mallopt takes
 * the calls and ignores both parameters, since it never maps and has
 * one heap.  The values are glibc's, for a libc (musl) that has none.
 */
int	 mallopt(int, int);
#ifndef M_MMAP_MAX
#define M_MMAP_MAX		(-4)
#endif
#ifndef M_ARENA_MAX
#define M_ARENA_MAX		(-8)
#endif

#endif /* _BRK_MALLOC_H_ */
