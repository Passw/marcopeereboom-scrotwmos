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

#ifndef _SESSION_SEALED_H_
#define _SESSION_SEALED_H_

/*
 * sealed -- a world's sealed record in a directory of swmdata's the
 * monitor holds (/swmdata/gpu, /swmdata/hotplug): one keys_blob_seal'd
 * file, its name keys_blob_name's, so to anyone without the master each
 * is random bytes under a random name.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libkeys/keys.h"

/*
 * The sealed file name under dirfd into pt, len bytes exactly (at most
 * SEALED_PT_MAX): 0, 1 no file, -1 one that does not open.  Never
 * through a link, never stalled by a FIFO planted at the name.
 */
#define SEALED_PT_MAX	256
int	sealed_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
	    const char *name, uint8_t *pt, size_t len);

/*
 * The sealed blob (n bytes) written as name under dirfd: a new file
 * beside it, written and fsync'd, renamed over it, the directory
 * fsync'd.  0, or -1.
 */
int	sealed_put(int dirfd, const char *name, const uint8_t *blob, size_t n);

#endif /* _SESSION_SEALED_H_ */
