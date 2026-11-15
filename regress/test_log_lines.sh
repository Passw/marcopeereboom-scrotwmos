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
# Up under trace, two log files found, two asserts per process.
PLAN=7
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

W=$(mktemp -d /tmp/swmll.XXXXXX)
SP=""
CPID=""
SUBTREE=""

# Every pid under $1 (inclusive), leaf-first.  The compositor's privsep
# monitor launches the session daemon (scrotwmd) in its own session, so
# it is not strace's child and not in strace's process group -- neither a
# single-pid kill of the compositor nor a group kill reaps it.  Captured
# by pid while the tree is intact, then reaped in cleanup.
descendants() {
	_p="$1"
	for _c in $(ps -o pid= --ppid "$_p" 2>/dev/null); do
		descendants "$_c"
	done
	printf '%s ' "$_p"
}

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# strace still up (skip/early path): stop it, which flushes.
	if [ -n "$SP" ]; then
		kill "$SP" 2>/dev/null
		wait "$SP" 2>/dev/null
	fi
	# Reap the compositor's session subtree (scrotwmd et al.), captured
	# by pid below.  SIGKILL: it re-parents to init on the compositor's
	# exit, so there is nothing orderly left to ask.
	[ -n "$SUBTREE" ] && kill -KILL $SUBTREE 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

echo "=== log line atomicity ==="

STRACE=$(command -v strace 2>/dev/null || true)
if [ -z "$STRACE" ]; then
	skip_note "strace not installed; atomicity not traced" 7
else
	cat > "$W/swm.conf" <<EOF
bar_enabled		= 0
session_isolation[t]	= none
session_daemon[t]	= $SCROTWMD
workspace_session[1]	= t
session_default		= host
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
		pass "compositor came up under strace"
		# Capture the session subtree while it is intact, then SIGTERM
		# only the compositor: it exits, strace flushes its per-process
		# trace files and exits.  cleanup reaps the captured subtree.
		SUBTREE=$(descendants "$CPID")
		kill "$CPID" 2>/dev/null
		wait "$SP" 2>/dev/null
		SP=""
		CPID=""
	fi

	# Each process has its own file; find ours by what they log.
	# XWayland and xkbcomp get files too and are not ours to fix.
	MAIN=$(grep -l 'Running on Wayland' "$W"/st.* 2>/dev/null | head -1)
	DAEMON=$(grep -l 'entering event loop' "$W"/st.* 2>/dev/null | head -1)
	if [ -n "$MAIN" ]; then
		pass "compositor logged under trace"
	else
		fail "compositor never logged under trace"
	fi
	if [ -n "$DAEMON" ]; then
		pass "scrotwmd logged under trace"
	else
		fail "scrotwmd never logged under trace"
	fi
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

tally_done
