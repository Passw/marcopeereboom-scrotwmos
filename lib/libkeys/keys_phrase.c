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
 * keys_phrase.c -- the recovery phrase as words (keys.h, "The recovery
 * phrase"): 132 bits, the key and its 4-bit checksum, 11 bits a word.
 * The words and checksum are BIP-39's for 128 bits of entropy; the key
 * is not BIP-39's seed.
 */

#include <string.h>

#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_internal.h"

#define WORD_BITS	11
#define WORD_MAX	8	/* the list's longest word */
#define WORD_KEEP	4	/* letters that tell the words apart */
#define SUM_BITS	(KEYS_PHRASE_KEY_LEN * 8 / 32)	/* BIP-39's */
#define PHRASE_BYTES	(KEYS_PHRASE_KEY_LEN + 1)	/* and the sum's */

/* Arrays, not pointers: the stubs link this, and take no relocations. */
static const char words[][WORD_MAX + 1] = {
#include "bip39_english.h"
};
_Static_assert(sizeof(words) / sizeof(words[0]) == 1 << WORD_BITS,
    "the wordlist is 2048 words");
_Static_assert(KEYS_PHRASE_WORDS * WORD_BITS ==
    KEYS_PHRASE_KEY_LEN * 8 + SUM_BITS,
    "12 words hold the key and its checksum exactly");
_Static_assert(KEYS_PHRASE_MAX == KEYS_PHRASE_WORDS * (WORD_MAX + 1),
    "the longest phrase, its gaps and its NUL fill KEYS_PHRASE_MAX");

/*
 * The checksum: the first SUM_BITS of the key's SHA-256, as BIP-39's, at
 * the top of a byte.  The wipe takes the hash's context and schedule off
 * the stack.
 */
static uint8_t
phrase_sum(const uint8_t key[KEYS_PHRASE_KEY_LEN])
{
	uint8_t	dg[SHA256_LEN], c;

	sha256(key, KEYS_PHRASE_KEY_LEN, dg);
	keys_stack_wipe();
	c = dg[0] & (uint8_t)(0xff << (8 - SUM_BITS));
	explicit_bzero(dg, sizeof(dg));
	return (c);
}

void
keys_phrase_words(const uint8_t key[KEYS_PHRASE_KEY_LEN],
    char out[KEYS_PHRASE_MAX])
{
	uint8_t		b[PHRASE_BYTES];
	unsigned int	i, j, w, bit;
	size_t		n = 0, len;

	memcpy(b, key, KEYS_PHRASE_KEY_LEN);
	b[KEYS_PHRASE_KEY_LEN] = phrase_sum(key);
	for (i = 0; i < KEYS_PHRASE_WORDS; i++) {
		for (w = 0, j = 0; j < WORD_BITS; j++) {
			bit = i * WORD_BITS + j;
			w = w << 1 | ((b[bit / 8] >> (7 - bit % 8)) & 1);
		}
		len = strlen(words[w]);
		if (i > 0)
			out[n++] = ' ';
		memcpy(out + n, words[w], len);
		n += len;
	}
	out[n] = '\0';
	explicit_bzero(b, sizeof(b));
}

/* The word tok names, whole or by its first WORD_KEEP letters or more. */
static int
word_index(const char *tok, size_t len)
{
	unsigned int	i;

	for (i = 0; i < sizeof(words) / sizeof(words[0]); i++)
		if ((strlen(words[i]) == len || len >= WORD_KEEP) &&
		    strncmp(words[i], tok, len) == 0)
			return ((int)i);
	return (-1);
}

static int
is_space(char c)
{
	return (c == ' ' || c == '\t' || c == '\n' || c == '\r');
}

int
keys_phrase_parse(const char *s, uint8_t key[KEYS_PHRASE_KEY_LEN], int *bad)
{
	uint8_t		b[PHRASE_BYTES];
	char		tok[WORD_MAX + 1];
	unsigned int	nw = 0, j, bit;
	size_t		len;
	int		w, rv = -1;

	memset(b, 0, sizeof(b));
	explicit_bzero(key, KEYS_PHRASE_KEY_LEN);
	*bad = 0;
	for (;;) {
		while (is_space(*s))
			s++;
		if (*s == '\0')
			break;
		if (nw == KEYS_PHRASE_WORDS) {
			*bad = KEYS_PHRASE_WORDS + 1;
			goto out;
		}
		for (len = 0; s[len] != '\0' && !is_space(s[len]); len++)
			if (len < WORD_MAX)
				tok[len] = (s[len] >= 'A' && s[len] <= 'Z') ?
				    s[len] - 'A' + 'a' : s[len];
		s += len;
		if (len > WORD_MAX || (w = word_index(tok, len)) < 0) {
			*bad = (int)nw + 1;
			goto out;
		}
		for (j = 0; j < WORD_BITS; j++) {
			bit = nw * WORD_BITS + j;
			if ((w >> (WORD_BITS - 1 - j)) & 1)
				b[bit / 8] |= 1 << (7 - bit % 8);
		}
		nw++;
	}
	if (nw != KEYS_PHRASE_WORDS)
		goto out;
	if (phrase_sum(b) != b[KEYS_PHRASE_KEY_LEN]) {
		rv = -2;
		goto out;
	}
	memcpy(key, b, KEYS_PHRASE_KEY_LEN);
	rv = 0;
out:
	explicit_bzero(b, sizeof(b));
	explicit_bzero(tok, sizeof(tok));
	return (rv);
}

int
keys_phrase_canon(const char *s, char out[KEYS_PHRASE_MAX], int *bad)
{
	uint8_t	key[KEYS_PHRASE_KEY_LEN];
	int	rv;

	explicit_bzero(out, KEYS_PHRASE_MAX);
	if ((rv = keys_phrase_parse(s, key, bad)) == 0)
		keys_phrase_words(key, out);
	explicit_bzero(key, sizeof(key));
	return (rv);
}
