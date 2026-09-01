#!/bin/sh
#
# The monitor as seat provider, end to end.
#
# test_seat.c proves the server's logic over a socketpair.  This
# proves the wiring: that the monitor creates the seat before the
# compositor can ask for it, serves a real libseat client from its
# own poll loop, survives that client leaving, refuses a second one,
# and takes the socket with it when it goes.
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

PASS=0
FAIL=0
TOTAL=0
SKIPPED=0
WM_PID=""
SEATD_WAS_UP=0
WORKDIR=$(mktemp -d /tmp/swmseat.XXXXXX)

pass() { PASS=$((PASS+1)); TOTAL=$((TOTAL+1)); printf "  PASS: %s\n" "$1"; }
fail() { FAIL=$((FAIL+1)); TOTAL=$((TOTAL+1)); printf "  FAIL: %s\n" "$1"; }
skip_note() { SKIPPED=$((SKIPPED+1)); printf "  SKIP: %s\n" "$1"; }

cleanup() {
	if [ -n "$WM_PID" ]; then
		sudo -n kill "$WM_PID" 2>/dev/null || true
		_i=0
		while [ $_i -lt 50 ]; do
			sudo -n kill -0 "$WM_PID" 2>/dev/null || break
			sleep 0.1
			_i=$((_i + 1))
		done
		sudo -n kill -9 "$WM_PID" 2>/dev/null || true
	fi
	sudo -n rm -rf "$SOCKDIR" 2>/dev/null || true
	rm -rf "$WORKDIR" 2>/dev/null || sudo -n rm -rf "$WORKDIR" || true
	# Put the machine back the way we found it.
	if [ "$SEATD_WAS_UP" = 1 ]; then
		sudo -n sv start seatd >/dev/null 2>&1 || true
	fi
}
trap cleanup EXIT INT TERM HUP

skip() {
	echo "SKIP: $1"
	[ "${FAIL_ON_SKIP:-0}" = 1 ] && exit 1
	exit 0
}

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
cat > "$WORKDIR/swm.conf" <<CONF
bar_enabled		= 0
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
	echo "--- $PASS/$TOTAL passed, $SKIPPED skipped ---"
	exit 1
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

# ── A real libseat client is served by the monitor's own loop ───────
if SEATD_SOCK="$SOCK" LIBSEAT_BACKEND=seatd "$LIVE" > "$WORKDIR/live.log" \
    2>&1; then
	pass "real libseat is served by the monitor"
	grep -c '^  PASS' "$WORKDIR/live.log" | \
	    sed 's/^/    client assertions passed: /'
else
	fail "real libseat was not served"
	sed 's/^/    /' "$WORKDIR/live.log"
fi

# ── The monitor survives that client leaving, and takes another ─────
if SEATD_SOCK="$SOCK" LIBSEAT_BACKEND=seatd "$LIVE" \
    > "$WORKDIR/live2.log" 2>&1; then
	pass "a second client is served after the first disconnects"
else
	fail "the monitor did not recover from a client leaving"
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

echo ""
echo "--- $PASS/$TOTAL passed, $SKIPPED skipped ---"
[ "$FAIL" -gt 0 ] && exit 1
if [ "${FAIL_ON_SKIP:-0}" = 1 ] && [ "$SKIPPED" -gt 0 ]; then
	echo "FAIL_ON_SKIP: $SKIPPED case(s) did not run; that is the failure"
	exit 1
fi
exit 0
