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
# test_dom0_totp -- dom0's TOTP codes (swmtool totp, update-boot's
# offer), as the stick runs them, on a loop ESP mkkeys lays (two worlds:
# marco and a decoy), with this box's TPM and its event log, the stub and
# the release the TEST key signed.  keys.wrap's mark read as the stub
# checks it after the unlock (mkkeys -t, keys_totp_mark_check):
#
#   laid     the install's seal (appliance_totp's, by mkkeys -m) laid by
#	     provision, keys.wrap's mark on in its one write.
#   install  the mark off.
#   nostore  on with swmdata shut: refused, nothing changed (keys.wrap
#	     is written only with swmdata's journal readable).
#   on       marco's password: the loader's secret shown and its code
#	     typed back before the login's is shown; the seal on the ESP,
#	     nothing else; the mark on.
#   again    on while on, the decoy's password: refused, nothing changed.
#   same     update-boot, the loader the release's: nothing asked, the
#	     seal and the mark kept.
#   yes      update-boot, the loader changed, Enter (yes, the default):
#	     new codes, a new seal, the mark on.
#   no       the same, declined: the seal out, the mark off.
#   notty    the same with no tty: the seal out, the mark off.
#   wrong    off with a wrong password: refused, the codes kept.
#   gone     the seal taken off by hand: the mark refuses (the boot
#	     halts).
#   off      the seal out, the mark off.
#   noseal   on with no event log: the codes typed back, the seal
#	     refused: nothing laid, the mark off.  It unmounts securityfs,
#	     which only a namespace of its own (runbox) lets it do: outside
#	     one it is a skip.
#   planted  a seal put on the ESP with the mark off: the mark refuses
#	     (the boot halts, not codes not the phone's).
#   loader   an ESP loader not the release's stub: on refused.
#   badcode  update-boot, the loader changed, new codes asked and the
#	     phone's never typed: the seal out, the mark off.
#   shut     update-boot, the loader changed, codes on, swmdata shut:
#	     refused before anything is written.
#   tamper   update-boot, the loader changed, the seal taken off by
#	     hand: the mark said ("codes gone") before the codes go off.
#   reclaim  update-boot, the loader changed, codes on, swmdata's store
#	     holding a change of worlds cut off before keys.wrap: the
#	     change taken back first (its file on the ESP gone, the
#	     journal gone), then the codes off.
#   older    a keys.wrap from before the mark: update-boot says so and
#	     exits 3, nothing written.
#
# swmdata's store, for every leg but nostore and shut: a dm device on
# the loop disk's second partition, so it is on the ESP's disk, as the
# installer lays them (SWM_STORE).
#
# The stub's halts before the prompt are check-stub's; the codes on the
# screen need a boot, and the install's offer (totp_offer) a tty install:
# both by hand (doc/design-dom0-tpm.md, "TOTP codes").
#
# usage: sh test_dom0_totp.sh <regress builddir> <swmstub.efi>  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=20

B=${1:?usage: test_dom0_totp.sh <regress builddir> <swmstub.efi>}
STUB=${2:?usage: test_dom0_totp.sh <regress builddir> <swmstub.efi>}
SW=$B/swmtool-test
MK=$B/mkkeys
CODE=$B/totp_code

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$MK" ] && [ -x "$CODE" ] && [ -f "$STUB" ] ||
    skip "not built"
[ -c /dev/tpmrm0 ] || skip "no TPM (/dev/tpmrm0)"
EVLOG=/sys/kernel/security/tpm0/binary_bios_measurements
[ -r $EVLOG ] || mount -t securityfs none /sys/kernel/security 2>/dev/null
[ -r $EVLOG ] || skip "no TPM event log"
for t in sfdisk mkfs.vfat mkfs.ext4 dmsetup blockdev script losetup; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done

umask 077
W=$(mktemp -d "${TMPDIR:-/tmp}/dtotp.XXXXXX") || exit 1
chmod 700 "$W"
L=
DM=
cleanup() {
	umount "$W/esp" 2>/dev/null
	umount "$W/store" 2>/dev/null
	[ -z "$DM" ] || dmsetup remove --noudevsync "$DM" 2>/dev/null
	[ -z "$L" ] || losetup -d "$L" 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

export SWM_IMAGE_VERSION=1 SWM_IMAGE_DATE=1
mkdir -p "$W/rel" "$W/conf" "$W/esp" "$W/efi"
echo "dom0 image" > "$W/image"
"$MK" -r "$W/rel" "$W/image" > "$W/mk.log" 2>&1 &&
    "$MK" -b "$W/rel" "$STUB" >> "$W/mk.log" 2>&1 ||
    { sed 's/^/    /' "$W/mk.log"; fail "mkkeys: the release"; tally_done; }
for u in marco decoy; do
	printf 'session_default = host\n' > "$W/conf/$u.conf"
	: > "$W/conf/$u.fstab"
	printf '%s\n' "$u" > "$W/conf/$u.hostname"
done

truncate -s 96M "$W/disk.img"
L=$(losetup -fP --show "$W/disk.img") || skip "no loop device"
printf 'label: gpt\n,64M,U\n,,L\n' | sfdisk -q "$L"
partx -u "$L" 2>/dev/null
mkfs.vfat -n ESP "${L}p1" > /dev/null
mount "${L}p1" "$W/esp"
E=$W/esp
mkdir -p "$E/EFI/BOOT"
cp "$STUB" "$E/EFI/BOOT/BOOTX64.EFI"
SWM_CONFDIR="$W/conf" SWM_WPASS1=pass-m SWM_WPASS2=pass-d \
    "$MK" -m "$E/keys.wrap" "$E" marco "$W/rel/dom0.signed" \
    decoy "$W/rel/dom0.signed" >> "$W/mk.log" 2>&1 ||
    { sed 's/^/    /' "$W/mk.log"; fail "mkkeys: the worlds"; tally_done; }
umount "$E"
DM=dtotp$$
echo "0 $(blockdev --getsz "${L}p2") linear ${L}p2 0" |
    dmsetup create --noudevsync "$DM" && dmsetup mknodes "$DM" &&
    mkfs.ext4 -q "/dev/mapper/$DM" && mkdir -p "$W/store" &&
    mount "/dev/mapper/$DM" "$W/store" ||
    { fail "swmdata's store: not made"; tally_done; }
export SWM_STORE="$W/store"

printf 'marco pass-m\n' > "$W/pw.m"
printf 'decoy pass-d\n' > "$W/pw.d"
printf 'marco wrong\n' > "$W/pw.x"
export SWM_EFI="$W/efi"
DEV=${L}p1
REL=$W/rel/dom0.signed

# The ESP read: files is how many, sealed the seal's bytes in hex, mark
# the stub's answer for keys.wrap's mark.
look() {
	mount -o ro "$DEV" "$E" || return 1
	FILES=$(find "$E" -maxdepth 1 -type f | wc -l)
	SEALED=$(od -An -tx1 "$E/totp" 2>/dev/null | tr -d ' \n')
	MARK=$(SWM_WPASS1=pass-m "$MK" -t "$E" marco 2>&1)
	umount "$E"
}

# The ESP's loader, one byte more: no longer the release's stub.
loader_new() {
	mount "$DEV" "$E" && printf x >> "$E/EFI/BOOT/BOOTX64.EFI" &&
	    umount "$E"
}

# drive <log> <command...>: the command on a pty, the answer ANSWER
# typed first when it is set (empty: Enter), and the phone's code for each secret
# typed when that secret is shown (WRONG set: the loader's three tries
# a code not the phone's).
drive() {
	_log=$1
	shift
	rm -f "$W/in" "$W/out"
	mkfifo "$W/in" "$W/out"
	script -qec "$*" /dev/null < "$W/in" > "$W/out" 2>&1 &
	_pid=$!
	exec 3> "$W/in"
	[ -z "${ANSWER+set}" ] || printf '%s\n' "$ANSWER" >&3
	while IFS= read -r _l || [ -n "$_l" ]; do
		_l=$(printf '%s' "$_l" | tr -d '\r')
		printf '%s\n' "$_l" >> "$_log"
		case $_l in
		*"dom0-boot uri: "*|*"dom0-login uri: "*)
			_s=${_l#*secret=}; _s=${_s%%&*}
			sleep 1
			if [ -n "${WRONG:-}" ]; then
				printf '000 000\n000 000\n000 000\n' >&3
			else
				"$CODE" "$_s" >&3
			fi ;;
		esac
	done < "$W/out"
	exec 3>&-
	wait $_pid
}

# provision lays a seal the install hands it, the mark on.
mkdir -p "$W/esp2"
printf 'an install seal\n' > "$W/seal"
SWM_TOTP_SEAL="$W/seal" SWM_CONFDIR="$W/conf" SWM_WPASS1=pass-m \
    SWM_WPASS2=pass-d "$MK" -m "$W/esp2/keys.wrap" "$W/esp2" marco "$REL" \
    decoy "$REL" > "$W/laid.log" 2>&1
M2=$(SWM_WPASS1=pass-d "$MK" -t "$W/esp2" decoy 2>&1)
cmp -s "$W/seal" "$W/esp2/totp" && [ "$M2" = "totp: on" ] &&
    pass "laid: the install's seal laid by provision, the mark on" ||
    { sed 's/^/    /' "$W/laid.log"; fail "laid: $M2"; }

look
F0=$FILES
[ "$MARK" = "totp: off" ] && [ -z "$SEALED" ] &&
    pass "install: keys.wrap's mark off, no seal" ||
    fail "install: the mark $MARK"

# swmdata shut: refused before a credential is asked (none to ask on here:
# asked, it would say so).
unset SWM_STORE
"$SW" totp on --esp "$DEV" "$REL" < /dev/null > "$W/nostore.log" 2>&1
export SWM_STORE="$W/store"
look
grep -q "swmdata not open: swmtool unlock first" "$W/nostore.log" &&
    grep -q "totp: nothing changed" "$W/nostore.log" &&
    ! grep -q "no terminal to ask on" "$W/nostore.log" &&
    [ -z "$SEALED" ] && [ "$MARK" = "totp: off" ] &&
    pass "nostore: swmdata shut: on refused before the credential" ||
    { sed 's/^/    /' "$W/nostore.log"; fail "nostore: $MARK"; }

drive "$W/on.log" "$SW totp on --esp $DEV --passwords $W/pw.m $REL"
look
S1=$SEALED
# The loader's code asked before the login's secret is shown.
a=$(grep -n "Boot code from the phone?" "$W/on.log" | head -1 | cut -d: -f1)
b=$(grep -n "dom0-login uri: " "$W/on.log" | head -1 | cut -d: -f1)
grep -q "totp: on$" "$W/on.log" && [ -n "$S1" ] &&
    [ "$FILES" -eq $((F0 + 1)) ] && [ "$MARK" = "totp: on" ] &&
    [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] &&
    pass "on: one secret at a time; the seal alone laid, the mark on" ||
    { sed 's/^/    /' "$W/on.log"; fail "on: $MARK ($F0 -> $FILES)"; }

"$SW" totp on --esp "$DEV" --passwords "$W/pw.d" "$REL" \
    < /dev/null > "$W/again.log" 2>&1
R=$?
look
[ $R -ne 0 ] && grep -q "on already" "$W/again.log" && [ "$SEALED" = "$S1" ] &&
    pass "again: on while on refused, the decoy's too; nothing changed" ||
    { sed 's/^/    /' "$W/again.log"; fail "again: not refused"; }

drive "$W/same.log" "$SW update-boot --esp $DEV --passwords $W/pw.m $REL"
look
! grep -q "^totp:" "$W/same.log" && [ "$SEALED" = "$S1" ] &&
    [ "$MARK" = "totp: on" ] &&
    pass "same: the loader the release's: nothing asked, the codes kept" ||
    { sed 's/^/    /' "$W/same.log"; fail "same: $MARK"; }

loader_new
# As the stick runs it: stdout a pipe to its log (tee), the codes asked
# and the secrets shown on the terminal alone.
ANSWER= drive "$W/yes.log" \
    "$SW update-boot --esp $DEV --passwords $W/pw.m $REL | tee $W/yes.tee"
look
S2=$SEALED
grep -q "Phone codes on.$" "$W/yes.log" && [ -n "$S2" ] && [ "$S2" != "$S1" ] &&
    [ "$MARK" = "totp: on" ] && grep -q "dom0-login uri: " "$W/yes.log" &&
    grep -q "Phone codes on.$" "$W/yes.tee" && ! grep -q "secret" "$W/yes.tee" &&
    pass "yes: a new loader, new codes, a new seal; no secret in the log" ||
    { sed 's/^/    /' "$W/yes.log"; fail "yes: $MARK"; }

loader_new
ANSWER=n drive "$W/no.log" \
    "$SW update-boot --esp $DEV --passwords $W/pw.m $REL"
look
grep -q "Phone codes off: the next boot asks" "$W/no.log" &&
    [ -z "$SEALED" ] && [ "$MARK" = "totp: off" ] &&
    [ "$FILES" -eq "$F0" ] &&
    pass "no: declined: the seal out, the mark off" ||
    { sed 's/^/    /' "$W/no.log"; fail "no: $MARK ($FILES files)"; }

drive "$W/on2.log" "$SW totp on --esp $DEV --passwords $W/pw.d $REL"
loader_new
"$SW" update-boot --esp "$DEV" --passwords "$W/pw.m" "$REL" \
    < /dev/null > "$W/notty.log" 2>&1
U=$?
look
[ $U -eq 0 ] && grep -q "no terminal: phone codes not offered" "$W/notty.log" &&
    [ -z "$SEALED" ] && [ "$MARK" = "totp: off" ] &&
    pass "notty: no tty: the seal out, the mark off" ||
    { sed 's/^/    /' "$W/on2.log" "$W/notty.log"; fail "notty: $MARK"; }

drive "$W/on3.log" "$SW totp on --esp $DEV --passwords $W/pw.m $REL"
look
S3=$SEALED
"$SW" totp off --esp "$DEV" --passwords "$W/pw.x" > "$W/wrong.log" 2>&1
R=$?
look
[ $R -ne 0 ] && [ -n "$S3" ] && [ "$SEALED" = "$S3" ] &&
    [ "$MARK" = "totp: on" ] &&
    pass "wrong: off with a wrong password refused, the codes kept" ||
    { sed 's/^/    /' "$W/on3.log" "$W/wrong.log"; fail "wrong: $MARK"; }

mount "$DEV" "$E" && cp "$E/totp" "$W/totp.kept" && rm "$E/totp" &&
    umount "$E"
look
[ "$MARK" = "totp: refused" ] &&
    pass "gone: the seal taken off by hand: the mark refuses it" ||
    fail "gone: $MARK"
mount "$DEV" "$E" && cp "$W/totp.kept" "$E/totp" && umount "$E"

"$SW" totp off --esp "$DEV" --passwords "$W/pw.d" > "$W/off.log" 2>&1
look
grep -q "^totp: off" "$W/off.log" && [ -z "$SEALED" ] &&
    [ "$MARK" = "totp: off" ] && [ "$FILES" -eq "$F0" ] &&
    pass "off: the decoy's password: the mark off, the seal out" ||
    { sed 's/^/    /' "$W/off.log"; fail "off: $MARK ($FILES files)"; }

# The event log hidden: tpm_totp_seal fails after the phone's codes.
umount /sys/kernel/security 2>/dev/null
if [ -r $EVLOG ]; then
	skip_note "noseal: the event log not hidden" 1
else
	drive "$W/noseal.log" \
	    "$SW totp on --esp $DEV --passwords $W/pw.m $REL"
	mount -t securityfs none /sys/kernel/security 2>/dev/null
	look
	grep -q "no TPM event log" "$W/noseal.log" &&
	    ! grep -q "totp: on$" "$W/noseal.log" && [ -z "$SEALED" ] &&
	    [ "$MARK" = "totp: off" ] && [ "$FILES" -eq "$F0" ] &&
	    pass "noseal: the seal refused: nothing laid, the mark off" ||
	    { sed 's/^/    /' "$W/noseal.log"; fail "noseal: $MARK"; }
fi
[ -r $EVLOG ] || mount -t securityfs none /sys/kernel/security 2>/dev/null

mount "$DEV" "$E" && cp "$W/totp.kept" "$E/totp" && umount "$E"
look
[ "$MARK" = "totp: refused" ] &&
    pass "planted: a seal put on with the mark off: the mark refuses it" ||
    fail "planted: $MARK"
mount "$DEV" "$E" && rm "$E/totp" && umount "$E"

loader_new
"$SW" totp on --esp "$DEV" --passwords "$W/pw.m" "$REL" \
    < /dev/null > "$W/loader.log" 2>&1
R=$?
look
[ $R -ne 0 ] && grep -q "loader not this release's stub" "$W/loader.log" &&
    [ -z "$SEALED" ] && [ "$MARK" = "totp: off" ] &&
    pass "loader: a loader not the release's stub: on refused" ||
    { sed 's/^/    /' "$W/loader.log"; fail "loader: $MARK"; }

"$SW" update-boot --esp "$DEV" --passwords "$W/pw.m" "$REL" \
    < /dev/null > "$W/back.log" 2>&1 &&
    drive "$W/on4.log" "$SW totp on --esp $DEV --passwords $W/pw.m $REL"
look
S4=$SEALED
loader_new
WRONG=1 ANSWER=y drive "$W/bad.log" \
    "$SW update-boot --esp $DEV --passwords $W/pw.m $REL"
look
[ -n "$S4" ] && grep -q "Phone codes off: the next boot asks" \
    "$W/bad.log" && [ -z "$SEALED" ] && [ "$MARK" = "totp: off" ] &&
    [ "$FILES" -eq "$F0" ] &&
    pass "badcode: new codes not typed back: the seal out, the mark off" ||
    { sed 's/^/    /' "$W/back.log" "$W/on4.log" "$W/bad.log";
      fail "badcode: $MARK ($FILES files)"; }

# Codes on, the loader changed, swmdata shut: nothing written.
drive "$W/on6.log" "$SW totp on --esp $DEV --passwords $W/pw.m $REL"
look
S6=$SEALED
loader_new
mount -o ro "$DEV" "$E" && LD0=$(sha256sum < "$E/EFI/BOOT/BOOTX64.EFI") &&
    umount "$E"
unset SWM_STORE
"$SW" update-boot --esp "$DEV" --passwords "$W/pw.m" "$REL" \
    < /dev/null > "$W/shut.log" 2>&1
U=$?
export SWM_STORE="$W/store"
look
mount -o ro "$DEV" "$E" && LD1=$(sha256sum < "$E/EFI/BOOT/BOOTX64.EFI") &&
    umount "$E"
[ $U -ne 0 ] && grep -q "the data disk not open: swmtool unlock first; nothing" \
    "$W/shut.log" && [ -n "$S6" ] && [ "$SEALED" = "$S6" ] &&
    [ "$MARK" = "totp: on" ] && [ "$LD0" = "$LD1" ] &&
    pass "shut: codes on, swmdata shut: update-boot writes nothing" ||
    { sed 's/^/    /' "$W/on6.log" "$W/shut.log"; fail "shut: $MARK"; }

# The seal taken off by hand, the loader changed: said, then off.
mount "$DEV" "$E" && rm "$E/totp" && umount "$E"
ANSWER=n drive "$W/tamper.log" \
    "$SW update-boot --esp $DEV --passwords $W/pw.m $REL"
look
a=$(grep -n "codes gone; tampering suspected" "$W/tamper.log" | head -1 |
    cut -d: -f1)
b=$(grep -n "Phone codes off: the next boot" "$W/tamper.log" | head -1 | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] && [ -z "$SEALED" ] &&
    [ "$MARK" = "totp: off" ] &&
    pass "tamper: a mark not the ESP's said before the codes go off" ||
    { sed 's/^/    /' "$W/tamper.log"; fail "tamper: $MARK"; }

drive "$W/on5.log" "$SW totp on --esp $DEV --passwords $W/pw.m $REL"
# A change of worlds cut off before keys.wrap: the journal names keys.wrap
# as it is now and a file it made on the ESP.
GONE=0123456789abcdef
mount "$DEV" "$E" && : > "$E/$GONE" &&
    { printf 'swm-adding 2\nwrap %s\nesp %s\n' \
    "$(od -An -tx1 -v "$E/keys.wrap" | tr -d ' \n')" "$GONE" \
    > "$W/store/.adding"; } && umount "$E"
loader_new
ANSWER=n drive "$W/reclaim.log" \
    "$SW update-boot --esp $DEV --passwords $W/pw.m $REL"
look
mount -o ro "$DEV" "$E" && { [ -e "$E/$GONE" ] && G=1 || G=0; } && umount "$E"
grep -q "reclaim: change of worlds cut off before keys.wrap: 1 of" \
    "$W/reclaim.log" && [ "$G" = 0 ] && [ ! -e "$W/store/.adding" ] &&
    grep -q "Phone codes off: the next boot asks" "$W/reclaim.log" &&
    [ "$MARK" = "totp: off" ] && [ -z "$SEALED" ] &&
    pass "reclaim: update-boot takes a cut-off change back first" ||
    { sed 's/^/    /' "$W/on5.log" "$W/reclaim.log";
      fail "reclaim: $MARK (file $G)"; }

# A keys.wrap from before the TOTP mark: its slots alone (mkkeys -c).
# Said, exit 3: nothing written, the stick's wizard back.
mount "$DEV" "$E" && cp "$E/keys.wrap" "$W/wrap.keep" &&
    "$MK" -c "$E/keys.wrap" && umount "$E"
mount -o ro "$DEV" "$E" && cp "$E/keys.wrap" "$W/wrap.old" && umount "$E"
"$SW" update-boot --esp "$DEV" --passwords "$W/pw.m" "$REL" \
    < /dev/null > "$W/older.log" 2>&1
R=$?
mount -o ro "$DEV" "$E" && cmp -s "$E/keys.wrap" "$W/wrap.old" && O=1 || O=0
umount "$E"
[ $R -eq 3 ] && [ "$O" = 1 ] &&
    grep -q "update-boot: keys.wrap: no TOTP mark: older install, or cut" \
    "$W/older.log" &&
    pass "older: keys.wrap without mark: said, exit 3, nothing written" ||
    { sed 's/^/    /' "$W/older.log"; fail "older: exit $R"; }
mount "$DEV" "$E" && cp "$W/wrap.keep" "$E/keys.wrap" && umount "$E"

tally_done
