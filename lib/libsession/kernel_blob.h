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

#ifndef SWM_KERNEL_BLOB_H
#define SWM_KERNEL_BLOB_H

#include <stddef.h>

/*
 * Resolve the signed guest blob for a flavor.  The blob directory is
 * root/build/kernel, or dopt when it is not NULL.  The index there is
 * read once and its signature verified by root/scripts/kernel-verify.sh
 * over exactly those bytes, so what is verified is what is parsed; the
 * flavor's entry then yields the blob's file name and the digest the
 * loader holds the mapped bytes against.
 *
 * On success returns 0, with blob the full path to open and hash the
 * 64-hex digest (SHA256_HEX bytes).  On failure returns -1 and fills
 * errbuf.  The caller opens the blob: the VMM standalone opens it as
 * itself, the launcher opens it as the launcher (not the session uid,
 * which cannot reach the tree) and hands the VMM the descriptor.
 */
int	kernel_blob_resolve(const char *root, const char *dopt,
	    const char *flavor, char *blob, size_t blen,
	    char *hash, size_t hlen, char *errbuf, size_t errlen);

#endif /* SWM_KERNEL_BLOB_H */
