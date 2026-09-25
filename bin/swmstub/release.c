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
 * The release signing public key (Ed25519).  The boot image is signed
 * offline with the matching secret; swmstub and swminstall trust only this
 * key, and it rides inside them -- which Secure Boot verifies -- so trusting
 * it follows from trusting them.
 *
 * There is DELIBERATELY no default.  A stub that verifies against an unnamed
 * key is a signing backdoor: whoever holds that key's secret can boot
 * anything.  So the key must be named at build time (SWMSTUB_RELEASE_PK) --
 * the build wires it (RELEASE_KEY, see the Makefile), and a build that names
 * none does not compile.  The dev/regress build passes the RFC 8032 test key
 * (its secret is public) AND SWMSTUB_RELEASE_PK_IS_TEST, so such a stub says
 * so on every boot and cannot be mistaken for a real one.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

#ifndef SWMSTUB_RELEASE_PK
#error "SWMSTUB_RELEASE_PK undefined: the build must name the release public key (RELEASE_KEY=test for dev/regress, a real key for a release).  No default -- an unnamed key is a signing backdoor."
#endif
#ifdef SWMSTUB_RELEASE_PK_IS_TEST
/* A note, not a warning: -Werror would reject #warning and break the test
 * build this is meant to succeed-but-complain on.  The default build cannot
 * reach here at all -- only the test path defines the test key. */
#pragma message "release.c: building with the TEST release key -- dev/regress ONLY, never ship"
const int	release_is_test = 1;
#else
const int	release_is_test = 0;
#endif
const uint8_t	release_pk[KEYS_SIGN_PK_LEN] = SWMSTUB_RELEASE_PK;
