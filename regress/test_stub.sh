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
# The M6 EFI boot stub unlocks a real keys.wrap under real firmware.
#
# We build swmstub.efi (freestanding gcc + freestanding libkeys -> ld
# i386pep -> PE32+ EFI app, no gnu-efi), write a keys.wrap fixture with
# mkkeys (one username+password slot, the same libkeys the stub unwraps
# with), drop both on a FAT ESP at the removable path, boot under
# qemu/OVMF, and drive the console: the stub reads keys.wrap, prompts, and
# unwraps the master with bcrypt_pbkdf + XSalsa20-Poly1305 (NaCl) in the
# boot environment.  A correct credential unlocks, the stub derives this
# world's boot-blob filename from the master, reads that blob off the ESP,
# decrypts and authenticates it (keys_blob_open -- NaCl secretbox over the
# whole image), and chainloads it (LoadImage/StartImage) -- proven by a
# stand-in payload that mkkeys sealed and the stub opens, which prints a
# marker.  The payload also takes the stub's initrd the way the kernel's
# EFI stub does (LoadFile2 on the Linux initrd device path), once: the
# world's sealed config (its hostname must match) and the boot handoff.  It
# finds no copy left in the stub's image, and no handoff EFI variable.  A
# missing or tampered config halts the stub, and so does a release image
# whose signed header is for another architecture or handoff.
# A wrong credential does not unlock (the negative control that proves the
# crypto is really gating); the stub asks again, and the right one then
# boots, in the same boot.  No password, wrong or right, is ever echoed.
# No disk, no root, no kvm.
# swminstall, the media's loader, rides the same harness: it paints the
# banner, then starts a signed image (the payload) and refuses a missing,
# tampered, short, foreign-key, release-key, wrong-arch or wrong-handoff
# one.  Both loaders turn the firmware watchdog off: a
# halt stays a halt.
#
# usage: sh test_stub.sh <dir of the TEST-key stubs>

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STUB_DIR="${1:?usage: sh test_stub.sh <dir of the TEST-key stubs>}"
STUB="$STUB_DIR/swmstub.efi"
INSTALL="$STUB_DIR/swminstall.efi"
PAYLOAD="$STUB_DIR/payload.efi"
ROGUE="$STUB_DIR/rogue_initrd.efi"
WATCHDOG="$STUB_DIR/watchdog.efi"
DRIVER="$ROOT/build/regress/qemu_console"
MKKEYS="$ROOT/build/regress/mkkeys"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-75}"		# bcrypt + AEAD in the guest, TCG-slow
TEST_USER=marco
TEST_PASS='correct horse battery staple'	# never echoed; must not leak
WRONG_PASS='zzz nine nine nine nope'		# disjoint from TEST_PASS
WRONG_USER=mallory				# not a slot in the container
# A QWERTZ password: de types each of its characters on another key than
# US.  The serial gives the stub US characters, as the firmware does; the
# keys a de user presses for DE_PASS are these, as US names them.
DE_PASS='zY-#+(_:'
DE_KEYS='yZ/\]*?>'
WD_WAIT=25		# watching a halt, past watchdog.efi's 10 s

. "$ROOT/regress/tally.sh"
. "$ROOT/regress/swtpm.sh"
PLAN=76

[ -f "$STUB" ] || skip "no swmstub.efi (make check-stub)"
[ -f "$INSTALL" ] || skip "no swminstall.efi (make check-stub)"
[ -f "$PAYLOAD" ] || skip "no payload.efi (make check-stub)"
[ -f "$ROGUE" ] || skip "no rogue_initrd.efi (make check-stub)"
[ -f "$WATCHDOG" ] || skip "no watchdog.efi (make check-stub)"
[ -x "$DRIVER" ] || skip "no qemu_console driver (make -C regress)"
[ -x "$MKKEYS" ] || skip "no mkkeys (make -C regress)"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/stub.XXXXXX")
TPID=""		# the swtpm of the measured boot, ours
cleanup() {
	[ -z "$TPID" ] || kill "$TPID" 2>/dev/null
	rm -rf "$WORK" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The world config mkkeys seals beside each boot blob (SWM_CONFDIR): the
# stub serves it ahead of the handoff, and halts without it.
TEST_HOST=stubworld-7
mkdir -p "$WORK/conf"
printf 'modkey = Mod4\n' > "$WORK/conf/$TEST_USER.conf"
printf 'LABEL=swmdata /swmdata xfs rw,noexec,crypt\n' > \
    "$WORK/conf/$TEST_USER.fstab"
printf '%s\n' "$TEST_HOST" > "$WORK/conf/$TEST_USER.hostname"
export SWM_CONFDIR="$WORK/conf"

# Removable-path ESP the firmware auto-boots (qemu's FAT emulation), plus a
# real keys.wrap with one slot for TEST_USER/TEST_PASS.
mkdir -p "$WORK/esp/EFI/BOOT"
cp "$STUB" "$WORK/esp/EFI/BOOT/BOOTX64.EFI"
# mkkeys writes keys.wrap AND drops the payload at this world's derived
# boot-blob filename (plaintext, this slice), so the stub finds the same
# name it computes from the master.
"$MKKEYS" "$WORK/esp/keys.wrap" "$TEST_USER" "$TEST_PASS" "$PAYLOAD" \
	> "$WORK/mkkeys.log" \
	|| { fail "mkkeys could not write the keys.wrap fixture"; tally_done; }
cat "$WORK/mkkeys.log"
# The digest of the boot image's signed header: what the stub measures.
HDG=$(sed -n "s/^mkkeys: '$TEST_USER' boot header digest //p" \
    "$WORK/mkkeys.log")

KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"

# ---- positive: the correct credential unlocks and chainloads ----
# --done is the chainloaded payload's marker, so driver rc==0 means the
# whole path ran: unlock -> derive blob name -> read blob -> LoadImage ->
# StartImage -> the payload printed.
cp "$OVMF_VARS" "$WORK/vars-ok.fd"
POK="$WORK/ok.log"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars-ok.fd" $KVM \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "chainload_test: payload OK" --timeout "$BOOT_SECS" \
    > "$POK" 2>"$WORK/ok-drv.log"
ORC=$?

# The stub prompts only after it has read and parsed keys.wrap.
grep -aqi "username: " "$POK" 2>/dev/null \
	&& pass "swmstub: read the keys.wrap container off the ESP" \
	|| { sed 's/^/    /' "$POK" 2>/dev/null | tail -20; \
	     fail "swmstub: did not read keys.wrap"; }

grep -aqF "ACCESS GRANTED" "$POK" 2>/dev/null \
	&& pass "swmstub: the correct credential unlocked the master" \
	|| { sed 's/^/    /' "$POK" 2>/dev/null | tail -20; \
	     fail "swmstub: correct credential did not unlock"; }

[ $ORC -eq 0 ] && grep -aqF "chainload_test: payload OK" "$POK" 2>/dev/null \
	&& pass "swmstub: chainloaded the boot image (LoadImage/StartImage)" \
	|| { sed 's/^/    /' "$POK" 2>/dev/null | tail -20; \
	     sed 's/^/    /' "$WORK/ok-drv.log" 2>/dev/null | tail -3; \
	     fail "swmstub: did not chainload the boot image (rc=$ORC)"; }

# The boot handoff: the payload takes it as the kernel's EFI stub does
# (LoadFile2 on the Linux initrd device path), checks the cpio, and a second
# taker gets nothing.  Then it scans the stub's whole loaded image for the
# payload and the master: none may be left -- the stub wiped its copy.
# mkkeys laid the disk blob, so a missing handoff is a failure, not a skip.
HO_OK="chainload_test: handoff initrd OK, served once, no copy in the stub"
grep -aqF "$HO_OK image" "$POK" 2>/dev/null &&
    ! grep -aqF "NO DATA UNLOCK" "$POK" 2>/dev/null \
	&& pass "swmstub: the handoff is served once; no copy in the stub" \
	|| { grep -aE 'chainload_test: handoff|NO DATA UNLOCK' "$POK" | \
	     sed 's/^/    /'; \
	     fail "swmstub: the handoff initrd was not served once"; }

# The world's config came first, and it is this world's.
tr -d '\r' < "$POK" | grep -aqx "chainload_test: config hostname $TEST_HOST" \
	&& pass "swmstub: the world's sealed config is served ahead of the handoff" \
	|| { grep -a 'chainload_test' "$POK" | sed 's/^/    /'; \
	     fail "swmstub: the world's config was not served"; }

# This world has no home blob: the handoff says so.
grep -aqF "chainload_test: handoff home key: no" "$POK" 2>/dev/null \
	&& pass "swmstub: a world with no home hands off no home key" \
	|| fail "swmstub: a world with no home handed off a home key"

# The boot partition (keys.h KEYS_CONFIG_PART_FILE): qemu's FAT emulation
# is an MBR disk, so its hard-drive node has no GPT GUID, and the stub
# names none and says nothing.  The same ESP made a file and its table
# made GPT, as the installer lays a disk, with a GUID of this run: the
# stub names it, as the kernel's uevent spells PARTUUID= (lower case,
# its first three fields little-endian).  The dom0 takes swmdata from
# that disk.
tr -d '\r' < "$POK" | grep -aqx "chainload_test: config boot partition none" \
	&& pass "swmstub: an ESP on an MBR disk: no boot partition named" \
	|| { grep -a 'chainload_test: config' "$POK" | sed 's/^/    /'; \
	     fail "swmstub: an ESP on an MBR disk named a boot partition"; }
PART_GUID=$(printf '%08x-5357-4d42-8000-%012x' $$ "$(date +%s)")
if qemu-img convert -f vvfat -O raw "fat:$WORK/esp" "$WORK/gpt.img" \
    > /dev/null 2>&1 && truncate -s +1M "$WORK/gpt.img" &&
    _start=$(sfdisk -d "$WORK/gpt.img" 2>/dev/null |
    sed -n 's/.*start= *\([0-9]*\), size= *\([0-9]*\).*/\1 \2/p') &&
    [ -n "$_start" ] && set -- $_start &&
    printf 'label: gpt\nfirst-lba: 34\nstart=%s, size=%s, type=%s, uuid=%s\n' \
    "$1" "$2" C12A7328-F81F-11D2-BA4B-00A0C93EC93B "$PART_GUID" |
    sfdisk -q "$WORK/gpt.img" > /dev/null 2>&1; then
	cp "$OVMF_VARS" "$WORK/vars-gpt.fd"
	PGPT="$WORK/gpt.log"
	SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
	    --img "$WORK/gpt.img" --mem 256 --ovmf "$OVMF" \
	    --vars "$WORK/vars-gpt.fd" $KVM \
	    --expect "username: " --send "$TEST_USER" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "chainload_test: payload OK" --timeout "$BOOT_SECS" \
	    > "$PGPT" 2>/dev/null
	tr -d '\r' < "$PGPT" |
	    grep -aqx "chainload_test: config boot partition $PART_GUID" &&
	    grep -aqF "$HO_OK image" "$PGPT" \
		&& pass "swmstub: an ESP on a GPT disk: its partition's GUID named, the kernel's way" \
		|| { grep -a 'chainload_test' "$PGPT" | sed 's/^/    /'; \
		     fail "swmstub: the GPT ESP's partition was not named ($PART_GUID)"; }
else
	fail "swmstub: could not make the GPT copy of the ESP (qemu-img, sfdisk)"
fi
rm -f "$WORK/gpt.img"

# A world with a home (mkkeys -m, SWM_HOME_OUT1): the stub opens its home
# blob and the handoff carries the key, still served once, still no copy
# left in the stub.  The raw key the fixture dumps is removed at once.
mkdir -p "$WORK/esp-home/EFI/BOOT"
cp "$WORK/esp/EFI/BOOT/BOOTX64.EFI" "$WORK/esp-home/EFI/BOOT/"
SWM_WPASS1="$TEST_PASS" SWM_HOME_OUT1="$WORK/home.key" "$MKKEYS" -m \
    "$WORK/esp-home/keys.wrap" "$WORK/esp-home" "$TEST_USER" "$PAYLOAD" \
    > /dev/null 2>&1 || { fail "mkkeys (home) fixture"; tally_done; }
rm -f "$WORK/home.key"
cp "$OVMF_VARS" "$WORK/vars-home.fd"
PHOME="$WORK/home.log"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp-home" --ovmf "$OVMF" --vars "$WORK/vars-home.fd" $KVM \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "chainload_test: payload OK" --timeout "$BOOT_SECS" \
    > "$PHOME" 2>/dev/null
grep -aqF "chainload_test: handoff home key: yes" "$PHOME" 2>/dev/null &&
    grep -aqF "$HO_OK image" "$PHOME" 2>/dev/null &&
    ! grep -aqF "HOME KEY" "$PHOME" 2>/dev/null \
	&& pass "swmstub: a world's home key rides the handoff, served once, no copy" \
	|| { grep -aE 'chainload_test|HOME|UNLOCK' "$PHOME" | sed 's/^/    /'; \
	     fail "swmstub: the home key did not ride the handoff"; }

# The layout's keymap (KEYS_KEYMAP_ESP, keymap_build): served unread after
# the config, before the handoff; none on the ESP, none served; one over
# KEYS_KEYMAP_MAX (256 KiB), refused, the boot goes on.
# km_leg <leg> [<bytes>]: the first ESP, with a keymap of that many bytes.
km_leg() {
	rm -rf "$WORK/esp-$1"
	cp -R "$WORK/esp" "$WORK/esp-$1"
	if [ -n "${2:-}" ]; then
		head -c "$2" /dev/zero | tr '\0' 'k' > "$WORK/esp-$1/keymap.xkb"
	else
		printf 'xkb_keymap { de };\n' > "$WORK/esp-$1/keymap.xkb"
	fi
	cp "$OVMF_VARS" "$WORK/vars-$1.fd"
	SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
	    --esp "$WORK/esp-$1" --ovmf "$OVMF" --vars "$WORK/vars-$1.fd" $KVM \
	    --expect "username: " --send "$TEST_USER" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "chainload_test: payload OK" --timeout "$BOOT_SECS" \
	    > "$WORK/$1.log" 2>/dev/null
	rm -rf "$WORK/esp-$1"
}
! grep -aqF "chainload_test: keymap" "$POK" 2>/dev/null &&
    grep -aqF "$HO_OK image" "$POK" 2>/dev/null \
	&& pass "swmstub: no keymap on the ESP: none served" \
	|| fail "swmstub: a keymap served with none on the ESP"
km_leg km
tr -d '\r' < "$WORK/km.log" |
    grep -aqx "chainload_test: keymap after the config: xkb_keymap { de };" &&
    grep -aqF "$HO_OK image" "$WORK/km.log" &&
    tr -d '\r' < "$WORK/km.log" |
    grep -aqx "chainload_test: config hostname $TEST_HOST" \
	&& pass "swmstub: the ESP keymap is served after the config, before the handoff" \
	|| { grep -a 'chainload_test' "$WORK/km.log" | sed 's/^/    /'; \
	     fail "swmstub: the ESP keymap was not served"; }
km_leg kmbig $((256 * 1024 + 1))
grep -aqF "chainload_test: payload OK" "$WORK/kmbig.log" &&
    ! grep -aqF "chainload_test: keymap" "$WORK/kmbig.log" &&
    grep -aqF "$HO_OK image" "$WORK/kmbig.log" \
	&& pass "swmstub: a keymap over KEYS_KEYMAP_MAX is refused, the boot goes on" \
	|| { grep -a 'chainload_test' "$WORK/kmbig.log" | sed 's/^/    /'; \
	     fail "swmstub: a keymap over KEYS_KEYMAP_MAX was served or stopped the boot"; }
# At the bound: served.
km_leg kmmax $((256 * 1024))
tr -d '\r' < "$WORK/kmmax.log" |
    grep -aq "^chainload_test: keymap after the config: k\{63\}$" &&
    grep -aqF "$HO_OK image" "$WORK/kmmax.log" \
	&& pass "swmstub: a keymap of KEYS_KEYMAP_MAX is served" \
	|| { grep -a 'chainload_test' "$WORK/kmmax.log" | sed 's/^/    /'; \
	     fail "swmstub: a keymap of KEYS_KEYMAP_MAX was not served"; }

# The machine's firmware (MKKEYS_FIRMWARE): one blob from the disk key,
# named in every world's config by its digest, served first, ahead of the
# config and the handoff.  A config that names none (the first boot's)
# serves none and says nothing.  One named that was tampered with, does
# not check, is not the digest's, or is gone: said, and the boot goes on
# without it.
grep -aqF "chainload_test: payload OK" "$POK" 2>/dev/null &&
    ! grep -aqF "chainload_test: firmware initrd first" "$POK" &&
    ! grep -aqF "FIRMWARE FAILED" "$POK" \
	&& pass "swmstub: a config that names no firmware: none served, nothing said" \
	|| fail "swmstub: a config with no firmware served or said one"
# fw_leg <leg> <MKKEYS_FIRMWARE> [tamper|gone]: its own ESP, booted.
fw_leg() {
	mkdir -p "$WORK/esp-$1/EFI/BOOT"
	cp "$WORK/esp/EFI/BOOT/BOOTX64.EFI" "$WORK/esp-$1/EFI/BOOT/"
	_fwb=$(MKKEYS_FIRMWARE=$2 "$MKKEYS" "$WORK/esp-$1/keys.wrap" \
	    "$TEST_USER" "$TEST_PASS" "$PAYLOAD" 2>/dev/null |
	    sed -n 's/^mkkeys: firmware blob -> \(.*\) (.*/\1/p')
	[ -n "$_fwb" ] && [ -f "$_fwb" ] || return 1
	case ${3:-} in
	tamper)	printf '\377' | dd of="$_fwb" bs=1 seek=40 conv=notrunc \
		    2>/dev/null ;;
	gone)	rm -f "$_fwb" ;;
	esac
	cp "$OVMF_VARS" "$WORK/vars-$1.fd"
	SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
	    --esp "$WORK/esp-$1" --ovmf "$OVMF" --vars "$WORK/vars-$1.fd" \
	    $KVM --expect "username: " --send "$TEST_USER" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "chainload_test: payload OK" --timeout "$BOOT_SECS" \
	    > "$WORK/$1.log" 2>/dev/null
}
fw_leg fw 1 || { fail "mkkeys (firmware) fixture"; tally_done; }
grep -aqF "chainload_test: firmware initrd first, swm-test.fw in it" \
    "$WORK/fw.log" 2>/dev/null &&
    grep -aqF "$HO_OK image" "$WORK/fw.log" 2>/dev/null &&
    tr -d '\r' < "$WORK/fw.log" |
    grep -aqx "chainload_test: config hostname $TEST_HOST" \
	&& pass "swmstub: the firmware is served first, then the config and the handoff" \
	|| { grep -aE 'chainload_test|FIRMWARE|UNLOCK' "$WORK/fw.log" | \
	     sed 's/^/    /'; fail "swmstub: the firmware was not served first"; }
for _l in "fwbad 1 tamper:a tampered blob" "fwcheck bad -:a record the check refuses" \
    "fwstale stale -:a blob not the config's digest" "fwgone 1 gone:a blob the config names, gone"; do
	_what=${_l#*:}
	set -- ${_l%%:*}
	fw_leg "$1" "$2" "$3" || { fail "mkkeys ($1) fixture"; continue; }
	grep -aqF "FIRMWARE FAILED -- BOOTING WITHOUT" "$WORK/$1.log" &&
	    ! grep -aqF "chainload_test: firmware initrd first" "$WORK/$1.log" &&
	    grep -aqF "$HO_OK image" "$WORK/$1.log" \
		&& pass "swmstub: $_what: said and left out; the boot goes on" \
		|| { grep -aE 'chainload_test|FIRMWARE|UNLOCK' "$WORK/$1.log" | \
		     sed 's/^/    /'; fail "swmstub: $_what: not refused alone"; }
done

# The handoff is no EFI variable: after ExitBootServices dom0 could not
# delete one.
grep -aqF "chainload_test: no handoff EFI variable" "$POK" 2>/dev/null \
	&& pass "swmstub: no handoff EFI variable exists" \
	|| fail "swmstub: a handoff EFI variable exists (or no check ran)"

# The password must never appear on the console.
if grep -aqF "$TEST_PASS" "$POK" 2>/dev/null; then
	fail "swmstub: the password was echoed to the console -- LEAK"
else
	pass "swmstub: the password was never echoed (no leak)"
fi

# retry_leg <tag> <user> <pass> <human>: one boot, a bad credential first,
# then the right one.  A failed unlock does not halt: the stub says ACCESS
# DENIED, waits, wipes the screen and says TRY AGAIN., then asks from the
# username again.  Each credential is typed as one line pair (user CR pass)
# when its round begins: the first on READY., the second on TRY AGAIN.
# (each once per boot).  A third line is typed on "unlock failed", inside
# the wait, as an operator typing the password again would: the stub must
# throw it away, or the username prompt would read and echo it.  No rule
# matches a prompt, so no round's reply can fire on another's.  The
# username prompt is then seen twice: the stub read the second pair
# through it.  Four checks: the first try is refused and the prompt comes
# back (not a halt); the second unlocks and chainloads; the line typed in
# the wait is gone; and no password, wrong or right, is on the console.
retry_leg() {
	_tag=$1; _user=$2; _pass=$3; _human=$4
	_vars="$WORK/vars-$_tag.fd"; _log="$WORK/$_tag.log"
	_early=typedinthewait
	cp "$OVMF_VARS" "$_vars"
	SWM_CRED1="$(printf '%s\r%s' "$_user" "$_pass")" \
	SWM_EARLY="$_early" \
	SWM_CRED2="$(printf '%s\r%s' "$TEST_USER" "$TEST_PASS")" \
	    timeout $((2 * BOOT_SECS + 30)) "$DRIVER" \
	    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$_vars" $KVM \
	    --expect "READY." --send-env SWM_CRED1 \
	    --expect "unlock failed" --send-env SWM_EARLY \
	    --expect "TRY AGAIN." --send-env SWM_CRED2 \
	    --done "chainload_test: payload OK" --nogo "ERROR" \
	    --timeout $((2 * BOOT_SECS)) \
	    > "$_log" 2>"$WORK/$_tag-drv.log"
	_rc=$?
	tr -d '\r' < "$_log" > "$WORK/$_tag.txt"
	_d=$(grep -anF "?ACCESS DENIED -- unlock failed" "$WORK/$_tag.txt" |
	    head -1 | cut -d: -f1)
	_t=$(grep -anF "TRY AGAIN." "$WORK/$_tag.txt" | head -1 | cut -d: -f1)
	_g=$(grep -anF "ACCESS GRANTED" "$WORK/$_tag.txt" | head -1 | cut -d: -f1)
	if [ "$(grep -acF "unlock failed" "$WORK/$_tag.txt")" = 1 ] &&
	    [ "$(grep -acF "USERNAME: " "$WORK/$_tag.txt")" = 2 ] &&
	    [ -n "$_d" ] && [ -n "$_t" ] && [ "$_d" -lt "$_t" ] &&
	    { [ -z "$_g" ] || [ "$_t" -lt "$_g" ]; }; then
		pass "swmstub: $_human does NOT unlock; the prompt comes back"
	else
		tail -20 "$WORK/$_tag.txt" | sed 's/^/    /'
		fail "swmstub: $_human -- not refused once, or no prompt after (rc=$_rc)"
	fi
	if [ $_rc -eq 0 ] && [ -n "$_g" ] &&
	    grep -aqF "chainload_test: payload OK" "$WORK/$_tag.txt"; then
		pass "swmstub: after $_human the right one unlocks and chainloads"
	else
		tail -20 "$WORK/$_tag.txt" | sed 's/^/    /'
		sed 's/^/    /' "$WORK/$_tag-drv.log" 2>/dev/null | tail -3
		fail "swmstub: after $_human the right one did not boot (rc=$_rc)"
	fi
	if grep -aqF "$_early" "$_log"; then
		fail "swmstub: a line typed in the wait after $_human was echoed -- LEAK"
	else
		pass "swmstub: a line typed in the wait after $_human is thrown away"
	fi
	if grep -aqF "$_pass" "$_log" || grep -aqF "$TEST_PASS" "$_log"; then
		fail "swmstub: a password was echoed around $_human -- LEAK"
	else
		pass "swmstub: neither password was echoed around $_human"
	fi
}

# ---- retry 1: a wrong password, then the right one ----
retry_leg badpass "$TEST_USER" "$WRONG_PASS" "a wrong password"

# ---- retry 2: a wrong username (it selects the world), then the right one ----
retry_leg baduser "$WRONG_USER" "$TEST_PASS" "an unknown username"

# ---- a de keys.wrap: the stub reads the firmware's keys in de ----
# keys.wrap names de (mkkeys, SWM_LAYOUT).  DE_PASS sent as it is, US
# characters, is not the password: the stub reads it in de, as other
# characters.  DE_KEYS, the keys a de user types for DE_PASS, unlocks.
mkdir -p "$WORK/esp-de/EFI/BOOT"
cp "$STUB" "$WORK/esp-de/EFI/BOOT/BOOTX64.EFI"
SWM_LAYOUT=de "$MKKEYS" "$WORK/esp-de/keys.wrap" "$TEST_USER" "$DE_PASS" \
    "$PAYLOAD" > "$WORK/mkkeys-de.log" ||
	{ fail "mkkeys could not write the de keys.wrap fixture"; tally_done; }
cp "$OVMF_VARS" "$WORK/vars-de.fd"
SWM_CRED1="$(printf '%s\r%s' "$TEST_USER" "$DE_PASS")" \
SWM_CRED2="$(printf '%s\r%s' "$TEST_USER" "$DE_KEYS")" \
    timeout $((2 * BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp-de" --ovmf "$OVMF" --vars "$WORK/vars-de.fd" $KVM \
    --expect "READY." --send-env SWM_CRED1 \
    --expect "TRY AGAIN." --send-env SWM_CRED2 \
    --done "chainload_test: payload OK" --nogo "ERROR" \
    --timeout $((2 * BOOT_SECS)) \
    > "$WORK/de.log" 2>"$WORK/de-drv.log"
_rc=$?
tr -d '\r' < "$WORK/de.log" > "$WORK/de.txt"
if [ "$(grep -acF "unlock failed" "$WORK/de.txt")" = 1 ]; then
	pass "swmstub: de: the QWERTZ password typed on US keys does NOT unlock"
else
	tail -20 "$WORK/de.txt" | sed 's/^/    /'
	fail "swmstub: de: the password's US characters unlocked, or no refusal"
fi
if [ $_rc -eq 0 ] && grep -aqF "ACCESS GRANTED" "$WORK/de.txt" &&
    grep -aqF "chainload_test: payload OK" "$WORK/de.txt"; then
	pass "swmstub: de: the keys a de user types for it unlock and boot"
else
	tail -20 "$WORK/de.txt" | sed 's/^/    /'
	sed 's/^/    /' "$WORK/de-drv.log" 2>/dev/null | tail -3
	fail "swmstub: de: the de keys did not unlock and boot (rc=$_rc)"
fi
if grep -aqF "$DE_PASS" "$WORK/de.log" ||
    grep -aqF "$DE_KEYS" "$WORK/de.log"; then
	fail "swmstub: de: a password was echoed -- LEAK"
else
	pass "swmstub: de: no password echoed"
fi

# ---- control: Ctrl-Alt-Del at the prompt resets the box ----
# The firmware's keyboard driver acts on Ctrl-Alt-Del while interrupts
# are on.  qemu runs -no-reboot, so the reset ends it and the driver says
# so.  Without this the lockout leg below could pass on a chord that
# never reached the firmware.
cp "$OVMF_VARS" "$WORK/vars-cad.fd"
timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars-cad.fd" $KVM \
    --done "USERNAME: " --nogo "ERROR" \
    --key "ctrl alt delete" --wait 10 \
    --timeout "$BOOT_SECS" \
    > "$WORK/cad.log" 2>"$WORK/cad-drv.log"
CRC=$?
if [ $CRC -eq 0 ] && grep -aqF "qemu exited" "$WORK/cad-drv.log"; then
	pass "swmstub: Ctrl-Alt-Del at the prompt resets the box (the control)"
else
	sed 's/^/    /' "$WORK/cad-drv.log" | tail -3
	fail "swmstub: Ctrl-Alt-Del at the prompt did not reset (rc=$CRC)"
fi

# ---- negative: three failed tries lock the stub out ----
# A wrong credential on READY. and on each TRY AGAIN. (two).  The third
# failure is the lockout: interrupts off, so the firmware reads no more
# keys and acts on no Ctrl-Alt-Del -- a warm reset would be three more
# tries.  Ctrl-Alt-Del goes in on the keyboard after it; qemu runs
# -no-reboot, so a reset would end it, and the driver would say so; the
# driver also says qemu took the chord (a "return"), so a key name qemu
# does not know cannot pass for a key the firmware ignored.
cp "$OVMF_VARS" "$WORK/vars-tries.fd"
SWM_BAD="$(printf '%s\r%s' "$TEST_USER" "$WRONG_PASS")" \
    timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars-tries.fd" $KVM \
    --expect "READY." --send-env SWM_BAD \
    --expect "TRY AGAIN." --send-env SWM_BAD \
    --done "power off to retry" --nogo "ERROR" \
    --key "ctrl alt delete" --wait 10 \
    --timeout "$BOOT_SECS" \
    > "$WORK/tries.log" 2>"$WORK/tries-drv.log"
TRC=$?
tr -d '\r' < "$WORK/tries.log" > "$WORK/tries.txt"
if [ $TRC -eq 0 ] &&
    [ "$(grep -acF "unlock failed" "$WORK/tries.txt")" = 3 ] &&
    [ "$(grep -acF "USERNAME: " "$WORK/tries.txt")" = 3 ] &&
    grep -aqF "?TOO MANY TRIES -- power off to retry" "$WORK/tries.txt" &&
    ! grep -aqF "ACCESS GRANTED" "$WORK/tries.txt"; then
	pass "swmstub: three failed tries lock the stub out"
else
	tail -20 "$WORK/tries.txt" | sed 's/^/    /'
	fail "swmstub: three failed tries did not lock the stub out (rc=$TRC)"
fi
if [ $TRC -eq 0 ] &&
    grep -aqF "send-key resp: {\"return\"" "$WORK/tries-drv.log" &&
    ! grep -aqE "qemu exited|killed by signal" "$WORK/tries-drv.log" &&
    [ "$(grep -acF "READY." "$WORK/tries.txt")" = 1 ]; then
	pass "swmstub: Ctrl-Alt-Del at the lockout does not reset the box"
else
	sed 's/^/    /' "$WORK/tries-drv.log" | tail -3
	fail "swmstub: Ctrl-Alt-Del at the lockout reset the box, or qemu did not take it (rc=$TRC)"
fi

# ---- negative 3: a valid credential but a badly-signed image does NOT boot ----
# A fresh ESP whose blob decrypts (valid AEAD under the right master) but
# carries a corrupted release signature: the correct credential unlocks and
# decrypts, then the stub's Ed25519 check must refuse to chainload.  This
# proves the release-signature gate is live end to end, not just in units.
mkdir -p "$WORK/esp-bad/EFI/BOOT"
cp "$STUB" "$WORK/esp-bad/EFI/BOOT/BOOTX64.EFI"
MKKEYS_BADSIG=1 "$MKKEYS" "$WORK/esp-bad/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$PAYLOAD" || { fail "mkkeys (badsig) could not write the fixture"; tally_done; }
cp "$OVMF_VARS" "$WORK/vars-badsig.fd"
PBAD="$WORK/badsig.log"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp-bad" --ovmf "$OVMF" --vars "$WORK/vars-badsig.fd" $KVM \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "chainload_test: payload OK" --nogo "boot image failed" \
    --timeout "$BOOT_SECS" \
    > "$PBAD" 2>"$WORK/badsig-drv.log"
BRC=$?
if [ $BRC -ne 0 ] && grep -aqF "ACCESS GRANTED" "$PBAD" 2>/dev/null \
    && grep -aqF "boot image failed" "$PBAD" 2>/dev/null \
    && ! grep -aqF "chainload_test: payload OK" "$PBAD" 2>/dev/null; then
	pass "swmstub: a badly-signed image unlocks but does NOT chainload (Ed25519 gating)"
else
	sed 's/^/    /' "$PBAD" 2>/dev/null | tail -20
	fail "swmstub: badly-signed image was not refused (rc=$BRC)"
fi

# boot_fail <tag> <espdir> <nogo> <human> [granted]: boot espdir with the
# CORRECT credential and assert the stub does NOT chainload -- the failure
# marker appears and the payload marker does not.  --nogo bails at the
# marker, so each of these boot-path failure legs is as fast as the
# positive one.  With granted, ACCESS GRANTED came first: the config passed
# and the boot image halted it, since a halt at the config prints the same
# "boot image failed".
boot_fail() {
	_tag=$1; _esp=$2; _nogo=$3; _human=$4
	_vars="$WORK/vars-$_tag.fd"; _log="$WORK/$_tag.log"
	cp "$OVMF_VARS" "$_vars"
	SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
	    --esp "$_esp" --ovmf "$OVMF" --vars "$_vars" $KVM \
	    --expect "username: " --send "$TEST_USER" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "chainload_test: payload OK" --nogo "$_nogo" \
	    --timeout "$BOOT_SECS" \
	    > "$_log" 2>"$WORK/$_tag-drv.log"
	_rc=$?
	if [ $_rc -ne 0 ] && grep -aqF "$_nogo" "$_log" 2>/dev/null \
	    && ! grep -aqF "chainload_test: payload OK" "$_log" 2>/dev/null \
	    && { [ -z "${5:-}" ] ||
	    grep -aqF "ACCESS GRANTED" "$_log" 2>/dev/null; }; then
		pass "swmstub: $_human"
	else
		sed 's/^/    /' "$_log" 2>/dev/null | tail -20
		fail "swmstub: $_human (rc=$_rc)"
	fi
}

# ---- boot-path failure legs (every terminal path the stub can hit) ----

# A missing keys.wrap: nothing to unlock, halt before prompting.
mkdir -p "$WORK/esp-nokeys/EFI/BOOT"
cp "$STUB" "$WORK/esp-nokeys/EFI/BOOT/BOOTX64.EFI"
boot_fail nokeys "$WORK/esp-nokeys" "cannot read keys.wrap" \
	"a missing keys.wrap halts cleanly"

# A corrupt keys.wrap (magic byte clobbered): refused at deserialize.
mkdir -p "$WORK/esp-badkeys/EFI/BOOT"
cp "$STUB" "$WORK/esp-badkeys/EFI/BOOT/BOOTX64.EFI"
"$MKKEYS" "$WORK/esp-badkeys/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$PAYLOAD" > /dev/null || { fail "mkkeys (badkeys) fixture"; tally_done; }
printf '\377' | dd of="$WORK/esp-badkeys/keys.wrap" bs=1 seek=0 count=1 \
	conv=notrunc 2>/dev/null
boot_fail badkeys "$WORK/esp-badkeys" "keys.wrap is corrupt" \
	"a corrupt keys.wrap is refused"

# A keys.wrap from before the TOTP mark: its slots alone (mkkeys -c).
# Said so, and what to do.
mkdir -p "$WORK/esp-oldkeys/EFI/BOOT"
cp "$STUB" "$WORK/esp-oldkeys/EFI/BOOT/BOOTX64.EFI"
"$MKKEYS" "$WORK/esp-oldkeys/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$PAYLOAD" > /dev/null ||
	{ fail "mkkeys (oldkeys) fixture"; tally_done; }
"$MKKEYS" -c "$WORK/esp-oldkeys/keys.wrap" ||
	{ fail "mkkeys -c (oldkeys) fixture"; tally_done; }
boot_fail oldkeys "$WORK/esp-oldkeys" \
	"keys.wrap: no TOTP mark: older install, or cut; reinstall" \
	"a keys.wrap from before the mark is said so"

# A valid container and config but no boot blob at the derived name:
# unlock, then fail.  mkkeys names each blob it writes.
mkdir -p "$WORK/esp-noblob/EFI/BOOT"
cp "$STUB" "$WORK/esp-noblob/EFI/BOOT/BOOTX64.EFI"
"$MKKEYS" "$WORK/esp-noblob/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$PAYLOAD" > "$WORK/noblob.mk" || { fail "mkkeys (noblob) fixture"; tally_done; }
_b=$(sed -n 's/^mkkeys: boot blob -> \(.*\) (.*/\1/p' "$WORK/noblob.mk")
[ -f "$_b" ] && rm -f "$_b" || { fail "mkkeys (noblob): no boot blob named"; tally_done; }
boot_fail noblob "$WORK/esp-noblob" "cannot read boot image" \
	"a missing boot image halts after unlock"

# cfg_fail <tag> <how> <human>: a world whose config is missing (rm: the
# blob mkkeys names is removed), sealed but unparseable (MKKEYS_BADCONFIG),
# or tampered (flip: a ciphertext byte flipped after sealing, past the
# 49-byte envelope header, KEYS_BLOB_HDR_LEN).  Every world has a config,
# so each is tamper or a broken install: the stub halts with the text of
# any failure after the unlock, and before it says ACCESS GRANTED -- that
# is how the leg knows the config, not the boot image, stopped it.
cfg_fail() {
	_tag=$1; _how=$2; _human=$3
	_knob=""; [ "$_how" = rm ] || [ "$_how" = flip ] || _knob=$_how
	mkdir -p "$WORK/esp-$_tag/EFI/BOOT"
	cp "$STUB" "$WORK/esp-$_tag/EFI/BOOT/BOOTX64.EFI"
	env ${_knob:+$_knob=1} "$MKKEYS" "$WORK/esp-$_tag/keys.wrap" \
	    "$TEST_USER" "$TEST_PASS" "$PAYLOAD" > "$WORK/$_tag.mk" ||
	    { fail "mkkeys ($_tag) fixture"; tally_done; }
	_c=$(sed -n "s/^mkkeys: config blob for '$TEST_USER' -> \(.*\) (.*/\1/p" \
	    "$WORK/$_tag.mk")
	[ -f "$_c" ] || { fail "mkkeys ($_tag): no config blob named"; tally_done; }
	case $_how in
	rm)	rm -f "$_c" ;;
	flip)	_o=$(od -An -tu1 -j 60 -N 1 "$_c" | tr -d ' ')
		printf "\\$(printf %03o $(( _o ^ 1 )))" |
		    dd of="$_c" bs=1 seek=60 count=1 conv=notrunc 2>/dev/null ;;
	esac
	boot_fail "$_tag" "$WORK/esp-$_tag" "boot image failed" "$_human"
	grep -aqF "ACCESS GRANTED" "$WORK/$_tag.log" 2>/dev/null \
		&& fail "swmstub: $_tag halted after ACCESS GRANTED, not at the config" \
		|| pass "swmstub: $_tag halted at the config, before ACCESS GRANTED"
}
cfg_fail nocfg rm "a missing world config halts after unlock"
cfg_fail parsecfg MKKEYS_BADCONFIG "a sealed but unparseable world config halts"
cfg_fail badcfg flip "a tampered world config halts after unlock"

# A world with no disk blob: keys.wrap's TOTP mark is checked with the
# disk key, and every world has one, so the stub halts after the unlock:
# the mark unchecked is a seal taken off unseen.
mkdir -p "$WORK/esp-nodisk/EFI/BOOT"
cp "$STUB" "$WORK/esp-nodisk/EFI/BOOT/BOOTX64.EFI"
"$MKKEYS" "$WORK/esp-nodisk/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$PAYLOAD" > "$WORK/nodisk.mk" || { fail "mkkeys (nodisk) fixture"; tally_done; }
_d=$(sed -n 's/^mkkeys: disk blob -> \(.*\) (.*/\1/p' "$WORK/nodisk.mk")
[ -f "$_d" ] && rm -f "$_d" || { fail "mkkeys (nodisk): no disk blob named"; tally_done; }
cp "$OVMF_VARS" "$WORK/vars-nodisk.fd"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp-nodisk" --ovmf "$OVMF" --vars "$WORK/vars-nodisk.fd" $KVM \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "codes not checked; power off" --timeout "$BOOT_SECS" \
    > "$WORK/nodisk.log" 2>/dev/null
tr -d '\r' < "$WORK/nodisk.log" > "$WORK/nodisk.txt"
grep -aqF "totp: disk key failed; codes not checked; power off" \
    "$WORK/nodisk.txt" && ! grep -aqF "chainload_test:" "$WORK/nodisk.txt" \
	&& pass "swmstub: no disk blob: the mark unchecked, a halt, no boot" \
	|| { grep -aE 'chainload_test|totp|UNLOCK' "$WORK/nodisk.txt" | \
	     sed 's/^/    /'; fail "swmstub: no disk blob did not halt"; }
# The screen is wiped of the username at the unlock, before the halt:
# the firmware's terminal sends a clear as ESC [ 2 J, and the last one
# must come before the halt's text, or the operator never sees it.
_c=$(grep -abo "$(printf '\033')\[2J" "$WORK/nodisk.txt" | tail -1 | cut -d: -f1)
_w=$(grep -abo "codes not checked" "$WORK/nodisk.txt" | tail -1 | cut -d: -f1)
if [ -n "$_c" ] && [ -n "$_w" ] && [ "$_c" -lt "$_w" ]; then
	pass "swmstub: the screen is wiped at the unlock and the halt stays"
else
	_m="clear at ${_c:-none}, halt at ${_w:-none}"
	fail "swmstub: no clear before the halt ($_m)"
fi

# A TOTP seal no TPM opens (no TPM here): the stub halts before the
# prompt, as a seal for another loader does; the prompt with no codes
# would take the password alone.  No command was sent: command and rc 0;
# the way back on its own line.
cp -R "$WORK/esp" "$WORK/esp-totp"
printf 'not a seal\n' > "$WORK/esp-totp/totp"
cp "$OVMF_VARS" "$WORK/vars-totp.fd"
timeout $((BOOT_SECS + 30)) "$DRIVER" \
    --esp "$WORK/esp-totp" --ovmf "$OVMF" --vars "$WORK/vars-totp.fd" $KVM \
    --done "swmtool unlock, then totp off" --timeout "$BOOT_SECS" \
    > "$WORK/totp.log" 2>/dev/null
tr -d '\r' < "$WORK/totp.log" > "$WORK/totp.txt"
_h="totp: TPM gave no code: command 0x00000000, rc 0x00000000; power off"
grep -aqF "$_h" "$WORK/totp.txt" &&
    grep -aqF "from the stick: swmtool unlock, then totp off" \
    "$WORK/totp.txt" &&
    ! grep -aqF "username:" "$WORK/totp.txt" \
	&& pass "swmstub: a TOTP seal no TPM opens halts before the prompt" \
	|| { grep -aE 'totp|username' "$WORK/totp.txt" | sed 's/^/    /'; \
	     fail "swmstub: a TOTP seal no TPM opens did not halt first"; }

# A config and a boot image that are not one pair: the config resealed
# naming another image's header (a digest byte flipped) -- it opens and
# parses, the image is genuine, and the stub refuses the two together.
mkdir -p "$WORK/esp-badpair/EFI/BOOT"
cp "$STUB" "$WORK/esp-badpair/EFI/BOOT/BOOTX64.EFI"
MKKEYS_BADPAIR=1 "$MKKEYS" "$WORK/esp-badpair/keys.wrap" "$TEST_USER" \
	"$TEST_PASS" "$PAYLOAD" > /dev/null 2>&1 ||
	{ fail "mkkeys (badpair) fixture"; tally_done; }
boot_fail badpair "$WORK/esp-badpair" "boot image failed" \
	"a config naming another boot image does NOT chainload" granted

# A tampered ciphertext byte: the AEAD tag fails at open (distinct from the
# badsig leg's Ed25519 failure).
mkdir -p "$WORK/esp-badct/EFI/BOOT"
cp "$STUB" "$WORK/esp-badct/EFI/BOOT/BOOTX64.EFI"
MKKEYS_BADCT=1 "$MKKEYS" "$WORK/esp-badct/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$PAYLOAD" || { fail "mkkeys (badct) fixture"; tally_done; }
boot_fail badct "$WORK/esp-badct" "boot image failed" \
	"a tampered boot image (AEAD) does NOT decrypt" granted

# A boot image signed by a key not built in (a good signature, the wrong
# key), sealed right: the stub trusts only its release key.
mkdir -p "$WORK/esp-otherkey/EFI/BOOT"
cp "$STUB" "$WORK/esp-otherkey/EFI/BOOT/BOOTX64.EFI"
MKKEYS_OTHERKEY=1 "$MKKEYS" "$WORK/esp-otherkey/keys.wrap" "$TEST_USER" \
	"$TEST_PASS" "$PAYLOAD" > /dev/null 2>&1 ||
	{ fail "mkkeys (otherkey) fixture"; tally_done; }
boot_fail otherkey "$WORK/esp-otherkey" "boot image failed" \
	"an image signed by a key not built in does NOT chainload" granted

# An installer kernel (the installer key's signature) sealed as a world's
# boot image: one key per purpose, the stub pins the release key only.
mkdir -p "$WORK/esp-instkey/EFI/BOOT"
cp "$STUB" "$WORK/esp-instkey/EFI/BOOT/BOOTX64.EFI"
MKKEYS_INSTALLERKEY=1 "$MKKEYS" "$WORK/esp-instkey/keys.wrap" "$TEST_USER" \
	"$TEST_PASS" "$PAYLOAD" > /dev/null 2>&1 ||
	{ fail "mkkeys (instkey) fixture"; tally_done; }
boot_fail instkey "$WORK/esp-instkey" "boot image failed" \
	"an installer kernel (the installer key's) does NOT chainload as a world" \
	granted

# A boot image signed right by the release key, its header for another
# architecture, for a handoff this stub does not speak (its own, one on),
# or for none, as the stub's own image is (swmstub.signed, the release
# key's other artifact): the stub holds the header to both.
_hv=$(sed -n 's/^#define KEYS_HANDOFF_VERSION[[:space:]]*\([0-9]*\)U.*/\1/p' \
    "$ROOT/lib/libkeys/keys.h")
[ -n "$_hv" ] || { fail "no KEYS_HANDOFF_VERSION in keys.h"; tally_done; }
for _h in "arch SWM_IMAGE_ARCH=2 another architecture" \
    "handoff SWM_IMAGE_HANDOFF=$((_hv + 1)) another handoff version" \
    "loader SWM_IMAGE_HANDOFF=0 no handoff, as the stub's own"; do
	set -- $_h
	_t=$1 _env=$2
	shift 2
	mkdir -p "$WORK/esp-hdr$_t/EFI/BOOT"
	cp "$STUB" "$WORK/esp-hdr$_t/EFI/BOOT/BOOTX64.EFI"
	env "$_env" "$MKKEYS" "$WORK/esp-hdr$_t/keys.wrap" "$TEST_USER" \
	    "$TEST_PASS" "$PAYLOAD" > /dev/null 2>&1 ||
	    { fail "mkkeys (hdr$_t) fixture"; tally_done; }
	boot_fail "hdr$_t" "$WORK/esp-hdr$_t" "boot image failed" \
	    "a release image signed for $* does NOT chainload" granted
done

# A foreign initrd provider before the stub: rogue_initrd.efi boots first,
# puts its own LoadFile2 on the Linux initrd device path, and starts the
# stub.  The kernel would take the initrd from whichever handle it finds, so
# the stub must be the only provider: it unlocks, then halts before
# StartImage, and the payload never runs.
mkdir -p "$WORK/esp-rogue/EFI/BOOT"
cp "$ROGUE" "$WORK/esp-rogue/EFI/BOOT/BOOTX64.EFI"
cp "$STUB" "$WORK/esp-rogue/swmstub.efi"
"$MKKEYS" "$WORK/esp-rogue/keys.wrap" "$TEST_USER" "$TEST_PASS" "$PAYLOAD" \
	|| { fail "mkkeys (rogue) fixture"; tally_done; }
boot_fail rogue "$WORK/esp-rogue" "boot image failed" \
	"a foreign initrd provider halts the stub"
grep -aqF "rogue_initrd: initrd provider installed" "$WORK/rogue.log" &&
    grep -aqF "ACCESS GRANTED" "$WORK/rogue.log" \
	&& pass "swmstub: the halt came after the unlock, with the provider up" \
	|| fail "swmstub: the rogue provider leg did not run as set up"

# A non-PE image, correctly signed and sealed: passes the crypto, LoadImage
# refuses it -- the last terminal path.
mkdir -p "$WORK/esp-notpe/EFI/BOOT"
cp "$STUB" "$WORK/esp-notpe/EFI/BOOT/BOOTX64.EFI"
dd if=/dev/urandom of="$WORK/garbage.bin" bs=4096 count=1 2>/dev/null
"$MKKEYS" "$WORK/esp-notpe/keys.wrap" "$TEST_USER" "$TEST_PASS" \
	"$WORK/garbage.bin" || { fail "mkkeys (notpe) fixture"; tally_done; }
boot_fail notpe "$WORK/esp-notpe" "LoadImage failed" \
	"a non-PE image passes crypto but LoadImage refuses it"

# ---- swminstall, the install media's loader ----
# It paints the stub's banner, then verifies installer.signed ([sig ||
# PE], mkkeys -i) under the installer key and starts it: the payload stands
# in for the installer kernel.  Nothing is typed.
# inst_esp <tag> [how]: an ESP with swminstall and installer.signed, the
# latter then made bad by <how>: none (no file), sig (a byte of the
# signature flipped), body (a byte of the PE flipped), short (10 bytes),
# other (a good signature by a key not built in), notpe (a signed file that
# is no PE), release (signed by the release key: a dom0 kernel's signature),
# arch (a header for another architecture), handoff (a header that says it
# takes the dom0's handoff: the installer's takes none).  Every image here
# says version 1, date 0.
inst_esp() {
	_e="$WORK/esp-inst-$1"
	_p=$PAYLOAD _k=
	if [ "${2:-}" = notpe ]; then
		_p=$WORK/inst-garbage.bin
		dd if=/dev/urandom of="$_p" bs=4096 count=1 2>/dev/null
	fi
	case ${2:-} in
	other)	_k=MKKEYS_OTHERKEY=1 ;;
	arch)	_k=SWM_IMAGE_ARCH=2 ;;
	handoff) _k=SWM_IMAGE_HANDOFF=$_hv ;;
	esac
	mkdir -p "$_e/EFI/BOOT"
	cp "$INSTALL" "$_e/EFI/BOOT/BOOTX64.EFI"
	if [ "${2:-}" = release ]; then
		env SWM_IMAGE_VERSION=1 SWM_IMAGE_DATE=0 "$MKKEYS" -r "$_e" "$_p" \
		    2>/dev/null &&
		    mv "$_e/dom0.signed" "$_e/installer.signed"
	else
		env SWM_IMAGE_VERSION=1 SWM_IMAGE_DATE=0 $_k "$MKKEYS" -i "$_e" \
		    "$_p" 2>/dev/null
	fi || { fail "mkkeys (swminstall $1) fixture"; tally_done; }
	case ${2:-} in
	none)	rm -f "$_e/installer.signed" ;;
	sig)	_at=10 ;;
	body)	_at=$(( 64 + 200 )) ;;
	short)	head -c 10 "$_e/installer.signed" > "$_e/short" &&
		    mv "$_e/short" "$_e/installer.signed" ;;
	esac
	case ${2:-} in
	sig | body)
		_o=$(od -An -tu1 -j "$_at" -N 1 "$_e/installer.signed" | tr -d ' ')
		printf "\\$(printf %03o $(( _o ^ 1 )))" | dd bs=1 seek="$_at" \
		    of="$_e/installer.signed" count=1 conv=notrunc 2>/dev/null ;;
	esac
}
# inst_boot <tag> <nogo>: boot it; the log in $WORK/inst-<tag>.log.
inst_boot() {
	cp "$OVMF_VARS" "$WORK/vars-inst-$1.fd"
	timeout $((BOOT_SECS + 30)) "$DRIVER" --esp "$WORK/esp-inst-$1" \
	    --ovmf "$OVMF" --vars "$WORK/vars-inst-$1.fd" $KVM \
	    --done "chainload_test: payload OK" --nogo "$2" \
	    --timeout "$BOOT_SECS" > "$WORK/inst-$1.log" 2>/dev/null
}

inst_esp ok
inst_boot ok "ERROR"
IRC=$?
tr -d '\r' < "$WORK/inst-ok.log" > "$WORK/inst-ok.txt"
# In order: the banner, the TEST line, LOADING, then the payload.
_ln() { grep -anF "$1" "$WORK/inst-ok.txt" | head -1 | cut -d: -f1; }
_w=$(_ln "WELCOME TO THE MACHINE") _t=$(_ln "** TEST KEY --")
_l=$(_ln "LOADING") _p=$(_ln "chainload_test: payload OK")
[ -n "$_w" ] && [ -n "$_t" ] && [ -n "$_l" ] && [ -n "$_p" ] &&
    [ "$_w" -lt "$_t" ] && [ "$_t" -lt "$_l" ] && [ "$_l" -lt "$_p" ] \
	&& pass "swminstall: the banner, the TEST line and LOADING come first" \
	|| { tail -20 "$WORK/inst-ok.txt" | sed 's/^/    /'; \
	     fail "swminstall: no banner before the load"; }
[ $IRC -eq 0 ] && grep -aqF "chainload_test: payload OK" \
    "$WORK/inst-ok.txt" \
	&& pass "swminstall: verified installer.signed and started it" \
	|| { tail -20 "$WORK/inst-ok.txt" | sed 's/^/    /'; \
	     fail "swminstall: did not start installer.signed (rc=$IRC)"; }
# The installer's initramfs is built in: swminstall offers the kernel none.
grep -aqF "chainload_test: handoff FAIL no initrd path" "$WORK/inst-ok.txt" \
	&& pass "swminstall: offers the kernel no initrd" \
	|| { grep -a chainload_test "$WORK/inst-ok.txt" | sed 's/^/    /'; \
	     fail "swminstall: an initrd was on offer to the kernel"; }

# inst_fail <tag> <how> <nogo> <human>
inst_fail() {
	inst_esp "$1" "$2"
	inst_boot "$1" "$3"
	_rc=$?
	if [ $_rc -ne 0 ] &&
	    grep -aqF "$3" "$WORK/inst-$1.log" 2>/dev/null &&
	    ! grep -aqF "chainload_test: payload OK" \
	    "$WORK/inst-$1.log" 2>/dev/null; then
		pass "swminstall: $4"
	else
		tail -20 "$WORK/inst-$1.log" | sed 's/^/    /'
		fail "swminstall: $4 (rc=$_rc)"
	fi
}
inst_fail none none "cannot read installer.signed" \
	"no installer.signed halts; nothing starts"
inst_fail sig sig "failed check" \
	"a flipped signature byte halts; nothing starts"
inst_fail body body "failed check" \
	"a flipped PE byte halts; nothing starts"
inst_fail short short "failed check" \
	"a file shorter than a signature halts; nothing starts"
inst_fail other other "failed check" \
	"a good signature by a key not built in halts; nothing starts"
inst_fail release release "failed check" \
	"a dom0 kernel (the release key's) as the installer halts; nothing starts"
inst_fail notpe notpe "LoadImage failed" \
	"a signed file that is no PE: LoadImage refuses it"
inst_fail arch arch "failed check" \
	"a signed header for another architecture halts; nothing starts"
inst_fail handoff handoff "failed check" \
	"a signed header that takes a handoff halts; nothing starts"

# A foreign initrd provider before swminstall (rogue_initrd.efi starts
# swmstub.efi by name: swminstall under that name).  The kernel would
# unpack its initrd over the verified initramfs: swminstall halts.
inst_esp rogue
_e=$WORK/esp-inst-rogue
mv "$_e/EFI/BOOT/BOOTX64.EFI" "$_e/swmstub.efi"
cp "$ROGUE" "$_e/EFI/BOOT/BOOTX64.EFI"
inst_boot rogue "another initrd provider is up"
_rc=$?
if [ $_rc -ne 0 ] &&
    grep -aqF "rogue_initrd: initrd provider installed" \
    "$WORK/inst-rogue.log" &&
    grep -aqF "another initrd provider is up" "$WORK/inst-rogue.log" &&
    ! grep -aqF "chainload_test: payload OK" "$WORK/inst-rogue.log"; then
	pass "swminstall: a foreign initrd provider halts it; nothing starts"
else
	tail -20 "$WORK/inst-rogue.log" | sed 's/^/    /'
	fail "swminstall: a foreign initrd provider did not halt it (rc=$_rc)"
fi

# ---- the firmware watchdog ----
# The boot manager arms the firmware watchdog before it starts a loader; a
# loader that halts must turn it off, or the halt becomes a reset.
# watchdog.efi arms it for 10 s and starts loader.efi, which halts on a
# missing file.  WD_WAIT seconds after the halt line the guest is still
# up: one banner, one halt line, and qemu, which runs -no-reboot, has not
# exited -- a reset would end it, and the driver would say so.
# wd_leg <tag> <loader> <halt line> <human>
wd_leg() {
	_e="$WORK/esp-wd-$1"
	mkdir -p "$_e/EFI/BOOT"
	cp "$WATCHDOG" "$_e/EFI/BOOT/BOOTX64.EFI"
	cp "$2" "$_e/loader.efi"
	cp "$OVMF_VARS" "$WORK/vars-wd-$1.fd"
	timeout $((BOOT_SECS + WD_WAIT + 30)) "$DRIVER" --esp "$_e" \
	    --ovmf "$OVMF" --vars "$WORK/vars-wd-$1.fd" $KVM \
	    --done "$3" --wait "$WD_WAIT" --timeout "$BOOT_SECS" \
	    > "$WORK/wd-$1.log" 2> "$WORK/wd-$1-drv.log"
	_rc=$?
	tr -d '\r' < "$WORK/wd-$1.log" > "$WORK/wd-$1.txt"
	if [ $_rc -eq 0 ] && grep -aqF "watchdog: armed" "$WORK/wd-$1.txt" &&
	    [ "$(grep -acF "WELCOME TO THE MACHINE" "$WORK/wd-$1.txt")" = 1 ] &&
	    [ "$(grep -acF "$3" "$WORK/wd-$1.txt")" = 1 ] &&
	    ! grep -aqE "qemu exited|killed by signal" "$WORK/wd-$1-drv.log"
	then
		pass "$4"
	else
		tail -20 "$WORK/wd-$1.txt" | sed 's/^/    /'
		sed 's/^/    /' "$WORK/wd-$1-drv.log" | tail -3
		fail "$4 (rc=$_rc)"
	fi
}
wd_leg inst "$INSTALL" "cannot read installer.signed" \
	"swminstall: the watchdog is off; its halt stays a halt"
wd_leg stub "$STUB" "cannot read keys.wrap" \
	"swmstub: the watchdog is off; its halt stays a halt"

# ---- the measure: under a TPM, PCR 8 is the cap, then the header ----
# The firmware's TCG2 protocol over swtpm: before the prompt the stub
# caps PCR 8 (measure.c's cap, on every boot, a TOTP seal or none), so
# the booted image unseals no seal; then it measures the digest of the
# image's signed header, before StartImage, and nothing else goes into
# it.  PCR 8 is then SHA-256(SHA-256(32 zero bytes || SHA-256(cap)) ||
# SHA-256(digest)), and the payload reads it.  With no TPM (the boots
# above) the payload reads none, and the boot is the same.
tr -d '\r' < "$POK" | grep -aqx "chainload_test: pcr none" \
	&& pass "swmstub: no TPM: nothing measured, the boot goes on" \
	|| { grep -a 'chainload_test: pcr' "$POK" | sed 's/^/    /'; \
	     fail "swmstub: no TPM, yet a PCR read"; }
if ! command -v swtpm > /dev/null 2>&1; then
	skip_note "no swtpm: the measured boot" 1
else
	tpm_start
	cp "$OVMF_VARS" "$WORK/vars-tpm.fd"
	SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 30)) "$DRIVER" \
	    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars-tpm.fd" $KVM \
	    --tpm "$WORK/tpm.sock" \
	    --expect "username: " --send "$TEST_USER" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "chainload_test: payload OK" --timeout "$BOOT_SECS" \
	    > "$WORK/tpm.log" 2> "$WORK/tpm-drv.log"
	TRC=$?
	tpm_stop
	_cap=$(sed -n 's/^static const char	cap\[\] = "\(.*\)";$/\1/p' \
	    "$ROOT/bin/swmstub/measure.c" | tr -d '\n' | sha256sum |
	    cut -c1-64)
	_p=$(printf '%064d%s' 0 "$_cap" | xxd -r -p | sha256sum | cut -c1-64)
	_d=$(printf '%s' "$HDG" | xxd -r -p | sha256sum | cut -c1-64)
	WANT=$(printf '%s%s' "$_p" "$_d" | xxd -r -p | sha256sum | cut -c1-64)
	[ $TRC -eq 0 ] && [ ${#HDG} -eq 128 ] &&
	    tr -d '\r' < "$WORK/tpm.log" | \
	    grep -aqx "chainload_test: pcr $WANT" \
		&& pass "swmstub: PCR 8: the cap, then the image's header" \
		|| { grep -a 'chainload_test: pcr' "$WORK/tpm.log" | \
		     sed 's/^/    /'; echo "    want $WANT"; \
		     sed 's/^/    /' "$WORK/tpm-drv.log" | tail -3; \
		     fail "swmstub: PCR 8 not cap, header (rc=$TRC)"; }
fi

tally_done
