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
 * test_keys -- the keys.wrap key hierarchy and its crypto.
 *
 * Known-answer tests first: the NaCl primitives are pinned against published
 * vectors -- SHA-512("abc") (NIST), Poly1305 (RFC 8439 2.5.2), Ed25519
 * sign/verify (RFC 8032 test 1) -- so a bug is caught by an external
 * reference, not merely by a self-consistent round trip.  Then the AEAD,
 * then the container: round trip, wrong credential,
 * username binding, recovery world, password-change re-wrap, decoy world,
 * tamper rejection, the id/AEAD blob binding (a slot pasted into a
 * different-id container refuses), master_out cleared on failure, the
 * slot table full, and deserialize rejecting a weaponized rounds or an
 * unknown type; the signed image: its header laid big-endian where keys.h
 * says, the decoder's refusals, the key number's known answer, sign's
 * fields, fresh nonce and digest, verify's refusal of every tamper, a
 * wrong key, key number or length; the signify key files read, against
 * signify/ (RFC 8032 test 1's key, written by another implementation):
 * the key with and without its passphrase, and every refusal; and
 * arc4random_buf is libc's (no zeros), not one of ours.  Links libkeys;
 * low bcrypt rounds keep it fast.
 */

#include "lib/libkeys/keys.h"
#include "lib/libkeys/aead.h"
#include "lib/libkeys/secretbox.h"
#include "tally.h"
#include "lib/libkeys/VENDOR/tweetnacl.h"	/* the NaCl primitives, for KATs */
#include "lib/libsignify/file.h"

#include <sys/stat.h>

#include <err.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	30
#define R		4	/* bcrypt rounds: fast for tests */


static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

static int
eq(const uint8_t *a, const uint8_t *b, size_t n)
{
	return (memcmp(a, b, n) == 0);
}

static int
all_zero(const uint8_t *a, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (a[i] != 0)
			return (0);
	return (1);
}

/* --- known-answer tests against published vectors --- */

static void
kat_sha512(void)
{
	/* NIST SHA-512("abc"). */
	static const uint8_t	want[64] = {
		    0xdd,0xaf,0x35,0xa1,0x93,0x61,0x7a,0xba,
		    0xcc,0x41,0x73,0x49,0xae,0x20,0x41,0x31,
		    0x12,0xe6,0xfa,0x4e,0x89,0xa9,0x7e,0xa2,
		    0x0a,0x9e,0xee,0xe6,0x4b,0x55,0xd3,0x9a,
		    0x21,0x92,0x99,0x2a,0x27,0x4f,0xc1,0xa8,
		    0x36,0xba,0x3c,0x23,0xa3,0xfe,0xeb,0xbd,
		    0x45,0x4d,0x44,0x23,0x64,0x3c,0xe8,0x0e,
		    0x2a,0x9a,0xc9,0x4f,0xa5,0x4c,0xa4,0x9f
	};
	uint8_t	h[64];

	crypto_hash(h, (const uint8_t *)"abc", 3);
	tally_check(eq(h, want, 64), "KAT: SHA-512(\"abc\") matches NIST");
	memset(h, 0, sizeof(h));
	keys_hash(h, "abc", 3);
	tally_check(eq(h, want, 64), "KAT: keys_hash(\"abc\") matches NIST");
}

static void
kat_poly1305(void)
{
	/* RFC 8439 2.5.2. */
	static const uint8_t	key[32] = {
		0x85,0xd6,0xbe,0x78,0x57,0x55,0x6d,0x33,
		0x7f,0x44,0x52,0xfe,0x42,0xd5,0x06,0xa8,
		0x01,0x03,0x80,0x8a,0xfb,0x0d,0xb2,0xfd,
		0x4a,0xbf,0xf6,0xaf,0x41,0x49,0xf5,0x1b
	};
	static const char	msg[] = "Cryptographic Forum Research Group";
	static const uint8_t	want[16] = {
		0xa8,0x06,0x1d,0xc1,0x30,0x51,0x36,0xc6,
		0xc2,0x2b,0x8b,0xaf,0x0c,0x01,0x27,0xa9
	};
	uint8_t	tag[16];

	crypto_onetimeauth_poly1305(tag, (const uint8_t *)msg, sizeof(msg) - 1,
	    key);
	tally_check(eq(tag, want, 16),
	    "KAT: Poly1305 tag matches RFC 8439 2.5.2");
}

static void
kat_ed25519(void)
{
	/* RFC 8032 Ed25519 test 1: sign the empty message; verify the sig. */
	static const uint8_t	seed[32] = {
		    0x9d,0x61,0xb1,0x9d,0xef,0xfd,0x5a,0x60,
		    0xba,0x84,0x4a,0xf4,0x92,0xec,0x2c,0xc4,
		    0x44,0x49,0xc5,0x69,0x7b,0x32,0x69,0x19,
		    0x70,0x3b,0xac,0x03,0x1c,0xae,0x7f,0x60
	};
	static const uint8_t	pk[32] = {
		    0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,
		    0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,
		    0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,
		    0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a
	};
	static const uint8_t	sig[64] = {
		    0xe5,0x56,0x43,0x00,0xc3,0x60,0xac,0x72,
		    0x90,0x86,0xe2,0xcc,0x80,0x6e,0x82,0x8a,
		    0x84,0x87,0x7f,0x1e,0xb8,0xe5,0xd9,0x74,
		    0xd8,0x73,0xe0,0x65,0x22,0x49,0x01,0x55,
		    0x5f,0xb8,0x82,0x15,0x90,0xa3,0x3b,0xac,
		    0xc6,0x1e,0x39,0x70,0x1c,0xf9,0xb4,0x6b,
		    0xd2,0x5b,0xf5,0xf0,0x59,0x5b,0xbe,0x24,
		    0x65,0x51,0x41,0x43,0x8e,0x7a,0x10,0x0b
	};
	uint8_t			sk[64], sm[64], mo[64];
	unsigned long long	smlen, molen;
	int			i;

	for (i = 0; i < 32; i++) {
		sk[i] = seed[i];
		sk[32 + i] = pk[i];
	}
	crypto_sign(sm, &smlen, (const uint8_t *)"", 0, sk);
	tally_check(smlen == 64 && eq(sm, sig, 64),
	    "KAT: Ed25519 sign matches RFC 8032 test 1");
	tally_check(crypto_sign_open(mo, &molen, sig, 64, pk) == 0 &&
	    molen == 0,
	    "KAT: Ed25519 verify matches RFC 8032 test 1");
}

static void
kat_secretbox(void)
{
	/*
	 * The canonical NaCl secretbox (XSalsa20-Poly1305) test vector, djb's
	 * own: m carries 32 leading zero bytes (ZEROBYTES) and the expected
	 * box carries 16 leading zero bytes (BOXZEROBYTES) then the tag then
	 * the ciphertext.  This is the bulk AEAD keys_blob_seal/open use.
	 */
	static const uint8_t key[32] = {
		0x1b,0x27,0x55,0x64,0x73,0xe9,0x85,0xd4,
		0x62,0xcd,0x51,0x19,0x7a,0x9a,0x46,0xc7,
		0x60,0x09,0x54,0x9e,0xac,0x64,0x74,0xf2,
		0x06,0xc4,0xee,0x08,0x44,0xf6,0x83,0x89
	};
	static const uint8_t nonce[24] = {
		0x69,0x69,0x6e,0xe9,0x55,0xb6,0x2b,0x73,
		0xcd,0x62,0xbd,0xa8,0x75,0xfc,0x73,0xd6,
		0x82,0x19,0xe0,0x03,0x6b,0x7a,0x0b,0x37
	};
	static const uint8_t m[163] = {
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0xbe,0x07,0x5f,0xc5,0x3c,0x81,0xf2,0xd5,
		0xcf,0x14,0x13,0x16,0xeb,0xeb,0x0c,0x7b,
		0x52,0x28,0xc5,0x2a,0x4c,0x62,0xcb,0xd4,
		0x4b,0x66,0x84,0x9b,0x64,0x24,0x4f,0xfc,
		0xe5,0xec,0xba,0xaf,0x33,0xbd,0x75,0x1a,
		0x1a,0xc7,0x28,0xd4,0x5e,0x6c,0x61,0x29,
		0x6c,0xdc,0x3c,0x01,0x23,0x35,0x61,0xf4,
		0x1d,0xb6,0x6c,0xce,0x31,0x4a,0xdb,0x31,
		0x0e,0x3b,0xe8,0x25,0x0c,0x46,0xf0,0x6d,
		0xce,0xea,0x3a,0x7f,0xa1,0x34,0x80,0x57,
		0xe2,0xf6,0x55,0x6a,0xd6,0xb1,0x31,0x8a,
		0x02,0x4a,0x83,0x8f,0x21,0xaf,0x1f,0xde,
		0x04,0x89,0x77,0xeb,0x48,0xf5,0x9f,0xfd,
		0x49,0x24,0xca,0x1c,0x60,0x90,0x2e,0x52,
		0xf0,0xa0,0x89,0xbc,0x76,0x89,0x70,0x40,
		0xe0,0x82,0xf9,0x37,0x76,0x38,0x48,0x64,
		0x5e,0x07,0x05
	};
	static const uint8_t want[163] = {
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0xf3,0xff,0xc7,0x70,0x3f,0x94,0x00,0xe5,
		0x2a,0x7d,0xfb,0x4b,0x3d,0x33,0x05,0xd9,
		0x8e,0x99,0x3b,0x9f,0x48,0x68,0x12,0x73,
		0xc2,0x96,0x50,0xba,0x32,0xfc,0x76,0xce,
		0x48,0x33,0x2e,0xa7,0x16,0x4d,0x96,0xa4,
		0x47,0x6f,0xb8,0xc5,0x31,0xa1,0x18,0x6a,
		0xc0,0xdf,0xc1,0x7c,0x98,0xdc,0xe8,0x7b,
		0x4d,0xa7,0xf0,0x11,0xec,0x48,0xc9,0x72,
		0x71,0xd2,0xc2,0x0f,0x9b,0x92,0x8f,0xe2,
		0x27,0x0d,0x6f,0xb8,0x63,0xd5,0x17,0x38,
		0xb4,0x8e,0xee,0xe3,0x14,0xa7,0xcc,0x8a,
		0xb9,0x32,0x16,0x45,0x48,0xe5,0x26,0xae,
		0x90,0x22,0x43,0x68,0x51,0x7a,0xcf,0xea,
		0xbd,0x6b,0xb3,0x73,0x2b,0xc0,0xe9,0xda,
		0x99,0x83,0x2b,0x61,0xca,0x01,0xb6,0xde,
		0x56,0x24,0x4a,0x9e,0x88,0xd5,0xf9,0xb3,
		0x79,0x73,0xf6,0x22,0xa4,0x3d,0x14,0xa6,
		0x59,0x9b,0x1f,0x65,0x4c,0xb4,0x5a,0x74,
		0xe3,0x55,0xa5
	};
	uint8_t	c[163], back[163];

	tally_check(crypto_secretbox(c, m, sizeof(m), nonce, key) == 0 &&
	    eq(c, want, sizeof(want)),
	    "KAT: NaCl secretbox matches djb vector");
	tally_check(crypto_secretbox_open(back, want, sizeof(want), nonce,
	    key) == 0 &&
	    eq(back, m, sizeof(m)),
	    "KAT: NaCl secretbox_open matches djb vector");
	memset(c, 0, sizeof(c));
	tally_check(keys_secretbox(c, m, sizeof(m), nonce, key) == 0 &&
	    eq(c, want, sizeof(want)),
	    "KAT: keys_secretbox matches djb vector");
	memset(back, 0, sizeof(back));
	tally_check(keys_secretbox_open(back, want, sizeof(want), nonce, key) == 0 &&
	    eq(back, m, sizeof(m)),
	    "KAT: keys_secretbox_open matches djb vector");
}

/*
 * The word-wise secretbox and SHA-512 (secretbox.h, keys_hash) against
 * TweetNaCl, which is the reference: every length from 32 to 300, then
 * longer ones, under random keys and nonces, boxed by each and opened by
 * the other, in place too; a bit flipped anywhere past the zero prefix,
 * or a key, and neither opens it.  The lengths cross every block edge of
 * both primitives (64 of Salsa20, 16 of Poly1305, 128 of SHA-512).
 */
#define DIFF_MAX	(4096 + 300)

static void
test_secretbox_tweetnacl(void)
{
	static uint8_t	m[DIFF_MAX], c1[DIFF_MAX], c2[DIFF_MAX], o[DIFF_MAX];
	uint8_t		k[32], n[24], h1[64], h2[64];
	size_t		d, i, t;
	int		boxes = 1, opens = 1, tampers = 1, hashes = 1;

	for (t = 0; t < 600; t++) {
		arc4random_buf(k, sizeof(k));
		arc4random_buf(n, sizeof(n));
		d = t < 269 ? 32 + t : 32 + arc4random_uniform(DIFF_MAX - 32);
		arc4random_buf(m, d);
		memset(m, 0, 32);
		if (crypto_secretbox(c1, m, d, n, k) != 0 ||
		    keys_secretbox(c2, m, d, n, k) != 0 || !eq(c1, c2, d))
			boxes = 0;
		if (keys_secretbox_open(o, c1, d, n, k) != 0 || !eq(o, m, d) ||
		    crypto_secretbox_open(o, c2, d, n, k) != 0 || !eq(o, m, d))
			opens = 0;
		memcpy(o, c1, d);
		if (keys_secretbox_open(o, o, d, n, k) != 0 || !eq(o, m, d))
			opens = 0;
		i = 16 + arc4random_uniform((uint32_t)d - 16);
		c1[i] ^= (uint8_t)(1U << arc4random_uniform(8));
		if (keys_secretbox_open(o, c1, d, n, k) == 0 ||
		    crypto_secretbox_open(o, c1, d, n, k) == 0)
			tampers = 0;
		k[arc4random_uniform(32)] ^= 1;
		if (keys_secretbox_open(o, c2, d, n, k) == 0)
			tampers = 0;
		crypto_hash(h1, m, d);
		keys_hash(h2, m, d);
		if (!eq(h1, h2, sizeof(h1)))
			hashes = 0;
	}
	tally_check(boxes, "secretbox: keys_secretbox boxes as TweetNaCl does, "
	    "every length");
	tally_check(opens, "secretbox: each opens the other's box, in place too");
	tally_check(tampers, "secretbox: a flipped bit, or key, and neither opens");
	tally_check(hashes, "secretbox: keys_hash is crypto_hash, every length");
	tally_check(keys_secretbox(c1, m, 31, n, k) == -1 &&
	    keys_secretbox_open(o, c1, 31, n, k) == -1,
	    "secretbox: under 32 bytes refused, as NaCl refuses it");
}

/* --- two-key crypto core (keypair, config signing, data keys) --- */

static void
test_sign_keypair(void)
{
	static const uint8_t	msg[3] = { 'a', 'b', 'c' };
	uint8_t			pk[KEYS_SIGN_PK_LEN];
	uint8_t			sk[KEYS_SIGN_SK_LEN];
	uint8_t			pk2[KEYS_SIGN_PK_LEN];
	uint8_t			sk2[KEYS_SIGN_SK_LEN];
	uint8_t			sm[sizeof(msg) + KEYS_SIG_LEN];
	uint8_t			mo[sizeof(msg) + KEYS_SIG_LEN];
	unsigned long long	smlen = 0, molen = 0;

	tally_check(keys_sign_keypair(pk, sk) == 0, "keypair: makes a pair");
	tally_check(keys_sign_keypair(pk2, sk2) == 0,
	    "keypair: makes a second pair");
	/* Two generations differ -- real entropy, not a fixed key. */
	tally_check(!eq(pk, pk2, KEYS_SIGN_PK_LEN) &&
	    !eq(sk, sk2, KEYS_SIGN_SK_LEN), "keypair: pairs are distinct");
	/* sk carries its own public half after the seed. */
	tally_check(eq(sk + (KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN), pk,
	    KEYS_SIGN_PK_LEN), "keypair: sk embeds its pubkey");
	/* The pair actually signs and verifies. */
	crypto_sign(sm, &smlen, msg, sizeof(msg), sk);
	tally_check(crypto_sign_open(mo, &molen, sm, smlen, pk) == 0 &&
	    molen == sizeof(msg) && eq(mo, msg, sizeof(msg)),
	    "keypair: message verifies under its pk");
	/* The other pair's pk must NOT verify it. */
	tally_check(crypto_sign_open(mo, &molen, sm, smlen, pk2) != 0,
	    "keypair: a foreign pk is rejected");
}

/*
 * The signed image: [sig || header || image], the header one struct
 * encoded big-endian, the signature over its SHA-512.  Every field is laid
 * where keys.h says, into a poisoned buffer; the decoder refuses a wrong
 * magic, format or reserved field; the key number is the first bytes of the
 * public key's SHA-512; sign carries the given arch, handoff, version and
 * date and fills the digest, length, key number and a fresh nonce; verify
 * refuses every tamper, a wrong key, a number not the key's, a wrong length,
 * and on every failure leaves the header zeroed.
 */
static void
test_image_sign(void)
{
	static const uint8_t	img[300] = { 's', 'w', 'm' };
	struct keys_image_hdr	m, h, h2, zero;
	uint8_t			pk[KEYS_SIGN_PK_LEN], sk[KEYS_SIGN_SK_LEN];
	uint8_t			pkx[KEYS_SIGN_PK_LEN], skx[KEYS_SIGN_SK_LEN];
	uint8_t			sm[sizeof(img) + KEYS_IMAGE_PREFIX_LEN + 1];
	uint8_t			sm2[sizeof(img) + KEYS_IMAGE_PREFIX_LEN];
	uint8_t			work[sizeof(sm)], enc[KEYS_IMAGE_HDR_LEN];
	uint8_t			num[KEYS_IMAGE_KEYNUM_LEN];
	uint8_t			numx[KEYS_IMAGE_KEYNUM_LEN];
	uint8_t			dg[KEYS_IMAGE_SHA_LEN];
	uint8_t			ds[KEYS_SIG_LEN + KEYS_IMAGE_SHA_LEN];
	unsigned long long	dslen;
	const size_t		slen = sizeof(img) + KEYS_IMAGE_PREFIX_LEN;
	size_t			n, i;

	memset(&zero, 0, sizeof(zero));
	tally_check(keys_sign_keypair(pk, sk) == 0 &&
	    keys_sign_keypair(pkx, skx) == 0, "image: two keypairs");

	/* The key number: the first bytes of the public key's SHA-512. */
	crypto_hash(dg, pk, sizeof(pk));
	keys_image_keynum(pk, num);
	keys_image_keynum(pkx, numx);
	tally_check(memcmp(num, dg, sizeof(num)) == 0 &&
	    memcmp(num, numx, sizeof(num)) != 0,
	    "image: the key number is the public key's SHA-512, cut");

	/* The layout, big-endian, byte by byte, into a poisoned buffer. */
	memset(&m, 0, sizeof(m));
	m.arch = 0x0a0b;
	m.handoff = 0x0c0d;
	m.version = 0x01020304;
	m.date = 0x0102030405060708ULL;
	h = m;
	h.format = KEYS_IMAGE_FORMAT;
	h.image_len = 0x1122334455667788ULL;
	for (i = 0; i < sizeof(h.nonce); i++)
		h.nonce[i] = (uint8_t)(0x20 + i);
	for (i = 0; i < sizeof(h.keynum); i++)
		h.keynum[i] = (uint8_t)(0x40 + i);
	for (i = 0; i < sizeof(h.image_sha512); i++)
		h.image_sha512[i] = (uint8_t)(0x80 + i);
	memset(enc, 0xa5, sizeof(enc));
	keys_image_hdr_encode(&h, enc);
	tally_check(memcmp(enc, "SWMR", 4) == 0 && enc[4] == 0 && enc[5] == 1 &&
	    enc[6] == 0x0a && enc[7] == 0x0b && enc[8] == 0x0c &&
	    enc[9] == 0x0d && enc[10] == 0 && enc[11] == 0 && enc[12] == 1 &&
	    enc[15] == 4 && enc[16] == 1 && enc[23] == 8 && enc[24] == 0x20 &&
	    enc[39] == 0x2f && enc[40] == 0x40 && enc[47] == 0x47 &&
	    enc[48] == 0x11 && enc[55] == 0x88 && enc[56] == 0x80 &&
	    enc[119] == 0xbf,
	    "image: the header is laid big-endian where keys.h says");
	memset(&h2, 0xa5, sizeof(h2));
	tally_check(keys_image_hdr_decode(enc, &h2) == 0 &&
	    memcmp(&h2, &h, sizeof(h)) == 0,
	    "image: the header decodes to what was encoded");
	enc[0] ^= 1;
	memset(&h2, 0xa5, sizeof(h2));
	tally_check(keys_image_hdr_decode(enc, &h2) == -1 &&
	    memcmp(&h2, &zero, sizeof(h2)) == 0,
	    "image: a wrong magic is refused, the header zeroed");
	enc[0] ^= 1;
	enc[5] = 2;
	tally_check(keys_image_hdr_decode(enc, &h2) == -1,
	    "image: an unknown format is refused");
	enc[5] = 1;
	enc[11] = 1;
	tally_check(keys_image_hdr_decode(enc, &h2) == -1,
	    "image: a reserved field not zero is refused");

	/* Sign: the buffer, what it carries and fills, a fresh nonce. */
	tally_check(keys_image_sign(sk, &m, img, sizeof(img), sm,
	    slen - 1) == 0,
	    "image: a short sign buffer is refused");
	n = keys_image_sign(sk, &m, img, sizeof(img), sm, sizeof(sm));
	tally_check(n == slen, "image: sign gives sig, header and image");
	crypto_hash(dg, img, sizeof(img));
	tally_check(keys_image_hdr_decode(sm + KEYS_SIG_LEN, &h) == 0 &&
	    h.format == KEYS_IMAGE_FORMAT && h.arch == m.arch &&
	    h.handoff == m.handoff && h.version == m.version &&
	    h.date == m.date && h.image_len == sizeof(img) &&
	    memcmp(sm + KEYS_SIG_LEN + 40, num, sizeof(num)) == 0 &&
	    memcmp(sm + KEYS_SIG_LEN + 56, dg, sizeof(dg)) == 0 &&
	    memcmp(sm + KEYS_IMAGE_PREFIX_LEN, img, sizeof(img)) == 0,
	    "image: the header carries the arch, handoff, version, date, key "
	    "number, length and digest");
	tally_check(keys_image_sign(sk, &m, img, sizeof(img), sm2,
	    sizeof(sm2)) ==
	    slen && memcmp(sm + KEYS_SIG_LEN + 24, sm2 + KEYS_SIG_LEN + 24,
	    KEYS_IMAGE_NONCE_LEN) != 0,
	    "image: each signing draws a fresh nonce");

	/* Verify: good, then every tamper and wrong key refused. */
	tally_check(keys_image_verify(pk, sm, slen, &h) == 0 &&
	    h.version == m.version && h.image_len == sizeof(img),
	    "image: verify takes it and gives the header");
#define REFUSED(w, len, what) do {					\
	memset(&h, 0xa5, sizeof(h));					\
	tally_check(keys_image_verify((w), work, (len), &h) == -1 &&		\
	    memcmp(&h, &zero, sizeof(h)) == 0, "%s", what);			\
	memcpy(work, sm, sizeof(sm));					\
} while (0)
	memcpy(work, sm, sizeof(sm));
	work[0] ^= 1;
	REFUSED(pk, slen, "image: a tampered signature is refused");
	work[KEYS_SIG_LEN + 12] ^= 1;
	REFUSED(pk, slen, "image: a tampered header (its version) is refused");
	work[KEYS_IMAGE_PREFIX_LEN + 7] ^= 1;
	REFUSED(pk, slen, "image: a tampered image byte is refused");
	REFUSED(pkx, slen, "image: a foreign public key is refused");
	REFUSED(pk, slen + 1, "image: a byte past the image is refused");
	REFUSED(pk, slen - 1, "image: a short image is refused");
	REFUSED(pk, KEYS_IMAGE_PREFIX_LEN - 1,
	    "image: less than a signature and header is refused");
	/*
	 * A header naming another key's number, signed right by this key:
	 * the signature and the digest are good, so only the number check
	 * refuses it.
	 */
	(void)keys_image_hdr_decode(sm + KEYS_SIG_LEN, &h2);
	memcpy(h2.keynum, numx, sizeof(numx));
	keys_image_hdr_encode(&h2, work + KEYS_SIG_LEN);
	crypto_hash(dg, work + KEYS_SIG_LEN, KEYS_IMAGE_HDR_LEN);
	tally_check(crypto_sign(ds, &dslen, dg, sizeof(dg), sk) == 0 &&
	    dslen == sizeof(ds), "image: the other number's header signed");
	memcpy(work, ds, KEYS_SIG_LEN);
	REFUSED(pk, slen, "image: a header naming another key's number is "
	    "refused");
#undef REFUSED

	/*
	 * Accept: the signature, then what the image is.  The release key's
	 * two artifacts, a boot image and a loader's, each taken as itself
	 * and refused as the other; another architecture refused as either.
	 */
	{
		static const uint32_t	 kind[2] = { KEYS_HANDOFF_VERSION,
					    KEYS_IMAGE_NO_HANDOFF };
		static const char	*name[2] = { "a boot image",
					    "a loader's" };
		struct keys_image_hdr	 ma = m;

		ma.arch = KEYS_IMAGE_ARCH;
		for (i = 0; i < 2; i++) {
			ma.handoff = (uint16_t)kind[i];
			tally_check(keys_image_sign(sk, &ma, img, sizeof(img),
			    sm2, sizeof(sm2)) == slen &&
			    keys_image_accept(pk, sm2, slen, kind[i], &h) == 0 &&
			    h.handoff == kind[i] && h.arch == KEYS_IMAGE_ARCH,
			    "accept: %s is taken as one", name[i]);
			memset(&h, 0xa5, sizeof(h));
			tally_check(keys_image_accept(pk, sm2, slen,
			    kind[1 - i], &h) == -2 &&
			    memcmp(&h, &zero, sizeof(h)) == 0,
			    "accept: %s is refused as the other", name[i]);
		}
		memset(&h, 0xa5, sizeof(h));
		tally_check(keys_image_accept(pk, sm, slen, m.handoff, &h) ==
		    -2 && memcmp(&h, &zero, sizeof(h)) == 0,
		    "accept: another architecture is refused");
		tally_check(keys_image_accept(pkx, sm2, slen,
		    KEYS_IMAGE_NO_HANDOFF, &h) == -1,
		    "accept: a foreign public key is refused");
	}

	/*
	 * The header's digest, what a slot's config names: the SHA-512 of the
	 * encoded header alone -- a new nonce is a new digest, the image's
	 * bytes past the header are not in it -- and nothing short of a
	 * header is taken.
	 */
	{
		uint8_t	d1[KEYS_IMAGE_SHA_LEN], d2[KEYS_IMAGE_SHA_LEN];

		crypto_hash(dg, sm + KEYS_SIG_LEN, KEYS_IMAGE_HDR_LEN);
		tally_check(keys_image_hdr_digest(sm, slen, d1) == 0 &&
		    memcmp(d1, dg, sizeof(dg)) == 0,
		    "image: the header digest is the header's SHA-512");
		tally_check(keys_image_hdr_digest(sm2, slen, d2) == 0 &&
		    memcmp(d1, d2, sizeof(d1)) != 0,
		    "image: another signing is another header digest");
		memcpy(work, sm, sizeof(sm));
		work[KEYS_IMAGE_PREFIX_LEN] ^= 1;
		tally_check(keys_image_hdr_digest(work, slen, d2) == 0 &&
		    memcmp(d1, d2, sizeof(d1)) == 0,
		    "image: the header digest covers the header, not the image");
		tally_check(keys_image_hdr_digest(sm, KEYS_IMAGE_PREFIX_LEN - 1,
		    d2) == -1 && keys_image_hdr_digest(NULL, slen, d2) == -1,
		    "image: no header digest of less than a header");
	}
	explicit_bzero(sk, sizeof(sk));
	explicit_bzero(skx, sizeof(skx));
}

/*
 * keys_data_key.  A pinned known-answer vector guards the derivation formula
 * (label, le64 framing, full-digest length) -- determinism/distinctness alone
 * would pass even if the formula silently changed, and this key must stay
 * byte-stable forever or every session image becomes unopenable.
 */
static void
test_data_key(void)
{
	static const uint8_t	kat[KEYS_DATA_KEY_LEN] = {   /* m=0x11*32,id=work */
		    0x04,0xdd,0xd6,0xb8,0xf0,0x48,0x97,0x86,
		    0x51,0x98,0x5c,0xcf,0xc4,0xff,0xd0,0x8a,
		    0x10,0xd4,0x6f,0x70,0x4d,0x96,0xf8,0x4d,
		    0x55,0xd6,0x6d,0x08,0xc8,0xe3,0x47,0xe2,
		    0xde,0x38,0x4b,0x3d,0xf5,0x32,0xd8,0x51,
		    0x13,0xb7,0x95,0x5e,0x2d,0x93,0x04,0xcb,
		    0x33,0xe7,0xb8,0x51,0xef,0xfb,0x1d,0xe8,
		    0xd2,0x60,0xc2,0x90,0x65,0xb6,0x93,0x6f
	};
	uint8_t	m1[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
	uint8_t	a[KEYS_DATA_KEY_LEN], b[KEYS_DATA_KEY_LEN];
	uint8_t	c[KEYS_DATA_KEY_LEN], d[KEYS_DATA_KEY_LEN];
	uint8_t	blobk[KEYS_KEK_LEN];
	char	maxid[KEYS_DATA_ID_MAX + 1];
	char	longid[KEYS_DATA_ID_MAX + 2];

	memset(m1, 0x11, sizeof(m1));
	memset(m2, 0x22, sizeof(m2));

	tally_check(keys_data_key(m1, "work", a) == 0,
	    "data_key: derives a key");
	tally_check(eq(a, kat, sizeof(a)),
	    "data_key: matches the known-answer vector");
	/* Deterministic: same master + id -> same key. */
	tally_check(keys_data_key(m1, "work", b) == 0 && eq(a, b, sizeof(a)),
	    "data_key: same master+id is deterministic");
	/* Different id -> different key (session isolation on one disk). */
	tally_check(keys_data_key(m1, "browser", c) == 0 && !eq(a, c,
	    sizeof(a)),
	    "data_key: a different id differs");
	/* Different master (world) -> different key: this is the decoy wall. */
	tally_check(keys_data_key(m2, "work", d) == 0 && !eq(a, d, sizeof(a)),
	    "data_key: a different world master differs");
	/* Domain separation: never collides with the blob key (compare KEK-len). */
	tally_check(keys_blob_key(m1, "work", (const uint8_t *)"", 0,
	    blobk) == 0 &&
	    !eq(a, blobk, KEYS_KEK_LEN),
	    "data_key: domain-separated from blob_key");
	/* Boundary: exactly KEYS_DATA_ID_MAX must SUCCEED (guard is '>', not '>='). */
	memset(maxid, 'x', KEYS_DATA_ID_MAX);
	maxid[KEYS_DATA_ID_MAX] = '\0';
	tally_check(keys_data_key(m1, maxid, a) == 0,
	    "data_key: max-length id accepted");
	/* Over-long / empty / NULL ids are refused, not keyed. */
	memset(longid, 'x', KEYS_DATA_ID_MAX + 1);
	longid[KEYS_DATA_ID_MAX + 1] = '\0';
	tally_check(keys_data_key(m1, longid, a) == -1,
	    "data_key: over-long id refused");
	tally_check(keys_data_key(m1, "", a) == -1,
	    "data_key: empty id refused");
	tally_check(keys_data_key(m1, NULL, a) == -1,
	    "data_key: NULL id refused");
}

/*
 * keys_tt_master: a session's time travel master, pinned by a known
 * answer as the data key is; its own per directory and per world, and
 * never a data key of the same name.
 */
/*
 * A session's directory in the store's tt/: keyed by the world's master,
 * so the decoy, which sees the store's names, learns no session; one name
 * per world and session; hex only.
 */
static void
test_tt_dir(void)
{
	static const char	kat[] = "2c1da81c552fb16d0d7886451d7ad95f";
	uint8_t			m1[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
	char			a[KEYS_TT_DIR_LEN + 1], b[KEYS_TT_DIR_LEN + 1];
	char			longid[KEYS_DATA_ID_MAX + 2];
	uint8_t			tm[KEYS_MASTER_LEN];
	size_t			i;
	int			hex = 1;

	memset(m1, 0x11, sizeof(m1));
	memset(m2, 0x22, sizeof(m2));
	tally_check(keys_tt_dir(m1, "marco", a) == 0 && strcmp(a, kat) == 0,
	    "tt_dir: matches the known-answer vector");
	for (i = 0; a[i] != '\0'; i++)
		hex = hex && strchr("0123456789abcdef", a[i]) != NULL;
	tally_check(strlen(a) == KEYS_TT_DIR_LEN && hex && strstr(a, "marco") ==
	    NULL, "tt_dir: KEYS_TT_DIR_LEN hex, the session not in it");
	tally_check(keys_tt_dir(m1, "marco", b) == 0 && strcmp(a, b) == 0,
	    "tt_dir: one session, one name, every time");
	tally_check(keys_tt_dir(m1, "marcob", b) == 0 && strcmp(a, b) != 0,
	    "tt_dir: another session's differs");
	tally_check(keys_tt_dir(m2, "marco", b) == 0 && strcmp(a, b) != 0,
	    "tt_dir: one session name in another world differs");
	tally_check(keys_tt_master(m1, "marco", tm) == 0 &&
	    memcmp(a, tm, sizeof(tm) < sizeof(a) ? sizeof(tm) : sizeof(a)) != 0,
	    "tt_dir: not the tt master of the same name");
	memset(longid, 'x', KEYS_DATA_ID_MAX + 1);
	longid[KEYS_DATA_ID_MAX + 1] = '\0';
	tally_check(keys_tt_dir(m1, "", a) == -1 && a[0] == '\0' &&
	    keys_tt_dir(m1, NULL, a) == -1 && a[0] == '\0' &&
	    keys_tt_dir(m1, longid, a) == -1 && a[0] == '\0' &&
	    keys_tt_dir(m1, "a/b", a) == -1 && a[0] == '\0',
	    "tt_dir: an empty, NULL, over-long or '/' name refused, out \"\"");
}

static void
test_tt_master(void)
{
	static const uint8_t	kat[KEYS_MASTER_LEN] = {
		    0x8d,0x94,0x18,0x85,0x4c,0x38,0xa5,0xce,
		    0x2b,0x88,0x7f,0xb7,0xaf,0xca,0x69,0x3c,
		    0x15,0xa9,0x7b,0x6c,0x4c,0x25,0x4d,0xd2,
		    0xfa,0x8d,0x98,0xbd,0x56,0x16,0x2b,0x03
	};
	static const char	dir[] = "marco.0123456789abcdef0123456789abcdef";
	uint8_t			m1[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
	uint8_t			a[KEYS_MASTER_LEN], b[KEYS_MASTER_LEN];
	uint8_t			dk[KEYS_DATA_KEY_LEN];
	char			longid[KEYS_DATA_ID_MAX + 2];

	memset(m1, 0x11, sizeof(m1));
	memset(m2, 0x22, sizeof(m2));
	tally_check(keys_tt_master(m1, dir, a) == 0 && eq(a, kat, sizeof(a)),
	    "tt_master: matches the known-answer vector");
	tally_check(keys_tt_master(m1, "marco.0123456789abcdef0123456789abcdee",
	    b) == 0 && !eq(a, b, sizeof(a)),
	    "tt_master: another session's directory differs");
	tally_check(keys_tt_master(m2, dir, b) == 0 && !eq(a, b, sizeof(a)),
	    "tt_master: another world's master differs");
	tally_check(keys_data_key(m1, dir, dk) == 0 && !eq(a, dk, sizeof(a)),
	    "tt_master: not the data key of the same name");
	memset(longid, 'x', KEYS_DATA_ID_MAX + 1);
	longid[KEYS_DATA_ID_MAX + 1] = '\0';
	tally_check(keys_tt_master(m1, "", a) == -1 &&
	    keys_tt_master(m1, NULL, a) == -1 &&
	    keys_tt_master(m1, longid, a) == -1,
	    "tt_master: an empty, NULL or over-long directory refused");
}

/*
 * keys_screen_hash / keys_screen_verify (screen unlock): the hash must
 * accept the right password, reject a wrong one, differ per-master and
 * per-password, and never alias the data_key (domain separation).
 */
static void
test_screen_hash(void)
{
	uint8_t	m1[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
	uint8_t	h1[KEYS_SCREEN_HASH_LEN], h2[KEYS_SCREEN_HASH_LEN];
	uint8_t	dk[KEYS_DATA_KEY_LEN];
	char	longpass[KEYS_SCREEN_PASS_MAX + 2];

	memset(m1, 0x11, sizeof(m1));
	memset(m2, 0x22, sizeof(m2));

	tally_check(keys_screen_hash(m1, "correct horse", h1) == 0,
	    "screen_hash: derives a hash");
	tally_check(keys_screen_verify(m1, "correct horse", h1) == 0,
	    "screen_verify: right password matches");
	tally_check(keys_screen_verify(m1, "correct hors", h1) != 0,
	    "screen_verify: wrong password (off by one) rejected");
	tally_check(keys_screen_verify(m1, "", h1) != 0,
	    "screen_verify: empty password rejected");
	tally_check(keys_screen_verify(m2, "correct horse", h1) != 0,
	    "screen_verify: right password, wrong master rejected");

	/* Per-master and per-password separation. */
	tally_check(keys_screen_hash(m2, "correct horse", h2) == 0 &&
	    !eq(h1, h2, sizeof(h1)), "screen_hash: differs per master");
	tally_check(keys_screen_hash(m1, "other", h2) == 0 && !eq(h1, h2,
	    sizeof(h1)),
	    "screen_hash: differs per password");

	/* Domain separation: not the data_key's first 32 bytes for a like id. */
	tally_check(keys_data_key(m1, "correct horse", dk) == 0 &&
	    !eq(h1, dk, KEYS_SCREEN_HASH_LEN),
	    "screen_hash: domain-separated from data_key");

	/* Bounds: exactly MAX succeeds, one over is refused; NULL refused. */
	memset(longpass, 'x', KEYS_SCREEN_PASS_MAX);
	longpass[KEYS_SCREEN_PASS_MAX] = '\0';
	tally_check(keys_screen_hash(m1, longpass, h1) == 0,
	    "screen_hash: max-length password accepted");
	memset(longpass, 'x', KEYS_SCREEN_PASS_MAX + 1);
	longpass[KEYS_SCREEN_PASS_MAX + 1] = '\0';
	tally_check(keys_screen_hash(m1, longpass, h1) == -1,
	    "screen_hash: over-long password refused");
	tally_check(keys_screen_hash(m1, NULL, h1) == -1,
	    "screen_hash: NULL password refused");
}

/*
 * keys_handoff_build / keys_handoff_parse (stub->dom0 handoff):
 * a built blob round-trips, with a home key and without one; a bad
 * magic/version/length/flag is refused and leaves every output zeroed.
 */
static void
test_handoff(void)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN], home[KEYS_HOME_KEY_LEN];
	uint8_t	mo[KEYS_MASTER_LEN], so[KEYS_SCREEN_HASH_LEN];
	uint8_t	dko[KEYS_DISK_KEY_LEN], hko[KEYS_HOME_KEY_LEN];
	uint8_t	blob[KEYS_HANDOFF_LEN];
	uint8_t	zero[KEYS_HOME_KEY_LEN];
	int	hh;

	memset(master, 0xab, sizeof(master));
	memset(screen, 0xcd, sizeof(screen));
	memset(disk, 0xef, sizeof(disk));
	memset(home, 0x7a, sizeof(home));
	memset(zero, 0, sizeof(zero));

	tally_check(KEYS_HANDOFF_LEN == 12 + 32 + 32 + 64 + 64,
	    "handoff: v3 is magic+version+flags+master+hash+disk+home key");
	tally_check(keys_handoff_build(master, screen, disk, home, blob) == 0,
	    "handoff: build with a home key");
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    &hh) == 0 && hh == 1 && eq(mo, master, sizeof(mo)) &&
	    eq(so, screen, sizeof(so)) && eq(dko, disk, sizeof(dko)) &&
	    eq(hko, home, sizeof(hko)),
	    "handoff: round-trips master + screen hash + disk + home key");

	/* No home: the flag is clear, the field zero, the length the same. */
	tally_check(keys_handoff_build(master, screen, disk, NULL, blob) == 0,
	    "handoff: build with no home key");
	tally_check(blob[8] == 0 &&
	    eq(blob + KEYS_HANDOFF_LEN - KEYS_HOME_KEY_LEN,
	    zero, KEYS_HOME_KEY_LEN), "handoff: no home key is flag 0, zero");
	memset(hko, 0x55, sizeof(hko));
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    &hh) == 0 && hh == 0 && eq(hko, zero, sizeof(hko)) &&
	    eq(dko, disk, sizeof(dko)),
	    "handoff: no home key parses to have_home 0, zeroed");

	/*
	 * The layout, independent of the code that makes it: the v3 bytes
	 * written out by hand, then compared with what build makes and fed to
	 * parse.  A layout build and parse both got wrong fails here.
	 */
	{
		uint8_t	want[KEYS_HANDOFF_LEN];

		memcpy(want, "SWMB", 4);			/* magic LE */
		want[4] = 3; want[5] = 0; want[6] = 0; want[7] = 0;
		want[8] = 1; want[9] = 0; want[10] = 0; want[11] = 0;
		memset(want + 12, 0xab, 32);			/* master */
		memset(want + 44, 0xcd, 32);			/* screen */
		memset(want + 76, 0xef, 64);			/* disk */
		memset(want + 140, 0x7a, 64);			/* home */
		tally_check(keys_handoff_build(master, screen, disk, home,
		    blob) == 0 &&
		    eq(blob, want, sizeof(want)),
		    "handoff: the v3 bytes as written out by hand");
		want[8] = 0;
		memset(want + 140, 0, 64);
		tally_check(keys_handoff_build(master, screen, disk, NULL,
		    blob) == 0 &&
		    eq(blob, want, sizeof(want)),
		    "handoff: no home is flags 0 and a zero field, by hand");
		/* A flag in the word's top byte: refused, not read as byte 8. */
		want[8] = 1;
		memset(want + 140, 0x7a, 64);
		want[11] = 0x80;
		tally_check(keys_handoff_parse(want, sizeof(want), mo, so, dko,
		    hko,
		    &hh) == -1 && hh == 0, "handoff: a flag in byte 11 is refused");
		/* A clear flag over a key: refused, not silently dropped. */
		want[11] = 0;
		want[8] = 0;
		tally_check(keys_handoff_parse(want, sizeof(want), mo, so, dko,
		    hko,
		    &hh) == -1 && eq(hko, zero, sizeof(hko)),
		    "handoff: an unflagged home key is refused");
		explicit_bzero(want, sizeof(want));
	}

	tally_check(keys_handoff_build(master, screen, disk, home, blob) == 0,
	    "handoff: rebuild with a home key");
	/* Short/long length refused, every output zeroed. */
	tally_check(keys_handoff_parse(blob, sizeof(blob) - 1, mo, so, dko, hko,
	    &hh) == -1 && hh == 0 && eq(mo, zero, sizeof(mo)) &&
	    eq(so, zero, sizeof(so)) && eq(dko, zero, sizeof(dko)) &&
	    eq(hko, zero, sizeof(hko)),
	    "handoff: short blob refused + all zeroed");

	/* Bad magic refused. */
	blob[0] ^= 0xff;
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    &hh) == -1 && eq(mo, zero, sizeof(mo)) &&
	    eq(hko, zero, sizeof(hko)), "handoff: bad magic refused + zeroed");
	blob[0] ^= 0xff;

	/* Bad version refused -- a v2 (no flags, no home key) included. */
	blob[4] ^= 0xff;
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    &hh) == -1, "handoff: bad version refused");
	blob[4] ^= 0xff;
	blob[4] = 2;
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    &hh) == -1 && eq(dko, zero, sizeof(dko)),
	    "handoff: a v2 handoff is refused");
	blob[4] = (uint8_t)KEYS_HANDOFF_VERSION;

	/* A flag this version does not know is refused, not ignored. */
	blob[8] |= 0x2;
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    &hh) == -1 && hh == 0 && eq(hko, zero, sizeof(hko)),
	    "handoff: an unknown flag is refused + zeroed");
	blob[8] &= ~0x2;

	/* NULL args refused. */
	tally_check(keys_handoff_parse(NULL, sizeof(blob), mo, so, dko, hko,
	    &hh) == -1, "handoff: NULL buf refused");
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, NULL, hko,
	    &hh) == -1 && eq(mo, zero, sizeof(mo)) &&
	    eq(hko, zero, sizeof(hko)), "handoff: NULL disk out refused + zeroed");
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, NULL,
	    &hh) == -1 && eq(dko, zero, sizeof(dko)),
	    "handoff: NULL home out refused + zeroed");
	tally_check(keys_handoff_parse(blob, sizeof(blob), mo, so, dko, hko,
	    NULL) == -1 && eq(mo, zero, sizeof(mo)),
	    "handoff: NULL have_home refused + zeroed");
	tally_check(keys_handoff_build(master, screen, NULL, home, blob) == -1,
	    "handoff: NULL disk key refused");
	tally_check(keys_handoff_build(master, screen, disk, home, NULL) == -1,
	    "handoff: NULL out refused");
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(hko, sizeof(hko));
}

/* A little-endian 32-bit length frame, as keys_config_build writes it. */
static size_t
le32_at(const uint8_t *p)
{
	return ((size_t)p[0] | (size_t)p[1] << 8 | (size_t)p[2] << 16 |
	    (size_t)p[3] << 24);
}

/* One newc header field (8 hex digits at off) as a number, -1 if not hex. */
static long
cpio_field(const uint8_t *hdr, size_t off)
{
	long	v = 0;
	size_t	i;

	for (i = 0; i < 8; i++) {
		int	c = hdr[off + i];

		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= c - '0';
		else if (c >= 'A' && c <= 'F')
			v |= c - 'A' + 10;
		else
			return (-1);
	}
	return (v);
}

/*
 * keys_handoff_cpio: the handoff as an appended initrd.  The exact bytes
 * are pinned: a newc file entry (0400 root, nlink 1), the payload, and the
 * trailer, each 4-byte aligned.  The fields are then decoded one by one.
 */
static void
test_handoff_cpio(void)
{
	/* The file entry: 110-byte header, "swm-handoff" + NUL, 2 pad. */
	static const char	file_hdr[] = "070701"
	    "00000001"	/* ino */
	    "00008100"	/* mode: S_IFREG | 0400 */
	    "00000000"	/* uid */
	    "00000000"	/* gid */
	    "00000001"	/* nlink */
	    "00000000"	/* mtime */
	    "000000CC"	/* filesize: 204 */
	    "00000000" "00000000" "00000000" "00000000"	/* devs */
	    "0000000C"	/* namesize: 12 */
	    "00000000"	/* check */
	    "swm-handoff";
	/* The trailer: 110-byte header, "TRAILER!!!" + NUL, 3 pad. */
	static const char	trl_hdr[] = "070701"
	    "00000000" "00000000" "00000000" "00000000"
	    "00000001"	/* nlink */
	    "00000000" "00000000"
	    "00000000" "00000000" "00000000" "00000000"
	    "0000000B"	/* namesize: 11 */
	    "00000000"
	    "TRAILER!!!";
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN], payload[KEYS_HANDOFF_LEN];
	uint8_t	home[KEYS_HOME_KEY_LEN];
	uint8_t	want[452], got[KEYS_HANDOFF_CPIO_LEN + 1];
	uint8_t	mo[KEYS_MASTER_LEN], so[KEYS_SCREEN_HASH_LEN];
	uint8_t	dko[KEYS_DISK_KEY_LEN], hko[KEYS_HOME_KEY_LEN];
	size_t	i;
	int	hh;

	for (i = 0; i < sizeof(master); i++)
		master[i] = (uint8_t)(0x10 + i);
	memset(screen, 0x5c, sizeof(screen));
	memset(disk, 0xd1, sizeof(disk));
	memset(home, 0x4e, sizeof(home));

	tally_check(KEYS_HANDOFF_CPIO_LEN == 452,
	    "cpio: 124 (entry) + 204 (payload) + 124 (trailer) bytes");
	tally_check(KEYS_HANDOFF_CPIO_LEN % 4 == 0, "cpio: total is 4-aligned");
	tally_check(strcmp(KEYS_HANDOFF_PATH, "/swm-handoff") == 0,
	    "cpio: the file lands at /swm-handoff");

	memset(want, 0, sizeof(want));
	memcpy(want, file_hdr, sizeof(file_hdr));	/* incl. name NUL */
	tally_check(sizeof(file_hdr) == 122,
	    "cpio: entry header + name is 122");
	tally_check(keys_handoff_build(master, screen, disk, home,
	    payload) == 0,
	    "cpio: payload built");
	memcpy(want + 124, payload, sizeof(payload));
	memcpy(want + 328, trl_hdr, sizeof(trl_hdr));
	tally_check(sizeof(trl_hdr) == 121,
	    "cpio: trailer header + name is 121");

	memset(got, 0xee, sizeof(got));
	tally_check(keys_handoff_cpio(master, screen, disk, home, got) == 0,
	    "cpio: built");
	tally_check(eq(got, want, sizeof(want)), "cpio: exact bytes");
	tally_check(got[KEYS_HANDOFF_CPIO_LEN] == 0xee,
	    "cpio: writes no byte past KEYS_HANDOFF_CPIO_LEN");

	/* Decode the file entry as the kernel does. */
	tally_check(memcmp(got, "070701", 6) == 0, "cpio: newc magic");
	tally_check(cpio_field(got, 6) == 1 && cpio_field(got, 30) == 0 &&
	    cpio_field(got, 38) == 1,
	    "cpio: ino 1, gid 0, nlink 1 (no hard-link merge)");
	tally_check(cpio_field(got, 14) == 0100400, "cpio: mode 0100400");
	tally_check(cpio_field(got, 22) == 0, "cpio: uid 0");
	tally_check(cpio_field(got, 54) == KEYS_HANDOFF_LEN,
	    "cpio: filesize is the payload size");
	tally_check(cpio_field(got, 94) == (long)sizeof(KEYS_HANDOFF_FILE),
	    "cpio: namesize counts the NUL");
	tally_check(got[121] == '\0' && got[122] == 0 && got[123] == 0,
	    "cpio: name NUL + zero pad to 124");
	tally_check(keys_handoff_parse(got + 124, KEYS_HANDOFF_LEN, mo, so,
	    dko, hko, &hh) == 0 && hh == 1 && eq(mo, master, sizeof(mo)) &&
	    eq(so, screen, sizeof(so)) && eq(dko, disk, sizeof(dko)) &&
	    eq(hko, home, sizeof(hko)),
	    "cpio: the file data parses back to the four secrets");
	tally_check(memcmp(got + 328, "070701", 6) == 0 &&
	    cpio_field(got + 328, 54) == 0 &&
	    memcmp(got + 328 + 110, "TRAILER!!!", 11) == 0,
	    "cpio: trailer entry, empty, named TRAILER!!!");
	tally_check(got[449] == 0 && got[450] == 0 && got[451] == 0,
	    "cpio: trailer zero-padded to the end");

	/* NULL arguments: refused, out untouched. */
	memset(got, 0xee, sizeof(got));
	tally_check(keys_handoff_cpio(NULL, screen, disk, home, got) == -1 &&
	    keys_handoff_cpio(master, NULL, disk, home, got) == -1 &&
	    keys_handoff_cpio(master, screen, NULL, home, got) == -1 &&
	    keys_handoff_cpio(master, screen, disk, home, NULL) == -1 &&
	    got[0] == 0xee && got[200] == 0xee,
	    "cpio: NULL arguments refused, out untouched");
	explicit_bzero(got, sizeof(got));
	explicit_bzero(want, sizeof(want));
	explicit_bzero(payload, sizeof(payload));
	explicit_bzero(hko, sizeof(hko));
}

/*
 * keys_rootkey_cpio: byol's root key as an appended initrd, the file
 * dracut's rd.luks.key=/swm-root.key:/ reads.  A newc file entry (0400
 * root), the 64-byte key, the trailer, each 4-aligned: 124 + 64 + 124.
 */
static void
test_rootkey_cpio(void)
{
	uint8_t	disk[KEYS_DISK_KEY_LEN], got[KEYS_ROOTKEY_CPIO_LEN + 1];
	size_t	i;

	for (i = 0; i < sizeof(disk); i++)
		disk[i] = (uint8_t)(0xa0 + i);
	tally_check(KEYS_ROOTKEY_CPIO_LEN == 312 &&
	    strcmp(KEYS_ROOTKEY_PATH, "/swm-root.key") == 0,
	    "rootkey cpio: 124 + 64 + 124 bytes, at /swm-root.key");
	memset(got, 0xee, sizeof(got));
	tally_check(keys_rootkey_cpio(disk, got) == 0 &&
	    got[KEYS_ROOTKEY_CPIO_LEN] == 0xee,
	    "rootkey cpio: built, no byte past its length");
	tally_check(memcmp(got, "070701", 6) == 0 &&
	    cpio_field(got, 6) == 1 && cpio_field(got, 14) == 0100400 &&
	    cpio_field(got, 22) == 0 && cpio_field(got, 30) == 0 &&
	    cpio_field(got, 38) == 1 &&
	    cpio_field(got, 54) == KEYS_DISK_KEY_LEN &&
	    cpio_field(got, 94) == (long)sizeof(KEYS_ROOTKEY_FILE) &&
	    memcmp(got + 110, "swm-root.key", 13) == 0 && got[123] == 0,
	    "rootkey cpio: one regular file, 0400 root, its name and size");
	tally_check(eq(got + 124, disk, sizeof(disk)),
	    "rootkey cpio: the file's data is the key");
	tally_check(memcmp(got + 188, "070701", 6) == 0 &&
	    cpio_field(got + 188, 54) == 0 &&
	    memcmp(got + 188 + 110, "TRAILER!!!", 11) == 0 &&
	    got[309] == 0 && got[310] == 0 && got[311] == 0,
	    "rootkey cpio: the trailer, zero-padded to the end");
	memset(got, 0xee, sizeof(got));
	tally_check(keys_rootkey_cpio(NULL, got) == -1 &&
	    keys_rootkey_cpio(disk, NULL) == -1 && got[0] == 0xee,
	    "rootkey cpio: NULL arguments refused, out untouched");
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(got, sizeof(got));
}

/*
 * A world's config (KEYS_BLOB_CONFIG): its name, per username like the boot
 * blob; the plaintext codec, four le32-framed fields, each checked -- the
 * three files, and the boot image's header digest, exactly its length,
 * binary; and the archive the stub builds from it, three fixed files and
 * never the digest.  The name KATs were
 * computed outside this code: sha512sum over 0x11*32 ||
 * "swm-config-blob-name" || le64(len) || user, first 8 bytes.
 */
static void
test_config(void)
{
	/* The dom0.conf entry: 110-byte header, its path + NUL, 2 pad. */
	static const char	conf_hdr[] = "070701"
	    "00000004"	/* ino */
	    "000081A4"	/* mode: S_IFREG | 0644 */
	    "00000000"	/* uid */
	    "00000000"	/* gid */
	    "00000001"	/* nlink */
	    "00000000"	/* mtime */
	    "00000006"	/* filesize: 6 */
	    "00000000" "00000000" "00000000" "00000000"	/* devs */
	    "00000018"	/* namesize: 24 */
	    "00000000"	/* check */
	    "etc/scrotwmos/dom0.conf";
	/* The three files; the boot field follows, framed the same way. */
	static const uint8_t	want_pt[] = {
		6, 0, 0, 0, 'a', ' ', '=', ' ', '1', '\n',
		2, 0, 0, 0, 'x', '\n',
		2, 0, 0, 0, 'w', '1'
	};
	uint8_t			 bdg[KEYS_CONFIG_BOOT_LEN];
	struct keys_config	 c, back;
	uint8_t			 master[KEYS_MASTER_LEN];
	char			 na[KEYS_BLOB_NAME_LEN + 1];
	char			 nb[KEYS_BLOB_NAME_LEN + 1];
	char			 boot[KEYS_BLOB_NAME_LEN + 1];
	uint8_t			*pt, *big, *arc, *env, *opened;
	uint8_t			 host[KEYS_CONFIG_HOST_MAX + 1];
	size_t			 n, len, off, i;

	memset(master, 0x11, sizeof(master));
	tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, "marco",
	    na) == 0 &&
	    strcmp(na, "e327346d51bd2756") == 0, "world config: name KAT (marco)");
	tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, "marcob",
	    nb) == 0 &&
	    strcmp(nb, "b52bec91a78136f8") == 0, "world config: name KAT (marcob)");
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, "marco",
	    boot) == 0 &&
	    strcmp(boot, na) != 0, "world config: not the slot's boot name");
	tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, NULL, nb) == -1 &&
	    nb[0] == '\0', "world config: a NULL user is refused");

	/* A held GPU's record and note: named by its identity and world. */
	{
		static const char	ida[] = "0000:01:00.0 10de:28b8 1458:4108";
		static const char	idb[] = "0000:02:00.0 10de:28b8 1458:4108";
		uint8_t			other[KEYS_MASTER_LEN];
		char			ga[KEYS_BLOB_NAME_LEN + 1];
		char			gb[KEYS_BLOB_NAME_LEN + 1];
		char			gn[KEYS_BLOB_NAME_LEN + 1];
		char			lng[KEYS_WORLD_USER_MAX + 2];

		memset(other, 0x22, sizeof(other));
		tally_check(keys_blob_name(master, KEYS_BLOB_GPU, ida,
		    ga) == 0 &&
		    keys_blob_name(master, KEYS_BLOB_GPU, idb, gb) == 0 &&
		    strcmp(ga, gb) != 0, "gpu record: two GPUs, two names");
		tally_check(keys_blob_name(other, KEYS_BLOB_GPU, ida,
		    gb) == 0 &&
		    strcmp(ga, gb) != 0, "gpu record: two worlds, two names");
		tally_check(keys_blob_name(master, KEYS_BLOB_GPU_NOTE, ida,
		    gn) ==
		    0 && strcmp(ga, gn) != 0 &&
		    keys_blob_name(master, KEYS_BLOB_CONFIG, ida, gb) == 0 &&
		    strcmp(ga, gb) != 0, "gpu record: not its note's, nor a "
		    "config's of that user");
		tally_check(keys_blob_name(other, KEYS_BLOB_GPU_NOTE, ida,
		    gb) == 0 &&
		    strcmp(gn, gb) != 0 &&
		    keys_blob_name(master, KEYS_BLOB_GPU_NOTE, idb, gb) == 0 &&
		    strcmp(gn, gb) != 0, "gpu note: two worlds, two GPUs, four "
		    "names");
		memset(lng, 'a', sizeof(lng) - 1);
		lng[sizeof(lng) - 1] = '\0';
		tally_check(keys_blob_name(master, KEYS_BLOB_GPU, lng,
		    gb) == -1 &&
		    gb[0] == '\0' && keys_blob_name(master, KEYS_BLOB_GPU, NULL,
		    gb) == -1, "gpu record: an identity of 64 bytes, or none, "
		    "refused");
	}

	/* A home's point: an image's length, by home and hour, no other's. */
	{
		static const char	lab[] =
					    "0123456789abcdef0123456789abcdef";
		uint8_t			other[KEYS_MASTER_LEN];
		char			pa[KEYS_POINT_NAME_LEN + 1];
		char			pb[KEYS_POINT_NAME_LEN + 1];
		char			bn[KEYS_BLOB_NAME_LEN + 1];
		char			lng[KEYS_WORLD_USER_MAX];
		size_t			k;
		int			hex = 1;

		memset(other, 0x22, sizeof(other));
		tally_check(keys_point_name(master, lab, "20261023T14Z",
		    pa) == 0 &&
		    strlen(pa) == KEYS_POINT_NAME_LEN &&
		    keys_point_name(master, lab, "20261023T14Z", pb) == 0 &&
		    strcmp(pa, pb) == 0, "point: 32 hex, the same again");
		for (k = 0; k < strlen(pa); k++)
			hex = hex && strchr("0123456789abcdef", pa[k]) != NULL;
		tally_check(hex, "point: the name is lower-case hex");
		tally_check(keys_point_name(master, lab, "20261023T15Z",
		    pb) == 0 &&
		    strcmp(pa, pb) != 0, "point: two hours, two names");
		tally_check(keys_point_name(master,
		    "0123456789abcdef0123456789abcdee", "20261023T14Z", pb) ==
		    0 && strcmp(pa, pb) != 0,
		    "point: two homes, two names");
		tally_check(keys_point_name(other, lab, "20261023T14Z",
		    pb) == 0 &&
		    strcmp(pa, pb) != 0, "point: two worlds, two names");
		tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, lab,
		    bn) == 0 &&
		    strncmp(pa, bn, KEYS_BLOB_NAME_LEN) != 0,
		    "point: not a blob's name of the same input");
		/* 51, a space and 12: 64.  Then 50: 63, the most. */
		memset(lng, 'a', sizeof(lng) - 1);
		lng[KEYS_WORLD_USER_MAX - 12] = '\0';
		tally_check(keys_point_name(master, lng, "20261023T14Z",
		    pb) == -1 &&
		    pb[0] == '\0', "point: a label and hour past 63 refused");
		lng[KEYS_WORLD_USER_MAX - 13] = '\0';
		tally_check(keys_point_name(master, lng, "20261023T14Z",
		    pb) == 0,
		    "point: a label and hour of 63 taken");
		tally_check(keys_point_name(master, "a b", "20261023T14Z",
		    pb) ==
		    -1 &&
		    keys_point_name(master, "", "20261023T14Z", pb) == -1 &&
		    keys_point_name(master, lab, "", pb) == -1 &&
		    keys_point_name(master, NULL, "20261023T14Z", pb) == -1,
		    "point: a space, an empty or a missing part refused");
	}

	if ((pt = malloc(KEYS_CONFIG_MAX + 1)) == NULL ||
	    (big = calloc(1, KEYS_CONFIG_CONF_MAX + 1)) == NULL ||
	    (arc = malloc(KEYS_CONFIG_CPIO_MAX + 1)) == NULL ||
	    (env = malloc(KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD)) == NULL) {
		tally_check(0, "world config: malloc");
		return;
	}

	/* The plaintext: exact bytes, and back. */
	memset(&c, 0, sizeof(c));
	c.f[KEYS_CONFIG_CONF] = (const uint8_t *)"a = 1\n";
	c.len[KEYS_CONFIG_CONF] = 6;
	c.f[KEYS_CONFIG_FSTAB] = (const uint8_t *)"x\n";
	c.len[KEYS_CONFIG_FSTAB] = 2;
	c.f[KEYS_CONFIG_HOST] = (const uint8_t *)"w1";
	c.len[KEYS_CONFIG_HOST] = 2;
	/* A digest is binary: byte 0 is a NUL, which the field takes. */
	for (i = 0; i < sizeof(bdg); i++)
		bdg[i] = (uint8_t)i;
	c.f[KEYS_CONFIG_BOOT] = bdg;
	c.len[KEYS_CONFIG_BOOT] = sizeof(bdg);
	memset(pt, 0xee, KEYS_CONFIG_MAX + 1);
	n = keys_config_build(&c, pt, KEYS_CONFIG_MAX);
	tally_check(n == sizeof(want_pt) + 4 + sizeof(bdg) &&
	    eq(pt, want_pt, sizeof(want_pt)) &&
	    le32_at(pt + sizeof(want_pt)) == sizeof(bdg) &&
	    eq(pt + sizeof(want_pt) + 4, bdg, sizeof(bdg)) && pt[n] == 0xee,
	    "world config: plaintext exact bytes, the boot digest last, none "
	    "past the end");
	tally_check(keys_config_build(&c, pt, n - 1) == 0,
	    "world config: a short out is refused");
	tally_check(keys_config_parse(pt, n, &back) == 0 &&
	    back.len[KEYS_CONFIG_CONF] == 6 &&
	    eq(back.f[KEYS_CONFIG_CONF], c.f[KEYS_CONFIG_CONF], 6) && back.len[KEYS_CONFIG_FSTAB] == 2 &&
	    eq(back.f[KEYS_CONFIG_FSTAB], c.f[KEYS_CONFIG_FSTAB], 2) && back.len[KEYS_CONFIG_HOST] == 2 &&
	    eq(back.f[KEYS_CONFIG_HOST], c.f[KEYS_CONFIG_HOST], 2) &&
	    back.len[KEYS_CONFIG_BOOT] == sizeof(bdg) &&
	    eq(back.f[KEYS_CONFIG_BOOT], bdg, sizeof(bdg)),
	    "world config: parses back field by field");

	/* The parser: every frame error refused, the fields emptied. */
	tally_check(keys_config_parse(pt, n - 1, &back) == -1 &&
	    back.f[KEYS_CONFIG_CONF] == NULL &&
	    back.len[KEYS_CONFIG_HOST] == 0, "world config: a truncated plaintext is refused");
	pt[n] = 0;
	tally_check(keys_config_parse(pt, n + 1, &back) == -1,
	    "world config: a trailing byte is refused");
	for (off = 0; off < n; off += 4 + le32_at(pt + off)) {
		(void)keys_config_build(&c, pt, KEYS_CONFIG_MAX);
		i = le32_at(pt + off);
		pt[off] = (uint8_t)(n - off - 4 + 1);
		pt[off + 1] = pt[off + 2] = pt[off + 3] = 0;
		tally_check(keys_config_parse(pt, n, &back) == -1,
		    "world config: a field length one past the end is refused");
		pt[off] = pt[off + 1] = pt[off + 2] = pt[off + 3] = 0xff;
		tally_check(keys_config_parse(pt, n, &back) == -1,
		    "world config: a field length of 2^32-1 is refused");
		pt[off] = (uint8_t)i;
		pt[off + 1] = pt[off + 2] = pt[off + 3] = 0;
	}
	(void)keys_config_build(&c, pt, KEYS_CONFIG_MAX);
	pt[4] = '\0';
	tally_check(keys_config_parse(pt, n, &back) == -1,
	    "world config: a NUL in dom0.conf is refused");
	(void)keys_config_build(&c, pt, KEYS_CONFIG_MAX);
	pt[sizeof(want_pt) - 1] = '/';	/* the hostname's last byte */
	tally_check(keys_config_parse(pt, n, &back) == -1,
	    "world config: a '/' in the hostname is refused");
	tally_check(keys_config_parse(pt, 0, &back) == -1 &&
	    keys_config_parse(NULL, n, &back) == -1 &&
	    keys_config_parse(pt, n, NULL) == -1,
	    "world config: empty and NULL input refused");

	/* The field rules, at build. */
	back = c;
	back.len[KEYS_CONFIG_HOST] = 0;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: an empty hostname is refused");
	back.f[KEYS_CONFIG_HOST] = (const uint8_t *)"-w";
	back.len[KEYS_CONFIG_HOST] = 2;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a hostname starting '-' is refused");
	back.f[KEYS_CONFIG_HOST] = (const uint8_t *)"w1\n";
	back.len[KEYS_CONFIG_HOST] = 3;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a newline in the hostname is refused");
	memset(host, 'h', sizeof(host));
	back.f[KEYS_CONFIG_HOST] = host;
	back.len[KEYS_CONFIG_HOST] = KEYS_CONFIG_HOST_MAX;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) != 0,
	    "world config: a KEYS_CONFIG_HOST_MAX hostname is taken");
	back.len[KEYS_CONFIG_HOST] = KEYS_CONFIG_HOST_MAX + 1;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: an over-long hostname is refused");
	back = c;
	memset(big, 'c', KEYS_CONFIG_CONF_MAX + 1);
	back.f[KEYS_CONFIG_CONF] = big;
	back.len[KEYS_CONFIG_CONF] = KEYS_CONFIG_CONF_MAX + 1;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: an over-long dom0.conf is refused");
	back.len[KEYS_CONFIG_CONF] = 0;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: an empty dom0.conf is refused");
	back = c;
	back.len[KEYS_CONFIG_FSTAB] = 0;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) ==
	    4 * 4 + 6 + 2 + KEYS_CONFIG_BOOT_LEN,
	    "world config: an empty fstab is a field of its own");

	/* The boot field: exactly its length, never absent. */
	back = c;
	back.len[KEYS_CONFIG_BOOT] = KEYS_CONFIG_BOOT_LEN - 1;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a boot digest one short is refused");
	back.len[KEYS_CONFIG_BOOT] = KEYS_CONFIG_BOOT_LEN + 1;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a boot digest one long is refused");
	back.len[KEYS_CONFIG_BOOT] = 0;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: no boot digest is refused");
	back.f[KEYS_CONFIG_BOOT] = NULL;
	back.len[KEYS_CONFIG_BOOT] = KEYS_CONFIG_BOOT_LEN;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a boot digest with a length and no bytes is "
	    "refused");
	tally_check(keys_config_build(NULL, pt, KEYS_CONFIG_MAX) == 0 &&
	    keys_config_build(&c, NULL, KEYS_CONFIG_MAX) == 0,
	    "world config: NULL arguments refused");

	/* The fstab: its own cap, and no NUL, like dom0.conf. */
	back = c;
	memset(big, 'f', KEYS_CONFIG_FSTAB_MAX + 1);
	back.f[KEYS_CONFIG_FSTAB] = big;
	back.len[KEYS_CONFIG_FSTAB] = KEYS_CONFIG_FSTAB_MAX;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) != 0,
	    "world config: a KEYS_CONFIG_FSTAB_MAX fstab is taken");
	back.len[KEYS_CONFIG_FSTAB] = KEYS_CONFIG_FSTAB_MAX + 1;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: an over-long fstab is refused");
	back.f[KEYS_CONFIG_FSTAB] = (const uint8_t *)"a\0b";
	back.len[KEYS_CONFIG_FSTAB] = 3;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a NUL in the fstab is refused");
	back = c;
	back.f[KEYS_CONFIG_FSTAB] = NULL;
	back.len[KEYS_CONFIG_FSTAB] = 2;
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0,
	    "world config: a field with a length and no bytes is refused");

	/* The hostname: dotted labels, a '-' inside one, never at its edge. */
	{
		static const char *const good[] = { "ab.b-2.c", "x", "a-b" };
		static const char *const bad[] = { "a.", ".a", "a..b", "a-", "a_b",
		    "a.-b", "a-.b" };
		size_t	g;

		back = c;
		for (g = 0, i = 1; g < sizeof(good) / sizeof(good[0]); g++) {
			back.f[KEYS_CONFIG_HOST] = (const uint8_t *)good[g];
			back.len[KEYS_CONFIG_HOST] = strlen(good[g]);
			if (keys_config_build(&back, pt, KEYS_CONFIG_MAX) == 0)
				i = 0;
		}
		tally_check(i == 1,
		    "world config: dotted and dashed hostnames are "
		    "taken");
		for (g = 0, i = 1; g < sizeof(bad) / sizeof(bad[0]); g++) {
			back.f[KEYS_CONFIG_HOST] = (const uint8_t *)bad[g];
			back.len[KEYS_CONFIG_HOST] = strlen(bad[g]);
			if (keys_config_build(&back, pt, KEYS_CONFIG_MAX) != 0)
				i = 0;
		}
		tally_check(i == 1,
		    "world config: an empty label or a '-' at a "
		    "label's edge is refused");
	}

	/* The name takes a username as long as a slot's, no longer. */
	{
		char	longu[KEYS_WORLD_USER_MAX + 2];

		memset(longu, 'u', KEYS_WORLD_USER_MAX);
		longu[KEYS_WORLD_USER_MAX] = '\0';
		tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, longu,
		    nb) == 0,
		    "world config: a KEYS_WORLD_USER_MAX username is named");
		memset(longu, 'u', KEYS_WORLD_USER_MAX + 1);
		longu[KEYS_WORLD_USER_MAX + 1] = '\0';
		tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, longu,
		    nb) ==
		    -1, "world config: an over-long username is refused");
	}

	/*
	 * The archive: two directories, three fixed files, the trailer --
	 * the boot digest is the stub's, never served.
	 */
	memset(arc, 0xee, KEYS_CONFIG_CPIO_MAX + 1);
	len = keys_config_cpio(&c, NULL, arc, KEYS_CONFIG_CPIO_MAX);
	tally_check(len == 116 + 124 + 136 + 8 + 136 + 4 + 124 + 4 + 124 &&
	    len % 4 == 0, "world config cpio: 776 bytes, 4-aligned");
	tally_check(arc[len] == 0xee,
	    "world config cpio: no byte past its length");
	for (off = 0, i = 1; off + sizeof(bdg) <= len; off++)
		if (memcmp(arc + off, bdg, sizeof(bdg)) == 0)
			i = 0;
	tally_check(i == 1, "world config cpio: the boot digest is not in it");
	tally_check(memcmp(arc, "070701", 6) == 0 && cpio_field(arc, 6) == 2 &&
	    cpio_field(arc, 14) == 040755 && cpio_field(arc, 22) == 0 &&
	    cpio_field(arc, 30) == 0 && cpio_field(arc, 54) == 0 &&
	    strcmp((const char *)arc + 110, "etc") == 0,
	    "world config cpio: etc, a root 0755 directory");
	tally_check(memcmp(arc + 116, "070701", 6) == 0 &&
	    cpio_field(arc + 116, 6) == 3 &&
	    cpio_field(arc + 116, 14) == 040755 &&
	    cpio_field(arc + 116, 22) == 0 && cpio_field(arc + 116, 54) == 0 &&
	    strcmp((const char *)arc + 116 + 110, "etc/scrotwmos") == 0,
	    "world config cpio: etc/scrotwmos, a root 0755 directory");
	off = 240;
	tally_check(sizeof(conf_hdr) == 134 && eq(arc + off,
	    (const uint8_t *)conf_hdr, sizeof(conf_hdr)) &&
	    arc[off + 134] == 0 && arc[off + 135] == 0,
	    "world config cpio: the dom0.conf entry, exact bytes");
	tally_check(eq(arc + off + 136, c.f[KEYS_CONFIG_CONF], 6) &&
	    arc[off + 142] == 0 &&
	    arc[off + 143] == 0, "world config cpio: dom0.conf data, zero-padded");
	off += 144;
	tally_check(memcmp(arc + off, "070701", 6) == 0 &&
	    cpio_field(arc + off, 6) == 5 && cpio_field(arc + off, 14) ==
	    0100644 && cpio_field(arc + off, 22) == 0 &&
	    cpio_field(arc + off, 54) == 2 &&
	    strcmp((const char *)arc + off + 110,
	    "etc/scrotwmos/dom0.fstab") == 0 &&
	    eq(arc + off + 136, c.f[KEYS_CONFIG_FSTAB], 2),
	    "world config cpio: the fstab entry, root 0644, its data");
	off += 136 + 4;
	tally_check(memcmp(arc + off, "070701", 6) == 0 &&
	    cpio_field(arc + off, 6) == 6 && cpio_field(arc + off, 14) ==
	    0100644 && cpio_field(arc + off, 54) == 2 &&
	    strcmp((const char *)arc + off + 110, "etc/hostname") == 0 &&
	    eq(arc + off + 124, c.f[KEYS_CONFIG_HOST], 2),
	    "world config cpio: the hostname entry, root 0644, its data");
	off += 124 + 4;
	tally_check(off + 124 == len && memcmp(arc + off, "070701", 6) == 0 &&
	    cpio_field(arc + off, 54) == 0 &&
	    strcmp((const char *)arc + off + 110, "TRAILER!!!") == 0,
	    "world config cpio: the trailer ends it");
	back = c;
	back.len[KEYS_CONFIG_HOST] = 0;
	memset(arc, 0xee, 16);
	tally_check(keys_config_cpio(&back, NULL, arc,
	    KEYS_CONFIG_CPIO_MAX) == 0 &&
	    arc[0] == 0xee, "world config cpio: a bad field refused, out untouched");
	tally_check(keys_config_cpio(&c, NULL, arc, len - 1) == 0,
	    "world config cpio: a short out is refused");

	/*
	 * The boot partition, when the stub gives one: one more file after
	 * the hostname, ino 7, root 0644, the GUID as the kernel's uevent
	 * spells PARTUUID= (its first three fields little-endian, lower
	 * case) and a newline; then the trailer.  What comes before it is
	 * the archive without it, byte for byte.  The GUID is a real ESP's,
	 * as sfdisk shows it and the GPT entry holds it.
	 */
	{
		static const uint8_t	g[KEYS_GPT_GUID_LEN] = { 0xca, 0x8b,
					    0x84, 0x5c, 0x60, 0xf8, 0x1a, 0x49,
					    0x87, 0x9b, 0xe2, 0xf5, 0x9b, 0xd8,
					    0x6e, 0x8f };
		static const char	txt[] =
			    "5c848bca-f860-491a-879b-e2f59bd86e8f\n";
		uint8_t			was[1024];
		size_t			plen;

		_Static_assert(sizeof(txt) - 1 == KEYS_CONFIG_PART_LEN,
		    "the text is KEYS_CONFIG_PART_LEN");
		len = keys_config_cpio(&c, NULL, was, sizeof(was));
		memset(arc, 0xee, KEYS_CONFIG_CPIO_MAX + 1);
		plen = keys_config_cpio(&c, g, arc, KEYS_CONFIG_CPIO_MAX);
		off = len - 124;
		tally_check(len == 776 && plen == len + 140 + 40 &&
		    arc[plen] == 0xee && eq(arc, was, off),
		    "world config cpio + partition: 956 bytes, the archive "
		    "without it before it");
		tally_check(memcmp(arc + off, "070701", 6) == 0 &&
		    cpio_field(arc + off, 6) == 7 &&
		    cpio_field(arc + off, 14) == 0100644 &&
		    cpio_field(arc + off, 22) == 0 &&
		    cpio_field(arc + off, 30) == 0 &&
		    cpio_field(arc + off, 54) == KEYS_CONFIG_PART_LEN &&
		    strcmp((const char *)arc + off + 110,
		    "etc/scrotwmos/boot-partuuid") == 0 &&
		    eq(arc + off + 140, (const uint8_t *)txt,
		    KEYS_CONFIG_PART_LEN) && arc[off + 177] == 0 &&
		    arc[off + 178] == 0 && arc[off + 179] == 0,
		    "world config cpio: the boot partition, root 0644, the "
		    "kernel's PARTUUID text");
		tally_check(memcmp(arc + off + 180, "070701", 6) == 0 &&
		    strcmp((const char *)arc + off + 180 + 110,
		    "TRAILER!!!") == 0 && off + 180 + 124 == plen,
		    "world config cpio + partition: the trailer ends it");
		tally_check(keys_config_cpio(&c, g, arc, plen - 1) == 0,
		    "world config cpio + partition: a short out is refused");
	}

	/* The largest config, and a partition, is KEYS_CONFIG_CPIO_MAX. */
	memset(big, 'c', KEYS_CONFIG_CONF_MAX);
	back.f[KEYS_CONFIG_CONF] = big;
	back.len[KEYS_CONFIG_CONF] = KEYS_CONFIG_CONF_MAX;
	back.f[KEYS_CONFIG_FSTAB] = big;
	back.len[KEYS_CONFIG_FSTAB] = KEYS_CONFIG_FSTAB_MAX;
	back.f[KEYS_CONFIG_HOST] = host;
	back.len[KEYS_CONFIG_HOST] = KEYS_CONFIG_HOST_MAX;
	back.f[KEYS_CONFIG_FW] = bdg;
	back.len[KEYS_CONFIG_FW] = KEYS_CONFIG_FW_LEN;
	tally_check(keys_config_cpio(&back, bdg, arc, KEYS_CONFIG_CPIO_MAX) ==
	    KEYS_CONFIG_CPIO_MAX, "world config cpio: the largest, with the "
	    "boot partition, is CPIO_MAX");
	tally_check(keys_config_build(&back, pt, KEYS_CONFIG_MAX) ==
	    KEYS_CONFIG_MAX, "world config: the largest is KEYS_CONFIG_MAX");

	/*
	 * The firmware's digest: its frame written only when it is there, so
	 * a config with none is the one written before it; read back either
	 * way; a frame of no bytes, or of another length, refused.
	 */
	{
		struct keys_config	f = c;
		size_t			n4, n5;
		uint8_t			fdg[KEYS_CONFIG_FW_LEN];

		memset(fdg, 0x7f, sizeof(fdg));
		n4 = keys_config_build(&c, pt, KEYS_CONFIG_MAX);
		tally_check(n4 > 0 && keys_config_parse(pt, n4, &back) == 0 &&
		    back.len[KEYS_CONFIG_FW] == 0 &&
		    back.f[KEYS_CONFIG_FW] == NULL,
		    "world config: no firmware, no frame; read back none");
		f.f[KEYS_CONFIG_FW] = fdg;
		f.len[KEYS_CONFIG_FW] = sizeof(fdg);
		n5 = keys_config_build(&f, pt, KEYS_CONFIG_MAX);
		tally_check(n5 == n4 + 4 + sizeof(fdg) &&
		    keys_config_parse(pt, n5, &back) == 0 &&
		    back.len[KEYS_CONFIG_FW] == sizeof(fdg) &&
		    eq(back.f[KEYS_CONFIG_FW], fdg, sizeof(fdg)),
		    "world config: the firmware's digest, framed last, and back");
		memset(pt + n4, 0, 4);
		tally_check(keys_config_parse(pt, n4 + 4, &back) == -1,
		    "world config: a firmware frame of no bytes is refused");
		f.len[KEYS_CONFIG_FW] = sizeof(fdg) - 1;
		tally_check(keys_config_build(&f, pt, KEYS_CONFIG_MAX) == 0,
		    "world config: a firmware digest of another length is "
		    "refused");
	}

	/* Sealed under its name, as mkkeys writes and the stub opens it. */
	n = keys_config_build(&c, pt, KEYS_CONFIG_MAX);
	len = keys_blob_seal(master, na, pt, n, env,
	    KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD);
	tally_check(len == n + KEYS_BLOB_OVERHEAD, "world config: sealed");
	tally_check(keys_blob_open(master, na, env, len, &opened, &i) == 0 &&
	    i == n && keys_config_parse(opened, i, &back) == 0 &&
	    back.len[KEYS_CONFIG_HOST] == 2 && eq(back.f[KEYS_CONFIG_HOST], c.f[KEYS_CONFIG_HOST], 2),
	    "world config: opens and parses back");
	len = keys_blob_seal(master, na, pt, n, env,
	    KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD);
	tally_check(keys_blob_open(master, boot, env, len, &opened, &i) != 0,
	    "world config: does not open under the boot name");
	len = keys_blob_seal(master, na, pt, n, env,
	    KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD);
	tally_check(keys_blob_name(master, KEYS_BLOB_CONFIG, "marcob",
	    nb) == 0 &&
	    keys_blob_open(master, nb, env, len, &opened, &i) != 0,
	    "world config: slot A's does not open as slot B's");

	free(pt);
	free(big);
	free(arc);
	free(env);
}

/*
 * A/B slots: two usernames on ONE master.  The boot-blob name binds the
 * username, so marco (slot A) and marcob (slot B) find different boot
 * images; the disk blob and the session data key are per master, so both
 * slots share them.  The KAT names were computed outside this code:
 * sha512sum over 0x11*32 || label [|| le64(len) || user], first 8 bytes.
 */
static void
test_ab_slots(void)
{
	struct keys_wrap	kw;
	uint8_t			master[KEYS_MASTER_LEN], id[KEYS_ID_LEN];
	uint8_t			ma[KEYS_MASTER_LEN], mb[KEYS_MASTER_LEN];
	uint8_t			ka[KEYS_DATA_KEY_LEN], kb[KEYS_DATA_KEY_LEN];
	char			na[KEYS_BLOB_NAME_LEN + 1];
	char			nb[KEYS_BLOB_NAME_LEN + 1];
	char			da[KEYS_BLOB_NAME_LEN + 1];
	char			db[KEYS_BLOB_NAME_LEN + 1];
	char			longu[KEYS_WORLD_USER_MAX + 2];

	memset(master, 0x11, sizeof(master));
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, "marco", na) == 0 &&
	    strcmp(na, "2139761e5c0ee7f4") == 0,
	    "ab: boot name KAT (marco)");
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, "marcob", nb) == 0 &&
	    strcmp(nb, "497ae0a413a57ecc") == 0,
	    "ab: boot name KAT (marcob)");
	tally_check(keys_blob_name(master, KEYS_BLOB_DISK, NULL, da) == 0 &&
	    strcmp(da, "7fd2f014aa2e6061") == 0,
	    "ab: disk name KAT (no user)");
	/* sha512sum of 32 x 0x11 then "swm-home-blob-name", first 8 bytes. */
	tally_check(keys_blob_name(master, KEYS_BLOB_HOME, NULL, db) == 0 &&
	    strcmp(db, "5122c2c559130023") == 0 && strcmp(db, da) != 0,
	    "ab: home name KAT (no user), not the disk name");
	tally_check(keys_blob_name(master, KEYS_BLOB_HOME, "marco", db) == -1 &&
	    db[0] == '\0', "ab: a user on the home name is refused");
	/* sha512sum of 32 x 0x11 then "swm-share-blob-name", first 8. */
	tally_check(keys_blob_name(master, KEYS_BLOB_SHARE, NULL, nb) == 0 &&
	    strcmp(nb, "8927218f35d12a56") == 0 &&
	    keys_blob_name(master, KEYS_BLOB_HOME, NULL, db) == 0 &&
	    strcmp(nb, db) != 0 && strcmp(nb, da) != 0,
	    "ab: share name KAT (no user), not the home or disk name");
	tally_check(keys_blob_name(master, KEYS_BLOB_SHARE, "marco",
	    db) == -1 &&
	    db[0] == '\0', "ab: a user on the share name is refused");
	/* sha512sum of 32 x 0x11 then "swm-kernel-blob-name", first 8. */
	tally_check(keys_blob_name(master, KEYS_BLOB_KERNELS, NULL, db) == 0 &&
	    strcmp(db, "ce39b20d079e5087") == 0 && strcmp(db, nb) != 0 &&
	    keys_blob_name(master, KEYS_BLOB_KERNELS, "marco", db) == -1 &&
	    db[0] == '\0', "ab: kernel store name KAT (no user)");
	{
		uint8_t	sk[KEYS_SHARE_KEY_LEN];
		uint8_t	env[KEYS_SHARE_KEY_LEN + KEYS_BLOB_OVERHEAD], *pt;
		size_t	elen, ptlen;

		/* The share key opens under its own name, not home's. */
		memset(sk, 0x7c, sizeof(sk));
		(void)keys_blob_name(master, KEYS_BLOB_HOME, NULL, db);
		elen = keys_blob_seal(master, nb, sk, sizeof(sk), env,
		    sizeof(env));
		tally_check(elen == sizeof(env) && keys_blob_open(master, db,
		    env,
		    elen, &pt, &ptlen) != 0,
		    "ab: a share blob does not open as the home blob");
		elen = keys_blob_seal(master, nb, sk, sizeof(sk), env,
		    sizeof(env));
		tally_check(keys_blob_open(master, nb, env, elen, &pt,
		    &ptlen) ==
		    0 && ptlen == sizeof(sk) && eq(pt, sk, sizeof(sk)),
		    "ab: a share blob opens under the share name");
	}

	/* The argument contract: fail closed, out emptied. */
	tally_check(keys_blob_name(master, KEYS_BLOB_DISK, "marco", db) == -1 &&
	    db[0] == '\0', "ab: a user on the disk name is refused");
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, NULL, db) == -1 &&
	    db[0] == '\0', "ab: a NULL user on the boot name is refused");
	tally_check(keys_blob_name(master, 7, NULL, db) == -1 && db[0] == '\0',
	    "ab: an unknown kind is refused");
	memset(longu, 'u', KEYS_WORLD_USER_MAX);
	longu[KEYS_WORLD_USER_MAX] = '\0';
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, longu, db) == 0,
	    "ab: a KEYS_WORLD_USER_MAX username is named");
	memset(longu, 'u', KEYS_WORLD_USER_MAX + 1);
	longu[KEYS_WORLD_USER_MAX + 1] = '\0';
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, longu, db) == -1,
	    "ab: an over-long username is refused");
	/* The le64 frame: "" is a name of its own, not the unframed form. */
	tally_check(keys_blob_name(master, KEYS_BLOB_BOOT, "", db) == 0 &&
	    strcmp(db, na) != 0 && strcmp(db, da) != 0,
	    "ab: the empty username has its own name");

	/* End to end: one master, two slots, unwrapped by each username. */
	keys_init(&kw);
	memset(id, 0x5a, sizeof(id));
	(void)keys_set_id(&kw, id, sizeof(id));
	tally_check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, "marco",
	    "banana", R) == 0 &&
	    keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, "marcob",
	    "cherry", R) == 1, "ab: two slots wrap one master");
	tally_check(keys_unwrap(&kw, "marco", "banana", ma) == 0 &&
	    keys_unwrap(&kw, "marcob", "cherry", mb) == 1 &&
	    eq(ma, mb, sizeof(ma)), "ab: both usernames unwrap the same master");
	tally_check(keys_unwrap(&kw, "marco", "cherry", mb) == -1,
	    "ab: slot A's name with slot B's password is refused");
	(void)keys_unwrap(&kw, "marcob", "cherry", mb);
	tally_check(keys_blob_name(ma, KEYS_BLOB_BOOT, "marco", na) == 0 &&
	    keys_blob_name(mb, KEYS_BLOB_BOOT, "marcob", nb) == 0 &&
	    strcmp(na, nb) != 0, "ab: A and B find different boot blobs");
	tally_check(keys_blob_name(ma, KEYS_BLOB_DISK, NULL, da) == 0 &&
	    keys_blob_name(mb, KEYS_BLOB_DISK, NULL, db) == 0 &&
	    strcmp(da, db) == 0, "ab: A and B share one disk blob");
	tally_check(keys_data_key(ma, "ab", ka) == 0 &&
	    keys_data_key(mb, "ab", kb) == 0 && eq(ka, kb, sizeof(ka)),
	    "ab: A and B derive the same session data key");
	explicit_bzero(ma, sizeof(ma));
	explicit_bzero(mb, sizeof(mb));
	explicit_bzero(ka, sizeof(ka));
	explicit_bzero(kb, sizeof(kb));
}

/*
 * The machine's firmware: its master from the disk key, its records, and
 * the archive the stub makes of them -- only firmware and the microcode
 * files, never a name that lands elsewhere in the rootfs.
 */
/*
 * The layout's keymap: one archive, its two directories and the file,
 * as served unread; out of bounds or a short out refused.
 */
static void
test_keymap_cpio(void)
{
	static uint8_t	 km[1000], arc[2048];
	static const struct {
		const char	*n;
		uint32_t	 m, sz;
	} want[] = {
		{ KEYS_CONFIG_ETC_DIR, 040755, 0 },
		{ KEYS_CONFIG_CONF_DIR, 040755, 0 },
		{ KEYS_KEYMAP_FILE, 0100644, sizeof(km) - 1 },
		{ KEYS_CPIO_TRAILER, 0, 0 },
	};
	size_t		 need, alen, off, nl, fl, i;
	int		 ok;

	for (i = 0; i < sizeof(km); i++)
		km[i] = (uint8_t)('a' + i % 26);
	need = keys_keymap_cpio(km, sizeof(km) - 1, NULL, NULL, 0);
	memset(arc, 0xee, sizeof(arc));
	alen = keys_keymap_cpio(km, sizeof(km) - 1, NULL, arc, sizeof(arc));
	tally_check(need > 0 && alen == need && alen % 4 == 0 &&
	    arc[alen] == 0xee,
	    "keymap cpio: the length it said, 4-aligned, nothing past it");
	for (i = 0, off = 0, ok = 1; i < sizeof(want) / sizeof(want[0]);
	    i++) {
		if (off + 110 > alen || memcmp(arc + off, "070701", 6) != 0) {
			ok = 0;
			break;
		}
		nl = (size_t)cpio_field(arc + off, 94);
		fl = (size_t)cpio_field(arc + off, 54);
		if (strcmp((const char *)arc + off + 110, want[i].n) != 0 ||
		    cpio_field(arc + off, 14) != want[i].m ||
		    fl != want[i].sz)
			ok = 0;
		if (i == 2 && memcmp(arc + off + KEYS_CPIO_ALIGN(110 + nl), km,
		    fl) != 0)
			ok = 0;
		off += KEYS_CPIO_ALIGN(110 + nl) + KEYS_CPIO_ALIGN(fl);
	}
	tally_check(ok && off == alen,
	    "keymap cpio: etc, etc/scrotwmos, the keymap whole, 0644; "
	    "the trailer");
	tally_check(keys_keymap_cpio(km, sizeof(km) - 1, NULL, arc,
	    alen - 1) == 0 &&
	    keys_keymap_cpio(km, 0, NULL, NULL, 0) == 0 &&
	    keys_keymap_cpio(NULL, 0, "de", NULL, 0) > 0 &&
	    keys_keymap_cpio(km, (size_t)KEYS_KEYMAP_MAX + 1, NULL, NULL,
	    0) == 0 &&
	    keys_keymap_cpio(km, (size_t)KEYS_KEYMAP_MAX, NULL, NULL, 0) <=
	    KEYS_KEYMAP_CPIO_MAX,
	    "keymap cpio: a short out, an empty or oversized keymap refused; "
	    "the largest within KEYS_KEYMAP_CPIO_MAX");
}

/* keys_firmware_master(0x5a x 64, 0x33 x 64): every box's, fixed. */
static const uint8_t	fw_master_kat[KEYS_MASTER_LEN] = {
	0xfd, 0x20, 0xa8, 0xbf, 0x71, 0xfb, 0x5c, 0x17,
	0xcb, 0x5e, 0x4d, 0xd1, 0x7b, 0x16, 0x33, 0x22,
	0x23, 0x98, 0xa9, 0xac, 0x6d, 0x4d, 0x64, 0x21,
	0xba, 0x6c, 0xce, 0xa6, 0x6f, 0x4f, 0xf6, 0x9a,
};

/*
 * A disk of swmdata's tag (keys_disk.c): it opens under the disk key it
 * was sealed under and gives back what was sealed; a byte changed, the
 * wrong key, a place or a count out of bounds, a zeroed or random sector
 * do not open; two seals of one tag share no byte position's run (no
 * field in clear); 510..511 never read as an MBR's 0x55 0xaa.
 */
static void
test_member_tag(void)
{
	struct keys_member	m, back;
	uint8_t			disk[KEYS_DISK_KEY_LEN];
	uint8_t			other[KEYS_DISK_KEY_LEN];
	uint8_t			t[KEYS_MEMBER_TAG_LEN], t2[KEYS_MEMBER_TAG_LEN];
	size_t			i, same;
	int			k, mbr = 0;

	memset(disk, 0x5a, sizeof(disk));
	memset(other, 0xa5, sizeof(other));
	memset(&m, 0, sizeof(m));
	m.index = 1;
	m.count = 2;
	m.d[0].sectors = 1000000;
	m.d[1].sectors = 2000000;
	(void)snprintf(m.d[1].model, sizeof(m.d[1].model), "WDC WD10EZEX");
	(void)snprintf(m.d[1].serial, sizeof(m.d[1].serial), "WX12");
	tally_check(keys_member_seal(disk, &m, t) == 0 &&
	    keys_member_open(disk, t, &back) == 0 && back.index == 1 &&
	    back.count == 2 && back.d[1].sectors == 2000000 &&
	    strcmp(back.d[1].model, "WDC WD10EZEX") == 0 &&
	    strcmp(back.d[1].serial, "WX12") == 0 &&
	    back.d[0].sectors == 1000000,
	    "member tag: opens under its disk key, what was sealed");
	tally_check(keys_member_open(other, t, &back) == -1 &&
	    back.count == 0, "member tag: another box's key opens nothing");
	t[600] ^= 1;
	tally_check(keys_member_open(disk, t, &back) == -1,
	    "member tag: a byte changed, it does not open");
	t[600] ^= 1;
	memset(t2, 0, sizeof(t2));
	tally_check(keys_member_open(disk, t2, &back) == -1 &&
	    keys_random(t2, sizeof(t2)) == 0 &&
	    keys_member_open(disk, t2, &back) == -1,
	    "member tag: a zeroed or random sector is no tag");
	m.index = 0;
	k = keys_member_seal(disk, &m, t2) == -1;
	m.index = 2;
	k += keys_member_seal(disk, &m, t2) == -1;
	m.index = 1;
	m.count = KEYS_MEMBERS_MAX + 1;
	k += keys_member_seal(disk, &m, t2) == -1;
	m.count = 2;
	tally_check(k == 3, "member tag: a place or count out of bounds "
	    "is refused");
	/* Fields in clear would sit at one place, the same in each seal. */
	if (keys_member_seal(disk, &m, t2) == 0)
		for (i = same = 0; i < sizeof(t); i++)
			same += t[i] == t2[i];
	else
		same = sizeof(t);
	tally_check(same < sizeof(t) / 64,
	    "member tag: two seals of one tag share nothing in clear");
	for (k = 0; k < 4096; k++)
		if (keys_member_seal(disk, &m, t2) != 0 ||
		    (t2[510] == 0x55 && t2[511] == 0xaa))
			mbr = 1;
	tally_check(!mbr, "member tag: never an MBR signature at 510");
	explicit_bzero(&back, sizeof(back));
}

/*
 * A hot-plug disk's tag (keys_disk.c): it opens under the world master it
 * was sealed under and gives back the id and the count; another world's
 * master, a byte changed, do not open; its crypt's key is the id's alone,
 * no image's data key of the same name; its record's name needs the id.
 */
static void
test_hotplug_tag(void)
{
	struct keys_hotplug	h, back;
	uint8_t			master[KEYS_MASTER_LEN], other[KEYS_MASTER_LEN];
	uint8_t			t[KEYS_MEMBER_TAG_LEN];
	uint8_t			k2[KEYS_DATA_KEY_LEN], k3[KEYS_DATA_KEY_LEN];
	char			name[KEYS_BLOB_NAME_LEN + 1];
	char			name2[KEYS_BLOB_NAME_LEN + 1];

	memset(master, 0x3c, sizeof(master));
	memset(other, 0xc3, sizeof(other));
	memset(&h, 0, sizeof(h));
	memset(h.id, 0x11, sizeof(h.id));
	h.gen = 7;
	tally_check(keys_hotplug_seal(master, &h, t) == 0 &&
	    keys_hotplug_open(master, t, &back) == 0 &&
	    memcmp(back.id, h.id, sizeof(h.id)) == 0 && back.gen == 7 &&
	    !(t[510] == 0x55 && t[511] == 0xaa),
	    "hot-plug tag: opens under its world, what was sealed");
	tally_check(keys_hotplug_open(other, t, &back) == -1 &&
	    back.gen == 0, "hot-plug tag: another world opens nothing");
	t[700] ^= 1;
	tally_check(keys_hotplug_open(master, t, &back) == -1,
	    "hot-plug tag: a byte changed, it does not open");
	h.id[0] = 0x12;
	tally_check(keys_hotplug_key(master, h.id, k2) == 0 &&
	    keys_data_key(master, "12111111111111111111111111111111", k3) ==
	    0 && memcmp(k2, k3, sizeof(k2)) != 0 &&
	    keys_hotplug_key(other, h.id, k3) == 0 &&
	    memcmp(k2, k3, sizeof(k2)) != 0,
	    "hot-plug key: the id's in its world alone, no data key");
	tally_check(keys_blob_name(master, KEYS_BLOB_HOTPLUG, NULL, name) ==
	    -1 && keys_hotplug_name(master, h.id, name) == 0 &&
	    keys_blob_name(master, KEYS_BLOB_HOTPLUG,
	    "12111111111111111111111111111111", name2) == 0 &&
	    strcmp(name, name2) == 0,
	    "hot-plug record: its name needs the id, in hex as the key's");
	explicit_bzero(k2, sizeof(k2));
	explicit_bzero(k3, sizeof(k3));
}

static void
test_firmware(void)
{
	static const char *const	 names[] = {
	    KEYS_FIRMWARE_UCODE_INTEL,
	    "lib/firmware/i915/rkl_dmc_ver2_03.bin",
	    "lib/firmware/regulatory.db",
	    "lib/firmware/rtl_nic/rtl8168h-2.fw" };
	static const char *const	 bad[] = {
	    "init", "usr/local/bin/swm-wl", "/lib/firmware/x",
	    "lib/firmware/", "lib/firmware/../init", "lib/firmware/a/../b",
	    "lib/firmware/./x", "lib/firmware/a//b", "lib/firmware/a/",
	    "lib/firmware/a b", "lib/firmwarex/y", "lib/firmware/a\\b",
	    "kernel/x86/microcode/GenuineIntel.bin.x", "lib/firmware/a:b" };
	/* The archive's entries, in order: name and mode. */
	static const struct { const char *n; long m; }	want[] = {
	    { "kernel", 040755 }, { "kernel/x86", 040755 },
	    { "kernel/x86/microcode", 040755 },
	    { KEYS_FIRMWARE_UCODE_INTEL, 0100644 },
	    { "lib", 040755 }, { "lib/firmware", 040755 },
	    { "lib/firmware/i915", 040755 },
	    { "lib/firmware/i915/rkl_dmc_ver2_03.bin", 0100644 },
	    { "lib/firmware/regulatory.db", 0100644 },
	    { "lib/firmware/rtl_nic", 040755 },
	    { "lib/firmware/rtl_nic/rtl8168h-2.fw", 0100644 },
	    { "TRAILER!!!", 0 } };
	uint8_t		 disk[KEYS_DISK_KEY_LEN], fwm[KEYS_MASTER_LEN];
	uint8_t		 fwm2[KEYS_MASTER_LEN], pt[1024], arc[4096];
	uint8_t		 fdg[KEYS_CONFIG_FW_LEN];
	uint8_t		 data[5] = { 1, 2, 3, 4, 5 };
	char		 nb[KEYS_BLOB_NAME_LEN + 1], longn[256];
	size_t		 len = 0, last = 0, alen, need, off, nl, fl, i, k, saved;
	int		 ok;

	memset(disk, 0x5a, sizeof(disk));
	memset(fdg, 0x33, sizeof(fdg));
	keys_firmware_master(disk, fdg, fwm);
	keys_firmware_master(disk, fdg, fwm2);
	tally_check(memcmp(fwm, fwm2, sizeof(fwm)) == 0 &&
	    memcmp(fwm, disk, sizeof(fwm)) != 0,
	    "firmware: its master is the disk key's, not the disk key");
	/* SHA-512(disk || "swm-firmware-master" || digest), sha512sum's. */
	tally_check(memcmp(fwm, fw_master_kat, sizeof(fwm)) == 0,
	    "firmware: its master is the one every box sealed under");
	fdg[0] ^= 1;
	keys_firmware_master(disk, fdg, fwm2);
	tally_check(memcmp(fwm, fwm2, sizeof(fwm)) != 0,
	    "firmware: another digest, another master (a refresh's blob)");
	fdg[0] ^= 1;
	disk[0] ^= 1;
	keys_firmware_master(disk, fdg, fwm2);
	tally_check(memcmp(fwm, fwm2, sizeof(fwm)) != 0,
	    "firmware: another disk key, another master");
	tally_check(keys_blob_name(fwm, KEYS_BLOB_FIRMWARE, NULL, nb) == 0 &&
	    strlen(nb) == KEYS_BLOB_NAME_LEN &&
	    keys_blob_name(fwm, KEYS_BLOB_FIRMWARE, "marco", nb) == -1,
	    "firmware: one name, no username");

	for (i = 0, ok = 1; i < sizeof(names) / sizeof(names[0]); i++)
		if (keys_firmware_rec(pt, sizeof(pt), &len, &last, names[i],
		    data, (uint32_t)(i + 1)) != 0)
			ok = 0;
	tally_check(ok && memcmp(pt, KEYS_FIRMWARE_MAGIC,
	    KEYS_FIRMWARE_MAGIC_LEN) == 0, "firmware: four records, in order");
	saved = len;
	tally_check(keys_firmware_rec(pt, sizeof(pt), &len, &last, names[1],
	    data, 1) == -1 && keys_firmware_rec(pt, sizeof(pt), &len, &last,
	    names[3], data,
	    1) == -1 && len == saved,
	    "firmware: a record out of order or twice is refused");
	for (i = 0, ok = 1; i < sizeof(bad) / sizeof(bad[0]); i++) {
		k = last = 0;
		if (keys_firmware_rec(arc, sizeof(arc), &k, &last, bad[i],
		    data, 1) != -1 || k != 0)
			ok = 0;
	}
	memset(longn, 'a', sizeof(longn) - 1);
	longn[sizeof(longn) - 1] = '\0';
	memcpy(longn, KEYS_FIRMWARE_DIR, sizeof(KEYS_FIRMWARE_DIR) - 1);
	k = last = 0;
	tally_check(ok && keys_firmware_rec(arc, sizeof(arc), &k, &last,
	    longn, data, 1) == -1, "firmware: names outside lib/firmware, a "
	    "path out, an empty or odd component, a name too long: refused");
	k = last = 0;
	tally_check(keys_firmware_rec(arc, 30, &k, &last, names[1], data,
	    1) == -1 && k == 0, "firmware: a record with no room is refused");

	need = keys_firmware_cpio(pt, len, NULL, 0);
	memset(arc, 0xee, sizeof(arc));
	alen = keys_firmware_cpio(pt, len, arc, sizeof(arc));
	tally_check(need > 0 && alen == need && alen % 4 == 0 &&
	    arc[alen] == 0xee,
	    "firmware cpio: the length it said, 4-aligned, nothing past it");
	for (i = 0, off = 0, ok = 1; i < sizeof(want) / sizeof(want[0]);
	    i++) {
		if (off + 110 > alen || memcmp(arc + off, "070701", 6) != 0) {
			ok = 0;
			break;
		}
		nl = (size_t)cpio_field(arc + off, 94);
		fl = (size_t)cpio_field(arc + off, 54);
		if (strcmp((const char *)arc + off + 110, want[i].n) != 0 ||
		    cpio_field(arc + off, 14) != want[i].m ||
		    cpio_field(arc + off, 22) != 0 ||
		    cpio_field(arc + off, 30) != 0)
			ok = 0;
		off += KEYS_CPIO_ALIGN(110 + nl) + KEYS_CPIO_ALIGN(fl);
	}
	tally_check(ok && off == alen,
	    "firmware cpio: each directory once, root "
	    "0755, before its files; the files root 0644; the trailer");
	tally_check(keys_firmware_cpio(pt, len, arc, alen - 1) == 0,
	    "firmware cpio: a short out is refused");
	tally_check(keys_firmware_cpio(pt, len - 1, NULL, 0) == 0 &&
	    keys_firmware_cpio(pt, KEYS_FIRMWARE_MAGIC_LEN - 1, NULL, 0) == 0,
	    "firmware cpio: a truncated plaintext is refused");
	pt[0] ^= 1;
	tally_check(keys_firmware_cpio(pt, len, NULL, 0) == 0,
	    "firmware cpio: another magic is refused");
	pt[0] ^= 1;
	/* A record hand-made past keys_firmware_rec: a name it would refuse. */
	memcpy(pt + KEYS_FIRMWARE_MAGIC_LEN + 2, "kernel/x86/microcode/"
	    "GenuineIntel.bix", sizeof(KEYS_FIRMWARE_UCODE_INTEL) - 1);
	tally_check(keys_firmware_cpio(pt, len, NULL, 0) == 0,
	    "firmware cpio: a name outside the set is refused");
	memcpy(pt + KEYS_FIRMWARE_MAGIC_LEN + 2, "lib/firmware/zzzzzzzzzzzz"
	    "zzzzzzzzzzzz", sizeof(KEYS_FIRMWARE_UCODE_INTEL) - 1);
	tally_check(keys_firmware_cpio(pt, len, NULL, 0) == 0,
	    "firmware cpio: names out of order are refused");
	k = KEYS_FIRMWARE_MAGIC_LEN;
	memcpy(pt, KEYS_FIRMWARE_MAGIC, k);
	tally_check(keys_firmware_cpio(pt, k, arc, sizeof(arc)) ==
	    KEYS_CPIO_ALIGN(110 + sizeof("TRAILER!!!")),
	    "firmware cpio: no records, the trailer alone");

	/* A file, then a file under a directory of its name: refused. */
	k = last = 0;
	tally_check(keys_firmware_rec(pt, sizeof(pt), &k, &last,
	    "lib/firmware/a", data, 1) == 0 &&
	    keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/a/b",
	    data, 1) == -1 &&
	    keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/a.b",
	    data, 1) == 0, "firmware: a file's name as the next one's "
	    "directory is refused; a sibling taken");
	/* The same pair hand-made past keys_firmware_rec. */
	{
		static const uint8_t	two[] = { 'S', 'W', 'M', 'F', 'W', '0',
		    '0', '1', 14, 0, 'l', 'i', 'b', '/', 'f', 'i', 'r', 'm',
		    'w', 'a', 'r', 'e', '/', 'a', 0, 0, 0, 0,
		    16, 0, 'l', 'i', 'b', '/', 'f', 'i', 'r', 'm', 'w', 'a',
		    'r', 'e', '/', 'a', '/', 'b', 0, 0, 0, 0 };

		tally_check(keys_firmware_cpio(two, sizeof(two), NULL, 0) == 0,
		    "firmware cpio: a file then a directory of its name is "
		    "refused");
	}
	/* Shared directories, deep: each laid once. */
	{
		static const char *const	deep[] = {
		    "lib/firmware/a/b/c", "lib/firmware/a/b/d",
		    "lib/firmware/a/e", "lib/firmware/f/g" };
		static const char *const	dirs[] = { "lib",
		    "lib/firmware", "lib/firmware/a", "lib/firmware/a/b",
		    "lib/firmware/f" };
		size_t	nd = 0, nfile = 0;

		k = last = 0;
		for (i = 0, ok = 1; i < 4; i++)
			if (keys_firmware_rec(pt, sizeof(pt), &k, &last,
			    deep[i], data, 2) != 0)
				ok = 0;
		alen = keys_firmware_cpio(pt, k, arc, sizeof(arc));
		for (off = 0; ok && alen > 0 && off + 110 <= alen; ) {
			nl = (size_t)cpio_field(arc + off, 94);
			fl = (size_t)cpio_field(arc + off, 54);
			if (cpio_field(arc + off, 14) == 040755) {
				if (nd >= 5 || strcmp((const char *)arc + off +
				    110, dirs[nd]) != 0)
					ok = 0;
				nd++;
			} else if (cpio_field(arc + off, 14) == 0100644)
				nfile++;
			off += KEYS_CPIO_ALIGN(110 + nl) + KEYS_CPIO_ALIGN(fl);
		}
		tally_check(ok && alen > 0 && nd == 5 && nfile == 4,
		    "firmware cpio: deep shared directories, each laid once, "
		    "in order");
	}
	/* A middle record's length past the end: refused, nothing read. */
	k = last = 0;
	(void)keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/x",
	    data, 3);
	saved = k;
	(void)keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/y",
	    data, 3);
	pt[saved - 3 - 4] = 0xff;	/* x's data length, now past the end */
	tally_check(keys_firmware_cpio(pt, k, NULL, 0) == 0,
	    "firmware cpio: a middle record's length past the end is refused");
	/* The last record's start: only the one the writer left. */
	k = last = 0;
	(void)keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/x",
	    data, 3);
	(void)keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/y",
	    data, 3);
	saved = k;
	i = last;
	last = KEYS_FIRMWARE_MAGIC_LEN;		/* x's: it ends before k */
	ok = keys_firmware_rec(pt, sizeof(pt), &k, &last, "lib/firmware/z",
	    data, 3) == -1;
	last = 0;
	ok = ok && keys_firmware_rec(pt, sizeof(pt), &k, &last,
	    "lib/firmware/z", data, 3) == -1;
	last = k;
	ok = ok && keys_firmware_rec(pt, sizeof(pt), &k, &last,
	    "lib/firmware/z", data, 3) == -1;
	last = i + 1;
	ok = ok && keys_firmware_rec(pt, sizeof(pt), &k, &last,
	    "lib/firmware/z", data, 3) == -1;
	last = i;
	tally_check(ok && k == saved && keys_firmware_rec(pt, sizeof(pt), &k,
	    &last, "lib/firmware/z", data, 3) == 0 && last == saved,
	    "firmware: a last record the writer did not leave is refused");
	/*
	 * A *last inside a record's data that parses as a record ending at
	 * *len is taken: the order is checked against it alone.  The
	 * plaintext is then out of order, and keys_firmware_cpio refuses it.
	 */
	{
		static const char	fn[] = "lib/firmware/a";
		uint8_t			fake[2 + sizeof(fn) - 1 + 4];

		fake[0] = sizeof(fn) - 1;
		fake[1] = 0;
		memcpy(fake + 2, fn, sizeof(fn) - 1);
		memset(fake + 2 + sizeof(fn) - 1, 0, 4);
		k = last = 0;
		(void)keys_firmware_rec(pt, sizeof(pt), &k, &last,
		    "lib/firmware/0", data, 1);
		(void)keys_firmware_rec(pt, sizeof(pt), &k, &last,
		    "lib/firmware/y", fake, sizeof(fake));
		last = k - sizeof(fake);
		tally_check(keys_firmware_rec(pt, sizeof(pt), &k, &last,
		    "lib/firmware/b", data, 1) == 0 &&
		    keys_firmware_cpio(pt, k, NULL, 0) == 0,
		    "firmware: a last inside a record's data is taken, and "
		    "the plaintext it makes is refused");
	}
	/* The writer: only its own buffer, never past the cap. */
	last = 0;
	k = 3;
	tally_check(keys_firmware_rec(pt, sizeof(pt), &k, &last, names[1], data,
	    1) == -1 &&
	    k == 3, "firmware: a length the writer did not leave is refused");
	{
		uint8_t	*huge;

		k = last = 0;
		huge = calloc(1, (size_t)KEYS_FIRMWARE_MAX + 1);
		tally_check(huge != NULL && keys_firmware_rec(huge,
		    (size_t)KEYS_FIRMWARE_MAX + 1, &k, &last, names[1], huge,
		    KEYS_FIRMWARE_MAX) == -1 && k == 0,
		    "firmware: a record past KEYS_FIRMWARE_MAX is refused");
		free(huge);
	}
	/*
	 * Many deep names in a small plaintext: each record lays at least
	 * dirs directories of its own, each at least 112 bytes of archive
	 * (a newc header and a name), so n records make an archive past
	 * KEYS_FIRMWARE_CPIO_MAX from a few megabytes -- refused, not laid.
	 * n follows the bound, whatever it is.
	 */
	{
		uint8_t	*many;
		char	 deepn[KEYS_FIRMWARE_NAME_MAX + 1];
		size_t	 dirs, n, cap, d;

		dirs = (KEYS_FIRMWARE_NAME_MAX - (sizeof(KEYS_FIRMWARE_DIR) - 1) -
		    5) / 2;
		n = (size_t)KEYS_FIRMWARE_CPIO_MAX / (dirs * 112) + 1;
		cap = n * (KEYS_FIRMWARE_NAME_MAX + 64) + 64;
		many = malloc(cap);
		k = last = 0;
		for (i = 0, ok = many != NULL && n <= 0xfffff; ok && i < n;
		    i++) {
			(void)snprintf(deepn, sizeof(deepn),
			    KEYS_FIRMWARE_DIR "%05zx", i);
			for (d = strlen(deepn); d + 2 <= KEYS_FIRMWARE_NAME_MAX;
			    d += 2)
				memcpy(deepn + d, "/a", 3);
			if (keys_firmware_rec(many, cap, &k, &last, deepn,
			    data, 1) != 0)
				ok = 0;
		}
		tally_check(ok && k < cap && keys_firmware_cpio(many, k, NULL,
		    0) ==
		    0, "firmware cpio: an archive past KEYS_FIRMWARE_CPIO_MAX "
		    "is refused");
		free(many);
	}
}

/* A file of len bytes at path; the run stops if it cannot be made. */
static void
put_file(const char *path, const void *buf, size_t len)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL ||
	    fwrite(buf, 1, len, f) != len || fclose(f) != 0)
		err(1, "%s", path);
}

/* blob as a signify file at path: a comment line, then its base64. */
static void
put_signify(const char *path, const uint8_t *blob, size_t len)
{
	static const char	 b64[] =
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char			 s[512];
	size_t			 i, o;
	uint32_t		 v;

	o = (size_t)snprintf(s, sizeof(s), "untrusted comment: regress\n");
	for (i = 0; i < len; i += 3) {
		v = (uint32_t)blob[i] << 16;
		if (i + 1 < len)
			v |= (uint32_t)blob[i + 1] << 8;
		if (i + 2 < len)
			v |= blob[i + 2];
		s[o++] = b64[v >> 18 & 63];
		s[o++] = b64[v >> 12 & 63];
		s[o++] = i + 1 < len ? b64[v >> 6 & 63] : '=';
		s[o++] = i + 2 < len ? b64[v & 63] : '=';
	}
	s[o++] = '\n';
	put_file(path, s, o);
}

/*
 * Key files damaged or malformed, made from signify/'s (layout: pkalg 0,
 * kdfalg 2, rounds 4, salt 8, checksum 24, keynum 32, key 40; a pubkey's
 * key at 10), each refused for its own reason: the checksum and the seed
 * each fail the checksum, not the public half; a truncated key, another
 * kdf, too many rounds, another pkalg; and what signify_read refuses.
 */
static void
test_signify_damage(void)
{
	char	 dir[] = "/tmp/test_keys.XXXXXX", path[64], why[256];
	char	 big[5000];
	uint8_t	 sec[104], pub[42], b[104], sk[KEYS_SIGN_SK_LEN];
	uint8_t	 pk[KEYS_SIGN_PK_LEN];

	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	(void)snprintf(path, sizeof(path), "%s/k", dir);
	if (signify_read("signify/test-release.sec", sec, sizeof(sec), why,
	    sizeof(why)) != (int)sizeof(sec) ||
	    signify_read("signify/test-release.pub", pub, sizeof(pub), why,
	    sizeof(why)) != (int)sizeof(pub))
		errx(1, "signify/: %s", why);

	memcpy(b, sec, sizeof(b));
	b[24] ^= 1;
	put_signify(path, b, sizeof(b));
	tally_check(keys_signify_seckey(path, NULL, sk, why,
	    sizeof(why)) == -1 &&
	    strstr(why, "a damaged key") != NULL,
	    "signify: a checksum byte changed: a damaged key");
	memcpy(b, sec, sizeof(b));
	b[40] ^= 1;
	put_signify(path, b, sizeof(b));
	tally_check(keys_signify_seckey(path, NULL, sk, why,
	    sizeof(why)) == -1 &&
	    strstr(why, "a damaged key") != NULL,
	    "signify: a seed byte changed: a damaged key");
	put_signify(path, sec, sizeof(sec) - 1);
	tally_check(keys_signify_seckey(path, NULL, sk, why,
	    sizeof(why)) == -1 &&
	    strstr(why, "not a signify secret key") != NULL,
	    "signify: a secret key a byte short: refused");
	memcpy(b, sec, sizeof(b));
	b[2] = 'X';
	put_signify(path, b, sizeof(b));
	tally_check(keys_signify_seckey(path, NULL, sk, why,
	    sizeof(why)) == -1 &&
	    strstr(why, "not a signify secret key") != NULL,
	    "signify: a kdf not bcrypt's: refused");
	memcpy(b, sec, sizeof(b));
	b[7] = KEYS_MAX_ROUNDS + 1;
	put_signify(path, b, sizeof(b));
	tally_check(keys_signify_seckey(path, "x", sk, why,
	    sizeof(why)) == -1 &&
	    strstr(why, "bcrypt rounds") != NULL,
	    "signify: rounds past KEYS_MAX_ROUNDS: refused, none run");
	memcpy(b, pub, sizeof(pub));
	b[0] = 'X';
	put_signify(path, b, sizeof(pub));
	tally_check(keys_signify_pubkey(path, pk, why, sizeof(why)) == -1 &&
	    strstr(why, "not a signify public key") != NULL,
	    "signify: a public key of another pkalg: refused");

	put_file(path, "untrusted comment: x\n!!!!\n", 26);
	tally_check(signify_read(path, b, sizeof(b), why, sizeof(why)) == -1 &&
	    strstr(why, "malformed base64") != NULL,
	    "signify_read: malformed base64: refused");
	put_file(path, "untrusted comment: x", 20);
	tally_check(signify_read(path, b, sizeof(b), why, sizeof(why)) == -1 &&
	    strstr(why, "no base64 line") != NULL,
	    "signify_read: no newline: refused");
	put_file(path, "", 0);
	tally_check(signify_read(path, b, sizeof(b), why, sizeof(why)) == -1 &&
	    strstr(why, "empty or too large") != NULL,
	    "signify_read: an empty file: refused");
	memset(big, 'A', sizeof(big));
	big[10] = '\n';
	put_file(path, big, sizeof(big));
	tally_check(signify_read(path, b, sizeof(b), why, sizeof(why)) == -1 &&
	    strstr(why, "empty or too large") != NULL,
	    "signify_read: a file past its bound: refused");
	tally_check(signify_read(dir, b, sizeof(b), why, sizeof(why)) == -1 &&
	    strstr(why, "not a regular file") != NULL,
	    "signify_read: a directory: refused");

	(void)unlink(path);
	(void)rmdir(dir);
}

/*
 * The signify key files (keys_signify_seckey, keys_signify_pubkey), read
 * from signify/: RFC 8032 test 1's key -- the TEST release key -- as
 * signify keeps it, written by another implementation; one secret key
 * without a passphrase, one with "regress" (16 rounds).  Run from regress/.
 */
static void
test_signify(void)
{
	static const uint8_t	want[KEYS_SIGN_SK_LEN] = {
		    0x9d,0x61,0xb1,0x9d,0xef,0xfd,0x5a,0x60,
		    0xba,0x84,0x4a,0xf4,0x92,0xec,0x2c,0xc4,
		    0x44,0x49,0xc5,0x69,0x7b,0x32,0x69,0x19,
		    0x70,0x3b,0xac,0x03,0x1c,0xae,0x7f,0x60,
		    0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,
		    0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,
		    0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,
		    0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a
	};
	uint8_t	sk[KEYS_SIGN_SK_LEN], pk[KEYS_SIGN_PK_LEN];
	char	why[256];

	tally_check(keys_signify_seckey("signify/test-release.sec", NULL, sk,
	    why,
	    sizeof(why)) == 0 && eq(sk, want, sizeof(want)),
	    "signify: a secret key without a passphrase: RFC 8032 test 1's");
	tally_check(keys_signify_seckey("signify/test-release-pass.sec",
	    "regress",
	    sk, why, sizeof(why)) == 0 && eq(sk, want, sizeof(want)),
	    "signify: a secret key with its passphrase: RFC 8032 test 1's");
	memset(sk, 0xa5, sizeof(sk));
	tally_check(keys_signify_seckey("signify/test-release-pass.sec",
	    "regres",
	    sk, why, sizeof(why)) == -1 && all_zero(sk, sizeof(sk)) &&
	    strstr(why, "the wrong passphrase") != NULL,
	    "signify: the wrong passphrase: refused, the key zeroed");
	tally_check(keys_signify_seckey("signify/test-release-pass.sec", "", sk,
	    why, sizeof(why)) == -1 && all_zero(sk, sizeof(sk)) &&
	    strstr(why, "an empty passphrase") != NULL,
	    "signify: an empty passphrase: refused");
	tally_check(keys_signify_seckey("signify/test-release-pass.sec", NULL,
	    sk,
	    why, sizeof(why)) == -2 && all_zero(sk, sizeof(sk)),
	    "signify: a key with a passphrase, none given: -2");
	tally_check(keys_signify_seckey("signify/test-release.sec", "regress",
	    sk,
	    why, sizeof(why)) == -2 && all_zero(sk, sizeof(sk)),
	    "signify: a key without one, one given: -2");
	tally_check(keys_signify_seckey("signify/test-release.pub", NULL, sk,
	    why,
	    sizeof(why)) == -1 && strstr(why, "not a signify secret key") !=
	    NULL, "signify: a public key is not a secret key");
	tally_check(keys_signify_seckey("signify/none.sec", NULL, sk, why,
	    sizeof(why)) == -1, "signify: no file: refused");
	tally_check(keys_signify_pubkey("signify/test-release.pub", pk, why,
	    sizeof(why)) == 0 && eq(pk, want + KEYS_SIGN_SK_LEN -
	    KEYS_SIGN_PK_LEN, KEYS_SIGN_PK_LEN),
	    "signify: the public key: RFC 8032 test 1's");
	memset(pk, 0xa5, sizeof(pk));
	tally_check(keys_signify_pubkey("signify/test-release.sec", pk, why,
	    sizeof(why)) == -1 && all_zero(pk, sizeof(pk)),
	    "signify: a secret key is not a public key, the key zeroed");
	test_signify_damage();
}

/*
 * keys_image_version: a whole number up to UINT32_MAX as it is, a.b.c
 * packed, each part at its bound and one past it, and what is neither.
 */
static void
test_image_version(void)
{
	static const struct {
		const char	*s;
		int		 rv;
		uint32_t	 v;
	} t[] = {
		{ "0", 0, 0 }, { "7", 0, 7 }, { "4294967295", 0, 0xffffffffU },
		{ "4294967296", -1, 0 }, { "0.0.1", 0, 1 },
		{ "1.2.3", 0, 0x010203 }, { "65535.255.255", 0, 0xffffffffU },
		{ "65536.0.0", -1, 0 }, { "0.256.0", -1, 0 },
		{ "0.0.256", -1, 0 }, { "1.2", -1, 0 }, { "1.2.3.4", -1, 0 },
		{ "1..3", -1, 0 }, { ".1.2", -1, 0 }, { "1.2.", -1, 0 },
		{ "", -1, 0 }, { "-1", -1, 0 }, { " 1", -1, 0 },
		{ "1.-2.3", -1, 0 }, { "1x", -1, 0 }, { "1.2.3x", -1, 0 } };
	uint32_t	v;
	size_t		i;
	int		ok = 1;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		v = 0xa5a5a5a5;
		if (keys_image_version(t[i].s, &v) != t[i].rv ||
		    (t[i].rv == 0 && v != t[i].v)) {
			printf("    version \"%s\": not as wanted\n", t[i].s);
			ok = 0;
		}
	}
	tally_check(ok, "image version: whole numbers and a.b.c, at and past "
	    "each bound, and what is neither");
}

/*
 * The master left on the stack by a hash of it: TweetNaCl's
 * crypto_hash keeps the last block in x[] and each block's words in w[]
 * (loaded big-endian).  After the call, the frames it freed are read
 * back below residue_left's own (called from the same frame, the
 * hashes' frames lie under it): any 8 bytes of the master, as they were
 * or word-swapped, is a copy left.
 */
#define RESIDUE_SPAN	16384
static const uint8_t	residue_master[KEYS_MASTER_LEN] = {
	0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6, 0x07, 0x18,
	0x29, 0x3a, 0x4b, 0x5c, 0x6d, 0x7e, 0x8f, 0x90,
	0x13, 0x24, 0x35, 0x46, 0x57, 0x68, 0x79, 0x8a,
	0x9b, 0xac, 0xbd, 0xce, 0xdf, 0xe0, 0xf1, 0x02
};

static int __attribute__((noinline))
residue_left(void)
{
	static uint8_t		 w[8];	/* not on the stack read */
	const volatile uint8_t	*probe = (const volatile uint8_t *)
				    __builtin_frame_address(0) - RESIDUE_SPAN;
	size_t			 i, k, b;
	int			 swap, same;

	for (k = 0; k + 8 <= KEYS_MASTER_LEN; k += 8)
		for (swap = 0; swap < 2; swap++) {
			for (b = 0; b < 8; b++)
				w[b] = residue_master[k + (swap ? 7 - b : b)];
			for (i = 0; i + 8 <= RESIDUE_SPAN; i++) {
				same = 1;
				for (b = 0; b < 8 && same; b++)
					same = probe[i + b] == w[b];
				if (same)
					return (1);
			}
		}
	return (0);
}

static void __attribute__((noinline))
residue_blob_key(void)
{
	uint8_t	salt[16] = { 0 }, key[KEYS_KEK_LEN];

	(void)keys_blob_key(residue_master, "keys.cfg", salt, sizeof(salt),
	    key);
}

static void __attribute__((noinline))
residue_data_key(void)
{
	uint8_t	key[KEYS_DATA_KEY_LEN];

	(void)keys_data_key(residue_master, "home-marco", key);
}

static void __attribute__((noinline))
residue_point_name(void)
{
	char	n[KEYS_POINT_NAME_LEN + 1];

	(void)keys_point_name(residue_master, "home-marco", "20261025T10Z", n);
}

static void
test_hash_residue(void)
{
	residue_point_name();
	tally_check(!residue_left(),
	    "residue: a point's name leaves no master on "
	    "the stack");
	residue_blob_key();
	tally_check(!residue_left(),
	    "residue: keys_blob_key leaves no master on "
	    "the stack");
	residue_data_key();
	tally_check(!residue_left(),
	    "residue: keys_data_key leaves no master on "
	    "the stack");
}

/*
 * byol's TOTP code (keys_totp.c): RFC 6238's SHA-1 answers (Appendix B,
 * the secret "12345678901234567890"), their last 6 digits; a UTC date
 * in seconds; the secret in base32 as a phone takes it.
 */
static void
kat_totp(void)
{
	static const uint8_t	sec[KEYS_TOTP_LEN] = "12345678901234567890";
	static const struct {
		uint64_t	t;
		uint32_t	code;
	} v[] = {
		{ 59, 287082 }, { 1111111109, 81804 }, { 1111111111, 50471 },
		{ 1234567890, 5924 }, { 2000000000, 279037 },
		{ 20000000000ULL, 353130 },
	};
	char		b32[KEYS_TOTP_B32_LEN + 1];
	uint8_t		back[KEYS_TOTP_LEN];
	size_t		i;
	int		ok = 1;

	for (i = 0; i < sizeof(v) / sizeof(v[0]); i++)
		if (keys_totp(sec, v[i].t) != v[i].code)
			ok = 0;
	tally_check(ok, "totp: RFC 6238's SHA-1 codes, 6 digits");
	tally_check(keys_totp_time(1970, 1, 1, 0, 0, 59) == 59 &&
	    keys_totp_time(2009, 2, 13, 23, 31, 30) == 1234567890 &&
	    keys_totp_time(2033, 5, 18, 3, 33, 20) == 2000000000 &&
	    keys_totp_time(2000, 2, 29, 12, 0, 0) == 951825600 &&
	    keys_totp_time(1999, 12, 31, 23, 59, 59) == 946684799,
	    "totp: a UTC date in seconds, a leap day and a year's end");
	/* RFC 6238's 59 s: 287082; its steps either side, not two away. */
	tally_check(keys_totp_check(sec, "287 082", 59) &&
	    keys_totp_check(sec, "287082", 59 + KEYS_TOTP_STEP) &&
	    keys_totp_check(sec, " 287 082 ", 59 - KEYS_TOTP_STEP) &&
	    !keys_totp_check(sec, "287082", 59 + 2 * KEYS_TOTP_STEP) &&
	    !keys_totp_check(sec, "287083", 59) &&
	    !keys_totp_check(sec, "28708", 59) &&
	    !keys_totp_check(sec, "2870820", 59) &&
	    !keys_totp_check(sec, "287a082", 59) &&
	    !keys_totp_check(sec, "", 59),
	    "totp: a typed code: six digits, its step or one either side");
	tally_check(keys_totp_b32(sec, b32) == KEYS_TOTP_B32_LEN &&
	    strcmp(b32, "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ") == 0,
	    "totp: the secret in base32, 32 letters");
	memset(back, 0, sizeof(back));
	tally_check(keys_totp_b32_decode(b32, back) == 0 &&
	    memcmp(back, sec, sizeof(sec)) == 0,
	    "totp: base32 back to the secret");
	b32[5] = '1';
	tally_check(keys_totp_b32_decode(b32, back) == -1 &&
	    keys_totp_b32_decode("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJ", back) ==
	    -1 &&
	    keys_totp_b32_decode("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQA", back) ==
	    -1 &&
	    keys_totp_b32_decode("gezdgnbvgy3tqojqgezdgnbvgy3tqojq", back) ==
	    -1,
	    "totp: base32 refused: a bad letter, short, long, lower case");
}

int
main(void)
{
	struct sigaction	sa;
	struct keys_wrap	kw, kw2;
	uint8_t			disk[KEYS_DISK_KEY_LEN];
	uint8_t			master[KEYS_MASTER_LEN], decoy[KEYS_MASTER_LEN];
	uint8_t			out[KEYS_MASTER_LEN];
	uint8_t			buf[KEYS_WRAP_WIRE_LEN];
	uint8_t			id1[KEYS_ID_LEN], id2[KEYS_ID_LEN];

	tally_plan(404);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	kat_sha512();
	kat_totp();
	test_hash_residue();
	kat_poly1305();
	kat_ed25519();
	kat_secretbox();
	test_secretbox_tweetnacl();

	/* Two-key crypto core */
	test_sign_keypair();
	test_image_sign();
	test_signify();
	test_image_version();
	test_data_key();
	test_tt_master();
	test_tt_dir();
	/* Screen-unlock hash + stub->dom0 handoff codec */
	test_screen_hash();
	test_handoff();
	test_handoff_cpio();
	test_rootkey_cpio();
	/* A/B slots on one master */
	test_ab_slots();
	/* The lay-down: a sealed config per world */
	test_config();
	/* The machine's firmware, one blob for every world */
	test_firmware();
	test_member_tag();
	test_hotplug_tag();
	test_keymap_cpio();

	/* --- AEAD directly (with associated data) --- */
	{
		uint8_t	key[32], nonce[AEAD_NONCE_LEN], aad[8], pt[32], ct[32], tag[16];
		uint8_t	back[32];

		memset(key, 0x11, sizeof(key));
		memset(nonce, 0x22, sizeof(nonce));
		memset(aad, 0x33, sizeof(aad));
		memset(pt, 0xab, sizeof(pt));
		tally_check(aead_seal(key, nonce, aad, sizeof(aad), pt,
		    sizeof(pt),
		    ct, tag) == 0, "AEAD seal succeeds");
		tally_check(!eq(ct, pt, sizeof(pt)),
		    "AEAD ciphertext differs from plaintext");
		tally_check(aead_open(key, nonce, aad, sizeof(aad), ct,
		    sizeof(ct),
		    tag, back) == 0 && eq(back, pt, sizeof(pt)),
		    "AEAD open recovers the plaintext");
		/* A different aad must fail: the binding is authenticated. */
		aad[0] ^= 0x01;
		tally_check(aead_open(key, nonce, aad, sizeof(aad), ct,
		    sizeof(ct),
		    tag, back) == -1, "AEAD rejects a changed aad");
		aad[0] ^= 0x01;
		tag[0] ^= 0x80;
		tally_check(aead_open(key, nonce, aad, sizeof(aad), ct,
		    sizeof(ct),
		    tag, back) == -1, "AEAD rejects a flipped tag");
		tag[0] ^= 0x80;
		ct[3] ^= 0x01;
		tally_check(aead_open(key, nonce, aad, sizeof(aad), ct,
		    sizeof(ct),
		    tag, back) == -1, "AEAD rejects flipped ciphertext");
		/* An over-cap length is refused, not silently no-op'd. */
		tally_check(aead_seal(key, nonce, aad, sizeof(aad), pt,
		    AEAD_MAX_PT + 1,
		    ct, tag) == -1, "AEAD seal refuses an over-cap length");
	}

	/* --- keys.wrap: the round trip, bound to a container id --- */
	memset(id1, 0xA1, sizeof(id1));
	if (keys_gen_master(master) != 0)
		errx(1, "keys_gen_master");
	keys_init(&kw);
	tally_check(keys_set_id(&kw, id1, KEYS_ID_LEN) == 0,
	    "the container id is set");
	tally_check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, "marco",
	    "correct horse", R) == 0, "a password slot is added at index 0");
	tally_check(keys_unwrap(&kw, "marco", "correct horse", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the right credential unwraps the master");

	/* --- wrong password, and wrong username with the right password --- */
	tally_check(keys_unwrap(&kw, "marco", "wrong", out) == -1,
	    "a wrong password is refused");
	tally_check(all_zero(out, KEYS_MASTER_LEN),
	    "master_out is cleared after a failed unwrap");
	tally_check(keys_unwrap(&kw, "eve", "correct horse", out) == -1,
	    "the username is bound: right password, wrong user is refused");

	/* --- a rescue credential is just another username on the same master
	 *     (marco, marcob, rescue all reach M_real, so
	 *     rescue can open every world-slot to migrate a->b) --- */
	tally_check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, "rescue",
	    "0000-1111-2222", R) == 1, "a rescue credential is added at index 1");
	tally_check(keys_unwrap(&kw, "rescue", "0000-1111-2222", out) == 1 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the rescue credential unwraps the same real-world master (slot 1)");

	/* --- password change: re-wrap, same master, old credential dies --- */
	tally_check(keys_rewrap(&kw, 0, master, "marco", "new passphrase",
	    R) == 0,
	    "slot 0 re-wraps under a new password");
	tally_check(keys_unwrap(&kw, "marco", "correct horse", out) == -1,
	    "the old password no longer unwraps");
	tally_check(keys_unwrap(&kw, "marco", "new passphrase", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the new password unwraps the same master (no re-encryption)");

	/* --- a second (duress) world: a different master, same file --- */
	if (keys_gen_master(decoy) != 0)
		errx(1, "keys_gen_master decoy");
	tally_check(!eq(decoy, master, KEYS_MASTER_LEN),
	    "the duress master differs");
	tally_check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, decoy, "marco",
	    "under duress", R) == 2, "a second password world is added");
	tally_check(keys_unwrap(&kw, "marco", "new passphrase", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the real credential still unwraps the real master");
	tally_check(keys_unwrap(&kw, "marco", "under duress", out) == 2 &&
	    eq(out, decoy, KEYS_MASTER_LEN),
	    "the duress credential unwraps its own master (world selector)");

	/* --- tamper: flip a byte of a slot's wrapped master --- */
	{
		struct keys_wrap	t = kw;

		t.slot[0].wrapped[0] ^= 0x01;
		tally_check(keys_unwrap(&t, "marco", "new passphrase",
		    out) == -1,
		    "a tampered slot is rejected by the AEAD");
	}

	/* --- the id binds the container to its blob --- */
	{
		struct keys_wrap	a, b;

		memset(id2, 0xB2, sizeof(id2));
		keys_init(&a);
		(void)keys_set_id(&a, id1, KEYS_ID_LEN);
		(void)keys_slot_add(&a, KEYS_SLOT_PASSWORD, master, "u", "p", R);
		keys_init(&b);
		(void)keys_set_id(&b, id2, KEYS_ID_LEN);
		b.slot[0] = a.slot[0];		/* paste the slot across ids */
		b.nslots = 1;
		tally_check(keys_unwrap(&a, "u", "p", out) == 0 &&
		    eq(out, master, KEYS_MASTER_LEN),
		    "a slot unwraps in its own container");
		tally_check(keys_unwrap(&b, "u", "p", out) == -1,
		    "a slot pasted into a different-id container refuses (blob binding)");
	}

	/* --- an unbound (zero-id) container refuses to add a slot --- */
	{
		struct keys_wrap	z;

		keys_init(&z);		/* id left all-zero */
		tally_check(keys_slot_add(&z, KEYS_SLOT_PASSWORD, master, "u",
		    "p", R)
		    == -1, "a zero-id container refuses a slot (no silent unbind)");
		tally_check(keys_set_id(&z, id1, KEYS_ID_LEN) == 0 &&
		    keys_slot_add(&z, KEYS_SLOT_PASSWORD, master, "u", "p", R)
		    == 0, "once the id is set, the slot is accepted");
	}

	/* --- the slot table fills and then refuses --- */
	{
		struct keys_wrap	f;
		int			i, rv, added = 0;

		keys_init(&f);
		(void)keys_set_id(&f, id1, KEYS_ID_LEN);
		for (i = 0; i < KEYS_MAX_SLOTS; i++) {
			rv = keys_slot_add(&f, KEYS_SLOT_PASSWORD, master, "u",
			    "p", R);
			if (rv >= 0)
				added++;
		}
		tally_check(added == KEYS_MAX_SLOTS,
		    "the table fills to KEYS_MAX_SLOTS");
		tally_check(keys_slot_add(&f, KEYS_SLOT_PASSWORD, master, "u",
		    "p", R)
		    == -1, "a full table refuses another slot");
	}

	/* --- serialize / deserialize round-trip (carries the id) --- */
	tally_check(keys_serialize(&kw, buf, sizeof(buf)) == 0,
	    "serialize writes no container without the TOTP mark");
	memset(disk, 0x5d, sizeof(disk));
	keys_totp_mark(&kw, disk, 0, NULL);
	tally_check(keys_serialize(&kw, buf, sizeof(buf)) ==
	    KEYS_WRAP_MARKED_LEN, "serialize, no layout: the wire as before");
	tally_check(keys_deserialize(&kw2, buf, KEYS_WRAP_MARKED_LEN) == 0 &&
	    kw2.layout[0] == '\0', "deserialize accepts it: no layout, US");
	tally_check(eq(kw2.id, id1, KEYS_ID_LEN),
	    "the id survives the round-trip");
	tally_check(keys_unwrap(&kw2, "marco", "new passphrase", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the deserialized container still unwraps");
	/* The layout, in clear after the mark: written, read, and kept. */
	(void)strlcpy(kw.layout, "de", sizeof(kw.layout));
	tally_check(keys_serialize(&kw, buf, sizeof(buf)) == KEYS_WRAP_WIRE_LEN &&
	    keys_deserialize(&kw2, buf, sizeof(buf)) == 0 &&
	    strcmp(kw2.layout, "de") == 0, "a layout: the longer wire, read back");
	buf[KEYS_WRAP_MARKED_LEN + 8] = 'D';
	tally_check(keys_deserialize(&kw2, buf, sizeof(buf)) == -1,
	    "a layout not a-z refused");
	buf[KEYS_WRAP_MARKED_LEN + 8] = 'd';
	buf[KEYS_WRAP_WIRE_LEN - 1] = 'x';
	tally_check(keys_deserialize(&kw2, buf, sizeof(buf)) == -1 &&
	    keys_deserialize(&kw2, buf, KEYS_WRAP_MARKED_LEN + 1) == -1,
	    "a layout not NUL-padded, or a wire cut in it, refused");
	buf[KEYS_WRAP_WIRE_LEN - 1] = '\0';
	kw.layout[0] = '\0';
	(void)keys_serialize(&kw, buf, sizeof(buf));

	/* --- the TOTP mark: off, on, a seal taken off, a MAC broken --- */
	{
		struct keys_wrap	m;
		uint8_t			sb[KEYS_WRAP_WIRE_LEN];
		uint8_t			seal[KEYS_HASH_LEN];
		uint8_t			other[KEYS_DISK_KEY_LEN];

		memset(seal, 0x7e, sizeof(seal));
		memset(other, 0x5e, sizeof(other));
		tally_check(keys_deserialize(&m, buf, KEYS_WRAP_MARKED_LEN) == 0 &&
		    keys_totp_mark_check(&m, disk, NULL) == 0 &&
		    keys_totp_mark_check(&m, disk, seal) == -1,
		    "totp mark: off: no seal checks off, a seal refused");
		keys_totp_mark(&m, disk, 1, seal);
		tally_check(keys_serialize(&m, sb, sizeof(sb)) ==
		    KEYS_WRAP_MARKED_LEN && keys_deserialize(&m, sb,
		    KEYS_WRAP_MARKED_LEN) == 0 && keys_totp_mark_check(&m, disk,
		    seal) == 1, "totp mark: on, the seal it names: on");
		tally_check(keys_totp_mark_check(&m, disk, NULL) == -1,
		    "totp mark: on, the seal taken off: refused");
		seal[0] ^= 1;
		tally_check(keys_totp_mark_check(&m, disk, seal) == -1,
		    "totp mark: on, another seal: refused");
		seal[0] ^= 1;
		tally_check(keys_totp_mark_check(&m, other, seal) == -1,
		    "totp mark: another disk key's MAC: refused");
		/* Off written over on without the disk key: the MAC fails. */
		sb[KEYS_WRAP_BASE_LEN + 8] = 0;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_MARKED_LEN) == 0 &&
		    keys_totp_mark_check(&m, disk, NULL) == -1,
		    "totp mark: on turned off by hand: the MAC refuses it");
		sb[KEYS_WRAP_BASE_LEN + 8] = 1;
		sb[KEYS_WRAP_MARKED_LEN - 1] ^= 1;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_MARKED_LEN) == 0 &&
		    keys_totp_mark_check(&m, disk, seal) == -1,
		    "totp mark: a MAC byte changed: refused");
		sb[KEYS_WRAP_MARKED_LEN - 1] ^= 1;
		/* The id is in the MAC: the mark moved to another container. */
		sb[16] ^= 1;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_MARKED_LEN) == 0 &&
		    keys_totp_mark_check(&m, disk, seal) == -1,
		    "totp mark: under another container id: refused");
		sb[16] ^= 1;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_BASE_LEN) ==
		    -2, "totp mark: a keys.wrap without it: said older");
		sb[0] ^= 1;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_BASE_LEN) ==
		    -1, "totp mark: slots alone, bad magic: not a keys.wrap");
		sb[0] ^= 1;
		sb[KEYS_WRAP_BASE_LEN] ^= 1;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_MARKED_LEN) == -1,
		    "totp mark: its magic changed: refused");
		sb[KEYS_WRAP_BASE_LEN] ^= 1;
		sb[KEYS_WRAP_BASE_LEN + 8] = 2;
		tally_check(keys_deserialize(&m, sb, KEYS_WRAP_MARKED_LEN) == -1,
		    "totp mark: on neither 0 nor 1: refused");
	}

	/* --- deserialize rejects malformed containers --- */
	{
		uint8_t	bad[KEYS_WRAP_WIRE_LEN];
		size_t	slot0 = 8 + 4 + 4 + KEYS_ID_LEN;   /* first slot offset */

		/* A weaponized rounds (0xFFFFFFFF) would hang bcrypt at unlock. */
		memcpy(bad, buf, sizeof(bad));
		bad[slot0 + 1] = 0xff; bad[slot0 + 2] = 0xff;
		bad[slot0 + 3] = 0xff; bad[slot0 + 4] = 0xff;
		tally_check(keys_deserialize(&kw2, bad, sizeof(bad)) == -1,
		    "deserialize rejects an out-of-band rounds (DoS guard)");

		/* An unknown slot type. */
		memcpy(bad, buf, sizeof(bad));
		bad[slot0] = 0x7f;
		tally_check(keys_deserialize(&kw2, bad, sizeof(bad)) == -1,
		    "deserialize rejects an unknown slot type");

		/* A bad magic. */
		memcpy(bad, buf, sizeof(bad));
		bad[0] ^= 0xff;
		tally_check(keys_deserialize(&kw2, bad, sizeof(bad)) == -1,
		    "deserialize rejects a bad magic");
	}

	/* --- the TPM slot: the master under the key the TPM seals --- */
	{
		struct keys_wrap	t, t2;
		uint8_t			kek[KEYS_KEK_LEN], kek2[KEYS_KEK_LEN];
		uint8_t			tb[KEYS_WRAP_WIRE_LEN];
		size_t			slot1 = 8 + 4 + 4 + KEYS_ID_LEN +
					    (1 + 4 + KEYS_SALT_LEN + KEYS_NONCE_LEN +
					    KEYS_MASTER_LEN + KEYS_TAG_LEN);
		int			ti;

		memset(kek, 0x42, sizeof(kek));
		memset(kek2, 0x43, sizeof(kek2));
		keys_init(&t);
		(void)keys_set_id(&t, id1, KEYS_ID_LEN);
		(void)keys_slot_add(&t, KEYS_SLOT_PASSWORD, master, "u", "p",
		    R);
		ti = keys_slot_add_tpm(&t, master, kek);
		tally_check(ti == 1 && t.slot[1].type == KEYS_SLOT_TPM &&
		    t.slot[1].rounds == 0, "tpm: the slot added, rounds 0");
		tally_check(keys_slot_add_tpm(&t, master, kek) == -1,
		    "tpm: a second TPM slot refused");
		tally_check(keys_unwrap_tpm(&t, kek, out) == 1 &&
		    eq(out, master, KEYS_MASTER_LEN),
		    "tpm: the TPM's key opens the master");
		tally_check(keys_unwrap_tpm(&t, kek2, out) == -1 &&
		    all_zero(out, KEYS_MASTER_LEN),
		    "tpm: another key opens nothing, the master zero");
		tally_check(keys_unwrap(&t, "u", "p", out) == 0 &&
		    eq(out, master, KEYS_MASTER_LEN),
		    "tpm: the password opens its own slot, the TPM's beside it");
		tally_check(keys_rewrap(&t, 1, master, "u", "p", R) == -1 &&
		    keys_rewrap_tpm_password(&t, 1, master, kek, "u", "p",
		    R) == -1 &&
		    keys_slot_add(&t, KEYS_SLOT_TPM, master, "u", "p", R) ==
		    -1, "tpm: no password wraps a TPM slot");
		keys_totp_mark(&t, disk, 0, NULL);
		tally_check(keys_serialize(&t, tb, sizeof(tb)) ==
		    KEYS_WRAP_MARKED_LEN && keys_deserialize(&t2, tb,
		    KEYS_WRAP_MARKED_LEN) == 0 && keys_unwrap_tpm(&t2, kek,
		    out) == 1 && eq(out, master, KEYS_MASTER_LEN),
		    "tpm: it opens after a round trip");
		tb[slot1 + 1] = KEYS_MIN_ROUNDS;
		tally_check(keys_deserialize(&t2, tb, sizeof(tb)) == -1,
		    "tpm: a TPM slot with rounds refused");
		tb[slot1 + 1] = 0;
		tb[slot1] = KEYS_SLOT_TPM_PASSWORD;
		tally_check(keys_deserialize(&t2, tb, sizeof(tb)) == -1,
		    "tpm: a TPM-and-password slot with no rounds refused");
		tb[slot1] = 2;
		tally_check(keys_deserialize(&t2, tb, sizeof(tb)) == -1,
		    "tpm: 2, the old RECOVERY, still refused");
	}

	/*
	 * --- D: the TPM and the password, each slot (user, password) mixed
	 * with the TPM's key; the recovery phrase a password-like slot ---
	 */
	{
		static const char	phr[] = "legal winner thank year wave "
		    "sausage worth useful legal winner thank yellow";
		static const char	typed[] = "LEGA\twinn thank year wave "
		    "saus worth usef  legal\nwinner than yell";
		struct keys_wrap	d, d2;
		uint8_t			kek[KEYS_KEK_LEN], kek2[KEYS_KEK_LEN];
		uint8_t			db[KEYS_WRAP_WIRE_LEN];
		uint8_t			mk1[KEYS_PHRASE_MARK_LEN];
		uint8_t			mk2[KEYS_PHRASE_MARK_LEN];
		uint8_t			mk3[KEYS_PHRASE_MARK_LEN];
		int			du, dr, dc;

		memset(kek, 0x42, sizeof(kek));
		memset(kek2, 0x43, sizeof(kek2));
		keys_init(&d);
		(void)keys_set_id(&d, id1, KEYS_ID_LEN);
		du = keys_slot_add_tpm_password(&d, master, kek, "u", "p", R);
		dr = keys_slot_add_tpm_password(&d, master, kek,
		    KEYS_RESCUE_USER, "p", R);
		tally_check(keys_slot_add(&d, KEYS_SLOT_RECOVERY_CODE, master,
		    KEYS_RECOVERY_USER, "code", R) == -1 && d.nslots == 2,
		    "d: a recovery slot of no phrase refused");
		dc = keys_slot_add(&d, KEYS_SLOT_RECOVERY_CODE, master,
		    KEYS_RECOVERY_USER, phr, R);
		tally_check(du == 0 && dr == 1 && dc == 2 &&
		    d.slot[0].type == KEYS_SLOT_TPM_PASSWORD &&
		    d.slot[0].rounds == KEYS_MIN_ROUNDS &&
		    d.slot[2].type == KEYS_SLOT_RECOVERY_CODE,
		    "d: two TPM-and-password slots and the recovery phrase");
		tally_check(keys_unwrap_tpm_password(&d, kek, "u", "p",
		    out) == 0 && eq(out, master, KEYS_MASTER_LEN) &&
		    keys_unwrap_tpm_password(&d, kek, KEYS_RESCUE_USER, "p",
		    out) == 1,
		    "d: the TPM's key and the password open the master");
		tally_check(keys_unwrap(&d, "u", "p", out) == -1 &&
		    all_zero(out, KEYS_MASTER_LEN),
		    "d: the password alone opens nothing");
		tally_check(keys_unwrap_tpm(&d, kek, out) == -1 &&
		    keys_unwrap_tpm_password(&d, kek2, "u", "p", out) == -1 &&
		    keys_unwrap_tpm_password(&d, kek, "u", "q", out) == -1 &&
		    all_zero(out, KEYS_MASTER_LEN),
		    "d: the TPM's key alone, another key, another password: "
		    "nothing");
		tally_check(keys_unwrap(&d, KEYS_RECOVERY_USER, phr, out) ==
		    2 && eq(out, master, KEYS_MASTER_LEN) &&
		    keys_unwrap_tpm_password(&d, kek, KEYS_RECOVERY_USER,
		    phr, out) == -1,
		    "d: the recovery phrase opens the master, with no TPM");
		tally_check(keys_unwrap(&d, KEYS_RECOVERY_USER, typed, out) ==
		    2 && eq(out, master, KEYS_MASTER_LEN) &&
		    keys_unwrap(&d, "u", phr, out) == -1,
		    "d: typed by four letters, any case or space, the same; "
		    "another login's, nothing");
		keys_phrase_mark(master, &d, mk1);
		keys_phrase_mark(master, &d, mk2);
		keys_phrase_mark(kek, &d, mk3);
		tally_check(eq(mk1, mk2, sizeof(mk1)) &&
		    !eq(mk1, mk3, sizeof(mk1)),
		    "d: the phrase mark the master's, the same twice");
		tally_check(keys_rewrap(&d, 0, master, "u", "n", R) == -1 &&
		    keys_rewrap_tpm_password(&d, 0, master, kek, "u", "n",
		    R) == 0 &&
		    keys_unwrap_tpm_password(&d, kek, "u", "n", out) == 0 &&
		    keys_unwrap_tpm_password(&d, kek, "u", "p", out) == -1,
		    "d: a new password rewraps with the TPM's key");
		keys_phrase_mark(master, &d, mk2);
		tally_check(!eq(mk1, mk2, sizeof(mk1)),
		    "d: D's slots made again: a mark from before shows nothing");
		keys_totp_mark(&d, disk, 0, NULL);
		tally_check(keys_serialize(&d, db, sizeof(db)) ==
		    KEYS_WRAP_MARKED_LEN && keys_deserialize(&d2, db,
		    KEYS_WRAP_MARKED_LEN) == 0 && keys_unwrap_tpm_password(&d2, kek,
		    "u", "n", out) == 0 && keys_unwrap(&d2,
		    KEYS_RECOVERY_USER, phr, out) == 2,
		    "d: it opens after a round trip");
	}

	/* Boot-blob derivations: deterministic, master-dependent, domain-separated. */
	{
		uint8_t	m1[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
		uint8_t	salt1[KEYS_SALT_LEN], salt2[KEYS_SALT_LEN];
		uint8_t	k1[KEYS_KEK_LEN], k2[KEYS_KEK_LEN], k3[KEYS_KEK_LEN];
		char	n1[KEYS_BLOB_NAME_LEN + 1], n1b[KEYS_BLOB_NAME_LEN + 1];
		char	n2[KEYS_BLOB_NAME_LEN + 1];
		size_t	i;

		for (i = 0; i < KEYS_MASTER_LEN; i++) {
			m1[i] = (uint8_t)i;
			m2[i] = (uint8_t)(i + 1);
		}
		for (i = 0; i < KEYS_SALT_LEN; i++) {
			salt1[i] = (uint8_t)(0xa0 + i);
			salt2[i] = (uint8_t)(0xb0 + i);
		}

		keys_blob_name(m1, KEYS_BLOB_BOOT, "marco", n1);
		keys_blob_name(m1, KEYS_BLOB_BOOT, "marco", n1b);
		keys_blob_name(m2, KEYS_BLOB_BOOT, "marco", n2);
		tally_check(strcmp(n1, n1b) == 0,
		    "blob_name is deterministic for one master");
		tally_check(strcmp(n1, n2) != 0,
		    "blob_name differs for a different master");
		tally_check(strlen(n1) == KEYS_BLOB_NAME_LEN &&
		    strspn(n1, "0123456789abcdef") == KEYS_BLOB_NAME_LEN,
		    "blob_name is exactly KEYS_BLOB_NAME_LEN lowercase hex");
		/* The disk blob's own label: unlinkable to the boot blob. */
		keys_blob_name(m1, KEYS_BLOB_DISK, NULL, n1b);
		tally_check(strcmp(n1, n1b) != 0 &&
		    strlen(n1b) == KEYS_BLOB_NAME_LEN &&
		    strspn(n1b, "0123456789abcdef") == KEYS_BLOB_NAME_LEN,
		    "disk blob_name is hex and differs from the boot name");
		keys_blob_name(m2, KEYS_BLOB_DISK, NULL, n2);
		tally_check(strcmp(n1b, n2) != 0,
		    "disk blob_name differs for a different master");
		{
			/*
			 * Pin the derivation (a KAT): disk name = hex(SHA-512(
			 * master || label)[:8]); boot name = hex(SHA-512(master
			 * || label || le64(ulen) || user)[:8]).  A silent label
			 * change would strand every installed world's blobs.
			 */
			static const uint8_t	le5[8] = { 5, 0, 0, 0, 0, 0, 0, 0 };
			uint8_t	in[KEYS_MASTER_LEN + 32], dg[64];
			char	want[KEYS_BLOB_NAME_LEN + 1];
			size_t	ll = strlen("swm-disk-blob-name"), j;

			memcpy(in, m1, KEYS_MASTER_LEN);
			memcpy(in + KEYS_MASTER_LEN, "swm-disk-blob-name", ll);
			crypto_hash(dg, in, KEYS_MASTER_LEN + ll);
			for (j = 0; j < KEYS_BLOB_NAME_LEN / 2; j++)
				(void)snprintf(want + 2 * j, 3, "%02x", dg[j]);
			tally_check(strcmp(n1b, want) == 0,
			    "disk blob_name = hex(SHA-512(master||label)[:8])");
			ll = strlen("swmstub-blob-name");
			memcpy(in + KEYS_MASTER_LEN, "swmstub-blob-name", ll);
			memcpy(in + KEYS_MASTER_LEN + ll, le5, sizeof(le5));
			memcpy(in + KEYS_MASTER_LEN + ll + 8, "marco", 5);
			crypto_hash(dg, in, KEYS_MASTER_LEN + ll + 8 + 5);
			for (j = 0; j < KEYS_BLOB_NAME_LEN / 2; j++)
				(void)snprintf(want + 2 * j, 3, "%02x", dg[j]);
			tally_check(strcmp(n1, want) == 0,
			    "boot blob_name = hex(SHA-512("
			    "master||label||le64(len)||user)[:8])");
		}

		tally_check(keys_blob_key(m1, n1, salt1, sizeof(salt1),
		    k1) == 0 &&
		    keys_blob_key(m1, n1, salt1, sizeof(salt1), k2) == 0 &&
		    memcmp(k1, k2, sizeof(k1)) == 0,
		    "blob_key is deterministic for one (master, name, salt)");
		tally_check(keys_blob_key(m1, n1, salt2, sizeof(salt2),
		    k3) == 0 &&
		    memcmp(k1, k3, sizeof(k1)) != 0,
		    "blob_key differs for a different salt");
		tally_check(keys_blob_key(m2, n1, salt1, sizeof(salt1),
		    k3) == 0 &&
		    memcmp(k1, k3, sizeof(k1)) != 0,
		    "blob_key differs for a different master");
		/* Domain separation: the name label and key label never collide. */
		tally_check(memcmp(k1, n1, KEYS_BLOB_NAME_LEN) != 0,
		    "blob_key and blob_name are domain-separated");
	}

	/* Boot-blob envelope: seal/open round-trip, and tamper/wrong-key/size. */
	{
		uint8_t	m1[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
		char	n1[KEYS_BLOB_NAME_LEN + 1];
		uint8_t	pt[200];
		uint8_t	sealed[sizeof(pt) + KEYS_BLOB_OVERHEAD];
		uint8_t	work[sizeof(pt) + KEYS_BLOB_OVERHEAD];
		uint8_t	*bpt;
		size_t	outlen, envlen, i;

		for (i = 0; i < KEYS_MASTER_LEN; i++) {
			m1[i] = (uint8_t)(0x40 + i);
			m2[i] = (uint8_t)(0x80 + i);
		}
		for (i = 0; i < sizeof(pt); i++)
			pt[i] = (uint8_t)(i * 7 + 1);
		keys_blob_name(m1, KEYS_BLOB_BOOT, "marco", n1);

		envlen = keys_blob_seal(m1, n1, pt, sizeof(pt), sealed,
		    sizeof(sealed));
		tally_check(envlen == sizeof(pt) + KEYS_BLOB_OVERHEAD,
		    "blob_seal returns the envelope length");
		tally_check(sealed[0] == KEYS_BLOB_VERSION,
		    "blob envelope carries the version byte");

		memcpy(work, sealed, envlen);
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == 0 &&
		    outlen == sizeof(pt) && eq(bpt, pt, sizeof(pt)),
		    "blob round-trips (seal -> open) with the right master/name");

		memcpy(work, sealed, envlen);
		tally_check(keys_blob_open(m2, n1, work, envlen, &bpt,
		    &outlen) == -1 &&
		    bpt == NULL, "blob_open rejects a wrong master");

		memcpy(work, sealed, envlen);
		tally_check(keys_blob_open(m1, "deadbeefdeadbeef", work, envlen,
		    &bpt,
		    &outlen) == -1, "blob_open rejects a renamed blob (filename)");

		memcpy(work, sealed, envlen);
		work[KEYS_BLOB_HDR_LEN] ^= 0x01;	/* flip a ciphertext byte */
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == -1,
		    "blob_open rejects tampered ciphertext");

		memcpy(work, sealed, envlen);
		work[envlen - 1] ^= 0x01;		/* flip a tag byte */
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == -1,
		    "blob_open rejects a tampered tag");

		memcpy(work, sealed, envlen);
		work[1] ^= 0x01;			/* flip a salt byte */
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == -1,
		    "blob_open rejects a tampered salt");

		memcpy(work, sealed, envlen);
		work[1 + KEYS_SALT_LEN] ^= 0x01;	/* flip a nonce byte */
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == -1,
		    "blob_open rejects a tampered nonce");

		memcpy(work, sealed, envlen);
		work[1 + KEYS_SALT_LEN + KEYS_NONCE_LEN] ^= 0x01; /* flip a ptlen byte */
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == -1,
		    "blob_open rejects a tampered ptlen field");

		memcpy(work, sealed, envlen);
		work[0] ^= 0xff;			/* bad version */
		tally_check(keys_blob_open(m1, n1, work, envlen, &bpt,
		    &outlen) == -1,
		    "blob_open rejects a bad version");

		memcpy(work, sealed, envlen);
		tally_check(keys_blob_open(m1, n1, work, envlen - 1, &bpt,
		    &outlen) == -1,
		    "blob_open rejects a size mismatch");
	}

	/*
	 * libc's arc4random_buf, not one of ours: libkeys once linked a weak
	 * one that wrote zeros, and it stood in for libc's in every binary
	 * that pulled bcrypt_pbkdf in -- this one, swmtool, libcrypt's
	 * callers.
	 */
	{
		uint8_t	r[32];
		size_t	i, nz = 0;

		memset(r, 0, sizeof(r));
		arc4random_buf(r, sizeof(r));
		for (i = 0; i < sizeof(r); i++)
			nz += r[i] != 0;
		tally_check(nz != 0,
		    "arc4random_buf is libc's: it gives no zeros");
	}

	return (tally_done());
}
