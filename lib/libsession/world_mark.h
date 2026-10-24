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

#ifndef _WORLD_MARK_H_
#define _WORLD_MARK_H_

/*
 * world_mark -- the world's mark (doc/design-gfx-all-vm.md, "The trusted
 * path", decision 8): two words of a fixed list of 256 and one color of
 * eight, which the monitor derives from the world's key when the world
 * opens (monitor_keys_mark) and gives the compositor (MON_SYNC_MARK).
 * dom0 draws it on the lock and every prompt for a secret, in dom0's frame
 * alone: never a source, never the bar, never a SCENE.  It is not chosen,
 * so it is no setting; a false prompt the screen draws cannot show it.
 */

#include <stdint.h>

#define WORLD_MARK_WORDS	256
#define WORLD_MARK_COLOURS	8
#define WORLD_MARK_WORD_MAX	7	/* the longest word, no NUL */

struct world_mark {
	uint8_t	word[2];
	uint8_t	colour;		/* < WORLD_MARK_COLOURS */
};

/* The mark from 3 bytes of a key derived for it alone. */
void		world_mark_from(const uint8_t b[3], struct world_mark *m);

/* Word i, lowercase letters, at most WORLD_MARK_WORD_MAX. */
const char	*world_mark_word(uint8_t i);

/* Colour c's ARGB, opaque, readable on black; c below the count. */
uint32_t	world_mark_argb(uint8_t c);

/*
 * The mark as a sync record's tag: word[0], word[1] << 8, colour << 16.
 * Its unpack: 0, or -1 for a tag no mark packs to.
 */
uint64_t	world_mark_pack(const struct world_mark *m);
int		world_mark_unpack(uint64_t tag, struct world_mark *m);

#endif /* _WORLD_MARK_H_ */
