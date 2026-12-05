/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
 * net_tags -- a set of the switch's tags as the code keeps one, a bit
 * array, bit tag - 1 (setbit, <sys/param.h>), against a 64-bit word of
 * the tests' own: bit tag - 1 of lo for each of the first 64 tags.
 */

#ifndef _NET_TAGS_H_
#define _NET_TAGS_H_

#include <sys/param.h>

#include <stdint.h>
#include <string.h>

#include "lib/libsession/net_switch.h"	/* NET_SWITCH_PORTS */

#define NET_TAG_BIT(tag)	(1ULL << ((tag) - 1))

/* Whether b holds lo's tags alone (lo 0: none). */
static inline int
net_tags_are(const uint8_t *b, uint64_t lo)
{
	int	i;

	for (i = 0; i < NET_SWITCH_PORTS; i++)
		if ((isset(b, i) != 0) != (i < 64 && (lo >> i & 1) != 0))
			return (0);
	return (1);
}

/* Whether b holds every tag. */
static inline int
net_tags_all(const uint8_t *b)
{
	int	i;

	for (i = 0; i < NET_SWITCH_PORTS; i++)
		if (isclr(b, i))
			return (0);
	return (1);
}

/* b, NET_SWITCH_TAG_BYTES long, set to lo's tags. */
static inline void
net_tags_set(uint8_t *b, uint64_t lo)
{
	int	i;

	memset(b, 0, NET_SWITCH_TAG_BYTES);
	for (i = 0; i < 64; i++)
		if (lo >> i & 1)
			setbit(b, i);
}

#endif /* _NET_TAGS_H_ */
