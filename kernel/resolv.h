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

#ifndef _RESOLV_H_
#define _RESOLV_H_

#include <stddef.h>
#include <stdint.h>

/*
 * A switch client's resolver, its gateway: "nameserver <dns>" (host
 * order) written to a file of its own on root's /run -- a tmpfs, PID 1's,
 * checked -- and that file bound, read-only, nosuid, nodev, noexec, over
 * root's etc/resolv.conf.  The volume is not trusted: /etc and the file
 * are opened by descriptor, no name on them followed, and only a regular
 * file on root's own device is covered; a link, a linked /etc, a FIFO, a
 * directory or nothing is left alone.  root is a descriptor on the root
 * directory ("/" in the guest).  0 bound; 1 left alone; -1 failed; why
 * says which, for the log.
 */
int	resolv_bind(int root, uint32_t dns, char *why, size_t len);

#endif
