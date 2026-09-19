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
 * XSalsa20-Poly1305 AEAD with associated data, composed from the NaCl
 * primitives (crypto_stream_xsalsa20 + crypto_onetimeauth_poly1305, the
 * TweetNaCl code vendored in VENDOR/): the Poly1305 one-time key is the
 * first 32 bytes of the XSalsa20 keystream and the plaintext is encrypted
 * from keystream byte 32 on (the NaCl secretbox layout), with an RFC-8439
 * length-framed MAC over the associated data then the ciphertext so a
 * container id (or a blob filename) is authenticated in the clear.  This
 * is the same construction shape as libsodium's crypto_aead -- a documented
 * AEAD over documented primitives, not a new primitive.  Small payloads
 * only (<= AEAD_MAX_PT): the boot blob's bulk path is separate.
 */

#include "lib/libkeys/aead.h"
#include "lib/libkeys/VENDOR/tweetnacl.h"

#include <string.h>

#define POLY_KEY_LEN	32
/* aad || pad16(aad) || ct || pad16(ct) || le64(aadlen) || le64(ctlen) */
#define MACBUF_LEN	(2 * (AEAD_MAX_PT + 15) + 16)
/* keystream: 32 bytes for the Poly1305 key, then AEAD_MAX_PT to encrypt. */
#define KSBUF_LEN	(POLY_KEY_LEN + AEAD_MAX_PT)

static void
store_le64(uint8_t out[8], uint64_t v)
{
	int	i;

	for (i = 0; i < 8; i++)
		out[i] = (uint8_t)(v >> (8 * i));
}

/* Build the RFC-8439 MAC input into mac (>= MACBUF_LEN); return its length. */
static size_t
mac_input(const uint8_t *aad, size_t aadlen, const uint8_t *ct, size_t ctlen,
    uint8_t *mac)
{
	size_t	n = 0, pad;

	if (aadlen > 0) {
		memcpy(mac + n, aad, aadlen);
		n += aadlen;
		pad = (16 - (aadlen & 15)) & 15;
		memset(mac + n, 0, pad);
		n += pad;
	}
	memcpy(mac + n, ct, ctlen);
	n += ctlen;
	pad = (16 - (ctlen & 15)) & 15;
	memset(mac + n, 0, pad);
	n += pad;
	store_le64(mac + n, (uint64_t)aadlen);
	n += 8;
	store_le64(mac + n, (uint64_t)ctlen);
	n += 8;
	return (n);
}

int
aead_seal(const uint8_t key[32], const uint8_t nonce[AEAD_NONCE_LEN],
    const uint8_t *aad, size_t aadlen, const uint8_t *pt, size_t ptlen,
    uint8_t *ct, uint8_t tag[16])
{
	uint8_t	ks[KSBUF_LEN];
	uint8_t	macbuf[MACBUF_LEN];
	size_t	maclen, i;

	if (ptlen > AEAD_MAX_PT || aadlen > AEAD_MAX_PT)
		return (-1);

	/* keystream: [0..31] is the Poly1305 key, [32..] the cipher stream. */
	crypto_stream_xsalsa20(ks, (unsigned long long)(POLY_KEY_LEN + ptlen),
	    nonce, key);
	for (i = 0; i < ptlen; i++)
		ct[i] = (uint8_t)(pt[i] ^ ks[POLY_KEY_LEN + i]);

	maclen = mac_input(aad, aadlen, ct, ptlen, macbuf);
	crypto_onetimeauth_poly1305(tag, macbuf, (unsigned long long)maclen, ks);

	explicit_bzero(ks, sizeof(ks));
	explicit_bzero(macbuf, sizeof(macbuf));
	return (0);
}

int
aead_open(const uint8_t key[32], const uint8_t nonce[AEAD_NONCE_LEN],
    const uint8_t *aad, size_t aadlen, const uint8_t *ct, size_t ctlen,
    const uint8_t tag[16], uint8_t *pt)
{
	uint8_t	ks[KSBUF_LEN];
	uint8_t	macbuf[MACBUF_LEN];
	size_t	maclen, i;
	int	bad;

	if (ctlen > AEAD_MAX_PT || aadlen > AEAD_MAX_PT)
		return (-1);

	crypto_stream_xsalsa20(ks, (unsigned long long)(POLY_KEY_LEN + ctlen),
	    nonce, key);
	maclen = mac_input(aad, aadlen, ct, ctlen, macbuf);

	/* verify (constant-time) before touching the plaintext */
	bad = crypto_onetimeauth_poly1305_verify(tag, macbuf,
	    (unsigned long long)maclen, ks);
	if (bad != 0) {
		explicit_bzero(ks, sizeof(ks));
		explicit_bzero(macbuf, sizeof(macbuf));
		return (-1);
	}
	for (i = 0; i < ctlen; i++)
		pt[i] = (uint8_t)(ct[i] ^ ks[POLY_KEY_LEN + i]);

	explicit_bzero(ks, sizeof(ks));
	explicit_bzero(macbuf, sizeof(macbuf));
	return (0);
}
