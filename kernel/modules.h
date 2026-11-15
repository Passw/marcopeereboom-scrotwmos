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
 * The module list an initramfs carries for the agent: one path per
 * line, in load order, as make guestrd writes it.  The parser is its own
 * file so a host test can hand it every shape of list; the agent
 * (init.c) only ever sees the one the archive brought.
 */

#ifndef _MODULES_H_
#define _MODULES_H_

/* The most modules an agent will insert; the closure today is six. */
#define MODULES_MAX	32

/*
 * Split buf, in place, into at most max paths, one per line; blank
 * lines are skipped and a last line with no newline counts whole.
 * Returns the number of paths; *over is how many non-blank lines
 * there were beyond max, so a list the agent cannot honour in full
 * is said, not silently cut.
 */
int	modules_parse(char *buf, char **path, int max, int *over);

/*
 * The loader shut for the life of the kernel: kernel.modules_disabled
 * under proc (an open directory file of /proc) written 1, which no
 * write undoes.  0; or -1 with errno: ENOENT when the kernel has no
 * loader to shut, which is no failure.
 */
int	modules_seal(int proc);

#endif
