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
# COMPLETED JOIN_MS after select_network ("never": not at all), and only
# for the passphrase GOOD when one is given.  The functions are taken
# from the script itself, not copied; /run/ is the test's, the tty a
# file of answers read in order.  No root, no radio.
#
#   fast       results and the join at 300 ms: joined in under 2 s
#	       (a fixed 5 s scan sleep and 2 s polls take 7 s).
#   no join    a wrong passphrase, never COMPLETED: not joined after the
#	       join's bound, 20 s, said; the passphrase alone asked again,
#	       for the same network, and the right one joins: 19 to 24 s.
#   no scan    no results: "No Wi-Fi network found.", after 4.5 to 7 s --
#	       the scan's bound, 5 s, as before.
#   number     a wrong number said, with the answers, and the number
#	       alone asked again; '?' scans again; Enter goes back, or,
#	       with no network question to go back to, is said.
#   back       Enter at the passphrase: the list again, no new scan.
#   secret     the passphrase never on the screen or in the log; the
#	       end of input at it stops the wizard.
#
# usage: sh test_media_wifi.sh

set -u

MEDIA_INIT="$(cd "$(dirname "$0")" && pwd)/../scripts/appliance/media-init"

. "$(dirname "$0")/tally.sh"
PLAN=10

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
cat > "$W/bin/wpa_cli" <<'EOS'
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
'')	_k=
	while read -r _l; do
		case $_l in
		*' psk "'*) _k=${_l#*psk \"}; _k=${_k%\"} ;;
		select_network*)
			{ [ -z "$GOOD" ] || [ "$_k" = "$GOOD" ]; } &&
			    ms > "$ST/sel" ;;
		esac
	done ;;
bss_flush) rm -f "$ST/scan" ;;
scan)	ms > "$ST/scan"; echo OK ;;
scan_results)
	echo "bssid / frequency / signal level / flags / ssid"
	after "$ST/scan" "$SCAN_MS" &&
	    printf '02:00:00:00:00:01\t2412\t-40\t[WPA2-PSK-CCMP][ESS]\tnet1\n'
	;;
add_network) echo 0 ;;
remove_network) rm -f "$ST/sel"; echo OK ;;
status)	if after "$ST/sel" "$JOIN_MS"; then
		echo wpa_state=COMPLETED
	else
		echo wpa_state=ASSOCIATING
	fi ;;
*)	echo OK ;;
esac
exit 0
EOS
for _s in wpa_supplicant ip stty; do
	printf '#!/bin/sh\nexit 0\n' > "$W/bin/$_s"
done
printf '#!/bin/sh\nexit 1\n' > "$W/bin/pgrep"
chmod 755 "$W/bin/"*

# leg <answers> <scan ms> <join ms> [good passphrase]: wifi_join's exit
# and ms in $RC and $MS, its screen and serial lines in $W/out; with
# back (a network question before it) unless BACK is set empty.
leg() {
	printf '%b' "$1" > "$W/in"
	rm -f "$W/st/"* "$W/out" "$W/run/log"
	_s=$(date +%s%N)
	PATH="$W/bin:$PATH" ST=$W/st SCAN_MS=$2 JOIN_MS=$3 GOOD=${4:-} \
	    BACK=${BACK-back} RUN=$W/run IN=$W/in OUT=$W/out sh -c '
	eval "$(sed -n "/^show() {/,/^}/p; /^no_answer() {/,/^}/p;
	    /^wait_until() {/,/^}/p; /^wifi_scanned() {/,/^}/p;
	    /^wifi_joined() {/,/^}/p; /^wifi_join() {/,/^}/p" "$1" |
	    sed "s|/run/|$RUN/|g; s|< \"\$TTY\"|<\&5|g;
	    s|> \"\$TTY\"|>> \"\$OUT\"|g")"
	LOG=$RUN/log WIZARD=11
	tell() { echo "$*" >> "$OUT"; }
	say() { echo "${2-$1}" >> "$OUT"; }
	wifi_if() { echo wlan0; }
	exec 5< "$IN"
	wifi_join $BACK' sh "$MEDIA_INIT" > /dev/null 2>&1
	RC=$?
	MS=$(( ($(date +%s%N) - _s) / 1000000 ))
}

# <pattern>: how many lines of $W/out hold it.
count() {
	grep -c -- "$1" "$W/out"
}

# <what>: the leg's screen, and the failure.
failed() {
	sed 's/^/    /' "$W/out" 2>/dev/null
	fail "$1 (exit $RC in $MS ms)"
}

leg '1\nsecret12\n' 300 300
[ "$RC" = 0 ] && [ "$MS" -lt 2000 ] && grep -q 'Wi-Fi: joined' "$W/out" &&
    pass "fast: joined in $MS ms, under 2 s" || failed "fast"
leg '1\nwrong123\nsecret12\n' 300 300 secret12
[ "$RC" = 0 ] && [ "$MS" -ge 19000 ] && [ "$MS" -le 24000 ] &&
    grep -q 'Not joined: a wrong passphrase' "$W/out" &&
    [ "$(count 'Passphrase? ')" = 2 ] &&
    [ "$(count 'Wi-Fi network? ')" = 1 ] &&
    [ "$(count 'Wi-Fi: scanning')" = 1 ] && grep -q 'Wi-Fi: joined' "$W/out" &&
    pass "no join: said after $MS ms; the passphrase alone asked again" ||
    failed "no join"
! grep -q 'secret12\|wrong123' "$W/out" "$W/run/log" 2>/dev/null &&
    ! grep -rq 'secret12\|wrong123' "$W/run" &&
    pass "secret: no passphrase on the screen, in the log or in /run" ||
    failed "secret: a passphrase written"
leg '' never 300
[ "$RC" = 1 ] && [ "$MS" -ge 4500 ] && [ "$MS" -le 7000 ] &&
    grep -q 'No Wi-Fi network found' "$W/out" &&
    pass "no scan: no networks after $MS ms, 4.5 to 7 s" || failed "no scan"
leg '9\nx\n1\nsecret12\n' 300 300
[ "$RC" = 0 ] && grep -q "'9' is not an answer. Type 1, '?' or Enter." \
    "$W/out" && grep -q "'x' is not an answer. Type 1, '?' or Enter." \
    "$W/out" && [ "$(count 'Wi-Fi network? (1, ')" = 3 ] &&
    [ "$(count 'Wi-Fi: scanning')" = 1 ] &&
    pass "number: a wrong one said, the number alone asked again" ||
    failed "number: a wrong one"
leg '?\n1\nsecret12\n' 300 300
[ "$RC" = 0 ] && [ "$(count 'Wi-Fi: scanning')" = 2 ] &&
    [ "$(count 'Wi-Fi networks:')" = 2 ] &&
    pass "number: '?' scans again, the list again" || failed "number: '?'"
leg '\n' 300 300
[ "$RC" = 1 ] && [ "$(count 'Passphrase? ')" = 0 ] &&
    [ ! -e "$W/run/wpa/seen" ] &&
    pass "number: Enter goes back to the network question" ||
    failed "number: Enter"
BACK=
leg '\n1\nsecret12\n' 300 300
unset BACK
[ "$RC" = 0 ] && grep -q "Type 1 or '?'\.$" "$W/out" &&
    grep -q "Wi-Fi network? (1, '?' to scan again) " "$W/out" &&
    pass "number: no way back with no network question: Enter said" ||
    failed "number: no way back"
leg '1\n\n1\nsecret12\n' 300 300
[ "$RC" = 0 ] && [ "$(count 'Wi-Fi networks:')" = 2 ] &&
    [ "$(count 'Wi-Fi: scanning')" = 1 ] &&
    [ "$(count 'Wi-Fi network? ')" = 2 ] &&
    pass "back: Enter at the passphrase, the list again, no new scan" ||
    failed "back: Enter at the passphrase"
leg '1\n' 300 300
[ "$RC" = 11 ] && [ "$(count 'Passphrase? ')" = 1 ] &&
    pass "secret: the end of input at it stops the wizard" ||
    failed "secret: the end of input"
tally_done
