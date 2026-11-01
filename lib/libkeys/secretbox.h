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
 * NaCl's crypto_secretbox, XSalsa20-Poly1305, in words.  TweetNaCl
 * (VENDOR/) writes the two primitives a byte at a time, 47 MB/s on a
 * desktop core, and the stub opens the boot blob with it at every boot:
 * the whole dom0 image, the time the console says LOADING.  These are
 * the same functions on 32-bit words, the boxes byte for byte
 * TweetNaCl's (regress/test_keys.c holds the two to each other and to
 * the known answers), 311 MB/s against 47.  Freestanding: the stub
 * links them.
 *
 * The calling convention is NaCl's.  d bytes each of m and c; m's first
 * 32 bytes zero (crypto_secretbox_ZEROBYTES), c's first 16 zero and the
 * next 16 the tag (crypto_secretbox_BOXZEROBYTES); n 24 bytes, k 32.
 * c and m may be one buffer.  0, or -1: d under 32, or the tag not the
 * box's, m then untouched.
 */

#ifndef LIBKEYS_SECRETBOX_H
#define LIBKEYS_SECRETBOX_H

#include <stddef.h>
#include <stdint.h>

int	keys_secretbox(uint8_t *c, const uint8_t *m, size_t d,
	    const uint8_t n[24], const uint8_t k[32]);
int	keys_secretbox_open(uint8_t *m, const uint8_t *c, size_t d,
	    const uint8_t n[24], const uint8_t k[32]);

#endif /* LIBKEYS_SECRETBOX_H */
