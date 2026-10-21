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
# test_scrub_boot.sh -- the GPU scrub in nested QEMU (make check-scrub;
# doc/design-gpu-scrub.md, "check-scrub": the boot leg and the
# monitor legs).  L1 is QEMU q35 with an emulated Intel IOMMU, interrupt
# remapping on, and our host kernel's config; its /init is
# regress/scrub_init.c.  The "GPU" is an ivshmem-plain device behind its
# own root port, its memory a 64 MiB file on L0.  The scrub images are
# the scrub flavor's kernel with swm-scrub's test build as /init (its
# ivshmem backend, BAR2 the "VRAM"), one a mode, indexed and signed with
# a key this suite makes, never the tree's.  L1 holds the device as PID 1
# does and runs the monitor's routine (regress/scrub_drive) once a leg.
# The device's ROM record is the test world's: a first leg, record, on
# the report image's index, finds none and records what the probe read
# (the owner's approval, sealed with a test master); the legs after read
# it, the ROM approved, and go on to the scrub:
#
#   signature: the index signed with another key: "signature", the
#      index refused, vfio-pci never bound;
#   digest: the blob one byte off under an index the suite's key signed:
#      "signature", the blob not the index's digest, vfio-pci never bound;
#   silent: an image that never reports after SIZE: killed at the
#      deadline, "timeout";
#   panic: one whose PID 1 ends after SIZE: exit 4, "crash";
#   stale: one that answers the challenge with another seed's words:
#      "challenge";
#   clean: the test build's ordinary mode (report), the shipped program
#      with ivshmem's backend added (the shipped one has none: test_build
#      asserts it), its run: clean, the SIZE, the
#      REPORT and the ANSWER of the seed, the VMM's exit 0; and the file
#      on L0 holds the run's pattern at every word and none of the
#      marker L0 wrote before (the boot leg).
#
# After each, driver_override reads pci-stub and no driver is bound.
#
# Needs QEMU, nested KVM, cpio, signify and swm-vmm.  make check-scrub
# builds first what it boots (the top Makefile's nested builds): L1's
# kernel, the scrub images, L1's programs; two kernels, minutes.  Not in
# check-all.  Runs on a test box, with the owner told first.
#
# usage: sh regress/test_scrub_boot.sh <nested dir> <out dir> <build dir>
#     <nested dir> holds L1's kernel (l1/) and the images (blob-<mode>).
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=24

[ $# -eq 3 ] || { echo "usage: test_scrub_boot.sh <nested dir> <out dir>" \
    "<build dir>" >&2; exit 1; }
NEST=$(cd "$1" && pwd) || { echo "test_scrub_boot.sh: no nested dir $1" \
    >&2; exit 1; }
OUT=$2
BUILD=$(cd "$3" && pwd) || { echo "test_scrub_boot.sh: no build dir $3" >&2;
    exit 1; }
VMM=$BUILD/vmm/swm-vmm
NB=$BUILD/regress/nested
MODES="report silent panic stale"
MARKER=5ca1ab1edeadbeef
SIZE=67108864

echo "=== The GPU scrub, nested (check-scrub) ==="

command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu-system-x86_64"
command -v cpio > /dev/null 2>&1 || skip "no cpio"
command -v signify > /dev/null 2>&1 || skip "no signify"
[ -e /dev/kvm ] || skip "no /dev/kvm"
[ "$(cat /sys/module/kvm_intel/parameters/nested 2>/dev/null)" = Y ] ||
    skip "no nested KVM (kvm_intel nested=Y)"
[ -x "$VMM" ] || skip "no $VMM (make vmm)"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
KERNEL=$NEST/l1/arch/x86/boot/bzImage
KVER=$(awk '{ print $1; exit }' "$ROOT/kernel/upstream")

# die <why>: a broken run past the tools' checks fails, never skips.
die() {
	echo "FAIL: $*"
	exit 1
}

[ -f "$KERNEL" ] || die "no $KERNEL (make check-scrub builds it)"
for _m in $MODES; do
	[ -f "$NEST/blob-$_m" ] || die "no $NEST/blob-$_m"
done
for _p in scrub_init scrub_pattern scrub_drive; do
	[ -x "$NB/$_p" ] || die "no $NB/$_p (make -C regress nested-scrub)"
done

# L1's tree: the marker kernel-verify.sh, the suite's key, the images and
# an index a leg, the routine and the VMM.  Every file root's, none
# writable by others, as session_launcher_tree_root asks.
rm -rf "$OUT/rd" "$OUT/key" "$OUT/other"
mkdir -p "$OUT/rd/tree/scripts" "$OUT/rd/tree/kernel/keys" \
    "$OUT/rd/tree/build/kernel" "$OUT/rd/tree/bin" "$OUT/key" "$OUT/other"
signify -G -n -p "$OUT/key/kernel.pub" -s "$OUT/key/kernel.sec" ||
    die "signify could not make the suite's key"
signify -G -n -p "$OUT/other/kernel.pub" -s "$OUT/other/kernel.sec" ||
    die "signify could not make another key"
cp "$ROOT/scripts/kernel-verify.sh" "$OUT/rd/tree/scripts/"
cp "$OUT/key/kernel.pub" "$OUT/rd/tree/kernel/keys/kernel.pub"
K=$OUT/rd/tree/build/kernel
for _m in $MODES; do
	cp "$NEST/blob-$_m" "$K/blob-$_m"
done
# One byte of the report image's, its low bit flipped.
cp "$NEST/blob-report" "$K/blob-flipped"
_b=$(od -An -tu1 -j4096 -N1 "$K/blob-flipped" | tr -d ' ')
printf "\\$(printf %o $((_b ^ 1)))" | dd of="$K/blob-flipped" bs=1 \
    seek=4096 conv=notrunc 2> /dev/null
! cmp -s "$K/blob-flipped" "$NEST/blob-report" || die "the flip did not take"
# index <leg> <blob> <key dir>
index() {
	printf 'scrub %s %s %s\n' "$KVER" \
	    "$(sha256sum "$K/$2" | cut -d' ' -f1)" "$2" > "$K/index.$1"
	signify -S -s "$3/kernel.sec" -m "$K/index.$1" -x "$K/index.$1.sig" ||
	    die "signing index.$1"
}
index record blob-report "$OUT/key"
index clean blob-report "$OUT/key"
index silent blob-silent "$OUT/key"
index panic blob-panic "$OUT/key"
index stale blob-stale "$OUT/key"
index signature blob-report "$OUT/other"
# The flipped blob under the suite's key, its line of the true image's
# digest: the index holds, the blob does not.
printf 'scrub %s %s %s\n' "$KVER" \
    "$(sha256sum "$NEST/blob-report" | cut -d' ' -f1)" blob-flipped \
    > "$K/index.digest"
signify -S -s "$OUT/key/kernel.sec" -m "$K/index.digest" \
    -x "$K/index.digest.sig" || die "signing index.digest"
rm -f "$OUT/key/kernel.sec" "$OUT/other/kernel.sec"
cp "$NB/scrub_drive" "$OUT/rd/tree/bin/scrub_drive"
cp "$VMM" "$OUT/rd/tree/bin/swm-vmm"
cp "$NB/scrub_init" "$OUT/rd/init"
chmod -R go-w "$OUT/rd"

# The device's memory, the marker at every word.
"$NB/scrub_pattern" -f "$OUT/vram" "$MARKER" "$SIZE" ||
    die "no memory file"

(cd "$OUT/rd" && find . -mindepth 1 | sed 's|^\./||' |
    cpio --quiet -o -H newc -R 0:0) > "$OUT/l1.cpio" ||
    die "cpio could not write L1's initramfs"
# The root port at 5 GT/s, as check-vfio's: its bus reset comes back.
timeout 1800 qemu-system-x86_64 -machine q35,kernel-irqchip=split \
    -accel kvm -cpu host -m 2G -smp 2 \
    -device intel-iommu,intremap=on,caching-mode=on \
    -kernel "$KERNEL" -initrd "$OUT/l1.cpio" \
    -display none -serial stdio -monitor none -no-reboot -nic none \
    -object "memory-backend-file,id=vram,share=on,mem-path=$OUT/vram,size=$SIZE" \
    -device pcie-root-port,x-speed=5,id=rp1,chassis=1,slot=1,addr=0x4 \
    -device ivshmem-plain,memdev=vram,bus=rp1,addr=0x0 \
    < /dev/null 2>&1 | tr -d '\r' > "$OUT/l1.log"

if ! grep -q '^scrubinit: done' "$OUT/l1.log"; then
	tail -20 "$OUT/l1.log" | sed 's/^/    /'
fi

# leg <leg>: that leg's lines, into $OUT/<leg>.leg.
leg() {
	sed -n "/^scrubinit: $1 begin\$/,/^scrubinit: $1 end\$/p" \
	    "$OUT/l1.log" > "$OUT/$1.leg"
}

# has <leg> <fixed string> <what>
has() {
	if grep -qF -- "$2" "$OUT/$1.leg"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $1's lines"
		tail -8 "$OUT/$1.leg" | sed 's/^/    /'
	fi
}

# hasnt <leg> <fixed string> <what>
hasnt() {
	if grep -qF -- "$2" "$OUT/$1.leg"; then
		fail "$3" "$(grep -F -- "$2" "$OUT/$1.leg" | head -2)"
	else
		pass "$3"
	fi
}

for _l in record signature digest silent panic stale clean; do
	leg $_l
done

# The record leg holds no assert of its own: every leg after needs its
# record, so its lines are shown when it wrote none.
if ! grep -q "^scrub_drive: record written " "$OUT/record.leg"; then
	echo "the record leg wrote no record:"
	tail -8 "$OUT/record.leg" | sed 's/^/    /'
fi

has signature "scrubinit: signature exit 1" "signature: not clean"
has signature "scrub: signature; " "signature: \"signature\""
has signature "refusing to boot" "signature: the index refused"
hasnt signature "vfio-pci/bind" "signature: vfio-pci never bound"
has signature "scrubinit: signature override pci-stub driver none" \
    "signature: held after"

has digest "scrubinit: digest exit 1" "digest: not clean"
has digest "not the digest the signed index names" \
    "digest: the blob refused before the take"
hasnt digest "vfio-pci/bind" "digest: vfio-pci never bound"
has digest "scrub: signature; " "digest: \"signature\""
has digest "scrubinit: digest override pci-stub driver none" \
    "digest: held after"

has silent "a deadline passed" "silent: killed at the deadline"
has silent "timeout; " "silent: \"timeout\""
has silent "scrubinit: silent override pci-stub driver none" \
    "silent: held after"

has panic "the VMM exited 4" "panic: exit 4"
has panic "crash; " "panic: \"crash\""
has panic "scrubinit: panic override pci-stub driver none" \
    "panic: held after"

has stale "a word does not hold" "stale: the ANSWER's words refused"
has stale "challenge; " "stale: \"challenge\""
has stale "scrubinit: stale override pci-stub driver none" \
    "stale: held after"

has clean "every word holds" "clean: the ANSWER carries the seed"
has clean "the VMM exited 0" "clean: the VMM exits 0"
has clean "scrubinit: clean exit 0" "clean: clean"
has clean "scrubinit: clean override pci-stub driver none" \
    "clean: held after"

SEED=$(sed -n 's/.* scrub: clean; .* seed \([0-9a-f]\{64\}\);.*/\1/p' \
    "$OUT/clean.leg" | head -1)
if [ -n "$SEED" ] && R=$("$NB/scrub_pattern" "$OUT/vram" "$SEED" \
    "$MARKER") && printf '%s\n' "$R" | grep -q ' marker 0$'; then
	pass "boot: the file holds the run's pattern at every word, no marker"
else
	fail "boot: the file holds the run's pattern at every word, no marker" \
	    "${R:-no seed in the clean leg's lines}"
fi

tally_done
