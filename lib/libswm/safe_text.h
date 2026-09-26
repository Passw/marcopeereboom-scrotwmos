/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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

#ifndef SWM_SAFE_TEXT_H
#define SWM_SAFE_TEXT_H

#include <stddef.h>

/*
 * The one sanitiser for text from outside -- a client's app_id, a guest's
 * log line, a disk's label, an SSID.  It belongs at the point of
 * drawing; its first use is a log
 * line, which needs it as much.  Printable ASCII
 * stands for itself; a backslash and every other byte, control, DEL,
 * high, are written \xNN, never blanked: an escape is the evidence of
 * who sent it.  The backslash is \x5c, so every \xNN in the output is
 * one this wrote.  Nothing reaches a terminal or a log as
 * anything but text, and nothing a reader might need is lost.  The bar's
 * markup is left alone: turning it off is the renderer's (+@stp;).
 *
 * safe_text copies src into dst, dstsz bytes, and always terminates it:
 * a copy that does not fit stops before the byte that would not, never
 * inside an escape.  A NULL src is empty.  Returns dst.  A dstsz of 0
 * leaves dst untouched.
 */
char	*safe_text(char *dst, size_t dstsz, const char *src);

#endif /* SWM_SAFE_TEXT_H */
