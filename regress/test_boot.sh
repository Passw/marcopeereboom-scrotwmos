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
# The installed disk actually boots: swmtool install writes a file
# standing in for a disk, and we boot it under qemu/OVMF.  byol's boot
# stub asks the login over the serial console (the qemu_console C
# driver), and its key opens the root at dracut with no question; rescue
# boots the kernel it picks; a wrong password is refused -- proving the
# encrypted image really unlocks and boots OUR install, not just that the
# on-disk artifacts look right.
#
# The install is a byol (the Void base, its kernel and byol's boot stub,
# filled by swmtool fill byol from a byol tree made here).
# serial_console is a real install answer.  The login and rescue boot
# beside a decoy ESP and a decoy void-root xfs, another install's
# labels; a check service put in the root (check_lay) says the ids of
# / and /boot/efi on the serial console: the ones install pinned.
# swm-wl itself does not composite headless (no VT/DRM to observe
# here); that is proven on real glass, not in this test.
#
# Test box only: root, the Void toolchain, a repo, /dev/kvm and the edk2
# firmware -- each a clean skip when absent.
#
# With swtpm, a second install, tpm = yes, boots under a TPM
# (doc/design-byol-tpm.md): the first boot asks the password and says
# why, and the box seals; the next boots asks nothing, its session
# locked, and the booted system cannot unseal (the stub's cap); a
# changed command line on the ESP is refused by the TPM, the password
# asked, the session not locked and the unseal still refused, and the
# box does not seal it (not the root's); the command line put back, the
# boot after asks nothing again.  A check service
# put in the root (check_lay) says the session's lock and the unseal
# (tpm_unseal) on the serial console.
#
# Then D on that box, the TPM and the password: swmtool preboot tpm
# password, run on the box, shows the recovery phrase and takes it back;
# the next boot asks the password, the TPM opened, the session unlocked
# and no seal; the password alone no longer opens the root, the phrase
# does; a changed command line halts the boot, no prompt, tampering said
# (the phrase is swmtool recover's, test_byol_recover); the line put
# back, "recovery" and the phrase at the prompt are refused, and the TPM
# and the password open again; and tpm password off makes it B again:
# no prompt, the password on the root.
#
# usage: sh test_boot.sh
#   env: MIRROR  the repo the install fetches from (default the
#                installer's, repo-fastly.voidlinux.org)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
DRIVER="$ROOT/build/regress/qemu_console"
UNSEAL="$ROOT/build/regress/tpm_unseal"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-90}"
CRYPT_PASS="correct horse battery staple"

. "$ROOT/regress/tally.sh"
. "$ROOT/regress/swtpm.sh"
. "$ROOT/regress/repo_check.sh"
PLAN=35

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
# byol's tree, the one list (mk/byol-tree.mk): its binaries built.
for _b in bin/swm-wl/swm-wl bin/scrotwmctl/scrotwmctl agent/scrotwmd \
    static/swmtool vmm/swm-vmm bin/ttd/ttd bin/tt/tt \
    bin/swm-exchange/swm-exchange; do
	[ -x "$ROOT/build/$_b" ] ||
	    skip "no built $_b (make && make vmm && make swmtool-static)"
done
[ -f "$ROOT/build/kernel/index" ] || skip "no guest blob (make kernel)"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
[ -e /dev/kvm ] || skip "no /dev/kvm"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -x "$DRIVER" ] || skip "no qemu_console driver (make -C regress)"
[ -x "$UNSEAL" ] || skip "no tpm_unseal (make -C regress)"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"
for t in losetup sfdisk mkfs.vfat mkfs.xfs xbps-install chroot cryptsetup \
    openssl; do
	command -v "$t" > /dev/null 2>&1 || skip "no $t"
done
repo_reachable || skip "no reachable xbps repo"
# The restore's place on a disk of its own (brd's RAM disk): one already
# here is another's, never this test's to take or remove.
{ [ -e /dev/ram0 ] || [ -e /sys/module/brd ]; } &&
    skip "brd is loaded here: the restore's place RAM disk is this test's"

# byol's one password: the login's hash in the answer, the password itself
# by env to the install, which checks the one is the other's.
# SHA512crypt at the install's cost (INSTALL_HASH_ROUNDS), as the wizard's.
_salt="rounds=1000000\$$(openssl rand -hex 8)"
CRYPT_HASH=$(printf '%s\n' "$CRYPT_PASS" |
    openssl passwd -6 -salt "$_salt" -stdin) ||
    skip "openssl passwd -6 failed"

# On a disk, not a tmpfs: the restore's place child finds the new
# store's disk by its loop's backing file.
WORK=$(mktemp -d "$ROOT/build/boot.XXXXXX")
LOOP=""
QPID=""
TPID=""
PDIR=""
BRD=""

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	[ -n "$QPID" ] && kill "$QPID" 2>/dev/null || true
	[ -n "$TPID" ] && kill "$TPID" 2>/dev/null || true
	sudo -n umount "$WORK/tesp" 2>/dev/null || true
	sudo -n umount "$WORK/place.mnt" 2>/dev/null || true
	[ -z "$PDIR" ] || { sudo -n umount "$PDIR"; sudo -n rmdir "$PDIR"; } \
	    2>/dev/null || true
	[ -z "$BRD" ] || sudo -n rmmod brd 2>/dev/null || true
	sudo -n umount -R "$WORK"/target-* 2>/dev/null || true
	sudo -n umount "$WORK/troot" "$WORK/troot.store" \
	    "$WORK"/target-*.store 2>/dev/null || true
	# A crypt install that died mid-way can leave the mapper open, holding
	# the loop device; close it (named by its partition) before detaching.
	# Every partition's, not one number: the root is p3, after the swap.
	if [ -n "$LOOP" ]; then
		for _m in /dev/mapper/swmroot-"${LOOP#/dev/}"p*; do
			case $_m in *-root) continue ;; esac
			[ -e "$_m" ] && sudo -n "$SWMTOOL" store close \
			    "${_m#/dev/mapper/}" - 2>/dev/null
			[ -e "$_m" ] && sudo -n cryptsetup close \
			    "${_m#/dev/mapper/}" 2>/dev/null
		done
	fi
	[ -n "$LOOP" ] && sudo -n losetup -d "$LOOP" 2>/dev/null || true
	# The install rbinds host /dev,/proc,/sys under a target; never rm
	# while a mount remains, or rm -rf would recurse into real /dev.
	if grep -q " $WORK" /proc/mounts 2>/dev/null; then
		echo "test_boot: WARNING: mounts remain under $WORK; not rm'ing" >&2
		grep " $WORK" /proc/mounts >&2 || true
		return
	fi
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# byol's tree, made here as the release makes it, never in the checkout's
# build/.  One that fails stops the suite: an install from whatever is
# lying around would prove the wrong binary.
make -s --no-print-directory -C "$ROOT" -f mk/byol-tree.mk byol-tree \
    OUT="$WORK/release/byol" BUILDDIR="$ROOT/build" ||
    { fail "the byol tree failed"; exit 1; }

# build_image <tag> <img> <hostname> [line [placepw]] -- writes an answer,
# installs onto a fresh loop-backed image, detaches the loop.  Returns 0
# on a completed install.  The password is passed by env, never on argv;
# the answer holds its hash, as the login's.  line, when given, is more
# answer lines; placepw a restore's place passwords' file.
build_image() {
	_tag=$1; _img=$2; _host=$3; _more=${4:-}; _pp=${5:-}
	_target="$WORK/target-$_tag"
	_ans="$WORK/answer-$_tag"
	_ilog="$WORK/install-$_tag.log"
	mkdir -p "$_target"

	truncate -s 8G "$_img"
	LOOP=$(sudo -n losetup -fP --show "$_img") || return 1

	{
		printf 'base = byol\n'
		printf 'keyboard = us\n'
		printf 'disk = %s\n' "$LOOP"
		printf 'hostname = %s\n' "$_host"
		printf 'user = marco\n'
		printf 'password_hash = %s\n' "$CRYPT_HASH"
		printf 'timezone = UTC\n'
		[ -z "${MIRROR:-}" ] || printf 'repo = %s\n' "$MIRROR"
		printf 'serial_console = ttyS0,115200\n'
		printf 'swap = 1G\n'
		[ -z "$_more" ] || printf '%s\n' "$_more"
	} > "$_ans"

	if printf '%s\n' "$CRYPT_PASS" | sudo -n env SWM_TARGET="$_target" \
	    SWM_RELEASE="$WORK/release" "$SWMTOOL" install \
	    --passphrase-file - ${_pp:+--place-passwords "$_pp"} "$_ans" \
	    > "$_ilog" 2>&1; then
		_rc=0
	else
		sed 's/^/    /' "$_ilog" | tail -30
		_rc=1
	fi
	sudo -n losetup -d "$LOOP" 2>/dev/null || true
	LOOP=""
	return $_rc
}

# check_lay <img> <name> <script> [<bin>]: the check service name, its
# run script, and bin in /usr/local/bin, in img's root, opened with the
# password (LAY_KEY, when set: D's root takes the recovery phrase) under
# the mapper name cleanup closes.  The ids its root and
# its ESP were made with into LAY_ROOT and LAY_ESP.
check_lay() {
	LOOP=$(sudo -n losetup -fP --show "$1") || return 1
	_m="swmroot-${LOOP#/dev/}p3"
	_r="$WORK/troot"
	mkdir -p "$_r"
	LAY_ESP=$(sudo -n blkid -s UUID -o value "${LOOP}p1")
	printf '%s' "${LAY_KEY:-$CRYPT_PASS}" | sudo -n cryptsetup open \
	    "${LOOP}p3" \
	    "$_m" --key-file - &&
	    sudo -n mkdir -p "$_r.esp" &&
	    sudo -n mount -o ro "${LOOP}p1" "$_r.esp" &&
	    { printf '%s\n' "${LAY_KEY:-$CRYPT_PASS}" | sudo -n "$SWMTOOL" \
	    store open "/dev/mapper/$_m" "$_m" "$_r.store" "esp:$_r.esp";
	    _o=$?; sudo -n umount "$_r.esp"; [ $_o = 0 ]; } &&
	    LAY_ROOT=$(sudo -n blkid -s UUID -o value \
	    "$(sudo -n "$SWMTOOL" store dev "/dev/mapper/$_m" "$_m")") &&
	    sudo -n "$SWMTOOL" store mount "/dev/mapper/$_m" "$_m" "$_r" &&
	    sudo -n install -D -m 0755 "$3" "$_r/etc/sv/$2/run" &&
	    { [ -z "${4:-}" ] || sudo -n install -D -m 0755 "$4" \
	    "$_r/usr/local/bin/${4##*/}"; } &&
	    sudo -n ln -sfn "/etc/sv/$2" \
	    "$_r/etc/runit/runsvdir/default/$2"
	_rc=$?
	sudo -n umount "$_r" 2>/dev/null
	sudo -n "$SWMTOOL" store close "$_m" "$_r.store" 2>/dev/null
	sudo -n cryptsetup close "$_m" 2>/dev/null
	sudo -n losetup -d "$LOOP" 2>/dev/null
	LOOP=""
	return $_rc
}

# The ESP check, each boot: the ids of the filesystems at / and at
# /boot/efi, as "ESPCHECK root=<uuid> esp=<id>", then "ESPCHECK end",
# what a boot waits for.
cat > "$WORK/espcheck" <<'CHECK'
#!/bin/sh
exec > /dev/console 2>&1
i=0
while ! mountpoint -q /boot/efi && [ $i -lt 30 ]; do
	sleep 1
	i=$((i + 1))
done
echo "ESPCHECK root=$(findmnt -no UUID /) esp=$(findmnt -no UUID /boot/efi)"
echo "ESPCHECK end"
exec sv down espcheck
CHECK

# ---- the install, then its boots ----
CBOOT=$((BOOT_SECS + 60))	# encrypted boot: the stub's unwrap, slower
EIMG="$WORK/crypt.img"
if build_image crypt "$EIMG" qcryptbox; then
	pass "encrypted: swmtool install produced the LUKS image"
else
	fail "encrypted: swmtool install failed"
	skip_note "no encrypted image to boot" 34
	tally_done
fi

# A second disk beside it with byol's labels, an ESP and a void-root xfs
# (another install's): the root and the ESP are found by the ids install
# pinned, so these never stand in.
DESP="$WORK/decoy-esp.img"; DROOT="$WORK/decoy-root.img"
truncate -s 64M "$DESP" && truncate -s 320M "$DROOT" &&
    mkfs.vfat -F 32 -i 0badcafe -n ESP "$DESP" > /dev/null 2>&1 &&
    mkfs.xfs -q -L void-root "$DROOT" ||
    { fail "no decoy disks (mkfs.vfat, mkfs.xfs)"; exit 1; }
DECOY_ESP=$(blkid -s UUID -o value "$DESP")
check_lay "$EIMG" espcheck "$WORK/espcheck" &&
    [ -n "$LAY_ROOT" ] && [ -n "$LAY_ESP" ] &&
    [ "$LAY_ESP" != "$DECOY_ESP" ] ||
    { fail "encrypted: the ESP check not laid"; exit 1; }
WANT="ESPCHECK root=$LAY_ROOT esp=$LAY_ESP"

# Positive: byol's boot stub (amber, BYOL's banner) asks the login,
# unwraps keys.wrap with the passphrase, and hands the root's key to
# dracut, which opens the root without asking: its own root, the decoy
# disks beside it.
EVARS="$WORK/crypt-vars.fd"; ELOG="$WORK/crypt-boot.log"
cp "$OVMF_VARS" "$EVARS"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 60)) "$DRIVER" \
    --img "$EIMG" --ovmf "$OVMF" --vars "$EVARS" \
    --disk "$DESP" --disk "$DROOT" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --nogo "Enter passphrase for" \
    --done "ESPCHECK end" --timeout "$CBOOT" \
    > "$ELOG" 2>"$WORK/crypt-driver.log"
ERC=$?

grep -aq 'BYOL -- BRING YOUR OWN LINUX' "$ELOG" 2>/dev/null &&
    grep -aq 'USERNAME: ' "$ELOG" 2>/dev/null \
	&& pass "encrypted: byol's boot stub asked the login" \
	|| { sed 's/^/    /' "$ELOG" 2>/dev/null | tail -20; \
	     fail "encrypted: no boot stub's prompt seen"; }

[ $ERC -eq 0 ] \
	&& pass "encrypted: the login booted its own root, decoys beside" \
	|| { sed 's/^/    /' "$ELOG" 2>/dev/null | tail -20; \
	     fail "encrypted: did not unlock+reach userspace (rc=$ERC)"; }

grep -aq "$WANT" "$ELOG" \
	&& pass "encrypted: / and /boot/efi are the pinned ids, not the decoy's" \
	|| { grep -a ESPCHECK "$ELOG"; echo "    want: $WANT"; \
	     fail "encrypted: / or /boot/efi not the pinned one"; }

# Rescue: the same passphrase, the kernels listed, the one picked boots
# its own root, the decoys beside it.
RVARS="$WORK/crypt-rescue-vars.fd"; RLOG="$WORK/crypt-rescue.log"
cp "$OVMF_VARS" "$RVARS"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 60)) "$DRIVER" \
    --img "$EIMG" --ovmf "$OVMF" --vars "$RVARS" \
    --disk "$DESP" --disk "$DROOT" \
    --expect "USERNAME: " --send rescue \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --expect "BOOT [1]: " --send 1 \
    --nogo "Enter passphrase for" \
    --done "ESPCHECK end" --timeout "$CBOOT" \
    > "$RLOG" 2>"$WORK/crypt-rescue-driver.log"
RRC=$?
[ $RRC -eq 0 ] && grep -aq 'RESCUE KERNELS:' "$RLOG" \
	&& pass "encrypted: rescue listed the kernels, booted the one picked" \
	|| { sed 's/^/    /' "$RLOG" 2>/dev/null | tail -20; \
	     fail "encrypted: rescue did not boot (rc=$RRC)"; }
grep -aq "$WANT" "$RLOG" \
	&& pass "encrypted: rescue's / and /boot/efi are the pinned ids" \
	|| { grep -a ESPCHECK "$RLOG"; echo "    want: $WANT"; \
	     fail "encrypted: rescue's / or /boot/efi not the pinned one"; }

# Time travel's place (doc/design-byol-timetravel.md, decision 9): a
# directory the user mounted.  A USB disk beside the box (--place), its
# XFS a blank one, mounted at /mnt/place in the booted byol; tt on and a
# point, tt place /mnt/place with a password from a pipe, then its first
# copy, as tt status says.  The copy on the disk read after, from the
# host: the root's image's copy.
cat > "$WORK/placecheck" <<'CHECK'
#!/bin/sh
exec > /dev/console 2>&1
st() { /usr/local/bin/swmtool tt status 2>&1; }
# Once, on the first box: a restore boots this root again.
[ -e /etc/placecheck.done ] && exec sv down placecheck
# The data a restore must bring back, in the point the copy is of.
head -c 4194304 /dev/urandom > /home/marco/dr.bin
echo "PLACECHECK sum=$(sha256sum < /home/marco/dr.bin | cut -c1-64)"
: > /etc/placecheck.done
sync
i=0
while ! [ -S /run/ttd.sock ] && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
/usr/local/bin/swmtool tt on
i=0
until st | grep -q '^points: [1-9]' || [ $i -ge 120 ]; do
	sleep 2; i=$((i + 1))
done
d=$(ls /sys/block | grep '^sd' | head -n 1)
mkdir -p /mnt/place && mount /dev/$d /mnt/place && chmod 0755 /mnt/place
i=0
until printf 'place-pw-1234\nplace-pw-1234\n' |
    /usr/local/bin/swmtool tt place /mnt/place \
    > /tmp/place.out 2>&1 || [ $i -ge 30 ]; do
	grep -q 'busy' /tmp/place.out || break
	sleep 2; i=$((i + 1))
done
sed 's/^/PLACECHECK /' /tmp/place.out
i=0
until st | grep -q '^place: dir .*, newest copy [0-9]' || [ $i -ge 450 ]; do
	sleep 2; i=$((i + 1))
done
st | sed 's/^/PLACECHECK /'
# ttd stopped (it waits on the job), then the place unmounted: its file
# system clean for the host to read.
sv -w 300 down ttd | sed 's/^/PLACECHECK /'
umount /mnt/place
sync
# After the copy: on this box only, never on a restored one.
: > /home/marco/dr-after
sync
echo "PLACECHECK end"
exec sv down placecheck
CHECK
PIMG="$WORK/place.img"
truncate -s 16G "$PIMG" && mkfs.xfs -q -f -L backup "$PIMG" ||
    { fail "place: no place disk (mkfs.xfs)"; exit 1; }
check_lay "$EIMG" placecheck "$WORK/placecheck" ||
    { fail "place: the check not laid"; exit 1; }
PVARS="$WORK/crypt-place-vars.fd"; PLOG="$WORK/crypt-place.log"
cp "$OVMF_VARS" "$PVARS"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 1260)) "$DRIVER" \
    --img "$EIMG" --ovmf "$OVMF" --vars "$PVARS" --place "$PIMG" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --nogo "Enter passphrase for" \
    --done "PLACECHECK end" --timeout $((CBOOT + 1200)) \
    > "$PLOG" 2>"$WORK/crypt-place-driver.log"
grep -aq 'PLACECHECK ok: making the place at /mnt/place' "$PLOG" &&
    grep -aq 'PLACECHECK place: dir .*, newest copy [0-9]' "$PLOG" &&
    pass "place: tt place made /mnt/place its place, its first copy made" ||
    { grep -a PLACECHECK "$PLOG" | sed 's/^/    /'; \
      sed 's/^/    /' "$PLOG" | tail -15; fail "place: no place, or no copy"; }
PMNT="$WORK/place.mnt"
mkdir -p "$PMNT" && sudo -n mount -o ro,nouuid "$PIMG" "$PMNT" &&
    _c=$(sudo -n find "$PMNT" -type f -size +100M | head -n 1) &&
    [ -n "$_c" ] && [ "$(sudo -n head -c 6 "$_c" | od -An -tx1 |
    tr -d ' \n')" = 4c554b53babe ] &&
    pass "place: the copy on the disk, the root's LUKS2 image (ciphertext)" ||
    fail "place: no copy on the disk, or not the root's LUKS2 image"
sudo -n umount "$PMNT" 2>/dev/null

# Restore (decision 10): a new disk, its root the place's copy, read on
# the host by its place child (restore = the directory the place is
# mounted at, root's, in /run: a path no other user owns or writes),
# booted through the stub: its root the first one's, by the UUID the
# first one's check says.  The place a disk not the new store's: the
# place disk's files copied to an XFS on a brd RAM disk.  Its image is a
# file on the disk the new store's image is on, which the place child
# refuses ("on the disk the store is on"), as it would a real place
# there.
_rh=$(sed -n \
    's/.*PLACECHECK place: dir .*, newest copy \([0-9TZ]*\).*/\1/p' \
    "$PLOG" | tail -n 1)
RIMG="$WORK/restored.img"
printf 'place-pw-1234\n' |
    sudo -n install -m 0600 /dev/stdin "$WORK/place-pw"
PDIR=/run/swmboot-place.$$
sudo -n mkdir -m 0755 "$PDIR" &&
    sudo -n modprobe brd rd_nr=1 rd_size=8388608 max_part=0 && BRD=1 &&
    sudo -n mkfs.xfs -q -f /dev/ram0 && sudo -n mount /dev/ram0 "$PDIR" &&
    sudo -n mount -o ro,nouuid "$PIMG" "$PMNT" &&
    sudo -n cp -a "$PMNT"/. "$PDIR"/ && sudo -n umount "$PMNT" &&
    build_image restored "$RIMG" qrestored "restore = $PDIR
restore_hour = $_rh" "$WORK/place-pw" &&
    pass "restore: a new disk installed, its root from the place" ||
    fail "restore: no install from the place (hour '$_rh')"
sudo -n umount "$PMNT" 2>/dev/null
sudo -n umount "$PDIR" 2>/dev/null
sudo -n rmdir "$PDIR" 2>/dev/null && PDIR=
[ -z "$BRD" ] || { sudo -n rmmod brd && BRD=; }
RVARS2="$WORK/crypt-restored-vars.fd"; RLOG2="$WORK/crypt-restored.log"
cp "$OVMF_VARS" "$RVARS2"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 60)) "$DRIVER" \
    --img "$RIMG" --ovmf "$OVMF" --vars "$RVARS2" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --nogo "Enter passphrase for" \
    --done "ESPCHECK end" --timeout "$CBOOT" \
    > "$RLOG2" 2>"$WORK/crypt-restored-driver.log"
grep -aq "ESPCHECK root=$LAY_ROOT " "$RLOG2" &&
    pass "restore: the new disk boots the first box's root" ||
    { grep -a ESPCHECK "$RLOG2" | sed 's/^/    /'; \
      sed 's/^/    /' "$RLOG2" | tail -15; \
      fail "restore: no boot, or another root"; }

# The whole disaster recovery: the restored box's data the first box's
# at its copy (the sum PLACECHECK said, dr-after not there), its user
# its own, and time travel back on it: tt on and a point, the point
# mounted, tt place on the same disk, mounted again, under the same
# password: the place adopted, the first box's copies kept.
cat > "$WORK/drcheck" <<'CHECK'
#!/bin/sh
exec > /dev/console 2>&1
st() { /usr/local/bin/swmtool tt status 2>&1; }
# tt's verb, again while an hourly job holds it busy; its exit said.
tt() {
	l=$1; shift; i=0
	while :; do
		/usr/local/bin/swmtool tt "$@" > /tmp/tt.out 2>&1; rc=$?
		[ $rc -ne 0 ] && grep -q busy /tmp/tt.out && [ $i -lt 30 ] ||
		    break
		sleep 2; i=$((i + 1))
	done
	sed "s/^/DRCHECK $l /" /tmp/tt.out
	echo "DRCHECK $l rc=$rc"
}
# The boot's phase on the ESP: a rollback swaps the root, not the ESP.
ph=/boot/efi/drphase
p=$(cat $ph 2>/dev/null || echo 1)
echo "DRCHECK phase=$p"
[ -e /home/marco/dr.bin ] &&
    echo "DRCHECK sum=$(sha256sum < /home/marco/dr.bin | cut -c1-64)" ||
    echo "DRCHECK sum=none"
i=0
while ! [ -S /run/ttd.sock ] && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
case $p in
1)
	[ -e /home/marco/dr-after ] && echo "DRCHECK after=yes" ||
	    echo "DRCHECK after=no"
	echo "DRCHECK uid=$(id -u marco)"
	st | sed 's/^/DRCHECK before /'
	/usr/local/bin/swmtool tt on 2>&1 | sed 's/^/DRCHECK /'
	i=0
	until st | grep -q '^points: [1-9]' || [ $i -ge 120 ]; do
		sleep 2; i=$((i + 1))
	done
	h=$(st | sed -n 's/^  \([0-9]\{8\}T[0-9]\{2\}Z\) .*/\1/p' | head -n 1)
	/usr/local/bin/swmtool tt mount "$h" 2>&1 | sed 's/^/DRCHECK /'
	i=0
	until st | grep -q "^  $h .*mounted" || [ $i -ge 60 ]; do
		sleep 1; i=$((i + 1))
	done
	echo "DRCHECK point=$(sha256sum < /points/$h/home/marco/dr.bin |
	    cut -c1-64)"
	/usr/local/bin/swmtool tt umount "$h" 2>&1 | sed 's/^/DRCHECK /'
	i=0
	while st | grep -q "^  $h .*mounted" && [ $i -lt 60 ]; do
		sleep 1; i=$((i + 1))
	done
	d=$(ls /sys/block | grep '^sd' | head -n 1)
	mkdir -p /mnt/place && mount /dev/$d /mnt/place &&
	    chmod 0755 /mnt/place
	i=0
	until printf 'place-pw-1234\nplace-pw-1234\n' |
	    /usr/local/bin/swmtool tt place /mnt/place \
	    > /tmp/place.out 2>&1 || [ $i -ge 30 ]; do
		grep -q 'busy' /tmp/place.out || break
		sleep 2; i=$((i + 1))
	done
	sed 's/^/DRCHECK /' /tmp/place.out
	i=0
	until st | grep -q '^place: dir .*, newest copy [0-9]' ||
	    [ $i -ge 450 ]; do
		sleep 2; i=$((i + 1))
	done
	# Its jobs ended (the adopted place's copy, a scrub): tt back is
	# refused while one runs.
	i=0
	while st | grep -q '^  backing up$' && [ $i -lt 450 ]; do
		sleep 2; i=$((i + 1))
	done
	st | sed 's/^/DRCHECK /'
	# The file goes; the next boot rolls back to the point that has it.
	rm -f /home/marco/dr.bin
	sync
	tt back back "$h"
	echo 2 > $ph ;;
2)
	st | sed 's/^/DRCHECK /'
	tt undo back undo
	echo 3 > $ph ;;
3)
	tt off off
	i=0
	until st | grep -q '^points: 0' || [ $i -ge 60 ]; do
		sleep 2; i=$((i + 1))
	done
	st | sed 's/^/DRCHECK /'
	echo 4 > $ph ;;
esac
sync
echo "DRCHECK end"
exec sv down drcheck
CHECK
_sum=$(sed -n 's/.*PLACECHECK sum=\([0-9a-f]\{64\}\).*/\1/p' "$PLOG" |
    head -n 1)
RROOT=$LAY_ROOT
check_lay "$RIMG" drcheck "$WORK/drcheck" &&
    pass "dr: the check laid on the restored disk" ||
    fail "dr: the check not laid on the restored disk"
DVARS="$WORK/crypt-dr-vars.fd"; DLOG="$WORK/crypt-dr.log"
cp "$OVMF_VARS" "$DVARS"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 1260)) "$DRIVER" \
    --img "$RIMG" --ovmf "$OVMF" --vars "$DVARS" --place "$PIMG" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --nogo "Enter passphrase for" \
    --done "DRCHECK end" --timeout $((CBOOT + 1200)) \
    > "$DLOG" 2>"$WORK/crypt-dr-driver.log"
dr_show() { grep -a DRCHECK "$DLOG" | sed 's/^/    /'; }
[ -n "$_sum" ] && grep -aq "DRCHECK sum=$_sum" "$DLOG" &&
    grep -aq 'DRCHECK after=no' "$DLOG" &&
    grep -aq 'DRCHECK uid=[0-9]' "$DLOG" &&
    grep -aq "ESPCHECK root=$RROOT " "$DLOG" &&
    pass "dr: the restored box's data the first box's at its copy, its user" ||
    { dr_show; fail "dr: the restored box's data or user not the copy's"; }
grep -aq "DRCHECK point=$_sum" "$DLOG" &&
    pass "dr: time travel on the restored box, its point mounted" ||
    { dr_show; fail "dr: no point on the restored box, or not its data"; }
grep -aq 'DRCHECK the place is adopted, its copies kept' "$DLOG" &&
    grep -aq 'DRCHECK place: dir .*, newest copy [0-9]' "$DLOG" &&
    pass "dr: the restored box takes the same place back, its copies kept" ||
    { dr_show; fail "dr: the restored box does not take the place back"; }

# Its rollback, through the initramfs's swap (swm-exchange): the boot
# after tt back has the file the point has; the boot after tt back undo
# the root before, the file gone; tt off then deletes every point.  The
# same box each boot, its place disk beside it: the firmware's boot
# entry names the system disk's PCI slot, which the USB disk moves.
dr_boot() {
	SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 360)) "$DRIVER" \
	    --img "$RIMG" --ovmf "$OVMF" --vars "$DVARS" --place "$PIMG" \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
	    --nogo "Enter passphrase for" \
	    --done "DRCHECK end" --timeout $((CBOOT + 300)) \
	    > "$1" 2>"$1.driver"
}
DLOG2="$WORK/crypt-dr2.log"; DLOG3="$WORK/crypt-dr3.log"
dr_boot "$DLOG2"
grep -aq 'DRCHECK back rc=0' "$DLOG" &&
    grep -aq 'DRCHECK phase=2' "$DLOG2" &&
    grep -aq "DRCHECK sum=$_sum" "$DLOG2" &&
    grep -aq 'swm-exchange: the root rolled back to its point' "$DLOG2" &&
    pass "dr: tt back, and the next boot boots the point" ||
    { dr_show; grep -a 'DRCHECK\|swm-exchange' "$DLOG2" |
      sed 's/^/    /'; tail -25 "$DLOG2" | sed 's/^/    /';
      fail "dr: no rollback at the boot after tt back"; }
dr_boot "$DLOG3"
grep -aq 'DRCHECK undo rc=0' "$DLOG2" &&
    grep -aq 'DRCHECK off rc=0' "$DLOG3" &&
    grep -aq 'DRCHECK phase=3' "$DLOG3" &&
    grep -aq 'DRCHECK sum=none' "$DLOG3" &&
    grep -aq 'DRCHECK points: 0' "$DLOG3" &&
    pass "dr: tt back undo boots the root before; tt off deletes the points" ||
    { grep -a 'DRCHECK\|swm-exchange' "$DLOG2" "$DLOG3" |
      sed 's/^/    /'; tail -25 "$DLOG3" | sed 's/^/    /';
      fail "dr: no undo, or tt off left points"; }

# Negative control: a WRONG password must NOT unlock -- what proves the
# key is required, not merely that an encrypted image boots.  The stub
# refuses it and asks again; it never grants.
NEG_SECS=60
NVARS="$WORK/crypt-neg-vars.fd"; NLOG="$WORK/crypt-neg.log"
cp "$OVMF_VARS" "$NVARS"
SWM_TEST_PASS="wrong $CRYPT_PASS wrong" timeout $((NEG_SECS + 60)) \
    "$DRIVER" --img "$EIMG" --ovmf "$OVMF" --vars "$NVARS" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS --max-answers 2 \
    --nogo "ACCESS GRANTED" \
    --done "TRY AGAIN" --timeout "$NEG_SECS" \
    > "$NLOG" 2>"$WORK/crypt-neg-driver.log"
NRC=$?
[ $NRC -eq 0 ] && grep -aq 'ACCESS DENIED' "$NLOG" \
	&& pass "encrypted: a WRONG password does NOT unlock (key required)" \
	|| { sed 's/^/    /' "$NLOG" 2>/dev/null | tail -20; \
	     fail "encrypted: a wrong password was not refused (rc=$NRC)"; }

# ---- the TPM: tpm = yes, booted under swtpm ----
# One swtpm a boot (swtpm.sh), its state kept across the boots.
# tpm_boot <name> <driver args...>: one boot of the TPM image, its log
# $WORK/tpm-<name>.log, its rc in TRC.
TVARS="$WORK/tpm-vars.fd"
tpm_boot() {
	_n=$1
	shift
	tpm_start
	SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 120)) "$DRIVER" \
	    --img "$TIMG" --ovmf "$OVMF" --vars "$TVARS" \
	    --tpm "$WORK/tpm.sock" --nogo "Enter passphrase for" "$@" \
	    --timeout "$((CBOOT + 60))" \
	    > "$WORK/tpm-$_n.log" 2>"$WORK/tpm-$_n-driver.log"
	TRC=$?
	tpm_stop
}
tpm_said() {
	sed 's/^/    /' "$WORK/tpm-$1.log" 2>/dev/null | tail -20
}

# The check service, run once a boot after the seal service is done:
# "TPMCHECK tpm=<the stub's arg> locked=<swm-wl's SWM_LOCKED>
# unseal=<refused|opened> swm-wl=<seen>" on the console, then "TPMCHECK
# end", what a boot waits for.
cat > "$WORK/tpmcheck" <<'CHECK'
#!/bin/sh
exec > /dev/console 2>&1
sleep 3
i=0
while sv status swm-tpm-seal 2>/dev/null | grep -q '^run' &&
    [ $i -lt 120 ]; do
	sleep 1
	i=$((i + 1))
done
tpm=$(sed -n 's/.*swm\.tpm=\([12]\).*/\1/p' /proc/cmdline)
locked=0 seen=0 i=0
while [ $seen -eq 0 ] && [ $i -lt 60 ]; do
	for c in /proc/[0-9]*/comm; do
		[ "$(cat "$c" 2>/dev/null)" = swm-wl ] || continue
		seen=1
		tr '\0' '\n' < "${c%/comm}/environ" |
		    grep -qx SWM_LOCKED=1 && locked=1
	done
	[ $seen -eq 1 ] || sleep 1
	i=$((i + 1))
done
v=$(head -n 1 /boot/efi/EFI/scrotwmos/kernels)
u=$(/usr/local/bin/tpm_unseal "/boot/efi/EFI/scrotwmos/$v/tpm" 2>&1)
echo "TPMCHECK tpm=${tpm:-0} locked=$locked $u swm-wl=$seen"
echo "TPMCHECK end"
exec sv down tpmcheck
CHECK

TIMG="$WORK/tpm.img"
if ! command -v swtpm > /dev/null 2>&1; then
	skip_note "no swtpm: the TPM's boots" 8
elif ! build_image tpm "$TIMG" qtpmbox "tpm = yes"; then
	fail "tpm: swmtool install (tpm = yes) failed"
	skip_note "no TPM image to boot" 7
else
	pass "tpm: swmtool install (tpm = yes) produced the image"
	cp "$OVMF_VARS" "$TVARS"

	# The first boot: nothing sealed yet; the note, the password, and
	# the seal service seals what this boot measured.
	tpm_boot first \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
	    --nogo "not sealed" --nogo "seal failed" --done "sealed in /boot/efi"
	grep -aq 'NOTE: TPM seal missing. Login required to reseal TPM.' "$WORK/tpm-first.log" &&
	    [ $TRC -eq 0 ] &&
	    pass "tpm: the first boot says why, takes the password, seals" ||
	    { tpm_said first; fail "tpm: the first boot (rc=$TRC)"; }

	# Then the TPM opens the disk: no prompt; the session locked, and
	# the booted system cannot unseal.
	check_lay "$TIMG" tpmcheck "$WORK/tpmcheck" "$UNSEAL" &&
	    pass "tpm: the check service laid" ||
	    fail "tpm: the check service not laid"
	tpm_boot second --nogo "USERNAME: " --nogo "TPM ERROR" \
	    --done "TPMCHECK end"
	[ $TRC -eq 0 ] && pass "tpm: the next boot asks nothing" ||
	    { tpm_said second; fail "tpm: the second boot asked (rc=$TRC)"; }
	grep -aq 'TPMCHECK tpm=1 locked=1 unseal=refused swm-wl=1' \
	    "$WORK/tpm-second.log" &&
	    pass "tpm: a TPM boot starts locked; its system cannot unseal" ||
	    { grep -a TPMCHECK "$WORK/tpm-second.log";
	    fail "tpm: a TPM boot not locked, or its unseal opened"; }

	# A command line changed on the ESP: the TPM refuses, the stub
	# says so and asks; the box does not seal it, not the root's.
	TLOOP=$(sudo -n losetup -fP --show "$TIMG") &&
	    mkdir -p "$WORK/tesp" &&
	    sudo -n mount "${TLOOP}p1" "$WORK/tesp" &&
	    sudo -n sed -i 's/$/ panic=30/' \
	    "$WORK/tesp/EFI/scrotwmos/cmdline" &&
	    sudo -n umount "$WORK/tesp"
	[ -z "${TLOOP:-}" ] || sudo -n losetup -d "$TLOOP" 2>/dev/null || true
	tpm_boot changed \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
	    --nogo "sealed in /boot/efi" --done "TPMCHECK end"
	grep -aq 'WARNING: no install or update since last boot: power off; tampering suspected' "$WORK/tpm-changed.log" &&
	    grep -aq "ESP cmdline not root's; nothing sealed" \
	    "$WORK/tpm-changed.log" && [ $TRC -eq 0 ] &&
	    pass "tpm: a changed command line is refused, asked, not sealed" ||
	    { tpm_said changed; fail "tpm: a changed boot (rc=$TRC)"; }
	grep -aq 'TPMCHECK tpm=0 locked=0 unseal=refused swm-wl=1' \
	    "$WORK/tpm-changed.log" &&
	    pass "tpm: a password boot is not locked; it cannot unseal" ||
	    { grep -a TPMCHECK "$WORK/tpm-changed.log";
	    fail "tpm: a password boot locked, or its unseal opened"; }
	# The root's command line back: the seal from before opens.
	TLOOP=$(sudo -n losetup -fP --show "$TIMG") &&
	    sudo -n mount "${TLOOP}p1" "$WORK/tesp" &&
	    sudo -n sed -i 's/ panic=30$//' \
	    "$WORK/tesp/EFI/scrotwmos/cmdline" &&
	    sudo -n umount "$WORK/tesp"
	[ -z "${TLOOP:-}" ] || sudo -n losetup -d "$TLOOP" 2>/dev/null || true
	tpm_boot after --nogo "USERNAME: " --nogo "TPM ERROR" \
	    --done "hostname to 'qtpmbox'"
	[ $TRC -eq 0 ] &&
	    pass "tpm: the command line put back, it asks nothing" ||
	    { tpm_said after; fail "tpm: the boot after asked (rc=$TRC)"; }
fi

# ---- D: the TPM and the password, on the TPM box ----
# dpw <name> <what>: a service that runs swmtool preboot tpm <what> once,
# on a terminal (script's pty), each secret after its prompt (its
# prompt flushes what was typed before it): the login, the password
# after the login's echo, and the recovery phrase typed back as the
# tool shows it, numbered:
# "DPW phrase=<words> rc=<rc>", then "DPW end".
dpw() {
	cat > "$WORK/$1" <<CHECK
#!/bin/sh
exec > /dev/console 2>&1
sleep 3
i=0
while sv status swm-tpm-seal 2>/dev/null | grep -q '^run' &&
    [ \$i -lt 120 ]; do
	sleep 1
	i=\$((i + 1))
done
d=\$(mktemp -d)
mkfifo "\$d/in" "\$d/out"
script -qec "/usr/local/bin/swmtool preboot tpm $2" /dev/null \\
    < "\$d/in" > "\$d/out" 2>&1 &
p=\$!
exec 3> "\$d/in"
printf 'marco\n' >&3
phrase=
while IFS= read -r l; do
	l=\$(printf '%s' "\$l" | tr -d '\r')
	echo "DPW| \$l"
	case \$l in
	*marco)
		sleep 1
		printf '%s\n' '$CRYPT_PASS' >&3 ;;
	" "[" "1][0-9]" "[a-z]*)
		phrase="\$phrase\$(printf '%s\n' "\$l" | awk '{
		    for (i = 2; i <= NF; i += 2) printf " %s", \$i }')" ;;
	"To see it again: "*)
		sleep 1
		set -- \$phrase
		printf '%s\n' "\$*" >&3 ;;
	esac
done < "\$d/out"
exec 3>&-
wait \$p
rc=\$?
set -- \$phrase
echo "DPW phrase=\$* rc=\$rc"
rm -f /etc/runit/runsvdir/default/$1
# On the disk before the end: the boot is stopped at DPW end, and a
# service still laid runs again in each boot after, beside the next.
sync
echo "DPW end"
exec sv down $1
CHECK
}
# root_takes <key>: the TPM image's root opens with key.
root_takes() {
	_l=$(sudo -n losetup -fP --show "$TIMG") || return 1
	printf '%s' "$1" | sudo -n cryptsetup open --test-passphrase \
	    "${_l}p3" --key-file - 2>/dev/null
	_rc=$?
	sudo -n losetup -d "$_l" 2>/dev/null
	return $_rc
}

if [ ! -f "$TVARS" ]; then
	skip_note "no TPM box: D's boots" 10
else
	dpw dpw password
	check_lay "$TIMG" dpw "$WORK/dpw" &&
	    pass "d: the tpm password service laid" ||
	    fail "d: the tpm password service not laid"
	tpm_boot dpw --nogo "USERNAME: " --done "DPW end"
	PHRASE=$(sed -n 's/.*DPW phrase=\([a-z ]*\) rc=0.*/\1/p' \
	    "$WORK/tpm-dpw.log" | tr -d '\r' | head -n 1)
	set -- $PHRASE
	[ $TRC -eq 0 ] && [ $# -eq 12 ] &&
	    pass "d: tpm password on the box: the phrase shown, taken back" ||
	    { tpm_said dpw; fail "d: tpm password (rc=$TRC)"; }

	tpm_boot d1 --nogo "TPM ERROR" --nogo "TPM seal missing" \
	    --nogo "sealed in /boot/efi" \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
	    --done "TPMCHECK end"
	[ $TRC -eq 0 ] && grep -aq \
	    'TPMCHECK tpm=2 locked=0 unseal=refused swm-wl=1' \
	    "$WORK/tpm-d1.log" &&
	    pass "d: the boot takes the TPM and the password, unlocked" ||
	    { tpm_said d1; fail "d: the TPM and password boot (rc=$TRC)"; }

	! root_takes "$CRYPT_PASS" && root_takes "$PHRASE" &&
	    pass "d: the root takes the recovery phrase, not the password" ||
	    fail "d: the root's keyslots"

	TLOOP=$(sudo -n losetup -fP --show "$TIMG") &&
	    sudo -n mount "${TLOOP}p1" "$WORK/tesp" &&
	    sudo -n sed -i 's/$/ panic=31/' \
	    "$WORK/tesp/EFI/scrotwmos/cmdline" &&
	    sudo -n umount "$WORK/tesp"
	[ -z "${TLOOP:-}" ] || sudo -n losetup -d "$TLOOP" 2>/dev/null || true
	tpm_boot drec --nogo "USERNAME: " \
	    --done "boot changed since last seal: tampering suspected"
	[ $TRC -eq 0 ] &&
	    pass "d: a changed boot halts, no prompt, tampering said" ||
	    { tpm_said drec; fail "d: the changed boot (rc=$TRC)"; }

	# The command line put back: the seal holds again.
	TLOOP=$(sudo -n losetup -fP --show "$TIMG") &&
	    sudo -n mount "${TLOOP}p1" "$WORK/tesp" &&
	    sudo -n sed -i 's/ panic=31$//' \
	    "$WORK/tesp/EFI/scrotwmos/cmdline" &&
	    sudo -n umount "$WORK/tesp"
	[ -z "${TLOOP:-}" ] || sudo -n losetup -d "$TLOOP" 2>/dev/null || true

	# "recovery" and the phrase at D's prompt: refused, the loader's
	# prompt never takes the phrase.
	SWM_TEST_PHRASE=$PHRASE
	export SWM_TEST_PHRASE
	tpm_boot drecno --nogo "TPM ERROR" \
	    --expect "USERNAME: " --send recovery \
	    --expect "PASSWORD: " --send-env SWM_TEST_PHRASE \
	    --done "ACCESS DENIED"
	[ $TRC -eq 0 ] &&
	    pass "d: recovery and the phrase at the prompt: refused" ||
	    { tpm_said drecno; fail "d: the prompt took the phrase (rc=$TRC)"; }

	tpm_boot d2 --nogo "TPM ERROR" \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
	    --done "TPMCHECK end"
	[ $TRC -eq 0 ] && grep -aq 'TPMCHECK tpm=2 ' "$WORK/tpm-d2.log" &&
	    pass "d: the command line put back, the TPM and password again" ||
	    { tpm_said d2; fail "d: the boot after the seal (rc=$TRC)"; }

	dpw dpwoff "password off"
	LAY_KEY="$PHRASE" check_lay "$TIMG" dpwoff "$WORK/dpwoff" &&
	    pass "d: the password off service laid" ||
	    fail "d: the password off service not laid"
	tpm_boot doff --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_TEST_PASS --done "DPW end"
	[ $TRC -eq 0 ] && grep -aq 'DPW phrase= rc=0' "$WORK/tpm-doff.log" &&
	    pass "d: tpm password off on the box" ||
	    { tpm_said doff; fail "d: tpm password off (rc=$TRC)"; }

	tpm_boot b2 --nogo "USERNAME: " --nogo "TPM ERROR" \
	    --done "TPMCHECK end"
	[ $TRC -eq 0 ] && grep -aq 'TPMCHECK tpm=1 locked=1 ' \
	    "$WORK/tpm-b2.log" && root_takes "$CRYPT_PASS" &&
	    ! root_takes "$PHRASE" &&
	    pass "d: off: the TPM alone again, the password on the root" ||
	    { tpm_said b2; fail "d: after password off (rc=$TRC)"; }
fi

# Not handled (doc/design-byol-timetravel.md, "The tools"): the
# disk key's rotation.  The restored box still opens by the old box's
# key; no leg asserts a new one yet.
echo "NOT TESTED: the disk key's rotation: the restored box keeps the old key"
tally_done
