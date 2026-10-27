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

#ifndef _SCREEN_D0_H_
#define _SCREEN_D0_H_

#include "lib/libbus/bus_conn.h"

/*
 * dom0 to a screen VM (vm_wire_test -S): its frame channel's end on
 * SCREEN_D0_FRAME and its import channel's on SCREEN_D0_IMPORT, as
 * vgfx_fake -s gives them; node, the host's render node.  0, every
 * frame drawn with the import's pixels; else 1, why said.
 */
#define SCREEN_D0_FRAME		10
#define SCREEN_D0_IMPORT	11
int	screen_d0(struct bus_conn *conn, const char *node);

#endif
