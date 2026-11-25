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
# test_byol_totp -- byol's TOTP code (swmtool totp), on a
# loop disk in a mount namespace of its own, /etc and /usr/lib overlaid
# on a tmpfs, with this box's TPM and its event log: A (keys.wrap's dom0
# TOTP mark off, mkkeys -t), then the TPM (B), then the TPM and the
# password (D), then:
#
#   refused  in B: totp with a dom0's option: a usage; preboot tpm totp:
#	     a usage, gone; preboot tpm with no ESP, or a dom0's: byol
#	     only.
#   on       over a stub from before the codes: D's login asked, the
#	     tree's laid; the loader's and the login's secrets shown, each
#	     phone code (totp_code) typed back: the root's key file a new
#	     KEK and both secrets, 72 bytes, each sealed file 40 bytes
#	     more than the KEK's alone.  The old KEK opens no D slot.
#   again    totp while on: refused, nothing changed.
#   seal     tpm seal keeps the secrets.
#   off      without the login's password: refused; with it: a new KEK
#	     alone, sealed and written.
#   tty      totp with no tty: refused.  rtc: an RTC an hour off
#	     (since_epoch bound over): refused.
#   back     a listed kernel with no files: its seal fails, and the
#	     seals, the key file, the stub and keys.wrap are put back.
#   wrong    codes that are not the phone's: refused, nothing changed;
#	     a wrong loader code, then the phone's: asked again, on, a
#	     KEK new again.
#   b        totp in B: refused.  password off (D to B): the key file
#	     the KEK alone, nothing sealed again.
#   a        tpm off (B to A) without the password: refused; with it:
#	     the key file and the sealed files gone.
#
# The stub's half, the code on the screen, needs a D boot: by hand
# (doc/design-byol-tpm.md, "D's slots and boot").
#
# usage: sh test_byol_totp.sh <builddir> <byolstub.efi>  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=26

BD=${1:?usage: test_byol_totp.sh <builddir> <byolstub.efi>}
STUB=${2:?usage: test_byol_totp.sh <builddir> <byolstub.efi>}
SW=$BD/installer/swmtool
CODE=$BD/regress/totp_code
MK=$BD/regress/mkkeys
P="correct horse battery staple"

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$CODE" ] && [ -x "$MK" ] && [ -f "$STUB" ] ||
    skip "not built"
[ -c /dev/tpmrm0 ] || skip "no TPM (/dev/tpmrm0)"
EVLOG=/sys/kernel/security/tpm0/binary_bios_measurements
# A box's /sys may be a namespace's, with no securityfs on it.
[ -r $EVLOG ] || mount -t securityfs none /sys/kernel/security 2>/dev/null
[ -r $EVLOG ] || skip "no TPM event log"
for t in cryptsetup sfdisk mkfs.vfat mkfs.xfs dmsetup script losetup; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done

W=$(mktemp -d "${TMPDIR:-/tmp}/totp.XXXXXX") || exit 1
L=
RTC=
cleanup() {
	umount "$W/esp" 2>/dev/null
	"$SW" store close totp "$W/st" 2>/dev/null
	cryptsetup close totp 2>/dev/null
	[ -z "$RTC" ] || umount "$RTC" 2>/dev/null
	[ -z "$L" ] || losetup -d "$L" 2>/dev/null
	for d in usr/lib etc; do umount "/$d" 2>/dev/null; done
	umount /sys/kernel/security 2>/dev/null
	umount "$W/t" 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The overlays: what swmtool writes in /etc and /usr/lib stays here.
mkdir -p "$W/t"
mount -t tmpfs none "$W/t"
for d in etc usr/lib; do
	n=$(echo $d | tr / _)
	mkdir -p "$W/t/$n.u" "$W/t/$n.w"
	mount -t overlay overlay \
	    -o "lowerdir=/$d,upperdir=$W/t/$n.u,workdir=$W/t/$n.w" "/$d"
done
mkdir -p /usr/lib/scrotwmos/build/swmstub /etc/kernel
cp "$STUB" /usr/lib/scrotwmos/build/swmstub/byolstub.efi
echo 'ttest:x:4242:4242::/:/bin/false' >> /etc/passwd
echo 'ttest:!:20000::::::' >> /etc/shadow

# p2 the store's LUKS2 (an XFS 300 MiB at least, its root image's too).
truncate -s 400M "$W/disk.img"
L=$(losetup -fP --show "$W/disk.img") || skip "no loop device"
printf 'label: gpt\n,32M,U\n,,L\n' | sfdisk -q "$L"
partx -u "$L" 2>/dev/null
mkfs.vfat -n ESP "${L}p1" > /dev/null
U=$(cat /proc/sys/kernel/random/uuid)
printf '%s' "$P" | cryptsetup luksFormat -q --type luks2 --pbkdf pbkdf2 \
    --pbkdf-force-iterations 1000 --uuid "$U" "${L}p2" --key-file -
# The root: byol's, an image in the store on p2's LUKS2 (swmtool store
# make, the install's), mapped (totp-root) for preboot make, which reads
# its key, the disk key, from that mapping.
mkdir -p "$W/st"
printf '%s' "$P" | cryptsetup open --key-file - "${L}p2" totp &&
    "$SW" store make /dev/mapper/totp totp "$W/st" \
    "$(cat /proc/sys/kernel/random/uuid)" > "$W/make.log" 2>&1 ||
    { sed 's/^/    /' "$W/make.log"; skip "no store on the root"; }
echo "root=/dev/mapper/x rd.luks.uuid=$U" > /etc/kernel/cmdline
mkdir -p "$W/esp"
mount "${L}p1" "$W/esp"
E=$W/esp
mkdir -p "$E/EFI/BOOT" "$E/EFI/scrotwmos/6.1-test"
cp "$STUB" "$E/EFI/BOOT/BOOTX64.EFI"
echo kernel > "$E/EFI/scrotwmos/6.1-test/vmlinuz"
echo initrd > "$E/EFI/scrotwmos/6.1-test/initrd"
echo 6.1-test > "$E/EFI/scrotwmos/kernels"
# As the kernel hook lays them: the root's command line, the sums.
cp /etc/kernel/cmdline "$E/EFI/scrotwmos/cmdline"
mkdir -p /etc/swm/esp
(cd "$E/EFI/scrotwmos/6.1-test" && sha256sum vmlinuz initrd) \
    > /etc/swm/esp/6.1-test
# The LUKS header is new to udev: a change event names it by its UUID.
udevadm trigger --action=change "${L}p2" 2>/dev/null
udevadm settle -t 10 2>/dev/null
i=0
while [ ! -e "/dev/disk/by-uuid/$U" ] && [ $i -lt 100 ]; do
	sleep 0.1
	i=$((i + 1))
done
[ -e "/dev/disk/by-uuid/$U" ] || skip "udev named no /dev/disk/by-uuid"

KF=/etc/swm/tpm.kek
SF=$E/EFI/scrotwmos/6.1-test/tpm
KW=$E/EFI/scrotwmos/keys.wrap
size() { stat -c %s "$1" 2>/dev/null || echo 0; }
# The KEK, the key file's first 32 bytes, in hex.
kek() { head -c 32 "$KF" | od -An -tx1 | tr -d ' \n'; }

# drive <log> <login> <command...>: the command on a pty; the login
# (none when empty) first, then the
# password after the login's echo, the phrase typed back, and the
# phone's two codes, the loader's then the login's (or ANSWER for each
# of the loader code's three tries; RETRY, a wrong loader code first),
# when the second secret is shown.
drive() {
	_log=$1
	_user=$2
	shift 2
	rm -f "$W/in" "$W/out"
	mkfifo "$W/in" "$W/out"
	script -qec "$*" /dev/null < "$W/in" > "$W/out" 2>&1 &
	_pid=$!
	exec 3> "$W/in"
	# After the prompt: a password prompt throws away what came before.
	[ -z "$_user" ] || { sleep 1; printf '%s\n' "$_user" >&3; }
	_words=
	while IFS= read -r _l || [ -n "$_l" ]; do
		_l=$(printf '%s' "$_l" | tr -d '\r')
		printf '%s\n' "$_l" >> "$_log"
		case $_l in
		*ttest)
			sleep 1; printf '%s\n' "$P" >&3 ;;
		"Wrong username or password, try again.")
			# A login no slot opens: stopped.
			sleep 1; printf "\n" >&3 ;;
		" "[" "1][0-9]" "[a-z]*)
			_words="$_words$(printf '%s\n' "$_l" | awk \
			    '{ for (i = 2; i <= NF; i += 2) printf " %s", $i }')" ;;
		"To see it again: "*)
			sleep 1; set -- $_words; printf '%s\n' "$*" >&3 ;;
		"boot uri: "*)
			_s=${_l#*secret=}; _s=${_s%%&*}
			sleep 1
			if [ -n "${ANSWER:-}" ]; then
				# The loader's code's three tries.
				printf '%s\n%s\n%s\n' "$ANSWER" "$ANSWER" \
				    "$ANSWER" >&3
			else
				[ -z "${RETRY:-}" ] || printf '000 000\n' >&3
				"$CODE" "$_s" >&3
			fi ;;
		"login uri: "*)
			_s=${_l#*secret=}; _s=${_s%%&*}
			sleep 1
			"$CODE" "$_s" >&3 ;;
		esac
	done < "$W/out"
	exec 3>&-
	wait $_pid
}

printf '%s\n' "$P" | "$SW" preboot make "$E" ttest "${L}p2" us > "$W/a.log" 2>&1 ||
    { sed 's/^/    /' "$W"/a.log; fail "A"; tally_done; }
"$SW" store close totp "$W/st" && cryptsetup close totp ||
    { fail "the root not closed after preboot make"; tally_done; }
# byol's keys.wrap carries the dom0 TOTP mark too, off, under its own
# disk key: as the dom0 stub would check it.
M=$(SWM_WPASS1="$P" "$MK" -t "$E/EFI/scrotwmos" ttest 2>&1)
[ "$M" = "totp: off" ] &&
    pass "preboot make: keys.wrap's TOTP mark off, its MAC good" ||
    fail "preboot make: the TOTP mark $M"
printf '%s\n' "$P" | "$SW" preboot tpm on --esp "$E" > "$W/b.log" 2>&1 ||
    { sed 's/^/    /' "$W"/b.log; fail "A to B"; tally_done; }

# B: no code without the password.
"$SW" totp on --esp "$E" < /dev/null > "$W/b2.log" 2>&1
[ $? -ne 0 ] && grep -q "needs tpm password" "$W/b2.log" &&
    [ "$(size $KF)" = 32 ] &&
    pass "totp: refused in B (the TPM alone)" ||
    { sed 's/^/    /' "$W/b2.log"; fail "totp: not refused in B"; }

# totp on byol takes --esp alone: a dom0's options are a usage.
"$SW" totp on --esp "$E" --passwords /dev/null < /dev/null \
    > "$W/opt.log" 2>&1
[ $? -eq 2 ] && grep -qx "usage: swmtool totp on | off \[--esp dir\]" \
    "$W/opt.log" && [ "$(size $KF)" = 32 ] &&
    pass "totp: byol, --passwords: a usage" ||
    { sed 's/^/    /' "$W/opt.log"; fail "totp: byol took --passwords"; }

# preboot tpm totp is gone; preboot tpm off a byol's ESP, none there or
# a dom0's (keys.wrap at its top), says byol only.
"$SW" preboot tpm totp --esp "$E" < /dev/null > "$W/old.log" 2>&1
[ $? -eq 2 ] && grep -q "^usage: swmtool preboot" "$W/old.log" &&
    pass "preboot tpm totp: gone, a usage" ||
    { sed 's/^/    /' "$W/old.log"; fail "preboot tpm totp: taken"; }
"$SW" preboot tpm phrase --esp "$W/none" < /dev/null > "$W/none.log" 2>&1
[ $? -eq 1 ] && grep -qxF "swmtool: preboot: $W/none: no byol ESP; byol only" \
    "$W/none.log" &&
    pass "preboot tpm: no ESP: byol only" ||
    { sed 's/^/    /' "$W/none.log"; fail "preboot tpm: no ESP"; }
mkdir -p "$W/dom0"
: > "$W/dom0/keys.wrap"
"$SW" preboot tpm phrase --esp "$W/dom0" < /dev/null > "$W/dom0.log" 2>&1
[ $? -eq 1 ] && grep -qxF "swmtool: preboot: $W/dom0: no byol ESP; byol only" \
    "$W/dom0.log" &&
    pass "preboot tpm: dom0's ESP: byol only" ||
    { sed 's/^/    /' "$W/dom0.log"; fail "preboot tpm: dom0's ESP"; }
"$SW" totp on --esp "$W/dom0" < /dev/null > "$W/tdom0.log" 2>&1
[ $? -eq 1 ] && grep -qxF "swmtool: totp: $W/dom0: no byol keys.wrap" \
    "$W/tdom0.log" &&
    pass "totp: --esp dir without byol keys.wrap: refused" ||
    { sed 's/^/    /' "$W/tdom0.log"; fail "totp: --esp dir not byol"; }

KB=$(kek)
drive "$W/d.log" ttest "$SW preboot tpm password --esp $E"
[ "$(size $KF)" = 32 ] && [ -f "$SF" ] ||
    { sed 's/^/    /' "$W/d.log"; fail "B to D"; tally_done; }
S0=$(size "$SF")
cp "$KF" "$W/kf.d"
KD=$(kek)
# B's KEK is not kept: a keys.wrap from B would open D by the TPM alone.
[ -n "$KB" ] && [ "$KD" != "$KB" ] &&
    pass "tpm password: D gets a new KEK, not B's" ||
    fail "tpm password: D kept B's KEK"

# A stub from before the codes: totp lays the tree's before it seals.
printf 'an older stub\n' > "$E/EFI/BOOT/BOOTX64.EFI"
drive "$W/on.log" ttest "$SW totp on --esp $E"
cmp -s "$STUB" "$E/EFI/BOOT/BOOTX64.EFI" &&
    pass "totp: the tree's stub laid before the seal" ||
    fail "totp: the ESP's stub left as it was"
[ "$(size $KF)" = 72 ] && [ "$(size "$SF")" = $((S0 + 40)) ] &&
    grep -q "^totp: on" "$W/on.log" &&
    pass "totp: on, both phone codes typed back: both secrets sealed" ||
    { sed 's/^/    /' "$W/on.log"; fail "totp: on"; }
# The login's secret is shown after the loader's code is asked, the
# screen cleared: its line starts with the clear, and nothing else.
ESC=$(printf '\033')
CLR="\(${ESC}\[[0-9]*[HJ]\)*"
a=$(grep -n "Boot code from the phone?" "$W/on.log" | head -1 | cut -d: -f1)
b=$(grep -n "^${CLR}login secret: " "$W/on.log" | head -1 | cut -d: -f1)
grep -q "^boot secret: \(.... \)\{7\}....$" "$W/on.log" &&
    grep -q "^${CLR}login secret: \(.... \)\{7\}....$" "$W/on.log" &&
    grep -q "^boot uri: otpauth://totp/scrotwmos:boot-" "$W/on.log" &&
    grep -q "^login uri: otpauth://totp/scrotwmos:login-" "$W/on.log" &&
    [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] &&
    pass "totp: each secret in fours, its URI; the boot's code first" ||
    fail "totp: a secret or a URI not shown, or the login's first"
K1=$(kek)

# D's old KEK, as an old sealed file would give it, opens no D slot.
cp "$KF" "$W/kf.1"
cp "$W/kf.d" "$KF"
drive "$W/old.log" ttest "$SW preboot tpm phrase --esp $E"
cp "$W/kf.1" "$KF"
drive "$W/new.log" ttest "$SW preboot tpm phrase --esp $E"
[ "$K1" != "$KD" ] && grep -q "Wrong username or password" "$W/old.log" &&
    grep -q "Recovery phrase\." "$W/new.log" &&
    pass "totp: on, a new KEK: D's slots rewrapped, the old KEK opens none" ||
    { sed 's/^/    /' "$W/old.log" "$W/new.log"; fail "totp: the old KEK"; }

"$SW" totp on --esp "$E" < /dev/null > "$W/again.log" 2>&1
[ $? -ne 0 ] && grep -q "on already" "$W/again.log" &&
    [ "$(size $KF)" = 72 ] &&
    pass "totp: on again: refused, the secrets kept" ||
    { sed 's/^/    /' "$W/again.log"; fail "totp: on again"; }

"$SW" preboot tpm seal --esp "$E" > "$W/seal.log" 2>&1 &&
    [ "$(size $KF)" = 72 ] && [ "$(size "$SF")" = $((S0 + 40)) ] &&
    pass "totp: tpm seal keeps the secrets" ||
    { sed 's/^/    /' "$W/seal.log"; fail "totp: tpm seal dropped them"; }

(P="not password"; drive "$W/offno.log" ttest \
    "$SW totp off --esp $E")
[ "$(size $KF)" = 72 ] && [ "$(size "$SF")" = $((S0 + 40)) ] &&
    pass "totp: off without the login's password: refused" ||
    { sed 's/^/    /' "$W/offno.log"; fail "totp: off with no password"; }

drive "$W/off.log" ttest "$SW totp off --esp $E"
[ "$(size $KF)" = 32 ] && [ "$(size "$SF")" = "$S0" ] &&
    grep -q "^totp: off" "$W/off.log" &&
    pass "totp: off, the login asked: the KEK alone, sealed and written" ||
    { sed 's/^/    /' "$W/off.log"; fail "totp: off"; }
K2=$(kek)
[ "$K2" != "$K1" ] && [ "$K2" != "$KD" ] &&
    pass "totp: off, a new KEK" || fail "totp: off kept the KEK"

"$SW" totp on --esp "$E" < /dev/null > "$W/tty.log" 2>&1
[ $? -ne 0 ] && grep -q "no tty" "$W/tty.log" && [ "$(kek)" = "$K2" ] &&
    pass "totp: no tty: refused, nothing shown" ||
    { sed 's/^/    /' "$W/tty.log"; fail "totp: no tty"; }

# An RTC an hour from the system clock: refused before the login.
if [ -r /sys/class/rtc/rtc0/since_epoch ]; then
	echo $(($(date +%s) + 3600)) > "$W/rtc"
	RTC=$(readlink -f /sys/class/rtc/rtc0)/since_epoch
	mount --bind "$W/rtc" "$RTC"
	drive "$W/rtc.log" "" "$SW totp on --esp $E"
	umount "$RTC"
	RTC=
	grep -q "RTC off by 3[56][0-9][0-9] s" "$W/rtc.log" &&
	    ! grep -q "secret:" "$W/rtc.log" && [ "$(kek)" = "$K2" ] &&
	    pass "totp: RTC an hour off: refused, nothing shown" ||
	    { sed 's/^/    /' "$W/rtc.log"; fail "totp: RTC off"; }
else
	skip_note "no RTC (/sys/class/rtc/rtc0)" 1
fi

# A seal that fails puts everything back: a listed kernel with no files,
# after one that seals, and a stub that is not the tree's.
cp "$STUB" "$W/stub.old"
printf x >> "$W/stub.old"
cp "$W/stub.old" "$E/EFI/BOOT/BOOTX64.EFI"
printf '6.1-test\n6.2-gone\n' > "$E/EFI/scrotwmos/kernels"
cp "$KF" "$W/kf.2"
cp "$SF" "$W/sf.2"
cp "$KW" "$W/kw.2"
drive "$W/back.log" ttest "$SW totp on --esp $E"
cmp -s "$KF" "$W/kf.2" && cmp -s "$SF" "$W/sf.2" &&
    cmp -s "$KW" "$W/kw.2" &&
    cmp -s "$E/EFI/BOOT/BOOTX64.EFI" "$W/stub.old" &&
    grep -q "put back; nothing changed" "$W/back.log" &&
    pass "totp: a seal that fails: seals, key file, stub, keys.wrap put back" ||
    { sed 's/^/    /' "$W/back.log"; fail "totp: not put back"; }
echo 6.1-test > "$E/EFI/scrotwmos/kernels"
cp "$STUB" "$E/EFI/BOOT/BOOTX64.EFI"

ANSWER="000 000" drive "$W/wrong.log" ttest \
    "$SW totp on --esp $E"
grep -q "wrong code" "$W/wrong.log" && [ "$(size $KF)" = 32 ] &&
    [ "$(size "$SF")" = "$S0" ] &&
    pass "totp: codes not the phone's: refused, nothing changed" ||
    { sed 's/^/    /' "$W/wrong.log"; fail "totp: a wrong code"; }

RETRY=1 drive "$W/on2.log" ttest "$SW totp on --esp $E"
[ "$(size $KF)" = 72 ] && grep -q "wrong code; type the phone.s code again" "$W/on2.log" &&
    pass "totp: a wrong loader code asked again, then on" ||
    { sed 's/^/    /' "$W/on2.log"; fail "totp: no second try"; }
K3=$(kek)
[ "$K3" != "$K2" ] && [ "$K3" != "$K1" ] &&
    pass "totp: on again, a KEK new again" || fail "totp: on kept the KEK"
printf 'ttest\n%s\n' "$P" | "$SW" preboot tpm password off --esp "$E" \
    > "$W/b3.log" 2>&1
[ "$(size $KF)" = 32 ] && [ "$(kek)" = "$K3" ] &&
    [ "$(size "$SF")" = $((S0 + 40)) ] &&
    pass "totp: password off (D to B): the KEK alone, nothing sealed" ||
    { sed 's/^/    /' "$W/on2.log" "$W/b3.log"; fail "totp: kept in B"; }

# B to A: tpm off asks the password as tpm on does.
printf 'not password\n' | "$SW" preboot tpm off --esp "$E" \
    > "$W/aoffno.log" 2>&1
[ -f "$KF" ] && grep -q "wrong password" "$W/aoffno.log" &&
    pass "tpm off without the password: refused" ||
    { sed 's/^/    /' "$W/aoffno.log"; fail "tpm off with no password"; }
printf '%s\n' "$P" | "$SW" preboot tpm off --esp "$E" > "$W/aoff.log" 2>&1
[ ! -f "$KF" ] && [ ! -f "$SF" ] &&
    pass "tpm off with the password: the TPM's files gone" ||
    { sed 's/^/    /' "$W/aoff.log"; fail "tpm off"; }

tally_done
