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
 * mem_holds.h -- does a process's memory still hold a secret?  For the
 * tests that hold a child to its wipes (test_appliance, test_libtt).
 */

#ifndef MEM_HOLDS_H
#define MEM_HOLDS_H

#include <sys/types.h>

/*
 * Does pid's readable memory hold s?  A file's read-only pages hold the
 * file alone (the wordlist's words are in swmtool's), not read.  1 if so, 0
 * if not, -1 unread.
 */
int	mem_holds(pid_t pid, const char *s);

#endif
