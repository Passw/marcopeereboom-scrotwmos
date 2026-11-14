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
 * The one public key (Ed25519) this loader trusts, built in: one key per
 * purpose, the signify way (lib/libkeys/keys.h, the key-separation
 * invariant).  Built twice from this file: with the release key for
 * swmstub (dom0 kernels), with the installer key for swminstall (installer
 * kernels).  A loader links exactly one, so neither takes the other's
 * kernel.  The key rides inside the loader, so trusting it follows from
 * trusting the loader.  Nothing yet signs the loader for Secure Boot or
 * measures it (doc/open-questions.html, "Secure Boot & measured boot."),
 * so whoever writes the ESP replaces the loader, and its key, with it.
 *
 * There is DELIBERATELY no default.  A loader that verifies against an
 * unnamed key is a signing backdoor: whoever holds that key's secret can
 * boot anything.  So the key must be named at build time (SWM_PINNED_PK) --
 * the build wires it (RELEASE_KEY, see the Makefile), and a build that names
 * none does not compile.  The dev/regress build passes an RFC 8032 test key
 * (its secret is public) AND SWM_PINNED_PK_IS_TEST, so such a loader says so
 * on every boot and cannot be mistaken for a real one.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

#ifndef SWM_PINNED_PK
#error "SWM_PINNED_PK undefined: the build must name the key this loader trusts (RELEASE_KEY=test for dev/regress, a real key for a release).  No default -- an unnamed key is a signing backdoor."
#endif
#ifdef SWM_PINNED_PK_IS_TEST
/* A note, not a warning: -Werror would reject #warning and break the test
 * build this is meant to succeed-but-complain on.  The default build cannot
 * reach here at all -- only the test path defines the test key. */
#pragma message "key.c: building with a TEST key -- dev/regress ONLY, never ship"
const int	pinned_is_test = 1;
#else
const int	pinned_is_test = 0;
#endif
/* A key directory marked not-a-release (lib/libkeys/release.mk). */
#ifdef SWM_PINNED_PK_NOT_RELEASE
#pragma message "key.c: building with a key that is not a release's (not-a-release)"
const int	pinned_not_release = 1;
#else
const int	pinned_not_release = 0;
#endif
/* A short initializer would zero-pad the key without a word. */
_Static_assert(sizeof((const uint8_t[])SWM_PINNED_PK) == KEYS_SIGN_PK_LEN,
    "SWM_PINNED_PK is not KEYS_SIGN_PK_LEN bytes");
const uint8_t	pinned_pk[KEYS_SIGN_PK_LEN] = SWM_PINNED_PK;

const CHAR16 *
pinned_warning(void)
{
	if (pinned_is_test)
		return (u"                       ** TEST KEY -- NOT FOR "
		    u"PRODUCTION **");
	if (pinned_not_release)
		return (u"                       ** NIGHTLY KEY -- NOT A "
		    u"RELEASE **");
	return ((const CHAR16 *)0);
}
