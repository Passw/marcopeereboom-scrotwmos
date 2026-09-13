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
 * In-process signify verification: the format parsing (the comment
 * header, base64, the pkalg/keynum/key layout) is here; the Ed25519 and
 * SHA-512 are the vendored OpenBSD crypto (crypto_sign_ed25519_open).
 * This is the same check signify -V makes, done without a fork.
 */

#include <sys/types.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/*
 * A signify file is a comment line then one base64 line -- a pubkey or a
 * detached signature runs well under 200 bytes.  Read up to this bound
 * and treat a file that fills it as "not a signify file"; the bound is
 * far above any real one, so the read-fills-buffer ambiguity at the very
 * top never touches a genuine file.
 */
#define RAW_MAX		4096

/* Standard base64 (RFC 4648) decode; returns bytes written, or -1. */
static int
b64_decode(const char *s, size_t slen, uint8_t *out, size_t outmax)
{
	static const char alpha[] =
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	signed char	rev[256];
	size_t		i, o = 0;
	int		val = 0, bits = 0;

	memset(rev, -1, sizeof(rev));
	for (i = 0; i < sizeof(alpha) - 1; i++)
		rev[(unsigned char)alpha[i]] = (signed char)i;
	for (i = 0; i < slen; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t')
			continue;
		if (rev[c] < 0)
			return (-1);
		val = (val << 6) | rev[c];
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (o >= outmax)
				return (-1);
			out[o++] = (uint8_t)((val >> bits) & 0xff);
		}
	}
	return ((int)o);
}

/*
 * Read a signify file and decode its base64 body (the line after the
 * "untrusted comment:" header) into out.  Returns the byte count, or -1
 * with a reason.
 */
static int
decode_file(const char *path, uint8_t *out, size_t outmax,
    char *err, size_t errlen)
{
	char	raw[RAW_MAX];
	char	*nl, *body, *end;
	ssize_t	n;
	size_t	got = 0;
	int	fd, r;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		snprintf(err, errlen, "%s: cannot open", path);
		return (-1);
	}
	while (got < sizeof(raw) - 1) {
		n = read(fd, raw + got, sizeof(raw) - 1 - got);
		if (n < 0) {
			snprintf(err, errlen, "%s: read error", path);
			(void)close(fd);
			return (-1);
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	(void)close(fd);
	if (got == 0 || got >= sizeof(raw) - 1) {
		snprintf(err, errlen, "%s: empty or too large for a signify file",
		    path);
		return (-1);
	}
	raw[got] = '\0';

	nl = memchr(raw, '\n', got);
	if (nl == NULL) {
		snprintf(err, errlen, "%s: no base64 line", path);
		return (-1);
	}
	body = nl + 1;
	end = memchr(body, '\n', (size_t)(raw + got - body));
	if (end == NULL)
		end = raw + got;
	r = b64_decode(body, (size_t)(end - body), out, outmax);
	if (r < 0)
		snprintf(err, errlen, "%s: malformed base64", path);
	return (r);
}

int
signify_verify(const char *pubpath, const char *sigpath,
    const uint8_t *msg, size_t msglen, char *err, size_t errlen)
{
	unsigned long long outlen;
	uint8_t		 pub[PUBLEN], sig[SIGLEN];
	uint8_t		*sm, *out;
	size_t		 smlen;
	int		 pn, sn, rv = -1;

	pn = decode_file(pubpath, pub, sizeof(pub), err, errlen);
	if (pn < 0)
		return (-1);
	sn = decode_file(sigpath, sig, sizeof(sig), err, errlen);
	if (sn < 0)
		return (-1);
	if (pn != PUBLEN || sn != SIGLEN) {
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
