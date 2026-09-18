/*
 * includes.h -- shim so the vendored OpenBSD sources build outside their
 * original tree, kept byte-identical for auditing.  Their upstream
 * "includes.h" is a build-config aggregator; here it only pulls in the
 * standard headers those files expect.  Not OpenBSD code -- ours.
 */

#ifndef LIBKEYS_VENDOR_INCLUDES_H
#define LIBKEYS_VENDOR_INCLUDES_H

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* bcrypt_pbkdf uses the Blowfish state and OpenBSD's freezero. */
#include "blf.h"

/* OpenBSD's freezero: wipe then free.  Not in glibc; supply it here. */
static inline void
freezero(void *ptr, size_t len)
{
	if (ptr != NULL) {
		explicit_bzero(ptr, len);
		free(ptr);
	}
}

#endif /* LIBKEYS_VENDOR_INCLUDES_H */
