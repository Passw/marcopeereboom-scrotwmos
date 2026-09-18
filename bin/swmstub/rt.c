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
 * Freestanding C runtime for the stub: the handful of libc symbols a
 * -nostdlib EFI image needs.  gcc emits calls to memset even under
 * -ffreestanding (aggregate zeroing), and the crypto slice's libkeys
 * calls it explicitly, so we provide our own.  More of mem* arrives with
 * libkeys.
 */
#include "efi.h"

void *
memset(void *b, int c, size_t n)
{
	unsigned char	*p = b;

	while (n-- > 0)
		*p++ = (unsigned char)c;
	return (b);
}

/*
 * explicit_bzero: a wipe the optimizer may not elide, even when the
 * buffer is dead afterward.  This is OpenBSD's implementation (public
 * domain, Matthew Dempsky, lib/libc/string/explicit_bzero.c): memset
 * followed by a call through a weak, do-nothing hook.  Because the hook
 * is weak it could be replaced at link time, so the compiler cannot
 * prove the call has no effect on the buffer and must keep the memset.
 * libkeys wipes all key material through this symbol; in the stub, so
 * does the password.  (Verified not elided at -O2 in the PE build.)
 */
__attribute__((weak)) void __explicit_bzero_hook(void *, size_t);

__attribute__((weak)) void
__explicit_bzero_hook(void *buf, size_t len)
{
	(void)buf;
	(void)len;
}

void
explicit_bzero(void *buf, size_t len)
{
	memset(buf, 0, len);
	__explicit_bzero_hook(buf, len);
}
