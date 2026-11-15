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
# test_vm_image_void_live -- swmtool vm image build void for real: the Void
# mirror, then the image booted under KVM with a seed, as swmtool vm
# runs it (its console a virtconsole, hvc0).  Opt-in, it needs the
# network and /dev/kvm: SWM_VM_IMAGE_LIVE=1.
#
# Not root, the build runs in a user namespace of its own, its root this
# user, its other ids the user's subordinate ones (/etc/subuid): the
# image's files owned as a root's build owns them.  The host's /etc and
# network are not touched: the image is under TMPDIR, qemu's network is
# user-mode, sshd reached by its hostfwd on 127.0.0.1.  The seed is
# qemu's vvfat of a directory, labelled SWMSEED: no mtools, no mount.
#
#   build     the four files, the sum good, the disk 0444
#   console   hvc0's getty; the seed's user logs in with its password
#   hostname  the seed's, on the console
#   doas      wheel's, the password asked, root's id
#   ssh       the seed's key, the seed's hostname over it
#   no pass   sshd refuses a password: publickey alone
#   no root   sshd refuses root, with the user's key
#   id        the seed's id stored, a machine-id
#   grow      a 20G overlay, as create makes one: the root grown to it
#   powerdown QMP system_powerdown, as swmtool vm stop sends it: acpid's
#             shutdown, qemu ended by itself in 30 s, the root clean
#
# usage: sh test_vm_image_void_live.sh <swmtool> <vm_seed> <qmp>

set -u

SWMTOOL="${1:?usage: test_vm_image_void_live.sh <swmtool> <vm_seed> <qmp>}"
VM_SEED="${2:?usage: test_vm_image_void_live.sh <swmtool> <vm_seed> <qmp>}"
QMP="${3:?usage: test_vm_image_void_live.sh <swmtool> <vm_seed> <qmp>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=10
DOWN_S=30
PW=seed-pw-1
QEMU=qemu-system-x86_64

[ "${SWM_VM_IMAGE_LIVE:-0}" = 1 ] || skip "SWM_VM_IMAGE_LIVE=1 not set"
[ -r /dev/kvm ] && [ -w /dev/kvm ] || skip "no /dev/kvm"
for _c in "$QEMU" qemu-img ssh ssh-keygen unshare debugfs; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done

W=$(mktemp -d "${TMPDIR:-/var/tmp}/vmimg.XXXXXX")
# 0755: the build range's root reaches its work dir beneath.
chmod 0755 "$W"
NS=
if [ "$(id -u)" != 0 ]; then
	_s=$(sed -n "s/^$(id -un):\([0-9]*\):\([0-9]*\)$/\1 \2/p" \
	    /etc/subuid | head -1)
	[ -n "$_s" ] || { rmdir "$W"; skip "no /etc/subuid range"; }
	set -- $_s
	_n=$(($2 < 65535 ? $2 : 65535))
	NS="unshare --map-root-user --map-users=$1,1,$_n \
	    --map-groups=$1,1,$_n"
fi
QPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null
	exec 3>&- 2>/dev/null
	$NS rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# wait_for <file> <pattern> <seconds>: the pattern in the file.
wait_for() {
	_i=0
	while [ $_i -lt "$3" ]; do
		grep -q "$2" "$1" 2>/dev/null && return 0
		sleep 1
		_i=$((_i + 1))
	done
	return 1
}

# The build.
$NS "$SWMTOOL" vm image build void --dir "$W/images" > "$W/build.out" 2>&1
IMG=$(ls "$W"/images/void-*.qcow2 2>/dev/null)
if [ -n "$IMG" ] && [ -f "${IMG%.qcow2}.yaml" ] &&
    [ -f "${IMG%.qcow2}.log" ] &&
    (cd "$W/images" &&
    sha256sum -c --quiet "$(basename "${IMG%.qcow2}").sha256") &&
    [ "$(stat -c %a "$IMG")" = 444 ]; then
	pass "build: qcow2, sha256, log, yaml; the disk 0444"
else
	fail "build" "$(tail -5 "$W/build.out")"
	IMG=
fi

if [ -z "$IMG" ]; then
	skip_note "no image to boot" 9
	tally_done
fi

# The seed: hostname, user, its key and password, no update, an id.
mkdir "$W/seed"
ssh-keygen -q -t ed25519 -N '' -f "$W/key" > /dev/null
echo vmimgtest > "$W/seed/hostname"
echo tester > "$W/seed/user"
cp "$W/key.pub" "$W/seed/authorized_keys"
"$VM_SEED" hash "$PW" > "$W/seed/passhash"
echo no > "$W/seed/update"
echo live-1 > "$W/seed/id"

# The disk as create makes it: an overlay on the image, 20G.
qemu-img create -q -f qcow2 -b "$IMG" -F qcow2 "$W/disk.qcow2" 20G
PORT=$((20000 + $$ % 20000))
# The seed as swmtool vm create makes it: FAT12, 1.44M, no table.
SEED="file=fat:ro:$W/seed,format=vvfat,floppy=on,fat-type=12"
mkfifo "$W/con.in" "$W/con.out"
"$QEMU" -machine q35,accel=kvm -cpu host -m 1G -smp 2 -display none \
    -drive "file=$W/disk.qcow2,if=virtio" \
    -drive "$SEED,label=SWMSEED,if=virtio" \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$PORT-:22" \
    -device virtio-net-pci,netdev=n0 -device virtio-rng-pci \
    -chardev "pipe,id=con,path=$W/con" -device virtio-serial \
    -qmp "unix:$W/qmp.sock,server=on,wait=off" \
    -device virtconsole,chardev=con > "$W/qemu.out" 2>&1 &
QPID=$!
cat "$W/con.out" > "$W/con.log" &
exec 3> "$W/con.in"

# The console: hvc0's getty, the seed's user and password.
if wait_for "$W/con.log" "login:" 120; then
	printf 'tester\n' >&3
	wait_for "$W/con.log" "Password:" 20 && printf '%s\n' "$PW" >&3
	if wait_for "$W/con.log" '\$ $' 20; then
		pass "console: hvc0's getty, the seed's password"
	else
		fail "console: no login" "$(tail -c 300 "$W/con.log")"
	fi
else
	fail "console: no getty on hvc0" "$(tail -c 300 "$W/con.log")"
fi

printf 'echo "HN=$(hostname)"\n' >&3
wait_for "$W/con.log" "^HN=vmimgtest" 20 &&
    pass "hostname: the seed's, on the console" ||
    fail "hostname" "$(tail -c 300 "$W/con.log")"

printf 'echo "DOAS=$(doas id -u)"\n' >&3
wait_for "$W/con.log" "doas.*password:" 20 && printf '%s\n' "$PW" >&3
wait_for "$W/con.log" "^DOAS=0" 20 &&
    pass "doas: wheel's, the seed's password asked" ||
    fail "doas" "$(tail -c 300 "$W/con.log")"

SSH="ssh -F /dev/null -p $PORT -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null -o BatchMode=yes -o ConnectTimeout=10
    -o IdentitiesOnly=yes"
_i=0
while [ $_i -lt 30 ]; do
	$SSH -i "$W/key" tester@127.0.0.1 hostname > "$W/ssh.out" \
	    2> "$W/ssh.err" && break
	sleep 2
	_i=$((_i + 1))
done
[ "$(cat "$W/ssh.out")" = vmimgtest ] &&
    pass "ssh: the seed's key, the seed's hostname" ||
    fail "ssh" "$(cat "$W/ssh.err")"

$SSH -o PubkeyAuthentication=no -o PasswordAuthentication=yes \
    tester@127.0.0.1 true > /dev/null 2> "$W/ssh.err"
grep -q "Permission denied (publickey)" "$W/ssh.err" &&
    pass "no pass: sshd takes publickey alone" ||
    fail "no pass" "$(cat "$W/ssh.err")"

$SSH -i "$W/key" root@127.0.0.1 true > /dev/null 2> "$W/ssh.err" &&
    fail "no root: root logged in" ||
    pass "no root: refused"

$SSH -i "$W/key" tester@127.0.0.1 \
    'cat /var/lib/swmseed/id; wc -c < /etc/machine-id' > "$W/ssh.out" \
    2> "$W/ssh.err"
[ "$(sed -n 1p "$W/ssh.out")" = live-1 ] &&
    [ "$(sed -n 2p "$W/ssh.out")" = 33 ] &&
    pass "id: the seed's stored, a machine-id" ||
    fail "id" "$(cat "$W/ssh.out" "$W/ssh.err")"

# The root grown: its df size near 20G, 60 s at most.
_i=0 _kb=0
while [ $_i -lt 30 ]; do
	_kb=$($SSH -i "$W/key" tester@127.0.0.1 "df -Pk /" 2>/dev/null |
	    awk 'NR == 2 { print $2 }')
	[ "${_kb:-0}" -gt 18000000 ] && break
	sleep 2
	_i=$((_i + 1))
done
[ "${_kb:-0}" -gt 18000000 ] &&
    pass "grow: the root to the 20G disk (${_kb}K)" ||
    fail "grow: ${_kb:-none}K" "$($SSH -i "$W/key" tester@127.0.0.1 \
    cat /var/log/swmseed.log 2>&1)"

# The power button, as swmtool vm stop presses it: acpid's shutdown, qemu
# gone by itself in DOWN_S (stop's own wait is 60 s), the root clean.
_t0=$(date +%s)
"$QMP" "$W/qmp.sock" powerdown > "$W/qmp.out" 2>&1
_i=0
while [ $_i -lt $((DOWN_S * 2)) ] && kill -0 "$QPID" 2>/dev/null; do
	sleep 0.5
	_i=$((_i + 1))
done
_dt=$(($(date +%s) - _t0))
if kill -0 "$QPID" 2>/dev/null; then
	fail "powerdown: qemu up after ${DOWN_S} s" \
	    "$(cat "$W/qmp.out"; tail -c 300 "$W/con.log")"
else
	wait "$QPID" 2>/dev/null
	QPID=
	qemu-img convert -O raw "$W/disk.qcow2" "$W/raw" 2>/dev/null
	_st=$(debugfs -R stats "$W/raw?offset=1048576" 2>/dev/null)
	rm -f "$W/raw"
	# acpid's shutdown -P its wall on hvc0; the journal let go: an
	# unmount, not a kill.
	grep -q "system is going down" "$W/con.log" &&
	    printf '%s\n' "$_st" | grep -q "^Filesystem state: *clean" &&
	    ! printf '%s\n' "$_st" | grep -q needs_recovery &&
	    pass "powerdown: acpid's, qemu gone in ${_dt} s, the root clean" ||
	    fail "powerdown: not clean (${_dt} s)" \
	    "$(tail -c 400 "$W/con.log"; printf '%s\n' "$_st" |
	    grep -E '^Filesystem (state|features)')"
fi

tally_done
