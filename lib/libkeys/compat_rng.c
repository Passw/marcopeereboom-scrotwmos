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
 * A WEAK arc4random_buf fallback for the one libc that lacks it (the older musl
 * in the dom0 build root).  The strong libc symbol (glibc >=2.36, newer musl)
 * always wins where present -- this is used only when no libc provides it.
 *
 * The sole caller is bcrypt_pbkdf's invalid-input error path, whose purpose is
 * "do not leave a usable key when the caller ignores the -1 return".  A scrub
 * to zeros meets that exactly (an all-zero key is not a valid derived key and
 * the return is already -1), and needs no RNG syscall -- so this never depends
 * on getentropy/getrandom being wired in a minimal root.  The real KDF output
 * never comes from here; bcrypt_pbkdf only reaches it on bad arguments.
 */

#include <string.h>

__attribute__((weak)) void
arc4random_buf(void *buf, size_t n)
{
	explicit_bzero(buf, n);
}
