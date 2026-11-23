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
# test_byol_recover -- swmtool recover, byol's D made to boot again by
# the recovery phrase, as the install stick runs it: on a loop disk in a
# mount namespace of its own, /etc and /usr/lib overlaid on a tmpfs,
# with this box's TPM and its event log.  A, then B, then D by swmtool
# preboot tpm (the phrase captured from tpm password's screen), its TOTP
# codes on; the root an image in the store on the LUKS2 (swmtool store
# make), given its own key file and the tree's stub; a
# stale password in keyslot 0 (an install's D before its first seal);
# the ESP a stub not the tree's.  Then:
#
#   wrong    a phrase not the box's (BIP-39's, its checksum good):
#	     refused, nothing changed.
#   differ   two new passwords that differ: refused, nothing changed.
#   uid      root (UID 0), then a login not on the root: refused,
#	     nothing changed.
#   luks     the root's /etc/swm immutable: stopped after LUKS, the
#	     stale keyslot 0 gone, no password keyslot added; "login
#	     password changed; boot unchanged".
#   hook     the root's own hook an old one, dracut failing for its one
#	     kernel, its ESP copy changed: recover writes its own hook,
#	     which makes none (exit 1): stopped, "boot halts".  Later a
#	     second kernel dracut fails for (exit 2): recover goes on.
#   wrap     a sealed file that is a directory: stopped after keys.wrap,
#	     "boot asks new password".
#   done     keyslot 31 killed first (a header from a stripped copy):
#	     run again, the root opened by the disk key, the phrase by
#	     four capitals a word; keyslot 31 the phrase again; D's slots
#	     and password slots, the recovery slot kept; no seal, no
#	     marker (one planted, not a mark); the root's kernel, command
#	     line and stub on the ESP over changed ones;
#	     a new KEK, the codes kept; the login's shadow hash new; no
#	     password keyslot.
#   pending  tpm pending, as the seal service runs it after a boot a
#	     seal opened: the password slots out; then tpm seal; D opens
#	     by the new KEK and the new password.  A password's keyslot 0
#	     left alone goes; a key's stays.
#   update   tpm seal --root, swmtool update's seal under the stick: the
#	     root's key file (the box's moved away), each kernel sealed,
#	     keys.wrap as it was.
#   drop     recover, the codes dropped: a new KEK alone.
#   badkf    a key file that is not one: refused, nothing changed.
#   nokf     a root with no key file and no /etc/swm: a new KEK, no
#	     codes.
#   old      a root's tree stub from before recover (no halt line):
#	     refused, nothing changed.
#   slots    tpm pending: a key's keyslot 0 said and left; a password
#	     keyslot at 5 said, never killed.
#
# The root's hook is the install's (byol_hook prints it); its dracut a
# stand-in.  A version directory planted on the ESP is removed by it.
#
# The stub's half (the password asked once with no seal, the phrase not
# shown, the halts, "recovery" refused at the prompt) needs a boot:
# test_boot.sh.  swmtool update itself on a D disk: by hand.
#
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=23

BD=${1:?usage: test_byol_recover.sh <builddir> <byolstub.efi>}
STUB=${2:?usage: test_byol_recover.sh <builddir> <byolstub.efi>}
SW=$BD/installer/swmtool
CODE=$BD/regress/totp_code
P="correct horse battery staple"
N="a new password"
# BIP-39's all-zero key: a phrase whose checksum holds, not this box's.
WRONG="abandon abandon abandon abandon abandon abandon abandon abandon"
WRONG="$WRONG abandon abandon abandon about"

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$CODE" ] && [ -x "$BD/regress/byol_hook" ] &&
    [ -f "$STUB" ] || skip "not built"
[ -c /dev/tpmrm0 ] || skip "no TPM (/dev/tpmrm0)"
EVLOG=/sys/kernel/security/tpm0/binary_bios_measurements
# A box's /sys may be a namespace's, with no securityfs on it.
[ -r $EVLOG ] || mount -t securityfs none /sys/kernel/security 2>/dev/null
[ -r $EVLOG ] || skip "no TPM event log"
for t in cryptsetup sfdisk mkfs.vfat mkfs.xfs dmsetup script losetup \
    chpasswd chattr; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done

W=$(mktemp -d "${TMPDIR:-/tmp}/recover.XXXXXX") || exit 1
L=
cleanup() {
	umount "$W/esp" 2>/dev/null
	umount "$W/r" 2>/dev/null
	"$SW" store close rtest "$W/st" 2>/dev/null
	cryptsetup close rtest 2>/dev/null
	[ -z "$L" ] || losetup -d "$L" 2>/dev/null
	for d in usr/lib etc; do umount "/$d" 2>/dev/null; done
	umount /sys/kernel/security 2>/dev/null
	umount "$W/t" 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
"$BD/regress/byol_hook" > "$W/hook" || skip "no hook from the plan"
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
# make, the install's), mapped (rtest-root) for preboot make below, which
# reads its key, the disk key, from that mapping; kept in root.key for
# in_root.
mkdir -p "$W/r" "$W/st"
printf '%s' "$P" | cryptsetup open --key-file - "${L}p2" rtest &&
    "$SW" store make /dev/mapper/rtest rtest "$W/st" \
    "$(cat /proc/sys/kernel/random/uuid)" > "$W/make.log" 2>&1 &&
    dmsetup table --showkeys rtest-root | LC_ALL=C awk '{
    h = "0123456789abcdef"; for (i = 1; i < length($5); i += 2) {
    x = (index(h, substr($5, i, 1)) - 1) * 16
    printf "%c", x + index(h, substr($5, i + 1, 1)) - 1 } }' \
    > "$W/root.key" &&
    [ "$(wc -c < "$W/root.key")" -eq 64 ] ||
    { sed 's/^/    /' "$W/make.log"; skip "no store on the root"; }
echo "root=/dev/mapper/x rd.luks.uuid=$U" > /etc/kernel/cmdline
mkdir -p "$W/esp" "$W/efi"
mount "${L}p1" "$W/esp"
E=$W/esp
mkdir -p "$E/EFI/BOOT" "$E/EFI/scrotwmos/6.1-test"
cp "$STUB" "$E/EFI/BOOT/BOOTX64.EFI"
echo kernel > "$E/EFI/scrotwmos/6.1-test/vmlinuz"
# The initrd the root's dracut (below) makes; as the kernel hook lays
# them: the root's command line, the sums.
echo "initrd for 6.1-test" > "$E/EFI/scrotwmos/6.1-test/initrd"
echo 6.1-test > "$E/EFI/scrotwmos/kernels"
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
# keys.wrap's slot types in use, sorted (keys_serialize: 48 bytes of
# header, 8 slots of 93 bytes, each its type first).
types() {
	_t=
	for _i in 0 1 2 3 4 5 6 7; do
		_v=$(od -An -tu1 -j $((48 + 93 * _i)) -N1 "$KW" | tr -d ' ')
		[ "$_v" = 0 ] || _t="$_t $_v"
	done
	echo $(printf '%s\n' $_t | sort -n)
}
# takes <key>: the root opens with key.
takes() {
	printf '%s' "$1" | cryptsetup open --test-passphrase --key-file - \
	    "${L}p2" 2>/dev/null
}
# in_root <cmd...>: cmd run with the root mounted at $W/r, by the phrase.
in_root() {
	printf '%s' "$PHRASE" | cryptsetup open --key-file - "${L}p2" rtest ||
	    return 2
	"$SW" store open /dev/mapper/rtest rtest "$W/st" "$W/root.key" &&
	    "$SW" store mount /dev/mapper/rtest rtest "$W/r" ||
	    { "$SW" store close rtest "$W/st"; cryptsetup close rtest
	    return 2; }
	"$@"
	_rc=$?
	umount "$W/r"
	"$SW" store close rtest "$W/st"
	cryptsetup close rtest
	return $_rc
}
# slot0 <key>: keyslot 0, the password's, opens with key.
slot0() {
	printf '%s' "$1" | cryptsetup open --test-passphrase --key-slot 0 \
	    --key-file - "${L}p2" 2>/dev/null
}

# drive <log> <login> <command...>: the command on a pty; the login
# first, then the password after the login's echo, and the phrase typed
# back; the phrase shown left in PHRASE.
drive() {
	_log=$1
	_user=$2
	shift 2
	rm -f "$W/in" "$W/out"
	mkfifo "$W/in" "$W/out"
	script -qec "$*" /dev/null < "$W/in" > "$W/out" 2>&1 &
	_pid=$!
	exec 3> "$W/in"
	sleep 1
	printf '%s\n' "$_user" >&3
	_words=
	while IFS= read -r _l || [ -n "$_l" ]; do
		_l=$(printf '%s' "$_l" | tr -d '\r')
		printf '%s\n' "$_l" >> "$_log"
		case $_l in
		*ttest)
			sleep 1; printf '%s\n' "$P" >&3 ;;
		" "[" "1][0-9]" "[a-z]*)
			_words="$_words$(printf '%s\n' "$_l" | awk \
			    '{ for (i = 2; i <= NF; i += 2) printf " %s", $i }')" ;;
		*"stick takes phrase")
			sleep 1; set -- $_words; printf '%s\n' "$*" >&3 ;;
		"loader uri: "*|"login uri: "*)
			_s=${_l#*secret=}; _s=${_s%%&*}
			sleep 1
			"$CODE" "$_s" >&3 ;;
		esac
	done < "$W/out"
	exec 3>&-
	wait $_pid
	[ -z "$_words" ] || { set -- $_words; PHRASE="$*"; }
}

# recover <log> <phrase> <new> <again> [<drop codes>]: swmtool recover
# as the stick runs it, the ESP its own mount's, the login RUSER or
# ttest; its exit status.
recover() {
	umount "$E"
	printf '%s\n%s\n%s\n%s\n%s\n' "$2" "${RUSER:-ttest}" "$3" "$4" \
	    "${5:-}" |
	    SWM_EFI="$W/efi" SWM_TARGET="$W/target" \
	    "$SW" recover --esp "${L}p1" > "$1" 2>&1
	_rc=$?
	mount "${L}p1" "$E"
	return $_rc
}

printf '%s\n' "$P" | "$SW" preboot make "$E" ttest "${L}p2" us > "$W/a.log" 2>&1 &&
    printf '%s\n' "$P" | "$SW" preboot tpm on --esp "$E" > "$W/b.log" 2>&1 ||
    { sed 's/^/    /' "$W"/a.log "$W"/b.log; fail "A to B"; tally_done; }
"$SW" store close rtest "$W/st" && cryptsetup close rtest ||
    { fail "the root not closed after preboot make"; tally_done; }
PHRASE=
drive "$W/d.log" ttest "$SW preboot tpm password --esp $E"
drive "$W/totp.log" ttest "$SW totp on --esp $E"
set -- $PHRASE
[ $# -eq 12 ] && [ "$(types)" = "4 4 5" ] && [ -f "$SF" ] &&
    [ "$(stat -c %s "$KF")" = 72 ] && takes "$PHRASE" && ! takes "$P" &&
    pass "setup: D, its codes on, the phrase on the root" ||
    { sed 's/^/    /' "$W/d.log" "$W/totp.log"; fail "B to D"; tally_done; }
# The root's own /etc: the key file; root's passwd and shadow, the
# login's not yet; the tree's stub.
# Its tools the host's, each with its libraries (recover runs the root's
# own chpasswd and kernel hook in it, the stick has neither); its hook
# the install's (byol_hook prints it), its dracut a stand-in.
give() {
	for _b; do
		_p=$(command -v "$_b") || return 1
		cp -L "$_p" "$W/r/usr/bin/$_b" || return 1
		for _f in $(ldd "$_p" | awk '/=>/ { print $3 } /^\t\// { print $1 }'); do
			mkdir -p "$W/r$(dirname "$_f")" && cp -L "$_f" "$W/r$_f" ||
			    return 1
		done
	done
}
lay() {
	mkdir -p "$W/r/etc/swm" "$W/r/usr/lib/scrotwmos/build/swmstub" \
	    "$W/r/usr/bin" "$W/r/usr/lib" "$W/r/boot/efi" \
	    "$W/r/etc/kernel.d/post-install" "$W/r/etc/kernel" "$W/r/dev" \
	    "$W/r/proc" "$W/r/sys" &&
	    for _l in bin lib lib64 sbin; do cp -a "/$_l" "$W/r/"; done &&
	    ln -sf lib "$W/r/usr/lib64" &&
	    give sh mkdir cp chpasswd mountpoint flock rm sort cmp sha256sum \
	    sync mv tr &&
	    cp "$KF" "$W/r/etc/swm/tpm.kek" &&
	    cp "$STUB" "$W/r/usr/lib/scrotwmos/build/swmstub/byolstub.efi" &&
	    echo kernel > "$W/r/boot/vmlinuz-6.1-test" &&
	    cp /etc/kernel/cmdline "$W/r/etc/kernel/cmdline" &&
	    install -m 0755 "$W/hook" \
	    "$W/r/etc/kernel.d/post-install/60-scrotwmos-efi" &&
	    cat > "$W/r/usr/bin/dracut" <<'DRACUT' &&
#!/bin/sh
for a; do out=$a; done
while [ $# -gt 1 ]; do [ "$1" = --kver ] && v=$2; shift; done
# A version in /etc/broken is one dracut cannot make.
while read -r b; do [ "$b" = "$v" ] && exit 1; done < /etc/broken
printf 'initrd for %s\n' "$v" > "$out"
DRACUT
	    : > "$W/r/etc/broken" &&
	    chmod 755 "$W/r/usr/bin/dracut" &&
	    echo 'root:x:0:0::/root:/bin/sh' > "$W/r/etc/passwd" &&
	    echo 'root:!:20000::::::' > "$W/r/etc/shadow" &&
	    chmod 600 "$W/r/etc/shadow"
}
in_root lay || { fail "the root's /etc"; tally_done; }
printf '%s' "$PHRASE" > "$W/ph.key"
printf '%s' "$P" > "$W/p.key"
printf '%s' "$N" > "$W/n.key"
cryptsetup luksAddKey -q --key-slot 0 --pbkdf argon2id \
    --pbkdf-force-iterations 4 --pbkdf-memory 32768 --key-file "$W/ph.key" \
    "${L}p2" "$W/p.key"
printf 'not the tree stub\n' > "$E/EFI/BOOT/BOOTX64.EFI"
cp "$KW" "$W/kw.d"
cp "$KF" "$W/kf.d"
same() { cmp -s "$KW" "$W/kw.d" && ! takes "$N" && slot0 "$P" && [ -f "$SF" ]; }

recover "$W/wrong.log" "$WRONG" "$N" "$N"
[ $? -ne 0 ] && grep -q "recover: wrong phrase; nothing changed" \
    "$W/wrong.log" && same &&
    pass "wrong phrase: refused, nothing changed" ||
    { sed 's/^/    /' "$W/wrong.log"; fail "recover: a wrong phrase"; }

recover "$W/differ.log" "$PHRASE" "$N" "not $N"
[ $? -ne 0 ] && grep -q "recover: passwords differ; nothing changed" \
    "$W/differ.log" && same &&
    pass "new passwords differ: refused, nothing changed" ||
    { sed 's/^/    /' "$W/differ.log"; fail "recover: passwords differ"; }

RUSER=root recover "$W/uid.log" "$PHRASE" "$N" "$N"
r1=$?
recover "$W/nol.log" "$PHRASE" "$N" "$N"
r2=$?
[ $r1 -ne 0 ] && [ $r2 -ne 0 ] &&
    grep -q "recover: root: no login on disk; nothing changed" "$W/uid.log" &&
    grep -q "recover: ttest: no login on disk; nothing changed" \
    "$W/nol.log" && same &&
    pass "root, a login not on the root: refused, nothing changed" ||
    { sed 's/^/    /' "$W/uid.log" "$W/nol.log"; fail "recover: a login"; }

addlogin() {
	echo 'ttest:x:4242:4242::/:/bin/false' >> "$W/r/etc/passwd" &&
	    echo 'ttest:!:20000::::::' >> "$W/r/etc/shadow"
}
in_root addlogin
# A root's tree from before recover: its stub asks the phrase.
oldstub() {
	cp "$W/r/usr/lib/scrotwmos/build/swmstub/byolstub.efi" "$W/r/s.new" &&
	    printf 'an older stub\n' > \
	    "$W/r/usr/lib/scrotwmos/build/swmstub/byolstub.efi"
}
newstub() { mv "$W/r/s.new" "$W/r/usr/lib/scrotwmos/build/swmstub/byolstub.efi"; }
in_root oldstub
recover "$W/old.log" "$PHRASE" "$N" "$N"
r1=$?
in_root newstub
[ $r1 -ne 0 ] && grep -q "recover: disk's loader asks phrase" "$W/old.log" &&
    grep -q "recover: nothing changed" "$W/old.log" && same &&
    pass "a root from before recover: refused, nothing changed" ||
    { sed 's/^/    /' "$W/old.log"; fail "recover: an old root's stub"; }

STOPPED="stopped; login password changed; boot unchanged; run swmtool recover again"
# keyslot0: keyslot 0 in use.
keyslot0() { cryptsetup luksDump "${L}p2" | grep -q '^  0: luks2'; }
# A stop after LUKS: the key file not written.
in_root chattr +i "$W/r/etc/swm"
recover "$W/s1.log" "$PHRASE" "$N" "$N"
r1=$?
in_root chattr -i "$W/r/etc/swm"
[ $r1 -ne 0 ] && grep -q "recover: $STOPPED\$" "$W/s1.log" &&
    cmp -s "$KW" "$W/kw.d" && ! keyslot0 && ! takes "$P" && ! takes "$N" &&
    [ -f "$SF" ] &&
    pass "stop after LUKS: stale keyslot 0 gone, none added" ||
    { sed 's/^/    /' "$W/s1.log"; fail "recover: stop after LUKS"; }

# A stop after the key file: the hook makes no kernel (exit 1: the ESP
# copy not its sums, dracut fails for it).  The root's own hook an old
# one: recover writes its own.
oldhook() {
	printf '#!/bin/sh\nexit 0\n' > \
	    "$W/r/etc/kernel.d/post-install/60-scrotwmos-efi" &&
	    echo 6.1-test > "$W/r/etc/broken"
}
unbreak() {
	: > "$W/r/etc/broken" &&
	    cmp -s "$W/hook" "$W/r/etc/kernel.d/post-install/60-scrotwmos-efi"
}
in_root oldhook
echo tampered > "$E/EFI/scrotwmos/6.1-test/vmlinuz"
recover "$W/s2.log" "$PHRASE" "$N" "$N"
r1=$?
in_root unbreak
r2=$?
[ $r1 -ne 0 ] && [ $r2 -eq 0 ] && grep -q "no kernel made from /boot" \
    "$W/s2.log" && grep -q \
    "recover: stopped; login password changed; boot halts; run swmtool recover again" \
    "$W/s2.log" && cmp -s "$KW" "$W/kw.d" && [ -f "$SF" ] &&
    ! cmp -s "$STUB" "$E/EFI/BOOT/BOOTX64.EFI" &&
    pass "hook exit 1 (none made): stopped, keys.wrap as it was; its own hook" ||
    { sed 's/^/    /' "$W/s2.log"; fail "recover: hook exit 1"; }

# A stop after keys.wrap: a sealed file that will not go, a directory,
# in a version the hook keeps: a root kernel dracut cannot make (its
# exit 2), its ESP copy there.
brk() {
	echo kernel > "$W/r/boot/vmlinuz-6.0-old" &&
	    echo 6.0-old > "$W/r/etc/broken"
}
in_root brk
mkdir -p "$E/EFI/scrotwmos/6.0-old/tpm"
echo kernel > "$E/EFI/scrotwmos/6.0-old/vmlinuz"
echo initrd > "$E/EFI/scrotwmos/6.0-old/initrd"
: > "$E/EFI/scrotwmos/6.0-old/tpm/x"
mv "$SF" "$W/sf.d"
recover "$W/s3.log" "$PHRASE" "$N" "$N"
r1=$?
rm -rf "$E/EFI/scrotwmos/6.0-old/tpm"
[ $r1 -ne 0 ] && grep -q \
    "recover: stopped; boot asks new password; run swmtool recover again" \
    "$W/s3.log" && [ "$(types)" = "1 1 4 4 5" ] &&
    cmp -s "$STUB" "$E/EFI/BOOT/BOOTX64.EFI" &&
    pass "stop after keys.wrap: pending, the tree's stub laid" ||
    { sed 's/^/    /' "$W/s3.log"; fail "recover: stop after keys.wrap"; }

# Pending already (the stop above), the hook makes none: the boot asks
# the old password, not a halt.
brk1() { printf '6.1-test\n6.0-old\n' > "$W/r/etc/broken"; }
in_root brk1
echo tampered > "$E/EFI/scrotwmos/6.1-test/vmlinuz"
recover "$W/s4.log" "$PHRASE" "$N" "$N"
r1=$?
in_root unbreak
[ $r1 -ne 0 ] && grep -q \
    "recover: stopped; login password changed; boot asks old password; run swmtool recover again" \
    "$W/s4.log" &&
    pass "pending already, hook exit 1: stopped, boot asks old password" ||
    { sed 's/^/    /' "$W/s4.log"; fail "recover: pending, hook exit 1"; }

# A header from a stripped copy: no phrase keyslot.  A marker planted,
# not the master's.  A kernel and command line changed on the ESP.  A
# second root kernel dracut cannot make: the hook's exit 2, recover goes
# on.
in_root brk
echo tampered > "$E/EFI/scrotwmos/6.1-test/vmlinuz"
echo "rd.luks.uuid=$U init=/bin/sh" > "$E/EFI/scrotwmos/cmdline"
mkdir "$E/EFI/scrotwmos/99.0_1"
echo planted > "$E/EFI/scrotwmos/99.0_1/vmlinuz"
cryptsetup luksKillSlot -q "${L}p2" 31 < /dev/null 2>/dev/null
cp "$W/sf.d" "$SF"
echo 1 > "$E/EFI/scrotwmos/phrase"
CAPS=$(printf '%s\n' "$PHRASE" | awk '{ for (i = 1; i <= NF; i++)
    printf "%s%s", (i > 1 ? " " : ""), toupper(substr($i, 1, 4)) }')
recover "$W/done.log" "$CAPS" "$N" "$N"
[ $? -eq 0 ] && grep -q \
    "recover: done; next boot asks password once, then seals if TPM answers" \
    "$W/done.log" && takes "$PHRASE" &&
    grep -q "6.0-old: not made" "$W/done.log" &&
    pass "no keyslot 31, hook exit 2: done, phrase keyslot made again" ||
    { sed 's/^/    /' "$W/done.log"; fail "recover: not done"; }
[ "$(types)" = "1 1 4 4 5" ] && [ ! -e "$SF" ] &&
    [ ! -f "$E/EFI/scrotwmos/phrase" ] &&
    cmp -s "$STUB" "$E/EFI/BOOT/BOOTX64.EFI" &&
    [ "$(cat "$E/EFI/scrotwmos/6.1-test/vmlinuz")" = kernel ] &&
    cmp -s "$E/EFI/scrotwmos/cmdline" /etc/kernel/cmdline &&
    [ ! -e "$E/EFI/scrotwmos/99.0_1" ] &&
    [ "$(cat "$E/EFI/scrotwmos/kernels")" = 6.1-test ] &&
    pass "pending: no seal, no marker; root's kernel, cmdline, stub; planted gone" ||
    fail "pending: keys.wrap's slots $(types), a seal or marker left"
shadow() {
	[ "$(stat -c %s "$W/r/etc/swm/tpm.kek")" = 72 ] &&
	    [ "$(head -c 32 "$W/r/etc/swm/tpm.kek" | od -An -tx1)" != \
	    "$(head -c 32 "$W/kf.d" | od -An -tx1)" ] &&
	    [ "$(tail -c 40 "$W/r/etc/swm/tpm.kek" | od -An -tx1)" = \
	    "$(tail -c 40 "$W/kf.d" | od -An -tx1)" ] &&
	    cp "$W/r/etc/swm/tpm.kek" "$W/kf.r" &&
	    grep -q '^ttest:\$6\$rounds=' "$W/r/etc/shadow"
}
in_root shadow &&
    pass "a new KEK, the codes kept; the login's hash new" ||
    fail "the root's key file or shadow"
! keyslot0 && ! takes "$N" && ! takes "$P" &&
    pass "no password keyslot: the new password opens no keyslot" ||
    fail "the root's keyslots"

# A boot a seal opened (swm.tpm=2): the seal service's tpm pending.
"$SW" preboot tpm pending --esp "$E" > "$W/pend.log" 2>&1
[ $? -eq 0 ] && [ "$(types)" = "4 4 5" ] &&
    pass "tpm pending: the password slots out" ||
    { sed 's/^/    /' "$W/pend.log"; fail "tpm pending after recover"; }
# The box's own key file is the root's: the new KEK.
cp "$W/kf.r" "$KF"
"$SW" preboot tpm seal --esp "$E" > "$W/seal.log" 2>&1
(P=$N; drive "$W/ph.log" ttest "$SW preboot tpm phrase --esp $E")
[ -f "$SF" ] && grep -q "RECOVERY PHRASE" "$W/ph.log" &&
    pass "seal; D opens by the new KEK and the new password" ||
    { sed 's/^/    /' "$W/seal.log" "$W/ph.log"; fail "D: KEK and password"; }

# A keyslot 0 left alone (an install's D, its seal stopped).
cryptsetup luksAddKey -q --key-slot 0 --pbkdf argon2id \
    --pbkdf-force-iterations 4 --pbkdf-memory 32768 --key-file "$W/ph.key" \
    "${L}p2" "$W/n.key"
"$SW" preboot tpm pending --esp "$E" > "$W/pend2.log" 2>&1
[ $? -eq 0 ] && ! takes "$N" && [ "$(types)" = "4 4 5" ] &&
    pass "tpm pending: a keyslot 0 with no password slots goes" ||
    { sed 's/^/    /' "$W/pend2.log"; fail "tpm pending: keyslot 0 left"; }

# A key's keyslot 0 (pbkdf2, as the disk key's): never killed.
cryptsetup luksAddKey -q --key-slot 0 --pbkdf pbkdf2 \
    --pbkdf-force-iterations 1000 --key-file "$W/ph.key" "${L}p2" "$W/n.key"
"$SW" preboot tpm pending --esp "$E" > "$W/pend3.log" 2>&1
r1=$?
takes "$N" && [ $r1 -ne 0 ] &&
    grep -q "pending: keyslot 0 key, not password; left" "$W/pend3.log" &&
    pass "tpm pending: a key's keyslot 0 said and left" ||
    { sed 's/^/    /' "$W/pend3.log"; fail "tpm pending: a key's keyslot"; }
cryptsetup luksKillSlot -q "${L}p2" 0 < /dev/null 2>/dev/null

# A password keyslot outside 0: said as an error, never killed.
cryptsetup luksAddKey -q --key-slot 5 --pbkdf argon2id \
    --pbkdf-force-iterations 4 --pbkdf-memory 32768 --key-file "$W/ph.key" \
    "${L}p2" "$W/n.key"
"$SW" preboot tpm pending --esp "$E" > "$W/pend4.log" 2>&1
r1=$?
takes "$N" && [ $r1 -ne 0 ] &&
    grep -q "pending: keyslot 5 password, not guarded by TPM" \
    "$W/pend4.log" &&
    pass "tpm pending: a password keyslot at 5 said, never killed" ||
    { sed 's/^/    /' "$W/pend4.log"; fail "tpm pending: keyslot 5"; }
cryptsetup luksKillSlot -q "${L}p2" 5 < /dev/null 2>/dev/null

# swmtool update's seal under the stick: the root's key file, sums,
# command line and tree stub, not the box's (moved away); every kernel
# sealed, keys.wrap as it was.
rm -f "$SF"
mv "$KF" "$W/kf.away"
mv /etc/swm/esp "$W/esp.away"
mv /etc/kernel/cmdline "$W/cmdline.away"
mv /usr/lib/scrotwmos/build/swmstub/byolstub.efi "$W/stub.away"
cp "$KW" "$W/kw.s"
upseal() { "$SW" preboot tpm seal --esp "$E" --root "$W/r" > "$W/up.log" 2>&1; }
in_root upseal
r1=$?
mv "$W/kf.away" "$KF"
mv "$W/esp.away" /etc/swm/esp
mv "$W/cmdline.away" /etc/kernel/cmdline
mv "$W/stub.away" /usr/lib/scrotwmos/build/swmstub/byolstub.efi
[ $r1 -eq 0 ] && [ -f "$SF" ] && cmp -s "$KW" "$W/kw.s" &&
    cmp -s "$KF" "$W/kf.r" &&
    pass "update's seal: each kernel sealed by root's KEK, keys.wrap kept" ||
    { sed 's/^/    /' "$W/up.log"; fail "update: seal under the stick"; }

# A lost phone: the codes dropped, a new KEK alone.
recover "$W/drop.log" "$PHRASE" "$N" "$N" yes
kek32() {
	[ "$(stat -c %s "$W/r/etc/swm/tpm.kek")" = 32 ] &&
	    [ "$(od -An -tx1 "$W/r/etc/swm/tpm.kek")" != \
	    "$(head -c 32 "$W/kf.r" | od -An -tx1)" ]
}
grep -q "recover: done;" "$W/drop.log" && in_root kek32 &&
    [ "$(types)" = "1 1 4 4 5" ] &&
    pass "codes dropped: a new KEK alone" ||
    { sed 's/^/    /' "$W/drop.log"; fail "recover: codes not dropped"; }

# A root with no key file: a new KEK all the same, no codes.
# A bad key file: refused unless asked; nothing changed.
badkf() { printf 'short' > "$W/r/etc/swm/tpm.kek"; }
in_root badkf
cp "$KW" "$W/kw.b"
recover "$W/badkf.log" "$PHRASE" "$N" "$N"
r1=$?
[ $r1 -ne 0 ] && grep -q "recover: TPM key file bad; nothing changed" \
    "$W/badkf.log" && cmp -s "$KW" "$W/kw.b" &&
    pass "a bad key file: refused, nothing changed" ||
    { sed 's/^/    /' "$W/badkf.log"; fail "recover: a bad key file"; }

# No key file, no /etc/swm on the root: made again.
rmkf() { rm -rf "$W/r/etc/swm"; }
in_root rmkf
kek32b() { [ "$(stat -c %s "$W/r/etc/swm/tpm.kek")" = 32 ]; }
recover "$W/nokf.log" "$PHRASE" "$N" "$N"
[ $? -eq 0 ] && grep -q "recover: no TPM key file on disk; new one made; TOTP codes off" \
    "$W/nokf.log" && grep -q "recover: done;" "$W/nokf.log" &&
    in_root kek32b &&
    pass "no key file on the root: a new KEK, no codes" ||
    { sed 's/^/    /' "$W/nokf.log"; fail "recover: no key file"; }

# The stick: media-init mounts securityfs (update's seal reads its event
# log there); the live system has what recover and update run there.
live_has() {
	_live=$(sed -n '/^LIVE_TOOLS =/,/^$/p' "$ROOT/Makefile" | tr -d '\\')
	for _t; do
		printf '%s\n' $_live | grep -qx "$_t" || return 1
	done
}
grep -q 'mount -t securityfs securityfs /sys/kernel/security' \
    "$ROOT/scripts/appliance/media-init" &&
    live_has cryptsetup chroot mount umount mkdir &&
    pass "stick: securityfs mounted; cryptsetup, chroot, mount, mkdir there" ||
    fail "stick: securityfs or a tool missing"

tally_done
