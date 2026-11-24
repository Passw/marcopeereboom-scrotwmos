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

#ifndef SWMTOOL_STEP_H
#define SWMTOOL_STEP_H

/*
 * A long command's steps on the screen (stderr, stdout flushed first),
 * one screen: plan_execute's headings and a command's own steps
 * (execute.c).  step_begin opens the screen; step_end closes it, its
 * open step ended "done." when ok, else "failed."; step_on says whether
 * one is open.  step_next ends the open step "done." and starts the
 * next, "What... ", what a verb and its object (nothing with none open);
 * step_fail ends the open step "failed: why." (fmt NULL: "failed."
 * alone), or says why alone as warnx(3) with none open.  While the
 * screen is open, stdout and stderr are held in their buffers: what was
 * said there while a step is open is put out (step_flush) after its
 * line is ended; a prompt, a tool's output and a write to the terminal
 * end it first too (step_break).  A step so broken is said again whole
 * at its end.
 */
void	step_begin(void);
void	step_end(int ok);
void	step_flush(void);
void	step_break(void);
int	step_on(void);
void	step_next(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void	step_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif /* SWMTOOL_STEP_H */
