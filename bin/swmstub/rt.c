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
#include <stdint.h>	/* SIZE_MAX */

#include "efi.h"

/*
 * A tiny heap over the firmware pool.  bcrypt_pbkdf (on the unwrap path)
 * calloc()s a small salt buffer and frees it, so libkeys needs a real
 * malloc/calloc/free even in the stub; back them with Boot Services.
 * rt_init() must run before any allocation.
 */
static EFI_BOOT_SERVICES	*g_bs;

void
rt_init(EFI_BOOT_SERVICES *bs)
{
	g_bs = bs;
}

void *
malloc(size_t n)
{
	void	*p;

	if (g_bs == NULL)			/* rt_init not run: fail closed */
		return (NULL);
	if (n == 0)
		n = 1;
	if (g_bs->AllocatePool(EfiLoaderData, n, &p) != EFI_SUCCESS)
		return (NULL);
	return (p);
}

void *
calloc(size_t nmemb, size_t size)
{
	void	*p;
	size_t	 n;

	if (size != 0 && nmemb > SIZE_MAX / size)
		return (NULL);			/* overflow */
	n = nmemb * size;
	if ((p = malloc(n)) != NULL)
		memset(p, 0, n);
	return (p);
}

void
free(void *p)
{
	if (p != NULL)
		g_bs->FreePool(p);
}

/*
 * arc4random_buf is referenced only by bcrypt_pbkdf's invalid-input error
 * path, which the unwrap path never reaches (keys_deserialize gates the
 * rounds and the lengths are non-zero by construction).  The stub links
 * only libkeys' read TU, so key-creation code -- and its getentropy -- is
 * not present at all; this one symbol remains because bcrypt is shared.
 * If it is ever reached at boot that is a bug or an attack, and halting is
 * the safe answer, not fabricating entropy into a key buffer.
 */
void
arc4random_buf(void *buf, size_t n)
{
	(void)buf;
	(void)n;
	for (;;)
		__asm__ volatile ("hlt");
}

/*
 * TweetNaCl's entropy hook.  We vendor tweetnacl.c byte-for-byte from DJB,
 * which leaves randombytes to the application; the write path supplies a
 * real getentropy-backed one (lib/libkeys/keys_admin.c).  The stub links
 * only the read TU, so key generation is not present -- randombytes is
 * referenced only by crypto_box_keypair / crypto_sign_keypair, which the
 * unlock and verify paths never call.  Like arc4random_buf above, if it is
 * ever reached at boot that is a bug or an attack, and halting is the safe
 * answer, not fabricating entropy into a key buffer.
 */
void
randombytes(unsigned char *buf, unsigned long long n)
{
	(void)buf;
	(void)n;
	for (;;)
		__asm__ volatile ("hlt");
}

void *
memset(void *b, int c, size_t n)
{
	unsigned char	*p = b;

	while (n-- > 0)
		*p++ = (unsigned char)c;
	return (b);
}

void *
memcpy(void *dst, const void *src, size_t n)
{
	unsigned char		*d = dst;
	const unsigned char	*s = src;

	while (n-- > 0)
		*d++ = *s++;
	return (dst);
}

void *
memmove(void *dst, const void *src, size_t n)
{
	unsigned char		*d = dst;
	const unsigned char	*s = src;

	if (d < s) {
		while (n-- > 0)
			*d++ = *s++;
	} else {
		d += n;
		s += n;
		while (n-- > 0)
			*--d = *--s;
	}
	return (dst);
}

int
memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char	*x = a, *y = b;

	for (; n > 0; n--, x++, y++) {
		if (*x != *y)
			return ((int)*x - (int)*y);
	}
	return (0);
}

size_t
strlen(const char *s)
{
	const char	*p = s;

	while (*p != '\0')
		p++;
	return ((size_t)(p - s));
}

int
strncmp(const char *a, const char *b, size_t n)
{
	for (; n > 0; a++, b++, n--)
		if (*a != *b || *a == '\0')
			return ((int)(unsigned char)*a -
			    (int)(unsigned char)*b);
	return (0);
}

int
strcmp(const char *a, const char *b)
{
	return (strncmp(a, b, (size_t)-1));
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

/*
 * Scrub the stack region the crypto ran on.  bcrypt_pbkdf (vendored,
 * byte-identical to upstream) does not wipe its sha2pass/sha2salt locals,
 * and sha2pass = SHA512(password) is password-equivalent (it is the
 * Blowfish key).  Pre-ExitBootServices nothing reclaims stack memory, so
 * that residue would otherwise survive into the memory a chainloaded OS
 * inherits.  We cannot edit the vendored file, so after the unwrap we
 * descend back into that stack window and zero it.  The span comfortably
 * covers the unwrap's high-water mark (bcrypt_hash's ~4 KiB Blowfish
 * state plus frames, ~6-8 KiB); the array lives below the caller's frame,
 * so it overwrites the freed crypto frames, never live locals above it.
 * Call after the last secret use and before any ExitBootServices.
 */
#define STACK_WIPE_SPAN (16 * 1024)

void
stack_wipe(void)
{
	unsigned char	buf[STACK_WIPE_SPAN];

	/* explicit_bzero's hook keeps the compiler from eliding this. */
	explicit_bzero(buf, sizeof(buf));
}
