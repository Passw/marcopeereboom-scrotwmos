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
 * XSalsa20-Poly1305 as NaCl defines it (secretbox.h), on words.
 *
 * Salsa20 (Bernstein, "The Salsa20 family of stream ciphers"): sixteen
 * 32-bit words, twenty rounds of quarter-rounds down the columns then
 * along the rows, the input added back.  HSalsa20 is the same rounds
 * with eight words taken out and nothing added back; XSalsa20 is
 * HSalsa20 of the key and the nonce's first 16 bytes, then Salsa20 under
 * that key with the nonce's last 8 and a 64-bit block counter.
 *
 * Poly1305 (Bernstein, "The Poly1305-AES message-authentication code"):
 * the message in 16-byte blocks, each with a 1 appended, as a polynomial
 * in r over 2^130 - 5, then s added.  Here in five 26-bit limbs with
 * 64-bit products, the shape Andrew Moon's poly1305-donna made usual: a
 * carry pass a block, every limb at most 2^26 plus a carry.
 *
 * Nothing branches on the data.  The tag is compared in constant time.
 */

#include "lib/libkeys/secretbox.h"
#include "lib/libcompat/le.h"

#include <string.h>

#define ROTL32(v, n)	(((v) << (n)) | ((v) >> (32 - (n))))

/* "expand 32-byte k", the constant words of Salsa20's input. */
static const uint32_t	sigma[4] = {
	0x61707865, 0x3320646e, 0x79622d32, 0x6b206574
};

/*
 * The twenty rounds on x.  Quarter-rounds on (a, b, c, d) as the paper
 * writes them: b ^= (a + d) <<< 7, c ^= (b + a) <<< 9, d ^= (c + b) <<<
 * 13, a ^= (d + c) <<< 18; a column round then a row round, ten times.
 */
#define QR(a, b, c, d) do {						\
	b ^= ROTL32(a + d, 7);						\
	c ^= ROTL32(b + a, 9);						\
	d ^= ROTL32(c + b, 13);						\
	a ^= ROTL32(d + c, 18);						\
} while (0)

static void
salsa20_rounds(uint32_t x[16])
{
	int	i;

	for (i = 0; i < 20; i += 2) {
		QR(x[0], x[4], x[8], x[12]);
		QR(x[5], x[9], x[13], x[1]);
		QR(x[10], x[14], x[2], x[6]);
		QR(x[15], x[3], x[7], x[11]);
		QR(x[0], x[1], x[2], x[3]);
		QR(x[5], x[6], x[7], x[4]);
		QR(x[10], x[11], x[8], x[9]);
		QR(x[15], x[12], x[13], x[14]);
	}
}

/*
 * The input words: the constants at 0, 5, 10 and 15, the key's first
 * half at 1 to 4 and its second at 11 to 14, the 16 bytes of nonce and
 * counter at 6 to 9.
 */
static void
salsa20_input(uint32_t x[16], const uint8_t in[16], const uint8_t k[32])
{
	int	i;

	for (i = 0; i < 4; i++) {
		x[5 * i] = sigma[i];
		x[1 + i] = le_get32(k + 4 * i);
		x[6 + i] = le_get32(in + 4 * i);
		x[11 + i] = le_get32(k + 16 + 4 * i);
	}
}

/* One 64-byte block of keystream: the rounds, the input added back. */
static void
salsa20_block(uint8_t out[64], const uint8_t in[16], const uint8_t k[32])
{
	uint32_t	x[16], y[16];
	int		i;

	salsa20_input(y, in, k);
	memcpy(x, y, sizeof(x));
	salsa20_rounds(x);
	for (i = 0; i < 16; i++)
		le_put32(out + 4 * i, x[i] + y[i]);
}

/* HSalsa20: the rounds alone, words 0, 5, 10, 15, 6, 7, 8, 9 out. */
static void
hsalsa20(uint8_t out[32], const uint8_t in[16], const uint8_t k[32])
{
	uint32_t	x[16];
	int		i;

	salsa20_input(x, in, k);
	salsa20_rounds(x);
	for (i = 0; i < 4; i++) {
		le_put32(out + 4 * i, x[5 * i]);
		le_put32(out + 16 + 4 * i, x[6 + i]);
	}
}

/*
 * c = m XOR the XSalsa20 keystream, d bytes, or the keystream itself
 * when m is NULL; the counter starts at 0 and the last block is cut.
 */
static void
xsalsa20_xor(uint8_t *c, const uint8_t *m, size_t d, const uint8_t n[24],
    const uint8_t k[32])
{
	uint8_t		sub[32], z[16], blk[64];
	uint64_t	ctr = 0;
	size_t		i, take;

	hsalsa20(sub, n, k);
	memcpy(z, n + 16, 8);
	while (d > 0) {
		le_put64(z + 8, ctr++);
		salsa20_block(blk, z, sub);
		take = d < sizeof(blk) ? d : sizeof(blk);
		for (i = 0; i < take; i++)
			c[i] = (m != NULL ? m[i] : 0) ^ blk[i];
		c += take;
		if (m != NULL)
			m += take;
		d -= take;
	}
	explicit_bzero(sub, sizeof(sub));
	explicit_bzero(blk, sizeof(blk));
}

/*
 * Poly1305 of m under the 32-byte key k into out: the 16-byte tag.  r
 * is the key's first half with the bits the definition clamps clear,
 * in 26-bit limbs; s its second half, added at the end.  out may be
 * k + 16, the box's tag in place of the key's second half: both halves
 * are read before anything is written.
 */
static void
poly1305(uint8_t out[16], const uint8_t *m, size_t n, const uint8_t k[32])
{
	uint32_t	r0, r1, r2, r3, r4, s1, s2, s3, s4, sk0, sk1, sk2, sk3;
	uint32_t	h0 = 0, h1 = 0, h2 = 0, h3 = 0, h4 = 0;
	uint32_t	g0, g1, g2, g3, g4, mask, hibit;
	uint64_t	d0, d1, d2, d3, d4, f;
	uint8_t		blk[16];
	size_t		take;

	r0 = le_get32(k + 0) & 0x3ffffff;
	r1 = (le_get32(k + 3) >> 2) & 0x3ffff03;
	r2 = (le_get32(k + 6) >> 4) & 0x3ffc0ff;
	r3 = (le_get32(k + 9) >> 6) & 0x3f03fff;
	r4 = (le_get32(k + 12) >> 8) & 0x00fffff;
	s1 = r1 * 5;
	s2 = r2 * 5;
	s3 = r3 * 5;
	s4 = r4 * 5;
	sk0 = le_get32(k + 16);
	sk1 = le_get32(k + 20);
	sk2 = le_get32(k + 24);
	sk3 = le_get32(k + 28);

	while (n > 0) {
		/* A whole block, or the rest with a 1 after it. */
		if (n >= 16) {
			memcpy(blk, m, 16);
			hibit = 1U << 24;
			take = 16;
		} else {
			memset(blk, 0, sizeof(blk));
			memcpy(blk, m, n);
			blk[n] = 1;
			hibit = 0;
			take = n;
		}
		h0 += le_get32(blk + 0) & 0x3ffffff;
		h1 += (le_get32(blk + 3) >> 2) & 0x3ffffff;
		h2 += (le_get32(blk + 6) >> 4) & 0x3ffffff;
		h3 += (le_get32(blk + 9) >> 6) & 0x3ffffff;
		h4 += (le_get32(blk + 12) >> 8) | hibit;

		/* h *= r, modulo 2^130 - 5: a limb past the top times 5. */
		d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 +
		    (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
		d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 +
		    (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
		d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 +
		    (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
		d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 +
		    (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
		d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 +
		    (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

		/* One carry pass; each limb back under 2^26 plus a carry. */
		h0 = (uint32_t)d0 & 0x3ffffff;
		d1 += d0 >> 26;
		h1 = (uint32_t)d1 & 0x3ffffff;
		d2 += d1 >> 26;
		h2 = (uint32_t)d2 & 0x3ffffff;
		d3 += d2 >> 26;
		h3 = (uint32_t)d3 & 0x3ffffff;
		d4 += d3 >> 26;
		h4 = (uint32_t)d4 & 0x3ffffff;
		h0 += (uint32_t)(d4 >> 26) * 5;
		h1 += h0 >> 26;
		h0 &= 0x3ffffff;

		m += take;
		n -= take;
	}

	/* The carries through, then h fully reduced: h - p when h >= p. */
	h2 += h1 >> 26;
	h1 &= 0x3ffffff;
	h3 += h2 >> 26;
	h2 &= 0x3ffffff;
	h4 += h3 >> 26;
	h3 &= 0x3ffffff;
	h0 += (h4 >> 26) * 5;
	h4 &= 0x3ffffff;
	h1 += h0 >> 26;
	h0 &= 0x3ffffff;

	g0 = h0 + 5;
	g1 = h1 + (g0 >> 26);
	g0 &= 0x3ffffff;
	g2 = h2 + (g1 >> 26);
	g1 &= 0x3ffffff;
	g3 = h3 + (g2 >> 26);
	g2 &= 0x3ffffff;
	g4 = h4 + (g3 >> 26) - (1U << 26);
	g3 &= 0x3ffffff;

	/* g when it did not go negative (h >= p), else h: a mask, no branch. */
	mask = (g4 >> 31) - 1;
	g0 &= mask;
	g1 &= mask;
	g2 &= mask;
	g3 &= mask;
	g4 &= mask;
	mask = ~mask;
	h0 = (h0 & mask) | g0;
	h1 = (h1 & mask) | g1;
	h2 = (h2 & mask) | g2;
	h3 = (h3 & mask) | g3;
	h4 = (h4 & mask) | g4;

	/* The 130 bits as four words, plus s, modulo 2^128. */
	h0 = (h0 | (h1 << 26));
	h1 = ((h1 >> 6) | (h2 << 20));
	h2 = ((h2 >> 12) | (h3 << 14));
	h3 = ((h3 >> 18) | (h4 << 8));

	f = (uint64_t)h0 + sk0;
	h0 = (uint32_t)f;
	f = (uint64_t)h1 + sk1 + (f >> 32);
	h1 = (uint32_t)f;
	f = (uint64_t)h2 + sk2 + (f >> 32);
	h2 = (uint32_t)f;
	f = (uint64_t)h3 + sk3 + (f >> 32);
	h3 = (uint32_t)f;

	le_put32(out + 0, h0);
	le_put32(out + 4, h1);
	le_put32(out + 8, h2);
	le_put32(out + 12, h3);
	explicit_bzero(blk, sizeof(blk));
}

/*
 * The box: the keystream over the 32 zero bytes and the message, the
 * tag over the ciphertext under the keystream's first 32 bytes, in
 * place of the second 16 of the zeros; the first 16 stay zero.
 */
int
keys_secretbox(uint8_t *c, const uint8_t *m, size_t d, const uint8_t n[24],
    const uint8_t k[32])
{
	if (d < 32)
		return (-1);
	xsalsa20_xor(c, m, d, n, k);
	poly1305(c + 16, c + 32, d - 32, c);
	memset(c, 0, 16);
	return (0);
}

int
keys_secretbox_open(uint8_t *m, const uint8_t *c, size_t d,
    const uint8_t n[24], const uint8_t k[32])
{
	uint8_t		x[32], tag[16];
	unsigned int	diff = 0;
	int		i;

	if (d < 32)
		return (-1);
	xsalsa20_xor(x, NULL, sizeof(x), n, k);
	poly1305(tag, c + 32, d - 32, x);
	for (i = 0; i < 16; i++)
		diff |= tag[i] ^ c[16 + i];
	explicit_bzero(x, sizeof(x));
	explicit_bzero(tag, sizeof(tag));
	if (diff != 0)
		return (-1);
	xsalsa20_xor(m, c, d, n, k);
	memset(m, 0, 32);
	return (0);
}
