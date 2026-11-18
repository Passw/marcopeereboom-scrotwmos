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
# test_byol_hook -- byol's kernel hook (installer/plan.c
# plan_preboot_hook, as byol_hook prints it) run in a mount namespace of
# its own: /boot a tmpfs with the root's kernels, the ESP a tmpfs at
# /boot/efi, /etc, /usr/lib and /usr/local overlaid on a tmpfs, dracut a
# stand-in that writes "initrd for <ver>", mv a stand-in that kills the
# hook at a cut point.  Four root kernels, then:
#
#   first    the root's newest three made, listed, summed; the oldest
#	     not laid; keys.wrap and phrase as they were, cmdline the
#	     root's; /etc/swm and its sums 0700.
#   planted  a version the root has no kernel for, listed first:
#	     removed and said, not listed.
#   changed  a listed kernel's initrd changed: made again from the
#	     root, said.
#   dropped  a copy of the root's oldest kernel (dropped by keep),
#	     listed first: not listed, removed.
#   broken   a kernel whose dracut fails: said and not listed, the next
#	     taken, the hook exits 2; one changed on the ESP that dracut
#	     cannot make again: its copy kept, not listed; no working
#	     directory left.
#   names    kernels 9.0 and 9.0.new: both made and listed.
#   file     a file planted where a kernel's directory is: removed,
#	     said, the kernel made.
#   dot      dot directories in EFI/scrotwmos (planted, a run's left): gone.
#   cut      the hook killed after the files, before the sums; killed
#	     before the files (its working files left): no kernel lost, a
#	     rerun finishes it.
#   remove   post-remove with no version: refused, nothing changed;
#	     with one: it goes, unsaid, the next one in.
#   none     no kernel in /boot: refused, said, the boot as it was.
#   seal     with this box's TPM: the hook seals each kernel listed;
#	     swmtool preboot tpm seal refuses a planted version and a
#	     changed initrd (the others sealed), an ESP cmdline or stub
#	     that is not the root's (nothing sealed).
#
# usage: sh test_byol_hook.sh <builddir> <byolstub.efi>  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=28

BD=${1:?usage: test_byol_hook.sh <builddir> <byolstub.efi>}
STUB=${2:?usage: test_byol_hook.sh <builddir> <byolstub.efi>}
SW=$BD/installer/swmtool

[ "$(id -u)" = 0 ] || skip "not root"
[ -x "$SW" ] && [ -x "$BD/regress/byol_hook" ] && [ -f "$STUB" ] ||
    skip "not built"
for t in mountpoint sha256sum sort; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done

W=$(mktemp -d "${TMPDIR:-/tmp}/hook.XXXXXX") || exit 1
cleanup() {
	umount /boot/efi 2>/dev/null
	umount /boot 2>/dev/null
	for d in usr/local usr/lib etc; do umount "/$d" 2>/dev/null; done
	umount /sys/kernel/security 2>/dev/null
	umount "$W/t" 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The hook before the overlays: byol_hook is under /usr/local at times.
"$BD/regress/byol_hook" > "$W/hook" || skip "no hook from the plan"

mount --make-rprivate /
mkdir -p "$W/t"
mount -t tmpfs none "$W/t"
for d in etc usr/lib usr/local; do
	n=$(echo $d | tr / _)
	mkdir -p "$W/t/$n.u" "$W/t/$n.w"
	mount -t overlay overlay \
	    -o "lowerdir=/$d,upperdir=$W/t/$n.u,workdir=$W/t/$n.w" "/$d"
done
mount -t tmpfs none /boot
mkdir /boot/efi
mount -t tmpfs none /boot/efi
rm -rf /etc/swm /etc/kernel.d
mkdir -p /etc/kernel /etc/kernel.d/post-install /etc/kernel.d/post-remove \
    /usr/lib/scrotwmos/build/swmstub /usr/local/bin
cp "$STUB" /usr/lib/scrotwmos/build/swmstub/byolstub.efi
echo "root=UUID=0 rd.luks.uuid=1 quiet" > /etc/kernel/cmdline
HOOK=/etc/kernel.d/post-install/60-scrotwmos-efi
RMHOOK=/etc/kernel.d/post-remove/60-scrotwmos-efi
install -m 0755 "$W/hook" $HOOK
ln -s ../post-install/60-scrotwmos-efi $RMHOOK
# swmtool's seal only in the seal legs: the hook seals when it is there.
rm -f /usr/local/bin/swmtool

# dracut: "initrd for <ver>" at its last argument; a version named in
# $W/broken fails.  mv: a move whose arguments hold $W/cut's text kills
# the hook (its parent), as a crash would.
mkdir -p "$W/bin"
cat > "$W/bin/dracut" <<'EOF'
#!/bin/sh
for a; do out=$a; done
while [ $# -gt 1 ]; do [ "$1" = --kver ] && v=$2; shift; done
grep -qxF -e "$v" "$HOOK_W/broken" 2>/dev/null && exit 1
printf 'initrd for %s\n' "$v" > "$out"
EOF
cat > "$W/bin/mv" <<'EOF'
#!/bin/sh
if [ -s "$HOOK_W/cut" ]; then
	case "$*" in
	*"$(cat "$HOOK_W/cut")"*)
		: > "$HOOK_W/cut"
		kill -9 $PPID
		exit 1 ;;
	esac
fi
exec /bin/mv "$@"
EOF
chmod 0755 "$W/bin/dracut" "$W/bin/mv"
export HOOK_W="$W"
PATH=$W/bin:$PATH
export PATH

D=/boot/efi/EFI/scrotwmos
S=/etc/swm/esp
for v in 6.0.1_1 6.1.1_1 6.2.1_1 6.3.1_1; do
	echo "kernel $v" > "/boot/vmlinuz-$v"
done
mkdir -p $D
echo wrap > $D/keys.wrap
echo phrase > $D/phrase
cp $D/keys.wrap "$W/keys.wrap"

# hook <log> <args...>: the hook as a kernel's install runs it.
hook() {
	_l=$1
	shift
	"$@" > "$W/$_l.log" 2>&1
	HRC=$?
}
said() { sed 's/^/    /' "$W/$1.log"; }
# made <ver>: the ESP's ver is the root's kernel, its initrd and sums.
made() {
	cmp -s "/boot/vmlinuz-$1" "$D/$1/vmlinuz" &&
	    [ "$(cat "$D/$1/initrd")" = "initrd for $1" ] &&
	    (cd "$D/$1" && sha256sum vmlinuz initrd) | cmp -s - "$S/$1"
}
listed() { printf '%s\n' "$@" | cmp -s - $D/kernels; }
THREE="6.3.1_1 6.2.1_1 6.1.1_1"

hook first $HOOK linux 6.3.1_1
[ $HRC = 0 ] && listed $THREE && made 6.3.1_1 && made 6.2.1_1 &&
    made 6.1.1_1 && [ ! -e $D/6.0.1_1 ] && [ ! -e $S/6.0.1_1 ] &&
    pass "first: root's newest three made, listed, summed" ||
    { said first; fail "first: ESP not the root's newest three"; }
cmp -s $D/keys.wrap "$W/keys.wrap" && [ "$(cat $D/phrase)" = phrase ] &&
    cmp -s /etc/kernel/cmdline $D/cmdline &&
    cmp -s "$STUB" /boot/efi/EFI/BOOT/BOOTX64.EFI &&
    pass "first: keys.wrap, phrase kept; cmdline, stub the root's" ||
    fail "first: ESP files outside versions changed"
[ "$(stat -c %a /etc/swm)" = 700 ] && [ "$(stat -c %a $S)" = 700 ] &&
    pass "first: /etc/swm and its sums made 0700" ||
    fail "first: /etc/swm or its sums not 0700"

mkdir $D/99.0_1
echo evil > $D/99.0_1/vmlinuz
echo evil > $D/99.0_1/initrd
printf '99.0_1\n%s\n%s\n%s\n' $THREE > $D/kernels
hook planted $HOOK
[ $HRC = 0 ] && listed $THREE && [ ! -e $D/99.0_1 ] &&
    grep -q "99.0_1: not a root kernel; removed" "$W/planted.log" &&
    pass "planted: version root has no kernel for removed, said" ||
    { said planted; fail "planted: version kept or unsaid"; }

echo evil > $D/6.2.1_1/initrd
hook changed $HOOK
[ $HRC = 0 ] && listed $THREE && made 6.2.1_1 &&
    grep -q "6.2.1_1: ESP copy not as made; remaking" "$W/changed.log" &&
    pass "changed: initrd made again from root, said" ||
    { said changed; fail "changed: initrd kept"; }

mkdir $D/6.0.1_1
cp /boot/vmlinuz-6.0.1_1 $D/6.0.1_1/vmlinuz
echo "initrd for 6.0.1_1" > $D/6.0.1_1/initrd
printf '6.0.1_1\n%s\n%s\n%s\n' $THREE > $D/kernels
hook dropped $HOOK
[ $HRC = 0 ] && listed $THREE && [ ! -e $D/6.0.1_1 ] &&
    ! grep -q 6.0.1_1 "$W/dropped.log" &&
    pass "dropped: copy of kernel past keep not listed, removed" ||
    { said dropped; fail "dropped: kernel past keep listed"; }

echo "kernel 6.4.1_1" > /boot/vmlinuz-6.4.1_1
echo 6.4.1_1 > "$W/broken"
hook broken $HOOK
H1=$HRC
hook broken2 $HOOK linux 6.4.1_1
[ $H1 = 2 ] && [ $HRC = 2 ] && listed $THREE &&
    grep -q "6.4.1_1: not made; not listed" "$W/broken.log" &&
    pass "broken: kernel dracut fails said, next taken, exit 2" ||
    { said broken; said broken2; fail "broken: kernel not skipped"; }
rm -f /boot/vmlinuz-6.4.1_1
echo 6.1.1_1 > "$W/broken"
echo evil > $D/6.1.1_1/initrd
hook keepcopy $HOOK
[ $HRC = 2 ] && listed 6.3.1_1 6.2.1_1 6.0.1_1 && [ -d $D/6.1.1_1 ] &&
    [ "$(cat $D/6.1.1_1/initrd)" = evil ] &&
    grep -q "6.1.1_1: not made; ESP copy kept, not listed" \
    "$W/keepcopy.log" &&
    pass "broken: changed kernel not made again: copy kept, not listed" ||
    { said keepcopy; fail "broken: copy of kernel not made lost"; }
ls -a $D $S | grep -q '\.make-' &&
    fail "broken: working directory left on failure" ||
    pass "broken: no working directory left on failure"
rm -f "$W/broken"
hook unbroken $HOOK

echo "kernel 9.0" > /boot/vmlinuz-9.0
echo "kernel 9.0.new" > /boot/vmlinuz-9.0.new
hook names $HOOK linux 9.0 9.0.new
[ $HRC = 0 ] && made 9.0 && made 9.0.new &&
    grep -qx 9.0 $D/kernels && grep -qx 9.0.new $D/kernels &&
    pass "names: kernels 9.0 and 9.0.new both made, listed" ||
    { said names; fail "names: 9.0.new collides with 9.0"; }
rm -f /boot/vmlinuz-9.0 /boot/vmlinuz-9.0.new
hook unnames $HOOK

rm -rf $D/6.1.1_1
echo planted > $D/6.1.1_1
mkdir $D/.evil $D/.make-6.2.1_1
echo x > $D/.evil/vmlinuz
hook file $HOOK
[ $HRC = 0 ] && listed $THREE && made 6.1.1_1 &&
    grep -q "6.1.1_1: not a directory on ESP; removed" "$W/file.log" &&
    pass "file: planted at a kernel's path: removed, said, kernel made" ||
    { said file; fail "file: planted file blocks the kernel"; }
[ ! -e $D/.evil ] && [ ! -e $D/.make-6.2.1_1 ] &&
    pass "dot: dot directories on ESP removed" ||
    fail "dot: dot directory left"

# cut <log> <text> <ver>: the hook killed at the move of text, while it
# makes ver again over a new root kernel; every kernel then whole.
cut() {
	echo "kernel $3 again" > "/boot/vmlinuz-$3"
	printf '%s' "$2" > "$W/cut"
	hook "$1" $HOOK linux "$3"
	CRC=$HRC
	WHOLE=1
	for v in $THREE; do
		[ -s $D/$v/vmlinuz ] && [ -s $D/$v/initrd ] || WHOLE=0
	done
}
cut cut1 "$S/.make-6.3.1_1" 6.3.1_1
[ $CRC != 0 ] && [ $WHOLE = 1 ] && [ -e $S/.make-6.3.1_1 ] &&
    ! made 6.3.1_1 &&
    pass "cut after files, before sums: no kernel lost" ||
    { said cut1; fail "cut after files: kernel lost or not cut"; }
hook rerun1 $HOOK
[ $HRC = 0 ] && listed $THREE && made 6.3.1_1 &&
    [ ! -e $S/.make-6.3.1_1 ] &&
    pass "cut after files: rerun makes it again from root" ||
    { said rerun1; fail "cut after files: rerun did not finish"; }
cut cut2 ".make-6.2.1_1/vmlinuz" 6.2.1_1
[ $CRC != 0 ] && [ $WHOLE = 1 ] && [ -e $S/.make-6.2.1_1 ] &&
    [ -d $D/.make-6.2.1_1 ] && listed $THREE &&
    pass "cut before files, working files left: no kernel lost" ||
    { said cut2; fail "cut before files: kernel lost or not cut"; }
hook rerun2 $HOOK
[ $HRC = 0 ] && listed $THREE && made 6.2.1_1 &&
    [ ! -e $D/.make-6.2.1_1 ] && [ ! -e $S/.make-6.2.1_1 ] &&
    pass "cut before files: rerun clears working files, kernel kept" ||
    { said rerun2; fail "cut before files: rerun did not finish"; }
# A kernel installed again: made again over a copy that matches.
I0=$(stat -c %i $D/6.2.1_1/initrd)
hook again $HOOK linux 6.2.1_1
made 6.2.1_1 && [ "$(stat -c %i $D/6.2.1_1/initrd)" != "$I0" ] &&
    pass "install: kernel made again over a matching copy" ||
    { said again; fail "install: kernel not made again"; }

ls -R /boot/efi > "$W/esp.before"
hook rm0 $RMHOOK linux ""
ls -R /boot/efi | cmp -s - "$W/esp.before" && [ $HRC != 0 ] &&
    grep -q "no kernel version; boot unchanged" "$W/rm0.log" &&
    pass "post-remove, no version: refused, nothing changed" ||
    { said rm0; fail "post-remove, no version: not refused"; }
rm /boot/vmlinuz-6.3.1_1
hook rm1 $RMHOOK linux 6.3.1_1
[ $HRC = 0 ] && listed 6.2.1_1 6.1.1_1 6.0.1_1 && [ ! -e $D/6.3.1_1 ] &&
    [ ! -e $S/6.3.1_1 ] && made 6.0.1_1 && [ ! -s "$W/rm1.log" ] &&
    pass "post-remove: its kernel gone unsaid, next one in" ||
    { said rm1; fail "post-remove: kernel kept or said"; }

mkdir "$W/boot.k"
mv /boot/vmlinuz-* "$W/boot.k/"
cp $D/kernels "$W/kernels"
hook none $HOOK
NRC=$HRC
mv "$W/boot.k"/* /boot/
[ $NRC != 0 ] && cmp -s $D/kernels "$W/kernels" && made 6.2.1_1 &&
    made 6.1.1_1 && made 6.0.1_1 &&
    grep -q "no kernel made from /boot; list unchanged" "$W/none.log" &&
    pass "no kernel in /boot: refused, said, list as it was" ||
    { said none; fail "no kernel in /boot: not refused"; }
cmp -s $D/keys.wrap "$W/keys.wrap" && [ "$(cat $D/phrase)" = phrase ] &&
    pass "keys.wrap, phrase untouched through every run" ||
    fail "keys.wrap or phrase changed"

# The seal: swmtool's, this box's TPM.
EVLOG=/sys/kernel/security/tpm0/binary_bios_measurements
[ -r $EVLOG ] || mount -t securityfs none /sys/kernel/security 2>/dev/null
if [ ! -c /dev/tpmrm0 ] || [ ! -r $EVLOG ]; then
	skip_note "no TPM or no event log: seal legs" 7
	tally_done
fi
cp "$SW" /usr/local/bin/swmtool
mkdir -p -m 0700 /etc/swm
head -c 32 /dev/urandom > /etc/swm/tpm.kek
chmod 0600 /etc/swm/tpm.kek
THREE="6.2.1_1 6.1.1_1 6.0.1_1"
rm -f $D/*/tpm
hook seal $HOOK
SEALED=1
for v in $THREE; do [ -s $D/$v/tpm ] || SEALED=0; done
[ $HRC = 0 ] && [ $SEALED = 1 ] && grep -q "3 kernels sealed" "$W/seal.log" &&
    pass "seal: hook seals each kernel listed" ||
    { said seal; fail "seal: hook did not seal"; }

# swmtool preboot tpm seal, as the seal service and tpm on run it.
tseal() {
	rm -f $D/*/tpm
	swmtool preboot tpm seal --esp /boot/efi > "$W/$1.log" 2>&1
}
mkdir $D/99.0_1
cp /boot/vmlinuz-6.2.1_1 $D/99.0_1/vmlinuz
echo "initrd for 6.2.1_1" > $D/99.0_1/initrd
printf '99.0_1\n%s\n%s\n%s\n' $THREE > $D/kernels
tseal planted
[ ! -e $D/99.0_1/tpm ] && [ -s $D/6.2.1_1/tpm ] &&
    grep -q "99.0_1: ESP kernel or initrd not root's; not sealed" \
    "$W/planted.log" && grep -q "3 kernels sealed" "$W/planted.log" &&
    pass "seal: planted version refused, said; root's sealed" ||
    { said planted; fail "seal: planted version sealed"; }
rm -rf $D/99.0_1
printf '%s\n' $THREE > $D/kernels
cp $D/6.1.1_1/initrd "$W/initrd"
echo evil > $D/6.1.1_1/initrd
tseal changed
[ ! -e $D/6.1.1_1/tpm ] && [ -s $D/6.2.1_1/tpm ] && [ -s $D/6.0.1_1/tpm ] &&
    grep -q "6.1.1_1: ESP kernel or initrd not root's" "$W/changed.log" &&
    pass "seal: changed initrd refused, others sealed" ||
    { said changed; fail "seal: changed initrd sealed"; }
cp "$W/initrd" $D/6.1.1_1/initrd
echo "root=UUID=0 init=/bin/sh" > $D/cmdline
tseal cmdline
TRC=$?
[ $TRC != 0 ] && [ ! -e $D/6.2.1_1/tpm ] &&
    grep -q "ESP cmdline not root's; nothing sealed" "$W/cmdline.log" &&
    pass "seal: ESP cmdline not root's: nothing sealed" ||
    { said cmdline; fail "seal: changed cmdline sealed"; }
cp /etc/kernel/cmdline $D/cmdline
printf x >> /boot/efi/EFI/BOOT/BOOTX64.EFI
tseal stub
TRC=$?
[ $TRC != 0 ] && [ ! -e $D/6.2.1_1/tpm ] &&
    grep -q "ESP stub not root's; nothing sealed" "$W/stub.log" &&
    pass "seal: ESP stub not root's: nothing sealed" ||
    { said stub; fail "seal: changed stub sealed"; }
cp "$STUB" /boot/efi/EFI/BOOT/BOOTX64.EFI
rm -rf $S
tseal nosums
TRC=$?
[ $TRC != 0 ] && [ ! -e $D/6.2.1_1/tpm ] &&
    grep -q "0 kernels sealed" "$W/nosums.log" &&
    pass "seal: no sums on root: nothing sealed, error" ||
    { said nosums; fail "seal: sealed with no sums"; }
hook resum $HOOK
SEALED=1
for v in $THREE; do made $v && [ -s $D/$v/tpm ] || SEALED=0; done
[ $HRC = 0 ] && [ $SEALED = 1 ] &&
    pass "seal: root with no sums: hook makes each again, seals" ||
    { said resum; fail "seal: no sums not made again"; }

tally_done
