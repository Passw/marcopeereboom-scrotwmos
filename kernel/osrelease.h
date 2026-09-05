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
 * The userland on the guest's root, by its os-release(5) ID: the
 * first ID= line, unquoted, [a-z0-9._-] and at most 32 characters,
 * or nothing.  Shared by the agent and the host test that hands it
 * every wrong shape of file.
 */

#ifndef _OSRELEASE_H_
#define _OSRELEASE_H_

#include <stddef.h>

#define OSRELEASE_ID_MAX	32

/*
 * The ID in the file at path, into id of len bytes (OSRELEASE_ID_MAX
 * + 1 holds any), or -1 when there is none: the file is absent, not
 * a regular file once opened (links are followed: /etc/os-release is
 * one, by os-release(5) and on Void), or its first ID= line holds
 * anything but a name.  Never blocks: a fifo at the path is not a
 * file and is not waited on.
 */
int	osrelease_id(const char *path, char *id, size_t len);

#endif
