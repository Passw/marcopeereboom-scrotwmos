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
 * humanize_number(3), as libbsd's <bsd/libutil.h> declares it:
 * humanize_number.c is libbsd's, with the local changes it names.
 */

#ifndef _LIBCOMPAT_HUMANIZE_NUMBER_H_
#define _LIBCOMPAT_HUMANIZE_NUMBER_H_

#include <stddef.h>
#include <stdint.h>

/* Values for humanize_number(3)'s flags parameter. */
#define HN_DECIMAL		0x01
#define HN_NOSPACE		0x02
#define HN_B			0x04
#define HN_DIVISOR_1000		0x08
#define HN_IEC_PREFIXES		0x10

/* Values for humanize_number(3)'s scale parameter. */
#define HN_GETSCALE		0x10
#define HN_AUTOSCALE		0x20

int	humanize_number(char *, size_t, int64_t, const char *, int, int);

#endif /* _LIBCOMPAT_HUMANIZE_NUMBER_H_ */
