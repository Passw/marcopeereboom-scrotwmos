/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
 * Data out of a disposable into its owner, the real keyboard's alone
 * (scrotwmos.conf(5), save_out, copy_out): no message of a session
 * starts one.  A pipe of two jobs (wl_ctl.c, ctl_pipe): the disposable's
 * own, its output the newest file in BUS_OPEN_DIR or its CLIPBOARD's
 * text, and the owner's own, its stdin the same, to a name the
 * compositor gives in BUS_OWN_DIR or into its CLIPBOARD.  Recorded,
 * stopped and timed as any job; the bar says it while it runs.
 *
 * The key acts on the focused window.  A window that took the focus
 * just before the key -- by mapping, a window closing, the pointer
 * crossing -- is not the one the user looked at: within OUT_SETTLE_MS of
 * the seat's last move, the key is refused.  The same key on a
 * disposable whose pipe runs stops it: on the appliance's dom0, with no
 * control socket, the only stop.
 */

#include "bin/swm-wl/wl.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/session.h"	/* session_now_ms */

#include <err.h>
#include <stdio.h>
#include <time.h>

#define OUT_SETTLE_MS	500

void
out_start(uint64_t what)
{
	const char		*verb = what == BUS_OWN_FILE_OUT ?
				    "save_out" : "copy_out";
	struct wl_win		*w = wscr.base.focus != NULL ?
				    WL_WIN(wscr.base.focus) : NULL;
	struct bus_session	*from, *to;
	const char		*owner;
	char			 name[BUS_OWN_NAME_MAX] = "", stamp[16];
	time_t			 now = time(NULL);
	struct tm		 tm;
	static uint64_t		 n;

	if (w == NULL || !wl_win_is_bus(w) || (from = w->bus_session) ==
	    NULL || (owner = bus_session_owner(from)) == NULL) {
		warnx("%s: the focused window is no disposable's", verb);
		return;
	}
	if (ctl_pipe_stop(from)) {
		warnx("%s: %s's pipe stopped", verb, bus_session_name(from));
		return;
	}
	if (session_now_ms() - wscr.focus_ms < OUT_SETTLE_MS) {
		warnx("%s: the focus moved as the key came; press it again",
		    verb);
		return;
	}
	if ((to = bus_session_for_name(owner)) == NULL) {
		warnx("%s: %s's owner %s is not up", verb,
		    bus_session_name(from), owner);
		return;
	}
	if (bus_session_minor(from) < BUS_MINOR_SPAWN_OWN ||
	    bus_session_minor(to) < BUS_MINOR_SPAWN_OWN) {
		warnx("%s: %s or %s takes no job of its own", verb,
		    bus_session_name(from), owner);
		return;
	}
	/*
	 * Its session's name, the time and a count of this run's: of
	 * [A-Za-z0-9._-], one a save, never one taken before.
	 */
	if (what == BUS_OWN_FILE_OUT) {
		if (localtime_r(&now, &tm) == NULL ||
		    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm) == 0)
			stamp[0] = '\0';
		(void)snprintf(name, sizeof(name), "%.32s-%.15s-%llu",
		    bus_session_name(from), stamp, (unsigned long long)++n);
	}
	if (ctl_pipe(from, what, to, what == BUS_OWN_FILE_OUT ? name : NULL,
	    verb) != 0) {
		warnx("%s: no job record", verb);
		return;
	}
	warnx("%s: %s into %s", verb, bus_session_name(from), owner);
}
