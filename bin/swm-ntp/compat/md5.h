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
 * md5.h -- client.c reads it for an IPv6 server's reference id.  swm-ntp
 * takes IPv4 servers alone (compat.c: parse_config), so the functions
 * are never called; compat.c's abort if they are.  Ours.
 */

#include <stddef.h>
#include <stdint.h>

#define MD5_DIGEST_LENGTH	16
typedef struct { uint8_t unused; } MD5_CTX;
void	MD5Init(MD5_CTX *);
void	MD5Update(MD5_CTX *, const void *, size_t);
void	MD5Final(uint8_t *, MD5_CTX *);
