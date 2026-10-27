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

#ifndef SWM_BENEATH_H
#define SWM_BENEATH_H

#include <sys/types.h>

#include <stdint.h>

/*
 * rel opened beneath dirfd by openat2, the rule every open of a name
 * nobody vouches for keeps: no symlink and no magic link anywhere in it,
 * never above dirfd.  resolve adds to the rule (RESOLVE_NO_XDEV), mode is
 * for O_CREAT, and O_CLOEXEC is always set.  The fd, or -1 with errno
 * set.
 */
int	openat_beneath(int dirfd, const char *rel, int flags, mode_t mode,
	    uint64_t resolve);

#endif /* SWM_BENEATH_H */
