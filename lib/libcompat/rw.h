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

#ifndef LIBCOMPAT_RW_H
#define LIBCOMPAT_RW_H

#include <signal.h>	/* sig_atomic_t */
#include <stddef.h>

/*
 * Exactly n bytes read into buf, or written from it: EINTR is retried,
 * unless *quit (NULL for never) says the process is ending -- the
 * monitor's shutdown deadline is not parked by a peer wedged
 * mid-message.  A short read is EOF, a timeout's EAGAIN the hangup it
 * is.  0, or -1.
 */
int	read_exact(int fd, void *buf, size_t n,
	    const volatile sig_atomic_t *quit);
int	write_exact(int fd, const void *buf, size_t n,
	    const volatile sig_atomic_t *quit);

#endif /* LIBCOMPAT_RW_H */
