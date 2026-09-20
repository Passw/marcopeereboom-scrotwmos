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
 * strlcpy(3) and strlcat(3) where libc has none: glibc before 2.38.
 * OpenBSD, and glibc from 2.38 on, declare them in <string.h>, and
 * there this header adds nothing and libcompat's objects are empty.
 * Every user of the two functions includes this and links -lcompat.
 */

#ifndef _LIBCOMPAT_STRL_H_
#define _LIBCOMPAT_STRL_H_

#include <string.h>

/*
 * Only glibc older than 2.38 lacks strlcpy/strlcat.  __GLIBC_PREREQ must be
 * guarded behind defined(__GLIBC__): on a non-glibc libc (musl, OpenBSD) it
 * is undefined, and the preprocessor would choke on the "(2, 38)" it cannot
 * parse.  Non-glibc libcs ship strlcpy/strlcat, so no declaration is needed.
 */
#if defined(__GLIBC__)
#if !__GLIBC_PREREQ(2, 38)
size_t	strlcpy(char *, const char *, size_t);
size_t	strlcat(char *, const char *, size_t);
#endif
#endif

#endif
