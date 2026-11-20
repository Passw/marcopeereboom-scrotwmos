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
 * ttd's socket (bin/ttd/main.c), swmtool tt's way in: root's, 0600.  A
 * client writes one command, a line shorter than TTD_LINE: status, on,
 * off, take, delete, mount <hour>, umount <hour>, back <hour>, back undo
 * or place <where>, a place's password on the next line and an SMB
 * account's after it; ttd answers in lines, and a refusal's last line
 * starts "refused: ".
 */

#ifndef TTD_TTD_H
#define TTD_TTD_H

#define TTD_SOCKET	"/run/ttd.sock"
/*
 * One writer at a time (doc/design-byol-timetravel.md, "The tools"):
 * ttd holds it while it runs, the bare tt (bin/tt) for its run.
 */
#define TT_LOCK		"/run/tt.lock"
/* "place" and an address (KEYS_PLACE_ADDR_MAX) fit. */
#define TTD_LINE	320

#endif /* TTD_TTD_H */
