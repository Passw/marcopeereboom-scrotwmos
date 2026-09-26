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
# test_swm_ntp_live -- swm-ntp run for real, no VM: started as the
# net VM's PID 1 starts it (ntp_launch), against ntp_serve 181 s ahead
# on lo, in a user, net, mount and pid namespace of its own -- whose
# CAP_SYS_TIME moves no clock of this host's, so the step it asks for is
# EPERM -- and its sandbox read from /proc while it runs: the parent
# with CAP_SYS_TIME alone and its filter, the engine and the dns child
# as _ntp with no capability and theirs, neither holding the time
# socket; and no filter kills any of them for what upstream's code does.
#
# usage: sh test_swm_ntp_live.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
NTP="$B/../bin/swm-ntp/swm-ntp"

# In the namespaces: their own /proc, lo up, the server, swm-ntp for 40
# s -- four answers make the peer valid, and ntpd asks every 5 to 9 s
# (INTERVAL_QUERY_AGGRESSIVE, scaled; no constraint or trusted peer, so
# never its automatic 1 s), so the fourth comes up to 27 s after the
# first -- /proc read at 8 s.  Every file goes in $W.
if [ "${2:-}" = inner ]; then
	W=$3
	mount -t proc proc /proc	# this pid namespace's pids
	ip link set lo up
	"$B/ntp_serve" 127.0.0.1 181 60 > "$W/serve.log" 2>&1 &
	sleep 0.5
	"$B/ntp_launch" 40 "$W/swm-ntp" -d -f 127.0.0.1 > "$W/launch.log" 2>&1 &
	L=$!
	sleep 8
	P=$(sed -n 's/^PID //p' "$W/launch.log")
	E=$(pgrep -P "$P" | head -1)
	D=$(pgrep -P "$E" | head -1)
	for _r in parent:$P engine:$E dns:$D; do
		_p=${_r#*:}
		[ -n "$_p" ] || continue
		cat "/proc/$_p/status" > "$W/${_r%%:*}.status" 2>/dev/null
		ls -l "/proc/$_p/fd" > "$W/${_r%%:*}.fd" 2>/dev/null
	done
	wait "$L"
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=6

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
command -v unshare > /dev/null 2>&1 && command -v pgrep > /dev/null 2>&1 &&
    command -v ip > /dev/null 2>&1 || skip "no unshare, pgrep or ip"
[ -x "$NTP" ] || skip "no swm-ntp (make swm-ntp)"
[ -x "$B/ntp_launch" ] && [ -x "$B/ntp_serve" ] ||
    skip "ntp_launch or ntp_serve not built"
[ -d /var/empty ] || skip "no /var/empty for the engine's chroot"

W=$(mktemp -d "${TMPDIR:-/tmp}/ntplive.XXXXXX")
chmod 755 "$W"
# swm-ntp is exec'd holding CAP_SYS_TIME alone, as the net VM's PID 1
# starts it from a path any process reaches: from here, not the build
# tree, which may sit under a home no one but its owner can traverse.
cp "$NTP" "$W/swm-ntp" && chmod 755 "$W/swm-ntp" ||
    { echo "cannot stage swm-ntp in $W" >&2; rm -rf "$W"; exit 1; }
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

timeout 90 unshare --user --map-users=0:0:65536 --map-groups=0:0:65536 \
    --net --mount --pid --fork sh "$0" "$B" inner "$W"

# The field of a status file: its value.
field() {
	sed -n "s/^$2:[[:space:]]*//p" "$W/$1.status" | head -1
}
# The time socket's inode, the parent's fd 4.
T=$(sed -n 's/.* 4 -> socket:\[\([0-9]*\)\]$/\1/p' "$W/parent.fd")

if [ "$(field parent CapEff)" = 0000000002000000 ] &&
    [ "$(field parent CapPrm)" = 0000000002000000 ] &&
    [ "$(field parent Seccomp)" = 2 ] && [ -n "$T" ]; then
	pass "the parent: CAP_SYS_TIME alone, its filter, the time socket"
else
	cat "$W/parent.status" "$W/parent.fd" 2>/dev/null |
	    grep "Cap\|Seccomp\| 4 ->" | sed 's/^/    /'
	fail "the parent holds more than CAP_SYS_TIME, or no filter or socket"
fi
for _c in engine dns; do
	if [ "$(field $_c Uid)" = "123	123	123	123" ] &&
	    [ "$(field $_c CapPrm)" = 0000000000000000 ] &&
	    [ "$(field $_c CapEff)" = 0000000000000000 ] &&
	    [ "$(field $_c Seccomp)" = 2 ] &&
	    ! grep -q "socket:\[$T\]" "$W/$_c.fd"; then
		pass "the $_c: _ntp, no capability, its filter, no time socket"
	else
		grep "Uid\|Cap\|Seccomp" "$W/$_c.status" 2>/dev/null |
		    sed 's/^/    /'
		fail "the $_c: not _ntp, a capability, no filter, or the socket"
	fi
done
if grep -q "^TIMEOUT$" "$W/launch.log" &&
    ! grep -q "^ENDED" "$W/launch.log"; then
	pass "40 s under its filters, no process of it killed"
else
	tail -5 "$W/launch.log" | sed 's/^/    /'
	fail "swm-ntp ended before 40 s"
fi
if grep -q "peer 127.0.0.1 now valid" "$W/launch.log" &&
    [ "$(grep -c answered "$W/serve.log")" -ge 4 ]; then
	pass "the engine asks ntp_serve and trusts it after four answers"
else
	tail -5 "$W/serve.log" | sed 's/^/    /'
	fail "the engine did not ask ntp_serve, or did not come to trust it"
fi
if grep -q "settimeofday: Operation not permitted" "$W/launch.log" &&
    ! grep -q "^RECORD" "$W/launch.log"; then
	pass "181 s off: the step asked, refused by this host (EPERM), no record"
else
	grep "settime\|RECORD\|slewed" "$W/launch.log" | sed 's/^/    /'
	fail "no step asked at 181 s, or a record with no ptp to read"
fi
tally_done
