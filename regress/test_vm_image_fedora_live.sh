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
# test_vm_image_fedora_live -- swmtool vm image build fedora-45 for
# real, then a clone of it booted with a seed.  Opt-in:
# SWM_VM_IMAGE_LIVE=1; it needs the network, KVM, about 2 GB of
# downloads and up to an hour or two.
# SWM_VM_IMAGE_DIR names a directory a build already wrote into: its
# image is booted, no build run.  Work in TMPDIR (/var/tmp by default),
# removed after.  Its qemus are its own children, user-mode net alone.
#
#   build     exit 0; the image 0444, its .sha256 true, its .log the
#             install's last word, stage2 fetched from 10.0.2.100 (the
#             build's checked copy) and the release key rpm holds
#             (dnf's import, its signature check's), its .yaml
#   boot      a clone (qcow2 over the image), the seed a vvfat disk,
#             FAT12, no partition table, labelled SWMSEED: the
#             console's login prompt says the seed's hostname
#   ssh       key auth as the seed's user: hostname, wheel, the id kept;
#             the root grown to the 20G overlay create makes;
#             password auth refused; sudo asks the seed's password, and
#             takes it
#
# usage: sh test_vm_image_fedora_live.sh <swmtool>
#

set -u

SWMTOOL="${1:?usage: test_vm_image_fedora_live.sh <swmtool>}"
. "$(dirname "$0")/tally.sh"
PLAN=12

IMG=fedora-45
HOST=swm-live
USER_=tester
PW=swm-live
# bcrypt of PW (libxcrypt's crypt(3), cost 10).
HASH='$2b$10$c3dtbGl2ZXRlc3RzYWx0dOHdViWwl4KcRYcVZILcM1zjrEkPlszpe'
BOOT_S=300

[ "${SWM_VM_IMAGE_LIVE:-0}" = 1 ] || skip "SWM_VM_IMAGE_LIVE unset"
[ "$(id -u)" = 0 ] || skip "not root: swmtool vm image build needs it"
[ -r /dev/kvm ] && [ -w /dev/kvm ] || skip "no /dev/kvm"
for t in qemu-system-x86_64 qemu-img ssh ssh-keygen curl gpgv \
    sha256sum; do
	command -v "$t" >/dev/null || skip "no $t"
done

W=$(mktemp -d "${TMPDIR:-/var/tmp}/test_vm_image_fedora_live.XXXXXX") ||
    skip "mktemp"
# 0755: the build's work, not root, reaches its work dir beneath.
chmod 0755 "$W"
QPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null
	[ -z "$QPID" ] || wait "$QPID" 2>/dev/null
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
    grep -q 'swm-image: done' "$D/$IMG.log" && [ -s "$D/$IMG.yaml" ] &&
    pass "build: image 0444, .sha256 true, .log done, .yaml" ||
    fail "build: its files" "$(ls -l "$D" 2>&1)"
# The packages checked by dnf against the pinned key: rpm holds it,
# dnf's import at its first check, the console says.
grep -aq 'gpg-pubkey-4f50a6114cd5c6976a7f1179655a4b02f577861e-' \
    "$D/$IMG.log" 2>/dev/null &&
    pass "build: the release key, dnf's, in the image's rpm" ||
    fail "build: no release key in the .log"
# stage2 from the build's own checked copy, guestfwd's, not the mirror.
grep -aq 'anaconda: successfully fetched stage2 from http://10.0.2.100' \
    "$D/$IMG.log" 2>/dev/null &&
    pass "build: stage2 from 10.0.2.100, the checked copy" ||
    fail "build: no stage2 from 10.0.2.100 in the .log"
[ -f "$D/$IMG.qcow2" ] || { tally_done; exit; }

# boot: a clone, a seed
# The disk as create makes it: 20G, the image 16G.
qemu-img create -q -f qcow2 -b "$D/$IMG.qcow2" -F qcow2 "$W/clone.qcow2" \
    20G
mkdir -p "$W/seed"
ssh-keygen -q -t ed25519 -N '' -f "$W/key"
printf '%s\n' "$HOST" > "$W/seed/hostname"
printf '%s\n' "$USER_" > "$W/seed/user"
cp "$W/key.pub" "$W/seed/authorized_keys"
printf '%s\n' "$HASH" > "$W/seed/passhash"
printf 'no\n' > "$W/seed/update"
printf 'live-1\n' > "$W/seed/id"
PORT=$((20000 + $$ % 20000))
# The image's YAML's options, each -key value.
YOPTS=$(sed -n 's/^\([a-z-]*\): \(.*\)$/-\1 \2/p' "$D/$IMG.yaml")
# shellcheck disable=SC2086
qemu-system-x86_64 -name "swm-live-$$" -machine q35,accel=kvm -cpu host \
    -m 2G -smp 2 -nodefaults -display none $YOPTS \
    -drive "file=$W/clone.qcow2,if=virtio,format=qcow2" \
    -drive "driver=vvfat,dir=$W/seed,floppy=on,fat-type=12,label=SWMSEED,if=virtio,read-only=on" \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$PORT-:22" \
    -device virtio-net-pci,netdev=n0 \
    -chardev "file,id=con,path=$W/console.log" \
    -device virtio-serial-pci -device virtconsole,chardev=con \
    > "$W/qemu.out" 2>&1 &
QPID=$!
i=0
while [ $i -lt $BOOT_S ] && ! grep -q "^$HOST login:" "$W/console.log" \
    2>/dev/null; do
	kill -0 "$QPID" 2>/dev/null || break
	sleep 1
	i=$((i + 1))
done
grep -q "^$HOST login:" "$W/console.log" 2>/dev/null &&
    pass "boot: the console's login says the seed's hostname" ||
    fail "boot: no '$HOST login:' on the console" \
    "$(tail -c 2000 "$W/console.log" 2>/dev/null; cat "$W/qemu.out")"

# ssh
SSH="ssh -p $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
    -o ConnectTimeout=10 -o LogLevel=ERROR"
i=0
until $SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" true \
    2>/dev/null; do
	i=$((i + 1))
	[ $i -lt 30 ] || break
	sleep 2
done
OUT=$($SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" \
    'hostname; id -nG; cat /var/lib/swmseed/id' 2>&1)
[ "$(printf '%s\n' "$OUT" | sed -n 1p)" = "$HOST" ] &&
    pass "ssh: key auth, the seed's hostname" || fail "ssh: hostname" "$OUT"
printf '%s\n' "$OUT" | sed -n 2p | grep -qw wheel &&
    pass "ssh: the user in wheel" || fail "ssh: wheel" "$OUT"
[ "$(printf '%s\n' "$OUT" | sed -n 3p)" = live-1 ] &&
    pass "ssh: the seed's id kept" || fail "ssh: id" "$OUT"
# grow: the root to the 20G disk, its df size near 20G, 60 s at most.
i=0 KB=0
while [ $i -lt 30 ]; do
	KB=$($SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" \
	    "df -Pk /" 2>/dev/null | awk 'NR == 2 { print $2 }')
	[ "${KB:-0}" -gt 18000000 ] && break
	sleep 2
	i=$((i + 1))
done
[ "${KB:-0}" -gt 18000000 ] &&
    pass "grow: the root to the 20G disk (${KB}K)" ||
    fail "grow: ${KB:-none}K" "$($SSH -i "$W/key" -o BatchMode=yes \
    "$USER_@127.0.0.1" "journalctl -b -u swmseed --no-pager" 2>&1)"
$SSH -o BatchMode=yes -o PubkeyAuthentication=no \
    -o PreferredAuthentications=password,keyboard-interactive \
    "$USER_@127.0.0.1" true 2>/dev/null &&
    fail "ssh: password auth taken" || pass "ssh: password auth refused"
OUT=$($SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" \
    "sudo -n true 2>&1; echo n=\$?; echo '$PW' |
    sudo -S -p '' id -u; echo s=\$?" 2>&1)
printf '%s\n' "$OUT" | grep -qx 'n=1' &&
    printf '%s\n' "$OUT" | grep -qx 0 &&
    printf '%s\n' "$OUT" | grep -qx 's=0' &&
    pass "ssh: sudo asks the seed's password, and takes it" ||
    fail "ssh: sudo" "$OUT"
$SSH -i "$W/key" -o BatchMode=yes "$USER_@127.0.0.1" \
    "echo '$PW' | sudo -S -p '' poweroff" >/dev/null 2>&1
i=0
while [ $i -lt 60 ] && kill -0 "$QPID" 2>/dev/null; do
	sleep 1
	i=$((i + 1))
done
kill -0 "$QPID" 2>/dev/null && fail "poweroff: qemu still up" ||
    pass "poweroff: qemu exits"
wait "$QPID" 2>/dev/null
QPID=

tally_done
