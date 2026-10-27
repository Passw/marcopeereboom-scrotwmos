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

#ifndef SIGNIFY_VERIFY_H
#define SIGNIFY_VERIFY_H

#include <stddef.h>
#include <stdint.h>

/*
 * signify Ed25519 verification, in process.  The message is verified
 * against the tree pubkey at pubpath and a detached signature the caller
 * holds open as sigfd (a regular file, signame in a refusal), both in
 * the OpenBSD signify format (a one-line "untrusted comment:" header,
 * then one base64 line: pkalg "Ed", 8-byte keynum, and the 32-byte key
 * or 64-byte signature).  The bytes verified are exactly the msg buffer
 * passed here.
 *
 * Returns 0 when the signature is valid over msg; -1 otherwise, with a
 * reason in err (which must be non-NULL).  A -1 covers a missing or
 * malformed pubkey/sig file, a keynum that is not the pubkey's, and a
 * signature that does not verify -- all of them a refusal to trust.
 */
int	signify_verify(const char *pubpath, int sigfd, const char *signame,
	    const uint8_t *msg, size_t msglen, char *err, size_t errlen);
/*
 * The same, the pubkey given as its decoded body (publen bytes: pkalg,
 * keynum, key), as a program that has its key built in holds it.
 */
int	signify_verify_key(const uint8_t *pub, size_t publen,
	    int sigfd, const char *signame, const uint8_t *msg, size_t msglen,
	    char *err, size_t errlen);

#endif /* SIGNIFY_VERIFY_H */
