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
# The M6 EFI boot stub loads under real firmware and drives its console.
#
# We build swmstub.efi (freestanding gcc -> ld i386pep -> PE32+ EFI app,
# no gnu-efi), drop it on a FAT ESP at the removable path
# EFI/BOOT/BOOTX64.EFI, boot it under qemu/OVMF, and let qemu_console type
# a username then a password at the stub's prompts over the serial console
# (OVMF mirrors ConIn/ConOut to serial).  We assert the stub read both
# lines, echoed the (non-secret) username, and did NOT echo the password.
# No disk, no root, no kvm -- a pure firmware+application boot, safe on any
# box with qemu + edk2.
#
# usage: sh test_stub.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STUB="$ROOT/build/swmstub/swmstub.efi"
DRIVER="$ROOT/build/regress/qemu_console"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-40}"
TEST_USER=marco
TEST_PASS='correct horse battery staple'	# never echoed; must not leak

. "$ROOT/regress/tally.sh"
PLAN=4
KEYS_BYTES=256		# size of the fake keys.wrap the stub must read back

[ -f "$STUB" ] || skip "no swmstub.efi (make stub)"
[ -x "$DRIVER" ] || skip "no qemu_console driver (make -C regress)"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/stub.XXXXXX")
cleanup() { rm -rf "$WORK" 2>/dev/null; }
trap cleanup EXIT INT TERM HUP

# Removable-path ESP the firmware auto-boots, served by qemu's own FAT
# emulation -- no image, no loop device, no privilege.
mkdir -p "$WORK/esp/EFI/BOOT"
cp "$STUB" "$WORK/esp/EFI/BOOT/BOOTX64.EFI"
cp "$OVMF_VARS" "$WORK/vars.fd"
# A stand-in key container at the ESP root; the stub reads it through the
# firmware and must report its exact byte length.
head -c "$KEYS_BYTES" /dev/urandom > "$WORK/esp/keys.wrap"

# Drive the dialogue: type the username at "username: ", the password
# (out of band, never on argv) at "password: ", and succeed on the stub's
# capture marker.  --no-kvm keeps it runnable on any box.
SER="$WORK/serial.log"
KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars.fd" $KVM \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "credentials captured" --timeout "$BOOT_SECS" \
    > "$SER" 2>"$WORK/driver.log"
RC=$?

# The stub reads keys.wrap off the ESP through the firmware and reports
# its byte length -- proves the file protocols work, before the console.
grep -aq "keys.wrap $KEYS_BYTES bytes" "$SER" 2>/dev/null \
	&& pass "swmstub: read keys.wrap off the ESP ($KEYS_BYTES bytes)" \
	|| { sed 's/^/    /' "$SER" 2>/dev/null | tail -20; \
	     fail "swmstub: did not read keys.wrap at the right size"; }

if [ $RC -eq 0 ]; then
	pass "swmstub: read the username and password off the console"
else
	sed 's/^/    /' "$SER" 2>/dev/null | tail -20
	sed 's/^/    /' "$WORK/driver.log" 2>/dev/null | tail -3
	fail "swmstub: did not capture credentials (rc=$RC)"
fi

# The username is not secret and the stub echoes it -- proves input got in.
grep -aq "user='$TEST_USER'" "$SER" 2>/dev/null \
	&& pass "swmstub: echoed the username it received" \
	|| fail "swmstub: did not echo the username (input not received?)"

# The password must NOT appear anywhere -- no-echo, no leak to the log.
if grep -aqF "$TEST_PASS" "$SER" 2>/dev/null; then
	fail "swmstub: the password was echoed to the console -- LEAK"
else
	pass "swmstub: the password was never echoed (no leak)"
fi

tally_done
