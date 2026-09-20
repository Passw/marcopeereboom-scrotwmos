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

#ifndef LIBCOMPAT_CLOSEFROM_H
#define LIBCOMPAT_CLOSEFROM_H

#include <unistd.h>	/* closefrom where libc has it; pulls features.h on glibc */

/*
 * closefrom(2) closes every descriptor at or above lowfd.  The BSDs and
 * glibc >= 2.34 provide it; older glibc and musl do not.  Provide the shim
 * only on a Linux libc that lacks it -- __GLIBC_PREREQ must stay nested
 * behind defined(__GLIBC__) (musl defines neither, and the preprocessor
 * would choke on the "(2, 34)" it cannot parse).
 */
#if defined(__linux__)
#  if defined(__GLIBC__)
#    if !__GLIBC_PREREQ(2, 34)
#      define SWM_NEED_CLOSEFROM 1
#    endif
#  else
#    define SWM_NEED_CLOSEFROM 1	/* musl: no closefrom */
#  endif
#endif

#ifdef SWM_NEED_CLOSEFROM
void	closefrom(int);
#endif

#endif /* LIBCOMPAT_CLOSEFROM_H */
