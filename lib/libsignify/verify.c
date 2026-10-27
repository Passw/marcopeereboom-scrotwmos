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
 * In-process signify verification: the pkalg/keynum/key layout is here
 * (the comment header and base64 are file.c's); the Ed25519 and
 * SHA-512 are the vendored OpenBSD crypto (crypto_sign_ed25519_open).
 * This is the same check signify -V makes, done without a fork.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "file.h"
#include "verify.h"
#include "crypto_api.h"

#define PKALG		"Ed"
#define KEYNUMLEN	8
#define PUBHDR		10	/* pkalg[2] + keynum[8], the offset to the key */
#define PUBLEN		42	/* PUBHDR + 32-byte Ed25519 public key */
#define SIGLEN		74	/* PUBHDR + 64-byte Ed25519 signature */

_Static_assert(PUBLEN == PUBHDR + crypto_sign_ed25519_PUBLICKEYBYTES,
    "pubkey layout does not match the vendored crypto");
_Static_assert(SIGLEN == PUBHDR + crypto_sign_ed25519_BYTES,
    "signature layout does not match the vendored crypto");

int
signify_verify(const char *pubpath, int sigfd, const char *signame,
    const uint8_t *msg, size_t msglen, char *err, size_t errlen)
{
	uint8_t	pub[PUBLEN];
	int	pn;

	pn = signify_read(pubpath, pub, sizeof(pub), err, errlen);
	if (pn < 0)
		return (-1);
	return (signify_verify_key(pub, (size_t)pn, sigfd, signame, msg, msglen,
	    err, errlen));
}

int
signify_verify_key(const uint8_t *pub, size_t publen, int sigfd,
    const char *signame, const uint8_t *msg, size_t msglen, char *err,
    size_t errlen)
{
	unsigned long long outlen;
	uint8_t		 sig[SIGLEN];
	uint8_t		*sm, *out;
	size_t		 smlen;
	int		 sn, rv = -1;

	sn = signify_read_fd(sigfd, signame, sig, sizeof(sig), err, errlen);
	if (sn < 0)
		return (-1);
	if (publen != PUBLEN || sn != SIGLEN) {
		snprintf(err, errlen, "pubkey or signature is the wrong size");
		return (-1);
	}
	if (memcmp(pub, PKALG, 2) != 0 || memcmp(sig, PKALG, 2) != 0) {
		snprintf(err, errlen, "not an Ed25519 pubkey or signature");
		return (-1);
	}
	if (memcmp(pub + 2, sig + 2, KEYNUMLEN) != 0) {
		snprintf(err, errlen, "signature was made with a different key");
		return (-1);
	}

	/* crypto_sign_ed25519_open wants sig(64) || msg, and an out buffer
	 * of the same length; the recovered plaintext is discarded. */
	smlen = crypto_sign_ed25519_BYTES + msglen;
	sm = malloc(smlen);
	out = malloc(smlen);
	if (sm == NULL || out == NULL) {
		snprintf(err, errlen, "out of memory verifying the index");
		goto done;
	}
	memcpy(sm, sig + PUBHDR, crypto_sign_ed25519_BYTES);
	memcpy(sm + crypto_sign_ed25519_BYTES, msg, msglen);
	if (crypto_sign_ed25519_open(out, &outlen, sm, smlen,
	    pub + PUBHDR) != 0) {
		snprintf(err, errlen, "signature does not verify");
		goto done;
	}
	rv = 0;
done:
	free(sm);
	free(out);
	return (rv);
}
