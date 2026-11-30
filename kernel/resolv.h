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
 * order) where the volume's etc/resolv.conf names it.  The volume is not
 * trusted: /etc and the file are opened by descriptor, no name on them
 * followed by the kernel.  A regular file on root's own device: a file of
 * our own on root's /run -- a tmpfs, PID 1's, checked -- bound over it,
 * read-only, nosuid, nodev, noexec ("bound").  A link: its target read
 * once, as data, folded from etc/ (resolv_fold), and
 *
 *  - under run/: the file made there on PID 1's tmpfs, every directory
 *    below run/ made new (one already there is refused: never a place
 *    PID 1 or anyone made), 0755 and the file 0444, whatever the umask
 *    ("made"); a failure past the first directory leaves those made,
 *    empty;
 *  - elsewhere: opened beneath root with no link followed and no mount
 *    crossed; a regular file on root's device is bound over as above
 *    ("bound").
 *
 * Anything else -- a linked /etc, a link to a link or through one, a
 * target missing outside run/, a FIFO, a directory, another device --
 * is left alone.  root is a descriptor on the root directory ("/" in the
 * guest).  0 bound or made; 1 left alone; -1 failed; why says which, for
 * the log.
 */
int	resolv_bind(int root, uint32_t dns, char *why, size_t len);

/*
 * A link's target (a NUL-terminated string, as readlinkat read it) as a
 * path from the root, into path: from etc/ when relative, from the root
 * when absolute; "" and "." dropped; ".." up from etc/, and at the root
 * the root.  0, or -1 when it names no file or folds unlike the kernel
 * would walk it: empty, its last name "", "." or "..", a ".." after a
 * name of the target's (the kernel walks that name, which need not be),
 * or not fitting in len bytes with its NUL.
 */
int	resolv_fold(const char *target, char *path, size_t len);

#endif
