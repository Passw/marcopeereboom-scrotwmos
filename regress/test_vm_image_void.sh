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
# test_vm_image_void -- swmtool vm image build void offline, with real xbps
# from a local repo of the test's own: the VM's packages stand-ins (a
# kernel of two files, a base of passwd and the files the build must
# drop), the tools root's this host's grub-mkimage, its i386-pc
# modules and its libraries.  Then the image read back
# without a mount: qemu-img to raw, sfdisk, the MBR and the gap against
# GRUB's own, the ext4 at the partition's offset by debugfs.  Then the
# image's own swmseed run, as root of a user namespace of its own (its
# hostname its UTS namespace's), on a sandbox root with a seed
# directory: the seed's mount is the VM's, proved by
# test_vm_image_void_live.sh, for a vfat needs a block device and root.
#
# The build in a mount namespace of its own, a build range of the
# test's (scrotwmos-build at 100000) bound over /etc/subuid and
# /etc/subgid.  Not root: in a user namespace too, its ids from 100000
# this user's subordinate ones, which the build's own namespace maps;
# the seed's runs map this user's subordinate ids from 1.  The host's
# /etc is read, never written.
#
# usage: sh test_vm_image_void.sh <swmtool> <vm_seed>

set -u

SWMTOOL="${1:?usage: test_vm_image_void.sh <swmtool> <vm_seed>}"
VM_SEED="${2:?usage: test_vm_image_void.sh <swmtool> <vm_seed>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=31
GRUB=/usr/lib/grub/i386-pc
KVER=9.9.9_1

for _c in xbps-create xbps-rindex xbps-install sfdisk mke2fs debugfs \
    qemu-img grub-mkimage useradd usermod ssh-keygen unshare ldd; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done
[ -f "$GRUB/boot.img" ] || skip "no $GRUB"
ls /var/db/xbps/keys/*.plist > /dev/null 2>&1 || skip "no xbps keys"
[ -f /etc/subuid ] && [ -f /etc/subgid ] || skip "no /etc/subuid, subgid"

# sub FILE: this user's first range in FILE, "start count".
sub() {
	sed -n "s/^$(id -un):\([0-9]*\):\([0-9]*\)$/\1 \2/p" "$1" | head -1
}
W=$(mktemp -d "${TMPDIR:-/var/tmp}/vmimg.XXXXXX")
NS=
BNS="unshare --mount"
if [ "$(id -u)" != 0 ]; then
	_u=$(sub /etc/subuid) _g=$(sub /etc/subgid)
	[ -n "$_u" ] && [ -n "$_g" ] ||
	    { rmdir "$W"; skip "no /etc/subuid, subgid range"; }
	set -- $_u $_g
	[ "$2" -ge 65536 ] && [ "$4" -ge 65536 ] ||
	    { rmdir "$W"; skip "a subordinate range of under 65536 ids"; }
	NS="unshare --map-root-user --map-users=$1,1,65535 \
	    --map-groups=$3,1,65535"
	BNS="unshare --map-root-user --map-users=$1,100000,65536 \
	    --map-groups=$3,100000,65536 --mount"
fi
trap '$NS rm -rf "$W"' EXIT
# The range's root reaches the images dir and the repo as any other.
chmod 755 "$W"
echo scrotwmos-build:100000:65536 > "$W/subuid"
cp "$W/subuid" "$W/subgid"
# build: swmtool vm image build void, the test's range over the host's.
build() {
	$BNS sh -c 'mount --bind "$1/subuid" /etc/subuid &&
	    mount --bind "$1/subgid" /etc/subgid && shift && exec "$@"' sh \
	    "$W" "$SWMTOOL" vm image build void --repo "$W/repo" --dir "$I"
}
trap 'exit 1' INT TERM HUP

# pkg <name> [<dir>]: a package of dir (none: of nothing) into the repo.
pkg() {
	_d=${2:-$W/d/$1}
	mkdir -p "$_d" "$W/repo"
	(cd "$W/repo" && xbps-create -q -A noarch -n "$1-1.0_1" -s "t $1" \
	    "$_d") > /dev/null || fail "xbps-create $1"
}
# put <dir> <file>: file copied into dir at its own path.
put() {
	mkdir -p "$1$(dirname "$2")" && cp -L "$2" "$1$2"
}

# The VM's: base-minimal with a passwd, a host key, a machine-id and a
# VT getty the build must drop, and runit-void's stage 2, Void's own
# (the build checks it runs rc.local before runsvdir); linux a
# kernel and an initramfs.
B=$W/d/base-minimal
mkdir -p "$B/etc/ssh" "$B/etc/runit/runsvdir/default" "$B/home"
printf 'root:x:0:0:root:/root:/bin/sh\n' > "$B/etc/passwd"
printf 'root::20000:0:99999:7:::\n' > "$B/etc/shadow"
printf 'root:x:0:\nwheel:x:4:\n' > "$B/etc/group"
echo key > "$B/etc/ssh/ssh_host_ed25519_key"
echo 0123456789abcdef0123456789abcdef > "$B/etc/machine-id"
ln -s /etc/sv/agetty-tty1 "$B/etc/runit/runsvdir/default/agetty-tty1"
cat > "$B/etc/runit/2" <<'EOF'
#!/bin/sh
# vim: set ts=4 sw=4 et:

PATH=/usr/bin:/usr/sbin

runlevel=default
for arg in $(cat /proc/cmdline); do
    if [ -d /etc/runit/runsvdir/"$arg" ]; then
        echo "Runlevel detected: '$arg' (via kernel cmdline)"
        runlevel="$arg"
    fi
done

[ -x /etc/rc.local ] && /etc/rc.local

runsvchdir "${runlevel}"
mkdir -p /run/runit/runsvdir
ln -s /etc/runit/runsvdir/current /run/runit/runsvdir/current

exec env - PATH=$PATH \
    runsvdir -P /run/runit/runsvdir/current 'log: ...'
EOF
mkdir -p "$W/d/linux/boot"
echo kernel > "$W/d/linux/boot/vmlinuz-$KVER"
echo initrd > "$W/d/linux/boot/initramfs-$KVER.img"
# openssh's client, as Void's has it: the image's ssh_config is filled for it.
mkdir -p "$W/d/openssh/usr/bin"
: > "$W/d/openssh/usr/bin/ssh"
for _p in base-minimal linux openssh dhcpcd opendoas openntpd \
    e2fsprogs acpid iproute2; do
	pkg "$_p"
done
# The tools': grub-mkimage and its modules; base-files its libraries
# and loader in usr/lib, linked from lib and lib64 as Void's.
mkdir -p "$W/d/grub/usr/bin" "$W/d/base-files/usr/lib"
cp "$(command -v grub-mkimage)" "$W/d/grub/usr/bin/grub-mkimage"
for _f in "$GRUB"/*.mod "$GRUB"/*.img "$GRUB"/*.lst; do
	put "$W/d/grub" "$_f"
done
ldd "$W/d/grub/usr/bin/grub-mkimage" |
    sed -n 's/^[[:space:]]*\([^ ]*\) => \(\/[^ ]*\) .*/\1 \2/p' | sort -u |
    while read -r _n _p; do
	cp -L "$_p" "$W/d/base-files/usr/lib/${_n##*/}"
done
ln -s usr/lib "$W/d/base-files/lib"
ln -s usr/lib "$W/d/base-files/lib64"
ln -s lib "$W/d/base-files/usr/lib64"
for _p in base-files grub; do
	pkg "$_p"
done
xbps-rindex -a "$W"/repo/*.xbps > /dev/null 2>&1 || fail "xbps-rindex"

# The build.
I=$W/images
build > "$W/build.out" 2>&1
_rc=$?
IMG=$(ls "$I"/void-*.qcow2 2>/dev/null)
N=$(basename "${IMG%.qcow2}" 2>/dev/null)
[ $_rc = 0 ] && [ -n "$IMG" ] && [ -f "$I/$N.log" ] &&
    grep -q "^Converting disk... done." "$W/build.out" &&
    grep -q "^Writing $N.qcow2... " "$W/build.out" &&
    pass "build: done, its steps said" ||
    fail "build: $_rc" "$(tail -5 "$W/build.out"; tail -5 "$I"/*.log)"
case $N in void-[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9])
	[ "$(stat -c %a "$IMG")" = 444 ] &&
	    pass "the disk: void-<date>.qcow2, 0444" ||
	    fail "the disk's mode" ;;
*)	fail "the disk's name: $N" ;;
esac
(cd "$I" && sha256sum -c --quiet "$N.sha256") > /dev/null 2>&1 &&
    [ "$(stat -c %a "$I/$N.sha256")" = 444 ] &&
    [ "$(stat -c %a "$I/$N.log")" = 444 ] &&
    pass "sha256: the disk's; it and the log 0444" || fail "sha256"
grep -qx "  - virtio-rng-pci" "$I/$N.yaml" &&
    ! grep -Eq "^(machine|cpu|m|smp|display|drive|netdev|bios):" \
    "$I/$N.yaml" && [ "$(stat -c %a "$I/$N.yaml")" = 444 ] &&
    pass "yaml: the OS's alone, none of create's keys" ||
    fail "yaml" "$(cat "$I/$N.yaml")"
[ "$(qemu-img info "$IMG" 2>/dev/null |
    sed -n 's/^file format: //p')" = qcow2 ] &&
    [ "$(du -k "$IMG" | cut -f1)" -lt 65536 ] &&
    pass "qcow2, sparse: an 8G disk in little" || fail "qcow2"
[ -z "$(ls -d "$I/.$N".* 2>/dev/null)" ] && pass "no build left" ||
    fail "build left"

# The disk read back: raw, its table, the MBR, the gap, the ext4.
qemu-img convert -O raw "$IMG" "$W/raw" 2>/dev/null
sfdisk -d "$W/raw" 2>/dev/null | grep -q \
    "start= *2048, size= *16775168, type=83, bootable" &&
    [ "$(stat -c %s "$W/raw")" = 8589934592 ] &&
    pass "table: MBR, one partition at 1 MiB, bootable" ||
    fail "table" "$(sfdisk -d "$W/raw")"
cmp -s -n 440 "$W/raw" "$GRUB/boot.img" &&
    [ "$(od -An -tx1 -j510 -N2 "$W/raw" | tr -d ' ')" = 55aa ] &&
    pass "MBR: boot.img's code, the table's signature" || fail "MBR"
grub-mkimage -O i386-pc -o "$W/core.img" -p '(,msdos1)/boot/grub' \
    biosdisk part_msdos ext2 normal linux 2>/dev/null
_cs=$(stat -c %s "$W/core.img")
cmp -s -n "$_cs" -i 512:0 "$W/raw" "$W/core.img" &&
    pass "gap: GRUB's core from sector 1" || fail "gap"
FS="$W/raw?offset=1048576"
dbg() { debugfs -R "$1" "$FS" 2>/dev/null; }
_u=$(debugfs -R stats "$FS" 2>/dev/null |
    sed -n 's/^Filesystem UUID: *//p')
_lab=$(debugfs -R stats "$FS" 2>/dev/null |
    sed -n 's/^Filesystem volume name: *//p')
[ "$_lab" = void ] && [ -n "$_u" ] &&
    dbg "cat /etc/fstab" | grep -q "^UUID=$_u / ext4 " &&
    dbg "cat /boot/grub/grub.cfg" | grep -q \
    "linux /boot/vmlinuz root=UUID=$_u ro .*console=hvc0" &&
    pass "ext4 at 1 MiB: void, its UUID in fstab and GRUB's" ||
    fail "ext4" "$(dbg 'cat /boot/grub/grub.cfg')"
dbg "stat /boot/vmlinuz" | grep -q "link dest: \"vmlinuz-$KVER\"" &&
    dbg "stat /boot/initramfs.img" |
    grep -q "link dest: \"initramfs-$KVER.img\"" &&
    dbg "cat /etc/kernel.d/post-install/60-swm-boot" |
    grep -q 'ln -sfn "vmlinuz-$2" boot/vmlinuz' &&
    pass "kernel: linked, and a hook for the next" || fail "kernel links"
_sv=$(dbg "ls /etc/runit/runsvdir/default" | tr -s ' \t' '\n' |
    grep -v '^$' |
    grep -v '^[0-9(]' | grep -v '^\.' | sort | tr '\n' ' ')
[ "$_sv" = "acpid agetty-hvc0 dhcpcd openntpd sshd swmseed " ] &&
    pass "services: acpid, hvc0's getty, dhcpcd, ntpd, sshd, swmseed" ||
    fail "services: $_sv"
dbg "stat /etc/runit/runsvdir/default/acpid" |
    grep -q 'link dest: "/etc/sv/acpid"' &&
    dbg "ls /var/db/xbps" | tr -s ' \t' '\n' | grep '^pkgdb' |
    while read -r _db; do dbg "cat /var/db/xbps/$_db"; done |
    grep -q "<string>acpid-" &&
    pass "acpid: installed, its service linked (the power button)" ||
    fail "acpid" "$(dbg 'stat /etc/runit/runsvdir/default/acpid')"
dbg "ls /var/db/xbps" | tr -s ' \t' '\n' | grep '^pkgdb' |
    while read -r _db; do dbg "cat /var/db/xbps/$_db"; done |
    grep -q "<string>iproute2-" &&
    pass "iproute2: installed (runit-void's lo up)" || fail "iproute2"
! dbg "ls /etc/ssh" | grep -q ssh_host_ &&
    ! dbg "ls /etc" | grep -q machine-id &&
    dbg "cat /etc/shadow" | grep -q '^root:!:' &&
    pass "no host keys, no machine-id, root locked" ||
    fail "dropped" "$(dbg 'cat /etc/shadow')"
dbg "cat /etc/doas.conf" | grep -qx "permit persist :wheel" &&
    dbg "cat /etc/ssh/sshd_config.d/10-swm-vm.conf" > "$W/sshd" &&
    grep -qx "PermitRootLogin no" "$W/sshd" &&
    grep -qx "PasswordAuthentication no" "$W/sshd" &&
    grep -qx "AuthenticationMethods publickey" "$W/sshd" &&
    grep -qxF "HostKey /etc/ssh/ssh_host_ed25519_key" "$W/sshd" &&
    grep -qxF "PubkeyAcceptedAlgorithms -*rsa*" "$W/sshd" &&
    grep -q "^KexAlgorithms sntrup761x25519-sha512," "$W/sshd" &&
    pass "doas: wheel's, its password; sshd: keys alone, no RSA" ||
    fail "doas, sshd"
dbg "cat /etc/sv/sshd/run" > "$W/sshd-run" &&
    grep -q 'ssh-keygen -q -t ed25519' "$W/sshd-run" &&
    ! grep -q 'ssh-keygen -A' "$W/sshd-run" &&
    dbg "cat /etc/xbps.d/10-swm-sshd.conf" |
    grep -qx 'preserve=/etc/sv/sshd/run' &&
    pass "sshd's run: the host key Ed25519 alone, kept through updates" ||
    fail "sshd's run" "$(cat "$W/sshd-run")"
dbg "cat /etc/ssh/ssh_config.d/10-scrotwmos.conf" > "$W/ssh" &&
    grep -qxF 'HostKeyAlgorithms -*rsa*' "$W/ssh" &&
    grep -q '^KexAlgorithms sntrup761x25519-sha512,' "$W/ssh" &&
    [ "$(dbg "cat /etc/ssh/ssh_config" | head -1)" = \
    'Include /etc/ssh/ssh_config.d/*.conf' ] &&
    pass "ssh: no RSA, its file included first in ssh_config" ||
    fail "ssh: no RSA" "$(dbg "cat /etc/ssh/ssh_config" | head -3)"
# The seed by rc.local, which the image's stage 2 runs before
# runsvdir: sshd and dhcpcd as runit starts them, no sshd conf; no
# loop in any script of the image's, swmseed's grow, dhcpcd's conf,
# its exit hook.
for _f in /etc/rc.local /etc/sv/swmseed/run /etc/sv/dhcpcd/conf \
    /etc/dhcpcd.exit-hook; do
	dbg "cat $_f"
done > "$W/scripts"
dbg "stat /etc/rc.local" | grep -q "Mode:  0755" &&
    dbg "cat /etc/rc.local" | grep -q "blkid -L SWMSEED" &&
    dbg "cat /etc/sv/swmseed/run" | grep -q "resize2fs" &&
    dbg "cat /etc/runit/2" | awk '/^\[ -x \/etc\/rc.local \]/ { r = NR }
    /runsvdir -P/ { s = NR } END { exit !(r && s && r < s) }' &&
    [ -z "$(dbg 'cat /etc/sv/sshd/conf')" ] &&
    [ "$(grep -c . "$W/scripts")" -gt 100 ] &&
    ! grep -Eqw 'while|until|sleep|sv' "$W/scripts" &&
    pass "rc.local: the seed, stage 2's before runsvdir; no loop" ||
    fail "rc.local" "$(dbg 'stat /etc/rc.local';
    grep -Ew 'while|until|sleep|sv' "$W/scripts")"
dbg "stat /etc/passwd" | grep -Eq "User: +0 +Group: +0 " &&
    dbg "stat /boot/grub/grub.cfg" | grep -Eq "User: +0 +Group: +0 " &&
    pass "owners: root, as the build's namespace saw them" ||
    fail "owners" "$(dbg 'stat /etc/passwd')"
build > "$W/again.out" 2>&1 && fail "a second build the same day" ||
    { grep -q "there; new version is new name" "$W/again.out" &&
    pass "a second the same day: refused" ||
    fail "again" "$(cat "$W/again.out")"; }

# The image's rc.local, the seed, on a sandbox root as runit's stage 2
# runs it, then runsvdir: its fakes for blkid (no seed disk),
# xbps-install (its words) and runsvdir (the host keys and dhcpcd's
# conf there when it starts).  The exit hook as dhcpcd-run-hooks
# sources it.
dbg "cat /etc/rc.local" > "$W/swmseed"
dbg "cat /etc/dhcpcd.exit-hook" > "$W/hook"
S=$W/s
mkdir -p "$S/etc/ssh" "$S/etc/skel" "$S/home" "$S/var/log" \
    "$S/var/lib" "$W/bin" "$W/seed"
printf 'root:x:0:0:root:/root:/bin/sh\nsshd:x:22:22::/var/empty:/bin/false\n' \
    > "$S/etc/passwd"
printf 'root:!:20000::::::\nsshd:!:20000::::::\n' > "$S/etc/shadow"
printf 'root:x:0:\nwheel:x:4:\nsshd:x:22:\n' > "$S/etc/group"
printf 'root:::\nwheel:::\nsshd:::\n' > "$S/etc/gshadow"
printf '#!/bin/sh\nexit 2\n' > "$W/bin/blkid"
printf '#!/bin/sh\necho "$*" >> %s/xbps.args\n' "$W" > "$W/bin/xbps-install"
cat > "$W/bin/runsvdir" <<EOF
#!/bin/sh
_s=runsvdir
[ -e "$S/etc/ssh/ssh_host_ed25519_key" ] && _s="\$_s keys"
[ -e "$S/run/dhcpcd.conf" ] && _s="\$_s conf"
echo "\$_s" > "$W/sv.args"
EOF
chmod 755 "$W/bin/blkid" "$W/bin/xbps-install" "$W/bin/runsvdir"
PW_HASH=$("$VM_SEED" hash seed-pw)
ssh-keygen -q -t ed25519 -N '' -f "$W/key" > /dev/null

# seed_run [<seed dir>]: one boot, its hostname after in $W/hn.
seed_run() {
	rm -f "$W/sv.args"
	$NS unshare -u env PATH="$W/bin:$PATH" SWMSEED_ROOT="$S" \
	    SWMSEED_RUN="$S/run" SWMSEED_NET="$W/net" ${1:+SWMSEED_DIR="$1"} \
	    sh -c 'sh "$1"; runsvdir; hostname' sh \
	    "$W/swmseed" > "$W/hn" 2>&1
}
# hook_run <reason> [<routers>]: the exit hook, its background job
# waited for here alone.
hook_run() {
	$NS env PATH="$W/bin:$PATH" SWMSEED_ROOT="$S" SWMSEED_RUN="$S/run" \
	    reason="$1" new_routers="${2:-}" sh -c '. "$1"; wait' sh \
	    "$W/hook" > /dev/null 2>&1
}
field() { grep "^$1:" "$S/etc/$2" | cut -d: -f"$3"; }

# No seed: the box boots, a machine-id, no user; runsvdir after.
seed_run
grep -q "swmseed: no seed" "$S/var/log/swmseed.log" &&
    grep -Eqx '[0-9a-f]{32}' "$S/etc/machine-id" &&
    [ "$(wc -l < "$S/etc/passwd")" = 2 ] &&
    [ "$(cat "$W/sv.args")" = runsvdir ] &&
    pass "no seed: a machine-id, no user; runsvdir after" ||
    fail "no seed" "$(cat "$S/var/log/swmseed.log" "$W/sv.args")"

# The seed whole.
echo vmseed > "$W/seed/hostname"
echo alice > "$W/seed/user"
cp "$W/key.pub" "$W/seed/authorized_keys"
printf '%s\r\n' "$PW_HASH" > "$W/seed/passhash"
echo no > "$W/seed/update"
echo one > "$W/seed/id"
seed_run "$W/seed"
_uid=$(field alice passwd 3)
_s=$S/home/alice/.ssh
[ "$(cat "$W/hn")" = vmseed ] && [ "$(cat "$S/etc/hostname")" = vmseed ] &&
    [ "${_uid:-0}" -ge 1000 ] &&
    grep -q "^wheel:.*alice" "$S/etc/group" &&
    [ "$(field alice shadow 2)" = "$PW_HASH" ] &&
    $NS cmp -s "$W/key.pub" "$_s/authorized_keys" &&
    [ "$($NS stat -c %a "$_s")" = 700 ] &&
    [ "$($NS stat -c %a "$_s/authorized_keys")" = 600 ] &&
    [ "$($NS stat -c %u "$_s/authorized_keys")" = "$_uid" ] &&
    [ "$(cat "$S/var/lib/swmseed/id")" = one ] &&
    ls "$S"/etc/ssh/ssh_host_ed25519_key > /dev/null 2>&1 &&
    [ "$(cat "$W/sv.args")" = "runsvdir keys" ] &&
    [ ! -e "$W/xbps.args" ] &&
    pass "seed: hostname, user in wheel, keys, host keys; runsvdir after" ||
    fail "seed" "$(cat "$S/var/log/swmseed.log" "$W/hn")"

# The same id again: the same host keys and machine-id.
cp "$S/etc/ssh/ssh_host_ed25519_key.pub" "$W/hk1"
cp "$S/etc/machine-id" "$W/mid1"
seed_run "$W/seed"
cmp -s "$W/hk1" "$S/etc/ssh/ssh_host_ed25519_key.pub" &&
    cmp -s "$W/mid1" "$S/etc/machine-id" &&
    pass "the same id: host keys and machine-id kept" ||
    fail "same id"
echo two > "$W/seed/id"
echo boot > "$W/seed/update"
rm "$W/seed/passhash"
seed_run "$W/seed"
! cmp -s "$W/hk1" "$S/etc/ssh/ssh_host_ed25519_key.pub" &&
    ! cmp -s "$W/mid1" "$S/etc/machine-id" &&
    [ "$(cat "$S/var/lib/swmseed/id")" = two ] &&
    [ "$(field alice shadow 2)" = '*' ] &&
    [ -e "$S/run/update" ] && [ ! -e "$W/xbps.args" ] &&
    grep -q "swmseed: update: on the first route" "$S/var/log/swmseed.log" &&
    pass "a new id: new keys, machine-id; no passhash: none; update said" ||
    fail "new id" "$(cat "$W/xbps.args" 2>/dev/null; field alice shadow 2)"

# update=boot: the exit hook's, once, on the first static address
# with a router (a bridge NIC alone: dhcpcd's STATIC, its
# new_routers the static routers), or the first lease with one; not
# on one with none, nor on an expiry.
hook_run EXPIRE 10.0.2.2
hook_run BOUND
[ ! -e "$W/xbps.args" ] && hook_run STATIC 10.83.87.1 &&
    hook_run BOUND 10.0.2.2 && hook_run REBOOT 10.0.2.2 &&
    [ "$(cat "$W/xbps.args" 2>/dev/null)" = "-Syu xbps
-yu" ] && grep -q "swmseed: update: done" "$S/var/log/swmseed.log" &&
    rm -r "$S/run/updating" "$W/xbps.args" &&
    hook_run BOUND 10.0.2.2 && hook_run STATIC 10.83.87.1 &&
    [ "$(cat "$W/xbps.args" 2>/dev/null)" = "-Syu xbps
-yu" ] && grep -q "swmseed: update: done" "$S/var/log/swmseed.log" &&
    pass "update: the hook's, once, on the first static or lease route" ||
    fail "update" "$(cat "$W/xbps.args" 2>/dev/null
    tail -3 "$S/var/log/swmseed.log")"

# Refused: a system account, a hostname not one; update=no.
echo vmseed > "$S/etc/hostname"
echo root > "$W/seed/user"
echo 'bad host' > "$W/seed/hostname"
echo '$6$x$y' > "$W/seed/passhash"
echo no > "$W/seed/update"
cp "$S/etc/shadow" "$W/shadow1"
seed_run "$W/seed"
cmp -s "$W/shadow1" "$S/etc/shadow" &&
    [ "$(cat "$S/etc/hostname")" = vmseed ] &&
    grep -q "user root: a system account, refused" \
    "$S/var/log/swmseed.log" &&
    grep -q "hostname bad host: refused" "$S/var/log/swmseed.log" &&
    [ ! -e "$S/run/update" ] &&
    pass "refused: root, a bad hostname; no update" ||
    fail "refused" "$(tail -5 "$S/var/log/swmseed.log")"

# A NIC on a bridge, eth1 by its MAC: dhcpcd's conf, the image's lines,
# then its static ones; there before runsvdir starts dhcpcd.
mkdir -p "$W/net/eth0" "$W/net/eth1"
echo 52:54:00:aa:bb:01 > "$W/net/eth0/address"
echo 52:54:00:aa:bb:02 > "$W/net/eth1/address"
printf 'hostname\n' > "$S/etc/dhcpcd.conf"
printf 52:54:00:aa:bb:02 > "$W/seed/nat_mac"
printf 10.83.87.5/24 > "$W/seed/nat_addr"
printf 10.83.87.1 > "$W/seed/nat_gw"
printf 192.168.1.1 > "$W/seed/nat_dns"
printf 'hostname\n\ninterface eth1\nmetric 2000\nstatic ip_address=10.83.87.5/24\nstatic routers=10.83.87.1\nstatic domain_name_servers=192.168.1.1\n' \
    > "$W/dhcpcd.want"
seed_run "$W/seed"
cmp -s "$W/dhcpcd.want" "$S/run/dhcpcd.conf" &&
    [ "$(cat "$W/sv.args")" = "runsvdir keys conf" ] &&
    dbg "cat /etc/sv/dhcpcd/conf" | grep -q -- '-f /run/swmseed/dhcpcd.conf' &&
    pass "nat: eth1 static by dhcpcd's conf; runsvdir after it" ||
    fail "nat" "$(cat "$S/run/dhcpcd.conf" "$S/var/log/swmseed.log")"
printf 52:54:00:aa:bb > "$W/seed/nat_mac"
seed_run "$W/seed"
[ ! -e "$S/run/dhcpcd.conf" ] &&
    grep -q "swmseed: nat: refused" "$S/var/log/swmseed.log" &&
    pass "nat: a short MAC refused, no conf" ||
    fail "nat: short MAC" "$(tail -3 "$S/var/log/swmseed.log")"
printf 52:54:00:aa:bb:02 > "$W/seed/nat_mac"
printf 10.83.86.5/24 > "$W/seed/nat_addr"
printf 10.83.86.1 > "$W/seed/nat_gw"
printf 10.83.86.1 > "$W/seed/nat_dns"
printf 52:54:00:aa:bb:01 > "$W/seed/nat1_mac"
printf 10.83.85.5/24 > "$W/seed/nat1_addr"
printf 'hostname\n\ninterface eth1\nmetric 2000\nstatic ip_address=10.83.86.5/24\nstatic routers=10.83.86.1\nstatic domain_name_servers=10.83.86.1\n\ninterface eth0\nmetric 2000\nstatic ip_address=10.83.85.5/24\nnogateway\n' \
    > "$W/dhcpcd.want"
seed_run "$W/seed"
cmp -s "$W/dhcpcd.want" "$S/run/dhcpcd.conf" &&
    pass "nat: two NICs, vmguest0's route, vmisolated0's none" ||
    fail "nat: two NICs" "$(cat "$S/run/dhcpcd.conf" "$S/var/log/swmseed.log")"
rm -f "$W/seed/nat1_mac" "$W/seed/nat1_addr"
printf 52:54:00:aa:bb > "$W/seed/nat_mac"
printf 10.83.87.5/24 > "$W/seed/nat_addr"
printf 10.83.87.1 > "$W/seed/nat_gw"
printf 192.168.1.1 > "$W/seed/nat_dns"

# A seed disk that hangs: blkid, then mount, each read of it cut by its
# bound (a FIFO no one writes); no seed, said, and runsvdir after.
mkfifo "$W/hang"
printf '#!/bin/sh\nexec cat %s/hang\n' "$W" > "$W/bin/blkid"
seed_run
grep -q "swmseed: blkid: timed out" "$S/var/log/swmseed.log" &&
    grep -A1 "blkid: timed out" "$S/var/log/swmseed.log" |
    grep -q "swmseed: no seed" &&
    grep -q "^runsvdir" "$W/sv.args" && _b=yes
printf '#!/bin/sh\necho /dev/vdz\n' > "$W/bin/blkid"
printf '#!/bin/sh\nexec cat %s/hang\n' "$W" > "$W/bin/mount"
chmod 755 "$W/bin/mount"
seed_run
[ "${_b:-}" = yes ] &&
    grep -q "swmseed: /dev/vdz: not mounted" "$S/var/log/swmseed.log" &&
    grep -q "^runsvdir" "$W/sv.args" &&
    pass "a seed disk that hangs: blkid, mount cut, no seed; boot goes on" ||
    fail "hang" "$(tail -5 "$S/var/log/swmseed.log")"

tally_done
