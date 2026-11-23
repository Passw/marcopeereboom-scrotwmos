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

#
# test_media_wifi -- media-init's wifi_join, timed, against a stand-in
# wpa_cli: its scan's results come SCAN_MS after the scan, its join
# COMPLETED JOIN_MS after select_network ("never": not at all).  The
# functions are taken from the script itself, not copied; /run/ is the
# test's, the tty a file of answers (network 1, a passphrase).  No root,
# no radio.
#
#   fast       results and the join at 300 ms: joined in under 2 s
#	       (a fixed 5 s scan sleep and 2 s polls take 7 s).
#   no join    never COMPLETED: not joined, after 19 to 24 s -- the
#	       join's bound, 20 s, as before.
#   no scan    no results: "No Wi-Fi network found.", after 4.5 to 7 s -- the
#	       scan's bound, 5 s, as before.
#
# usage: sh test_media_wifi.sh

set -u

MEDIA_INIT="$(cd "$(dirname "$0")" && pwd)/../scripts/appliance/media-init"

. "$(dirname "$0")/tally.sh"
PLAN=3

[ -r "$MEDIA_INIT" ] || skip "no media-init"
date +%s%N | grep -q '^[0-9]*$' || skip "no date +%N"

W=$(mktemp -d "${TMPDIR:-/tmp}/mediawifi.XXXXXX")
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$W/bin" "$W/run" "$W/st"
# The stand-in wpa_cli; its state in $ST.
cat > "$W/bin/wpa_cli" <<'EOF'
#!/bin/sh
ms() { echo $(( $(date +%s%N) / 1000000 )); }
after() {	# after <file> <ms>: <ms> gone since the time in <file>
	[ "$2" != never ] && [ -r "$1" ] &&
	    [ $(( $(ms) - $(cat "$1") )) -ge "$2" ]
}
while [ $# -gt 0 ]; do
	case $1 in
	-p | -i) shift 2 ;;
	*) break ;;
	esac
done
case ${1:-} in
'')	while read -r _l; do
		case $_l in select_network*) ms > "$ST/sel" ;; esac
	done ;;
bss_flush) rm -f "$ST/scan" ;;
scan)	ms > "$ST/scan"; echo OK ;;
scan_results)
	echo "bssid / frequency / signal level / flags / ssid"
	after "$ST/scan" "$SCAN_MS" &&
	    printf '02:00:00:00:00:01\t2412\t-40\t[WPA2-PSK-CCMP][ESS]\tnet1\n'
	;;
add_network) echo 0 ;;
status)	if after "$ST/sel" "$JOIN_MS"; then
		echo wpa_state=COMPLETED
	else
		echo wpa_state=ASSOCIATING
	fi ;;
*)	echo OK ;;
esac
exit 0
EOF
for _s in wpa_supplicant ip stty; do
	printf '#!/bin/sh\nexit 0\n' > "$W/bin/$_s"
done
printf '#!/bin/sh\nexit 1\n' > "$W/bin/pgrep"
chmod 755 "$W/bin/"*
printf '1\nsecret12\n' > "$W/in"

# leg <scan ms> <join ms>: wifi_join's exit and ms in $RC and $MS.
leg() {
	rm -f "$W/st/"* "$W/out"
	_s=$(date +%s%N)
	PATH="$W/bin:$PATH" ST=$W/st SCAN_MS=$1 JOIN_MS=$2 RUN=$W/run \
	    IN=$W/in OUT=$W/out sh -c '
	eval "$(sed -n "/^wait_until() {/,/^}/p; /^wifi_scanned() {/,/^}/p;
	    /^wifi_joined() {/,/^}/p; /^wifi_join() {/,/^}/p" "$1" |
	    sed "s|/run/|$RUN/|g; s|< \"\$TTY\"|< \"\$IN\"|g;
	    s|> \"\$TTY\"|>> \"\$OUT\"|g")"
	LOG=$RUN/log
	tell() { echo "$*" >> "$OUT"; }
	say() { echo "${2-$1}" >> "$OUT"; }
	show() { echo "$*" >> "$OUT"; }
	wifi_if() { echo wlan0; }
	wifi_join' sh "$MEDIA_INIT" > /dev/null 2>&1
	RC=$?
	MS=$(( ($(date +%s%N) - _s) / 1000000 ))
}

leg 300 300
if [ "$RC" = 0 ] && [ "$MS" -lt 2000 ] && grep -q 'Wi-Fi: joined' "$W/out"
then
	pass "fast: joined in $MS ms, under 2 s"
else
	sed 's/^/    /' "$W/out" 2>/dev/null
	fail "fast: exit $RC in $MS ms"
fi
leg 300 never
if [ "$RC" = 1 ] && [ "$MS" -ge 19000 ] && [ "$MS" -le 24000 ] &&
    grep -q 'Not joined: a wrong passphrase' "$W/out"; then
	pass "no join: not joined after $MS ms, 19 to 24 s"
else
	sed 's/^/    /' "$W/out" 2>/dev/null
	fail "no join: exit $RC in $MS ms"
fi
leg never 300
if [ "$RC" = 1 ] && [ "$MS" -ge 4500 ] && [ "$MS" -le 7000 ] &&
    grep -q 'No Wi-Fi network found' "$W/out"; then
	pass "no scan: no networks after $MS ms, 4.5 to 7 s"
else
	sed 's/^/    /' "$W/out" 2>/dev/null
	fail "no scan: exit $RC in $MS ms"
fi
tally_done
