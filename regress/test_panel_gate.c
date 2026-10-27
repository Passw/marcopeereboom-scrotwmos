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
 * test_panel_gate -- the keyboard an asked act takes (bin/swm-wl/wl_gate.h;
 * doc/design-timemachine.md, "Turning points on and off"): F2's end and
 * F11's points and place act only on a real keyboard's key, on a panel a
 * real keyboard opened and drew.  Every other row of the table acts on
 * nothing.
 */

#include "bin/swm-wl/wl_gate.h"
#include "regress/tally.h"

int
main(void)
{
	static const char *const	what[] = {
		"a program's key, a program's panel, not drawn",
		"a program's key, a program's panel, drawn",
		"a program's key, a real keyboard's panel, not drawn",
		"a program's key, a real keyboard's panel, drawn",
		"a real key, a program's panel, not drawn",
		"a real key, a program's panel, drawn",
		"a real key, a real keyboard's panel, not drawn",
		"a real key, a real keyboard's panel, drawn",
	};
	int				i;

	tally_plan(8);
	for (i = 0; i < 8; i++)
		tally_check(panel_may_act(i & 4, i & 2, i & 1) == (i == 7),
		    "%s: %s", what[i], i == 7 ? "acts" : "acts on nothing");
	return (tally_done());
}
