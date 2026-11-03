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

#ifndef _SESSION_MON_WARM_H_
#define _SESSION_MON_WARM_H_

/*
 * mon_warm -- the VMs' blobs read into the page cache once the kernel
 * store is up, so a session's launch finds them there.  A launch reads
 * and hashes its kernel and, with a whole NVIDIA GPU, the 75 MB gpu-fw
 * archive, with the compositor waiting: cold, from a stick, four
 * seconds of black glass.  posix_fadvise(WILLNEED) is no warm: the
 * kernel caps it at the device's read-ahead window (mm/readahead.c,
 * force_page_cache_ra), a few hundred KB of a file.  A child reads
 * each blob through instead, the launch's first: guest-std's kernel,
 * the GSP archive of each family (the box's store holds one of them,
 * decision 7 of doc/design-gpu-compute.md; the other is passed over),
 * the net VM's kernel, the Mesa overlay, the backup VM's, then the rest
 * of the index in its order.  Said once when done.
 */

#include <sys/types.h>

#include <stdint.h>

#define MON_WARM_NAME	256	/* a blob's file name, kernel_blob's */
#define MON_WARM_MAX	32	/* blobs in an index, at most */
#define MON_WARM_CHUNK	(1 << 20)

/*
 * The index's blobs, in the order a launch wants them, into names: the
 * count.  A line that is not an index line is passed over.
 */
int	mon_warm_plan(const char *index, char names[][MON_WARM_NAME],
	    int max);

/*
 * One blob of dir read through, by no link: its bytes, or -1 (not a
 * regular file, or unread).
 */
int64_t	mon_warm_read(int dirfd, const char *name);

/*
 * The child that reads the blobs of the index in dir: its pid, reaped
 * by the caller; -1 when it could not start.  It exits 0, or 1 with
 * no index to read.
 */
pid_t	mon_warm_start(const char *dir);

#endif /* _SESSION_MON_WARM_H_ */
