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
 * Known-answer tests first: the vendored ChaCha20 keystream and Poly1305
 * MAC are pinned against published vectors (RFC 7539 A.1 #1, RFC 8439
 * 2.5.2), so a symmetric bug -- wrong counter word, wrong framing -- is
 * caught by an external reference, not merely by a self-consistent round
 * trip.  Then the AEAD, then the container: round trip, wrong credential,
 * username binding, recovery world, password-change re-wrap, decoy world,
 * tamper rejection, the id/AEAD blob binding (a slot pasted into a
 * different-id container refuses), master_out cleared on failure, the
 * slot table full, and deserialize rejecting a weaponized rounds or an
 * unknown type.  Links libkeys; low bcrypt rounds keep it fast.
 */

#include "lib/libkeys/keys.h"
#include "lib/libkeys/aead.h"

#include <err.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	30
#define R		4	/* bcrypt rounds: fast for tests */

/*
 * Minimal local prototypes for the vendored primitives, so the KATs link
 * against libkeys without dragging the VENDOR headers (and their
 * OpenBSD __bounded__ attributes) into this file.  The ABI matches
 * VENDOR/chacha.h and VENDOR/poly1305.h.
 */
struct chacha_ctx { unsigned int input[16]; };
void	chacha_keysetup(struct chacha_ctx *, const unsigned char *,
	    unsigned int);
void	chacha_ivsetup(struct chacha_ctx *, const unsigned char *,
	    const unsigned char *);
void	chacha_encrypt_bytes(struct chacha_ctx *, const unsigned char *,
	    unsigned char *, unsigned int);
void	poly1305_auth(unsigned char[16], const unsigned char *, size_t,
	    const unsigned char[32]);

static int	failures;
static int	tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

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
kat_chacha(void)
{
	/* RFC 7539 A.1 Test Vector #1: zero key, zero nonce/counter. */
	static const uint8_t want[64] = {
		0x76,0xb8,0xe0,0xad,0xa0,0xf1,0x3d,0x90,
		0x40,0x5d,0x6a,0xe5,0x53,0x86,0xbd,0x28,
		0xbd,0xd2,0x19,0xb8,0xa0,0x8d,0xed,0x1a,
		0xa8,0x36,0xef,0xcc,0x8b,0x77,0x0d,0xc7,
		0xda,0x41,0x59,0x7c,0x51,0x57,0x48,0x8d,
		0x77,0x24,0xe0,0x3f,0xb8,0xd8,0x4a,0x37,
		0x6a,0x43,0xb8,0xf4,0x15,0x18,0xa1,0x1c,
		0xc3,0x87,0xb6,0x69,0xb2,0xee,0x65,0x86
	};
	struct chacha_ctx	ctx;
	uint8_t			key[32] = { 0 }, iv[8] = { 0 }, ctr[8] = { 0 };
	uint8_t			zero[64] = { 0 }, out[64];

	chacha_keysetup(&ctx, key, 256);
	chacha_ivsetup(&ctx, iv, ctr);
	chacha_encrypt_bytes(&ctx, zero, out, 64);
	check(eq(out, want, 64),
	    "KAT: ChaCha20 zero-key keystream matches RFC 7539 A.1 #1");
}

static void
kat_chacha_ctr1(void)
{
	/*
	 * RFC 7539 A.1 Test Vector #2: zero key/nonce, initial counter 1.
	 * A different block from #1, so this actually pins the counter word
	 * (the all-zero vector alone would not catch a counter-position bug),
	 * and it is exactly the keystream block our data path uses (block 1).
	 */
	static const uint8_t want[64] = {
		0x9f,0x07,0xe7,0xbe,0x55,0x51,0x38,0x7a,
		0x98,0xba,0x97,0x7c,0x73,0x2d,0x08,0x0d,
		0xcb,0x0f,0x29,0xa0,0x48,0xe3,0x65,0x69,
		0x12,0xc6,0x53,0x3e,0x32,0xee,0x7a,0xed,
		0x29,0xb7,0x21,0x76,0x9c,0xe6,0x4e,0x43,
		0xd5,0x71,0x33,0xb0,0x74,0xd8,0x39,0xd5,
		0x31,0xed,0x1f,0x28,0x51,0x0a,0xfb,0x45,
		0xac,0xe1,0x0a,0x1f,0x4b,0x79,0x4d,0x6f
	};
	struct chacha_ctx	ctx;
	uint8_t			key[32] = { 0 }, iv[8] = { 0 };
	uint8_t			ctr[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
	uint8_t			zero[64] = { 0 }, out[64];

	chacha_keysetup(&ctx, key, 256);
	chacha_ivsetup(&ctx, iv, ctr);
	chacha_encrypt_bytes(&ctx, zero, out, 64);
	check(eq(out, want, 64),
	    "KAT: ChaCha20 counter=1 keystream matches RFC 7539 A.1 #2");
}

static void
kat_poly1305(void)
{
	/* RFC 8439 2.5.2. */
	static const uint8_t key[32] = {
		0x85,0xd6,0xbe,0x78,0x57,0x55,0x6d,0x33,
		0x7f,0x44,0x52,0xfe,0x42,0xd5,0x06,0xa8,
		0x01,0x03,0x80,0x8a,0xfb,0x0d,0xb2,0xfd,
		0x4a,0xbf,0xf6,0xaf,0x41,0x49,0xf5,0x1b
	};
	static const char msg[] = "Cryptographic Forum Research Group";
	static const uint8_t want[16] = {
		0xa8,0x06,0x1d,0xc1,0x30,0x51,0x36,0xc6,
		0xc2,0x2b,0x8b,0xaf,0x0c,0x01,0x27,0xa9
	};
	uint8_t	tag[16];

	poly1305_auth(tag, (const uint8_t *)msg, sizeof(msg) - 1, key);
	check(eq(tag, want, 16), "KAT: Poly1305 tag matches RFC 8439 2.5.2");
}

int
main(void)
{
	struct sigaction	sa;
	struct keys_wrap	kw, kw2;
	uint8_t			master[KEYS_MASTER_LEN], decoy[KEYS_MASTER_LEN];
	uint8_t			out[KEYS_MASTER_LEN];
	uint8_t			buf[KEYS_WRAP_WIRE_LEN];
	uint8_t			id1[KEYS_ID_LEN], id2[KEYS_ID_LEN];

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	kat_chacha();
	kat_chacha_ctr1();
	kat_poly1305();

	/* --- AEAD directly (with associated data) --- */
	{
		uint8_t	key[32], nonce[8], aad[8], pt[32], ct[32], tag[16];
		uint8_t	back[32];

		memset(key, 0x11, sizeof(key));
		memset(nonce, 0x22, sizeof(nonce));
		memset(aad, 0x33, sizeof(aad));
		memset(pt, 0xab, sizeof(pt));
		check(aead_seal(key, nonce, aad, sizeof(aad), pt, sizeof(pt),
		    ct, tag) == 0, "AEAD seal succeeds");
		check(!eq(ct, pt, sizeof(pt)),
		    "AEAD ciphertext differs from plaintext");
		check(aead_open(key, nonce, aad, sizeof(aad), ct, sizeof(ct),
		    tag, back) == 0 && eq(back, pt, sizeof(pt)),
		    "AEAD open recovers the plaintext");
		/* A different aad must fail: the binding is authenticated. */
		aad[0] ^= 0x01;
		check(aead_open(key, nonce, aad, sizeof(aad), ct, sizeof(ct),
		    tag, back) == -1, "AEAD rejects a changed aad");
		aad[0] ^= 0x01;
		tag[0] ^= 0x80;
		check(aead_open(key, nonce, aad, sizeof(aad), ct, sizeof(ct),
		    tag, back) == -1, "AEAD rejects a flipped tag");
		tag[0] ^= 0x80;
		ct[3] ^= 0x01;
		check(aead_open(key, nonce, aad, sizeof(aad), ct, sizeof(ct),
		    tag, back) == -1, "AEAD rejects flipped ciphertext");
		/* An over-cap length is refused, not silently no-op'd. */
		check(aead_seal(key, nonce, aad, sizeof(aad), pt, AEAD_MAX_PT + 1,
		    ct, tag) == -1, "AEAD seal refuses an over-cap length");
	}

	/* --- keys.wrap: the round trip, bound to a container id --- */
	memset(id1, 0xA1, sizeof(id1));
	if (keys_gen_master(master) != 0)
		errx(1, "keys_gen_master");
	keys_init(&kw);
	check(keys_set_id(&kw, id1, KEYS_ID_LEN) == 0, "the container id is set");
	check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, "marco",
	    "correct horse", R) == 0, "a password slot is added at index 0");
	check(keys_unwrap(&kw, "marco", "correct horse", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the right credential unwraps the master");

	/* --- wrong password, and wrong username with the right password --- */
	check(keys_unwrap(&kw, "marco", "wrong", out) == -1,
	    "a wrong password is refused");
	check(all_zero(out, KEYS_MASTER_LEN),
	    "master_out is cleared after a failed unwrap");
	check(keys_unwrap(&kw, "eve", "correct horse", out) == -1,
	    "the username is bound: right password, wrong user is refused");

	/* --- a rescue credential is just another username on the same master
	 *     (the family model: marco, marcob, rescue all reach M_real, so
	 *     rescue can open every world-slot to migrate a->b) --- */
	check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, "rescue",
	    "0000-1111-2222", R) == 1, "a rescue credential is added at index 1");
	check(keys_unwrap(&kw, "rescue", "0000-1111-2222", out) == 1 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the rescue credential unwraps the same real-world master (slot 1)");

	/* --- password change: re-wrap, same master, old credential dies --- */
	check(keys_rewrap(&kw, 0, master, "marco", "new passphrase", R) == 0,
	    "slot 0 re-wraps under a new password");
	check(keys_unwrap(&kw, "marco", "correct horse", out) == -1,
	    "the old password no longer unwraps");
	check(keys_unwrap(&kw, "marco", "new passphrase", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the new password unwraps the same master (no re-encryption)");

	/* --- a second (duress) world: a different master, same file --- */
	if (keys_gen_master(decoy) != 0)
		errx(1, "keys_gen_master decoy");
	check(!eq(decoy, master, KEYS_MASTER_LEN), "the duress master differs");
	check(keys_slot_add(&kw, KEYS_SLOT_PASSWORD, decoy, "marco",
	    "under duress", R) == 2, "a second password world is added");
	check(keys_unwrap(&kw, "marco", "new passphrase", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the real credential still unwraps the real master");
	check(keys_unwrap(&kw, "marco", "under duress", out) == 2 &&
	    eq(out, decoy, KEYS_MASTER_LEN),
	    "the duress credential unwraps its own master (world selector)");

	/* --- tamper: flip a byte of a slot's wrapped master --- */
	{
		struct keys_wrap	t = kw;

		t.slot[0].wrapped[0] ^= 0x01;
		check(keys_unwrap(&t, "marco", "new passphrase", out) == -1,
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
		check(keys_unwrap(&a, "u", "p", out) == 0 &&
		    eq(out, master, KEYS_MASTER_LEN),
		    "a slot unwraps in its own container");
		check(keys_unwrap(&b, "u", "p", out) == -1,
		    "a slot pasted into a different-id container refuses (blob binding)");
	}

	/* --- an unbound (zero-id) container refuses to add a slot --- */
	{
		struct keys_wrap	z;

		keys_init(&z);		/* id left all-zero */
		check(keys_slot_add(&z, KEYS_SLOT_PASSWORD, master, "u", "p", R)
		    == -1, "a zero-id container refuses a slot (no silent unbind)");
		check(keys_set_id(&z, id1, KEYS_ID_LEN) == 0 &&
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
		check(added == KEYS_MAX_SLOTS, "the table fills to KEYS_MAX_SLOTS");
		check(keys_slot_add(&f, KEYS_SLOT_PASSWORD, master, "u", "p", R)
		    == -1, "a full table refuses another slot");
	}

	/* --- serialize / deserialize round-trip (carries the id) --- */
	check(keys_serialize(&kw, buf, sizeof(buf)) == KEYS_WRAP_WIRE_LEN,
	    "serialize writes the fixed wire length");
	check(keys_deserialize(&kw2, buf, sizeof(buf)) == 0,
	    "deserialize accepts it");
	check(eq(kw2.id, id1, KEYS_ID_LEN), "the id survives the round-trip");
	check(keys_unwrap(&kw2, "marco", "new passphrase", out) == 0 &&
	    eq(out, master, KEYS_MASTER_LEN),
	    "the deserialized container still unwraps");

	/* --- deserialize rejects malformed containers --- */
	{
		uint8_t	bad[KEYS_WRAP_WIRE_LEN];
		size_t	slot0 = 8 + 4 + 4 + KEYS_ID_LEN;   /* first slot offset */

		/* A weaponized rounds (0xFFFFFFFF) would hang bcrypt at unlock. */
		memcpy(bad, buf, sizeof(bad));
		bad[slot0 + 1] = 0xff; bad[slot0 + 2] = 0xff;
		bad[slot0 + 3] = 0xff; bad[slot0 + 4] = 0xff;
		check(keys_deserialize(&kw2, bad, sizeof(bad)) == -1,
		    "deserialize rejects an out-of-band rounds (DoS guard)");

		/* An unknown slot type. */
		memcpy(bad, buf, sizeof(bad));
		bad[slot0] = 0x7f;
		check(keys_deserialize(&kw2, bad, sizeof(bad)) == -1,
		    "deserialize rejects an unknown slot type");

		/* A bad magic. */
		memcpy(bad, buf, sizeof(bad));
		bad[0] ^= 0xff;
		check(keys_deserialize(&kw2, bad, sizeof(bad)) == -1,
		    "deserialize rejects a bad magic");
	}

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
