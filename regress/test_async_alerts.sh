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
# test_async_alerts.sh -- the async channel end to end
# (doc/open-questions.html #open-chan): a session's end, raised
# by the root monitor, read and said by the compositor.  swm-wl runs as
# root on the headless backend, in a mount namespace with a /run of its
# own, so its seat socket is nobody else's.  Four container sessions on
# the host's own root (--rootfsislash-is-ok-with-me), read-only: one
# whose daemon closes its bus and sleeps, destroyed by the monitor's
# SIGTERM, which is no end to raise; one whose daemon ends by SIGSEGV,
# which the reaper, its namespace's init, can only pass on as exit 139,
# and must be raised as killed; one whose daemon exits 2, the code a VMM
# gives a hostile guest, which from a container must be an error and
# never hostile; and one whose daemon is scrotwmd, killed by signal 9.
# For each, the monitor's log line, and the compositor's alert line by
# its code and the session's name.
# Read from the log, waited for, never slept on.
#
# usage: sh test_async_alerts.sh [swm-wl [scrotwmd]]   (root: check-root)

exited() {
	_s=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
	case "$_s" in
	"" | Z)	return 0 ;;
	esac
	return 1
}

# When pid $1 started (/proc stat field 22), or '': a pid seen again
# is the same process only if this is the same.
started() {
	sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f20
}

# TERM, a bounded wait ($2 tenths of a second), then KILL, then reap.
kill_bounded() {
	[ -n "$1" ] || return 0
	kill "$1" 2>/dev/null || true
	_i=0
	while [ "$_i" -lt "$2" ]; do
		exited "$1" && break
		sleep 0.1
		_i=$((_i + 1))
	done
	kill -9 "$1" 2>/dev/null || true
	wait "$1" 2>/dev/null || true
}

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
SCROTWMD="${2:-$ROOT/build/bin/scrotwmd/scrotwmd}"
case "$SCROTWMD" in /*) ;; *) SCROTWMD="$PWD/$SCROTWMD" ;; esac
SLEEP=alertsleep
SLEEP_UID=500103
SEGV=alertsegv
SEGV_UID=500104
ERR=alerterr
ERR_UID=500101
KILL=alertkill
KILL_UID=500102

. "$ROOT/regress/tally.sh"
PLAN=12

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$SCROTWMD" ] || skip "no scrotwmd at $SCROTWMD"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
cgroup_guard
command -v unshare > /dev/null 2>&1 || skip "no unshare (util-linux)"

# Not under /tmp: a container's /tmp is its own.  World-readable, since
# the sessions run as their own uids and must reach their daemons.
WORK=$(mktemp -d /var/tmp/swmalert.XXXXXX) || exit 1
chmod 755 "$WORK"
CONF="$WORK/swm.conf"
LOG="$WORK/wm.log"
WM_PID=""

cleanup() {
	trap : INT TERM HUP
	# The root swm-wl is sudo's child, or its grandchild under sudo's
	# pty monitor: KILL on sudo would orphan it.  Found by the PID we
	# started, never by name, and killed only while it is still the
	# process found: its start time the same.
	_wm=""
	for _c in $(pgrep -P "$WM_PID" 2>/dev/null); do
		for _g in $_c $(pgrep -P "$_c" 2>/dev/null); do
			_wm="$_wm $_g:$(started "$_g")"
		done
	done
	kill_bounded "$WM_PID" 120
	for _p in $_wm; do
		_c=${_p%%:*}
		[ -n "${_p#*:}" ] && [ "$(started "$_c")" = "${_p#*:}" ] &&
		    sudo -n kill -9 "$_c" 2>/dev/null || true
	done
	# KEEP_LOG=path keeps the compositor's log past the run.
	[ -n "${KEEP_LOG:-}" ] && cp "$LOG" "$KEEP_LOG" 2>/dev/null
	for _c in "$SLEEP" "$SEGV" "$ERR" "$KILL"; do
		sudo -n rmdir "/sys/fs/cgroup/scrotwm/$_c" 2>/dev/null || true
	done
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$WORK/bin"
cp "$SCROTWMD" "$WORK/bin/scrotwmd"
printf '#!/bin/sh\nexit 2\n' > "$WORK/bin/exit2"
# The bus is fd 3: closed, the handshake fails at once, the daemon lives.
printf '#!/bin/sh\nexec 3>&-\nexec sleep 1000\n' > "$WORK/bin/sleeper"
printf '#!/bin/sh\nkill -SEGV $$\n' > "$WORK/bin/segv"
chmod 755 "$WORK/bin" "$WORK/bin/scrotwmd" "$WORK/bin/exit2" \
    "$WORK/bin/sleeper" "$WORK/bin/segv"

{
	printf 'bar_enabled\t\t= 0\n'
	printf 'wayland_output_width\t= 1024\n'
	printf 'wayland_output_height\t= 768\n'
	for _v in "$SLEEP:$SLEEP_UID:sleeper" "$SEGV:$SEGV_UID:segv" \
	    "$ERR:$ERR_UID:exit2" "$KILL:$KILL_UID:scrotwmd"; do
		_n=${_v%%:*}
		_r=${_v#*:}
		printf 'session_isolation[%s]\t= container\n' "$_n"
		printf 'session_rootfs[%s]\t= /\n' "$_n"
		printf 'session_uid[%s]\t= %s\n' "$_n" "${_r%%:*}"
		printf 'session_daemon[%s]\t= %s/bin/%s\n' "$_n" "$WORK" \
		    "${_r#*:}"
		printf 'session_net[%s]\t= guest\n' "$_n"
		printf 'session_env[%s]\t= HOME=/\n' "$_n"
	done
	printf 'workspace_session[1]\t= %s\n' "$KILL"
	printf 'workspace_session[2]\t= %s\n' "$ERR"
	printf 'workspace_session[3]\t= %s\n' "$SLEEP"
	printf 'workspace_session[4]\t= %s\n' "$SEGV"
	printf 'session_default\t\t= %s\n' "$KILL"
} > "$CONF"

sudo -n unshare -m sh -c 'mount --make-rprivate / &&
    mount -t tmpfs tmpfs /run &&
    exec env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$1" "$2" -f "$3" --rootfsislash-is-ok-with-me' \
    sh "$WORK" "$SWM_WL" "$CONF" > "$LOG" 2>&1 &
WM_PID=$!

# The pid a session launched as, from the compositor's log; '' if none.
launched() {
	sed -n "s/^.*session $1: launched (pid \([0-9]*\), bus fd.*$/\1/p" \
	    "$LOG" | head -1
}
# A failure shows the log's tail.
fail() {
	tally_fail "$@"
	tail -8 "$LOG" | sed 's/^/    /'
}
# Up to a minute for the first line matching $1 in the log.
seen() {
	# The compositor gone, the log is all there will be.
	if exited "$WM_PID"; then
		grep -Eq "$1" "$LOG"
		return
	fi
	wait_lines_above "$LOG" "$1" 0 600
}

seen 'Running on Wayland display' &&
    pass "the compositor starts, as root, in its own /run" ||
    fail "the compositor starts, as root, in its own /run"

# The destroy: a daemon alive when the monitor kills it.  Its failed
# launch raises the start alert (#02030001); whether the destroy raised
# an end is read at the end, after the last alert: the channel is in
# order, and this one was destroyed first.
seen "session $SLEEP: launch failed" &&
    seen "alert #02030001\.FFFFFFFF $SLEEP: A session did not start" &&
    pass "the sleeping daemon's launch fails, and the monitor destroys it" ||
    fail "the sleeping daemon's launch fails, and the monitor destroys it"

# The crash: the reaper passes SIGSEGV on as exit 139, the relay as
# signal 11.
seen "session $SEGV: killed by signal 11" &&
    pass "the monitor says the crash: signal 11, not exit 139" ||
    fail "the monitor says the crash: signal 11, not exit 139"
seen "alert #02020002\.[0-9A-F]{8} $SEGV: A session was killed by a" &&
    pass "the compositor says its alert: #02020002, killed, by name" ||
    fail "the compositor says its alert: #02020002, killed, by name"

# The error: a container's daemon exits 2.
seen "session $ERR: exited 2" &&
    pass "the monitor says the error's end: exited 2" ||
    fail "the monitor says the error's end: exited 2"
seen "alert #02020001\.[0-9A-F]{8} $ERR: A session ended with an error" &&
    pass "the compositor says its alert: #02020001, the error, by name" ||
    fail "the compositor says its alert: #02020001, the error, by name"
grep -q "alert #02020001\.[0-9A-F]* $ERR:" "$LOG" &&
    ! grep -q "alert #02010002\.[0-9A-F]* $ERR:" "$LOG" &&
    pass "a container's exit 2 is an error, never a hostile alert" ||
    fail "a container's exit 2 is an error, never a hostile alert"

# The kill: scrotwmd up, then signal 9 to the session's host pid, the
# relay.
seen "session $KILL: launched \(pid [0-9]+" &&
    pass "the session to kill launched" ||
    fail "the session to kill launched"
_pid=$(launched "$KILL")
# Only the session's own pid: its uid, not a pid another line wrote.
[ -n "$_pid" ] &&
    [ "$(awk '/^Uid:/ { print $2 }' "/proc/$_pid/status" 2>/dev/null)" = \
    "$KILL_UID" ] && sudo -n kill -9 "$_pid"
seen "session $KILL: killed by signal 9" &&
    pass "the monitor says the kill: signal 9" ||
    fail "the monitor says the kill: signal 9"
seen "alert #02020002\.[0-9A-F]{8} $KILL: A session was killed by a" &&
    pass "the compositor says its alert: #02020002, killed, by name" ||
    fail "the compositor says its alert: #02020002, killed, by name"
grep -q "alert #02020002\.[0-9A-F]* $KILL:" "$LOG" &&
    ! grep -q "alerts: .*refused" "$LOG" &&
    pass "the alerts came, and no record was refused on the way" ||
    fail "the alerts came, and no record was refused on the way"
# The monitor takes each end by statusp and names it: no pid line, and
# no end alert (#0201, #0202) for the destroyed daemon.
grep -q "alert #02020002\.[0-9A-F]* $KILL:" "$LOG" &&
    ! grep -Eq \
    "session $SLEEP: (exited|killed)|alert #020[12][0-9A-F.]* $SLEEP:" \
    "$LOG" &&
    ! grep -Eq "session child [0-9]+ (exited|killed)" "$LOG" &&
    pass "the destroy's own SIGTERM: nothing said, nothing raised" ||
    fail "the destroy's own SIGTERM: nothing said, nothing raised"

tally_done
