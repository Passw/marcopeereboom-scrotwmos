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
# does and runs the monitor's routine (regress/scrub_drive) once a leg:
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
# Needs QEMU, nested KVM, cpio, signify, a static libc, swm-vmm (make
# vmm) and libsession.  Compiles two kernels (minutes); not in
# check-all.  Runs on a test box, with the owner told first.
#
# usage: sh regress/test_scrub_boot.sh <kernel source> <out dir> <build dir>
#     <kernel source> is -: boot the kernels <out dir> holds, built before.
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=24

[ $# -eq 3 ] || { echo "usage: test_scrub_boot.sh <kernel source> <out dir>" \
    "<build dir>" >&2; exit 1; }
OUT=$2
BUILD=$(cd "$3" && pwd) || { echo "test_scrub_boot.sh: no build dir $3" >&2;
    exit 1; }
VMM=$BUILD/vmm/swm-vmm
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
[ -f "$BUILD/lib/libsession/libsession.a" ] || skip "no libsession"
mkdir -p "$OUT/obj" "$OUT/l2scrub"
OUT=$(cd "$OUT" && pwd)
KERNEL=$OUT/obj/arch/x86/boot/bzImage
L2KERNEL=$OUT/l2scrub/arch/x86/boot/bzImage
KVER=$(awk '{ print $1; exit }' "$ROOT/kernel/upstream")

# kbuild <obj> <check overlay or -> <initramfs> <fragment>...: a config
# merged over the base, its initramfs the list named (or none), read
# back.
kbuild() {
	_obj=$1
	_over=$2
	_rd=$3
	shift 3
	printf 'CONFIG_INITRAMFS_SOURCE="%s"\nCONFIG_INITRAMFS_ROOT_UID=0\n' \
	    "$_rd" > "$_obj/local.fragment"
	printf 'CONFIG_INITRAMFS_ROOT_GID=0\n' >> "$_obj/local.fragment"
	cp "$ROOT/kernel/config.base.x86_64" "$_obj/.config"
	(cd "$KSRC" && ./scripts/kconfig/merge_config.sh -m -O "$_obj" \
	    "$_obj/.config" "$@" "$_obj/local.fragment" > /dev/null) ||
	    { echo "FAIL: merging the config in $_obj"; exit 1; }
	make -C "$KSRC" O="$_obj" ARCH=x86_64 olddefconfig > /dev/null
	if [ "$_over" = - ]; then
		(cd "$ROOT" && sh scripts/kconfig-check.sh "$_obj/.config" "$@")
	else
		(cd "$ROOT" && sh scripts/kconfig-check.sh -o "$_over" \
		    "$_obj/.config" "$@")
	fi || { echo "FAIL: the config in $_obj"; exit 1; }
}

# kimage <obj>: the image, as the config says.
kimage() {
	make -C "$KSRC" O="$1" ARCH=x86_64 -j"$(nproc)" bzImage \
	    > "$1/build.log" 2>&1 || { tail -20 "$1/build.log"; exit 1; }
}

# The scrub's test builds, one a mode, static, apart from the shipped one.
for _m in $MODES; do
	(cd "$ROOT/bin/swm-scrub" && make -s BUILDDIR="$OUT/scrub" \
	    SCRUB_TEST=$_m) > "$OUT/scrub-$_m.log" 2>&1 ||
	    { cat "$OUT/scrub-$_m.log"; exit 1; }
done

# L1's kernel is the host's config; L2's the scrub flavor's (guest-std's
# config and kernel/scrub.fragment), built once a mode over its list.
if [ "$1" != - ]; then
	KSRC=$(cd "$1" && pwd)
	kbuild "$OUT/obj" - "" "$ROOT/kernel/host.fragment" \
	    "$ROOT/kernel/host.fragment.x86_64"
	kimage "$OUT/obj"
	printf 'dir /dev 0755 0 0\nnod /dev/console 0600 0 0 c 5 1\n' \
	    > "$OUT/l2.list"
	kbuild "$OUT/l2scrub" "$ROOT/kernel/scrub.fragment" "$OUT/l2.list" \
	    "$ROOT/kernel/guest-std.fragment" "$ROOT/kernel/scrub.fragment"
	for _m in $MODES; do
		printf 'dir /dev 0755 0 0\nnod /dev/console 0600 0 0 c 5 1\n%s\n%s\n' \
		    'dir /proc 0755 0 0' "file /init \
$OUT/scrub/bin/swm-scrub-test-$_m/swm-scrub 0755 0 0" > "$OUT/l2.list"
		kimage "$OUT/l2scrub"
		cp "$L2KERNEL" "$OUT/blob-$_m"
	done
fi
# die <why>: a broken run past the tools' checks fails, never skips.
die() {
	echo "FAIL: $*"
	exit 1
}

[ -f "$KERNEL" ] || die "no $KERNEL"
for _m in $MODES; do
	[ -f "$OUT/blob-$_m" ] || die "no $OUT/blob-$_m"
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
	cp "$OUT/blob-$_m" "$K/blob-$_m"
done
# One byte of the report image's, its low bit flipped.
cp "$OUT/blob-report" "$K/blob-flipped"
_b=$(od -An -tu1 -j4096 -N1 "$K/blob-flipped" | tr -d ' ')
printf "\\$(printf %o $((_b ^ 1)))" | dd of="$K/blob-flipped" bs=1 \
    seek=4096 conv=notrunc 2> /dev/null
! cmp -s "$K/blob-flipped" "$OUT/blob-report" || die "the flip did not take"
# index <leg> <blob> <key dir>
index() {
	printf 'scrub %s %s %s\n' "$KVER" \
	    "$(sha256sum "$K/$2" | cut -d' ' -f1)" "$2" > "$K/index.$1"
	signify -S -s "$3/kernel.sec" -m "$K/index.$1" -x "$K/index.$1.sig" ||
	    die "signing index.$1"
}
index clean blob-report "$OUT/key"
index silent blob-silent "$OUT/key"
index panic blob-panic "$OUT/key"
index stale blob-stale "$OUT/key"
index signature blob-report "$OUT/other"
# The flipped blob under the suite's key, its line of the true image's
# digest: the index holds, the blob does not.
printf 'scrub %s %s %s\n' "$KVER" \
    "$(sha256sum "$OUT/blob-report" | cut -d' ' -f1)" blob-flipped \
    > "$K/index.digest"
signify -S -s "$OUT/key/kernel.sec" -m "$K/index.digest" \
    -x "$K/index.digest.sig" || die "signing index.digest"
rm -f "$OUT/key/kernel.sec" "$OUT/other/kernel.sec"
for p in scrub_init scrub_pattern; do
	cc -static -O2 -Wall -Wextra -Werror -I"$ROOT" -o "$OUT/$p" \
	    "$ROOT/regress/$p.c" 2> "$OUT/$p.log" ||
	    { cat "$OUT/$p.log"; exit 1; }
done
cc -static -O2 -Wall -Wextra -Werror -Wno-unused-parameter -I"$ROOT" \
    -o "$OUT/rd/tree/bin/scrub_drive" "$ROOT/regress/scrub_drive.c" \
    "$BUILD/lib/libsession/libsession.a" "$BUILD/lib/libkeys/libkeys.a" \
    "$BUILD/lib/libcompat/libcompat.a" > "$OUT/scrub_drive.log" 2>&1 ||
    { cat "$OUT/scrub_drive.log"; exit 1; }
cp "$VMM" "$OUT/rd/tree/bin/swm-vmm"
cp "$OUT/scrub_init" "$OUT/rd/init"
chmod -R go-w "$OUT/rd"

# The device's memory, the marker at every word.
"$OUT/scrub_pattern" -f "$OUT/vram" "$MARKER" "$SIZE" ||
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

for _l in signature digest silent panic stale clean; do
	leg $_l
done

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
if [ -n "$SEED" ] && R=$("$OUT/scrub_pattern" "$OUT/vram" "$SEED" \
    "$MARKER") && printf '%s\n' "$R" | grep -q ' marker 0$'; then
	pass "boot: the file holds the run's pattern at every word, no marker"
else
	fail "boot: the file holds the run's pattern at every word, no marker" \
	    "${R:-no seed in the clean leg's lines}"
fi

tally_done
