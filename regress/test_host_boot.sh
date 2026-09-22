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
# The appliance's OWN kernel boots through the EFI stub.
#
# test_stub.sh proves the stub's crypto and chainload with a tiny stand-in
# payload; it never boots a kernel.  This proves the other half: the `host`
# kernel flavor mkkernel.sh builds is a real EFISTUB PE, and swmstub decrypts,
# authenticates and LoadImage/StartImages it into an actually-booting Linux.
#
# The boot image is the appliance's own kernel with its initramfs compiled in
# (CONFIG_INITRAMFS_SOURCE) and CONFIG_EFI_STUB=y -- one signed PE.  We seal
# that PE with mkkeys under one username+password slot (the same libkeys the
# installer will use), lay it on a removable-path FAT ESP with swmstub.efi and
# keys.wrap, boot under qemu/OVMF, drive the stub's console, and wait for the
# kernel's own banner on the serial line.  The banner is proof the whole
# boot path ran end to end: stub -> unlock -> derive blob name -> read blob ->
# decrypt+authenticate -> LoadImage -> StartImage -> EFISTUB -> Linux -> the
# compiled-in initramfs unpacked -> /init exec'd.
#
# The success marker is the smoke /init's OWN first line ("guest-std hello",
# scrotwmd's guest_init at PID 1), NOT the kernel banner: the banner prints
# before the initramfs is unpacked, so stopping there would still pass if
# CONFIG_INITRAMFS_SOURCE were dropped or the cpio were empty -- exactly the
# property that defines the host flavor.  Waiting for /init's line proves the
# initramfs is real and ran.
#
# This is the boot MECHANICS with a smoke initramfs; a later test swaps the
# initramfs for the real dom0 OS with no kernel-config change, and the marker
# then advances from the smoke init to the compositor coming up.
#
# usage: sh test_host_boot.sh
#   env: FLAVOR  kernel flavor to boot (default host)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STUB="$ROOT/build/swmstub/swmstub.efi"
DRIVER="$ROOT/build/regress/qemu_console"
MKKEYS="$ROOT/build/regress/mkkeys"
OUT="$ROOT/build/kernel"
FLAVOR="${FLAVOR:-host}"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-180}"		# bcrypt + AEAD over a 14M image + boot to
					# /init, TCG-slow on a shared CI box
TEST_USER=marco
TEST_PASS='correct horse battery staple'	# never echoed; must not leak

. "$ROOT/regress/tally.sh"
PLAN=5

[ -f "$STUB" ]   || skip "no swmstub.efi (make check-stub, or make -C bin/swmstub RELEASE_KEY=test)"
[ -x "$DRIVER" ] || skip "no qemu_console driver (make -C regress)"
[ -x "$MKKEYS" ] || skip "no mkkeys (make -C regress)"
[ -f "$OUT/index" ] || skip "no kernel artifacts (build with: make kernel-host)"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"

# The host blob, found through the signed index (its presence there is also
# proof mkkernel signed and indexed it).  Skip -- do not fail -- when the host
# flavor was not built: check-kernel builds guest-std, kernel-host builds host.
LINE=$(grep "^$FLAVOR " "$OUT/index" | head -1)
[ -n "$LINE" ] || skip "no '$FLAVOR' flavor in the kernel index (build with: make kernel-host)"
BLOB="$OUT/$(echo "$LINE" | awk '{print $4}')"
[ -f "$BLOB" ] || skip "kernel index names $BLOB but it is missing (rebuild: make kernel-host)"

# ── unit: the host blob is a real EFISTUB PE ────────────────────────
# Cheap, and it catches a mkkernel/config regression that drops EFI_STUB
# without paying for a three-minute qemu boot to discover it.  An x86 bzImage
# built with CONFIG_EFI_STUB is a PE32+: "MZ" at 0, and the little-endian
# offset at 0x3c points at the "PE\0\0" signature.
MAGIC=$(dd if="$BLOB" bs=1 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n')
if [ "$MAGIC" = "4d5a" ]; then
	pass "host kernel carries the DOS/MZ header (a PE image)"
else
	fail "host kernel is not a PE image (magic=$MAGIC, want 4d5a)"
fi

PEOFF=$(od -An -tu1 -j 60 -N 4 "$BLOB" 2>/dev/null | tr -s ' ' | \
	awk '{print $1 + $2*256 + $3*65536 + $4*16777216}')
PESIG=$(dd if="$BLOB" bs=1 skip="${PEOFF:-0}" count=4 2>/dev/null | od -An -tx1 | tr -d ' \n')
if [ "$PESIG" = "50450000" ]; then
	pass "host kernel has the PE\\0\\0 signature (EFISTUB, LoadImage-able)"
else
	fail "host kernel has no PE signature at 0x$( printf %x "${PEOFF:-0}" ) (got '$PESIG')"
fi

# ── boot: seal the host PE and chainload it through the stub ─────────
WORK=$(mktemp -d "${TMPDIR:-/tmp}/hostboot.XXXXXX")
cleanup() { rm -rf "$WORK" 2>/dev/null; }
trap cleanup EXIT INT TERM HUP

mkdir -p "$WORK/esp/EFI/BOOT"
cp "$STUB" "$WORK/esp/EFI/BOOT/BOOTX64.EFI"
# mkkeys writes keys.wrap AND seals the host kernel at this world's derived
# boot-blob filename, so the stub finds the same name it computes from the
# master -- the installer's provisioning path, exercised here as a fixture.
"$MKKEYS" "$WORK/esp/keys.wrap" "$TEST_USER" "$TEST_PASS" "$BLOB" \
	|| { fail "mkkeys could not seal the host kernel onto the ESP"; tally_done; }

KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"

cp "$OVMF_VARS" "$WORK/vars.fd"
LOG="$WORK/boot.log"
INIT_MARK="guest-std hello"		# the smoke /init's first line (scrotwmd)
# --done is the smoke /init's OWN first line, not the kernel banner: reaching
# it means the stub unlocked, decrypted, verified and StartImage'd a PE that is
# a real Linux kernel WHOSE compiled-in initramfs unpacked and exec'd /init.
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 45)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars.fd" $KVM \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "$INIT_MARK" --timeout "$BOOT_SECS" \
    > "$LOG" 2>"$WORK/drv.log"
RC=$?

grep -aqF "unlocked, world '$TEST_USER'" "$LOG" 2>/dev/null \
	&& pass "swmstub: the correct credential unlocked the world master" \
	|| { sed 's/^/    /' "$LOG" 2>/dev/null | tail -20; \
	     fail "swmstub: correct credential did not unlock the host image"; }

# The kernel banner alone would pass with a dropped/empty initramfs; the
# /init line proves the whole PE booted and its initramfs actually ran.
[ $RC -eq 0 ] && grep -aqF "$INIT_MARK" "$LOG" 2>/dev/null \
	&& pass "swmstub: chainloaded the host PE; kernel + initramfs /init ran (EFISTUB)" \
	|| { sed 's/^/    /' "$LOG" 2>/dev/null | tail -25; \
	     sed 's/^/    /' "$WORK/drv.log" 2>/dev/null | tail -3; \
	     fail "swmstub: the host EFISTUB kernel/initramfs did not reach /init (rc=$RC)"; }

# The password must never appear on the console, on any path.
if grep -aqF "$TEST_PASS" "$LOG" 2>/dev/null; then
	fail "swmstub: the password was echoed to the console -- LEAK"
else
	pass "swmstub: the password was never echoed (no leak)"
fi

tally_done
