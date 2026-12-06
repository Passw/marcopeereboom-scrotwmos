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
 * test_panel_gate -- the keyboard an asked act takes (bin/swm-wl/wl_gate.h):
 * F2's end and F11's "on" act only on a real keyboard's key, F11's off,
 * d (every point deleted) and place only on a kept keyboard's, on a panel
 * a real keyboard opened and drew.  Every other row of the table acts on
 * nothing.  The dom0 lock takes a device's keys, never a program's.
 */

#include "bin/swm-wl/wl_gate.h"
#include "regress/tally.h"

#define NACTS	9

int
main(void)
{
	static const struct {
		const char	*name;
		int		 mode;	/* HELPER_TM_*; 0 F2's end */
		bool		 kept;	/* it takes a kept keyboard */
	} act[NACTS] = {
		{ "F2's end of a session", 0, false },
		{ "F11's points on", HELPER_TM_ON, false },
		{ "F11's points off", HELPER_TM_OFF, true },
		{ "F11's d, every point deleted", HELPER_TM_DELETE, true },
		{ "F11's place made", HELPER_TM_PLACE, true },
		{ "F11's m, a point mounted", HELPER_TM_OPEN, false },
		{ "F11's u, a point unmounted", HELPER_TM_CLOSE, false },
		{ "F11's n, a point taken now", HELPER_TM_TAKE, false },
		{ "F11's c, points deleted now", HELPER_TM_CONSOLIDATE, true },
	};
	static const char *const	keyname[] = { "a program's key",
					    "a keyboard plugged in after boot's key",
					    "a kept keyboard's key" };
	static const enum key_trust	keys[] = { KEY_PROGRAM, KEY_REAL,
					    KEY_KEPT };
	enum key_trust			need;
	bool				opened, drawn, want;
	int				a, k, i;

	tally_plan(NACTS * 3 * 4 + 3 + 2 * 3);
	for (a = 0; a < NACTS; a++) {
		need = act[a].mode == 0 ? KEY_REAL :
		    f11_act_needs((uint32_t)act[a].mode);
		for (k = 0; k < 3; k++)
			for (i = 0; i < 4; i++) {
				opened = (i & 2) != 0;
				drawn = (i & 1) != 0;
				want = opened && drawn && (keys[k] == KEY_KEPT ||
				    (keys[k] == KEY_REAL && !act[a].kept));
				tally_check(panel_may_act(keys[k], need, opened,
				    drawn) == want, "%s, %s, %s panel, %s: %s",
				    act[a].name, keyname[k], opened ?
				    "a real keyboard's" : "a program's", drawn ?
				    "drawn" : "not drawn", want ? "acts" :
				    "acts on nothing");
			}
	}
	/* The dom0 lock: a device's keys, kept or not; a program's none. */
	for (k = 0; k < 3; k++)
		tally_check(lock_may_take(keys[k]) == (keys[k] != KEY_PROGRAM),
		    "the dom0 lock, %s: %s", keyname[k], keys[k] != KEY_PROGRAM ?
		    "typed" : "typed into nothing");
	/*
	 * scrotwmctl's list, on a real keyboard's list drawn: the appliance
	 * takes a kept keyboard's decision alone, byol a device's.
	 */
	for (a = 0; a < 2; a++)
		for (k = 0; k < 3; k++) {
			want = a ? keys[k] == KEY_KEPT : keys[k] != KEY_PROGRAM;
			tally_check(panel_may_act(keys[k], ctl_act_needs(a), true,
			    true) == want, "scrotwmctl's list, %s, %s: %s",
			    a ? "the appliance" : "byol", keyname[k], want ?
			    "decides" : "decides nothing");
		}
	return (tally_done());
}
