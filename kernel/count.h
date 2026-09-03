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
 * The boot count the guest keeps on its disk: one number in one
 * file, on a filesystem the guest will own.  Shared by the agent and
 * the host test that hands it every wrong shape of file.
 */

#ifndef _COUNT_H_
#define _COUNT_H_

/*
 * The count in the file at path, or 0 when there is none: the file is
 * absent, not a regular file, reached through a link, or holds
 * anything but a decimal number and a newline.  Never blocks: a fifo
 * at the path is not a file and is not waited on.
 */
unsigned long	count_read(const char *path);

/* Write n as the file at path, durably.  -1 when it could not be. */
int		count_write(const char *path, unsigned long n);

#endif
