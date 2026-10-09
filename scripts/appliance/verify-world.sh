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
# verify-world.sh -- build ONE container world's sealed UKI and prove, in qemu
# through swmstub, that its credential unlocks it, PID-1 mounts its per-world
# disks, the isolated container session launches, and an app runs inside it.
#
# It exercises the REAL appliance path (swmstub -> host UKI -> swm-wl as PID 1
# -> config-driven fstab mount -> container session), NOT the demo.  A per-world
# hostname + bar color make the world visibly distinct in the screenshot.
#
# usage: sh scripts/appliance/verify-world.sh <user> <pass> <hostname> <color> <rootfs.img> <swmdata.img> [outdir]
#   e.g. sh scripts/appliance/verify-world.sh marco banana12 marco rgb:2e/8b/c0 ~/session-work.img ~/swmdata-ab.img
set -u

USER_=${1:?user}; PASS=${2:?pass}; HOST=${3:?hostname}; COLOR=${4:?color, rgb:rr/gg/bb}
ROOTFS=${5:?rootfs.img}; SWMDATA=${6:?swmdata.img}
OUTDIR=${7:-/var/tmp/swmiso/shots/worlds}

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
STUB="$BUILD/swmstub/swmstub.efi"
MKKEYS="$BUILD/regress/mkkeys"
DRIVER="$BUILD/regress/qemu_console"
export LD_PRELOAD=

for f in "$STUB" "$MKKEYS" "$DRIVER" "$OVMF" "$OVMF_VARS" "$ROOTFS" "$SWMDATA"; do
	[ -e "$f" ] || { echo "verify-world: missing $f" >&2; exit 1; }
done
mkdir -p "$OUTDIR"

W=$(mktemp -d /var/tmp/swm-world.XXXXXX)
trap 'rm -rf "$W"' EXIT INT TERM HUP

# Per-world dom0.conf: a container `work` session on ws1, the app suite by
# keybind, and the world's distinct hostname + bar color.
mkdir -p "$W/conf"
cat > "$W/conf/$USER_.conf" <<CONF
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
bar_color		= $COLOR
bar_format		= $HOST:+E:+I   %a %b %e  %H:%M %Z
program[term]		= foot
bind[term]		= MOD+Shift+Return
program[edit]		= gvim
bind[edit]		= MOD+Shift+g
bind[poweroff]		= XF86PowerOff
session_isolation[work]	= container
session_rootfs[work]	= /srv/session-root
session_daemon[work]	= /opt/scrotwmd/scrotwmd
session_net[work]	= host
session_gpu[work]	= 0
session_mount[work]	= /srv/work /home/work rw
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
# The rootfs is rw for now (the container creates its pivot dirs); ro + an
# overlay is the hardening step (OVERLAY_FS is in the kernel for it).
printf '/dev/vdb /srv/session-root xfs rw\n/dev/vdc /srv/work xfs rw,noexec\n' \
    > "$W/conf/$USER_.fstab"
printf '%s\n' "$HOST" > "$W/conf/$USER_.hostname"

# The one UKI; the world config above is sealed beside it (SWM_CONFDIR),
# and the stub serves it over the image's defaults.
echo "verify-world[$USER_]: building the UKI (world host=$HOST, bar $COLOR)"
make -C "$REPO" BUILDDIR="$BUILD" kernel-host >/dev/null 2>&1 ||
    { echo "verify-world[$USER_]: make kernel-host failed" >&2; exit 1; }
UKI=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
[ -n "$UKI" ] || { echo "verify-world[$USER_]: no UKI" >&2; exit 1; }
cp "$UKI" "$W/$USER_.pe"

mkdir -p "$W/esp/EFI/BOOT"
cp "$STUB" "$W/esp/EFI/BOOT/BOOTX64.EFI"
SWM_CONFDIR="$W/conf" SWM_WPASS1="$PASS" "$MKKEYS" -m "$W/esp/keys.wrap" \
    "$W/esp" "$USER_" "$W/$USER_.pe" ||
    { echo "verify-world[$USER_]: mkkeys failed" >&2; exit 1; }

cp "$OVMF_VARS" "$W/vars.fd"
KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
SHOT="$OUTDIR/$USER_.ppm"
rm -f "$SHOT"
echo "verify-world[$USER_]: booting (ESP + rootfs + swmdata), unlocking $USER_"
SWM_TEST_PASS="$PASS" timeout 280 "$DRIVER" --esp "$W/esp" --ovmf "$OVMF" \
    --vars "$W/vars.fd" $KVM --disk "$ROOTFS" --disk "$SWMDATA" \
    --expect "username: " --send "$USER_" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "work: launched" --nogo "launch failed" --timeout 220 --settle 6 \
    --key "meta_l shift ret" --key "meta_l shift g" \
    --shot "$SHOT" > "$W/boot.log" 2>&1
rc=$?

if [ "$rc" = 0 ]; then
	command -v magick >/dev/null 2>&1 && magick "$SHOT" "${SHOT%.ppm}.png" 2>/dev/null
	echo "verify-world[$USER_]: PASS -- container launched; shot ${SHOT%.ppm}.png"
else
	echo "verify-world[$USER_]: FAIL (rc=$rc)"
	grep -aiE 'session|container|cgroup|rootfs|EXIT_|handshake|launch|FAIL|error|panic' "$W/boot.log" | tail -20
	exit 1
fi
