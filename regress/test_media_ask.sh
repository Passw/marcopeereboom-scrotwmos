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
# test_media_ask -- media-init's questions, answered: the functions taken
# from the script itself, not copied, the tty a file of answers read in
# order, the screen a file, the rest stand-ins.  No root.
#
#   task      u, d, b and s, and the words, each its task or the shell;
#             another answer said, with the letters, and asked again;
#             Enter update.
#   network   w, i and n, and the words: wired's address, Wi-Fi joined
#             first, none (an update's alone); i with no radio said and
#             asked again; one choice alone not asked; no card, a wait.
#   address   a typed address: a wrong route or name server said and
#             asked again alone; no /n, the address asked again.
#   erase     the disk erased only by its name (sda, /dev/sda); Enter, n
#             and no in any case are no; y, yes and another name said
#             and asked again; the end of input stops.
#   keyboard  the layouts said once; a wrong one said, '?' the list again.
#   shell     the shell asked for says no "Stopped"; a stop does.
#   console   the serial lines (tell) to /dev/console only when the kernel
#             brought up a serial console: on a box with none it is the
#             screen, which has its own words.
#   failure   a failed install or update: the log's end (its cause) to the
#             serial console before its failed line.
#
# usage: sh test_media_ask.sh

set -u

MEDIA_INIT="$(cd "$(dirname "$0")" && pwd)/../scripts/appliance/media-init"

. "$(dirname "$0")/tally.sh"
PLAN=56

[ -r "$MEDIA_INIT" ] || skip "no media-init"

W=$(mktemp -d "${TMPDIR:-/tmp}/mediaask.XXXXXX")
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$W/run" "$W/block/sda/device" "$W/keymaps"
echo "QEMU HARDDISK" > "$W/block/sda/device/model"
echo 33554432 > "$W/block/sda/size"	# 16 GiB
for _k in de fr us; do : > "$W/keymaps/$_k.xkb"; done

# The functions, their tty the answers on fd 5 and the screen $OUT.
cat > "$W/h.sh" <<'EOF'
eval "$(sed -n '/^show() {/,/^}/p; /^no_answer() {/,/^}/p;
    /^show_wrapped() {/,/^}/p;
    /^ask_task() {/,/^}/p; /^net_ask() {/,/^}/p; /^erase_ask() {/,/^}/p;
    /^ask_keyboard() {/,/^}/p; /^stopped() {/,/^}/p;
    /^or_last() {/,/^}/p; /^enter() {/,/^}/p;
    /^ipv4() {/,/^}/p; /^ask_ipv4() {/,/^}/p; /^ask_address() {/,/^}/p' \
    "$MEDIA_INIT" |
    sed "s|/run/|$RUN/|g; s|/etc/resolv.conf|$RUN/resolv.conf|g;
    s|/sys/block|$BLOCK|g;
    s|/opt/scrotwmos/release/keymaps|$KEYMAPS|g;
    s|<> \"\$TTY\"|<> \"\$OUT\"|g; s|< \"\$TTY\"|<\&5|g;
    s|> \"\$TTY\"|>> \"\$OUT\"|g")"
NOTCONFIRMED=10 WIZARD=11 NONET=12 TOSHELL=13
tell() { echo "tell: $*" >> "$OUT"; }
say() { echo "${2-$1}" >> "$OUT"; }
stty() { :; }
setsid() { echo "a shell" >> "$OUT"; }
pkill() { :; }
links_up() { :; }
addr_off() { :; }
wifi_dev() { :; }
wired_if() { [ -n "$NOWIRED" ] || echo eth0; }
wifi_if() { [ -z "$RADIO" ] || echo wlan0; }
wifi_join() { echo "joined${1:+, back}" >> "$OUT"; }
[ -n "$ADDR" ] || ask_address() { echo "address on $1" >> "$OUT"; }
ip() { echo "ip $*" >> "$OUT"; }
net_try() { echo "tried" >> "$OUT"; }
console_keyboard() { [ -f "$KEYMAPS/$1.xkb" ]; }
# survey --iommu: an IOMMU on unless NOIOMMU.
SWMTOOL=swmtool
swmtool() { [ "$1 $2" = "survey --iommu" ] && [ -z "$NOIOMMU" ]; }
EOF

# ask <answers> <function> [radio] [address]: the function run, its
# answers typed (address: the real ask_address); its exit in RC, its
# screen in $W/out.  T is the task, NOW set for no wired card.
T= NOW=
ask() {
	printf '%b' "$1" > "$W/in"
	: > "$W/out"
	rm -f "$W/run/"*
	MEDIA_INIT=$MEDIA_INIT RUN=$W/run BLOCK=$W/block KEYMAPS=$W/keymaps \
	    OUT=$W/out RADIO=${3:-} ADDR=${4:-} TASK=$T NOWIRED=$NOW \
	    NOIOMMU=${NOIOMMU:-} \
	    sh -c '. "$1"; exec 5< "$2"; '"$2" sh "$W/h.sh" "$W/in" \
	    > /dev/null 2>&1
	RC=$?
}

# task <answers> <want task> <what>
task() {
	ask "$1" ask_task
	[ "$RC" = 0 ] && [ "$(cat "$W/run/task" 2>/dev/null)" = "$2" ] &&
	    pass "task: $3" || fail "task: $3 (exit $RC)"
}
task 'd\n' dom0 "d is dom0"
task 'D\n' dom0 "D is dom0"
task 'b\n' byol "b is byol"
task 'u\n' update "u is update"
task '\n' update "Enter is update"
task 'dom0\n' dom0 "the word dom0"
task 'byol\n' byol "the word byol"
task 'x\nbzol\nb\n' byol "another answer asked again"
grep -q "'bzol' is not an answer. Type u, d, b or s." "$W/out" &&
    pass "task: another answer said, with the letters" ||
    fail "task: $(cat "$W/out")"
ask 's\n' ask_task
[ "$RC" = 13 ] && [ ! -e "$W/run/task" ] && pass "task: s is the shell" ||
    fail "task: s (exit $RC)"
ask 'shell\n' ask_task
[ "$RC" = 13 ] && pass "task: the word shell" || fail "task: shell (exit $RC)"
grep -q '(U)pdate, (D)om0 install, (B)yol install or (S)hell? \[u\] ' \
    "$W/out" && pass "task: asked as one menu line" ||
    fail "task: $(cat "$W/out")"
# No IOMMU: no dom0 offered, d refused,
# what to turn on said once.
NOIOMMU=1
task 'd\nb\n' byol "no IOMMU: d refused, b taken"
NOIOMMU=
grep -q "This machine has no IOMMU: no dom0 install." "$W/out" &&
    grep -q "Turn on VT-d or AMD-Vi in the firmware setup" "$W/out" &&
    grep -q "'d' is not an answer. Type u, b or s." "$W/out" &&
    grep -q '(U)pdate, (B)yol install or (S)hell? \[u\] ' "$W/out" &&
    ! grep -q '(D)om0' "$W/out" &&
    pass "task: no IOMMU: dom0 not offered, VT-d or AMD-Vi named" ||
    fail "task: no IOMMU: $(cat "$W/out")"

# The network: an update is offered none; an install is not (it needs
# the mirror).
T=update NOW=
ask 'n\n' net_ask
[ "$RC" = 12 ] && pass "network: n is none, for an update" ||
    fail "network: n (exit $RC)"
ask 'none\n' net_ask
[ "$RC" = 12 ] && pass "network: the word none" ||
    fail "network: none (exit $RC)"
ask 'w\n' net_ask
[ "$RC" = 0 ] && grep -q "address on eth0" "$W/out" &&
    pass "network: w is wired" || fail "network: w (exit $RC)"
ask '\n' net_ask
[ "$RC" = 0 ] && grep -q "address on eth0" "$W/out" &&
    pass "network: Enter is wired" || fail "network: Enter (exit $RC)"
ask 'i\n' net_ask radio
[ "$RC" = 0 ] && grep -q "joined, back" "$W/out" &&
    grep -q "address on wlan0" "$W/out" && pass "network: i is Wi-Fi" ||
    fail "network: i (exit $RC)"
ask 'wifi\n' net_ask radio
[ "$RC" = 0 ] && grep -q joined "$W/out" &&
    pass "network: the word wifi" || fail "network: wifi (exit $RC)"
ask 'i\n' net_ask
[ "$RC" = 11 ] && ! grep -q joined "$W/out" &&
    [ "$(grep -c 'tell: network: wired/none' "$W/out")" = 2 ] &&
    pass "network: i with no radio asked again" ||
    fail "network: i, no radio (exit $RC)"
grep -q "'i' is not an answer. Type w or n." "$W/out" &&
    pass "network: i with no radio said, with the letters" ||
    fail "network: $(cat "$W/out")"
ask 'f\n' net_ask radio
grep -q "'f' is not an answer. Type w, i or n." "$W/out" &&
    pass "network: another answer said, with the letters" ||
    fail "network: $(cat "$W/out")"
ask 'n\n' net_ask radio
grep -q '(W)ired, W(i)-Fi or (N)o network? \[w\] ' "$W/out" &&
    pass "network: Wi-Fi in the menu with a radio" ||
    fail "network: $(cat "$W/out")"
NOW=1
ask '' net_ask
[ "$RC" = 12 ] && ! grep -q '? \[' "$W/out" &&
    pass "network: an update with no card: none, not asked" ||
    fail "network: update, no card (exit $RC): $(cat "$W/out")"
T=dom0 NOW=
ask 'n\nw\n' net_ask radio
[ "$RC" = 0 ] && grep -q '(W)ired or W(i)-Fi? \[w\] ' "$W/out" &&
    ! grep -q 'tell: network: .*none' "$W/out" &&
    grep -q "'n' is not an answer. Type w or i." "$W/out" &&
    grep -q "address on eth0" "$W/out" &&
    pass "network: an install is not offered none" ||
    fail "network: install, none (exit $RC): $(cat "$W/out")"
ask '' net_ask
[ "$RC" = 0 ] && ! grep -q '? \[' "$W/out" &&
    grep -q 'tell: network: wired$' "$W/out" &&
    grep -q "address on eth0" "$W/out" &&
    pass "network: an install with a wired card alone: not asked" ||
    fail "network: install, wired alone (exit $RC): $(cat "$W/out")"
NOW=1
ask '' net_ask radio
[ "$RC" = 0 ] && ! grep -q '? \[' "$W/out" &&
    grep -qx "joined" "$W/out" && grep -q "address on wlan0" "$W/out" &&
    pass "network: an install with a radio alone: Wi-Fi, no way back" ||
    fail "network: install, radio alone (exit $RC): $(cat "$W/out")"
ask '' net_ask
[ "$RC" = 11 ] && grep -q "No network card. Plug one in, then press Enter." \
    "$W/out" && pass "network: an install with no card waits for one" ||
    fail "network: install, no card (exit $RC): $(cat "$W/out")"
T= NOW=

# The address typed in: a wrong route or name server said, and that
# question alone asked again; the address kept.
ask '10.0.2.15/24\n10.0.2\n10.0.2.2\nx\n10.0.2.3\n' 'ask_address eth0' '' real
[ "$RC" = 0 ] &&
    [ "$(grep -c 'tell: network: address or dhcp' "$W/out")" = 1 ] &&
    [ "$(grep -c 'tell: network: route' "$W/out")" = 2 ] &&
    [ "$(grep -c 'tell: network: dns' "$W/out")" = 2 ] &&
    grep -q "ip addr add 10.0.2.15/24 dev eth0" "$W/out" &&
    grep -q "ip route replace default via 10.0.2.2 dev eth0" "$W/out" &&
    grep -qx "nameserver 10.0.2.3" "$W/run/resolv.conf" &&
    pass "address: a wrong route, a wrong dns: each alone asked again" ||
    fail "address: $(cat "$W/out")"
grep -q "'10.0.2' is not an address. Type a.b.c.d." "$W/out" &&
    grep -q "'x' is not an address. Type a.b.c.d." "$W/out" &&
    pass "address: a wrong route or dns said" || fail "address: $(cat "$W/out")"
ask '10.0.2.15\n' 'ask_address eth0' '' real
[ "$RC" = 1 ] && grep -q "'10.0.2.15' has no /n. Type a.b.c.d/n, or dhcp." \
    "$W/out" && ! grep -q 'tell: network: route' "$W/out" &&
    pass "address: one with no /n said, the address asked again" ||
    fail "address: $(cat "$W/out")"
ask '10.0.2.15/24\n' 'ask_address eth0' '' real
[ "$RC" = 11 ] && ! grep -q "^ip " "$W/out" &&
    pass "address: the end of input at the route stops the wizard" ||
    fail "address: the end of input (exit $RC)"

# erase <answers> <want exit> <what>
erase() {
	printf '%b' "$1" > "$W/in"
	: > "$W/out"
	MEDIA_INIT=$MEDIA_INIT RUN=$W/run BLOCK=$W/block KEYMAPS=$W/keymaps \
	    OUT=$W/out RADIO= sh -c '. "$1"; exec 5< "$2";
	    erase_ask /dev/sda <&5 >> "$OUT"' sh "$W/h.sh" "$W/in" \
	    > /dev/null 2>&1
	RC=$?
	[ "$RC" = "$2" ] && pass "erase: $3" || fail "erase: $3 (exit $RC)"
}
erase 'sda\n' 0 "its name erases it"
erase '/dev/sda\n' 0 "its path erases it"
erase '\n' 10 "Enter is no"
erase 'no\n' 10 "no is no"
erase 'n\n' 10 "n is no"
erase 'N\n' 10 "N is no"
erase 'No\n' 10 "No is no"
erase 'y\n' 11 "y is no answer: asked again, not no"
erase 'yes\nno\n' 10 "yes asked again, then no"
[ "$(grep -c '^Erase all of sda' "$W/out")" = 2 ] &&
    grep -q "'yes' is not an answer. Type sda to erase, or no." "$W/out" &&
    pass "erase: another answer said, with the answers, and asked again" ||
    fail "erase: $(cat "$W/out")"
erase 'sdb\nsda\n' 0 "another name asked again, then its name erases it"
erase '' 11 "the end of input stops the wizard"
grep -q '^Erase all of sda (QEMU HARDDISK, 16 GiB)? (type sda to erase) \[no\] ' \
    "$W/out" && pass "erase: asked by its name, model and size" ||
    fail "erase: $(cat "$W/out")"

ask 'xx\n?\nde\n' ask_keyboard
[ "$RC" = 0 ] && [ "$(cat "$W/run/keyboard" 2>/dev/null)" = de ] &&
    [ "$(grep -c 'Keyboard layouts: de fr us' "$W/out")" = 2 ] &&
    grep -q "'xx' is not an answer. Type a layout's name, or '?'." \
    "$W/out" &&
    grep -q "Keyboard layout? (name, or '?' for the list) \[us\] " "$W/out" &&
    pass "keyboard: the list once, '?' again; a wrong one said" ||
    fail "keyboard: $(cat "$W/out")"

ask '' 'stopped 13'
! grep -q Stopped "$W/out" && grep -q "a shell" "$W/out" &&
    pass "shell: the one asked for is no stop" || fail "shell: $(cat "$W/out")"
ask '' 'stopped 3'
grep -q "Stopped. Nothing was written." "$W/out" &&
    pass "shell: a stop says so" || fail "stop: $(cat "$W/out")"

# The serial console: the kernel's active consoles, as
# /sys/class/tty/console/active lists them.  A box with no serial port
# has the screen's alone, and /dev/console is the screen: the serial
# lines go nowhere, the screen keeps its own.
eval "$(sed -n '/^serial_of() {/,/^}/p; /^tell() {/,/^}/p;
    /^show() {/,/^}/p; /^say() {/,/^}/p' "$MEDIA_INIT")"
# <active> <want>: what serial_of gives for that list.
serial() {
	printf '%s\n' "$1" > "$W/active"
	[ "$(serial_of "$W/active")" = "$2" ]
}
serial tty0 /dev/null && serial "tty0 tty1" /dev/null &&
    [ "$(serial_of "$W/none")" = /dev/null ] &&
    pass "console: the screen's alone, or no list: no serial" ||
    fail "console: a box with no serial port writes to /dev/console"
serial "tty0 ttyS0" /dev/console && serial "ttyS0 tty0" /dev/console &&
    serial ttyS0 /dev/console && serial "hvc0 tty0" /dev/console &&
    pass "console: a serial port up: its lines to /dev/console" ||
    fail "console: a serial port's lines go nowhere"
# /dev/console the screen: SERIAL is the screen's file only when
# serial_of says so.  Then a done line and its screen words.
printf 'tty0\n' > "$W/active"
: > "$W/screen"
: > "$W/log"
TTY=$W/screen LOG=$W/log
SERIAL=$(serial_of "$W/active")
[ "$SERIAL" = /dev/null ] || SERIAL=$W/screen
say "done: reboot/shell/shutdown" "Install complete."
! grep -q "swm-install:\|done: reboot" "$W/screen" &&
    grep -q "Install complete." "$W/screen" &&
    grep -qx "done: reboot/shell/shutdown" "$W/log" &&
    pass "console: no serial port: the screen has its words alone" ||
    fail "console: the screen: $(cat "$W/screen")"
SERIAL=$W/serial
say "done: reboot" "Rebooting."
grep -qx "swm-install: done: reboot" "$W/serial" &&
    ! grep -q "swm-install:" "$W/screen" &&
    pass "console: a serial port: the line there and in the log" ||
    fail "console: the serial line: $(cat "$W/serial")"
# A failure: the log's end on the serial console before the failed line
# (a proof stops at that line), then the shell -- here none.
eval "$(sed -n '/^failed() {/,/^}/p; /^update_failed() {/,/^}/p' "$MEDIA_INIT")"
# <function> <want line>: the function run on a log with its cause, the
# serial console a pipe (each line opens it again).
failure() {
	printf 'step one\nmkfs: no space left\n' > "$W/log"
	( SERIAL=/dev/stdout; stty() { :; }; setsid() { exit 0; }
	    "$1" 7 ) | cat > "$W/serial"
	sed -n 2p "$W/serial" | grep -qx 'mkfs: no space left' &&
	    sed -n 3p "$W/serial" | grep -q "^swm-install: $2"
}
failure failed "INSTALL FAILED: 7" &&
    pass "failure: an install's cause on the serial before its line" ||
    fail "failure: install: $(cat "$W/serial")"
failure update_failed "UPDATE FAILED: exit 7" &&
    pass "failure: an update's cause on the serial before its line" ||
    fail "failure: update: $(cat "$W/serial")"
# Every serial line goes by SERIAL: no other write to /dev/console.
! grep -n '> */dev/console' "$MEDIA_INIT" &&
    pass "console: nothing else writes to /dev/console" ||
    fail "console: a write to /dev/console past SERIAL"
tally_done
