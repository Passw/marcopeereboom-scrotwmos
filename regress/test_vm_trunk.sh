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
# test_vm_trunk.sh -- the gfx VM's trunk under KVM (doc/design-gfx-vm.md,
# decisions 19 and 21): swm-vmm -W booting the guest-std blob
# with regress/trunk_echo as /init, alone in its initramfs, a fake
# vmm-gfx on every tag; regress/trunk_bench its monitor and its clients.
#
#   1. The microbench, the PR's gate: one FENCE round trip adds at most
#      250 us at p99 idle, at most 500 us while the other three ports
#      flood 32 KiB SUBMIT pieces, and at most 500 us while they flood
#      the smallest message; one port carries at least 1 GB/s up and
#      100000 records a second; four ports flooding each get an equal
#      share within 10%.  Five runs of 10000 round trips each, against
#      the same answer code on a socket pair.  The gfx VM says each
#      ADD, and each DEL with what that tag sent, and its VMM ends when
#      its monitor leaves.
#   2. Two client swm-vmm, -G nctx and -G venus, -R on slots 1 and 2,
#      booting vgpu_client: each gets its own capset through the trunk
#      (6 and 4), its guest makes its context, and neither VMM sees its
#      protocol broken; then a client's hang-up closes its port alone,
#      and a client that sends a REPLY has its port closed, while the
#      trunk lives and a new client in a deleted slot is answered.
#
# swm-vmm has no emulator: without /dev/kvm the suite does not run, and
# a run under TCG cannot happen.  The host's and the guest's kernels
# are said with the numbers.  Needs cpio and the guest-std blob (make
# kernel).
#
# usage: test_vm_trunk.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=19

VMM="$ROOT/build/vmm/swm-vmm"
WIRE="$ROOT/build/regress/vm_wire_test"
ECHO="$ROOT/build/regress/trunk_echo"
BENCH="$ROOT/build/regress/trunk_bench"
CLIENT="$ROOT/build/regress/vgpu_client"

echo "=== The gfx VM's trunk ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$ECHO" ] && [ -x "$BENCH" ] && [ -x "$WIRE" ] && [ -x "$CLIENT" ] ||
    skip "no trunk_echo, trunk_bench, vm_wire_test or vgpu_client"
command -v cpio > /dev/null 2>&1 || skip "no cpio (the initramfs)"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no guest-std blob in the index (make kernel)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmtrunk.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# initramfs <dir> <binary> <out>: the binary alone, as /init.
initramfs() {
	mkdir "$WORK/$1"
	cp "$2" "$WORK/$1/init"
	(cd "$WORK/$1" && echo init | cpio --quiet -o -H newc -R 0:0) \
	    > "$3" || skip "cpio could not write the initramfs"
}
initramfs echo "$ECHO" "$WORK/echo.cpio"
initramfs client "$CLIENT" "$WORK/client.cpio"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
ESUM=$(sha256sum "$WORK/echo.cpio" | cut -d' ' -f1)
CSUM=$(sha256sum "$WORK/client.cpio" | cut -d' ' -f1)

# has <log> <fixed string> <what>
has() {
	if grep -qF -- "$2" "$1"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $(basename "$1")"
		tail -15 "$1" | sed 's/^/    /'
	fi
}

# hasnt <log> <fixed string> <what>
hasnt() {
	if grep -qF -- "$2" "$1"; then
		fail "$3" "$(grep -F -- "$2" "$1" | head -3)"
	else
		pass "$3"
	fi
}

# verdict <log> <leg>: trunk_bench's line for the leg, and its PASS.
verdict() {
	_v=$(grep -F "trunk_bench: $2:" "$1")
	echo "    ${_v:-no line}"
	case $_v in
	*": PASS")	pass "bench: $2" ;;
	*)		fail "bench: $2" "${_v:-no \"$2\" line}" ;;
	esac
}

echo "    host $(uname -r), guest $BLOB"

# 1. The microbench.
L="$WORK/bench.log"
timeout 900 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
    -i "$WORK/echo.cpio" -I "$ESUM" bench < /dev/null > "$L" 2>&1
tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
grep '^trunk_bench: fence [a-z]* run' "$L" | sed 's/^/    /'
has "$L" "trunk_echo: ready" "bench: the gfx VM's /init opens the trunk"
has "$L" "trunk_bench: the gfx VM answers on four ports" \
    "bench: four ports, each answered under its own tag"
for leg in "fence idle" "fence flood" "fence small" up records fair; do
	verdict "$L" "$leg"
done
n=0
for t in 0 1 2 3; do
	grep -q "trunk_echo: ADD tag $t slot $((t + 1))\$" "$L" &&
	    grep -q "trunk_echo: DEL tag $t msgs [1-9]" "$L" && n=$((n + 1))
done
if [ "$n" = 4 ]; then
	pass "bench: the gfx VM hears each ADD first, and each DEL"
else
	fail "bench: the gfx VM hears each ADD first, and each DEL" \
	    "$(grep 'trunk_echo: [AD][DE][DL]' "$L")"
fi
has "$L" "virtio-console: trunk: the monitor is gone" \
    "bench: the gfx VM's VMM sees its monitor leave"
has "$L" "trunk_bench: swm-vmm exit 0" "bench: and ends clean"

# 2. Two client VMMs, -R on slots 1 and 2.
client() {
	echo "\"$WIRE\" -P -G $1 -R 9 -k 8 -B -K $KSUM -i 7 -I $CSUM -t 60" \
	    "8< \"$BLOBFILE\" 7< \"$WORK/client.cpio\" < /dev/null" \
	    "> \"$WORK/client-$1.log\" 2>&1"
}
L="$WORK/clients.log"
timeout 600 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
    -i "$WORK/echo.cpio" -I "$ESUM" clients "$(client nctx)" \
    "$(client venus)" < /dev/null > "$L" 2>&1
for f in "$L" "$WORK/client-nctx.log" "$WORK/client-venus.log"; do
	tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
done
has "$WORK/client-nctx.log" "[drm] cap set 0: id 6," \
    "clients: -G nctx's guest gets the DRM capset through the trunk"
has "$WORK/client-nctx.log" \
    "vgpu_client: 3d capset 4 EINVAL, capset 6 context made" \
    "clients: -G nctx's guest makes its DRM context"
has "$WORK/client-venus.log" "[drm] cap set 0: id 4," \
    "clients: -G venus's guest gets the Venus capset through the trunk"
has "$WORK/client-venus.log" \
    "vgpu_client: 3d capset 6 EINVAL, capset 4 context made" \
    "clients: -G venus's guest makes its Venus context"
hasnt "$WORK/client-nctx.log" "broke protocol" \
    "clients: -G nctx's VMM sees only its own replies"
hasnt "$WORK/client-venus.log" "broke protocol" \
    "clients: -G venus's VMM sees only its own replies"
verdict "$L" "clients: a client's hang-up closes its own port, the next port still answers"
verdict "$L" "clients: a client that sends a REPLY has its port closed; slot 1, deleted, takes a new client, which is answered"

tally_done
