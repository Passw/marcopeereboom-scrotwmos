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
 * Support shims for the vendored OpenBSD signify crypto (see VENDOR).
 * The .c/.h files are kept byte-identical to upstream so their sha256 in
 * VENDOR can be checked against openbsd/src; anything the platform does
 * not provide is supplied here and forced in with -include, never by
 * editing the vendored sources.
 *
 *   DEF_WEAK / MAKE_CLONE  libc-internal symbol-aliasing macros with no
 *                          meaning in a static app build; under
 *                          SHA512_SMALL the SHA-384 and SHA-512/256 code
 *                          they would clone is #ifdef'd out of sha512.c
 *                          entirely, so nothing references them.
 *   __bounded__            an OpenBSD attribute on sha2.h prototypes; not
 *                          understood by this compiler, expanded away so
 *                          __attribute__((__bounded__(...))) becomes
 *                          __attribute__(()).
 *   timingsafe_bcmp        BSD constant-time compare crypto_api.c calls;
 *                          supplied by libcompat here.
 */

#ifndef SIGNIFY_COMPAT_H
#define SIGNIFY_COMPAT_H

#include <stddef.h>

/*
 * sha2.h wraps its prototypes in __BEGIN_DECLS/__END_DECLS.  glibc supplies
 * them via <sys/cdefs.h> (pulled in transitively); musl ships no <sys/cdefs.h>
 * at all, so define the C no-op here when it is absent.  This is forced in
 * first (-include), before any libc header, and matches glibc's own empty C
 * definitions, so a later glibc redefinition is identical and harmless.
 */
#ifndef __BEGIN_DECLS
#define __BEGIN_DECLS
#define __END_DECLS
#endif

#define DEF_WEAK(x)
#define MAKE_CLONE(a, b)
#define __bounded__(...)

int	timingsafe_bcmp(const void *, const void *, size_t);

/*
 * arc4random_buf: called by bcrypt_pbkdf's scrub and, as randombytes, by
 * the vendored keypair code.  glibc (>=2.36) declares it in <stdlib.h>; musl
 * (the dom0 root) does not, and a modern gcc makes the implicit declaration a
 * hard error even under -w.  Declare it here (identical to libc's where
 * present, so a later libc declaration is harmless).  There is no definition
 * of ours: it comes from libc; libsession and the VMM build with
 * -DVERIFYONLY, which drops the keypair code that calls it;
 * libkeys builds bcrypt_pbkdf with -Darc4random_buf=explicit_bzero; the stub
 * defines its own, halt-only (bin/swmstub/rt.c).  A libc without it and a
 * caller left in fails to link, never runs on zeros.
 */
void	arc4random_buf(void *, size_t);

#endif /* SIGNIFY_COMPAT_H */
