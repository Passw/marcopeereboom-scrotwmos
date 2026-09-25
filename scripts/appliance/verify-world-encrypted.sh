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
# verify-world-encrypted.sh -- the END TO END demo: boot dom0 in qemu through
# swmstub and prove a container launches from an ENCRYPTED session image.  The
# WHOLE chain runs: swmstub prompts + unwraps the world master + emits the boot
# handoff (appended initrd) -> dom0 monitor reads the handoff, derives
# keys_data_key(master,"work"), opens /swmdata/images/work ioctl-only (dm-crypt,
# LUKS2 at offset 32768) -> the container mounts the decrypted XFS and runs.
#
# The one master is SHARED: mkkeys wraps it into keys.wrap AND dumps it (TEST
# env SWM_MASTER_OUT1) so this script can format the image with the matching
# keys_data_key.  Layer 1 too: swmdata itself is LUKS2 under the shared disk
# key, which mkkeys seals per world on the ESP and dumps (SWM_DISK_OUT);
# the stub hands it to the monitor, which opens and mounts swmdata before it
# serves a request.  Root only (loop + cryptsetup + qemu).  Runs on the box.
#
# Run this as the NORMAL USER (like verify-world.sh) -- mkkernel signs with the
# user's ~/.scrotwmos/signify keys, so it must NOT run as root.  The few steps
# that need root (loop mount, cryptsetup, mounting the data disk) are sudo'd
# individually; passwordless sudo is required.
#
# usage: sh verify-world-encrypted.sh <user> <pass> <hostname> <#color> <src-rootfs.img> [outdir]
#   e.g. sh scripts/appliance/verify-world-encrypted.sh marco banana12 marco '#b02e8b' ~/session-work.img
set -u

USER_=${1:?user}; PASS=${2:?pass}; HOST=${3:?hostname}; COLOR=${4:?#color}
SRCIMG=${5:?src-rootfs.img}
OUTDIR=${6:-/var/tmp/swmiso/shots/worlds-enc}

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
STUB="$BUILD/swmstub/swmstub.efi"
MKKEYS="$BUILD/regress/mkkeys"
DRIVER="$BUILD/regress/qemu_console"
export LD_PRELOAD=

[ "$(id -u)" -ne 0 ] || { echo "verify-world-encrypted: run as the USER, not root (mkkernel signs with your keys); root steps are sudo'd" >&2; exit 1; }
sudo -n true 2>/dev/null || { echo "verify-world-encrypted: passwordless sudo required" >&2; exit 1; }
for f in "$STUB" "$MKKEYS" "$DRIVER" "$OVMF" "$OVMF_VARS" "$SRCIMG" \
    "$BUILD/regress/keys_data_key_file"; do
	[ -e "$f" ] || { echo "verify-world-encrypted: missing $f" >&2; exit 1; }
done
mkdir -p "$OUTDIR"

W=$(mktemp -d /var/tmp/swm-world-enc.XXXXXX)
SRCMNT="$W/src"; SWMMNT="$W/swm"; mkdir -p "$SRCMNT" "$SWMMNT"
cleanup() {
	sudo umount "$SRCMNT" 2>/dev/null || true
	sudo umount "$SWMMNT" 2>/dev/null || true
	command -v shred >/dev/null 2>&1 && shred -u "$W/master.bin" "$W/disk.key" 2>/dev/null || true
	rm -rf "$W" 2>/dev/null || sudo rm -rf "$W"	# work.luks is root-owned
}
trap cleanup EXIT INT TERM HUP

# The world config: a container `work` whose rootfs is the ENCRYPTED image.
# session_image is mutually exclusive with session_rootfs -- this is the only
# line that differs from the plaintext verify-world.sh demo.
mkdir -p "$W/conf"
cat > "$W/conf/$USER_.conf" <<CONF
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
bar_color		= $COLOR
bar_format		= $HOST (encrypted)   %a %b %e  %H:%M %Z
program[term]		= foot
bind[term]		= MOD+Shift+Return
program[edit]		= gvim
bind[edit]		= MOD+Shift+g
bind[poweroff]		= XF86PowerOff
session_isolation[work]	= container
session_image[work]	= /swmdata/images/work
session_daemon[work]	= /opt/scrotwmd/scrotwmd
session_net[work]	= host
session_gpu[work]	= 0
session_env[work]	= HOME=/home/work
session_env[work]	= USER=work
session_env[work]	= TERM=foot
session_pids_max[work]	= 512
session_mem_max[work]	= 4G
session_uid[work]	= 500001
session_color[work]	= $COLOR
workspace_session[1]	= work
workspace_session[2]	= work
CONF
# One data disk holds the image store: the FDE swmdata, found by its LUKS2
# label, opened by the monitor (crypt) and mounted at /swmdata so the monitor
# finds /swmdata/images/work (SESSION_IMAGE_ROOT).
printf 'LABEL=swmdata /swmdata xfs rw,noexec,crypt\n' > "$W/conf/$USER_.fstab"
printf '%s\n' "$HOST" > "$W/conf/$USER_.hostname"

# The UKI is the one prebuilt image; the world config above rides beside it,
# sealed (SWM_CONFDIR), and the stub serves it over the image's defaults.
echo "verify-world-encrypted[$USER_]: building the UKI (world host=$HOST)"
sh "$REPO/scripts/mkkernel.sh" -f host >/dev/null 2>&1 ||
    { echo "verify-world-encrypted: mkkernel failed" >&2; exit 1; }
UKI=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
[ -n "$UKI" ] || { echo "verify-world-encrypted: no UKI" >&2; exit 1; }
cp "$UKI" "$W/$USER_.pe"

# keys.wrap + sealed UKI, and DUMP the world master (TEST only) so the image can
# be formatted with the matching keys_data_key.
mkdir -p "$W/esp/EFI/BOOT"
cp "$STUB" "$W/esp/EFI/BOOT/BOOTX64.EFI"
SWM_CONFDIR="$W/conf" SWM_WPASS1="$PASS" SWM_MASTER_OUT1="$W/master.bin" \
    SWM_DISK_OUT="$W/disk.key" \
    "$MKKEYS" -m "$W/esp/keys.wrap" "$W/esp" "$USER_" "$W/$USER_.pe" ||
    { echo "verify-world-encrypted: mkkeys failed" >&2; exit 1; }

# Build the encrypted image from the source rootfs's contents (root steps).
echo "verify-world-encrypted[$USER_]: formatting the encrypted work image"
sudo mount -o ro "$SRCIMG" "$SRCMNT" ||
    { echo "verify-world-encrypted: cannot mount $SRCIMG" >&2; exit 1; }
sudo sh "$REPO/scripts/appliance/mk-session-image-luks.sh" \
    "$W/master.bin" work "$SRCMNT" "$W/work.luks" ||
    { echo "verify-world-encrypted: image build failed" >&2; exit 1; }
sudo umount "$SRCMNT"
shred -u "$W/master.bin" 2>/dev/null || rm -f "$W/master.bin"

# Lay the image onto a fresh FDE swmdata disk at images/work (root-owned):
# LUKS2 under the disk key, XFS inside (mk-swmdata.sh, the dom0 layout).
LUKS_MIB=$(sudo du -sm "$W/work.luks" | cut -f1)
SWM_MIB=$(( LUKS_MIB + 512 ))
echo "verify-world-encrypted[$USER_]: FDE swmdata disk ${SWM_MIB}M holding images/work"
sudo mkdir -p "$SWMMNT/images"
sudo cp "$W/work.luks" "$SWMMNT/images/work"
sudo chown 0:0 "$SWMMNT/images/work"
sudo chmod 0600 "$SWMMNT/images/work"
sudo env MK_SWMDATA_KEY="$W/disk.key" MK_SWMDATA_POPULATE="$SWMMNT" \
    MK_SWMDATA_REBUILD=1 sh "$REPO/scripts/appliance/mk-swmdata.sh" \
    swmdata "$W/swmdata.img" "${SWM_MIB}M" ||
    { echo "verify-world-encrypted: swmdata build failed" >&2; exit 1; }
shred -u "$W/disk.key" 2>/dev/null || rm -f "$W/disk.key"
# qemu (as the user) must be able to read/write the data disk it boots.
sudo chown "$(id -u):$(id -g)" "$W/swmdata.img"
# Layer 1 is real: the data area on the raw disk is ciphertext, not XFS.
_magic=$(dd if="$W/swmdata.img" bs=512 skip=32768 count=1 2>/dev/null |
    head -c 4)
[ "$_magic" != XFSB ] ||
    { echo "verify-world-encrypted: swmdata is PLAINTEXT at the data offset" >&2; exit 1; }

cp "$OVMF_VARS" "$W/vars.fd"
KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
SHOT="$OUTDIR/$USER_.ppm"; rm -f "$SHOT"
echo "verify-world-encrypted[$USER_]: booting; unlock -> handoff -> decrypt image -> container"
# After the container launches, spawn foot + gvim in its workspace so the shot
# shows the live ENCRYPTED desktop.  Then the LOCK leg: lock
# (MODSHIFT+Delete), type a WRONG password (monitor must deny, screen stays
# locked), then the world password (monitor must grant, desktop returns).
# The monitor logs each verdict; the grep below checks deny-then-grant.
case $PASS in *[!a-z0-9]*)
	echo "verify-world-encrypted: the lock leg types [a-z0-9] only" >&2; exit 1;;
esac
DESK="$OUTDIR/$USER_-desktop.ppm"; LOCKED="$OUTDIR/$USER_-locked.ppm"
DENIED="$OUTDIR/$USER_-denied.ppm"; rm -f "$DESK" "$LOCKED" "$DENIED"
SWM_TEST_PASS="$PASS" SWM_TEST_WRONG="wrong${PASS}x" \
    timeout 400 "$DRIVER" --esp "$W/esp" --ovmf "$OVMF" \
    --vars "$W/vars.fd" $KVM --disk "$W/swmdata.img" \
    --expect "username: " --send "$USER_" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "work: launched" --nogo "launch failed" --timeout 260 --settle 12 \
    --key "meta_l shift ret" --key "meta_l shift g" --keyshot "$DESK" \
    --key "meta_l shift delete" --keyshot "$LOCKED" \
    --type-env SWM_TEST_WRONG --keyshot "$DENIED" \
    --type-env SWM_TEST_PASS \
    --shot "$SHOT" > "$W/boot.log" 2>&1
rc=$?
# Keep the log either way: a PASS still needs its evidence.
cp "$W/boot.log" "$OUTDIR/$USER_-boot.log" 2>/dev/null || true

# Layer 1: the monitor opened and mounted swmdata with the handed-off key.
if [ "$rc" = 0 ] && ! grep -aq 'mounted LABEL=swmdata .*crypt' "$W/boot.log"; then
	echo "verify-world-encrypted[$USER_]: layer-1 FAIL: swmdata not mounted" \
	    "from the FDE disk" >&2
	rc=5
fi

# The lock verdicts, in order: exactly one deny, then one grant.  Each is
# the END of a serial line (anchored at $, after the CR is stripped); what
# precedes it on that line may be other output interleaved into the console,
# so only the suffix is matched.  A "(throttled)" or "(no screen verifier)"
# deny is kept whole, so it can never pass as a plain one.
verdicts=$(tr -d '\r' < "$W/boot.log" |
    grep -aE 'monitor: screen unlock (granted|denied( \([a-z ]+\))?)$' |
    sed 's/.*monitor: screen unlock //' | tr '\n' ',')
if [ "$rc" = 0 ] && [ "$verdicts" != "denied,granted," ]; then
	echo "verify-world-encrypted[$USER_]: lock leg FAIL: verdicts '$verdicts'" \
	    "(want 'denied,granted,')" >&2
	rc=4
fi
# The screen must actually change: the desktop is not the lock cover, and
# after the grant the desktop is back, not the cover.  cmp exits 1 when the
# two differ, 0 when identical, 2 when a shot is missing: only 1 passes.
shot_differs() {
	cmp -s "$1" "$2"
	[ $? -eq 1 ]
}
if [ "$rc" = 0 ] && ! shot_differs "$DESK" "$LOCKED"; then
	echo "verify-world-encrypted[$USER_]: lock leg FAIL: the locked shot" \
	    "is the desktop shot (or one is missing)" >&2
	rc=4
fi
if [ "$rc" = 0 ] && ! shot_differs "$SHOT" "$LOCKED"; then
	echo "verify-world-encrypted[$USER_]: lock leg FAIL: the final shot" \
	    "is still the locked shot (or one is missing)" >&2
	rc=4
fi

if [ "$rc" = 0 ]; then
	if command -v magick >/dev/null 2>&1; then
		for s in "$DESK" "$LOCKED" "$DENIED" "$SHOT"; do
			magick "$s" "${s%.ppm}.png" 2>/dev/null
		done
	fi
	echo "verify-world-encrypted[$USER_]: PASS -- container ran from an ENCRYPTED image;" \
	    "lock denied the wrong password and granted the world password"
	echo "  shots ${DESK%.ppm}.png ${LOCKED%.ppm}.png ${DENIED%.ppm}.png ${SHOT%.ppm}.png"
	echo "  log $OUTDIR/$USER_-boot.log"
else
	echo "verify-world-encrypted[$USER_]: FAIL (rc=$rc); full boot log: $OUTDIR/$USER_-boot.log"
	grep -aiE 'session|container|image|dmcrypt|monitor|handoff|cgroup|rootfs|EXIT_|launch|FAIL|error|panic|luks|crypt|swmdata|/swmdata|unlock|username|password' "$W/boot.log" | tail -40
	exit 1
fi
