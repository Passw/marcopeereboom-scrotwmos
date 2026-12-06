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

#include "lib/libsession/helper.h"	/* HELPER_TM_* */

#include <stdbool.h>
#include <stdint.h>

/*
 * A keyboard's trust, taken once when it is added (main.c,
 * new_input_handler): a program's (a virtual keyboard), a device's, or a
 * kept device's, one the monitor took in the boot's window or after an
 * F7 accept (HELPER_DEVICE_CHECK yes; only the appliance, PID 1).  A
 * keyboard let in by allow_hotplug after boot is a device, not kept.
 */
enum key_trust {
	KEY_PROGRAM,
	KEY_REAL,
	KEY_KEPT
};

/*
 * An act a panel asks before it does, and the answer that does it (F2's
 * end of a session; F11's points on, off, deleted, a place made): the
 * key of a keyboard trusted as the act needs, on a panel a real keyboard
 * opened and that is on the glass.  A program's keys, or keys before the
 * panel is drawn, ask nothing and act on nothing
 * (regress/test_panel_gate.c).
 */
static inline bool
panel_may_act(enum key_trust key, enum key_trust need, bool opened_real,
    bool drawn)
{
	return (key != KEY_PROGRAM && key >= need && opened_real && drawn);
}

/*
 * Whether the dom0 lock takes a key: a device's, never a program's.  The
 * lock's password is the world's, the disk key's, so a client's virtual
 * keyboard (and a device VM's) types nothing into it
 * (regress/test_panel_gate.c).
 */
static inline bool
lock_may_take(enum key_trust key)
{
	return (key != KEY_PROGRAM);
}

/*
 * What F11's act needs: "on", a point mounted in the session or
 * unmounted, and a point taken now, a real keyboard; off, Delete, a
 * consolidate and a place lose history or write to a disk, so a keyboard
 * plugged in after boot cannot do them.
 */
static inline enum key_trust
f11_act_needs(uint32_t mode)
{
	return (mode == HELPER_TM_ON || mode == HELPER_TM_OPEN ||
	    mode == HELPER_TM_CLOSE || mode == HELPER_TM_TAKE ? KEY_REAL :
	    KEY_KEPT);
}

/*
 * What scrotwmctl's list (wl_panel.c) needs to approve, refuse or revoke
 * a client: on the appliance (PID 1) a kept keyboard, as F11's acts that
 * lose history, so one plugged in after boot approves nothing; on byol,
 * whose host decides what it plugs, a device's.  pid1: swm_is_pid1.
 */
static inline enum key_trust
ctl_act_needs(int pid1)
{
	return (pid1 ? KEY_KEPT : KEY_REAL);
}

#endif /* SWM_WL_GATE_H */
