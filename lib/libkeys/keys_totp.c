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
 * keys_totp.c -- byol's two TOTP codes at boot (keys.h, "The TOTP
 * codes"): RFC 6238 over RFC 4226, HMAC-SHA-1, 30 s steps, 6 digits, the
 * parameters every phone app takes by default.  SHA-1 is OpenBSD's
 * (VENDOR/sha1.c); in an HMAC it is not the weak part.
 */

#include <sys/types.h>

#include <stdint.h>
#include <string.h>

#include "sha1.h"
#include "lib/libkeys/keys.h"

#define HMAC_BLOCK	64

/* RFC 4648's base32, the letters a phone takes a secret in. */
static const char	b32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

static void
hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen,
    uint8_t out[SHA1_DIGEST_LENGTH])
{
	SHA1_CTX	c;
	uint8_t		pad[HMAC_BLOCK];
	size_t		i;

	/* A key is KEYS_TOTP_LEN, never over a block: used as it is. */
	memset(pad, 0x36, sizeof(pad));
	for (i = 0; i < klen; i++)
		pad[i] ^= key[i];
	SHA1Init(&c);
	SHA1Update(&c, pad, sizeof(pad));
	SHA1Update(&c, msg, mlen);
	SHA1Final(out, &c);
	for (i = 0; i < sizeof(pad); i++)
		pad[i] ^= 0x36 ^ 0x5c;
	SHA1Init(&c);
	SHA1Update(&c, pad, sizeof(pad));
	SHA1Update(&c, out, SHA1_DIGEST_LENGTH);
	SHA1Final(out, &c);
	explicit_bzero(pad, sizeof(pad));
	explicit_bzero(&c, sizeof(c));
}

uint32_t
keys_totp(const uint8_t secret[KEYS_TOTP_LEN], uint64_t unixtime)
{
	uint8_t		msg[8], h[SHA1_DIGEST_LENGTH];
	uint64_t	step = unixtime / KEYS_TOTP_STEP;
	uint32_t	code;
	unsigned int	i, o;

	for (i = 0; i < 8; i++)
		msg[i] = (uint8_t)(step >> (56 - 8 * i));
	hmac_sha1(secret, KEYS_TOTP_LEN, msg, sizeof(msg), h);
	o = h[SHA1_DIGEST_LENGTH - 1] & 0x0f;
	code = ((uint32_t)(h[o] & 0x7f) << 24 | (uint32_t)h[o + 1] << 16 |
	    (uint32_t)h[o + 2] << 8 | h[o + 3]) % 1000000;
	explicit_bzero(h, sizeof(h));
	return (code);
}

uint64_t
keys_totp_time(unsigned int year, unsigned int mon, unsigned int day,
    unsigned int hour, unsigned int min, unsigned int sec)
{
	int64_t		y = year, era, yoe, d;
	unsigned int	m = mon;

	/* Days since 1970-01-01, the civil calendar's (H. Hinnant). */
	if (m <= 2)
		y--;
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = y - era * 400;
	d = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 +
	    (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + day - 1 - 719468;
	return ((uint64_t)(d * 86400 + hour * 3600 + min * 60 + sec));
}

int
keys_totp_check(const uint8_t secret[KEYS_TOTP_LEN], const char *typed,
    uint64_t unixtime)
{
	uint32_t	got = 0;
	unsigned int	i, n = 0;
	int		ok = 0;

	for (; *typed != '\0'; typed++)
		if (*typed >= '0' && *typed <= '9' && n++ < 6)
			got = got * 10 + (uint32_t)(*typed - '0');
		else if (*typed != ' ')
			return (0);
	if (n != 6)
		return (0);
	/* The phone's clock a step either way of this one. */
	unixtime -= KEYS_TOTP_STEP;
	for (i = 0; i < 3; i++, unixtime += KEYS_TOTP_STEP)
		ok |= keys_totp(secret, unixtime) == got;
	return (ok);
}

size_t
keys_totp_b32(const uint8_t secret[KEYS_TOTP_LEN],
    char out[KEYS_TOTP_B32_LEN + 1])
{
	unsigned int	bits = 0, acc = 0;
	size_t		i, n = 0;

	/* 160 bits are 32 letters exactly: no padding. */
	for (i = 0; i < KEYS_TOTP_LEN; i++) {
		acc = (acc << 8 | secret[i]) & 0xfff;
		for (bits += 8; bits >= 5; bits -= 5)
			out[n++] = b32[(acc >> (bits - 5)) & 0x1f];
	}
	out[n] = '\0';
	return (n);
}

int
keys_totp_b32_decode(const char *in, uint8_t secret[KEYS_TOTP_LEN])
{
	unsigned int	bits = 0, acc = 0, v;
	size_t		i, n = 0;

	for (i = 0; i < KEYS_TOTP_B32_LEN; i++) {
		for (v = 0; v < sizeof(b32) - 1 && b32[v] != in[i]; v++)
			;
		if (v == sizeof(b32) - 1)
			return (-1);
		acc = (acc << 5 | v) & 0xfff;
		if ((bits += 5) >= 8) {
			bits -= 8;
			secret[n++] = (uint8_t)(acc >> bits);
		}
	}
	return (in[i] == '\0' ? 0 : -1);
}
