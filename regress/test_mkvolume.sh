#!/bin/sh
# The volume tool on a fake rootfs: the volume it makes carries the
# rootfs — read back by the host once, before any guest ran, the one
# time that is allowed — and is the invoking user's to open; an
# existing volume, or a link at the name, is refused untouched; a
# missing rootfs, one that is not a rootfs, the host's root by name
# or by link, a missing output directory and a size below XFS's
# minimum are refused with nothing left behind; and it refuses to
# run without root.  Root for the mounts: under passwordless sudo,
# and an announced skip without.
#
# usage: sh test_mkvolume.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MK="$ROOT/scripts/mkvolume.sh"

. "$ROOT/regress/tally.sh"
PLAN=16

for _t in mkfs.xfs fallocate; do
	command -v "$_t" > /dev/null 2>&1 || skip "$_t not installed"
done
if ! sudo -n true 2> /dev/null; then
	skip_note "no passwordless sudo; the volume tool mounts" 16
	tally_done
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume.XXXXXX")
# The pid of a backgrounded tool, so an interrupt does not leave a
# root-owned mkvolume running with nobody left to wait for it.
MKPID=""

MNT=""
cleanup() {
	# A backgrounded mkvolume runs as root: the caller cannot signal
	# it, so ask root to, and never leave one behind.
	if [ -n "$MKPID" ]; then
		sudo -n kill "$MKPID" 2> /dev/null || true
		wait "$MKPID" 2> /dev/null || true
	fi
	if [ -n "$MNT" ]; then
		sudo -n umount "$MNT" 2> /dev/null || true
		rmdir "$MNT" 2> /dev/null || true
	fi
	sudo -n rm -rf "$WORK" 2> /dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$WORK/rootfs/etc" "$WORK/rootfs/bin" "$WORK/bare"
printf 'NAME="Fake"\nID=fake\n' > "$WORK/rootfs/etc/os-release"
# A locale of its own, so a volume that carries the asked-for one
# proves the tool both wrote it and overwrote what the rootfs had.
printf 'LANG=zz_ZZ.UTF-8\n' > "$WORK/rootfs/etc/locale.conf"
printf '#!/bin/sh\n' > "$WORK/rootfs/bin/sh"
chmod 0755 "$WORK/rootfs/bin/sh"

# Nothing of the tool's is left in the output's directory.
leftovers() {
	ls -A "$WORK" | grep -c '^\.mkvolume'
}

# Refused for the reason given, the file not made, nothing left.
refused() {	# refused <log> <reason> <volume path>
	grep -q "$2" "$1" && [ ! -e "$3" ] && [ ! -L "$3" ] && \
	    [ "$(leftovers)" -eq 0 ]
}

# A volume from the rootfs: the user's to open, and read back once by
# the host, the one mount a volume gets after the tool's own.
VOL="$WORK/vol.img"
if sudo -n sh "$MK" "$WORK/rootfs" "$VOL" 512M > "$WORK/mk.log" 2>&1 && \
    [ "$(stat -c %U "$VOL")" = "$(id -un)" ] && \
    [ "$(stat -c %a "$VOL")" = "600" ] && [ "$(leftovers)" -eq 0 ]; then
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	if sudo -n mount -o ro,loop "$VOL" "$MNT" 2> "$WORK/mount.log" && \
	    [ "$(sudo -n cat "$MNT/etc/os-release")" = \
	      "$(cat "$WORK/rootfs/etc/os-release")" ] && \
	    [ "$(sudo -n stat -c %a "$MNT/bin/sh")" = "755" ]; then
		pass "the volume carries the rootfs, is the user's, and reads back once"
	else
		sed 's/^/    /' "$WORK/mount.log"
		fail "the volume does not carry the rootfs"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
else
	sed 's/^/    /' "$WORK/mk.log"
	ls -lA "$WORK" 2> /dev/null | sed 's/^/    /'
	fail "the volume tool could not make a volume from a rootfs"
fi

# The locale a guest's programs run with is written here, because
# there is no path for it later: a VM takes no session_env, so the
# guest reads /etc/locale.conf from its own volume.  The host's LANG
# is the default and VOLUME_LANG overrides it; the rootfs made above
# carries none, so what is in the volume can only have come from the
# tool.
VOL3="$WORK/vol-lang.img"
if sudo -n env VOLUME_LANG=xx_YY.UTF-8 sh "$MK" "$WORK/rootfs" "$VOL3" \
    512M > "$WORK/mk-lang.log" 2>&1; then
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	if sudo -n mount -o ro,loop "$VOL3" "$MNT" 2> "$WORK/mount-lang.log" &&
	    [ "$(sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null)" = \
	      "LANG=xx_YY.UTF-8" ]; then
		pass "the volume carries the locale it was told to"
	else
		sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null |
		    sed 's/^/    /'
		fail "the volume does not carry the locale"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
else
	sed 's/^/    /' "$WORK/mk-lang.log"
	fail "the volume tool refused a locale"
fi

# A locale name is a name: anything else is refused with the other
# arguments, before a volume is allocated, formatted, mounted and
# filled to hold it — which is also why nothing is left mounted when
# it is refused.
VOL4="$WORK/vol-badlang.img"
if sudo -n env VOLUME_LANG='en_US.UTF-8; rm -rf /' sh "$MK" "$WORK/rootfs" \
    "$VOL4" 512M > "$WORK/mk-badlang.log" 2>&1; then
	fail "the volume tool took a locale that is not a locale name"
else
	if refused "$WORK/mk-badlang.log" 'not a locale name' "$VOL4"; then
		pass "a locale that is not a locale name is refused"
	else
		sed 's/^/    /' "$WORK/mk-badlang.log"
		fail "a bad locale was refused for the wrong reason"
	fi
fi

# A rootfs that points its locale at somewhere else does not send
# root there.  The tool writes into a tree its own tar just laid
# down, and the rootfs chose what is in it: a plain redirect follows
# a link and writes outside the volume, and the os-release gate does
# not catch it because that test follows the same link.
VOL5="$WORK/vol-link.img"
CANARY="$WORK/canary"
ln -sf "$CANARY" "$WORK/rootfs/etc/locale.conf"
if sudo -n env VOLUME_LANG=xx_YY.UTF-8 sh "$MK" "$WORK/rootfs" "$VOL5" \
    512M > "$WORK/mk-link.log" 2>&1; then
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	sudo -n mount -o ro,loop "$VOL5" "$MNT" 2> "$WORK/mount-link.log"
	if [ ! -e "$CANARY" ] && [ ! -L "$CANARY" ] &&
	    [ "$(sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null)" = \
	      "LANG=xx_YY.UTF-8" ]; then
		pass "a locale the rootfs pointed elsewhere does not escape the volume"
	else
		ls -la "$CANARY" 2>&1 | sed 's/^/    /'
		sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null | sed 's/^/    /'
		fail "root wrote through the rootfs's link, or the volume has no locale"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
else
	sed 's/^/    /' "$WORK/mk-link.log"
	fail "the volume tool refused a rootfs whose locale is a link"
fi
printf 'LANG=zz_ZZ.UTF-8\n' > "$WORK/rootfs/etc/locale.conf"

# An existing volume is refused, and not a byte of it changes.
_before=$(sha256sum "$VOL" | cut -d' ' -f1)
if sudo -n sh "$MK" "$WORK/rootfs" "$VOL" 512M > "$WORK/mk2.log" 2>&1; then
	fail "an existing volume was re-populated"
elif grep -q 'exists: a volume is made once' "$WORK/mk2.log" && \
    [ "$(sha256sum "$VOL" | cut -d' ' -f1)" = "$_before" ] && \
    [ "$(leftovers)" -eq 0 ]; then
	pass "an existing volume is refused, untouched"
else
	sed 's/^/    /' "$WORK/mk2.log"
	fail "the existing volume was refused for the wrong reason, or touched"
fi

# A link at the name — dangling, so -e would not see it — is refused,
# and stays a link: nothing is placed through it.
ln -s "$WORK/nowhere" "$WORK/link.img"
if sudo -n sh "$MK" "$WORK/rootfs" "$WORK/link.img" 512M > "$WORK/mk-lang.log" 2>&1; then
	fail "a volume was placed through a link"
elif grep -q 'exists: a volume is made once' "$WORK/mk-lang.log" && \
    [ -L "$WORK/link.img" ] && [ ! -e "$WORK/nowhere" ] && \
    [ "$(leftovers)" -eq 0 ]; then
	pass "a link at the volume's name is refused, and not followed"
else
	sed 's/^/    /' "$WORK/mk-lang.log"
	fail "the link at the name was not refused, or was followed"
fi
rm -f "$WORK/link.img"

# A missing rootfs, a directory that is not a rootfs, the host's root
# by name and by a link, a missing output directory, and a size XFS
# will not take: refused, and the directory holds nothing but the
# volume.
if sudo -n sh "$MK" "$WORK/nowhere" "$WORK/v2.img" 512M > "$WORK/mk-badlang.log" 2>&1; then
	fail "a missing rootfs made a volume"
elif refused "$WORK/mk-badlang.log" "$WORK/nowhere: not a directory" "$WORK/v2.img"; then
	pass "a missing rootfs is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk-badlang.log"
	ls -A "$WORK" | sed 's/^/    /'
	fail "the missing rootfs was refused for the wrong reason, or left something"
fi
if sudo -n sh "$MK" "$WORK/bare" "$WORK/v3.img" 512M > "$WORK/mk5.log" 2>&1; then
	fail "a directory with no os-release made a volume"
elif refused "$WORK/mk5.log" 'no etc/os-release, not a rootfs' "$WORK/v3.img"; then
	pass "a directory that is not a rootfs is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk5.log"
	fail "the bare directory was refused for the wrong reason, or left something"
fi
if sudo -n sh "$MK" / "$WORK/v4.img" 512M > "$WORK/mk6.log" 2>&1; then
	fail "the host's root was copied into a volume"
elif refused "$WORK/mk6.log" "the host's root is not a rootfs to copy" "$WORK/v4.img"; then
	pass "the host's root is refused as a rootfs, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk6.log"
	fail "the host's root was refused for the wrong reason, or left something"
fi
ln -s / "$WORK/slash"
if sudo -n sh "$MK" "$WORK/slash" "$WORK/v5.img" 512M > "$WORK/mk7.log" 2>&1; then
	fail "the host's root, by a link, was copied into a volume"
elif refused "$WORK/mk7.log" "the host's root is not a rootfs to copy" "$WORK/v5.img"; then
	pass "the host's root by a link is refused too"
else
	sed 's/^/    /' "$WORK/mk7.log"
	fail "the link to the host's root was refused for the wrong reason, or left something"
fi
rm -f "$WORK/slash"
if sudo -n sh "$MK" "$WORK/rootfs" "$WORK/nodir/v6.img" 512M > "$WORK/mk8.log" 2>&1; then
	fail "a volume was made in a directory that does not exist"
elif refused "$WORK/mk8.log" "$WORK/nodir: not a directory" "$WORK/nodir/v6.img"; then
	pass "a missing output directory is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk8.log"
	fail "the missing output directory was refused for the wrong reason, or left something"
fi
if sudo -n sh "$MK" "$WORK/rootfs" "$WORK/v7.img" 8M > "$WORK/mk9.log" 2>&1; then
	fail "an 8M volume was made; XFS cannot be that small"
elif refused "$WORK/mk9.log" 'mkfs.xfs refused' "$WORK/v7.img"; then
	pass "a size below XFS's minimum is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk9.log"
	ls -A "$WORK" | sed 's/^/    /'
	fail "the small volume was refused for the wrong reason, or left something"
fi

# A rootfs named through a symlink, swapped to a different rootfs after
# the tool has opened it but while mkfs is still running: the tool must
# copy the rootfs it opened, not the one the name points at by copy
# time.  The copy is by an open descriptor, so the swap cannot redirect
# it; a by-name copy would take the evil one.
mkdir -p "$WORK/good/etc" "$WORK/evil/etc"
printf 'NAME="Good"\nID=good\n' > "$WORK/good/etc/os-release"
printf 'NAME="Evil"\nID=evil\n' > "$WORK/evil/etc/os-release"
# The window to swap in has to exist to be aimed at.  An empty tree is
# copied faster than anything can observe, so the tree is given enough
# entries that the copy takes long enough to catch the tool inside it
# — the honest way to widen a race, rather than interposing a tool of
# our own in root's PATH, which is the thing this suite exists to
# forbid.
mkdir -p "$WORK/good/many"
_n=0
while [ $_n -lt 4000 ]; do
	printf 'x' > "$WORK/good/many/f$_n"
	_n=$((_n + 1))
done
ln -s "$WORK/good" "$WORK/rootfs-link"
RVOL="$WORK/raced.img"
sudo -n sh "$MK" "$WORK/rootfs-link" "$RVOL" 512M > "$WORK/mkrace.log" 2>&1 &
_mkpid=$!
MKPID=$_mkpid
# Swap ONLY once the tool has said it is building — it prints that
# after both descriptors are open — so the swap always lands after the
# open, and the correct tool always copies good.  The swap is never
# fired off the pid going away: that races ahead of the open and makes
# even the correct tool look wrong.  The line is REQUIRED: a tool that
# never says it is building (a revert of the fix, which added the line
# with the descriptor it announces) fails here, so this case cannot pass
# a by-name copy by never swapping.
_swapped=0
_i=0
while [ $_i -lt 400 ]; do
	if grep -q '^mkvolume: building ' "$WORK/mkrace.log" 2>/dev/null; then
		ln -sfn "$WORK/evil" "$WORK/rootfs-link"
		_swapped=1
		break
	fi
	sleep 0.05
	_i=$((_i + 1))
done
# The swap must land while the tool is still working, or the case
# proves nothing: a tool that had already finished copies the right
# tree whether it copies by descriptor or by name.  The tool says
# when it is done, so a finished tool makes this inconclusive — and
# inconclusive fails here, it never passes.
_raced=0
grep -q '^mkvolume: .*) from ' "$WORK/mkrace.log" 2>/dev/null || _raced=1
wait "$_mkpid"
_rc=$?
MKPID=
RMNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
if [ "$_swapped" -eq 1 ] && [ "$_raced" -eq 1 ] && [ "$_rc" -eq 0 ] && \
    sudo -n mount -o ro,loop "$RVOL" "$RMNT" 2>/dev/null && \
    [ "$(sudo -n sh -c "sed -n s/^ID=//p '$RMNT/etc/os-release'")" = "good" ]; then
	pass "a rootfs symlink swapped after open still copies the opened rootfs"
else
	echo "    rc=$_rc swapped=$_swapped raced=$_raced id=$(sudo -n cat "$RMNT/etc/os-release" 2>/dev/null | tr -d '\n')"
	sed 's/^/    /' "$WORK/mkrace.log"
	fail "the swap changed what was copied, or the tool had already finished"
fi
sudo -n umount "$RMNT" 2>/dev/null; rmdir "$RMNT"

# The output side, the same discipline.  Under sudo the output
# directory must be the invoking user's own: root will not place a
# caller-owned, caller-writable file where the caller could not put one
# (a link planted in a root-only directory is a privilege escalation).
sudo -n mkdir "$WORK/rootdir"
if sudo -n sh "$MK" "$WORK/rootfs" "$WORK/rootdir/v9.img" 512M > "$WORK/mk11.log" 2>&1; then
	fail "a volume was placed in a directory the invoking user does not own"
elif grep -q 'not owned by the invoking user' "$WORK/mk11.log" && \
    [ -z "$(sudo -n ls -A "$WORK/rootdir")" ] && [ "$(leftovers)" -eq 0 ]; then
	pass "an output directory the user does not own is refused, nothing placed"
else
	sed 's/^/    /' "$WORK/mk11.log"
	sudo -n ls -lA "$WORK/rootdir" | sed 's/^/    /'
	fail "the foreign output directory was refused for the wrong reason, or something was placed"
fi
sudo -n rmdir "$WORK/rootdir"

# The output directory's NAME swapped after the tool has opened it: the
# volume must land in the directory that was opened (its old inode,
# reachable through ".."), not wherever the name points by link time.
# A by-name link (the hole this closes) would follow the swap.
mkdir -p "$WORK/out" "$WORK/elsewhere"
sudo -n sh "$MK" "$WORK/rootfs" "$WORK/out/v10.img" 512M > "$WORK/mk12.log" 2>&1 &
_mkpid=$!
MKPID=$_mkpid
_swapped=0
_i=0
while [ $_i -lt 400 ]; do
	if grep -q '^mkvolume: building ' "$WORK/mk12.log" 2>/dev/null; then
		mv "$WORK/out" "$WORK/out.real" && ln -s "$WORK/elsewhere" "$WORK/out"
		_swapped=1
		break
	fi
	sleep 0.05
	_i=$((_i + 1))
done
# The swap must land while the tool is still working, or the case
# proves nothing: a tool that had already finished copies the right
# tree whether it copies by descriptor or by name.  The tool says
# when it is done, so a finished tool makes this inconclusive — and
# inconclusive fails here, it never passes.
_raced=0
grep -q '^mkvolume: .*) from ' "$WORK/mk12.log" 2>/dev/null || _raced=1
wait "$_mkpid"
_rc=$?
MKPID=
if [ "$_swapped" -eq 1 ] && [ "$_raced" -eq 1 ] && [ "$_rc" -eq 0 ] && \
    [ -f "$WORK/out.real/v10.img" ] && [ ! -e "$WORK/elsewhere/v10.img" ] && \
    [ -z "$(ls -A "$WORK/out.real" | grep -v '^v10.img$')" ]; then
	pass "an output directory swapped after open still receives the volume, not the swap target"
else
	echo "    rc=$_rc swapped=$_swapped raced=$_raced real=$(ls -A "$WORK/out.real" 2>/dev/null | tr '\n' ' ') elsewhere=$(ls -A "$WORK/elsewhere" 2>/dev/null | tr '\n' ' ')"
	sed 's/^/    /' "$WORK/mk12.log"
	fail "the output-directory swap moved the volume, or left work behind"
fi
rm -f "$WORK/out"

# Without root there is nothing it can do, and it says so first.
if sh "$MK" "$WORK/rootfs" "$WORK/v8.img" 512M > "$WORK/mk10.log" 2>&1; then
	fail "the tool ran without root"
elif refused "$WORK/mk10.log" 'needs root' "$WORK/v8.img"; then
	pass "without root the tool refuses before touching anything"
else
	sed 's/^/    /' "$WORK/mk10.log"
	fail "without root the tool failed for the wrong reason, or left something"
fi

tally_done
