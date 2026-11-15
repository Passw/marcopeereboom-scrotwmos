#!/bin/sh
#
# Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#

# A stand-in for xwayland-satellite, run by scrotwmd-xsat (the test
# build, bin/scrotwmd/Makefile) for test_compositor_e2e's 9x.  The
# satellite is a client of scrotwmd whose toplevels are X11 windows of
# other programs: here one toplevel, wl_testapp's ($SWM_XSAT_APP), its
# app_id the window's class ($SWM_XSAT_CLASS), its lines (CLOSED among
# them) in $XDG_RUNTIME_DIR/order.log.  The X11 program behind it,
# $SWM_XSAT_CHROMIUM (hup_probe), is started here, inside the session,
# as $SWM_XSAT_RUN says:
#   twice   forked twice: its parent gone, it is an orphan
#   zombie  its parent never reaps it: once ended, a zombie
# The satellite's arguments (display, -ac) are not read.
log="$XDG_RUNTIME_DIR/order.log"
case "$SWM_XSAT_RUN" in
twice)
	( "$SWM_XSAT_CHROMIUM" "$log" & )
	;;
zombie)
	sh -c '"$0" "$1" & exec sleep 15' "$SWM_XSAT_CHROMIUM" "$log" &
	;;
esac
exec "$SWM_XSAT_APP" -t xsat -a "$SWM_XSAT_CLASS" -d 60000 >> "$log" 2>&1
