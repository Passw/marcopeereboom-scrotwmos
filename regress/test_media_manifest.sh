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
# The media's manifest and its signature (doc/building.md, "Manifest"),
# the top Makefile's rules made on a scratch directory: an image, a
# release, the two roots' manifests and a version stand in for the build's
# (make -o: held, not made); the build host's tools this host's, the
# live system this host's package database; the key the TEST installer
# key.  The manifest holds each section, each list whole; the signature
# checks the image and the manifest at once (signify -C), fails for
# each when it changes, and signs a message longer than an SWMR digest;
# the same inputs give the same manifest, and a second make makes
# nothing.  Refused, nothing left: a root's manifest with no packages or
# a line with no digest, no commit, a secret key that is not the
# installer key's, a release key directory on a dirty tree; a
# not-a-release key directory signs one.
#
# usage: sh test_media_manifest.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KEYS="$ROOT/regress/signify"

. "$ROOT/regress/tally.sh"
PLAN=22

command -v signify >/dev/null || skip "no signify"
command -v xbps-query >/dev/null && xbps-query -l >/dev/null 2>&1 ||
    skip "no xbps package database: no live system to stand in"

W=$(mktemp -d "${TMPDIR:-/tmp}/manifest.XXXXXX")
[ -n "$W" ] && [ -d "$W" ] || exit 1
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

REL=$W/rel
IMG=$W/img/install-media.img
SIG=$IMG.SHA256.sig
MAN=$IMG.manifest
mkdir -p $REL/kernels $REL/repo $REL/keymaps $REL/byol $W/img $W/build
for f in swmstub.efi swmstub.signed dom0.signed kernels/index \
    kernels/index.sig repo/x86_64-repodata keymaps/.made byol/.made; do
	echo "$f" > "$REL/$f"
done
echo image > "$IMG"
echo '0.0.1+gtest 1700000000' > $W/build/version
h=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
printf 'base-files-0.1_1 %s\nmusl-1.2_1 %s\n' $h $h > $W/musl.manifest
mkdir -p $W/musl
GLIBC=$W/musl/glibc-root.manifest
printf 'glibc-2.41_1 %s\n' $h > $GLIBC

# make the signature, the stand-ins held; make's arguments after (a
# later VAR=value wins).  The host's tools two that any host has: a
# test host need not have the media's.
mk() {
	env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s -C "$ROOT" \
	    RELEASE_KEY=test BUILDDIR=$W/build HOST_TOOLS="make sha256sum" \
	    MUSLROOT=$W/musl RELEASE_OUT=$REL MEDIA_OUT=$IMG LIVE=/ \
	    -o $IMG -o $W/build/version -o $W/musl.manifest -o $GLIBC \
	    -o //.base -o $REL/swmstub.efi -o $REL/swmstub.signed \
	    -o $REL/dom0.signed -o $REL/keymaps/.made -o $REL/byol/.made \
	    -o $REL/repo/x86_64-repodata -o $REL/kernels/index.sig \
	    "$@" $SIG
}
# signify -C in the image's directory, under the public key $1.
check() {
	(cd $W/img && signify -Cq -p "${1:-$KEYS/test-installer.pub}" \
	    -x $SIG) >/dev/null 2>&1
}
section() {
	grep -qxF "[$1]" $MAN
}
# Nothing of a refused make left: no signature and no part of one or
# of the manifest; and no manifest, when the manifest was refused ($1).
none_left() {
	[ "$1" != manifest ] || [ ! -e $MAN ] || return 1
	[ ! -e $MAN.tmp ] && [ ! -e $MAN.live ] &&
	    [ ! -e $SIG ] && [ ! -e $SIG.tmp ] && [ ! -e $SIG.list ]
}
# make $2 refused, saying $3, nothing left of the step $1 (manifest or
# signature); the rest make's arguments.
refused() {
	_k=$1 _w=$2 _s=$3; shift 3
	rm -f $MAN $SIG
	_o=$(mk "$@" 2>&1)
	if [ $? -ne 0 ] && none_left $_k && printf '%s' "$_o" | grep -q "$_s"
	then
		pass "$_w: refused, nothing left"
	else
		fail "$_w: refused, nothing left: $_o"
	fi
}

out=$(mk 2>&1)
if [ $? -eq 0 ] && [ -s $SIG ] && [ -s $MAN ]; then
	pass "the manifest and its signature made"
else
	fail "the manifest and its signature made: $out"
fi
k=$(sha256sum < $KEYS/test-release.pub | cut -c1-64)
i=$(sha256sum < $KEYS/test-installer.pub | cut -c1-64)
if grep -qx 'version 0.0.1+gtest' $MAN &&
    grep -qxE 'commit [0-9a-f]{40}' $MAN &&
    grep -qxE 'tree (clean|dirty)' $MAN &&
    grep -qE '^mirror https?://' $MAN &&
    grep -qx "key release $k" $MAN && grep -qx "key installer $i" $MAN &&
    grep -qE '^key kernel [0-9a-f]{64}$' $MAN; then
	pass "manifest: version, commit, tree, mirror, the three keys"
else
	fail "manifest: version, commit, tree, mirror, the three keys"
fi
if section 'pins kernel/upstream' && section 'pins kernel/nvidia/upstream' &&
    section 'pins bin/swm-wl/upstream'; then
	pass "manifest: the upstream pins"
else
	fail "manifest: the upstream pins"
fi
if section 'tools host' && grep -qx "musl-1.2_1 $h" $MAN &&
    grep -qx "glibc-2.41_1 $h" $MAN && section 'packages live'; then
	pass "manifest: the host's tools, the roots' and the live packages"
else
	fail "manifest: the host's tools, the roots' and the live packages"
fi
m=$(sha256sum < "$(readlink -f "$(command -v make)")" | cut -c1-64)
n=$(awk '$0 == "[tools host]" { on = 1; next } /^\[/ { on = 0 }
    on && /^[^ ]+ [0-9a-f]{64}$/ { n++ } END { print n + 0 }' $MAN)
if [ "$n" -gt 0 ] && grep -qx "make $m" $MAN; then
	pass "manifest: each host tool with its digest ($n)"
else
	fail "manifest: each host tool with its digest ($n)"
fi
if section 'files release' &&
    grep -qE '^[0-9a-f]{64}  dom0.signed$' $MAN &&
    grep -qE '^[0-9a-f]{64}  kernels/index$' $MAN; then
	pass "manifest: the release's files by sha256"
else
	fail "manifest: the release's files by sha256"
fi
if grep -qE '^SHA256 \(install-media.img\) = [0-9a-f]{64}$' $SIG &&
    grep -qE '^SHA256 \(install-media.img.manifest\) = [0-9a-f]{64}$' $SIG &&
    check; then
	pass "signify -C under the installer key: the image and the manifest"
else
	fail "signify -C under the installer key: the image and the manifest"
fi
# The signed message (signify -e: after the comment and the signature)
# is never an SWMR header's 64-byte digest.
if [ "$(tail -n +3 $SIG | wc -c)" -gt 64 ]; then
	pass "the signed message longer than an SWMR digest"
else
	fail "the signed message longer than an SWMR digest"
fi
m1=$(stat -c %Y.%N $MAN $SIG 2>/dev/null; ls -l --time-style=+%s.%N $MAN $SIG)
mk >/dev/null 2>&1
m2=$(stat -c %Y.%N $MAN $SIG 2>/dev/null; ls -l --time-style=+%s.%N $MAN $SIG)
if [ "$m1" = "$m2" ]; then
	pass "a second make makes nothing"
else
	fail "a second make makes nothing"
fi
cp $MAN $W/man.1
rm -f $MAN $SIG
mk >/dev/null 2>&1
if cmp -s $MAN $W/man.1; then
	pass "the same inputs: the same manifest"
else
	fail "the same inputs: the same manifest"
fi

cp $IMG $W/img.keep
echo changed >> $IMG
if check; then
	fail "a changed image: signify -C fails"
else
	pass "a changed image: signify -C fails"
fi
cp $W/img.keep $IMG
cp $MAN $W/man.keep
echo '# changed' >> $MAN
if check; then
	fail "a changed manifest: signify -C fails"
else
	pass "a changed manifest: signify -C fails"
fi
cp $W/man.keep $MAN

: > $GLIBC
refused manifest "a root's manifest with no packages" \
    "the glibc root: not each"
printf 'glibc-2.41_1 %s\nlibc-dev-1_1\n' $h > $GLIBC
refused manifest "a root's manifest, a line with no digest" \
    "the glibc root: not each"
printf 'glibc-2.41_1 %s\n' $h > $GLIBC
refused manifest "no commit (git fails)" "media: no commit" GIT_DIR=$W/no-git
refused manifest "a host tool not on PATH" \
    "no-such-tool: not on the build host" HOST_TOOLS="make no-such-tool"
refused signature "another key's secret" "is not the secret half" \
    MANIFEST_SEC=$KEYS/test-release.sec
out=$(mk 2>&1)
if [ $? -eq 0 ] && check; then
	pass "the installer key's secret again: signed"
else
	fail "the installer key's secret again: signed: $out"
fi

# A key directory of its own, its keys made here; an index of none makes
# the tree dirty.
D=$W/keys
mkdir -p $D
for n in release installer kernel; do
	signify -G -n -p $D/$n.pub -s $D/$n.sec || exit 1
done
refused manifest "a release key directory, a dirty tree" "signs no dirty tree" \
    RELEASE_KEY=$D INSTALLER_SEC=$D/installer.sec \
    GIT_INDEX_FILE=$W/no-index
echo "made for this test" > $D/not-a-release
rm -f $MAN $SIG
out=$(mk RELEASE_KEY=$D INSTALLER_SEC=$D/installer.sec \
    GIT_INDEX_FILE=$W/no-index 2>&1)
if [ $? -eq 0 ] && grep -qx 'tree dirty' $MAN && check $D/installer.pub
then
	pass "a not-a-release key directory, a dirty tree: signed"
else
	fail "a not-a-release key directory, a dirty tree: signed: $out"
fi

# The signature by a signer (SCROTWMOS_SIGNER): release/signer.sh with
# the key directory's secrets; then one that signs a list of its own,
# the manifest alone, with the right key.
dk() {
	mk RELEASE_KEY=$D GIT_INDEX_FILE=$W/no-index \
	    SCROTWMOS_SIGNER="$1" "SIGNER_KEYS=$D" SIGNER_SWMTOOL=/bin/false
}
rm -f $MAN $SIG
out=$(dk "sh $ROOT/release/signer.sh" 2>&1)
if [ $? -eq 0 ] && check $D/installer.pub; then
	pass "signed by the signer: signify -C under its installer key"
else
	fail "signed by the signer: signify -C under its installer key: $out"
fi
cat > $W/list.sh <<EOF
#!/bin/sh
# Signs a list of its own: the manifest's line alone (100 bytes).
cat > /dev/null
cd $W/img && sha256sum --tag install-media.img.manifest > $W/own.list
signify -S -e -s $D/installer.sec -m $W/own.list -x $W/own.sig &&
    cat $W/own.sig
EOF
rm -f $SIG
out=$(dk "sh $W/list.sh" 2>&1)
if [ $? -ne 0 ] && [ ! -e $SIG ] && [ ! -e $SIG.tmp ] &&
    [ ! -e $SIG.got ] && printf '%s' "$out" | grep -q "not the one sent"
then
	pass "a signer's list not the one sent: refused, nothing left"
else
	fail "a signer's list not the one sent: refused, nothing left: $out"
fi

tally_done
