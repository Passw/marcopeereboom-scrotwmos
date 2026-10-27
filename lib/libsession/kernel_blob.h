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

#include <sys/types.h>
#include <sys/stat.h>

#include <stddef.h>
#include <stdint.h>

/*
 * Resolve the signed guest blob for a flavor and open it.  The blob
 * directory is root/build/kernel, or dopt when it is not NULL, and its
 * contents are hostile: the directory is opened once, and the index,
 * index.sig and the blob are each opened beneath it by blob_openat.  The
 * index is read once and its signature verified against
 * root/kernel/keys/kernel.pub over exactly those bytes, so what is
 * verified is what is parsed; the flavor's entry then yields the blob's
 * file name and the digest the loader holds the mapped bytes against.
 *
 * On success returns the blob's descriptor, a regular file of at most
 * max bytes, with blob its path (for what is said, never to open), hash
 * the 64-hex digest (SHA256_HEX bytes) and *size its length.  On failure
 * returns -1 and fills errbuf.  The VMM standalone resolves as itself;
 * the launcher resolves as the launcher (not the session uid, which
 * cannot reach the tree) and hands the VMM the descriptor.
 */
int	kernel_blob_resolve(const char *root, const char *dopt,
	    const char *flavor, off_t max, char *blob, size_t blen,
	    char *hash, size_t hlen, off_t *size, char *errbuf,
	    size_t errlen);

/*
 * Open rel beneath dirfd as a file nobody vouches for: no symlink and no
 * magic link anywhere in it, never above dirfd, never waiting (a FIFO
 * with no writer), never a controlling tty.  flags is O_RDONLY or
 * O_RDWR.  It must then be a regular file of at most max bytes, above
 * stdio, before a byte of it is read; *st is its fstat, and the
 * descriptor is a plain blocking one.  name is what errbuf calls it.
 * A device node is refused only once open, its driver's open run: the
 * media must be mounted nodev (swmdata is).
 * Returns the descriptor, or -1 with errbuf filled.
 */
int	blob_openat(int dirfd, const char *rel, const char *name, int flags,
	    off_t max, struct stat *st, char *errbuf, size_t errlen);

/*
 * The checks of blob_openat, on a descriptor the caller opened
 * O_NONBLOCK by a path of its own.  Returns fd, or -1 with errbuf filled
 * and fd closed.
 */
int	blob_fdcheck(int fd, const char *name, off_t max, struct stat *st,
	    char *errbuf, size_t errlen);

/* A max for a file with no bound of its own: a disk, an image. */
#define BLOB_ANY_SIZE	((off_t)INT64_MAX)

#endif /* SWM_KERNEL_BLOB_H */
