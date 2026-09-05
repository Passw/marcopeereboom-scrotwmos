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
 * test_sha256 — the VMM's digest against NIST's SHA-256 examples
 * (the empty message, "abc", the two-block 56-byte message that
 * forces the padding into a second block, the four-block 112-byte
 * one, a million a's) and against sha256sum's answers for the shapes
 * a wrong implementation could still get right on those: the padding
 * boundaries 55, 56, 63, 64 and 119 bytes (the length fits the first
 * block; the 1 bit fits and the length does not; the 1 bit lands in
 * the last byte of a block; a full block then a block of padding;
 * the same one block later); a thousand bytes of a changing pattern,
 * fifteen distinct blocks, so hashing the wrong block shows; and two
 * mebibytes and change of one byte, so a length that loses its high
 * bytes shows — every kernel the VMM loads is longer than that.
 */

#include "lib/libdigest/sha256.h"

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

static int
is(const void *msg, size_t len, const char *want)
{
	char	got[SHA256_HEX];

	sha256_hex(msg, len, got);
	if (strcmp(got, want) != 0) {
		fprintf(stderr, "    got  %s\n    want %s\n", got, want);
		return (0);
	}
	return (1);
}

#define BIG	((2 << 20) + 33)

int
main(void)
{
	unsigned char	*big;
	unsigned char	 pattern[1000];
	char		 as[119];
	size_t		 i;

	fprintf(stderr, "--- test_sha256 ---\n");

	CHECK(is("", 0,
	    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
	    "the empty message");
	CHECK(is("abc", 3,
	    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
	    "abc");
	CHECK(is("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
	    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"),
	    "the 56-byte message whose padding needs a second block");
	CHECK(is("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
	    "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu", 112,
	    "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"),
	    "the 112-byte message, two blocks of data");

	big = malloc(1000000);
	if (big == NULL)
		err(1, "malloc");
	memset(big, 'a', 1000000);
	CHECK(is(big, 1000000,
	    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"),
	    "a million a's");
	free(big);

	memset(as, 'a', sizeof(as));
	CHECK(is(as, 55,
	    "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"),
	    "55 a's: the length still fits the first block");
	CHECK(is(as, 56,
	    "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"),
	    "56 a's: the 1 bit fits, the length needs a second block");
	CHECK(is(as, 63,
	    "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34"),
	    "63 a's: the 1 bit is the last byte of the block");
	CHECK(is(as, 64,
	    "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"),
	    "64 a's: a full block, then a block of padding");
	CHECK(is(as, 119,
	    "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb"),
	    "119 a's: the same boundary one block later");

	for (i = 0; i < sizeof(pattern); i++)
		pattern[i] = (unsigned char)i;
	CHECK(is(pattern, sizeof(pattern),
	    "a8af099bf2e878609558dbf69d8f88f4a31040a8cf84b549a0cfa912f12ffc3f"),
	    "a thousand bytes of a changing pattern: fifteen distinct blocks");

	big = malloc(BIG);
	if (big == NULL)
		err(1, "malloc");
	memset(big, 'a', BIG);
	CHECK(is(big, BIG,
	    "b9efe2a2a1037132e16a8f7610540a41e6050828fd6dffd5541f3b0f6d823ab7"),
	    "two mebibytes and 33 bytes: the length keeps its high bytes");
	free(big);

	/*
	 * In pieces: the same bytes fed in pieces of every size that
	 * straddles a block digest as one buffer does.  The launcher
	 * hashes the files it opens this way.
	 */
	{
		static const size_t	 piece[] = { 1, 63, 64, 65, 100, 4096 };
		static uint8_t		 v[10000];
		struct sha256_ctx	 c;
		uint8_t			 d[SHA256_LEN], one[SHA256_LEN];
		size_t			 k, off, n;
		int			 same = 1;

		for (k = 0; k < sizeof(v); k++)
			v[k] = (uint8_t)(k * 7 + 3);
		sha256(v, sizeof(v), one);
		for (k = 0; k < sizeof(piece) / sizeof(piece[0]) && same; k++) {
			sha256_init(&c);
			for (off = 0; off < sizeof(v); off += n) {
				n = piece[k];
				if (n > sizeof(v) - off)
					n = sizeof(v) - off;
				sha256_update(&c, v + off, n);
			}
			sha256_final(&c, d);
			same = memcmp(d, one, SHA256_LEN) == 0;
		}
		CHECK(same, "in pieces of 1, 63, 64, 65, 100 and 4096 bytes, "
		    "the digest is the one-shot's");
	}

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
