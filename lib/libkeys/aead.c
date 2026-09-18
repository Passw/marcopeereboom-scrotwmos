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
 * ChaCha20-Poly1305 over OpenBSD's chacha and poly1305.  The one-time
 * Poly1305 key is keystream block 0 (counter 0); the plaintext is
 * encrypted from block 1 (counter 1), so the MAC key is never part of the
 * keystream that encrypts data.  The tag covers, with RFC-8439 framing:
 * the associated data (16-byte padded), then the ciphertext (16-byte
 * padded), then le64(aadlen) and le64(ctlen).
 *
 * Key material never touches chacha's own stack scratch: chacha routes a
 * final sub-64-byte block through an internal tmp[64] it does not wipe,
 * so we always hand it a 64-byte-block-aligned buffer of our own (every
 * block full => tmp untouched) and wipe that buffer here.  The vendored
 * chacha.c stays byte-identical.
 */

#include "lib/libkeys/aead.h"

#include "chacha.h"
#include "poly1305.h"

#include <string.h>

/* timingsafe_bcmp: linked from libcompat; 0 iff equal.  Don't reinvent it. */
int	timingsafe_bcmp(const void *, const void *, size_t);

/* Round n up to a whole number of 64-byte ChaCha blocks. */
#define BLK_ROUND(n) \
	(((n) + (CHACHA_BLOCKLEN - 1)) & ~(size_t)(CHACHA_BLOCKLEN - 1))

/*
 * The block-aligned scratch below is sized AEAD_MAX_PT but written up to
 * BLK_ROUND(len); that is safe only while AEAD_MAX_PT is a whole number of
 * ChaCha blocks.  Pin it so a future AEAD_MAX_PT change cannot silently
 * overrun the scratch.
 */
_Static_assert(AEAD_MAX_PT % CHACHA_BLOCKLEN == 0,
    "AEAD_MAX_PT must be a whole number of ChaCha blocks");

static void
store_le64(uint8_t out[8], uint64_t v)
{
	int	i;

	for (i = 0; i < 8; i++)
		out[i] = (uint8_t)(v >> (8 * i));
}

/*
 * Poly1305 key = first 32 bytes of ChaCha20 keystream block 0.  Request a
 * full 64-byte block so chacha does not route this one-time MAC key
 * through its own unwiped tmp; take 32 and wipe our scratch.
 */
static void
poly_key(const uint8_t key[32], const uint8_t nonce[8],
    uint8_t out[POLY1305_KEYLEN])
{
	struct chacha_ctx	ctx;
	uint8_t			ctr[8] = { 0 };
	uint8_t			zero[CHACHA_BLOCKLEN] = { 0 };
	uint8_t			blk[CHACHA_BLOCKLEN];

	chacha_keysetup(&ctx, key, 256);
	chacha_ivsetup(&ctx, nonce, ctr);
	chacha_encrypt_bytes(&ctx, zero, blk, CHACHA_BLOCKLEN);
	memcpy(out, blk, POLY1305_KEYLEN);
	explicit_bzero(&ctx, sizeof(ctx));
	explicit_bzero(blk, sizeof(blk));
}

/*
 * Encrypt/decrypt (symmetric) from keystream block 1, len <= AEAD_MAX_PT.
 * Uses a block-aligned scratch so chacha never routes key material
 * through its own unwiped tmp; the scratch is wiped before return.
 */
static void
chacha_data(const uint8_t key[32], const uint8_t nonce[8], const uint8_t *in,
    uint8_t *out, size_t len)
{
	struct chacha_ctx	ctx;
	uint8_t			ctr[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
	uint8_t			bin[AEAD_MAX_PT];
	uint8_t			bout[AEAD_MAX_PT];
	size_t			padded = BLK_ROUND(len);

	memset(bin, 0, padded);
	memcpy(bin, in, len);
	chacha_keysetup(&ctx, key, 256);
	chacha_ivsetup(&ctx, nonce, ctr);
	chacha_encrypt_bytes(&ctx, bin, bout, (uint32_t)padded);
	memcpy(out, bout, len);
	explicit_bzero(&ctx, sizeof(ctx));
	explicit_bzero(bin, sizeof(bin));
	explicit_bzero(bout, sizeof(bout));
}

/* MAC input: pad16(aad) || pad16(ct) || le64(aadlen) || le64(ctlen). */
static size_t
mac_input(const uint8_t *aad, size_t aadlen, const uint8_t *ct, size_t ctlen,
    uint8_t *buf)
{
	size_t	n = 0, pad;

	if (aadlen > 0)			/* memcpy(_, NULL, 0) is UB */
		memcpy(buf, aad, aadlen);
	n = aadlen;
	pad = (16 - (aadlen % 16)) % 16;
	memset(buf + n, 0, pad);
	n += pad;
	memcpy(buf + n, ct, ctlen);
	n += ctlen;
	pad = (16 - (ctlen % 16)) % 16;
	memset(buf + n, 0, pad);
	n += pad;
	store_le64(buf + n, (uint64_t)aadlen);
	n += 8;
	store_le64(buf + n, (uint64_t)ctlen);
	n += 8;
	return (n);
}

/* Worst-case MAC buffer: both fields padded up, plus two length words. */
#define MACBUF_LEN	(AEAD_MAX_PT + 16 + AEAD_MAX_PT + 16 + 16)

int
aead_seal(const uint8_t key[32], const uint8_t nonce[8], const uint8_t *aad,
    size_t aadlen, const uint8_t *pt, size_t ptlen, uint8_t *ct,
    uint8_t tag[16])
{
	uint8_t	pkey[POLY1305_KEYLEN];
	uint8_t	macbuf[MACBUF_LEN];
	size_t	maclen;

	if (ptlen > AEAD_MAX_PT || aadlen > AEAD_MAX_PT)
		return (-1);

	poly_key(key, nonce, pkey);
	chacha_data(key, nonce, pt, ct, ptlen);
	maclen = mac_input(aad, aadlen, ct, ptlen, macbuf);
	poly1305_auth(tag, macbuf, maclen, pkey);

	explicit_bzero(pkey, sizeof(pkey));
	explicit_bzero(macbuf, sizeof(macbuf));
	return (0);
}

int
aead_open(const uint8_t key[32], const uint8_t nonce[8], const uint8_t *aad,
    size_t aadlen, const uint8_t *ct, size_t ctlen, const uint8_t tag[16],
    uint8_t *pt)
{
	uint8_t	pkey[POLY1305_KEYLEN];
	uint8_t	macbuf[MACBUF_LEN];
	uint8_t	want[POLY1305_TAGLEN];
	size_t	maclen;
	int	bad;

	if (ctlen > AEAD_MAX_PT || aadlen > AEAD_MAX_PT)
		return (-1);

	poly_key(key, nonce, pkey);
	maclen = mac_input(aad, aadlen, ct, ctlen, macbuf);
	poly1305_auth(want, macbuf, maclen, pkey);

	bad = timingsafe_bcmp(want, tag, POLY1305_TAGLEN);

	explicit_bzero(pkey, sizeof(pkey));
	explicit_bzero(macbuf, sizeof(macbuf));

	if (bad != 0) {
		/* Authentication failure: release no plaintext. */
		explicit_bzero(want, sizeof(want));
		return (-1);
	}
	explicit_bzero(want, sizeof(want));

	chacha_data(key, nonce, ct, pt, ctlen);
	return (0);
}
