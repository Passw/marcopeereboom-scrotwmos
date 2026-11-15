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
# test_vm_image_openbsd_live -- swmtool vm image build openbsd-8.0 for
# real, then two clones of it booted with seeds, under UEFI.  Opt-in:
# SWM_VM_IMAGE_LIVE=1; it needs the network, KVM, about 700 MB of
# downloads and a few minutes.  SWM_VM_IMAGE_DIR names a directory a
# build already wrote into: its image is booted, no build run.  Work in
# TMPDIR (/var/tmp by default), removed after.  Its qemus are its own
# children, user-mode net alone.
#
#   build     exit 0; the image 0444, its .sha256 true, its .log the
#             install's last word, its .yaml UEFI and serial
#   boot      each clone a 20G qcow2 over the image, its vars a copy of
#             the YAML's template, its seed a vvfat FAT12: the console's
#             login prompt says the seed's hostname
#   ssh       key auth as the seed's user: hostname, wheel; /home grown
#             to the 20G disk; password auth refused; doas asks the
#             password, and takes the seed's; each clone its own host key
#
# usage: sh test_vm_image_openbsd_live.sh <swmtool>
#

set -u

SWMTOOL="${1:?usage: test_vm_image_openbsd_live.sh <swmtool>}"
. "$(dirname "$0")/tally.sh"
PLAN=11

IMG=openbsd-8.0
USER_=tester
PW=swm-live
# bcrypt of PW (libxcrypt's crypt(3), cost 10).
HASH='$2b$10$c3dtbGl2ZXRlc3RzYWx0dOHdViWwl4KcRYcVZILcM1zjrEkPlszpe'
BOOT_S=300

[ "${SWM_VM_IMAGE_LIVE:-0}" = 1 ] || skip "SWM_VM_IMAGE_LIVE unset"
[ "$(id -u)" = 0 ] || skip "not root: swmtool vm image build needs it"
[ -r /dev/kvm ] && [ -w /dev/kvm ] || skip "no /dev/kvm"
for t in qemu-system-x86_64 qemu-img ssh ssh-keygen ssh-keyscan curl \
    mkisofs sha256sum; do
	command -v "$t" >/dev/null || skip "no $t"
done

W=$(mktemp -d "${TMPDIR:-/var/tmp}/test_vm_image_openbsd_live.XXXXXX") ||
    skip "mktemp"
# 0755: the build's work, not root, reaches its work dir beneath.
chmod 0755 "$W"
PIDS=
cleanup() {
	for p in $PIDS; do
		kill "$p" 2>/dev/null
		wait "$p" 2>/dev/null
	done
	chmod -R u+w "$W" 2>/dev/null
	rm -rf -- "${W:?}"
}
trap cleanup EXIT

# build
if [ -n "${SWM_VM_IMAGE_DIR:-}" ]; then
	D=$SWM_VM_IMAGE_DIR
	skip_note "SWM_VM_IMAGE_DIR: no build run" 1
else
	D=$W/img
	"$SWMTOOL" vm image build "$IMG" --dir "$D"
	RC=$?
	[ "$RC" = 0 ] && pass "build: exit 0" || fail "build: exit $RC"
fi
[ "$(stat -c %a "$D/$IMG.qcow2" 2>/dev/null)" = 444 ] &&
    (cd "$D" && sha256sum -c --quiet "$IMG.sha256") &&
    grep -q 'CONGRATULATIONS!' "$D/$IMG.log" &&
    grep -q '^console: serial$' "$D/$IMG.yaml" &&
    grep -q '^drive: if=pflash' "$D/$IMG.yaml" &&
    pass "build: image 0444, .sha256 true, .log done, .yaml UEFI" ||
    fail "build: its files" "$(ls -l "$D" 2>&1)"
[ -f "$D/$IMG.qcow2" ] || { tally_done; exit; }

CODE=$(sed -n 's/^drive: //p' "$D/$IMG.yaml")
VARS=$(sed -n 's/^vars: //p' "$D/$IMG.yaml")
ssh-keygen -q -t ed25519 -N '' -f "$W/key"

# clone <n>: its disk, vars and seed; booted, its console's log.
clone() {
	_c=$W/c$1
	mkdir -p "$_c/seed"
	qemu-img create -q -f qcow2 -b "$D/$IMG.qcow2" -F qcow2 \
	    "$_c/disk.qcow2" 20G
	cp "$VARS" "$_c/vars.fd"
	printf 'obsd-live%s' "$1" > "$_c/seed/hostname"
	printf '%s' "$USER_" > "$_c/seed/user"
	cp "$W/key.pub" "$_c/seed/authorized_keys"
	printf '%s' "$HASH" > "$_c/seed/passhash"
	printf 'no' > "$_c/seed/update"
	printf 'live-%s' "$1" > "$_c/seed/id"
	qemu-system-x86_64 -name "swm-live-$$-$1" -machine q35,accel=kvm \
	    -cpu host -m 1G -smp 2 -nodefaults -display none -vga none \
	    -drive "$CODE" -drive "if=pflash,unit=1,format=raw,file=$_c/vars.fd" \
	    -drive "file=$_c/disk.qcow2,if=virtio,format=qcow2" \
	    -drive "driver=vvfat,dir=$_c/seed,floppy=on,fat-type=12,label=SWMSEED,if=virtio,read-only=on" \
	    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$2-:22" \
	    -device virtio-net-pci,netdev=n0 -device virtio-rng-pci \
	    -serial "file:$_c/console.log" > "$_c/qemu.out" 2>&1 &
	PIDS="$PIDS $!"
}
P1=$((20000 + $$ % 20000))
P2=$((P1 + 1))
clone 1 "$P1"
clone 2 "$P2"
for n in 1 2; do
	i=0
	while [ $i -lt $BOOT_S ] && ! grep -aq "(obsd-live$n) (tty00)" \
	    "$W/c$n/console.log" 2>/dev/null; do
		sleep 1
		i=$((i + 1))
	done
done
grep -aq "(obsd-live1) (tty00)" "$W/c1/console.log" 2>/dev/null &&
    grep -aq "(obsd-live2) (tty00)" "$W/c2/console.log" 2>/dev/null &&
    pass "boot: each console's login says its seed's hostname" ||
    fail "boot: no login with the seed's hostname" \
    "$(tail -c 2000 "$W/c1/console.log" 2>/dev/null)"

SSH="ssh -p $P1 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
    -o ConnectTimeout=10 -o LogLevel=ERROR"
OUT=$($SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" \
    'hostname; id -nG; df -k /home | sed -n 2p' 2>&1)
[ "$(printf '%s\n' "$OUT" | sed -n 1p)" = obsd-live1 ] &&
    pass "ssh: key auth, the seed's hostname" || fail "ssh: hostname" "$OUT"
printf '%s\n' "$OUT" | sed -n 2p | grep -qw wheel &&
    pass "ssh: the user in wheel" || fail "ssh: wheel" "$OUT"
KB=$(printf '%s\n' "$OUT" | sed -n 3p | awk '{ print $2 }')
[ "${KB:-0}" -gt 9000000 ] &&
    pass "grow: /home to the 20G disk (${KB}K)" ||
    fail "grow: /home ${KB:-none}K" "$(grep -a swmseed "$W/c1/console.log")"
$SSH -o BatchMode=yes -o PubkeyAuthentication=no \
    -o PreferredAuthentications=password,keyboard-interactive \
    "$USER_@127.0.0.1" true 2>/dev/null &&
    fail "ssh: password auth taken" || pass "ssh: password auth refused"
OUT=$($SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" \
    'doas -n true; echo n=$?' 2>&1)
printf '%s\n' "$OUT" | grep -qx 'n=1' &&
    pass "doas: asks a password" || fail "doas: -n" "$OUT"
# The password typed to doas's prompt, on the pty ssh -tt makes.
OUT=$( (sleep 4; printf '%s\r' "$PW"; sleep 4) | $SSH -tt -i "$W/key" \
    "$USER_@127.0.0.1" 'doas id -u' 2>&1 | tr -d '\r')
printf '%s\n' "$OUT" | grep -qx 0 &&
    pass "doas: takes the seed's password" || fail "doas: password" "$OUT"
K1=$(ssh-keyscan -t ed25519 -p "$P1" 127.0.0.1 2>/dev/null | awk '{ print $3 }')
K2=$(ssh-keyscan -t ed25519 -p "$P2" 127.0.0.1 2>/dev/null | awk '{ print $3 }')
[ -n "$K1" ] && [ -n "$K2" ] && [ "$K1" != "$K2" ] &&
    pass "ssh: each clone its own host key" ||
    fail "ssh: host keys" "1: $K1 2: $K2"
for n in 1 2; do
	p=$P1
	[ $n = 1 ] || p=$P2
	( (sleep 4; printf '%s\r' "$PW"; sleep 2) | ssh -p "$p" \
	    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	    -o LogLevel=QUIET -tt -i "$W/key" "$USER_@127.0.0.1" \
	    'doas halt -p' >/dev/null 2>&1 )
done
i=0
while [ $i -lt 60 ]; do
	up=0
	for p in $PIDS; do
		kill -0 "$p" 2>/dev/null && up=1
	done
	[ $up = 0 ] && break
	sleep 1
	i=$((i + 1))
done
[ $up = 0 ] && pass "halt: both qemus exit" || fail "halt: a qemu still up"
for p in $PIDS; do
	wait "$p" 2>/dev/null
done
PIDS=

tally_done
