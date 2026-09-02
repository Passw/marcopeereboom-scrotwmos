#!/bin/sh
#
# Every log line must leave the process as one write(2).
#
# The e2e harnesses grep markers out of a log that several processes
# write at once: the compositor, its session daemons, XWayland and
# its xkbcomp.  wlr_log and warnx both emit a line as several
# fprintfs on unbuffered stderr, so a foreign write can land between
# a marker and its newline — "NETPROBE hosttcp TCP-OKWarning:" —
# and a $-anchored grep misses a probe that passed.  Line-buffered
# stderr turns each line into a single write, and a write is atomic
# against other writers on the same description.
#
# Proven by tracing: run the compositor headless under strace with one
# session daemon, follow the fork, and require that no write to fd 2
# from either process ends without a newline.  The daemon is traced
# through the compositor because standalone it blocks in accept and
# the handshake before it logs a line.
#
# Usage: sh test_log_lines.sh <swm-wl> <scrotwmd>

set -u

SWM_WL="${1:?usage: $0 <swm-wl> <scrotwmd>}"
SCROTWMD="${2:?usage: $0 <swm-wl> <scrotwmd>}"
# The daemon path is exec'd by the launcher, not by this shell, so
# it has to be absolute.
SWM_WL="$(cd "$(dirname "$SWM_WL")" && pwd)/$(basename "$SWM_WL")"
SCROTWMD="$(cd "$(dirname "$SCROTWMD")" && pwd)/$(basename "$SCROTWMD")"
PASS=0; FAIL=0; TOTAL=0; SKIPPED=0
pass() { PASS=$((PASS+1)); TOTAL=$((TOTAL+1)); printf "  PASS: %s\n" "$1"; }
fail() { FAIL=$((FAIL+1)); TOTAL=$((TOTAL+1)); printf "  FAIL: %s\n" "$1"; }
skip_note() { SKIPPED=$((SKIPPED+1)); printf "  SKIP: %s\n" "$1"; }

W=$(mktemp -d /tmp/swmll.XXXXXX)
SP=""
CPID=""
cleanup() {
	# Killing strace detaches it and leaves the compositor running.
	# Its children are recorded pids, not names: take them first.
	if [ -n "$SP" ]; then
		for _c in $(ps -o pid= --ppid "$SP" 2>/dev/null); do
			kill "$_c" 2>/dev/null
		done
		kill "$SP" 2>/dev/null
		wait "$SP" 2>/dev/null
	fi
	rm -rf "$W"
}
trap cleanup EXIT INT TERM HUP

echo "=== log line atomicity ==="

STRACE=$(command -v strace 2>/dev/null || true)
if [ -z "$STRACE" ]; then
	skip_note "strace not installed; atomicity not traced"
else
	cat > "$W/swm.conf" <<EOF
bar_enabled		= 0
session_isolation[t]	= none
session_daemon[t]	= $SCROTWMD
EOF
	WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$W" \
	    "$STRACE" -ff -s 65536 -e trace=write -o "$W/st" \
	    "$SWM_WL" -f "$W/swm.conf" > "$W/out" 2> "$W/err" &
	SP=$!
	# Under driver none the daemon inherits stderr, so its own line
	# is the sync point: no sleep guessing at how long it takes to
	# reach its event loop on a loaded box.
	_i=0
	while [ $_i -lt 300 ]; do
		grep -q 'entering event loop' "$W/err" 2>/dev/null && break
		sleep 0.1
		_i=$((_i + 1))
	done

	# The compositor is strace's child.  Stop it by pid, then wait
	# for strace itself: its per-process files are stdio-buffered and
	# only complete once it exits, so nothing is read before that.
	CPID=$(ps -o pid= --ppid "$SP" 2>/dev/null | head -1 | tr -d ' ')
	if [ -z "$CPID" ]; then
		fail "compositor never came up under strace"
	else
		kill "$CPID" 2>/dev/null
		wait "$SP" 2>/dev/null
		SP=""
		CPID=""
	fi

	# Each process has its own file; find ours by what they log.
	# XWayland and xkbcomp get files too and are not ours to fix.
	MAIN=$(grep -l 'Running on Wayland' "$W"/st.* 2>/dev/null | head -1)
	DAEMON=$(grep -l 'entering event loop' "$W"/st.* 2>/dev/null | head -1)
	[ -n "$MAIN" ] || fail "compositor never logged under trace"
	[ -n "$DAEMON" ] || fail "scrotwmd never logged under trace"
	for f in "$MAIN" "$DAEMON"; do
		[ -n "$f" ] || continue
		case "$f" in "$MAIN") who=compositor ;; *) who=scrotwmd ;; esac
		total=$(grep -c '^write(2, ' "$f")
		torn=$(grep '^write(2, ' "$f" | grep -vcE '\\n"(\.\.\.)?, [0-9]+\) += ')
		if [ "$total" -gt 0 ]; then
			pass "$who wrote $total lines to stderr under trace"
		else
			fail "$who: no stderr writes traced"
		fi
		if [ "$torn" -eq 0 ]; then
			pass "$who: every stderr write ends with a newline"
		else
			grep '^write(2, ' "$f" | grep -vE '\\n"(\.\.\.)?, [0-9]+\) += ' | head -3 | cut -c1-100 | sed 's/^/    /'
			fail "$who: $torn stderr writes stop short of a newline"
		fi
	done
fi

echo "--- $PASS/$TOTAL passed, $SKIPPED skipped ---"
[ "$FAIL" -gt 0 ] && exit 1
if [ "${FAIL_ON_SKIP:-0}" = 1 ] && [ "$SKIPPED" -gt 0 ]; then
	echo "FAIL_ON_SKIP: $SKIPPED case(s) did not run; that is the failure"
	exit 1
fi
exit 0
