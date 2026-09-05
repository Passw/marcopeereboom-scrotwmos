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
 * SHA-256 (FIPS 180-4) over one buffer.  One implementation, two
 * readers, compiled from this source into each: the monitor hashes
 * the kernel and initramfs it opens for a VM and records them; the
 * VMM hashes the bytes it maps and holds them against the monitor's
 * digest, or the signed index's for the blob.  In-process rather
 * than sha256sum(1): the verifier's fork is the VMM's one exec today
 * and is to go when verification moves in-process
 * (doc/open-questions.html).  Small because
 * it hashes buffers bounded by a guest's RAM, far below the 2^61
 * bytes the length field allows.
 */

#ifndef _SHA256_H_
#define _SHA256_H_

#include <stddef.h>
#include <stdint.h>

#define SHA256_LEN	32
#define SHA256_HEX	(SHA256_LEN * 2 + 1)

void	sha256(const void *data, size_t len, uint8_t out[SHA256_LEN]);
/* The digest as 64 lowercase hex digits and a NUL. */
void	sha256_hex(const void *data, size_t len, char out[SHA256_HEX]);

#endif
