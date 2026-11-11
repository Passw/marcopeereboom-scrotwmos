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

#ifndef SPAWN_CMD_H
#define SPAWN_CMD_H

#include <stddef.h>

/*
 * A spawn's command for /bin/sh -c, with "exec " before a simple one,
 * so the program is its group's leader and has the stop's first SIGHUP
 * (lib/libsession/stop_order.h): dash runs it as a child otherwise and
 * dies on that SIGHUP.  Simple: no ; & | ( ) ` \ " or newline outside
 * single quotes, every quote closed, and a first word that is not !, {,
 * exec, nor an assignment.  swm-wl quotes each word of what it sends,
 * so each of its commands is.  A compound command goes as it came.
 * Into buf of len: 1 exec'd, 0 as it came, -1 too long.
 */
int	spawn_cmd_exec(const char *cmd, char *buf, size_t len);

#endif /* SPAWN_CMD_H */
