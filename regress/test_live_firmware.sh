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
# test_live_firmware.sh -- the stick's firmware (mk/live-firmware.mk,
# live_firmware), on a firmware tree of empty files the test owns: the
# names the modinfo declares kept, as they are or compressed, a kept
# link's target kept, Intel's Wi-Fi by family (the highest core no
# higher than the declared one, for each stepping, and the .pnvm),
# regulatory.db with its signature, the rest removed and an emptied
# directory gone; each refusal by its words, and one before the removal
# leaves the tree as it was.
#
# usage: sh test_live_firmware.sh

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=7
unset MAKEFLAGS MFLAGS MAKELEVEL

WORK=$(mktemp -d "${TMPDIR:-/tmp}/livefw.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM HUP

# tree <dir>: a live root with the firmware packages' files.
tree() {
	_fw=$1/usr/lib/firmware
	mkdir -p "$_fw/rtl_nic" "$_fw/other"
	for _f in regulatory.db regulatory.db.p7s rtl_nic/rtl8168h-2.fw \
	    rtl_nic/rtl8125a-3.fw.zst rtl_nic/real.fw other/unused.bin \
	    iwlwifi-gl-b0-fm-c0-c101.ucode iwlwifi-gl-b0-fm-c0-c106.ucode \
	    iwlwifi-gl-b0-fm-c0-c108.ucode iwlwifi-gl-c0-fm-c0-c104.ucode.xz \
	    iwlwifi-gl-b0-fm-c0.pnvm iwlwifi-so-a0-gf-a0-c89.ucode; do
		: > "$_fw/$_f"
	done
	ln -s real.fw "$_fw/rtl_nic/alias.fw"
}
# modinfo <file> <firmware name>...: a modules.builtin.modinfo declaring
# each, NUL-separated, with a line that is not a firmware's.
modinfo() {
	_m=$1
	shift
	{
		printf 'r8169.alias=pci:v000010ECd00008168sv*sd*bc*sc*i*\0'
		for _n; do
			printf 'r8169.firmware=%s\0' "$_n"
		done
	} > "$_m"
}
# have <dir>: the firmware tree's files and links, sorted.
have() {
	(cd "$1/usr/lib/firmware" && find . ! -type d | sed 's|^\./||' |
	    LC_ALL=C sort)
}
# run <dir> <modinfo>
run() {
	make -s --no-print-directory -f "$ROOT/mk/live-firmware.mk" \
	    live-firmware LIVE="$1" MODINFO="$2" WORK="$1.work" \
	    LIVE_FW_SUDO=
}
# refused <what> <words> <dir> <modinfo> [same]: refused, saying the
# words; with same, the tree as it was (a refusal before the removal).
refused() {
	have "$3" > "$WORK/before"
	if run "$3" "$4" > "$WORK/out" 2>&1; then
		fail "$1" "it passed"
	elif ! grep -qF "$2" "$WORK/out"; then
		sed 's/^/    /' "$WORK/out"
		fail "$1" "not said: $2"
	elif [ -n "${5:-}" ] && ! have "$3" | cmp -s "$WORK/before" -; then
		fail "$1" "the tree was changed"
	else
		pass "$1"
	fi
}

GOOD="rtl_nic/rtl8168h-2.fw rtl_nic/rtl8125a-3.fw rtl_nic/alias.fw
iwlwifi-gl-a0-fm-c0-c107.ucode"

tree "$WORK/a"
modinfo "$WORK/a.mod" $GOOD
if run "$WORK/a" "$WORK/a.mod" > "$WORK/out" 2>&1; then
	have "$WORK/a" > "$WORK/got"
	printf '%s\n' iwlwifi-gl-b0-fm-c0-c106.ucode \
	    iwlwifi-gl-b0-fm-c0.pnvm iwlwifi-gl-c0-fm-c0-c104.ucode.xz \
	    regulatory.db regulatory.db.p7s rtl_nic/alias.fw \
	    rtl_nic/real.fw rtl_nic/rtl8125a-3.fw.zst rtl_nic/rtl8168h-2.fw |
	    LC_ALL=C sort > "$WORK/want"
	K="the declared, a link's target, the family's, the regdb kept"
	if cmp -s "$WORK/want" "$WORK/got"; then
		pass "$K"
	else
		diff "$WORK/want" "$WORK/got" | sed 's/^/    /'
		fail "$K"
	fi
	K="an emptied directory gone, what is kept said, no work file left"
	if [ ! -e "$WORK/a/usr/lib/firmware/other" ] &&
	    grep -q "8 files kept" "$WORK/out" &&
	    [ -z "$(find "$WORK" -maxdepth 1 -name 'a.work*')" ]; then
		pass "$K"
	else
		sed 's/^/    /' "$WORK/out"
		fail "$K"
	fi
else
	sed 's/^/    /' "$WORK/out"
	fail "the declared, a link's target, the family's, the regdb kept" \
	    "it was refused"
	fail "an emptied directory gone, what is kept said, no work file left" \
	    "it was refused"
fi

tree "$WORK/b"
modinfo "$WORK/b.mod" $GOOD "rtl_nic/a name"
refused "a name it will not keep is refused" "a name it will not keep" \
    "$WORK/b" "$WORK/b.mod" same

tree "$WORK/c"
ln -s gone.fw "$WORK/c/usr/lib/firmware/rtl_nic/lost.fw"
modinfo "$WORK/c.mod" $GOOD rtl_nic/lost.fw
refused "a kept link to nothing is refused" "a kept link to nothing" \
    "$WORK/c" "$WORK/c.mod" same

tree "$WORK/d"
rm "$WORK/d/usr/lib/firmware/regulatory.db.p7s"
modinfo "$WORK/d.mod" $GOOD
refused "no regulatory.db signature is refused" \
    "no regulatory.db with its signature" "$WORK/d" "$WORK/d.mod"

tree "$WORK/e"
modinfo "$WORK/e.mod" rtl_nic/none.fw
refused "no card's firmware kept is refused" "no card's firmware kept" \
    "$WORK/e" "$WORK/e.mod"

# No live root: the host's firmware would be the tree.  Any removal
# it tried would fail (LIVE_FW_SUDO=false).
if make -s --no-print-directory -f "$ROOT/mk/live-firmware.mk" \
    live-firmware LIVE= MODINFO="$WORK/a.mod" WORK="$WORK/f.work" \
    LIVE_FW_SUDO=false > "$WORK/out" 2>&1; then
	fail "no live root is refused" "it passed"
elif grep -qF "would be the host's" "$WORK/out" &&
    [ ! -e "$WORK/f.work" ]; then
	pass "no live root is refused"
else
	sed 's/^/    /' "$WORK/out"
	fail "no live root is refused"
fi

tally_done
