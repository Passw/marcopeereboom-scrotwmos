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
 * wl_log -- the one way a compositor of this tree logs a wlroots line,
 * swm-wl's and scrotwmd's.  Their stderr is the kernel log (/dev/kmsg)
 * or a pipe a guest's PID 1 relays line by line, and the kernel log
 * makes each write(2) a line of its own: wlroots' own sink writes a
 * line in four (the time, the level, the text, the newline), which the
 * log showed as four lines, one blank.  This sink writes each line
 * whole, in one write, as warnx(3) does: "prog: [LEVEL] text".  No time
 * of its own: the kernel log stamps each line.  No color.
 */

#ifndef WL_LOG_H
#define WL_LOG_H

#include <stdarg.h>
#include <stdint.h>

#include <wlr/util/log.h>

void	swm_wlr_log(enum wlr_log_importance, const char *, va_list);

/*
 * The dom0's log: stdout and stderr both to fd, which is closed.  stderr
 * is the dom0's own lines; stdout is what a VMM's guest says (vmm/serial.c),
 * the monitor's to hand to each VMM.
 */
void	swm_log_to(int);

/* Why a bus peer is gone, from its readiness mask. */
const char	*gone_why(uint32_t);

#endif /* WL_LOG_H */
