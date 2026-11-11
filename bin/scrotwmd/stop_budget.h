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
 * A session's stop, its parts in ms (lib/libsession/stop_order.h): the
 * compositor's (main.c swd_stop_plan), its X server's after it
 * (xwl_stop), then the guest's sweep (guest.c sweep_plan), all inside
 * dom0's wait for a session: BUS_DESTROY_TIMEOUT_MS
 * (bin/swm-wl/wl_session.c), EYE_WAIT_MS (wl_panel.c).
 */

#ifndef STOP_BUDGET_H
#define STOP_BUDGET_H

#define SWD_CLOSE_MS		3000	/* the windows' close */
#define SWD_HUP_MS		2000	/* Chromium's leader-first share */
#define SWD_TERM_MS		4000
#define SWD_KILL_MS		2000
#define XWL_STOP_MS		1000	/* the satellite's SIGTERM, then KILL */
#define GUEST_SWEEP_HUP_MS	1000
#define GUEST_SWEEP_TERM_MS	2000
#define GUEST_SWEEP_KILL_MS	2000
#define DOM0_SESSION_WAIT_MS	19000

#define SWD_STOP_MS	(SWD_CLOSE_MS + SWD_HUP_MS + SWD_TERM_MS + SWD_KILL_MS)
#define GUEST_SWEEP_MS	(GUEST_SWEEP_HUP_MS + GUEST_SWEEP_TERM_MS + \
			    GUEST_SWEEP_KILL_MS)

_Static_assert(SWD_STOP_MS + XWL_STOP_MS + GUEST_SWEEP_MS <=
    DOM0_SESSION_WAIT_MS, "a session's stop outlasts dom0's wait");

#endif /* STOP_BUDGET_H */
