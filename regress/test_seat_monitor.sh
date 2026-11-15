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

# The monitor as seat provider, end to end.
#
# test_seat.c proves the server's logic over a socketpair.  This
# proves the wiring: that the monitor creates the seat before the
# compositor can ask for it, serves it from its own poll loop to the
# compositor's pid alone (a real libseat client
# of another pid is refused at accept, twice, the monitor up), and
# takes the socket with it when it goes.
#
# The system seat manager is stopped for the duration, because a test
# that passes with seatd running has proved nothing about us.
#
# Usage: sh test_seat_monitor.sh <swm-wl>

set -u

SWM_WL="${1:?usage: $0 <swm-wl>}"
BIN="$(dirname "$SWM_WL")"
LIVE="${LIVE:-$(cd "$BIN/../../regress" 2>/dev/null && pwd)/test_seat_live}"
[ -x "$LIVE" ] || LIVE="$(dirname "$0")/../build/regress/test_seat_live"

SOCK=/run/scrotwmos/seat.sock
SOCKDIR=/run/scrotwmos

PLAN=9
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"
WM_PID=""
SEATD_WAS_UP=0
WORKDIR=$(mktemp -d /tmp/swmseat.XXXXXX)

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	kill_bounded "$WM_PID" 50 sudo -n
	sudo -n rm -rf "$SOCKDIR" 2>/dev/null || true
	rm -rf "$WORKDIR" 2>/dev/null || sudo -n rm -rf "$WORKDIR" || true
	# Put the machine back the way we found it.
	if [ "$SEATD_WAS_UP" = 1 ]; then
		sudo -n sv start seatd >/dev/null 2>&1 || true
	fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

echo "=== seat monitor tests ==="

sudo -n true 2>/dev/null || skip "no passwordless sudo; the monitor is root"
[ -x "$SWM_WL" ] || skip "no compositor at $SWM_WL"
[ -x "$LIVE" ] || skip "test_seat_live not built"

# Stop the system seat manager: passing with seatd up proves nothing.
if sudo -n sv status seatd 2>/dev/null | grep -q '^run:'; then
	SEATD_WAS_UP=1
	sudo -n sv stop seatd >/dev/null 2>&1
	sleep 1
fi
if [ -S /run/seatd.sock ] && sudo -n sv status seatd 2>/dev/null | \
    grep -q '^run:'; then
	skip "could not stop the system seat manager"
fi
pass "system seat manager is down for the duration"

# A config with no sessions: this test is about the seat, and a
# session would drag container plumbing into a seat question.
# session_default = host names no session to launch -- it only satisfies
# the spawn guard (a config that can route nothing refuses to start),
# without adding isolation or a daemon.
cat > "$WORKDIR/swm.conf" <<CONF
bar_enabled		= 0
session_default		= host
CONF

# ── The monitor comes up and creates the seat ───────────────────────
sudo -n env HOME="$HOME" SUDO_UID="$(id -u)" SUDO_GID="$(id -g)" \
    XDG_RUNTIME_DIR="$WORKDIR" WLR_BACKENDS=headless WLR_RENDERER=pixman \
    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$WORKDIR/wm.log" 2>&1 &
WM_PID=$!

_i=0
while [ $_i -lt 100 ]; do
	[ -S "$SOCK" ] && break
	sleep 0.1
	_i=$((_i + 1))
done

if [ -S "$SOCK" ]; then
	pass "the monitor created the seat socket"
else
	fail "no seat socket appeared"
	echo "--- compositor log ---"
	tail -10 "$WORKDIR/wm.log" 2>/dev/null | sed 's/^/    /'
	tally_done
fi

# ── It belongs to the user, not to root ─────────────────────────────
_owner=$(sudo -n stat -c '%U' "$SOCK" 2>/dev/null)
_mode=$(sudo -n stat -c '%a' "$SOCK" 2>/dev/null)
_dmode=$(sudo -n stat -c '%a' "$SOCKDIR" 2>/dev/null)
[ "$_owner" = "$(id -un)" ] && pass "the socket is owned by the invoking user" \
	|| fail "socket owned by '$_owner', want '$(id -un)'"
[ "$_mode" = "600" ] && pass "the socket is 0600" \
	|| fail "socket mode is $_mode, want 600"
[ "$_dmode" = "700" ] && pass "the socket directory is 0700" \
	|| fail "socket dir mode is $_dmode, want 700"

# ── A real libseat client of another pid is refused at accept ──────
# The seat serves the compositor's pid alone (seat_server_accept,
# SO_PEERCRED): a program of the same uid never holds the display's
# master file.  test_seat proves the compositor's own connect served;
# here a real libseat, from a process of its own, is closed at accept:
# its open of the seat fails, and the monitor stays up.
refused() {
	! SEATD_SOCK="$SOCK" LIBSEAT_BACKEND=seatd "$LIVE" > "$1" 2>&1 &&
	    grep -q 'FAIL: real libseat opened our seat' "$1" &&
	    sudo -n kill -0 "$WM_PID" 2>/dev/null && [ -S "$SOCK" ]
}
if refused "$WORKDIR/live.log"; then
	pass "an outside libseat client is refused at accept, the monitor up"
else
	fail "an outside libseat client was served, or the monitor went"
	sed 's/^/    /' "$WORKDIR/live.log"
fi

# ── Another after it: refused the same, the seat still listening ────
if refused "$WORKDIR/live2.log"; then
	pass "a second outside client is refused, the seat still listening"
else
	fail "a second outside client was served, or the seat went"
	sed 's/^/    /' "$WORKDIR/live2.log"
fi

# ── The monitor is still alive after all that ───────────────────────
if sudo -n kill -0 "$WM_PID" 2>/dev/null; then
	pass "the monitor survived the seat traffic"
else
	fail "the monitor died serving the seat"
fi

# ── And takes the socket with it when it goes ───────────────────────
sudo -n kill "$WM_PID" 2>/dev/null
_i=0
while [ $_i -lt 100 ]; do
	sudo -n kill -0 "$WM_PID" 2>/dev/null || break
	sleep 0.1
	_i=$((_i + 1))
done
WM_PID=""
sleep 1

if [ -e "$SOCK" ] || [ -d "$SOCKDIR" ]; then
	fail "the seat socket outlived the monitor"
else
	pass "the seat socket goes down with the monitor"
fi

tally_done
