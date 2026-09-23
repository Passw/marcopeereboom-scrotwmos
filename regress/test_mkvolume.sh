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
PLAN=26

for _t in mkfs.xfs fallocate; do
	command -v "$_t" > /dev/null 2>&1 || skip "$_t not installed"
done
if ! sudo -n true 2> /dev/null; then
	skip_note "no passwordless sudo; the volume tool mounts" 23
	tally_done
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume.XXXXXX")
# The pid of a backgrounded tool, so an interrupt does not leave a
# root-owned mkvolume running with nobody left to wait for it.
MKPID=""

MNT=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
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

# Wait for the backgrounded tool, bounded.  A plain wait(1) has no
# deadline, and the one thing this tool can do that no other case
# covers is wedge — on a loop device that will not give, or on a
# name that blocks an open — so the suite that tests for that must
# not be able to hang on it.  Returns the tool's status, or 124 the
# way timeout(1) does when it had to end it.
mkwait() {
	_i=0
	while [ "$_i" -lt 3000 ]; do
		kill -0 "$1" 2> /dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	if kill -0 "$1" 2> /dev/null; then
		sudo -n kill -9 "$1" 2> /dev/null || true
		wait "$1" 2> /dev/null
		return 124
	fi
	wait "$1" 2> /dev/null
}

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
	# The mount decides too: a mount that failed leaves the cat
	# empty, and reporting that as "root wrote through the link"
	# sends whoever reads it hunting an escape that did not happen.
	if sudo -n mount -o ro,loop "$VOL5" "$MNT" 2> "$WORK/mount-link.log" &&
	    [ ! -e "$CANARY" ] && [ ! -L "$CANARY" ] &&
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
# Unlinked first: the name is still the symlink this case planted, so
# a plain redirect would follow it and write the canary — the suite
# doing what it just condemned, and leaving the fixture a link for
# every case after it.
rm -f "$WORK/rootfs/etc/locale.conf"
printf 'LANG=zz_ZZ.UTF-8\n' > "$WORK/rootfs/etc/locale.conf"

# A rootfs whose locale is a fifo does not stop the tool, and does not
# stop it for hours.  The guard this replaced tested for a symlink and
# let every other kind of file through to a plain redirect, and a
# redirect onto a fifo with no reader blocks forever — as root, with
# the volume still mounted and the trap not yet reached.  Backgrounded
# with a deadline, because a suite that asserts against a hang must
# not be the thing that hangs.
VOL6="$WORK/vol-fifo.img"
rm -f "$WORK/rootfs/etc/locale.conf"
mkfifo "$WORK/rootfs/etc/locale.conf"
sudo -n env VOLUME_LANG=xx_YY.UTF-8 sh "$MK" "$WORK/rootfs" "$VOL6" \
    512M > "$WORK/mk-fifo.log" 2>&1 &
MKPID=$!
_i=0
while [ $_i -lt 600 ]; do
	kill -0 "$MKPID" 2> /dev/null || break
	sleep 0.1
	_i=$((_i + 1))
done
if kill -0 "$MKPID" 2> /dev/null; then
	sudo -n kill -9 "$MKPID" 2> /dev/null || true
	wait "$MKPID" 2> /dev/null || true
	MKPID=""
	fail "the volume tool hung on a rootfs whose locale is a fifo"
else
	wait "$MKPID" 2> /dev/null
	_frc=$?
	MKPID=""
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	if [ "$_frc" -eq 0 ] &&
	    sudo -n mount -o ro,loop "$VOL6" "$MNT" 2> "$WORK/mount-fifo.log" &&
	    [ "$(sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null)" = \
	      "LANG=xx_YY.UTF-8" ]; then
		pass "a fifo where the locale goes is replaced, not written through"
	else
		echo "    exit=$_frc"
		sed 's/^/    /' "$WORK/mk-fifo.log"
		fail "the fifo was not replaced by a plain locale file"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
fi
rm -f "$WORK/rootfs/etc/locale.conf"
printf 'LANG=zz_ZZ.UTF-8\n' > "$WORK/rootfs/etc/locale.conf"

# Each volume is its own machine.  A machine-id lives in the rootfs, so
# every volume made from one would otherwise carry the same identity
# and every guest would claim to be the same machine.  Made here, like
# the locale, because it is a fact about this installation and not
# about the tree it was copied from.
VOLM="$WORK/vol-mid.img"
printf 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n' > "$WORK/rootfs/etc/machine-id"
if sudo -n sh "$MK" "$WORK/rootfs" "$VOLM" 512M > "$WORK/mk-mid.log" 2>&1; then
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	if sudo -n mount -o ro,loop "$VOLM" "$MNT" 2> "$WORK/mount-mid.log"; then
		_mid=$(sudo -n cat "$MNT/etc/machine-id" 2> /dev/null)
	else
		_mid=""
	fi
	if [ -n "$_mid" ] &&
	    [ "$_mid" != "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" ] &&
	    [ "${#_mid}" -eq 32 ] &&
	    [ -z "$(printf '%s' "$_mid" | tr -d '0-9a-f')" ]; then
		pass "the volume gets a machine-id of its own, not the rootfs's"
	else
		echo "    rootfs said aaaa..., volume says '$_mid'"
		fail "the volume carries the rootfs's machine-id, or none"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
	# And a second volume is a second machine.
	VOLM2="$WORK/vol-mid2.img"
	if sudo -n sh "$MK" "$WORK/rootfs" "$VOLM2" 512M \
	    > "$WORK/mk-mid2.log" 2>&1; then
		MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
		if sudo -n mount -o ro,loop "$VOLM2" "$MNT" \
		    2> "$WORK/mount-mid2.log" &&
		    [ "$(sudo -n cat "$MNT/etc/machine-id" 2> /dev/null)" \
		      != "$_mid" ]; then
			pass "two volumes are two machines"
		else
			fail "two volumes share one machine-id"
		fi
		sudo -n umount "$MNT" 2> /dev/null
		rmdir "$MNT"
		MNT=""
	else
		sed 's/^/    /' "$WORK/mk-mid2.log"
		fail "the second volume was refused"
	fi
else
	sed 's/^/    /' "$WORK/mk-mid.log"
	fail "the volume tool refused a rootfs carrying a machine-id"
fi
rm -f "$WORK/rootfs/etc/machine-id"

# A rootfs whose etc is a link is refused.  The os-release gate cannot
# catch this one: "test -f $ROOTFS/etc/os-release" follows the same
# link and passes on the host's own file when etc points at /etc.
mkdir -p "$WORK/linketc/real"
printf 'NAME="Fake"\nID=fake\n' > "$WORK/linketc/real/os-release"
ln -s real "$WORK/linketc/etc"
VOL7="$WORK/vol-linketc.img"
if sudo -n sh "$MK" "$WORK/linketc" "$VOL7" 512M \
    > "$WORK/mk-linketc.log" 2>&1; then
	fail "a rootfs whose etc is a link made a volume"
elif refused "$WORK/mk-linketc.log" "etc is not a directory" "$VOL7"; then
	pass "a rootfs whose etc is a link is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk-linketc.log"
	fail "the etc-is-a-link guard did not fire"
fi

# A locale name longer than the reader will take is refused here, not
# after a fallocate, an mkfs, a mount and a full copy.  conf_value
# refuses a value it cannot hold rather than shortening one, so a name
# this gate let through would build a volume whose guest boots with no
# LANG at all and nothing said on either side.
VOL8="$WORK/vol-longlang.img"
_long=$(awk 'BEGIN { s = ""; while (length(s) < 65) s = s "a"; print s }')
if sudo -n env VOLUME_LANG="$_long" sh "$MK" "$WORK/rootfs" "$VOL8" 512M \
    > "$WORK/mk-longlang.log" 2>&1; then
	fail "the volume tool took a locale name longer than the guest will read"
elif refused "$WORK/mk-longlang.log" 'not a locale name' "$VOL8"; then
	pass "a locale name too long for the reader is refused before anything is built"
else
	sed 's/^/    /' "$WORK/mk-longlang.log"
	fail "the long locale name was refused for the wrong reason, or left something"
fi

# And the number this gate uses is the reader's.  Two languages state
# it, so a test says they still agree: the writer's rule has to be the
# reader's rule or a volume can carry a locale no guest will read.
_wr=$(sed -n 's/^LOCALE_MAX=\([0-9][0-9]*\)$/\1/p' "$MK" | head -1)
_rd=$(sed -n 's/^#define[ \t]*CONF_LOCALE_MAX[ \t]*\([0-9][0-9]*\).*$/\1/p' \
    "$ROOT/kernel/osrelease.h" | head -1)
if [ -n "$_wr" ] && [ -n "$_rd" ] && [ "$_wr" = "$_rd" ]; then
	pass "the volume tool's locale limit is the guest reader's ($_wr)"
else
	echo "    mkvolume.sh says '$_wr', kernel/osrelease.h says '$_rd'"
	fail "the writer's locale limit and the reader's disagree"
fi

# With no VOLUME_LANG the volume gets C.UTF-8, not whatever the
# operator's shell happens to be set to: the host's language, region
# and encoding are not a property of the guest, and a volume built
# here should read the same as one built anywhere.
VOL9="$WORK/vol-deflang.img"
if sudo -n env LANG=qq_QQ.UTF-8 sh "$MK" "$WORK/rootfs" "$VOL9" 512M \
    > "$WORK/mk-deflang.log" 2>&1; then
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	if sudo -n mount -o ro,loop "$VOL9" "$MNT" 2> "$WORK/mount-def.log" &&
	    [ "$(sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null)" = \
	      "LANG=C.UTF-8" ]; then
		pass "with no VOLUME_LANG the volume gets C.UTF-8, not the host's"
	else
		sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null | sed 's/^/    /'
		fail "the volume took the host's locale"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
else
	sed 's/^/    /' "$WORK/mk-deflang.log"
	fail "the volume tool refused to build with the default locale"
fi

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
if sudo -n sh "$MK" "$WORK/rootfs" "$WORK/link.img" 512M > "$WORK/mk-atname.log" 2>&1; then
	fail "a volume was placed through a link"
elif grep -q 'exists: a volume is made once' "$WORK/mk-atname.log" && \
    [ -L "$WORK/link.img" ] && [ ! -e "$WORK/nowhere" ] && \
    [ "$(leftovers)" -eq 0 ]; then
	pass "a link at the volume's name is refused, and not followed"
else
	sed 's/^/    /' "$WORK/mk-atname.log"
	fail "the link at the name was not refused, or was followed"
fi
rm -f "$WORK/link.img"

# MKVOLUME_REBUILD lifts the made-once refusal: an existing volume is
# built fresh and replaced atomically, the new content landing and the
# file staying the invoking user's.  The volume above carries C.UTF-8;
# a rebuild with a different locale proves the file was actually
# replaced, not left as it was.
if sudo -n env MKVOLUME_REBUILD=1 VOLUME_LANG=rb_RB.UTF-8 sh "$MK" \
    "$WORK/rootfs" "$VOL" 512M > "$WORK/mk-rebuild.log" 2>&1 && \
    [ "$(stat -c %U "$VOL")" = "$(id -un)" ] && \
    [ "$(stat -c %a "$VOL")" = "600" ] && [ "$(leftovers)" -eq 0 ]; then
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/mkvolume-mnt.XXXXXX")
	if sudo -n mount -o ro,loop "$VOL" "$MNT" 2> "$WORK/mount-rb.log" && \
	    [ "$(sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null)" = \
	      "LANG=rb_RB.UTF-8" ]; then
		pass "MKVOLUME_REBUILD replaces a volume, new content and still the user's"
	else
		sudo -n cat "$MNT/etc/locale.conf" 2> /dev/null | sed 's/^/    /'
		fail "the rebuilt volume kept the old content"
	fi
	sudo -n umount "$MNT" 2> /dev/null
	rmdir "$MNT"
	MNT=""
else
	sed 's/^/    /' "$WORK/mk-rebuild.log"
	fail "MKVOLUME_REBUILD did not replace the existing volume"
fi

# Even a rebuild will not rename a volume over a directory: a file
# cannot replace one, and the refusal is by name before anything is
# built, so nothing is left behind.
mkdir "$WORK/adir.img"
if sudo -n env MKVOLUME_REBUILD=1 sh "$MK" "$WORK/rootfs" "$WORK/adir.img" \
    512M > "$WORK/mk-rbdir.log" 2>&1; then
	fail "a rebuild replaced a directory with a volume"
elif grep -q 'is a directory, not a volume' "$WORK/mk-rbdir.log" && \
    [ -d "$WORK/adir.img" ] && [ "$(leftovers)" -eq 0 ]; then
	pass "a rebuild refuses a directory at the name, nothing built"
else
	sed 's/^/    /' "$WORK/mk-rbdir.log"
	fail "the rebuild over a directory was refused wrong, or built something"
fi
rmdir "$WORK/adir.img"

# A rebuild at a name that is a symlink to a directory replaces the LINK,
# not a file inside the pointed-to directory: mv -fT, not mv -f.  A plain
# mv -f would follow the link and drop the volume inside, root writing
# outside the caller's tree.  Assert the volume lands at the name and the
# pointed-to directory stays empty.
mkdir "$WORK/elsewhere-rb"
ln -s "$WORK/elsewhere-rb" "$WORK/link-rb.img"
if sudo -n env MKVOLUME_REBUILD=1 sh "$MK" "$WORK/rootfs" "$WORK/link-rb.img" \
    512M > "$WORK/mk-rblink.log" 2>&1 && \
    [ -f "$WORK/link-rb.img" ] && [ ! -L "$WORK/link-rb.img" ] && \
    [ -z "$(ls -A "$WORK/elsewhere-rb")" ] && [ "$(leftovers)" -eq 0 ]; then
	pass "a rebuild over a symlink replaces the link, not a file inside it"
else
	sed 's/^/    /' "$WORK/mk-rblink.log"
	ls -A "$WORK/elsewhere-rb" | sed 's/^/    elsewhere: /'
	fail "the rebuild followed the symlink or left something behind"
fi
rm -f "$WORK/link-rb.img"; rmdir "$WORK/elsewhere-rb" 2>/dev/null || true

# A missing rootfs, a directory that is not a rootfs, the host's root
# by name and by a link, a missing output directory, and a size XFS
# will not take: refused, and the directory holds nothing but the
# volume.
if sudo -n sh "$MK" "$WORK/nowhere" "$WORK/v2.img" 512M > "$WORK/mk-norootfs.log" 2>&1; then
	fail "a missing rootfs made a volume"
elif refused "$WORK/mk-norootfs.log" "$WORK/nowhere: not a directory" "$WORK/v2.img"; then
	pass "a missing rootfs is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/mk-norootfs.log"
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
mkwait "$_mkpid"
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
mkwait "$_mkpid"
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
