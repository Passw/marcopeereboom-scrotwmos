#
# Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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

# The compositor's control socket (scrotwmctl(1)), end to
# end, unprivileged: swm-wl with sessions of isolation none, scrotwmd in
# them, scrotwmctl on $XDG_RUNTIME_DIR/ctl.  The socket's mode; a
# client that asks waits, is answered nothing, is listed; it does not
# approve itself; it is approved or refused from the keyboard's list
# (MOD+Shift+u: Enter, Delete), each decision logged; an approval
# revoked (MOD+Shift+f) stops its job; a second connection waits again;
# one that goes while it waits; eight that wait shut out no refusal;
# then, each client approved as it waits, the sessions as F2 lists them;
# a job's stdout,
# stderr and status, its words as given, long and empty ones too, its
# stdin; eight megabytes of stdin and seventy of output whole; a client
# that does not read for a while holds its job, loses nothing, and is
# not dropped; a stop; a client gone stops its jobs; refusals said;
# sessions that lie about a job dropped, their jobs lost; the record of
# it all, each job's words, stdin, stdout, stderr and end whole, its
# chain checked, a byte changed found; no record, no socket; scrotwmctl's
# test commands on scrotwmd's own socket.  The peer of another uid takes
# root to make: test_bus_conn checks the door with a uid not ours.
#
# The keys are wtype's: <swm-wl> is the test build (testkeys/swm-wl),
# whose program keyboards are a device's, so a test types what a real
# keyboard does.  The shipped <real swm-wl> takes no list and no
# decision from them; that a device's key decides only on a list a real
# keyboard drew is test_panel_gate's (panel_may_act), and the release
# census refuses the test build (no_test_build).
#
# Usage: sh test_ctl.sh <swm-wl> <scrotwmd> <scrotwmctl> <lying_session>
#     <real swm-wl>

SWM_WL="${1:?usage: $0 <swm-wl> <scrotwmd> <scrotwmctl> <lying_session> <real swm-wl>}"
SCROTWMD="${2:?usage}"
CTL="${3:?usage}"
LYING="${4:?usage}"
REAL_WL="${5:?usage}"
IDLE="$(dirname "$LYING")/ctl_idle"

PLAN=66
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

for _b in "$SWM_WL" "$SCROTWMD" "$CTL" "$LYING" "$REAL_WL" "$IDLE"; do
	[ -x "$_b" ] || { echo "ERROR: $_b not found"; exit 1; }
done
command -v wtype > /dev/null 2>&1 || { echo "ERROR: no wtype"; exit 1; }
abs() { echo "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"; }
SCROTWMD=$(abs "$SCROTWMD")
LYING=$(abs "$LYING")

WORK=$(mktemp -d)
WM_PID=""
BG_PID=""
APPROVER=""
RW_PID=""
cleanup() {
	trap : INT TERM HUP
	kill_bounded "$APPROVER" 20
	kill_bounded "$RW_PID" 50
	kill_bounded "$BG_PID" 20
	kill_bounded "$WM_PID" 50
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

fail() {
	tally_fail "$@"
	printf "  --- compositor log (last 20 lines) ---\n"
	tail -20 "$WORK/wm.log" 2>/dev/null || true
}

# The lying daemon's lie by its name (lying_session.c).
for _m in other pastn twice flood taken; do
	ln -s "$LYING" "$WORK/lying_$_m"
done
cat > "$WORK/swm.conf" <<EOF2
bar_enabled		= 0
bar_font		= Terminus:pixelsize=16
workspace_limit		= 4
session_default		= test
session_isolation[test]	= none
session_daemon[test]	= $SCROTWMD
session_jobs[test]	= 1
session_isolation[shut]	= none
session_daemon[shut]	= $SCROTWMD
session_isolation[lie1]	= none
session_daemon[lie1]	= $WORK/lying_other
session_jobs[lie1]	= 1
session_isolation[lie2]	= none
session_daemon[lie2]	= $WORK/lying_pastn
session_jobs[lie2]	= 1
session_isolation[lie3]	= none
session_daemon[lie3]	= $WORK/lying_twice
session_jobs[lie3]	= 1
session_isolation[lie4]	= none
session_daemon[lie4]	= $WORK/lying_flood
session_jobs[lie4]	= 1
session_isolation[lie5]	= none
session_daemon[lie5]	= $WORK/lying_taken
session_jobs[lie5]	= 1
EOF2

WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORK" \
    "$SWM_WL" -f "$WORK/swm.conf" -j "$WORK/jobs" > "$WORK/wm.stdout" \
    2> "$WORK/wm.log" &
WM_PID=$!
WL=$(wl_socket "$WORK/wm.log" "$WORK" 50 "$WM_PID") || {
	echo "ERROR: the compositor did not start"
	cat "$WORK/wm.log"
	exit 1
}
ctl() { XDG_RUNTIME_DIR="$WORK" "$CTL" "$@"; }
# A key, or a chord (-M mod ... -k key -m mod ...), on the keyboard.
key() { WAYLAND_DISPLAY="$WL" XDG_RUNTIME_DIR="$WORK" wtype "$@"; }
# The clients' list opened (MOD+Shift+u); Up selects its first row,
# the oldest not approved, Enter approves it (approve_first), Delete
# refuses it (refuse_first); MOD+Shift+f revokes every approval.
list_open() {
	key -M alt -M shift -k u -m shift -m alt
	wait_log "panel 15: open" "$WORK/wm.log" 50
}
approve_first() { key -k Up; key -k Return; }
refuse_first() { key -k Up; key -k Delete; }

echo "=== the control socket ==="
if wait_log "ctl: listening on $WORK/ctl" "$WORK/wm.log" 50 &&
    [ -S "$WORK/ctl" ] && [ "$(stat -c %a "$WORK/ctl")" = 600 ]; then
	pass "the socket at \$XDG_RUNTIME_DIR/ctl, mode 0600"
else
	fail "no socket of mode 0600 at $WORK/ctl"
fi
wait_log "session test: launched" "$WORK/wm.log" 100 || true

echo "--- approval ---"
# <pid>: the id of the client of that pid that waits, from the list.
waits() {
	ctl waiting 2> /dev/null | awk -v p="$1" '$2 == p { print $1 }'
}
exe=$(readlink -f "$CTL")
list_open
# A refused client: an answer, early or late, comes before its close.
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- touch "$WORK/ran" \
    > /dev/null 2> "$WORK/err" &
BG_PID=$!
if wait_log "ctl: client [0-9]*, pid $BG_PID ($exe), waits for the \
keyboard's approval" "$WORK/wm.log" 50; then
	pass "a client that asks waits, said with its pid and program"
else
	fail "no wait said for pid $BG_PID"
fi
cid=$(waits "$BG_PID")
[ -n "$cid" ] && ctl waiting | grep -qx "$cid $BG_PID $exe" &&
    pass "waiting: its id, pid and program" ||
    fail "waiting" "$(ctl waiting 2>&1)"
ctl approve "$cid" > /dev/null 2>&1
[ $? != 0 ] && [ "$(waits "$BG_PID")" = "$cid" ] &&
    pass "a client approves nothing: no approve, it still waits" ||
    fail "client $cid approved by a client"
refuse_first
wait "$BG_PID"
rc=$?
BG_PID=""
[ "$rc" != 0 ] && ! grep -q "^job " "$WORK/err" && [ ! -e "$WORK/ran" ] &&
    pass "refused: it was answered nothing, its job never run" ||
    fail "refuse $cid: $rc" "$(cat "$WORK/err")"
grep -q "ctl: client $cid, pid .*, refused by the keyboard" \
    "$WORK/wm.log" &&
    pass "the refusal logged, the keyboard's" ||
    fail "no refusal in the log"
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- touch "$WORK/ran" \
    > /dev/null 2>&1 &
BG_PID=$!
poll 50 test -n "$(waits "$BG_PID")"
cid=$(waits "$BG_PID")
approve_first
wait "$BG_PID"
wrc=$?
BG_PID=""
[ "$wrc" = 0 ] && [ -e "$WORK/ran" ] &&
    pass "approve: the client is answered, its job run" ||
    fail "approve $cid: $wrc"
grep -q "ctl: client $cid, pid .*, approved by the keyboard" \
    "$WORK/wm.log" &&
    pass "the approval logged, the keyboard's" ||
    fail "no approval in the log"
# An approval revoked: the client closed, its job stopped.
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- sleep 60 \
    > /dev/null 2>&1 &
BG_PID=$!
poll 50 test -n "$(waits "$BG_PID")"
cid=$(waits "$BG_PID")
approve_first
wait_log "ctl: client $cid, .*approved by the keyboard" "$WORK/wm.log" 50
key -M alt -M shift -k f -m shift -m alt
if poll 50 exited "$BG_PID" &&
    wait_log "ctl: client $cid, .*revoked by the keyboard" \
    "$WORK/wm.log" 50 &&
    wait_log "ctl: every approval revoked by the keyboard: 1" \
    "$WORK/wm.log" 50; then
	pass "revoke: the approval gone, the client closed, said"
else
	fail "revoke of client $cid"
fi
wait "$BG_PID" 2> /dev/null
BG_PID=""
# A second connection of the same program waits again.
XDG_RUNTIME_DIR="$WORK" "$CTL" sessions > /dev/null 2>&1 &
BG_PID=$!
poll 50 test -n "$(waits "$BG_PID")" &&
    pass "a new connection waits again: each approval its own" ||
    fail "a new connection was not held"
cid=$(waits "$BG_PID")
kill -9 "$BG_PID"
wait "$BG_PID" 2> /dev/null
if wait_log "ctl: client $cid, .*dropped: it went while it waited" \
    "$WORK/wm.log" 50 && [ -z "$(waits "$BG_PID")" ]; then
	pass "a client that goes while it waits: dropped, said, not listed"
else
	fail "client $cid gone while it waited"
fi
BG_PID=""
# The row selected goes: Enter approves nothing, not the row now first.
XDG_RUNTIME_DIR="$WORK" "$CTL" sessions > /dev/null 2>&1 &
GONE=$!
poll 50 test -n "$(waits "$GONE")"
XDG_RUNTIME_DIR="$WORK" "$CTL" sessions > /dev/null 2>&1 &
BG_PID=$!
poll 50 test -n "$(waits "$BG_PID")"
key -k Up
kill -9 "$GONE"
wait "$GONE" 2> /dev/null
poll 50 test -z "$(waits "$GONE")"
key -k Return
if wait_log "panel 15: the list changed; nothing done" "$WORK/wm.log" 50 &&
    [ -n "$(waits "$BG_PID")" ]; then
	pass "the client selected gone: Enter approves no other"
else
	fail "a vanished selection approved another"
fi
refuse_first
wait "$BG_PID" 2> /dev/null
BG_PID=""
# A client that asks nothing is never approved.
XDG_RUNTIME_DIR="$WORK" "$IDLE" > "$WORK/idle.out" 2>&1 &
BG_PID=$!
poll 50 grep -q READY "$WORK/idle.out"
approve_first
if wait_log "ctl: client [0-9]*, pid $BG_PID (.*), asks nothing: not \
approved" "$WORK/wm.log" 50 &&
    ! grep -q "pid $BG_PID, .*approved by the keyboard" "$WORK/wm.log"; then
	pass "a client that asks nothing: not approved, said"
else
	fail "an idle client approved"
fi
kill_bounded "$BG_PID" 20
BG_PID=""

echo "--- the most not approved, all waiting ---"
FILL=""
for _i in 1 2 3 4 5 6 7 8; do
	XDG_RUNTIME_DIR="$WORK" "$CTL" sessions > /dev/null 2>&1 &
	FILL="$FILL $!"
done
for _p in $FILL; do
	poll 50 grep -q "pid $_p (.*), waits for the keyboard's approval" \
	    "$WORK/wm.log"
done
# A ninth not approved, this list's own connection: the oldest goes.
ctl waiting > /dev/null 2>&1
n=$(grep -c "refused by the keyboard" "$WORK/wm.log")
refuse_first
if poll 50 test "$(grep -c "refused by the keyboard" "$WORK/wm.log")" \
    -gt "$n"; then
	pass "eight waiting: one refused all the same"
else
	fail "eight waiting: no refusal" "$(tail -5 "$WORK/wm.log")"
fi
grep -q "dropped: the oldest not approved, at the most not approved" \
    "$WORK/wm.log" &&
    pass "at the most not approved, the oldest of them makes room" ||
    fail "no room made at the most not approved"
for _p in $FILL; do
	kill_bounded "$_p" 20
done

# From here each client is approved as it waits, from the keyboard.
key -k Escape
ctl_approver "$WORK" "$WL" "$CTL" alt u &
APPROVER=$!

ctl sessions > "$WORK/sessions" 2>&1
if grep -qx "test none up" "$WORK/sessions" &&
    grep -qx "lie1 none up" "$WORK/sessions" &&
    ! grep -q "^host " "$WORK/sessions"; then
	pass "sessions: each, its kind, up; not the host"
else
	fail "sessions" "$(cat "$WORK/sessions")"
fi
! grep -q "^shut " "$WORK/sessions" &&
    pass "sessions: not one without session_jobs" ||
    fail "sessions: shut listed" "$(cat "$WORK/sessions")"
ctl spawn shut -- true > /dev/null 2>&1
rc=$?
[ "$rc" = 125 ] && pass "spawn: refused in a session without session_jobs" ||
    fail "spawn in shut: $rc, not 125"

echo "--- a job ---"
ctl spawn test -- sh -c 'echo hello; echo there >&2; exit 4' \
    > "$WORK/out" 2> "$WORK/err"
rc=$?
if [ "$(cat "$WORK/out")" = hello ] && grep -qx there "$WORK/err"; then
	pass "its stdout here, its stderr here apart"
else
	fail "its output" "$(cat "$WORK/out" "$WORK/err")"
fi
[ "$rc" = 4 ] && pass "its status, 4, scrotwmctl's" ||
    fail "status $rc, not 4"
grep -q "^job [0-9]*$" "$WORK/err" && pass "its id on stderr" ||
    fail "no job id" "$(cat "$WORK/err")"
hello=$(sed -n 's/^job //p' "$WORK/err")
ctl spawn test -- sh -c 'kill -TERM $$' > /dev/null 2>&1
rc=$?
[ "$rc" = 143 ] && pass "a job killed by TERM: 128 + 15" ||
    fail "a killed job: $rc, not 143"
ctl spawn test -- printf "%s|" "it's" 'a $HOME' '' x > "$WORK/out" \
    2>/dev/null
[ "$(cat "$WORK/out")" = "it's|a \$HOME||x|" ] &&
    pass "its words reach it as they were, quote, dollar, an empty one" ||
    fail "the words" "$(cat "$WORK/out")"
long=$(head -c 120000 /dev/zero | tr '\0' a)
n=$(ctl spawn test -- sh -c 'for w; do printf %s "$w"; done | wc -c' sh \
    "$long" "$long" "$long" 2>/dev/null)
[ "$n" = 360000 ] && pass "three words of 120000 bytes, whole" ||
    fail "long words: $n"

echo "--- its stdin ---"
printf "a prompt\nof two lines\n" > "$WORK/prompt"
ctl spawn test --stdin-file "$WORK/prompt" -- cat > "$WORK/out" 2>/dev/null
cmp -s "$WORK/prompt" "$WORK/out" && pass "--stdin-file: the job reads it" ||
    fail "stdin" "$(cat "$WORK/out")"
head -c 8388608 /dev/urandom > "$WORK/big"
ctl spawn test --stdin-file "$WORK/big" -- cat > "$WORK/out" 2> "$WORK/err"
big=$(sed -n 's/^job //p' "$WORK/err")
cmp -s "$WORK/big" "$WORK/out" &&
    pass "eight megabytes of stdin, through and back, whole" ||
    fail "the big stdin" "$(wc -c < "$WORK/out") bytes back"
n=$(head -c 5000000 /dev/zero |
    ctl spawn test --stdin-file - -- wc -c 2>/dev/null)
[ "$n" = 5000000 ] && pass "five megabytes streamed from a pipe, whole" ||
    fail "the streamed stdin: $n"
# Its stdin window full while its output waits on a slow reader: the
# client is read no more until the job takes some, and never dropped.
n=$(ctl spawn test --stdin-file "$WORK/big" -- cat 2>/dev/null |
    { sleep 3; wc -c; })
[ "$n" = 8388608 ] &&
    pass "stdin and output both held back: whole, the client kept" ||
    fail "stdin to a slow reader: $n bytes"
echo "a line" | ctl spawn test --stdin-file - -- wc -l > "$WORK/out" \
    2>/dev/null
[ "$(tr -d ' ' < "$WORK/out")" = 1 ] && pass "--stdin-file -: ours" ||
    fail "stdin -" "$(cat "$WORK/out")"
ctl spawn test -- cat > "$WORK/out" 2>/dev/null
rc=$?
[ "$rc" = 0 ] && [ ! -s "$WORK/out" ] &&
    pass "no --stdin-file: the job's stdin ends at once" ||
    fail "no stdin: $rc"
n=$(ctl spawn test -- head -c 70000000 /dev/zero 2>/dev/null | wc -c)
[ "$n" = 70000000 ] && pass "seventy megabytes of output, whole" ||
    fail "the chatty job: $n bytes"

echo "--- get and ls ---"
# What a job that runs wrote, read where it runs: a job of its own.
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- \
    sh -c "echo made > $WORK/art; exec sleep 60" > /dev/null \
    2> "$WORK/err" &
BG_PID=$!
poll 50 grep -q "^job " "$WORK/err"
poll 50 test -s "$WORK/art"
id=$(sed -n 's/^job //p' "$WORK/err")
[ "$(ctl get "$id" "$WORK/art" 2>/dev/null)" = made ] &&
    ctl ls "$id" "$WORK" 2>/dev/null | grep -q " art$" &&
    pass "get and ls: what a job wrote, where it runs" ||
    fail "get $id" "$(ctl get "$id" "$WORK/art" 2>&1)"
ctl get 99999 /etc/hostname > /dev/null 2> "$WORK/err2"
rc=$?
[ "$rc" = 125 ] && grep -q "no job 99999 runs" "$WORK/err2" &&
    pass "get of no job: refused, said" || fail "get 99999: $rc"
ctl stop "$id" > /dev/null 2>&1
wait "$BG_PID" 2>/dev/null
BG_PID=""

echo "--- no cap on approved clients ---"
MANY=""
# Each started once the one before runs: twelve approved at once, past
# the eight that may wait.
for _i in 1 2 3 4 5 6 7 8 9 10 11 12; do
	XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- \
	    sh -c "sleep 15; echo \$\$" > "$WORK/many.$_i" \
	    2> "$WORK/many.$_i.err" &
	MANY="$MANY $!"
	poll 100 grep -q "^job " "$WORK/many.$_i.err"
done
_ok=0
for _p in $MANY; do
	wait "$_p" && _ok=$((_ok + 1))
done
[ "$_ok" = 12 ] &&
    [ "$(cat "$WORK"/many.[0-9] "$WORK"/many.[0-9][0-9] | sort -u |
    wc -l)" = 12 ] &&
    pass "twelve clients approved, their jobs at once, each its own" ||
    fail "twelve clients: $_ok ended well"

echo "--- a stop ---"
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- sleep 60 > /dev/null \
    2> "$WORK/err" &
BG_PID=$!
poll 50 grep -q "^job " "$WORK/err"
id=$(sed -n 's/^job //p' "$WORK/err")
if ctl stop "$id" > "$WORK/stop" 2>&1; then
	pass "stop $id: answered ok"
else
	fail "stop $id" "$(cat "$WORK/stop")"
fi
wait "$BG_PID"
rc=$?
BG_PID=""
[ "$rc" = 143 ] && pass "the stopped job ends by TERM" ||
    fail "the stopped job: $rc"
ctl stop 99999 > "$WORK/stop" 2>&1
rc=$?
[ "$rc" = 1 ] && grep -q "no job 99999" "$WORK/stop" &&
    pass "stop of no job: refused, said" || fail "stop 99999: $rc"

echo "--- a child of its own session ---"
# Its leader gone, its group empty: what holds its pipe left the group,
# and no signal reaches it.  A stop ends the job all the same.
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- \
    sh -c "echo \$\$ > $WORK/lpid; setsid sleep 60 & echo \$! > $WORK/cpid" \
    > /dev/null 2> "$WORK/err" &
BG_PID=$!
poll 50 grep -q "^job " "$WORK/err"
poll 50 test -s "$WORK/cpid"
id=$(sed -n 's/^job //p' "$WORK/err")
# The leader reaped, not a zombie: its group is empty.
poll 50 test ! -e "/proc/$(cat "$WORK/lpid")"
if ctl stop "$id" > "$WORK/stop" 2>&1 && poll 50 exited "$BG_PID"; then
	pass "a stop ends a job whose pipe a setsid child holds"
else
	fail "the job of a setsid child did not end on stop"
fi
wait "$BG_PID" 2>/dev/null
BG_PID=""
kill "$(cat "$WORK/cpid")" 2>/dev/null
ctl sessions > /dev/null 2>&1 && pass "the compositor answers after it" ||
    fail "the compositor does not answer"

echo "--- a client gone ---"
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- \
    sh -c "echo \$\$ > $WORK/pid; exec sleep 60" > /dev/null 2>&1 &
BG_PID=$!
poll 50 test -s "$WORK/pid"
jpid=$(cat "$WORK/pid")
kill -9 "$BG_PID"
wait "$BG_PID" 2>/dev/null
BG_PID=""
if [ -n "$jpid" ] && poll 80 exited "$jpid"; then
	pass "its client killed, the job is stopped"
else
	fail "the job $jpid outlived its client"
fi

# A job that takes no TERM, stopped, then its client gone: its KILL
# comes CTL_KILL_MS (5 s) after its TERM, not at once.
XDG_RUNTIME_DIR="$WORK" "$CTL" spawn test -- \
    sh -c "trap '' TERM; echo \$\$ > $WORK/pid2; while :; do sleep 1; done" \
    > /dev/null 2> "$WORK/err" &
BG_PID=$!
poll 50 grep -q "^job " "$WORK/err"
poll 50 test -s "$WORK/pid2"
id=$(sed -n 's/^job //p' "$WORK/err")
jpid=$(cat "$WORK/pid2")
ctl stop "$id" > /dev/null 2>&1
t0=$(date +%s)
kill -9 "$BG_PID"
wait "$BG_PID" 2>/dev/null
BG_PID=""
if poll 100 exited "$jpid"; then
	pass "its KILL within the grace's end"
	[ $(($(date +%s) - t0)) -ge 4 ] &&
	    pass "stopped, then its client gone: its grace stands" ||
	    fail "the job was killed at once"
else
	fail "the job $jpid that takes no TERM outlived its grace"
	kill -9 "$jpid" 2>/dev/null
fi

echo "--- a client that does not read for a while ---"
n=$(ctl spawn test -- head -c 4000000 /dev/zero 2>/dev/null |
    { sleep 3; wc -c; })
[ "$n" = 4000000 ] &&
    pass "its job waits for it, and all of its output comes" ||
    fail "a slow client: $n bytes"
! grep -q "does not read" "$WORK/wm.log" &&
    pass "a slow client is not dropped" || fail "a slow client dropped"

echo "--- refusals ---"
ctl spawn nosuch -- true > /dev/null 2> "$WORK/err"
rc=$?
[ "$rc" = 125 ] && grep -q "no session nosuch" "$WORK/err" &&
    pass "no such session: 125, said" || fail "nosuch: $rc"
ctl spawn host -- true > /dev/null 2> "$WORK/err"
rc=$?
[ "$rc" = 125 ] && grep -q "no session host" "$WORK/err" &&
    pass "the host: no session for a job" || fail "host: $rc"
long=$(head -c 120000 /dev/zero | tr '\0' a)
ctl spawn test -- echo "$long" "$long" "$long" "$long" "$long" "$long" \
    "$long" "$long" "$long" > /dev/null 2> "$WORK/err"
rc=$?
[ "$rc" = 1 ] && grep -q "give the rest on stdin" "$WORK/err" &&
    pass "words past a megabyte: refused before they are sent, said" ||
    fail "words past a megabyte: $rc" "$(cat "$WORK/err")"

echo "--- sessions that lie ---"
for _s in lie1 lie2; do
	ctl spawn "$_s" -- true > /dev/null 2> "$WORK/err"
	rc=$?
	if [ "$rc" = 125 ] && grep -q "went away" "$WORK/err" &&
	    wait_log "session $_s: .*session gone" "$WORK/wm.log" 30; then
		pass "$_s: dropped, its job lost"
	else
		fail "$_s: $rc" "$(cat "$WORK/err")"
	fi
done
# Its first end is the job's; the second, of a job over, the lie.
ctl spawn lie3 -- true > /dev/null 2> "$WORK/err"
rc=$?
if [ "$rc" = 0 ] && wait_log "session lie3: .*session gone" \
    "$WORK/wm.log" 30; then
	pass "lie3: its job ends at its first end, dropped at its second"
else
	fail "lie3: $rc" "$(cat "$WORK/err")"
fi
ctl spawn lie4 -- true 2> "$WORK/err" | sleep 3
if wait_log "session lie4: job [0-9]*: output past its window" \
    "$WORK/wm.log" 30 &&
    wait_log "session lie4: .*session gone" "$WORK/wm.log" 30; then
	pass "lie4: output past its window, dropped"
else
	fail "lie4" "$(cat "$WORK/err")"
fi
ctl spawn lie5 --stdin-file /dev/null -- true > /dev/null 2> "$WORK/err"
rc=$?
if [ "$rc" = 125 ] && grep -q "went away" "$WORK/err" &&
    wait_log "session lie5: job [0-9]*: 1 bytes of stdin taken, 0 sent" \
    "$WORK/wm.log" 30; then
	pass "lie5: stdin taken that was never sent, dropped, its job lost"
else
	fail "lie5: $rc" "$(cat "$WORK/err")"
fi
grep -q "session lie1: SPAWN_OUT of job .*which it was not given" \
    "$WORK/wm.log" && grep -q "session lie2: a bad SPAWN_OUT" \
    "$WORK/wm.log" && grep -q "session lie3: SPAWN_EXIT of job" \
    "$WORK/wm.log" && pass "each lie said for what it is" ||
    fail "the lies' words"

echo "--- the record ---"
R="$WORK/jobs"
"$CTL" record "$R" > "$WORK/rec" 2> "$WORK/err"
rc=$?
if [ "$rc" = 0 ] && head -1 "$WORK/rec" | grep -q "^1 1 .* 0 open " &&
    grep -q " client [0-9]* pid [0-9]* uid [0-9]* exe .*approved by the \
keyboard" "$WORK/rec" && grep -q " client [0-9]* .* revoked by the \
keyboard" "$WORK/rec" && grep -q " $hello job .* session test as test argc 3$" \
    "$WORK/rec"; then
	pass "the record: every entry in its chain; clients, approvals, jobs"
else
	fail "record: $rc" "$(cat "$WORK/err"; tail -3 "$WORK/rec")"
fi
[ "$("$CTL" record "$R" "$hello" stdout)" = hello ] &&
    [ "$("$CTL" record "$R" "$hello" stderr)" = there ] &&
    [ "$("$CTL" record "$R" "$hello" words | tr '\0' '|')" = \
    "sh|-c|echo hello; echo there >&2; exit 4|" ] &&
    grep -q " $hello exit [0-9]* status 0x400 flags 0x0$" "$WORK/rec" &&
    pass "a job's words, stdout, stderr and end, each as it was" ||
    fail "the record of job $hello" "$(grep " $hello " "$WORK/rec")"
[ "$(ctl output "$hello" stdout 2>/dev/null)" = hello ] &&
    [ "$(ctl output "$hello" stderr 2>/dev/null)" = there ] &&
    pass "output: a job's streams read back from the record, its owner's" ||
    fail "output $hello" "$(ctl output "$hello" stdout 2>&1)"
[ "$("$CTL" record "$R" "1.$hello" stdout)" = hello ] &&
    ! "$CTL" record "$R" "$hello" bogus > /dev/null 2>&1 &&
    pass "a job by run.job; a kind not a job's bytes refused" ||
    fail "record by run.job"
"$CTL" record "$R" "$big" stdin | cmp -s - "$WORK/big" &&
    "$CTL" record "$R" "$big" stdout | cmp -s - "$WORK/big" &&
    pass "eight megabytes of stdin and of stdout, recorded whole" ||
    fail "the record of job $big"
cp "$R" "$WORK/jobs.bad"
n=$(($(wc -c < "$WORK/jobs.bad") / 2))
printf x | dd of="$WORK/jobs.bad" bs=1 seek="$n" conv=notrunc \
    2>/dev/null
"$CTL" record "$WORK/jobs.bad" > /dev/null 2> "$WORK/err"
rc=$?
[ "$rc" = 1 ] && grep -q "the chain breaks\|a malformed entry" \
    "$WORK/err" && pass "a byte changed: found, said" ||
    fail "a changed record: $rc" "$(cat "$WORK/err")"

echo "--- scrotwmctl's test commands ---"
"$CTL" > /dev/null 2> "$WORK/usage"
grep -q "^  ping$" "$WORK/usage" && grep -q "spawn <session>" \
    "$WORK/usage" && pass "usage: both sets of commands" ||
    fail "usage" "$(cat "$WORK/usage")"
"$SCROTWMD" -s "$WORK/swd.sock" > "$WORK/swd.log" 2>&1 &
BG_PID=$!
poll 50 test -S "$WORK/swd.sock"
"$CTL" -s "$WORK/swd.sock" shutdown > /dev/null 2>&1
poll 50 exited "$BG_PID" && pass "shutdown on scrotwmd's socket" ||
    fail "scrotwmd did not shut down"
kill_bounded "$BG_PID" 10
BG_PID=""

echo "--- no session takes jobs ---"
W2=$WORK/nojobs
mkdir -m 0700 "$W2"
cat > "$W2/swm.conf" <<EOF3
bar_enabled		= 0
session_default		= test
session_isolation[test]	= none
session_daemon[test]	= $SCROTWMD
EOF3
# Its record a copy of the first's with an entry a write cut short.
cp "$R" "$W2/jobs"
printf "17 12" >> "$W2/jobs"
WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$W2" \
    "$SWM_WL" -f "$W2/swm.conf" -j "$W2/jobs" > /dev/null 2> "$W2/wm.log" &
BG_PID=$!
if wl_socket "$W2/wm.log" "$W2" 50 "$BG_PID" > /dev/null &&
    wait_log "session test: launched" "$W2/wm.log" 100 &&
    [ ! -e "$W2/ctl" ] && ! grep -q "ctl: listening" "$W2/wm.log"; then
	pass "no control socket when no session sets session_jobs"
else
	fail "a control socket with no session_jobs" "$(ls -l "$W2")"
fi
kill_bounded "$BG_PID" 50
BG_PID=""
"$CTL" record "$W2/jobs" > "$WORK/rec2" 2> "$WORK/err"
rc=$?
[ "$rc" = 1 ] && grep -q "a malformed entry" "$WORK/err" &&
    grep -q "^2 1 [0-9.]* 0 open [0-9]* at [0-9]* pid " "$WORK/rec2" &&
    [ "$(grep -c " open " "$WORK/rec2")" = 2 ] &&
    pass "an entry cut short: said, and the next run read whole" ||
    fail "a torn record: $rc" "$(cat "$WORK/err"; tail -2 "$WORK/rec2")"

echo "--- no record ---"
W3=$WORK/norecord
mkdir -m 0700 "$W3"
cat > "$W3/swm.conf" <<EOF4
bar_enabled		= 0
session_default		= test
session_isolation[test]	= none
session_daemon[test]	= $SCROTWMD
session_jobs[test]	= 1
EOF4
WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$W3" \
    "$SWM_WL" -f "$W3/swm.conf" > /dev/null 2> "$W3/wm.log" &
BG_PID=$!
if wl_socket "$W3/wm.log" "$W3" 50 "$BG_PID" > /dev/null &&
    wait_log "ctl: no job record (swm-wl -j); no control socket" \
    "$W3/wm.log" 50 && [ ! -e "$W3/ctl" ]; then
	pass "no record: no control socket, said"
else
	fail "a control socket with no record" "$(ls -l "$W3")"
fi
kill_bounded "$BG_PID" 50
BG_PID=""

echo "--- the shipped swm-wl ---"
# Its wtype keys are a program's: they open no list and decide nothing.
W5=$WORK/real
mkdir -m 0700 "$W5"
sed 's/^session_default.*/session_default		= test/' "$WORK/swm.conf" \
    > "$W5/swm.conf"
WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$W5" \
    "$REAL_WL" -f "$W5/swm.conf" -j "$W5/jobs" > /dev/null \
    2> "$W5/wm.log" &
RW_PID=$!
WL5=$(wl_socket "$W5/wm.log" "$W5" 50 "$RW_PID") || WL5=""
wait_log "ctl: listening on $W5/ctl" "$W5/wm.log" 50 || :
XDG_RUNTIME_DIR="$W5" "$CTL" sessions > /dev/null 2>&1 &
BG_PID=$!
wait_log "pid $BG_PID (.*), waits for the keyboard's approval" \
    "$W5/wm.log" 50 || :
WAYLAND_DISPLAY="$WL5" XDG_RUNTIME_DIR="$W5" wtype -M alt -M shift -k u \
    -m shift -m alt -k Up -k Return 2> /dev/null
if [ -n "$WL5" ] && wait_log "ctl: the list from a program's keyboard, \
refused" "$W5/wm.log" 50 && ! grep -q "panel 15: open" "$W5/wm.log" &&
    ! grep -q "approved by the keyboard" "$W5/wm.log" &&
    ! exited "$BG_PID"; then
	pass "the shipped swm-wl: wtype opens no list, approves nothing"
else
	fail "the shipped swm-wl took wtype's keys" "$(tail -5 "$W5/wm.log")"
fi
kill_bounded "$BG_PID" 20
kill_bounded "$RW_PID" 50
BG_PID=""

echo "--- the release census ---"
# no_test_build (the Makefile's): the test build refused, swm-wl let by.
census() {
	printf 'census:\n\t@$(call no_test_build,release,census,%s)\n' "$1" |
	    (cd "$(dirname "$0")/.." && make -s -f Makefile -f - census) \
	    > /dev/null 2>&1
}
census "$(abs "$SWM_WL")"
crc=$?
census "$(abs "$REAL_WL")"
rrc=$?
[ "$crc" != 0 ] && [ "$rrc" = 0 ] &&
    pass "the census refuses the keys' test build, takes swm-wl" ||
    fail "census: the test build $crc, swm-wl $rrc"

tally_done
