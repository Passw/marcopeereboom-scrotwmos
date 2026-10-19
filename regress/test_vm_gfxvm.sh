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
# test_vm_gfxvm.sh -- the gfx VM's image under KVM (doc/design-gfx-vm.md):
# the signed gfxvm blob, its own initramfs, the agent as /init,
# booted under swm-vmm -W by regress/trunk_bench, its monitor.
#
#   1. swm-vmm tells it its role, swm_gfx=trunk, on its command line.
#   2. Its kernel zeroes memory at allocation and at free, as its boot
#      line says (kernel/gfxvm.fragment, decision 24).
#   3. The agent takes the trunk, and ends a client's first record with
#      its END: the gfx VM has no vmm-gfx yet (decision 29), and the
#      client's port closes.
#   4. A second slot, and a deleted slot's next tag, the same.
#   5. Boot to ready, the VMM's start to that END, under decision 8's 5 s
#      at p99 over 20 starts; each VMM ends clean.
#
# Needs /dev/kvm and the gfxvm blob (make kernel, x86_64).  Measured on a
# quiet box: the starts are timed.
#
# usage: test_vm_gfxvm.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=9

VMM="$ROOT/build/vmm/swm-vmm"
BENCH="$ROOT/build/regress/trunk_bench"
STARTS=20

echo "=== The gfx VM's image ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$BENCH" ] || skip "no trunk_bench"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "gfxvm" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no gfxvm blob in the index (make kernel)"
[ "$ROOT/kernel/gfxvm.fragment" -nt "$ROOT/build/kernel/.indexed-gfxvm" ] &&
    skip "the blob is older than kernel/gfxvm.fragment (make kernel)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmgfxvm.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# has <log> <fixed string> <what>
has() {
	if grep -qF -- "$2" "$1"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $(basename "$1")"
		tail -15 "$1" | sed 's/^/    /'
	fi
}

# verdict <log> <leg>: trunk_bench's line for the leg, and its PASS.
verdict() {
	_v=$(grep -F "trunk_bench: $2" "$1")
	echo "    ${_v:-no line}"
	case $_v in
	*": PASS")	pass "$2" ;;
	*)		fail "$2" "${_v:-no \"$2\" line}" ;;
	esac
}

echo "    host $(uname -r), guest $BLOB, $(cut -d' ' -f1-3 /proc/loadavg)"
L="$WORK/boot.log"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
timeout 900 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" boot $STARTS \
    < /dev/null > "$L" 2>&1
tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
grep '^trunk_bench: boot run' "$L" | sed 's/^/    /'
has "$L" " swm_gfx=trunk" "swm-vmm -W tells the guest its role"
has "$L" "heap alloc:on, heap free:on" \
    "its kernel zeroes memory at allocation and at free"
has "$L" "gfx: the agent reads the trunk" "the agent takes the trunk, caged"
has "$L" "gfx: tag 0: no vmm-gfx: its END" \
    "a client's first record is ended by its END"
has "$L" "gfx: tag 1: no vmm-gfx: its END" \
    "a second slot's client is ended the same"
has "$L" "gfx: tag 4: no vmm-gfx: its END" \
    "a deleted slot's next tag, 4, is ended the same"
verdict "$L" "boot: each client's first record"
verdict "$L" "boot: a second slot"
verdict "$L" "boot: ready"

tally_done
