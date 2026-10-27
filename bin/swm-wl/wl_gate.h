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

#ifndef SWM_WL_GATE_H
#define SWM_WL_GATE_H

#include <stdbool.h>

/*
 * An act a panel asks before it does, and the answer that does it (F2's
 * end of a session; F11's points on, off, deleted, a place made): the
 * key a real keyboard's, on a panel a real keyboard opened and that is
 * on the glass.  A program's keys, or keys before the panel is drawn,
 * ask nothing and act on nothing (regress/test_panel_gate.c).
 */
static inline bool
panel_may_act(bool real, bool opened_real, bool drawn)
{
	return (real && opened_real && drawn);
}

#endif /* SWM_WL_GATE_H */
