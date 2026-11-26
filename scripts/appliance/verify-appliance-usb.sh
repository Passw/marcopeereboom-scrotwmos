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
# verify-appliance-usb.sh -- boot the M7 appliance USB image (or, DISK_BUS=nvme,
# the disk the install proof laid down) in qemu as ONE disk, exactly what
# gets dd'd to the stick, once per slot.  The disk is a USB stick on xHCI
# (qemu_console --usb-disk), not virtio: on metal the kernel finds the stick
# only after USB enumeration and usb-storage's settle, and a virtio disk,
# there at once, hid that the dom0 looked for swmdata before it existed.
# Each boot proves the whole
# chain for that slot:
#   swmstub: username + password -> unwrap that world's master -> decrypt +
#     verify the UKI named for that username -> open the world's sealed disk
#     key -> the handoff, served to the kernel as an appended initrd; the
#     kernel loads it, and the monitor consumes it with no read, zero or
#     unlink failure;
#   the world config is the slot's own: the config the stub opened and
#     served over the one UKI names the slot's own root image, which the
#     monitor maps (so marco and marcob, one master, boot different
#     configs -- D2); each root's name is random, read off the slot's own
#     sealed config (keys_open_disk -c), no two alike;
#   dom0 monitor: opens the LUKS2 swmdata (FDE) with the disk key, then the
#     slot's own root image with keys_data_key(master, <root>), the name
#     its config gives, which the monitor's log names -- and the world's
#     home with its own key: marco and marcob hold one master's home key;
#   the network (qemu_console --net --nic e1000e: 10.0.2.15/24, router
#     10.0.2.2): on A/B and the decoy the net VM is given qemu's NIC
#     whole (the TEST release's row), the install's record of its "no
#     ROM image" approved, and takes the lease; the session is on the
#     switch (the net VM drops its on-link 10.0.2.0/24, so the reach is
#     check-vm-switch's to prove: the first slot's MOD+Shift+F10 probe,
#     read back off the home, need only have run); rescue says it has no
#     network (the dom0 drives no PCI NIC);
#   the session launches from the decrypted image -- a container, or for the
#     decoy a VM whose disk is the mapped image, booted on the packaged
#     guest-std blob the launcher verified, its guest answering the bus;
#     foot + gvim spawn;
#   a home's points: the monitor takes one as the home maps, or finds
#     this hour's there (the first slot); every points line is a point
#     taken, an unchanged home or this hour's there, and the decoy, its
#     home in its VM's image, has none (points_why); after the power
#     button, the point read back off the store opens under the home key,
#     read-only, and holds the home before the session's probes
#     (point_open_why);
#   the lock screen: lock, a wrong password is denied, the slot password
#     is granted, and the screen changes each time (shots compared);
#   the IOMMU: each boot runs behind an Intel vIOMMU (qemu_console
#     --viommu), and the dom0 kernel shows VT-d on, the default domain
#     translated and strict, interrupts remapped, no DMA fault
#     (iommu_check.sh).  The decoy's VM emulates its devices in dom0
#     userspace, so none of its DMA reaches the IOMMU; nothing is claimed
#     for it.
#   F9 (the first slot): a second GPU beside the display GPU (qemu_console
#     --gpu2: a bochs-display on a root port of its own, the console on
#     virtio-vga, which OVMF's framebuffer and so the dom0 take as the
#     display GPU) is held, MOD+F9 draws its GPU part, and every row the
#     monitor says for a GPU is doc/gpu.md's (gpu_f9_why).
#   the share (ab only): its monitor mounts it once, and no other world's
#     mounts one; vm3, an ab session not put in it, is given no route to
#     it (no share on its VM's command line, no virtio-fs device); on the
#     first slot ab's three sessions in it -- its own container, /share
#     bound in, and two VMs, vm1 and vm2, /share over virtio-fs (FUSE) --
#     each write and read /share (MOD+Shift+F8), read back off the home:
#     root's, group 510000 named share, 3770, every owner by its session's
#     name, a file of each the group's, the others' read and appended to,
#     and one its own, the others denied.  Three VMs beside the container
#     and the net VM: the dom0 has 6 GiB.
# Before the boots, each world's kernel store (one a world, named by its
# master, KEYS_BLOB_KERNELS), opened off swmdata with keys_data_key of that
# name (read-boot-log.sh READ_KERNELS=1), holds the kernel index and its
# signature of the media the disk was installed from: each the sha256 its
# signed manifest names (MEDIA.manifest), TEST keys or real.
# Then one negative boot: a world's username with another world's password
# must fail at the stub ("unlock failed").
#
# The first slot ends with the power button, and the boot log (boot_log = 1)
# is read back off the image's swmdata (read-boot-log.sh, via sudo -n).
# Before that, after the lock leg, all its guest RAM is dumped to /var/tmp
# and scanned for the handoff's secrets (handoff_check.sh ram_why), then
# the dump is deleted: no payload, one master, one disk key (dm-crypt's).
#
# Run as the USER; the image is the user's.  The log read-back and the copy
# of the ESP's keys.wrap and disk-key blobs (ciphertext, for the RAM scan)
# need sudo -n.
#
# usage: sh verify-appliance-usb.sh [image] [outdir] [stage]
#   stage: one part alone, as make install-proof runs them, each a target
#          (mk/proof.mk), in order, each on the disk the one before
#          left: disk (the home keys, the roots, the kernel stores, read
#          off the disk), then each slot's world by its name (marco,
#          marcob, decoy, rescue), then crossed (a name with another's
#          password).  None: all of them.
#   env: SWM_WPASS1..4  the slot passwords (marco marcob decoy rescue),
#                       [a-z0-9] only (the lock leg types them), 1+ chars
#        DISK_BUS       usb (default: the stick) or nvme (a disk the
#                       installer laid down, booted as it is on metal)
#        MEDIA          the media the disk was installed from (default
#                       build/install-media.img): its manifest names the
#                       kernel index every world's store holds
#        OTHER_DISK     another install's disk, attached from power-on
#                       beside the stick (a virtio disk, there before
#                       USB is): each boot must take the stick's
#                       swmdata, on the disk the stub booted from, and
#                       name that disk's as not taken
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
IMG=${1:-$BUILD/appliance-usb-m7.img}
OUTDIR=${2:-/var/tmp/swmiso/shots/usb-m7}
STAGE=${3:-all}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
DRIVER="$BUILD/regress/qemu_console"
SCAN="$BUILD/regress/handoff_scan"
PPM="$BUILD/regress/ppm_region"
# ab's sessions in its share, uid:name, as the install proof plans
# them: its own and vm1 and vm2 (vm3 is not in it); the probes name their
# files by uid.  The list a VM in it is told (swm_share_peers=).
SHARED="500001:ab 500002:vm1 500003:vm2"
SHARE_GID=510000	# APPLIANCE_SHARE_GID
PEERS=$(echo "$SHARED" | awk '{ for (i = 1; i <= NF; i++) {
	split($i, p, ":")
	printf "%s%s:%s", (i > 1 ? "," : ""), p[2], p[1] } }')
# username:session:isolation -- as the install proof
# plans them and the installer lays them down.
SLOTS=${SLOTS:-marco:ab:container marcob:ab:container decoy:decoy:vm rescue:rescue:container}
case " all disk crossed $(for _s in $SLOTS; do printf "%s " "${_s%%:*}"; done)" in
*" $STAGE "*) ;;
*)	echo "verify-appliance-usb: no stage $STAGE" >&2; exit 2 ;;
esac
# A world's stage in two: PHASE=boot boots it and keeps what the checks
# read (its log, its shots, its RAM, the disk it left, the boot's code and
# start in <world>.boot); PHASE=check reads them.  all, both.
case ${PHASE:=all} in
all | boot | check) ;;
*)	echo "verify-appliance-usb: PHASE '$PHASE': all, boot or check" >&2
	exit 2 ;;
esac
# qemu's NIC (qemu_console --net --nic e1000e): no ROM image, behind a
# root port of its own at the slot the install saw it in
# (the install proof), so the install's record of it holds; the TEST
# release gives it whole (gpu.c's test row).
NICADDR=0000:01:00.0
OPEN="$BUILD/regress/keys_open_disk"
# The media's manifest: the kernel index every world's store holds.
KMAN=${MEDIA:-$BUILD/install-media.img}.manifest
export LD_PRELOAD=

[ "$(id -u)" -ne 0 ] || { echo "verify-appliance-usb: run as the user" >&2; exit 1; }
case ${DISK_BUS:=usb} in
usb | nvme) ;;
*)	echo "verify-appliance-usb: DISK_BUS '$DISK_BUS': usb or nvme" >&2
	exit 1 ;;
esac
for f in "$IMG" "$DRIVER" "$SCAN" "$PPM" "$OPEN" "$KMAN" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || { echo "verify-appliance-usb: missing $f" >&2; exit 1; }
done
OTHER_DISK=${OTHER_DISK:-}
[ -z "$OTHER_DISK" ] || [ -f "$OTHER_DISK" ] ||
    { echo "verify-appliance-usb: no OTHER_DISK $OTHER_DISK" >&2; exit 1; }
# The ESP's partition GUID: the stub names it to the dom0 as its boot
# partition, as the kernel spells PARTUUID= (lower case).
ESP_GUID=$(sfdisk --part-uuid "$IMG" 1 2>/dev/null | tr A-F a-f)
[ -n "$ESP_GUID" ] ||
    { echo "verify-appliance-usb: no GPT partition 1 on $IMG" >&2; exit 1; }
_n=1
for _s in $SLOTS; do
	_u=${_s%%:*}
	eval "_p=\${SWM_WPASS$_n:-}"
	case $_p in
	'' | *[!a-z0-9]*)
		echo "verify-appliance-usb: SWM_WPASS$_n ($_u) unset or not [a-z0-9]" >&2
		exit 1 ;;
	esac
	_n=$(( _n + 1 ))
done
mkdir -p "$OUTDIR"
KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
W=$(mktemp -d /var/tmp/swm-usb-verify.XXXXXX)
trap 'rm -rf "$W"' EXIT INT TERM HUP

fails=0

# --- the checks ---
# What is above, and the boot in boot_world, is what a world's boot
# runs (mk/proof.mk boots a world again when it changes); the rest is
# its checks, read again alone.
shot_differs() { cmp -s "$1" "$2"; [ $? -eq 1 ]; }
# handoff_why, ram_why: the boot handoff checks, and iommu_why, the IOMMU
# check, shared with the host boot test.
. "$REPO/regress/handoff_check.sh"
. "$REPO/regress/iommu_check.sh"

# The ESP's small files -- keys.wrap and the sealed disk-key blobs, all
# ciphertext -- copied out once for the RAM scan, which rebuilds the stub's
# handoff from them and a slot's credential.  The ESP is opened read-only.
esp_small() {
	mkdir -p "$W/esp"
	sudo -n sh -eu -s -- "$IMG" "$W/esp" "$(id -u)" <<'EOS'
L=$(losetup -f --show -r -P "$1")
M=$(mktemp -d /var/tmp/swm-usb-espro.XXXXXX)
trap 'umount "$M" 2>/dev/null || :; rmdir "$M" || :; losetup -d "$L"' EXIT
n=0
while [ ! -e "${L}p1" ] && [ "$n" -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
mount -o ro "${L}p1" "$M"
find "$M" -maxdepth 1 -type f -size -8k -exec cp {} "$2"/ \;
chown -R "$3" "$2"
EOS
}

# <log> <session> <isolation>: why the session is not what its slot says,
# or nothing.  A vm: the launcher gave the VMM the decrypted image as its
# disk and the guest-std blob it verified from the world's kernel store
# (named by its digest), the guest answered the bus, and the guest rooted
# on that disk.  A container: none of those lines.
iso_why() {
	case $3 in
	vm)
		if ! grep -aq "session $2: disk (encrypted image) " "$1"; then
			echo "vm $2: its disk is not the mapped image"
		elif ! grep -aqE "session $2: kernel /usr/local/build/kernel/([0-9a-f]{64}) [0-9]+ bytes sha256=\1 \(signed blob\)" "$1"; then
			echo "vm $2: not the store's verified guest-std blob"
		elif ! grep -aq "session $2: handshake ok" "$1"; then
			echo "vm $2: the guest never answered the bus"
		elif ! grep -aq "guest-std $2 root on /dev/vda" "$1"; then
			echo "vm $2: the guest did not root on the image"
		fi ;;
	container)
		grep -aq "session $2: disk (encrypted image) " "$1" &&
		    echo "container $2: launched as a vm" ;;
	*)
		echo "isolation '$3'?" ;;
	esac
}

# Which world can unseal which home key, from the ESP alone: marco and marcob
# the same one (one world), rescue its own, the decoy none.  Why not, or
# nothing.  The keys are written to $W/k, compared, and removed.
home_keys_why() {
	rm -rf "$W/k"; mkdir -m 0700 "$W/k"
	for _i in 1 2 3 4; do
		eval "_p=\$SWM_WPASS$_i"
		_u=$(echo "$SLOTS" | tr ' ' '\n' | sed -n "${_i}p")
		_u=${_u%%:*}
		SWM_WPASS="$_p" "$OPEN" "$W/esp" "$_u" "$W/k/$_u.disk" \
		    "$W/k/$_u.home" > "$W/k/$_u.out" 2>&1 || true
	done
	if [ ! -s "$W/k/marco.home" ] || ! cmp -s "$W/k/marco.home" \
	    "$W/k/marcob.home"; then
		echo "marco and marcob do not unseal one home key"
	elif [ ! -s "$W/k/rescue.home" ] ||
	    cmp -s "$W/k/rescue.home" "$W/k/marco.home"; then
		echo "rescue has no home key of its own, or holds ab's"
	elif [ -e "$W/k/decoy.home" ]; then
		echo "the decoy unsealed a home key"
	fi
	rm -rf "$W/k"
}

# Each slot's root as its own sealed config names it, opened the stub's way
# (keys_open_disk -c): a random name, 32 hex; the slots of one world name
# one root (A and B switch only the boot image), and no other world names
# it.  Into $W/roots, one "<user> <world> <name>" a line, for the boots to
# find in the monitor's log.  Why not, or nothing.
roots_why() {
	rm -rf "$W/c"; mkdir -m 0700 "$W/c"; : > "$W/roots"
	_i=1
	for _s in $SLOTS; do
		_u=${_s%%:*}; _r=${_s#*:}; _ss=${_r%%:*}
		eval "_p=\$SWM_WPASS$_i"
		_i=$(( _i + 1 ))
		SWM_WPASS="$_p" "$OPEN" -c "$W/esp" "$_u" "$W/c/$_u.conf" \
		    > "$W/c/$_u.out" 2>&1 ||
		    { echo "$_u's config does not open"; return; }
		_re="^session_image\[$_ss\][[:space:]]*=[[:space:]]*"
		_re="$_re/swmdata/images/\([0-9a-f]\{32\}\)\$"
		_l=$(sed -n "s|$_re|\1|p" "$W/c/$_u.conf")
		[ -n "$_l" ] || { echo "$_u's config names no random root"; return; }
		_w=$(sed -n "s/^[^ ]* $_ss //p" "$W/roots" | head -1)
		[ -z "$_w" ] || [ "$_w" = "$_l" ] ||
		    { echo "$_u's root is not its world's other slot's"
		      return; }
		! grep -v "^[^ ]* $_ss " "$W/roots" | grep -q " $_l\$" ||
		    { echo "$_u's root is another world's"; return; }
		echo "$_u $_ss $_l" >> "$W/roots"
	done
	rm -rf "$W/c"
}

# Each world's kernel store, as the install laid it: the image its master
# names (keys_open_disk -k), opened read-only with its key off swmdata
# (read-boot-log.sh READ_KERNELS=1, via sudo -n), holds the media's
# kernel index and its signature, each by the sha256 the media's manifest
# names (KMAN).  One world a slot's first: marco, decoy, rescue.  The
# worlds checked into $W/kern.n.  Why not, or nothing.
kernels_why() {
	_i=1; _n=0
	for _s in $SLOTS; do
		_u=${_s%%:*}
		eval "_p=\$SWM_WPASS$_i"
		_i=$(( _i + 1 ))
		[ "$_u" != marcob ] || continue
		rm -rf "$W/kern"
		SWM_WPASS="$_p" READ_KERNELS=1 \
		    sudo -n --preserve-env=SWM_WPASS,READ_KERNELS sh \
		    "$REPO/scripts/appliance/read-boot-log.sh" "$IMG" "$_u" \
		    "$W/kern" > "$W/kern.out" 2>&1 ||
		    { sed 's/^/    kernels: /' "$W/kern.out"
		      echo "$_u's kernel store does not open"; return; }
		for _f in index index.sig; do
			_h=$(sha256sum < "$W/kern/kernels.$_f" | cut -c1-64)
			grep -qx "$_h  kernels/$_f" "$KMAN" ||
			    { echo "$_u's kernel $_f is not the media's"; return; }
		done
		_n=$(( _n + 1 ))
	done
	rm -rf "$W/kern"
	echo "$_n" > "$W/kern.n"
}


# <boot log>: the machine's firmware, fetched at the install and served by
# the stub first in the initrd: every world's config names it, so the stub
# says nothing, and the dom0's kernel finds whatever a device asks for.
# qemu's devices ask for none since the dom0 lost cfg80211 (its
# regulatory.db was every machine's), so on qemu this proves no firmware
# missing, not one served; a served name is metal's to show.  The dom0's
# lines only: a VM's guest kernel ("vmm <pid>| ") has its own.
fw_why() {
	grep -aq 'FIRMWARE FAILED' "$1" &&
	    { echo "the stub refused the firmware"; return; }
	tr -d '\r' < "$1" | grep -avE '^(\[[ 0-9.]*\] )?vmm [0-9]+\| ' > "$W/fw.log"
	_m=$(grep -aoE 'Direct firmware load for [^ ]+ failed' "$W/fw.log" |
	    head -1)
	[ -z "$_m" ] || echo "the dom0 has no firmware: $_m"
}

# <boot log>: the stub named the image's ESP as the boot partition, and
# with another install's disk beside it (OTHER_DISK) the dom0 named that
# disk's swmdata as not this machine's, and did not take it.  Why not.
boot_disk_why() {
	tr -d '\r' < "$1" > "$W/boot.log"
	grep -aq "monitor: the boot partition: $ESP_GUID\$" "$W/boot.log" ||
	    { echo "the boot partition was not $ESP_GUID"; return; }
	[ -z "$OTHER_DISK" ] || grep -aqE "dom0 init: labelled 'swmdata', not on the boot disk: /dev/[a-z0-9]+: not this machine's, not taken\$" "$W/boot.log" ||
	    echo "the other install's swmdata was not named and left"
}

# <boot log> <session>: the network.  ab and the decoy: the net VM was given
# qemu's NIC whole, the install's record of it approved, and its DHCP client
# bound qemu's user network (--net); the session on the switch.  rescue: the
# dom0 drives no PCI NIC, and says so: no network, the stick updates.  Why
# not.
net_why() {
	tr -d '\r' < "$1" > "$W/net.log"
	if [ "$2" = rescue ]; then
		grep -aq 'monitor: dhcp: no NIC the dom0 drives: no network here' \
		    "$W/net.log" || echo "rescue did not say it has no network"
		return
	fi
	grep -aq "trunk: $NICADDR given whole" "$W/net.log" ||
	    { echo "the net VM was not given qemu's NIC $NICADDR"; return; }
	grep -aqE 'net: dhcp: [a-z0-9]+ 10\.0\.2\.15/24, router 10\.0\.2\.2, ' \
	    "$W/net.log" || { echo "the net VM took no DHCP address"; return; }
	grep -aq "session $2: guest, on the switch: the net VM routes it" \
	    "$W/net.log" || echo "session $2 is not on the switch"
}

# <net probe> <mountinfo probe> <session>: the session reads the dom0's
# resolver file (the DHCP client's, bound read-only over the image's own),
# routes by the lease's default route, pings the gateway, and reached
# qemu's 10.0.2.100.  On ab the net VM routes it and drops the lease's
# on-link subnet (net_nat_lease): the probe ran, no more.  Why not.
net_probe_why() {
	[ -s "$1" ] || { echo "no network probe from the session"; return; }
	[ "$3" = ab ] && return
	grep -qx "# written by the dom0 DHCP client" "$1" &&
	    grep -qx "nameserver 10.0.2.3" "$1" ||
	    { echo "the session does not see the dom0's resolver file"; return; }
	awk '$5 == "/etc/resolv.conf" { split($6, o, ","); if (o[1] == "ro") ok = 1 }
	    END { exit !ok }' "$2" ||
	    { echo "the resolver file is not bound read-only"; return; }
	grep -qE '^[a-z0-9]+[[:space:]]+00000000[[:space:]]+0202000A[[:space:]]' "$1" ||
	    { echo "no default route via 10.0.2.2 in the session"; return; }
	grep -q ' 1 received' "$1" ||
	    { echo "the session cannot ping (no ICMP datagram socket)"; return; }
	grep -qx "swm-net-ok" "$1" || echo "the session did not reach the network"
}

# <start> <probe>...: each probe there was written by this boot, not left
# on the home by another (read-boot-log.sh keeps the mtimes; the guest's
# clock is the host's, by qemu's RTC).  Why not, or nothing.
stale_why() {
	_s=$1; shift
	for _f; do
		[ ! -e "$_f" ] || [ "$(stat -c %Y "$_f")" -ge "$_s" ] ||
		    { echo "${_f##*/} is older than this boot"; return; }
	done
}

# <log> <first>: a home's points (doc/design-timemachine.md).  The monitor
# takes one as a home maps; a later boot this same hour finds it there and
# says so; at power-down each image gets its last point
# (design-points-later.md, E).  Every points line is a point taken, an
# unchanged home, this hour's there or a last point taken or not needed,
# the home's session named after it in brackets; the first
# slot has one of this hour, taken or found (the
# second pass runs on the first's store); a world with no home of
# the monitor's (the decoy: its home is in its VM's image) has none.  Why
# not, or nothing.
points_why() {
	tr -d '\r' < "$1" > "$W/pt.log"
	_ph=$(grep -acE 'monitor: session [^ ]+: root image [0-9a-f]+, home ' \
	    "$W/pt.log")
	_here="this hour's is there"
	_last="a last point taken|unchanged: no last point"
	_ok="(a point taken|unchanged: no point|$_here|$_last)( \([a-z0-9]+(, root)?\))?"
	# A VM's point quiesced or not (design-points-later.md, A1), and
	# its guest's hello.
	_ok="$_ok(, clean: the guest quiesced|, crash-consistent: [a-z' ]+)?"
	_qz="[a-z0-9]+: its guest quiesces before each point"
	_pb=$(grep -a 'monitor: points: ' "$W/pt.log" |
	    grep -avE "monitor: points: ($_ok|$_qz)\$")
	if [ -n "$_pb" ]; then
		echo "$_pb" | sed 's/^/    points: /' >&2
		echo "a points line not a point taken"
	elif [ "$_ph" = 0 ] && grep -aq 'monitor: points: ' "$W/pt.log"; then
		echo "points with no home of the monitor's"
	elif [ "$_ph" != 0 ] && [ -n "$2" ] &&
	    ! grep -aqE "monitor: points: (a point taken|$_here)( \([a-z0-9]+\))?\$" \
	    "$W/pt.log"; then
		echo "no point taken of the home"
	fi
}

# <bootlog dir>: the point the monitor took as the home mounted, read
# back (read-boot-log.sh): one at least; the newest opens under the home
# key and mounts read-only, its log not replayed; it is the home -- its
# root the session's, 0700.  The point waits for the mount,
# and the session may write its first probes before it is taken, so this
# boot's mnt.probe may be in it or not.  Why not, or nothing.
point_open_why() {
	if [ ! -s "$1/points.list" ]; then
		echo "no point of the home in the store"
	elif [ ! -s "$1/point.ls" ] ||
	    ! grep -Eq '^500001 500001 700 \.$' "$1/point.ls"; then
		echo "the newest point does not open as the home"
	fi
}

# <share probe>: ab's three sessions in its share -- its own, a container
# with /share bound in (uid 500001), and vm1 and vm2 (500002, 500003),
# /share over virtio-fs (FUSE) -- each in /share by MOD+Shift+F8 (ab, vm1,
# vm2, vm1, ab), its files named by its uid: the share root's, group
# 510000, 3770; each session in that group; each one's files its own
# uid's, the group's; every owner seen by its session's name and the group
# as share; its .pub (660) read and appended to by both others (ab's holds
# both VMs' lines), its .priv (600) neither read nor written by either.
# Why not, or nothing.
share_why() {
	[ -s "$1" ] || { echo "no share probe from the session"; return; }
	awk -v shared="$SHARED" -v gid="$SHARE_GID" '
	BEGIN { k = split(shared, sh, " ")
		for (i = 1; i <= k; i++) {
			split(sh[i], p, ":")
			nm[p[1]] = p[2]
		}
		split(sh[1], p, ":")
		own = p[1] }
	function who(f) { sub(/\.[a-z]+$/, "", f); return f }
	$1 == "who" { s = $2; seen[s] = 1; g = 0
		for (i = 3; i <= NF; i++) if ($i == gid) g = 1
		if (!g) bad = bad " " s ":group"
		next }
	$1 == "." { if ($0 != ". 0 " gid " 3770 root share")
			bad = bad " " s ":dir"
		next }
	NF == 6 && $1 ~ /^[0-9]+\.(pub|priv)$/ {
		if ($2 != who($1) || $3 != gid ||
		    $4 != ($1 ~ /pub$/ ? 660 : 600) || $5 != nm[$2] ||
		    $6 != "share")
			bad = bad " " s ":" $1
		next }
	($1 == "r" || $1 == "w") && who($2) == s {
		if ($1 == "r" && $2 == own ".pub")
			abpub = $0
		next }
	($1 == "r" || $1 == "w") && $2 ~ /\.pub$/ { n[s, who($2), $1]++
		next }
	/Permission denied/ && match($0, /[0-9]+\.priv/) {
		n[s, who(substr($0, RSTART, RLENGTH)), "d"]++
		next }
	{ bad = bad " " s ":" $1 }
	END {
		nu = split(shared, u, " ")
		for (i = 1; i <= nu; i++)
			sub(/:.*/, "", u[i])
		for (i = 1; i <= nu; i++) {
			if (!seen[u[i]])
				bad = bad " " u[i] ":no-probe"
			for (j = 1; j <= nu; j++)
				if (i != j && (!n[u[i], u[j], "r"] ||
				    !n[u[i], u[j], "w"] ||
				    n[u[i], u[j], "d"] < 2))
					bad = bad " " u[i] "-" u[j]
		}
		for (i = 2; i <= nu; i++)
			if (abpub !~ (" " u[i] "( |$)"))
				bad = bad " " own ".pub:no-" u[i]
		if (bad != "")
			print "the share:" bad
	}' "$1"
}

# <chmod probe>: ab's three sessions in its share, each by MOD+Shift+F7
# (ab, vm1, vm2, vm1, ab; files by uid), the same over the bind and over
# FUSE: its own file chmod 640 and chgrp to its own group (allowed in
# both), seen so; chgrp to 0 refused; back to the
# share's; every other's chmod and chgrp refused; every file 640 the
# share's at each session's last.  Why not, or nothing.
cg_why() {
	[ -s "$1" ] || { echo "no chmod probe from the session"; return; }
	awk -v shared="$SHARED" -v gid="$SHARE_GID" '
	match($0, /[0-9]+\.cg/) { f = substr($0, RSTART, RLENGTH) }
	/^chmod: .*Operation not permitted$/ { m[f]++; next }
	/^chgrp: .*Operation not permitted$/ { g[f]++; next }
	NF == 3 && $1 ~ /^[0-9]+\.cg$/ && $2 == 640 {
		if ($3 == gid)
			fin[$1]++
		else if ($3 "" == substr($1, 1, length($1) - 3))
			own[$1]++
		else
			bad = bad " " $1 ":" $3
		next }
	{ bad = bad " ?" $1 }
	END {
		nu = split(shared, u, " ")
		for (i = 1; i <= nu; i++) {
			sub(/:.*/, "", u[i])
			f = u[i] ".cg"
			if (own[f] != 1 || m[f] != 2 || g[f] != 3 ||
			    fin[f] != 3)
				bad = bad " " f ":own" own[f] "/chmod" m[f] \
				    "/chgrp" g[f] "/end" fin[f]
		}
		if (bad != "")
			print "chmod and chgrp:" bad
	}' "$1"
}

# <mountinfo probe>: the root is read-only and takes no write; the home is
# read-write, nosuid, nodev.  Why not, or nothing.
probe_why() {
	[ -s "$1" ] || { echo "no mount probe from the session"; return; }
	grep -qx root-rw "$1" && { echo "the session's root took a write"; return; }
	grep -qx root-ro "$1" || { echo "the probe left no verdict on the root"; return; }
	awk '$5 == "/" { split($6, o, ","); if (o[1] != "ro") bad = 1; seen = 1 }
	    END { exit !(seen && !bad) }' "$1" ||
	    { echo "the session's root is not mounted ro"; return; }
	awk -v h="/home/$2" '$5 == h { n = split($6, o, ","); r = s = d = 0
		for (i = 1; i <= n; i++) { if (o[i] == "rw") r = 1
		    if (o[i] == "nosuid") s = 1; if (o[i] == "nodev") d = 1 }
		ok = r && s && d } END { exit !ok }' "$1" ||
	    echo "the home is not rw,nosuid,nodev at /home/$2"
}

# The end (the power button): the eye's screen, black over the desktop
# (its bar gone from the top) and lit at its centre.
end_frame_why() {
	set -- "$1" $(sed -n 2p "$1")
	! "$PPM" "$1" 0 0 "$2" $(( $3 / 20 )) 1 >/dev/null ||
	    { echo "the end's shot is not black at its top"; return; }
	"$PPM" "$1" $(( $2 / 2 - 8 )) $(( $3 / 2 - 8 )) $(( $2 / 2 + 8 )) \
	    $(( $3 / 2 + 8 )) 50 >/dev/null ||
	    echo "the end's shot has no eye at its centre"
}

# The end among its frames: the first that shows it kept as F, or the
# last, to be looked at; the frames kept for a check again.
end_why() {
	_ew="no shot of the end"
	_ei=1
	while [ -s "${1:?}.$_ei" ]; do
		_ew=$(end_frame_why "$1.$_ei")
		[ -n "$_ew" ] || break
		_ei=$(( _ei + 1 ))
	done
	[ -s "$1.$_ei" ] || _ei=$(( _ei - 1 ))
	[ "$_ei" -lt 1 ] || cp -- "$1.$_ei" "$1"
	[ -z "$_ew" ] || echo "$_ew"
}

# Iconify in a container: two terminals at the right, the lower one full
# of seq's numbers, then iconified.  The upper one grows over its place,
# its prompt alone: the upper right holds text (foot's, white), the
# lower right none, unless the session's frame still draws the
# iconified one.  Firefox at the left: it asks to be maximized, and the
# boot's first workspace switch restores it (maximized_unfocus), so the
# boot waits for its window before that switch.
iconify_why() {
	[ -s "$1" ] || { echo "no shot of the iconify"; return; }
	set -- "$1" $(sed -n 2p "$1")
	"$PPM" -c ffffff "$1" $(( $2 / 2 + 4 )) 16 $(( $2 - 16 )) \
	    $(( $3 / 8 )) 0.01 >/dev/null ||
	    { echo "the iconify's shot has no terminal prompt"; return; }
	! "$PPM" -c ffffff "$1" $(( $2 / 2 + 4 )) $(( $3 * 3 / 4 )) \
	    $(( $2 - 16 )) $(( $3 - 16 )) 0.01 >/dev/null ||
	    echo "an iconified window is still drawn by its session"
}

# Two shots of F12 the same below its title bar (the clock's): the
# bytes from a tenth of the height down, the header "P6", "W H", "255".
f12_same() {
	_wh=$(sed -n 2p "$1")
	[ "$_wh" = "$(sed -n 2p "$2")" ] || return 1
	_o=$(( 3 + ${#_wh} + 1 + 4 + ${_wh#* } / 10 * ${_wh% *} * 3 ))
	cmp -s -i "$_o:$_o" "$1" "$2"
}

# F12 (doc/design-settings.md): natural scrolling changed on the first
# slot's boot, drawn, saved once, and no value in the log.
f12_why() {
	[ -s "$2" ] && [ -s "$3" ] || { echo "no shots of F12"; return; }
	! f12_same "$2" "$3" || { echo "F12's change was not drawn"; return; }
	tr -d '\r' < "$1" > "$W/f12.log"
	[ "$(grep -ac 'monitor: settings saved$' "$W/f12.log")" = 1 ] ||
	    { echo "F12's change not saved once"; return; }
	! grep -aE 'monitor: settings' "$W/f12.log" |
	    grep -avq 'monitor: settings saved$' ||
	    echo "the monitor said more of the settings than saved"
}

# The panels' shots (MOD+F8, MOD+F7, F1's About): each taken, and the
# monitor's firmware answer whole.
panel_why() {
	for _p in "$2-f8.ppm" "$2-f7.ppm" "$2-f1.ppm"; do
		[ -s "$_p" ] || { echo "no shot $_p"; return; }
	done
	grep -aq 'bad fw-status response' "$1" &&
	    echo "the compositor refused the monitor's firmware answer"
}

# F9 in the appliance (doc/design-gpu-approval.md): the first slot's
# boot has a second GPU (qemu_console --gpu2, a bochs-display on a root
# port of its own) beside its display GPU; MOD+F9's shot taken.  The
# second GPU held, and every row the monitor said for a GPU ("gpu: <addr>
# row '<gpu>': <path> <state>") is a row of doc/gpu.md's table, the TEST
# release's "test: " rows (qemu's e1000e) aside: its GPU
# column, its path (the table's "any" for every path, "any shared" for
# native context and Venus) and its state; a held GPU among them; and
# the panel placed its lines ("panel 9: table line N").
gpu_f9_why() {
	[ -s "$2" ] || { echo "no F9 shot $2"; return; }
	tr -d '\r' < "$1" > "$1.gpu"
	_held=$(sed -n 's/.*init: gpu: \([0-9a-f:.]*\) held$/\1/p' \
	    "$1.gpu" | grep -vxF "$NICADDR" | head -1)
	if [ -z "$_held" ]; then
		echo "no GPU held"
	elif ! grep -aq "gpu: $_held row '" "$1.gpu"; then
		echo "the held GPU $_held has no row"
	elif ! grep -aqE 'panel 9: table line [0-9]+' "$1.gpu"; then
		echo "F9 did not draw"
	else
		awk -F'|' '
		FNR == NR {
			if ($0 ~ /^\| GPU \| dom0 driver \| Path \| State \|/)
				t = 1
			else if (t && $0 !~ /^\|/)
				t = 0
			else if (t && $2 !~ /^-/) {
				for (i = 2; i <= 5; i++)
					gsub(/^ +| +$/, "", $i)
				row[$2 "|" $4 "|" $5] = 1
			}
			next
		}
		/init: gpu: [0-9a-f:.]* row \x27/ {
			s = $0
			sub(/.*row \x27/, "", s)
			g = s; sub(/\x27: .*/, "", g)
			p = s; sub(/^[^\x27]*\x27: /, "", p)
			sub(/, gate not run$/, "", p)
			st = p; sub(/.* /, "", st)
			sub(/ [a-z]*$/, "", p)
			# A TEST release row (gpu.c test:), never the table
			if (g ~ /^test: /)
				next
			if (!(g "|" p "|" st in row) &&
			    !(g "|any|" st in row) &&
			    !((p == "native context" || p == "Venus") &&
			    g "|any shared|" st in row)) {
				print "not doc/gpu.md'\''s: " g ", " p ", " st
				exit
			}
		}' "$REPO/doc/gpu.md" "$1.gpu"
	fi
	rm -f "$1.gpu"
}
# --- the boot ---
# The end's frames, F.1, F.2, ... (qemu_console --powershot), gone.
end_frames_gone() {
	_ej=1
	while [ -e "${1:?}.$_ej" ]; do
		rm -f -- "$1.$_ej"
		_ej=$(( _ej + 1 ))
	done
}

# world_boot: boot_world's boot, its words set by boot_world and the
# driver's own in "$@": the world booted, its log, shots and RAM kept,
# and the boot's code and start in <world>.boot for its checks.
world_boot() {
	end_frames_gone "$_endshot"
	rm -f "$_desk" "$_lock" "$_deny" "$_shot" "$_endshot" "$_f8" "$_f7" \
	    "$_f1" "$_f9" "$_icon" "$_unic" "$_f12a" "$_f12b" ${_f12c:+"$_f12c"} \
	    "$OUTDIR/$_u.boot" "$OUTDIR/$_u.ram.why" "$OUTDIR/$_u.ram.out"
	cp "$OVMF_VARS" "$W/vars.fd"
	echo "verify-appliance-usb[$_u]: booting"
	# This boot's start: a boot log or a probe older is another boot's.
	_t0=$(date +%s)
	SWM_TEST_PASS="$SWM_TEST_PASS" SWM_TEST_WRONG="wrong${SWM_TEST_PASS}x" \
	    SWM_TEST_SEQ="seq 9999" \
	    timeout 600 "$DRIVER" --img "$IMG" --$DISK_BUS-disk --net --nic e1000e \
	    --ovmf "$OVMF" --vars "$W/vars.fd" $KVM --viommu --mem 6144 \
	    ${OTHER_DISK:+--disk} ${OTHER_DISK:+"$OTHER_DISK"} \
	    --expect "username: " --send "$_u" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "$_done" --nogo "launch failed" "$@" --timeout 300 \
	    --settle 12 ${_pd:+--usb-kbd} ${_pd:+--gpu2} \
	    --until "no screen VM this boot" \
	    ${_pd:+--until} ${_pd:+"new keyboard 'QEMU QEMU USB Keyboard'"} \
	    --key esc \
	    ${_pd:+--key} ${_pd:+"meta_l shift f4"} \
	    ${_pd:+--until} ${_pd:+"session $_ss: surface 1 created"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f9"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f10"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f7"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f8"} \
	    ${_pd:+--key} ${_pd:+"meta_l 2"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f7"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f8"} \
	    ${_pd:+--key} ${_pd:+"meta_l 3"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f7"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f8"} \
	    ${_pd:+--key} ${_pd:+"meta_l 2"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f7"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f8"} \
	    ${_pd:+--key} ${_pd:+"meta_l 1"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f7"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift f8"} \
	    ${_pd:+--key} ${_pd:+"meta_l f8"} ${_pd:+--keyshot} ${_pd:+"$_f8"} \
	    ${_pd:+--key} ${_pd:+"esc"} \
	    ${_pd:+--key} ${_pd:+"meta_l f7"} ${_pd:+--keyshot} ${_pd:+"$_f7"} \
	    ${_pd:+--key} ${_pd:+"esc"} \
	    ${_pd:+--key} ${_pd:+"meta_l f9"} ${_pd:+--keyshot} ${_pd:+"$_f9"} \
	    ${_pd:+--key} ${_pd:+"esc"} \
	    ${_pd:+--key} ${_pd:+"meta_l f1"} \
	    ${_pd:+--key} ${_pd:+"down"} ${_pd:+--key} ${_pd:+"down"} \
	    ${_pd:+--key} ${_pd:+"down"} ${_pd:+--key} ${_pd:+"down"} \
	    ${_pd:+--key} ${_pd:+"down"} ${_pd:+--key} ${_pd:+"down"} \
	    ${_pd:+--key} ${_pd:+"down"} ${_pd:+--key} ${_pd:+"down"} \
	    ${_pd:+--key} ${_pd:+"down"} ${_pd:+--keyshot} ${_pd:+"$_f1"} \
	    ${_pd:+--key} ${_pd:+"esc"} \
	    ${_pd:+--key} ${_pd:+"meta_l f12"} ${_pd:+--key} ${_pd:+"down"} \
	    ${_pd:+--key} ${_pd:+"down"} ${_pd:+--keyshot} ${_pd:+"$_f12a"} \
	    ${_pd:+--key} ${_pd:+"kp_add"} ${_pd:+--keyshot} ${_pd:+"$_f12b"} \
	    ${_pd:+--key} ${_pd:+"esc"} \
	    ${_f12c:+--key} ${_f12c:+"meta_l f12"} ${_f12c:+--key} ${_f12c:+"down"} \
	    ${_f12c:+--key} ${_f12c:+"down"} ${_f12c:+--keyshot} ${_f12c:+"$_f12c"} \
	    ${_f12c:+--key} ${_f12c:+"esc"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift ret"} ${_pd:+--wait} ${_pd:+3} \
	    ${_pd:+--key} ${_pd:+"meta_l shift ret"} ${_pd:+--wait} ${_pd:+3} \
	    ${_pd:+--type-env} ${_pd:+SWM_TEST_SEQ} ${_pd:+--key} ${_pd:+"ret"} \
	    ${_pd:+--wait} ${_pd:+2} \
	    ${_pd:+--key} ${_pd:+"meta_l w"} ${_pd:+--wait} ${_pd:+2} \
	    ${_pd:+--keyshot} ${_pd:+"$_icon"} \
	    ${_pd:+--key} ${_pd:+"meta_l shift w"} ${_pd:+--keyshot} ${_pd:+"$_unic"} \
	    ${_pd:+--key} ${_pd:+"ret"} ${_pd:+--wait} ${_pd:+2} \
	    --key "meta_l shift ret" --key "meta_l shift f3" --keyshot "$_desk" \
	    --key "meta_l shift delete" --keyshot "$_lock" \
	    --type-env SWM_TEST_WRONG --until "lock: the password was refused" \
	    --keyshot "$_deny" \
	    --type-env SWM_TEST_PASS --until "lock: the screen is unlocked" \
	    --wait 2 $_end > "$_log" 2>&1
	_rc=$?
	# The RAM scanned here, at once, and the dump deleted: it holds the
	# world's keys.  What the checks read is the verdict and its counts.
	_rw=
	if [ "$_iso" = vm ]; then
		_rw=$(SWM_WPASS="$SWM_WPASS1" decoy_ram_why "$SCAN" "$_ram" \
		    "$W/esp" marco 2>"$OUTDIR/$_u.ram.out")
	elif [ -n "$_pd" ]; then
		# The home key: the monitor's, and dm-crypt's for each home
		# it mapped (one world, one key; a VM's home is in its image).
		_hk=$(tr -d '\r' < "$_log" |
		    grep -acE 'monitor: session [^ ]+: root image [0-9a-f]+, home ')
		_rw=$(SWM_WPASS="$SWM_TEST_PASS" ram_why "$SCAN" "$_ram" \
		    "$W/esp" "$_u" 1 $(( _hk + 1 )) 2>"$OUTDIR/$_u.ram.out")
	fi
	rm -f "$_ram"
	printf '%s\n' "$_rw" > "$OUTDIR/$_u.ram.why"
	echo "$_rc $_t0" > "$OUTDIR/$_u.boot"
}
# --- the boot ends ---


# <user> <session> <isolation> <root> <password-env> [powerdown]: boot,
# unlock, launch, lock leg.  With powerdown, dump and scan all guest RAM
# after the lock leg, then end with the power button instead of a kill
# (its screen shot a second in: end_why), and prove boot_log left the
# kernel log on swmdata.  A vm session is done when
# its guest answers the bus handshake, not when its VMM is forked, so the
# keys reach a guest that is up.
boot_world() {
	_u=$1; _ss=$2; _iso=$3; _root=$4; _pv=$5; _pd=${6:-}
	_done="session $_ss: launched"
	[ "$_iso" = vm ] && _done="session $_ss: handshake ok"
	# ab and the decoy: the net VM takes qemu's NIC whole and routes the
	# session (net_why); its lease before the keys.  rescue: no network.
	_net="no network: the stick's"
	set --
	if [ "$_ss" != rescue ]; then
		_net="the NIC whole in the net VM, by the TEST row it says at boot, its lease, the session on the switch"
		set -- --want "gpu: a TEST release: qemu's e1000e is given whole" \
		    --want "trunk: $NICADDR given whole" \
		    --want "session $_ss: guest, on the switch: the net VM routes it" \
		    --nogo "trunk: no NIC can go to the net VM" \
		    --until "net: dhcp: "
	fi
	if [ "$_ss" = ab ]; then
		set -- "$@" --until "session vm3: launched"
		# The compositor launches ab, vm1, vm2, vm3 in turn, each VM
		# to its handshake, before its event loop runs: no key before.
	fi
	_ram="$W/ram.elf"
	if [ -n "$_pd" ]; then
		_end="--memdump $_ram --keyshot $OUTDIR/$_u.ppm"
		# The dom0 powers itself off, qemu exit 0, or the boot fails:
		# a cut power leaves the store's logs and times as no box
		# would after a power-off.
		_end="$_end --powershot $OUTDIR/$_u-end.ppm --off"
	elif [ "$_iso" = vm ]; then
		# The decoy's RAM too: scanned for the A/B world's secrets.
		_end="--memdump $_ram --shot $OUTDIR/$_u.ppm"
	else
		_end="--shot $OUTDIR/$_u.ppm"
	fi
	_log="$OUTDIR/$_u-boot.log"
	_desk="$OUTDIR/$_u-desktop.ppm"; _lock="$OUTDIR/$_u-locked.ppm"
	_deny="$OUTDIR/$_u-denied.ppm"; _shot="$OUTDIR/$_u.ppm"
	_endshot="$OUTDIR/$_u-end.ppm"
	_f8="$OUTDIR/$_u-f8.ppm"; _f7="$OUTDIR/$_u-f7.ppm"
	_f1="$OUTDIR/$_u-f1.ppm"
	_f9="$OUTDIR/$_u-f9.ppm"
	_icon="$OUTDIR/$_u-iconify.ppm"; _unic="$OUTDIR/$_u-uniconify.ppm"
	# F12: the first slot's before and after its change; the world's
	# other slot (ab's B), after the first's power off, its own.
	_f12a="$OUTDIR/$_u-f12a.ppm"; _f12b="$OUTDIR/$_u-f12b.ppm"
	_f12c=
	[ "$_ss" != ab ] || [ -n "$_pd" ] || _f12c="$OUTDIR/$_u-f12.ppm"
	eval "SWM_TEST_PASS=\$$_pv"
	if [ "$PHASE" = check ]; then
		read -r _rc _t0 < "$OUTDIR/$_u.boot" 2>/dev/null || {
			echo "verify-appliance-usb[$_u]: FAIL (not booted: no $OUTDIR/$_u.boot)"
			fails=$(( fails + 1 ))
			return
		}
	else
		world_boot "$@"
	fi
	if [ "$PHASE" = boot ]; then
		if [ "$_rc" != 0 ]; then
			echo "verify-appliance-usb[$_u]: FAIL (boot rc=$_rc); log $_log"
			fails=$(( fails + 1 ))
		else
			echo "verify-appliance-usb[$_u]: booted; log $_log"
		fi
		return
	fi
	_why=""
	[ "$_rc" = 0 ] || _why="boot rc=$_rc"
	! grep -aq "qemu_console: the guest did not power off" "$_log" ||
	    _why="the dom0 did not power off by itself"
	[ -n "$_why" ] || _why=$(handoff_why "$_log")
	[ -n "$_why" ] || _why=$(iommu_why "$_log")
	[ -n "$_why" ] || grep -aq 'mounted LABEL=swmdata .*crypt' "$_log" ||
	    _why="swmdata not opened FDE"
	[ -n "$_why" ] || _why=$(boot_disk_why "$_log")
	[ -n "$_why" ] || _why=$(iso_why "$_log" "$_ss" "$_iso")
	# The slot's own root, by the label the monitor keyed it with.
	[ -n "$_why" ] || [ "$_iso" = vm ] ||
	    tr -d '\r' < "$_log" | grep -aqE "monitor: session $_ss: root image $_root(,|\$)" ||
	    _why="the monitor did not map root image $_root"
	[ -n "$_why" ] || _why=$(net_why "$_log" "$_ss")
	[ -n "$_why" ] || _why=$(points_why "$_log" "$_pd")
	[ -n "$_why" ] || _why=$(fw_why "$_log")
	# QEMU's display GPU has no native context: the screen VM's band,
	# alone, which the Esc after the boot continued (a band has the
	# keys, the lock key's too).
	[ -n "$_why" ] || [ "$(tr -d '\r' < "$_log" |
	    grep -aE 'init: alert #[0-9A-F]{8}\.[0-9A-F]{8} .*raised$' |
	    grep -avc '#08030008\.')" = 0 ] ||
	    _why="a band other than the screen VM's: $(tr -d '\r' < "$_log" |
	    grep -aE 'init: alert #.*raised$' | grep -av '#08030008\.' |
	    head -1)"
	[ -n "$_why" ] || [ -z "$_pd" ] || _why=$(end_why "$_endshot")
	[ -n "$_why" ] || [ -z "$_pd" ] || _why=$(iconify_why "$_icon")
	[ -n "$_why" ] || [ -z "$_pd" ] ||
	    _why=$(f12_why "$_log" "$_f12a" "$_f12b")
	# The world's settings came back on its other slot, after the power
	# off: its F12 as the first slot's after the change.
	[ -n "$_why" ] || [ -z "$_f12c" ] || [ -s "$_f12c" ] ||
	    _why="no shot of F12 on the second slot"
	[ -n "$_why" ] || [ -z "$_f12c" ] ||
	    f12_same "$_f12c" "$OUTDIR/${SLOTS%%:*}-f12b.ppm" ||
	    _why="F12's setting did not come back after the power off"
	# Uniconify's list: a terminal
	# iconified, MOD+Shift+W, Enter: the list opened and restored it.
	[ -n "$_why" ] || [ -z "$_pd" ] || [ -s "$_unic" ] ||
	    _why="no shot of uniconify's list"
	[ -n "$_why" ] || [ -z "$_pd" ] ||
	    tr -d '\r' < "$_log" | grep -aqE 'panel 13: window [0-9]+ restored' ||
	    _why="uniconify's list did not restore the window"
	[ -n "$_why" ] || [ -z "$_pd" ] ||
	    _why=$(panel_why "$_log" "$OUTDIR/$_u")
	[ -n "$_why" ] || [ -z "$_pd" ] ||
	    _why=$(gpu_f9_why "$_log" "$_f9")
	# The swap, under a key of this boot alone, in every world.
	if [ -z "$_why" ] && ! tr -d '\r' < "$_log" |
	    grep -aq "monitor: swap on$"; then
		_why="swap not on"
	fi
	# The world's VM kernels: its kernel store, mounted once.
	if [ -z "$_why" ] && [ "$(tr -d '\r' < "$_log" |
	    grep -ac "monitor: kernels on$")" != 1 ]; then
		_why="the kernel store is not mounted once"
	fi
	# The share: ab's alone, mounted once by its monitor; no other world
	# mounts one.  vm3, an ab session not in it, has no route to it: its
	# VMM was given none (no swm_share on its guest's command line) and
	# its guest found no virtio-fs device; vm1 and vm2, in it, were told
	# its sessions by name.
	if [ -z "$_why" ]; then
		tr -d '\r' < "$_log" > "$W/sh.log"
		_sh=$(grep -ac "monitor: share on\$" "$W/sh.log")
		_c=$(grep -a 'swm-vmm: cmdline: .* swm_user=vm3:' "$W/sh.log")
		_p=$(sed -n \
		    's/.*init: session vm3: launched (pid \([0-9]*\),.*/\1/p' \
		    "$W/sh.log" | head -1)
		if [ "$_ss" = ab ] && [ "$_sh" != 1 ]; then
			_why="ab's share mounted $_sh times, not once"
		elif [ "$_ss" != ab ] && [ "$_sh" != 0 ]; then
			_why="the $_ss world mounted a share"
		elif [ "$_ss" != ab ]; then
			:
		elif [ -z "$_c" ] || [ -z "$_p" ]; then
			_why="vm3 did not launch"
		elif echo "$_c" | grep -q 'swm_share'; then
			_why="vm3, not in the share, was given it"
		elif grep -aq "^vmm $_p| .*virtiofs" "$W/sh.log"; then
			_why="vm3, not in the share, has a virtio-fs device"
		elif [ "$(grep -a 'swm-vmm: cmdline: ' "$W/sh.log" |
		    grep -acE "swm_share_peers=$PEERS( |\$)")" != 2 ]; then
			_why="vm1 and vm2 were not told the share's sessions"
		fi
	fi
	if [ -z "$_why" ]; then
		_v=$(tr -d '\r' < "$_log" |
		    grep -aE 'monitor: screen unlock (granted|denied( \([a-z ]+\))?)$' |
		    sed 's/.*monitor: screen unlock //' | tr '\n' ',')
		[ "$_v" = "denied,granted," ] || _why="lock verdicts '$_v'"
	fi
	[ -n "$_why" ] || shot_differs "$_desk" "$_lock" ||
	    _why="the locked shot is the desktop"
	# The unlock's line comes before its frame: the --wait after it lets
	# the desktop draw before the memory dump stops the guest and the
	# last shot is taken (a loaded host can draw it late).
	[ -n "$_why" ] || shot_differs "$_shot" "$_lock" ||
	    _why="still locked after the grant"
	# Rescue's power, from its sealed config alone: its session is
	# granted it, and no other world's is.
	if [ -z "$_why" ]; then
		_rg=0
		tr -d '\r' < "$_log" | grep -aq \
		    "monitor: session $_ss: rescue, root with every capability" &&
		    _rg=1
		if [ "$_ss" = rescue ] && [ "$_rg" = 0 ]; then
			_why="the rescue session was not given its power"
		elif [ "$_ss" = rescue ] && ! tr -d '\r' < "$_log" |
		    grep -aq "rescue: dom0's tree at /scrotwmos, the world's VM kernels in it"; then
			# The kernel store, a submount of the tree: swmtool
			# place boots the backup VM from it in rescue.
			_why="rescue's /scrotwmos has no VM kernels"
		elif [ "$_ss" != rescue ] && [ "$_rg" = 1 ]; then
			_why="a session not rescue was given rescue's power"
		fi
	fi
	# The RAM's verdict, from the boot's scan (world_boot).
	if [ -z "$_why" ] && { [ "$_iso" = vm ] || [ -n "$_pd" ]; }; then
		_why=$(cat "$OUTDIR/$_u.ram.why" 2>/dev/null) ||
		    _why="no verdict of the boot's RAM scan"
		sed 's/^    //' "$OUTDIR/$_u.ram.out" 2>/dev/null
	fi
	if [ -z "$_why" ] && [ -n "$_pd" ]; then
		rm -rf "$W/bootlog"
		# The password rides the environment through sudo, never
		# its argv, where ps shows it.
		SWM_WPASS="$SWM_TEST_PASS" READ_HOME=1 \
		    sudo -n --preserve-env=SWM_WPASS,READ_HOME sh \
		    "$REPO/scripts/appliance/read-boot-log.sh" "$IMG" "$_u" \
		    "$W/bootlog" > "$W/readlog.out" 2>&1
		_rl=$?
		# This boot's log: the newest, boot-0.log (the monitor keeps
		# five, rotated, as kmsg records "pri,seq,usec[,...];text"),
		# and this boot's only if it holds the session's launch line
		# at the kernel time the serial showed -- no other boot logs
		# that same line at that microsecond.
		_bl=
		_mark=$(tr -d '\r' < "$_log" | sed -n "s/^\[ *\([0-9]*\)\.\
\([0-9]\{6\}\)\] \(init: session $_ss: launched .*\)/\1\2 \3/p" |
		    sed -n '1s/^0*//p')
		[ -n "$_mark" ] && [ -f "$W/bootlog/boot-0.log" ] &&
		    awk -v us="${_mark%% *}" -v txt="${_mark#* }" '
			{ split($0, f, ";"); n = split(f[1], h, ",") }
			n >= 3 && h[3] == us && index($0, ";" txt) { ok = 1 }
			END { exit !ok }' "$W/bootlog/boot-0.log" &&
		    _bl="$W/bootlog/boot-0.log"
		if [ "$_rl" != 0 ]; then
			sed 's/^/    readlog: /' "$W/readlog.out"
			_why="read-boot-log failed (rc $_rl)"
		elif [ -z "$_bl" ]; then
			_why="no boot log from this boot on swmdata"
		elif ! cat $_bl | grep -aq "session $_ss: launched" ||
		    ! cat $_bl | grep -aq "screen unlock granted"; then
			_why="no boot log with the session and the lock on swmdata"
		elif ! grep -Eq '^500001 500001 700 \.$' "$W/bootlog/home.ls" ||
		    ! grep -Eq '^500001 500001 [0-7]+ \./(\.mozilla|\.config/mozilla)/firefox/profiles\.ini$' \
		    "$W/bootlog/home.ls" 2>/dev/null; then
			# firefox writes its profile into a home it can write:
			# ~/.config/mozilla (XDG), or ~/.mozilla before it; the
			# home is the session's own, 0700
			sed 's/^/    home: /' "$W/bootlog/home.ls" 2>/dev/null
			_why="firefox left no profile in the world's own home"
		elif ! awk 'NR == 1 { a = $1 } $1 != a || $2 != a { bad = 1 }
		    END { exit bad || NR < 2 }' "$W/bootlog/images.times" \
		    2>/dev/null; then
			# The world ran and powered off: the monitor gave its
			# images back the store's one time.
			sed 's/^/    times: /' "$W/bootlog/images.times" \
			    2>/dev/null
			_why="the image store's times are not one"
		elif _pw=$(point_open_why "$W/bootlog") && [ -n "$_pw" ]; then
			sed 's/^/    points: /' "$W/bootlog/points.list" \
			    2>/dev/null
			_why=$_pw
		elif _pw=$(stale_why "$_t0" "$W/bootlog/mnt.probe" \
		    "$W/bootlog/net.probe" "$W/bootlog/share.probe" \
		    "$W/bootlog/cg.probe") &&
		    [ -n "$_pw" ]; then
			_why=$_pw
		elif _pw=$(probe_why "$W/bootlog/mnt.probe" "$_ss") && [ -n "$_pw" ]; then
			_why=$_pw
		elif _pw=$(net_probe_why "$W/bootlog/net.probe" "$W/bootlog/mnt.probe" "$_ss") && [ -n "$_pw" ]; then
			sed 's/^/    net: /' "$W/bootlog/net.probe" 2>/dev/null
			_why=$_pw
		elif _pw=$(share_why "$W/bootlog/share.probe") && [ -n "$_pw" ]; then
			sed 's/^/    share: /' "$W/bootlog/share.probe" 2>/dev/null
			_why=$_pw
		elif _pw=$(cg_why "$W/bootlog/cg.probe") && [ -n "$_pw" ]; then
			sed 's/^/    cg: /' "$W/bootlog/cg.probe" 2>/dev/null
			_why=$_pw
		else
			cp $_bl "$OUTDIR/"
		fi
	fi
	if [ -n "$_why" ]; then
		echo "verify-appliance-usb[$_u]: FAIL ($_why); log $_log"
		fails=$(( fails + 1 ))
		return
	fi
	if command -v magick >/dev/null 2>&1; then
		for _s in "$_desk" "$_lock" "$_deny" "$_shot" "$_endshot" \
		    "$_icon" "$_unic" "$_f12a" "$_f12b" $_f12c; do
			[ -e "$_s" ] || continue
			magick "$_s" "${_s%.ppm}.png" 2>/dev/null
		done
	fi
	echo "verify-appliance-usb[$_u]: PASS -- handoff initrd consumed, its own config, FDE swmdata + root '$_root' as a $_iso, $_net, no firmware missing, swap on, lock denied then granted, IOMMU strict, swmdata from the boot disk${OTHER_DISK:+, another install's left}${_pd:+, RAM holds no handoff copy, the root read-only, firefox wrote the world's home, the session on the network, ab's container and two VMs share /share by name, chmod and chgrp as Unix over both, vm3 not in it has no route, a point of the home taken as it mounts and read back, the end drawn, F9 shows a held second GPU by doc/gpu.md's row, F12's change saved, no value logged}${_f12c:+, F12's setting back after the first slot's power off}"
}

# stage <name>: the part runs now, alone or with all of them.
stage() { [ "$STAGE" = all ] || [ "$STAGE" = "$1" ]; }

esp_small || { echo "verify-appliance-usb: cannot copy the ESP keys" >&2; exit 1; }
if stage disk; then
	_why=$(home_keys_why)
	if [ -n "$_why" ]; then
		echo "verify-appliance-usb[home keys]: FAIL ($_why)"
		fails=$(( fails + 1 ))
	else
		echo "verify-appliance-usb[home keys]: PASS -- marco and marcob one home key, rescue its own, the decoy none"
	fi
	_why=$(kernels_why)
	if [ -n "$_why" ]; then
		echo "verify-appliance-usb[kernels]: FAIL ($_why)"
		fails=$(( fails + 1 ))
	else
		echo "verify-appliance-usb[kernels]: PASS -- $(cat "$W/kern.n") worlds' kernel stores, each at its master's name, open by its key, the media's index and its signature"
	fi
fi
# The roots: the disk's check, and each world's boot reads its own.
_why=$(roots_why)
if [ -n "$_why" ]; then
	echo "verify-appliance-usb[roots]: FAIL ($_why)"
	fails=$(( fails + 1 ))
elif stage disk; then
	echo "verify-appliance-usb[roots]: PASS -- each slot's config names its world's root, a random name: marco and marcob one, rescue and the decoy their own"
fi
_n=1
for _sl in $SLOTS; do
	_u=${_sl%%:*}; _r=${_sl#*:}; _ss=${_r%%:*}; _iso=${_r#*:}
	_root=$(sed -n "s/^$_u $_ss //p" "$W/roots")
	# The first slot ends with the power button: the boot_log proof.
	! stage "$_u" || boot_world "$_u" "$_ss" "$_iso" "$_root" \
	    "SWM_WPASS$_n" "$([ "$_n" = 1 ] && echo powerdown)"
	_n=$(( _n + 1 ))
done

# A world's name with another world's password: the stub refuses, generically.
if stage crossed; then
	cp "$OVMF_VARS" "$W/vars.fd"
	echo "verify-appliance-usb[marco+decoy-pass]: booting (must be refused)"
	SWM_TEST_PASS="$SWM_WPASS3" timeout 200 "$DRIVER" --img "$IMG" \
	    --$DISK_BUS-disk --ovmf "$OVMF" --vars "$W/vars.fd" $KVM \
	    --expect "username: " --send marco \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "unlock failed" --nogo "ACCESS GRANTED" --timeout 150 \
	    > "$OUTDIR/crossed-boot.log" 2>&1
	if [ $? = 0 ]; then
		echo "verify-appliance-usb[crossed]: PASS -- marco + decoy's password refused at the stub"
	else
		echo "verify-appliance-usb[crossed]: FAIL -- see $OUTDIR/crossed-boot.log"
		fails=$(( fails + 1 ))
	fi
fi

# A run of both phases keeps nothing for a check again: mk/proof.mk's
# legs, which do, take a world's record and RAM verdict when the leg
# passes.
[ "$PHASE" != all ] || for _sl in $SLOTS; do
	! stage "${_sl%%:*}" || rm -f "$OUTDIR/${_sl%%:*}.boot" \
	    "$OUTDIR/${_sl%%:*}.ram.why" "$OUTDIR/${_sl%%:*}.ram.out"
done
[ "$fails" -eq 0 ] || { echo "verify-appliance-usb: $fails FAILED"; exit 1; }
if [ "$STAGE" = all ]; then
	echo "verify-appliance-usb: ALL PASS; shots in $OUTDIR"
else
	echo "verify-appliance-usb[$STAGE]: stage PASS; shots in $OUTDIR"
fi
