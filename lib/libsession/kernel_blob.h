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
 * kernel_blob_resolve's open, from the blob directory dir and its index
 * named iname (its signature iname.sig beside it): the build's installer
 * kernel has an index of its own.
 */
int	kernel_blob_open(const char *root, const char *dir, const char *iname,
	    const char *flavor, off_t max, char *blob, size_t blen,
	    char *hash, size_t hlen, off_t *size, char *errbuf,
	    size_t errlen);

/*
 * The most the native-context overlay may be (doc/design-vm-guest-gpu.md,
 * "What the archive may hold"), and the GSP firmware archive
 * (doc/design-vfio-copyout.md, "The guest image for a VM with a whole
 * GPU"): 102935408 bytes of NVIDIA's two GSP files at 595.112.07, and a
 * tenth more.  Each the file's size and what it unpacks to.  The monitor
 * refuses a larger file before it hashes it, and the launcher before it
 * passes -i: the guest's kernel unpacks the archive into its RAM before
 * PID 1 could refuse it.
 */
#define NCTX_MESA_MAX		(64ULL << 20)
#define GPU_FW_MAX		113228949ULL
/* The bound of an archive of kind (nctx-mesa or gpu-fw), or 0 for none. */
off_t	kernel_archive_max(const char *kind);
/*
 * Whether the unpacked archive p, n bytes, may be unpacked over a guest's
 * initramfs as kind: one newc archive and zeros, no entry named init,
 * none setuid or setgid, none a hard link, no name or link's target
 * through a link.  nctx-mesa: the directory nctx-mesa first, every other
 * entry under it, each a regular file or a directory.  gpu-fw: the
 * directories gpu-compositor, lib and lib/firmware, the regular files
 * gpu-compositor/scrotwmd and gpu-compositor/gpu-probe, every other entry
 * under lib/firmware/; a link only when it is relative and, from its own
 * directory, stays under lib/firmware/nvidia/, as linux-firmware's links
 * between chips are.  0, or -1 with why filled.  The caller holds the
 * stream to kernel_archive_max.
 */
int	kernel_archive_why(const uint8_t *p, size_t n, const char *kind,
	    char *why, size_t wlen);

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
