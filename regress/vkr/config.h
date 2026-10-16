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
 * config.h for vkr's decoder as fuzz_vkr_cs builds it with the host's
 * compiler (regress/Makefile): the defines virglrenderer 1.3.0's meson
 * writes on Linux that vkr_cs.c, vkr_transport.c and the headers they
 * take read, for a build with Venus.  The dom0 build has meson's own.
 */

#define VERSION			"1.3.0"
#define HAVE___BUILTIN_EXPECT	1
#define HAVE___BUILTIN_CLZ	1
#define HAVE___BUILTIN_CLZLL	1
#define HAVE___BUILTIN_FFS	1
#define HAVE___BUILTIN_FFSLL	1
#define HAVE___BUILTIN_POPCOUNT	1
#define HAVE___BUILTIN_POPCOUNTLL 1
#define HAVE___BUILTIN_UNREACHABLE 1
#define HAVE_FUNC_ATTRIBUTE_FORMAT 1
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#define HAVE_FUNC_ATTRIBUTE_UNUSED 1
#define HAVE_MEMFD_CREATE	1
#define HAVE_TIMESPEC_GET	1
#define HAVE_PTHREAD		1
#define ENABLE_VENUS		1
#define UTIL_ARCH_LITTLE_ENDIAN	1
#define UTIL_ARCH_BIG_ENDIAN	0
