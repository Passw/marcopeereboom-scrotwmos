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
# mk-appliance-usb.sh -- the multi-world appliance USB image (metal-ready).
#
# A single GPT disk, dd-able to a USB stick and bootable by UEFI:
#   p1  ESP (FAT)  swmstub as BOOTX64.EFI + keys.wrap (a slot per username) +
#                  the one UKI, sealed per slot, + each slot's sealed world
#                  config + each world's sealed copy of the disk key
#   p2  swmdata    LUKS2 FDE under the shared disk key, XFS inside:
#                  images/<session> -- each world's session image, LUKS2
#                  under keys_data_key(that world's master, <session>)
# Worlds: ab (slot A marco, slot B marcob), decoy, rescue.  Each world has
# its own master, so each opens swmdata but only its own image (a decoy
# cannot open A/B's).  marco and marcob share the A/B master, so they
# share the "ab" session image; the username only picks the world config
# (its own bar color and hostname) and the root image.  rescue is a plain
# world until its tooling does.
# ab and rescue run their session as a container; decoy runs its as a VM
# (the musl swm-vmm and the signed guest-std kernel ride in the UKI, from
# the scrotwmos package), rooted on its decrypted image.
#
# The one UKI build (mkkernel) runs as the invoking user (signify keys);
# sealing, the images and assembly run as root.  Run under sudo -E so
# SWM_WPASS* survive.
#
# usage: sudo -E sh scripts/appliance/mk-appliance-usb.sh
#   env: SWM_WPASS1..4  slot passwords (marco marcob decoy rescue), 8+ chars
#                       (INSTALL_PASSPHRASE_MIN), never argv
#        OUT     image path   (default: build/appliance-usb-m7.img)
#        ROOTFS  source rootfs image (default: ~/session-work.img)
set -eu
umask 077	# the master/disk-key dumps below stay 0600

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
[ -n "$_home" ] || { echo "mk-appliance-usb: cannot resolve invoking user home" >&2; exit 1; }
OUT=${OUT:-$BUILD/appliance-usb-m7.img}
ROOTFS=${ROOTFS:-$_home/session-work.img}
STUB="$BUILD/swmstub/swmstub.efi"
MKKEYS="$BUILD/regress/mkkeys"

[ "$(id -u)" -eq 0 ] || { echo "mk-appliance-usb: run as root (sudo -E)" >&2; exit 1; }
for t in sfdisk losetup mkfs.vfat cryptsetup; do command -v "$t" >/dev/null 2>&1 || { echo "mk-appliance-usb: need $t" >&2; exit 1; }; done
for f in "$STUB" "$MKKEYS" "$ROOTFS" "$BUILD/regress/keys_data_key_file"; do
	[ -e "$f" ] || { echo "mk-appliance-usb: missing $f" >&2; exit 1; }
done
RUNUSER=${SUDO_USER:-root}
asuser() { if [ "$RUNUSER" != root ]; then sudo -u "$RUNUSER" "$@"; else "$@"; fi; }

# The slots: username, bar color, session (= world), how the session is
# isolated, the slot's root image and the home image it mounts ("-": none).
# Consecutive slots with one session are one world: one master, a UKI per
# slot (D2).  /home is sliced off: slot A and slot B each boot their own
# root image, so one is
# the fallback while the other is updated, and both mount the world's one
# home.  Rescue has a home of its own (it reaches the A/B home only when
# prompted for the A/B credential).  The decoy world is a VM
# (decoy: VM default), its home inside its image;
# the others are containers.  Each world with a home has its own random home
# key, sealed under its master only.  Each password comes from SWM_WPASS<n>
# (n = slot order), inherited from the env (never on argv).
SLOTS="marco:#2e8bc0:ab:container:ab.a:ab.home marcob:#8b2e2e:ab:container:ab.b:ab.home decoy:#8b7d2e:decoy:vm:decoy:- rescue:#2e8b57:rescue:container:rescue:rescue.home"
# A home other than the main one is this big; the main home (the first) is
# given the rest of swmdata's room (SWM_ROOM_MB), so nothing is promised that
# is not there.  The installer gives it the rest of the drive.
HOME_SMALL_MB=1024
SWM_ROOM_MB=4096
_u=1
for _w in $SLOTS; do
	eval "_p=\${SWM_WPASS$_u:-}"
	[ -n "$_p" ] || { echo "mk-appliance-usb: SWM_WPASS$_u (${_w%%:*}) not set" >&2; exit 1; }
	_u=$(( _u + 1 ))
done

STAGE=$(mktemp -d /var/tmp/swm-usb-esp.XXXXXX)
UKIDIR=$(mktemp -d /var/tmp/swm-usb-uki.XXXXXX)
CONFDIR=$(mktemp -d /var/tmp/swm-usb-conf.XXXXXX)
KEYDIR=$(mktemp -d /var/tmp/swm-usb-keys.XXXXXX)	# root 0700: masters, disk key
IMGDIR=$(mktemp -d /var/tmp/swm-usb-img.XXXXXX)
SRCMNT=$(mktemp -d /var/tmp/swm-usb-src.XXXXXX)
MNT=$(mktemp -d /var/tmp/swm-usb-mnt.XXXXXX)
LOOP=""
chmod 0755 "$UKIDIR"		# the user writes the UKI
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$UKIDIR" 2>/dev/null || true
cleanup() {
	mountpoint -q "$MNT" 2>/dev/null && umount "$MNT" 2>/dev/null || true
	mountpoint -q "$SRCMNT" 2>/dev/null && umount "$SRCMNT" 2>/dev/null || true
	[ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
	command -v shred >/dev/null 2>&1 && shred -u "$KEYDIR"/* 2>/dev/null || true
	rm -rf "$STAGE" "$UKIDIR" "$CONFDIR" "$KEYDIR" "$IMGDIR"
	rmdir "$MNT" "$SRCMNT" 2>/dev/null || true
}
trap cleanup EXIT INT TERM HUP

mkdir -p "$STAGE/EFI/BOOT"
install -m 0644 "$STUB" "$STAGE/EFI/BOOT/BOOTX64.EFI"

# ---- the UKI (mkkernel as the user), and each slot's world config ----------
# One prebuilt image serves every slot.  What made a slot its own -- its
# dom0.conf, fstab and hostname -- is its world config, which mkkeys seals
# beside the image (SWM_CONFDIR) and the stub serves over the image's
# defaults.
echo "mk-appliance-usb: building the UKI"
asuser sh "$REPO/scripts/mkkernel.sh" -f host >/dev/null
_uki=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
[ -n "$_uki" ] || { echo "mk-appliance-usb: no UKI" >&2; exit 1; }
cp "$_uki" "$UKIDIR/dom0.pe"
# Each slot boots its own root image, /swmdata/images/<root>, keyed
# keys_data_key(master, <root>), and a world with a home mounts it at
# /home/<session>.  A container mounts the decrypted root read-only; a VM
# boots the signed guest-std kernel the dom0 package carries, with the
# decrypted image as its virtio-blk root disk.  Each slot's config has its own
# bar color and hostname.  _pairs gathers the mkkeys world specs ("a,b"
# "pa,pb").
_pairs=""; _cur=""; _wu=""; _wp=""; _sessions=""; _roots=""; _homes=""
_nworld=0; _homeenv=""
for _w in $SLOTS; do
	_user=${_w%%:*}; _rest=${_w#*:}; _color=${_rest%%:*}; _rest=${_rest#*:}
	_sess=${_rest%%:*}; _rest=${_rest#*:}; _iso=${_rest%%:*}
	_rest=${_rest#*:}; _root=${_rest%%:*}; _home=${_rest#*:}
	cat > "$CONFDIR/$_user.conf" <<CONF
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
bar_color		= $_color
bar_format		= $_user (encrypted)   %a %b %e  %H:%M %Z
program[term]		= foot
bind[term]		= MOD+Shift+Return
program[edit]		= gvim
bind[edit]		= MOD+Shift+g
program[ff]		= firefox
bind[ff]		= MOD+Shift+f
program[cr]		= chromium
bind[cr]		= MOD+Shift+c
bind[poweroff]		= XF86PowerOff
# TEST STICK: accept input devices that appear after boot while the metal
# keyboard/touchpad bring-up is debugged, and leave the kernel log on
# swmdata at poweroff (read-boot-log.sh).  Both code defaults are off.
allow_hotplug		= 1
boot_log		= 1
# TEST STICK: MOD+Shift+F9 records what the session sees mounted and whether
# its root takes a write; MOD+Shift+F10 its resolver file, its routes, a
# ping of the gateway (an ICMP datagram socket: ping_group_range, host
# fragment), and what it fetches from the proof's qemu (10.0.2.100,
# qemu_console --net).
# Both into its home, for the stick proof to read back.  Two programs: a
# spawn command is at most BUS_SPAWN_CMD_MAX bytes.
program[probe]		= sh -c 'cat /proc/self/mountinfo > "\$HOME/mnt.probe"; if touch /.probe 2>/dev/null; then echo root-rw; else echo root-ro; fi >> "\$HOME/mnt.probe"'
bind[probe]		= MOD+Shift+F9
program[netprobe]	= sh -c '{ cat /etc/resolv.conf /proc/net/route; ping -c1 -W3 10.0.2.2; for i in 1 2 3 4 5 6 7 8 9 10; do curl -s -m 3 http://10.0.2.100/ && break; sleep 1; done; } > "\$HOME/net.probe" 2>&1'
bind[netprobe]		= MOD+Shift+F10
# TEST STICK, the internet (verify-appliance-web.sh, a test of its own: it
# needs the box online): MOD+Shift+F11 records a real name looked up
# through the dom0's resolver file and the HTTP status of a real page over
# TLS, into its home; MOD+Shift+F12 opens that page in firefox.
program[webprobe]	= sh -c '{ getent hosts en.wikipedia.org; curl -sS -m 20 -o /dev/null -w "%{http_code}\\n" https://en.wikipedia.org/wiki/Main_Page; } > "\$HOME/web.probe" 2>&1'
bind[webprobe]		= MOD+Shift+F11
program[wiki]		= firefox https://en.wikipedia.org/wiki/Main_Page
bind[wiki]		= MOD+Shift+F12
# The dom0 takes a wired address itself (the monitor's DHCP client); the
# container on the host network reads its resolver file through the bind.
dhcp			= 1
session_isolation[$_sess]	= $_iso
session_image[$_sess]	= /swmdata/images/$_root
session_uid[$_sess]	= 500001
session_color[$_sess]	= $_color
workspace_session[1]	= $_sess
workspace_session[2]	= $_sess
CONF
	_roots="$_roots $_root:$_sess:$_home"
	# A new world starts at a new session: its number, and its home.
	if [ "$_sess" != "$_cur" ]; then
		_nworld=$(( _nworld + 1 )); _whome=$_home
		if [ "$_home" != - ]; then
			[ "$_iso" = container ] || {
				echo "mk-appliance-usb: slot '$_user': a" \
				    "$_iso's home is inside its image" >&2
				exit 1; }
			_homes="$_homes $_home:$_nworld"
			_homeenv="$_homeenv SWM_HOME_OUT$_nworld=$KEYDIR/$_home.key"
		fi
	elif [ "$_home" != "$_whome" ]; then
		echo "mk-appliance-usb: slot '$_user': the slots of world" \
		    "'$_sess' name different homes" >&2
		exit 1
	fi
	case $_iso in
	container)
		# The container shares the dom0's network (host) and reads the
		# resolver file the dom0's DHCP client writes, bound read-only.
		cat >> "$CONFDIR/$_user.conf" <<CONF
session_daemon[$_sess]	= /opt/scrotwmd/scrotwmd
session_net[$_sess]	= host
session_gpu[$_sess]	= 0
session_env[$_sess]	= TERM=foot
session_pids_max[$_sess]	= 512
session_mem_max[$_sess]	= 4G
session_mount[$_sess]	= /etc/resolv.conf /etc/resolv.conf ro
CONF
		# The world's home, read-write at /home/<session> inside the
		# read-only root (the launcher's default HOME for a home).
		[ "$_home" = - ] ||
		    printf 'session_home[%s]\t= /swmdata/images/%s\n' \
		    "$_sess" "$_home" >> "$CONFDIR/$_user.conf"
		;;
	vm)
		# No session_kernel: an image VM boots the signed guest-std blob,
		# which the launcher finds and verifies itself in the tree the
		# package lays out under /usr/local.  No session_env (a guest's
		# environment is its own volume's) and no network: the decoy has
		# no NIC.  1G of guest RAM inside the 3G the stick is tested with.
		cat >> "$CONFDIR/$_user.conf" <<CONF
session_daemon[$_sess]	= /usr/local/bin/swm-vmm
session_ram[$_sess]	= 1G
CONF
		;;
	*)
		echo "mk-appliance-usb: slot '$_user': isolation '$_iso'?" >&2
		exit 1 ;;
	esac
	# swmdata by its LUKS2 label (metal has no fixed /dev/vdN); the monitor
	# opens it with the handed-off disk key.
	printf 'LABEL=swmdata /swmdata xfs rw,noexec,crypt\n' > "$CONFDIR/$_user.fstab"
	printf '%s\n' "$_user" > "$CONFDIR/$_user.hostname"
	echo "mk-appliance-usb: world config for '$_user' (world $_sess, bar $_color)"
	if [ "$_sess" = "$_cur" ]; then
		_wu="$_wu,$_user"; _wp="$_wp,$UKIDIR/dom0.pe"
	else
		[ -z "$_cur" ] || _pairs="$_pairs $_wu $_wp"
		_cur=$_sess; _wu=$_user; _wp="$UKIDIR/dom0.pe"
		_sessions="$_sessions $_sess"
	fi
done
_pairs="$_pairs $_wu $_wp"

# ---- seal every world into one keys.wrap + the ESP blobs -----------------
# One disk key for the install, sealed into every world; each world's
# master dumped (TEST/PROVISIONING only, root 0700 dir, shredded on exit) so
# its session image can be keyed from it.  The slots of an A/B world dump
# the same master to the same file.
_env="SWM_CONFDIR=$CONFDIR SWM_DISK_OUT=$KEYDIR/disk.key"
# Each world's home key: random, sealed under that world's master, dumped
# (TEST/PROVISIONING only) for the home image's format.
_env="$_env$_homeenv"
_n=1
for _w in $SLOTS; do
	_sess=${_w#*:*:}; _sess=${_sess%%:*}
	_env="$_env SWM_MASTER_OUT$_n=$KEYDIR/$_sess.master"
	_n=$(( _n + 1 ))
done
# shellcheck disable=SC2086
env $_env "$MKKEYS" -m "$STAGE/keys.wrap" "$STAGE" $_pairs

# ---- each slot's encrypted root image, and the world's home --------------
# A root is keyed keys_data_key(master, <its name>), the name the monitor
# derives from.  One with a home carries the home's mount point,
# /home/<session>.  The home is keyed by the random home key and starts as
# a copy of the rootfs's /etc/skel, owned by the session uid.
mount -o ro "$ROOTFS" "$SRCMNT"
mkdir -p "$IMGDIR/images"
chmod 0755 "$IMGDIR"
for _r in $_roots; do
	_root=${_r%%:*}; _rest=${_r#*:}; _s=${_rest%%:*}; _home=${_rest#*:}
	_mp=""; [ "$_home" = - ] || _mp="/home/$_s"
	MKIMG_MOUNTPOINT="$_mp" sh "$REPO/scripts/appliance/mk-session-image-luks.sh" \
	    "$KEYDIR/$_s.master" "$_root" "$SRCMNT" "$IMGDIR/images/$_root"
done
for _s in $_sessions; do
	shred -u "$KEYDIR/$_s.master" 2>/dev/null || rm -f "$KEYDIR/$_s.master"
done
_skel=$(mktemp -d /var/tmp/swm-usb-skel.XXXXXX)
cp -a "$SRCMNT/etc/skel/." "$_skel/"
_room=$SWM_ROOM_MB; _main=""
for _h in $_homes; do
	_hn=${_h%%:*}
	if [ -z "$_main" ]; then
		_main=$_hn
		continue
	fi
	_room=$(( _room - HOME_SMALL_MB ))
	MKIMG_VOLUME_KEY="$KEYDIR/$_hn.key" MKIMG_OWNER=500001:500001 \
	    sh "$REPO/scripts/appliance/mk-session-image-luks.sh" \
	    - "$_hn" "$_skel" "$IMGDIR/images/$_hn" "${HOME_SMALL_MB}M"
	shred -u "$KEYDIR/$_hn.key" 2>/dev/null || rm -f "$KEYDIR/$_hn.key"
done
if [ -n "$_main" ]; then
	# The main home: the room that is left, less what the filesystem keeps.
	_room=$(( _room - 256 ))
	[ "$_room" -gt 256 ] || { echo "mk-appliance-usb: no room for $_main" >&2
		exit 1; }
	MKIMG_VOLUME_KEY="$KEYDIR/$_main.key" MKIMG_OWNER=500001:500001 \
	    sh "$REPO/scripts/appliance/mk-session-image-luks.sh" \
	    - "$_main" "$_skel" "$IMGDIR/images/$_main" "${_room}M"
	shred -u "$KEYDIR/$_main.key" 2>/dev/null || rm -f "$KEYDIR/$_main.key"
fi
rm -rf "$_skel"
umount "$SRCMNT"

# ---- size + assemble the GPT image --------------------------------------
ESP_MB=$(( $(du -sm "$STAGE" | cut -f1) * 12 / 10 + 32 ))
# What the thin images hold now, plus the room the homes were promised
# (SWM_ROOM_MB), plus slack and the LUKS2 header.
SWM_MB=$(( $(du -sm "$IMGDIR" | cut -f1) + SWM_ROOM_MB + 512 + 16 ))
IMG_MB=$(( ESP_MB + SWM_MB + 8 ))
echo "mk-appliance-usb: ESP ${ESP_MB} + swmdata ${SWM_MB} = ${IMG_MB} MiB"
rm -f "$OUT"
truncate -s "${IMG_MB}M" "$OUT"
sfdisk --quiet "$OUT" <<PART
label: gpt
start=1MiB, size=${ESP_MB}MiB, type=uefi, name="EFI System"
size=${SWM_MB}MiB, type=linux, name="swmdata"
PART
LOOP=$(losetup -f --show -P "$OUT")
_n=0; while [ ! -e "${LOOP}p2" ] && [ "$_n" -lt 50 ]; do sleep 0.1; _n=$(( _n + 1 )); done
[ -e "${LOOP}p2" ] || { echo "mk-appliance-usb: partitions did not appear" >&2; exit 1; }
mkfs.vfat -F 32 -n SWMESP "${LOOP}p1" >/dev/null
mount "${LOOP}p1" "$MNT"; cp -a "$STAGE"/. "$MNT"/; sync; umount "$MNT"
# swmdata straight onto p2: LUKS2 under the disk key, the images copied in.
MK_SWMDATA_KEY="$KEYDIR/disk.key" MK_SWMDATA_POPULATE="$IMGDIR" \
    MK_SWMDATA_REBUILD=1 sh "$REPO/scripts/appliance/mk-swmdata.sh" \
    swmdata "${LOOP}p2"
shred -u "$KEYDIR/disk.key" 2>/dev/null || rm -f "$KEYDIR/disk.key"
# Layer 1 is real: the raw data area of p2 is ciphertext, not XFS.
_magic=$(dd if="${LOOP}p2" bs=512 skip=32768 count=1 2>/dev/null | head -c 4)
[ "$_magic" != XFSB ] || { echo "mk-appliance-usb: swmdata is PLAINTEXT" >&2; exit 1; }
sync
losetup -d "$LOOP"; LOOP=""
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$OUT" 2>/dev/null || true

echo "mk-appliance-usb: done -> $OUT ($(du -h "$OUT" | cut -f1))"
echo "  ESP: swmstub + keys.wrap + per slot the sealed UKI and world config"
echo "       + disk-key blobs for: $SLOTS"
echo "  qemu-test it as ONE disk (verify-appliance-usb.sh), then dd to the USB"
echo "  (verify the device first)."
