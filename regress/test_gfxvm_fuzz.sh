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
# test_gfxvm_fuzz.sh -- make check-gfx-fuzz's gfx VM leg
# (doc/design-gfx-vm.md): fuzz_vgfx_race through the gfx VM.  The
# gfxvm blob booted under swm-vmm -W by regress/trunk_bench, its four
# slots' devices each served by dom0's vmm-gfx -G nctx -S in a root of
# this box's Intel render node alone, as check-vm's real leg does
# (test_vm_gfxvm.sh, leg 8); an initramfs appended whose /init is
# regress/gfxvm_fuzz, with the fuzzer's gfx VM build, the musl root's
# loader and the libraries it names, and the corpus's Venus seeds.
# Inside, the fuzzer runs the gfx VM's vmm-gfx server on a slot's device
# as gfx_fuzz.sh runs dom0's, at a fixed seed and count, its writer
# racing vkr through each blob's own map.
#
#   1. The fuzzer ran on a slot's device, not a SKIP.
#   2. Its inputs all run: libFuzzer's DONE.
#   3. It exits 0: no ASan or UBSan report, no BUG.
#   4. Each slot's vmm-gfx in dom0 ends clean with the gfx VM.
#
# It hangs the GPU at times, as gfx_fuzz.sh's runs may (doc/design-
# vmm-gfx.md, Risk 1): a test box's, never in check-all.
#
# usage: test_gfxvm_fuzz.sh musl-root fuzz-dir vmm-gfx

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=4

MROOT=${1:-}
FDIR=${2:-}
GFX=${3:-}
VMM="$ROOT/build/vmm/swm-vmm"
BENCH="$ROOT/build/regress/trunk_bench"
INIT="$ROOT/build/regress/gfxvm_fuzz"
FUZZ="$FDIR/fuzz_vgfx_race_gfxvm"
CORPUS="$ROOT/regress/fuzz_vgfx_race.corpus"

echo "=== fuzz_vgfx_race through the gfx VM ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$BENCH" ] && [ -x "$INIT" ] || skip "no trunk_bench or gfxvm_fuzz"
[ -x "$FUZZ" ] || skip "no $FUZZ (make check-gfx-fuzz builds it)"
[ -x "$GFX" ] || skip "no vmm-gfx given"
[ -f "$MROOT/usr/lib/libc.so" ] || skip "no musl root's loader"
command -v cpio > /dev/null 2>&1 || skip "no cpio"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "gfxvm" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no gfxvm blob in the index (make kernel)"
NODE=
for d in /sys/class/drm/renderD*; do
	[ "$(basename "$(readlink -f "$d/device/driver" 2>/dev/null)" \
	    2>/dev/null)" = i915 ] || continue
	NODE=/dev/dri/$(basename "$d")
	break
done
[ -n "$NODE" ] || skip "no Intel render node on i915"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/gfxvmfuzz.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# The initramfs: /init, the fuzzer, the loader as /lib's and each
# library the fuzzer names, the Venus seeds.
mkdir -p "$WORK/i/lib" "$WORK/i/corpus"
cp "$INIT" "$WORK/i/init"
cp "$FUZZ" "$WORK/i/fuzz_vgfx_race"
cp "$MROOT/usr/lib/libc.so" "$WORK/i/lib/ld-musl-x86_64.so.1"
chmod 0755 "$WORK/i/lib/ld-musl-x86_64.so.1" "$WORK/i/init" "$WORK/i/fuzz_vgfx_race"
for l in $(readelf -d "$FUZZ" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p')
do
	[ "$l" = libc.so ] && continue
	cp -L "$MROOT/usr/lib/$l" "$WORK/i/lib/$l" ||
	    { fail "the initramfs" "no $l in $MROOT/usr/lib"; tally_done; }
done
cp "$CORPUS"/venus_* "$WORK/i/corpus/"
(cd "$WORK/i" && find . | cpio --quiet -o -H newc -R 0:0) > "$WORK/fuzz.cpio"
echo "    the initramfs: $(wc -c < "$WORK/fuzz.cpio") bytes," \
    "$(ls "$WORK/i/corpus" | wc -l) seeds"
CSUM=$(sha256sum "$WORK/fuzz.cpio" | cut -d' ' -f1)
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)

# A slot's root: the render node alone, as test_vm_gfxvm.sh's.
: > "$WORK/node"
cat > "$WORK/slot.sh" <<-EOF
	set -e
	mount --make-rprivate /
	mount --bind "$NODE" "$WORK/node"
	mount -t tmpfs none /dev/dri
	: > "$NODE"
	mount --bind "$WORK/node" "$NODE"
	mount -t tmpfs -o ro none /proc
	exec "$GFX" -G nctx -R 3 -F 4 -S -n "\$1"
EOF

L="$WORK/fuzz.log"
echo "    host $(uname -r), guest $BLOB, $(cut -d' ' -f1-3 /proc/loadavg)"
T0=$(date +%s)
timeout 900 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
    -i "$WORK/fuzz.cpio" -I "$CSUM" \
    -g "unshare -Urm sh $WORK/slot.sh \"\$1\"" fuzz < /dev/null > "$L" 2>&1
tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
echo "    $(($(date +%s) - T0)) s"
grep -E 'fuzz_vgfx_race: |DONE|gfxvm_fuzz: |trunk_bench: ' "$L" |
    sed 's/^/    /'

if grep -qF 'a slot device of the gfx VM: Venus' "$L" &&
    ! grep -qF 'SKIP: fuzz_vgfx_race' "$L"; then
	pass "the fuzzer ran on a slot's device of the gfx VM"
else
	fail "the fuzzer ran on a slot's device of the gfx VM" \
	    "$(grep -E 'SKIP|FAIL' "$L" | head -2)"
fi
if grep -qE '#[0-9]+[[:space:]]+DONE' "$L"; then
	pass "every input run: DONE"
else
	fail "every input run: DONE" "no DONE line"
fi
if grep -qF 'gfxvm_fuzz: fuzz_vgfx_race exit 0' "$L"; then
	pass "no ASan or UBSan report, no BUG: exit 0"
else
	fail "no ASan or UBSan report, no BUG: exit 0" \
	    "$(grep -E 'gfxvm_fuzz: |ERROR: |BUG|runtime error' "$L" |
	    head -3)"
	tail -40 "$L" | sed 's/^/    /'
fi
if grep -qF "trunk_bench: -Y: each slot's vmm-gfx ended clean with its VMM: PASS" \
    "$L"; then
	pass "each slot's vmm-gfx ends clean with the gfx VM"
else
	fail "each slot's vmm-gfx ends clean with the gfx VM" \
	    "$(grep -F 'trunk_bench: ' "$L" | tail -2)"
fi

tally_done
