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
 * What OpenBSD's libc gives sha1.c and pkcs5_pbkdf2.c, vendored
 * unchanged, and glibc does not, force-included before each (the
 * Makefile): sha1.c's block function's prototype, its internal header's;
 * DEF_WEAK, libc's symbol aliasing, nothing here; freezero.  Ours.
 */
#ifndef _VENDOR_OPENBSD_SHIM_H_
#define _VENDOR_OPENBSD_SHIM_H_

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void	__sha1_block(uint32_t state[5], const uint8_t *in, size_t num);
#define DEF_WEAK(x)
#define freezero(p, n)	do { explicit_bzero((p), (n)); free(p); } while (0)

#endif
