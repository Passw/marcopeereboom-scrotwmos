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

#ifndef LIBKEYS_AEAD_H
#define LIBKEYS_AEAD_H

#include <stddef.h>
#include <stdint.h>

/* Largest plaintext this AEAD wraps (a 32-byte master, with headroom). */
#define AEAD_MAX_PT	256

/*
 * ChaCha20-Poly1305 (the DJB 8-byte-nonce construction, OpenBSD's chacha
 * + poly1305): the Poly1305 one-time key is keystream block 0, the
 * plaintext is encrypted from block 1, and the tag authenticates the
 * associated data then the ciphertext with RFC-8439 length framing.  key
 * 32 bytes, nonce 8, tag 16.  aad/aadlen bind context (a container id) to
 * the ciphertext; pass NULL/0 for none.  ptlen and aadlen must each be
 * <= AEAD_MAX_PT.  Returns 0 on success, -1 if a length exceeds the cap
 * (no silent no-op: a boot-crypto primitive must report a refused seal).
 */
int	aead_seal(const uint8_t key[32], const uint8_t nonce[8],
	    const uint8_t *aad, size_t aadlen, const uint8_t *pt, size_t ptlen,
	    uint8_t *ct, uint8_t tag[16]);

/*
 * Verify the tag (constant-time) over the same aad and ct and, only if
 * it matches, decrypt ct into pt.  Returns 0 on success, -1 on
 * authentication failure or an over-cap length (pt is not written on
 * failure).
 */
int	aead_open(const uint8_t key[32], const uint8_t nonce[8],
	    const uint8_t *aad, size_t aadlen, const uint8_t *ct, size_t ctlen,
	    const uint8_t tag[16], uint8_t *pt);

#endif /* LIBKEYS_AEAD_H */
