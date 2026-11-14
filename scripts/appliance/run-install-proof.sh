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
# run-install-proof.sh -- the install media, proved in qemu: it installs a
# dom0 with worlds onto a blank disk, and every world of that disk opens.
#
# Phase 1: the media image (make install-media) boots under OVMF as a USB
#   stick on xHCI, as it boots from the stick; a blank NVMe disk is the
#   target.  The plan and the passwords file come by fw_cfg (test only):
#   the stick's worlds -- A/B (marco, marcob; shell and firefox; its own
#   container session and three VM sessions, vm1, vm2 and vm3, on
#   workspaces 2, 3 and 4; its share, its own, vm1 and vm2 put in it and
#   vm3 not), the decoy (a VM), rescue -- on the NVMe disk.
#   The installer takes qemu's user-network lease and fetches the worlds'
#   packages from the mirror (the one proof that needs the network).
#   It must say
#   INSTALL OK and power off: the kernel's "reboot: Power down", qemu's
#   exit 0.
# Phase 2: the full verifier (verify-appliance-usb.sh) on the disk it laid
#   down: every slot through the stub, its world, its session, the lock,
#   the IOMMU, the probes, the RAM scan, a wrong password refused.
#   Then again with that disk as a USB stick, another install's disk
#   beside it from power-on (a LUKS2 swmdata of its own key): every
#   world opens the stick's swmdata, the one on the disk the stub
#   booted from, and names the other as not taken.
#
# BASE=byol: the media lays a byol instead (a login, the shell set, its
#   one password by fw_cfg or swm/passphrase, no passwords file), and
#   phase 2 boots the disk through its amber stub on a NIC, the login
#   typed at the stub's prompts, then opens its root with the password
#   and reads it: swm-wl came up on its display, dhcpcd took a lease
#   (byol is on the host's DHCP), the login is bash, a getty asked for a
#   login on the serial console, the session essentials, the shell and
#   rescue sets and swm-wl's runtime are there, and swmtool on the PATH is
#   the tree's static one, and runs.
#
# Files only: the target is a file; no real disk is touched.  The whole run
# is in <outdir>/proof.log; the live system's packages in
# <outdir>/live-packages.txt.
#
# usage: sh scripts/appliance/run-install-proof.sh [outdir]
#   env: MEDIA  the media image (default build/install-media.img)
#        LIVE   its live system, for the package list (default
#               build/media/live beside MEDIA)
#        DISK   the target disk file, made new (default: in the run's
#               temporary directory, removed at the end)
#        KEEP_DISK=1  keep the target disk; its path is said at the end
#        DISK_GB its size (default 24: swap is RAM-sized, and swmdata
#                holds every world's images and kernel store)
#        MIRROR the repo the installer fetches the worlds' packages from
#               (default the installer's, repo-fastly.voidlinux.org)
#        BASE   dom0 (default) or byol
#        PHASE2=0  phase 2 not run: the update proof right after the
#               install (phase 4's kernels then find no boot log: no
#               boot came before it)
#        STICK=1  the plan (unattended = yes, disk = only) and the
#               passwords on a copy of the stick, swm/plan and
#               swm/passwords, not by fw_cfg: the media's unattended
#               install, as on metal
#        UPDATE=1  then the update proof (dom0): a release and media of
#               the worlds' repo at revision 2 (make release,
#               make install-media), booted on the installed disk with
#               the worlds to update by fw_cfg: swmtool update-root in each
#               world (marco's, rescue's, the decoy's), each root's agent
#               then scrotwmd-0.*_2, and swmtool update-boot by its one
#               credential (B left: rescue, the decoy, and marco's B as
#               it is); and the full verifier again: every world, B too,
#               still opens

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
LIVE="${LIVE:-$(dirname "$MEDIA")/media/live}"
OUTDIR="${1:-$BUILD/install-proof}"
KEEP_DISK="${KEEP_DISK:-0}"
DISK_GB="${DISK_GB:-24}"
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
# The machine's NIC, the one every boot of its disk has, as qemu_console
# --net gives it: qemu's e1000e with no option ROM, behind a root port of
# its own at slot 0x10 (0000:01:00.0, a bus reset its own), so the
# install's record of its "no ROM image" holds when the verifier boots
# the disk and the TEST release gives it whole to the net VM.
NIC="-device pcie-root-port,id=rpn,chassis=8,x-speed=5,slot=8,hotplug=off,addr=0x10
    -device e1000e,netdev=n0,rombar=0,bus=rpn,addr=0x0"
BASE="${BASE:-dom0}"
STICK="${STICK:-0}"
# The test passwords, in the verifier's slot order.
export SWM_WPASS1=banana12 SWM_WPASS2=cherry12 SWM_WPASS3=decoy123 \
    SWM_WPASS4=rescue12
unset LD_PRELOAD

die() { echo "run-install-proof: $*" >&2; exit 1; }
case $BASE in dom0 | byol) ;; *) die "BASE=$BASE: dom0 or byol" ;; esac
[ "$(id -u)" -ne 0 ] || die "run as the user"
# Everything both phases need, before the hour phase 1 takes.
for _f in "$MEDIA" "$OVMF" "$OVMF_VARS" "$BUILD/regress/qemu_console" \
    "$BUILD/regress/handoff_scan" "$BUILD/regress/keys_open_disk"; do
	[ -e "$_f" ] || die "missing $_f"
done
[ -e /dev/kvm ] || die "no /dev/kvm (the installs are too slow without)"
for _t in cryptsetup sfdisk; do
	command -v $_t > /dev/null 2>&1 ||
	    die "no $_t (phase 2 makes another install's disk with it)"
done
sudo -n true 2>/dev/null ||
    die "sudo -n refused (phase 2 reads the ESP and swmdata with it)"
mkdir -p "$OUTDIR"
# Nothing of an earlier run is taken for this one's.
rm -f "$OUTDIR"/boot-*.log "$OUTDIR"/*-boot.log "$OUTDIR"/*.ppm \
    "$OUTDIR"/*.png "$OUTDIR/install.serial" "$OUTDIR/live-packages.txt"
W=$(mktemp -d /var/tmp/swm-install-proof.XXXXXX)
DISK="${DISK:-$W/target.img}"
SERIAL="$OUTDIR/install.serial"
QPID=
NBPID=
TPID=
LOOP=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null || true
	[ -z "$NBPID" ] || kill "$NBPID" 2>/dev/null || true
	if [ -n "$LOOP" ]; then
		sudo -n umount "$W/root" 2>/dev/null || true
		[ ! -e /dev/mapper/swmproofroot ] ||
		    sudo -n cryptsetup close swmproofroot 2>/dev/null || true
		sudo -n losetup -d "$LOOP" 2>/dev/null || true
	fi
	# A kept disk outside W outlives W; one in it keeps W, the rest gone.
	if [ "$KEEP_DISK" = 1 ]; then
		case $DISK in
		"$W"/*)	rm -f "$W/plan" "$W/pw" "$W/passphrase" \
			    "$W/vars.fd" "$W/log" "$W/stick.img" ;;
		*)	rm -rf "$W" ;;
		esac
		echo "run-install-proof: the target disk is kept: $DISK"
	else
		rm -rf "$W"
	fi
	# The log's tee sees its end once qemu is gone.
	[ -z "$TPID" ] || { exec 1>&3 2>&4; wait "$TPID"; }
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The whole run, to the terminal and to proof.log.
mkfifo "$W/log"
tee "$OUTDIR/proof.log" < "$W/log" &
TPID=$!
exec 3>&1 4>&2 > "$W/log" 2>&1

if [ -d "$LIVE/var/db/xbps" ] && command -v xbps-query > /dev/null; then
	xbps-query -r "$LIVE" -l > "$OUTDIR/live-packages.txt" ||
	    die "xbps-query -r $LIVE failed"
	echo "run-install-proof: the live system: $(wc -l < "$OUTDIR/live-packages.txt") packages ($OUTDIR/live-packages.txt)"
else
	echo "run-install-proof: no live system at $LIVE: no package list"
fi

if [ "$BASE" = byol ]; then
	# byol's one password, marco's: the plan holds its hash at the
	# install's cost (INSTALL_HASH_ROUNDS); the password itself goes by
	# fw_cfg or swm/passphrase, and the stub, the root and the login
	# take it.
	_salt="rounds=1000000\$$(openssl rand -hex 8)"
	_hash=$(printf '%s\n' "$SWM_WPASS1" |
	    openssl passwd -6 -salt "$_salt" -stdin) ||
	    die "openssl passwd -6 failed"
	printf '%s\n' "base = byol" "keyboard = us" "disk = /dev/nvme0n1" \
	    "timezone = UTC" "hostname = orchard" "user = marco" \
	    "password_hash = $_hash" "packages = shell" \
	    "serial_console = ttyS0,115200" \
	    "repo = https://repo-fastly.voidlinux.org/current" > "$W/plan"
	( umask 077; printf '%s\n' "$SWM_WPASS1" > "$W/passphrase" )
else
	cat > "$W/plan" <<'EOF'
base = dom0
keyboard = us
disk = /dev/nvme0n1
timezone = UTC
hostname = orchard
repo = https://repo-fastly.voidlinux.org/current
allow_hotplug = yes
world[ab] = ab
world_users[ab] = marco,marcob
world_packages[ab] = shell,firefox
world_share[ab] = yes
world_session[vm1] = ab
world_session_kind[vm1] = vm
world_session_ws[vm1] = 2
world_session_packages[vm1] = shell
world_session_share[vm1] = yes
world_session[vm2] = ab
world_session_kind[vm2] = vm
world_session_ws[vm2] = 3
world_session_packages[vm2] = shell
world_session_share[vm2] = yes
world_session[vm3] = ab
world_session_kind[vm3] = vm
world_session_ws[vm3] = 4
world_session_packages[vm3] = shell
world_session[box] = ab
world_session_kind[box] = container
world_session_ws[box] = 5
world_session_packages[box] = shell
world[decoy] = decoy
world_users[decoy] = decoy
world[rescue] = rescue
world_users[rescue] = rescue
EOF
fi
# The worlds' packages from MIRROR, when named: a slow mirror is the
# proof's hour.
[ -z "${MIRROR:-}" ] || sed -i "s|^repo = .*|repo = $MIRROR|" "$W/plan"
( umask 077; printf 'marco %s\nmarcob %s\ndecoy %s\nrescue %s\n' \
    "$SWM_WPASS1" "$SWM_WPASS2" "$SWM_WPASS3" "$SWM_WPASS4" > "$W/pw" )
cp "$OVMF_VARS" "$W/vars.fd"
rm -f "$DISK"
truncate -s "${DISK_GB}G" "$DISK"

# A byol takes no passwords file, it has no worlds: its one password.
PWCFG="name=opt/swmpass,file=$W/pw"
[ "$BASE" = dom0 ] || PWCFG="name=opt/swmpassphrase,file=$W/passphrase"
# By fw_cfg, or STICK=1: on a copy of the stick, as a user puts them
# there, and nothing by fw_cfg.
PLANCFG="name=opt/swmplan,file=$W/plan"
TAKEN='swm-install: PLAN.*: fw_cfg'
if [ "$STICK" = 1 ]; then
	sed -i 's|^disk = .*|disk = only|' "$W/plan"
	echo "unattended = yes" >> "$W/plan"
	cp "$MEDIA" "$W/stick.img"
	MEDIA=$W/stick.img
	sudo -n sh -uc '
		loop=$(losetup -fP --show "$1") || exit 1
		mnt=$(mktemp -d) rc=0 n=0
		while [ ! -b "${loop}p1" ] && [ $n -lt 50 ]; do
			sleep 0.1; n=$((n + 1)); done
		{ mount "${loop}p1" "$mnt" && mkdir -p "$mnt/swm" &&
		  cp "$2" "$mnt/swm/plan" &&
		  { [ -z "$3" ] || cp "$3" "$mnt/swm/passwords"; } &&
		  { [ -z "$4" ] || cp "$4" "$mnt/swm/passphrase"; } &&
		  sync; } || rc=1
		umount "$mnt" 2>/dev/null
		rmdir "$mnt"
		losetup -d "$loop"
		exit $rc' sh "$W/stick.img" "$W/plan" \
	    "$([ "$BASE" = dom0 ] && echo "$W/pw")" \
	    "$([ "$BASE" = byol ] && echo "$W/passphrase")" ||
	    die "the plan not put on the stick's copy"
	PLANCFG=
	PWCFG=
	TAKEN='swm-install: PLAN: stick, unattended'
fi
# The plan installed onto the blank disk $1, its serial log $2, its
# firmware's vars $3.
install_disk() {
	DISK=$1 SERIAL=$2 VARS=$3
	rm -f "$SERIAL"
# The install fetches the worlds' packages: allow it an hour, in a
# machine slot (slot.sh).
sh "$REPO/scripts/appliance/slot.sh" \
    timeout 3600 qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 4 \
    -m 6G \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,format=raw,file="$VARS" \
    -device qemu-xhci \
    -drive if=none,id=media,format=raw,readonly=on,file="$MEDIA" \
    -device usb-storage,drive=media,removable=on,bootindex=0 \
    -drive if=none,id=target,format=raw,file="$DISK" \
    -device nvme,drive=target,serial=swmtarget \
    -netdev user,id=n0 $NIC \
    ${PLANCFG:+-fw_cfg} ${PLANCFG:+"$PLANCFG"} \
    ${PWCFG:+-fw_cfg} ${PWCFG:+"$PWCFG"} \
    -display none -serial file:"$SERIAL" -no-reboot &
QPID=$!
# A failure is said at once, and the installer then waits at a shell: stop
# there.  The plan must be taken (by fw_cfg, or from the stick) within
# five minutes, or the media fell into the wizard, which no one answers.
# The five minutes start when qemu opens its serial, past a slot's wait.
_t=0
while kill -0 "$QPID" 2>/dev/null; do
	[ -e "$SERIAL" ] || { sleep 5; continue; }
	if grep -aq 'swm-install: INSTALL FAILED' "$SERIAL" 2>/dev/null; then
		tail -30 "$SERIAL"
		die "phase 1: INSTALL FAILED (see $SERIAL)"
	fi
	[ "$_t" -lt 300 ] || grep -aq "$TAKEN" "$SERIAL" 2>/dev/null || {
		tail -30 "$SERIAL" 2>/dev/null
		die "phase 1: the plan was not taken in 5 minutes (see $SERIAL)"
	}
	sleep 5
	_t=$(( _t + 5 ))
done
_rc=0
wait "$QPID" || _rc=$?
QPID=
[ "$_rc" -ne 124 ] ||
    die "phase 1: the install did not finish in an hour (see $SERIAL)"
grep -a 'swm-install:' "$SERIAL" | tail -5
grep -aq 'swm-install: INSTALL OK' "$SERIAL" ||
    die "phase 1: no INSTALL OK, qemu exit $_rc (see $SERIAL)"
# And then the power-off, as media-init does it: the kernel powers down
# (sysrq), and qemu ends on it cleanly.
[ "$_rc" -eq 0 ] ||
    die "phase 1: INSTALL OK, but qemu exited $_rc (see $SERIAL)"
grep -aq 'reboot: Power down' "$SERIAL" ||
    die "phase 1: INSTALL OK, but the kernel did not power down (see $SERIAL)"
}
echo "run-install-proof: phase 1 -- install a $BASE onto a blank ${DISK_GB} GiB NVMe disk"
# A dom0's second box, beside the first: the same plan installed again,
# so the same world and password under keys of its own, for time
# travel's dead-box restore (its newbox leg, in travel-net).  Its own
# qemu stopped when the run is.
if [ "$BASE" = dom0 ]; then
	NEWBOX=$W/newbox.img
	truncate -s "${DISK_GB}G" "$NEWBOX"
	cp "$OVMF_VARS" "$W/newbox.vars"
	( trap '[ -z "$QPID" ] || kill "$QPID" 2>/dev/null; exit 1' TERM
	  install_disk "$NEWBOX" "$OUTDIR/newbox-install.log" \
	      "$W/newbox.vars" ) > "$OUTDIR/newbox-install.out" 2>&1 &
	NBPID=$!
fi
install_disk "$DISK" "$SERIAL" "$W/vars.fd"
[ -z "$NBPID" ] || wait "$NBPID" ||
    die "phase 1: the second install failed (see $OUTDIR/newbox-install.out)"
NBPID=
echo "run-install-proof: phase 1 PASS -- installed"

if [ "$BASE" = byol ]; then
	echo "run-install-proof: phase 2 -- boot the byol, then read its disk"
	BSERIAL="$OUTDIR/byol-boot.log"
	rm -f "$BSERIAL"
	cp "$OVMF_VARS" "$W/vars.fd"
	# The stub's login typed at its prompts, marco's password from the
	# environment (off argv), as test_boot types it; dracut must ask
	# nothing.  Then the serial getty's login, and two and a half
	# minutes for dhcpcd's lease, swm-wl to start and the page cache to
	# reach the disk: the boot is cut off, and the root's log replayed
	# at the mount, where the lease and swm-wl's log are read.
	timeout 600 "$BUILD/regress/qemu_console" --img "$DISK" --nvme-disk \
	    --ovmf "$OVMF" --vars "$W/vars.fd" --net --nic e1000e --vga-std \
	    --mem 4096 \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_WPASS1 \
	    --nogo "Enter passphrase for" \
	    --done "orchard login:" --timeout 480 --wait 150 \
	    > "$BSERIAL" 2> "$W/byol-driver.log" ||
	    { sed 's/^/    /' "$W/byol-driver.log" | tail -10
	      die "phase 2: the byol did not boot through its stub (see" \
		  "$BSERIAL)"; }
	LOOP=$(sudo -n losetup -fP --show "$DISK") || die "losetup $DISK"
	sudo -n udevadm settle
	# The root is LUKS: opened with byol's one password, then read.
	_dev=$(sudo -n blkid -o device -t TYPE=crypto_LUKS "$LOOP"p*) ||
	    die "phase 2: no LUKS root on $DISK"
	printf '%s' "$SWM_WPASS1" | sudo -n cryptsetup open --key-file - \
	    "$_dev" swmproofroot ||
	    die "phase 2: the password did not open $_dev"
	mkdir -p "$W/root"
	sudo -n mount -o ro /dev/mapper/swmproofroot "$W/root" ||
	    die "mount the root"
	R=$W/root
	_fail=0
	# check <what> <command>: said either way; a failure fails the phase.
	check() {
		_what=$1
		shift
		if "$@"; then
			echo "run-install-proof: ok: $_what"
		else
			echo "run-install-proof: FAIL: $_what"
			_fail=1
		fi
	}
	# has <file>...: each there and executable.
	has() {
		for _b in "$@"; do
			[ -x "$R/usr/bin/$_b" ] || return 1
		done
	}
	check "swm-wl came up on its display" sudo -n grep -q \
	    "Running on Wayland display" "$R/var/log/swm-wl.log"
	check "dhcpcd took a lease (byol is on the host's DHCP)" sudo -n sh -c \
	    'ls "$1"/var/db/dhcpcd/*.lease' sh "$R"
	check "the login is marco, with bash" grep -q "^marco:.*:/bin/bash$" \
	    "$R/etc/passwd"
	check "the session essentials: bash, loksh, foot, wmenu, grim, zstd, xz, bzip2, curl, vim, tmux, rsync, less" \
	    has bash ksh foot wmenu grim zstd xz bzip2 curl vim tmux rsync less
	check "the shell set: tmux, vim, git, rg" has tmux vim git rg
	check "the rescue set: cryptsetup, ddrescue, nvme, parted" \
	    has cryptsetup ddrescue nvme parted
	check "swm-wl's runtime: wlroots 0.20" sh -c \
	    'ls "$1"/usr/lib/libwlroots-0.20.so*' sh "$R"
	check "swmtool on the PATH: the tree's static one, and it runs" \
	    sh -c '[ "$(readlink "$1/usr/local/bin/swmtool")" = \
	    /usr/lib/scrotwmos/build/static/swmtool ] &&
	    "$1/usr/lib/scrotwmos/build/static/swmtool" help > /dev/null' \
	    sh "$R"
	check "wheel is root's by sudo" sudo -n grep -qx \
	    "%wheel ALL=(ALL:ALL) ALL" "$R/etc/sudoers.d/wheel"
	check "the power button: acpid on" test -L \
	    "$R/etc/runit/runsvdir/default/acpid"
	check "a login on tty1" test -L \
	    "$R/etc/runit/runsvdir/default/agetty-tty1"
	check "no login on tty2, swm-wl's" test ! -L \
	    "$R/etc/runit/runsvdir/default/agetty-tty2"
	check "a login on the serial console, ttyS0 at 115200" sh -c \
	    'test -L "$1/etc/runit/runsvdir/default/swm-getty-ttyS0" &&
	    grep -qx BAUD_RATE=115200 "$1/etc/sv/swm-getty-ttyS0/conf"' sh "$R"
	check "the serial console's getty asked for a login" \
	    grep -aq "orchard login:" "$BSERIAL"
	if [ "$_fail" != 0 ]; then
		sudo -n tail -30 "$R/var/log/swm-wl.log" 2>/dev/null
		die "phase 2: the byol is wrong (see $BSERIAL)"
	fi
	echo "run-install-proof: PASS -- the media installs a byol, and it boots"
	exit 0
fi

# Phase 2 is four legs, each on its own copy of the installed disk (a
# reflink where the disk's file system has them), at once, each holding
# a machine slot (slot.sh) while it boots:
#   disk        the full verifier on the installed disk
#   stick       the same disk written to a stick and booted beside another
#               install's disk, as on a box whose own disk holds a
#               scrotwmos: that disk is there at power-on, the stick only
#               after USB has found it.  Its swmdata (GPT partition 2,
#               LUKS2 labelled swmdata, its own key) must be named and
#               left, and every world of the stick open on the stick's own.
#   travel      time travel (doc/design-timemachine.md,
#               doc/design-timemachine-place.md): the home's points and a
#               USB backup place over fifteen boots an hour apart by the
#               guest's clock (regress/test_travel.c: the place plugged in,
#               cut off mid-copy, booted by the decoy, let in by F7) -- its
#               clock runs ahead, and the floor it leaves would carry the
#               disk's later boots ahead too
#   travel-net  time travel's network legs, NFS and SMB through the net VM,
#               and the dead box's home back on the second install
#               phase 1 made (TRAVEL_ONLY=nfs; the travel leg is the
#               rest, =local)
# Each from the install as it left the disk, so none takes another's
# boots: the stick's was the disk's after the verifier, the travel's after
# both.  The passwords go by the environment, never sudo's argv.  A leg's
# output is its <leg>.log in OUTDIR, said here when it ends.
# PHASE2=0: phase 2 not run, the update phase straight after the install.
if [ "${PHASE2:-1}" = 0 ]; then
	echo "run-install-proof: phase 2 not run (PHASE2=0)"
else
	OTHER=$W/other.img
	truncate -s 64M "$OTHER" "$W/other.luks"
	printf 'label: gpt\nstart=2048, size=32768, type=%s\nstart=34816, size=65536, type=%s, name=swmdata\n' \
	    C12A7328-F81F-11D2-BA4B-00A0C93EC93B \
	    0FC63DAF-8483-4772-8E79-3D69D8477DE4 | sfdisk -q "$OTHER" > /dev/null &&
	    head -c 64 /dev/urandom > "$W/other.key" &&
	    cryptsetup luksFormat --type luks2 --label swmdata -q \
	    --key-file "$W/other.key" --pbkdf pbkdf2 \
	    --pbkdf-force-iterations 1000 "$W/other.luks" &&
	    dd if="$W/other.luks" of="$OTHER" bs=512 seek=34816 count=65536 \
	    conv=notrunc status=none ||
	    die "phase 2: could not make the other install's disk"
	rm -f "$W/other.luks" "$W/other.key"
	for _l in disk stick travel travel-net; do
		cp --reflink=auto --sparse=always "$DISK" "$W/$_l.img" ||
		    die "phase 2: could not copy the disk for the $_l leg"
		rm -f "$W/$_l.rc"
	done
	mkdir -p "$OUTDIR/stick" "$OUTDIR/travel" "$OUTDIR/travel-net"
	# leg <name> <command ...>: in the background; its status (the command
	# in a subshell of its own: a die or set -e would end the leg unsaid) and
	# its seconds beside it in W, its pid in LEGS: the log's tee is a child
	# too, and ends only with the script.
	LEGS=
	leg() {
		_n=$1
		shift
		( _s=$(date +%s) _rc=0
		  ( "$@" ) > "$OUTDIR/$_n.log" 2>&1 || _rc=$?
		  echo "$_rc" > "$W/$_n.rc"
		  echo $(( $(date +%s) - _s )) > "$W/$_n.secs" ) &
		LEGS="$LEGS $!"
	}
	# travel <local|nfs> <leg>: test_travel's half on the leg's copy.
	# FAIL_ON_SKIP: a leg that cannot run (no root, a password not passed)
	# fails the proof, never passes it.
	travel() {
		FAIL_ON_SKIP=1 OVMF=$OVMF OVMF_VARS=$OVMF_VARS TRAVEL_ONLY=$1 \
		    TRAVEL_NEWBOX=${NEWBOX:-} sh "$REPO/scripts/appliance/slot.sh" \
		    sudo -n --preserve-env=SWM_WPASS1,SWM_WPASS2,SWM_WPASS3,SWM_WPASS4,OVMF,OVMF_VARS,FAIL_ON_SKIP,TRAVEL_ONLY,TRAVEL_NEWBOX \
		    "$BUILD/regress/test_travel" "$W/$2.img" "$OUTDIR/$2"
	}
	echo "run-install-proof: phase 2 -- disk, stick, travel and travel-net at once, each on a copy of the disk"
	leg disk sh "$REPO/scripts/appliance/slot.sh" env DISK_BUS=nvme \
	    sh "$REPO/scripts/appliance/verify-appliance-usb.sh" "$W/disk.img" \
	    "$OUTDIR"
	leg stick sh "$REPO/scripts/appliance/slot.sh" env DISK_BUS=usb \
	    OTHER_DISK="$OTHER" sh "$REPO/scripts/appliance/verify-appliance-usb.sh" \
	    "$W/stick.img" "$OUTDIR/stick"
	leg travel travel local travel
	leg travel-net travel nfs travel-net
	wait $LEGS
	_bad=
	for _l in disk stick travel travel-net; do
		_rc=$(cat "$W/$_l.rc" 2>/dev/null || echo 1)
		cat "$OUTDIR/$_l.log"
		if [ "$_rc" -eq 0 ]; then
			echo "run-install-proof: phase 2 $_l PASS in $(cat "$W/$_l.secs") s"
		else
			echo "run-install-proof: phase 2 $_l FAILED in $(cat "$W/$_l.secs" 2>/dev/null) s (see $OUTDIR/$_l.log)"
			_bad="$_bad $_l"
		fi
	done
	rm -f "$OTHER" "$W/disk.img" "$W/stick.img" "$W/travel.img" \
	    "$W/travel-net.img" "$W/newbox.img"
	[ -z "$_bad" ] || die "phase 2: failed:$_bad"
fi
[ "${UPDATE:-0}" = 1 ] ||
    { echo "run-install-proof: PASS -- the media installs, and every world opens"
      exit 0; }

echo "run-install-proof: phase 3 -- the update: the worlds' repo at revision 2"
REL2=$W/release-r2
MEDIA2=$OUTDIR/install-media-r2.img
SWM_PKG_REV=2 make -C "$REPO" RELEASE_KEY=test RELEASE_OUT="$REL2" release \
    > "$OUTDIR/release-r2.log" 2>&1 ||
    die "phase 3: make release at revision 2 (see $OUTDIR/release-r2.log)"
SWM_PKG_REV=2 make -C "$REPO" RELEASE_KEY=test RELEASE_OUT="$REL2" \
    MEDIA_OUT="$MEDIA2" ${MIRROR:+MIRROR="$MIRROR"} install-media \
    > "$OUTDIR/media-r2.log" 2>&1 ||
    die "phase 3: the media at revision 2 (see $OUTDIR/media-r2.log)"
# The worlds to update, by fw_cfg: the repo; the session essentials, as
# answer.c lists them, and the one each root has removed before the
# update (DROP), for it to bring back; then a user and password each,
# and marco's sessions: three VMs and a container.  Every root, the
# worlds' own and each session's, says its essentials at install and
# after update-root.
ESS=$(sed -n '/^const char \*const[	 ]*answer_essentials\[\] = {/,/NULL/p' \
    "$REPO/installer/answer.c" | sed -n 's/^[^"]*//; /"/p' |
    tr -d '",' | tr -s ' \n' ' ')
ESS=$(echo $ESS)
DROP=less
case " $ESS " in *" zstd "*) ;; *) die "phase 3: answer.c's essentials not read ($ESS)" ;; esac
case " $ESS " in *" $DROP "*) ;; *) die "phase 3: $DROP is not an essential ($ESS)" ;; esac
SESS="vm1 vm2 vm3 box"
( umask 077; { [ -z "${MIRROR:-}" ] || echo "repo $MIRROR"
  echo "essentials $ESS"
  echo "drop $DROP"
  printf 'marco %s %s\nrescue %s\ndecoy %s\n' "$SWM_WPASS1" "$SESS" \
      "$SWM_WPASS4" "$SWM_WPASS3"; } > "$W/upd" )
USERIAL="$OUTDIR/update.serial"
rm -f "$USERIAL"
cp "$OVMF_VARS" "$W/vars.fd"
timeout 3600 qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 4 \
    -m 6G \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -device qemu-xhci \
    -drive if=none,id=media,format=raw,readonly=on,file="$MEDIA2" \
    -device usb-storage,drive=media,removable=on,bootindex=0 \
    -drive if=none,id=target,format=raw,file="$DISK" \
    -device nvme,drive=target,serial=swmtarget \
    -netdev user,id=n0 $NIC \
    -fw_cfg name=opt/swmupdate,file="$W/upd" \
    -display none -serial file:"$USERIAL" -no-reboot &
QPID=$!
while kill -0 "$QPID" 2>/dev/null; do
	if grep -aq 'swm-install: INSTALL FAILED' "$USERIAL" 2>/dev/null; then
		tail -30 "$USERIAL"
		die "phase 3: the update failed (see $USERIAL)"
	fi
	sleep 5
done
_rc=0
wait "$QPID" || _rc=$?
QPID=
rm -f "$W/upd"
grep -a 'swm-install: update:' "$USERIAL"
grep -aq 'swm-install: UPDATE OK' "$USERIAL" ||
    die "phase 3: no UPDATE OK, qemu exit $_rc (see $USERIAL)"
# Every root, each world's own and each of marco's sessions (three VMs,
# a container): every essential there at install; DROP removed; every
# essential there again after update-root, DROP brought back.
tr -d '\r' < "$USERIAL" | grep -a 'swm-install: essentials'
_bad=
for _t in marco $(for _x in $SESS; do echo "marco/$_x"; done) rescue decoy; do
	for _l in "essentials at install: $_t: ok" \
	    "essentials dropped: $_t: $DROP" \
	    "essentials after update-root: $_t: ok"; do
		tr -d '\r' < "$USERIAL" | grep -aqxF "swm-install: $_l" ||
		    _bad="$_bad
	$_l"
	done
done
[ -z "$_bad" ] ||
    die "phase 3: the essentials, not in every root (see $USERIAL):$_bad"
echo "run-install-proof: phase 3 PASS -- every root, each world's and each session's (VMs, a container), has every essential at install and after update-root, a dropped one brought back"
# The serial ends its lines in CR LF.
for _u in marco rescue decoy; do
	tr -d '\r' < "$USERIAL" |
	    grep -aqE "swm-install: update: $_u: scrotwmd-0\.[0-9]+_2\$" ||
	    die "phase 3: $_u's root has no scrotwmd at revision 2 (see $USERIAL)"
	tr -d '\r' < "$USERIAL" | grep -aqE "swm-install: update-boot: $_u: slot A [0-9.]+ [0-9-]+ [0-9:]+ UTC \(was [0-9.]+ [0-9-]+ [0-9:]+ UTC\)\$" ||
	    die "phase 3: $_u's boot was not updated, one slot alone (see $USERIAL)"
done
echo "run-install-proof: phase 3 PASS -- each world's root updated: scrotwmd at revision 2; each world's boot, one slot alone"

echo "run-install-proof: phase 4 -- the full verifier on the updated disk"
mkdir -p "$OUTDIR/after-update"
DISK_BUS=nvme sh "$REPO/scripts/appliance/verify-appliance-usb.sh" "$DISK" \
    "$OUTDIR/after-update" ||
    die "phase 4: the verifier failed after the update (see $OUTDIR/after-update)"
echo "run-install-proof: PASS -- the media installs, every world opens, and swmtool update-root and update-boot (one slot each) take every world to revision 2 with every world still opening"
