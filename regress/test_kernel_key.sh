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
# test_kernel_key.sh -- the kernel key follows RELEASE_KEY
# (lib/libkeys/release.mk) and the Makefile signs only with it: a key
# directory holding the TEST kernel key is refused, and so is the TEST
# kernel key named with no TEST build; a secret key that is not the
# public half's signs nothing; an index and a blob signed by another key
# are signed again, and a warm tree with no pin made whole; check-root
# needs the backup VM's blob, and its stamps the index's signature; a
# goal that signs a kernel stops with no RELEASE_KEY, and a check goal
# takes the TEST kernel key; make media and make install-media stop with
# no RELEASE_KEY, and the appliance's proofs make TEST media unasked,
# their kernels under the TEST kernel key.  On fake
# blobs, in a directory of its own, with its own pin: no kernel is built
# and the tree's pin is not touched.
#
# usage: test_kernel_key.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=18
unset MAKEFLAGS MFLAGS RELEASE_KEY KERNEL_KEY_DEFAULT KERNEL_PUB KERNEL_SEC

TPUB=$ROOT/regress/signify/test-kernel.pub
W=$(mktemp -d "${TMPDIR:-/tmp}/kkey.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

# A key directory of its own (not-a-release), its secret halves apart.
mkdir -p "$W/kd" "$W/ks"
for k in release installer kernel; do
	signify -G -n -p "$W/kd/$k.pub" -s "$W/ks/$k.sec" || exit 1
done
echo "made for this test" > "$W/kd/not-a-release"
DIRKEY="RELEASE_KEY=$W/kd SCROTWMOS_KEYDIR=$W/ks"

# <log> <make arguments>: the top Makefile's make, in the tree.
tmake() {
	_l=$1
	shift
	(cd "$ROOT" && make -s "$@") > "$W/$_l" 2>&1
}
# A goal that only parses the Makefile.
PARSE="--eval=kk-parse: ; @:"

# A key directory with the TEST kernel key is refused, and so is the TEST
# kernel key named by hand with no RELEASE_KEY.
mkdir -p "$W/td"
cp "$W/kd/release.pub" "$W/kd/installer.pub" "$W/td/"
cp "$TPUB" "$W/td/kernel.pub"
if tmake td.log RELEASE_KEY="$W/td" "$PARSE" kk-parse; then
	fail "a key directory holding the TEST kernel key was taken"
else
	grep -q "the TEST kernel key, a TEST build's alone" "$W/td.log" &&
	    pass "a key directory holding the TEST kernel key is refused" ||
	    { cat "$W/td.log"; fail "td refused for another reason"; }
fi
if tmake tp.log KERNEL_PUB="$TPUB" "$PARSE" kk-parse; then
	fail "the TEST kernel key with no RELEASE_KEY was taken"
else
	grep -q "the TEST kernel key, a TEST build's alone" "$W/tp.log" &&
	    pass "the TEST kernel key with no RELEASE_KEY is refused" ||
	    { cat "$W/tp.log"; fail "tp refused for another reason"; }
fi
tmake kd.log $DIRKEY "$PARSE" kk-parse &&
    pass "a key directory with a kernel key of its own is taken" ||
    { cat "$W/kd.log"; fail "a good key directory was refused"; }

# ksign: a secret that is not the public half's signs nothing, and leaves
# no signature behind.
echo blob > "$W/m"
if tmake ks.log $DIRKEY KERNEL_SEC="$W/ks/release.sec" \
    "--eval=kk-sign: ; \$(call ksign,$W/m,$W/m.sig)" kk-sign; then
	fail "ksign signed with a secret that is not the kernel key's"
elif [ -e "$W/m.sig" ] || [ -e "$W/m.sig.new" ]; then
	fail "a refused ksign left a signature"
else
	grep -q "is not the secret half of $W/kd/kernel.pub" "$W/ks.log" &&
	    pass "ksign refuses a secret not the public half's, no .sig left" ||
	    { cat "$W/ks.log"; fail "ksign failed for another reason"; }
fi

# An index signed by another key is signed again, under the key now named.
mkdir -p "$W/ix"
echo A > "$W/ix/a"
IL="--eval=kk-il: ; \$(call index_line,guest-std,6.1,\$(KOUT)/a)"
tmake il1.log RELEASE_KEY=test KOUT="$W/ix" "$IL" kk-il &&
    signify -Vq -p "$TPUB" -m "$W/ix/index" -x "$W/ix/index.sig" &&
    pass "an index line signed with the TEST kernel key" ||
    { cat "$W/il1.log"; fail "index_line with the TEST kernel key"; }
tmake il2.log $DIRKEY KOUT="$W/ix" "$IL" kk-il &&
    signify -Vq -p "$W/kd/kernel.pub" -m "$W/ix/index" \
    -x "$W/ix/index.sig" &&
    pass "the same index under another key is signed again" ||
    { cat "$W/il2.log"; fail "an index of another key was kept"; }

# A blob's signature follows the pin: a key change re-signs it.  The blob
# is taken as made (-o), so no kernel is built.
KVER=$(awk '{ print $1 }' "$ROOT/kernel/upstream")
mkdir -p "$W/k"
head -c 4096 /dev/urandom > "$W/k/Image-fake-$KVER"
BLOB="-o $W/k/Image-fake-$KVER KOUT=$W/k KPIN=$W/pin $W/k/Image-fake-$KVER.sig"
tmake b1.log RELEASE_KEY=test $BLOB &&
    signify -Vq -p "$TPUB" -m "$W/k/Image-fake-$KVER" \
    -x "$W/k/Image-fake-$KVER.sig" && cmp -s "$TPUB" "$W/pin" &&
    pass "a blob signed with the TEST kernel key, its pin the TEST key" ||
    { cat "$W/b1.log"; fail "the blob with the TEST kernel key"; }
tmake b2.log $DIRKEY $BLOB &&
    signify -Vq -p "$W/kd/kernel.pub" -m "$W/k/Image-fake-$KVER" \
    -x "$W/k/Image-fake-$KVER.sig" && cmp -s "$W/kd/kernel.pub" "$W/pin" &&
    pass "a key change re-signs the blob and moves the pin" ||
    { cat "$W/b2.log"; fail "a key change kept the blob's signature"; }

# A warm tree, built before the pin was made from the kernel key: no pin,
# the blob and the index signed by another key, the flavor's stamp newer
# than both.  The pin is made, the blob signed again, the index line
# written and signed again, the stamp touched.  The blob and its config
# are taken as made (-o), so no kernel is built.
mkdir -p "$W/w/obj/fake"
cp "$W/k/Image-fake-$KVER" "$W/w/"
: > "$W/w/obj/fake/.config"
signify -S -s "$W/ks/kernel.sec" -m "$W/w/Image-fake-$KVER" \
    -x "$W/w/Image-fake-$KVER.sig"
echo "fake $KVER $(sha256sum "$W/w/Image-fake-$KVER" | cut -d' ' -f1)" \
    "Image-fake-$KVER" > "$W/w/index"
signify -S -s "$W/ks/kernel.sec" -m "$W/w/index" -x "$W/w/index.sig"
touch "$W/w/.indexed-fake"
tmake wh.log -n RELEASE_KEY=test KOUT="$W/w" KPIN="$W/w/pin" \
    -o "$W/w/Image-fake-$KVER" -o "$W/w/obj/fake/.config" \
    "$W/w/.indexed-fake"
grep -q "cp $TPUB $W/w/pin" "$W/wh.log" &&
    grep -q "\-x $W/w/Image-fake-$KVER.sig.new" "$W/wh.log" &&
    grep -q "i=$W/w/index;.*-x \$i.sig.new" "$W/wh.log" &&
    grep -q "^touch $W/w/.indexed-fake" "$W/wh.log" &&
    pass "a warm tree: the pin made, the blob and the index signed again" ||
    { cat "$W/wh.log"; fail "a warm tree kept its pin, blob or index"; }

# check-root boots the backup VM (test_appliance's place leg): its blob,
# signed and indexed under the kernel key, is one of its needs.
tmake cr.log "--eval=kk-cr: ; @echo \$(check-root.needs)" kk-cr &&
    grep -q "/.indexed-backup" "$W/cr.log" &&
    pass "check-root needs the backup VM's signed, indexed blob" ||
    { cat "$W/cr.log"; fail "check-root does not need the backup blob"; }
# And its stamps hold to the index's signature: one signed again under
# a new key runs the suites that resolve it again.
mkdir -p "$W/bd/kernel"
: > "$W/bd/kernel/index"
: > "$W/bd/kernel/index.sig"
(cd "$ROOT/regress" && make -s BUILDDIR="$W/bd" \
    "--eval=kk-ta: ; @echo \$(TA_ROOT_IN)" kk-ta) > "$W/ta.log" 2>&1 &&
    grep -q "$W/bd/kernel/index.sig" "$W/ta.log" &&
    pass "test_appliance's root stamps hold to the index's signature" ||
    { cat "$W/ta.log"; fail "the root stamps miss the index's signature"; }

# No default signs a kernel: make kernel names its key.  A check goal
# takes the TEST kernel key for the kernels it builds.
if tmake nk.log -n kernel; then
	fail "make -n kernel with no RELEASE_KEY went on"
else
	grep -q "kernel: no kernel key: RELEASE_KEY=test" "$W/nk.log" &&
	    pass "make -n kernel with no RELEASE_KEY stops" ||
	    { cat "$W/nk.log"; fail "make -n kernel stopped for another reason"; }
fi
tmake cb.log -n check-boot
grep -q "signify -S -s $ROOT/regress/signify/test-kernel.sec " "$W/cb.log" &&
    pass "make -n check-boot signs with the TEST kernel key" ||
    { tail -5 "$W/cb.log"; fail "make -n check-boot: not the TEST kernel key"; }

# The shippable media names its key: make media and make install-media
# stop with none, and make TEST media when told to.  The proofs make it
# unasked, kernel key too: media-init reads the plan off fw_cfg only on
# TEST media.
for g in media install-media; do
	if tmake m-$g.log -n $g; then
		fail "make -n $g with no RELEASE_KEY went on"
	else
		grep -q "$g: no RELEASE_KEY: RELEASE_KEY=test" "$W/m-$g.log" &&
		    pass "make -n $g with no RELEASE_KEY stops" ||
		    { cat "$W/m-$g.log"; fail "make -n $g stopped for another reason"; }
	fi
done
K='key=$(RELEASE_KEY) media=$(MEDIA_NAME) kernel=$(KERNEL_PUB)'
SHOW="--eval=kk-show: ; @echo $K"
tmake mt.log -n RELEASE_KEY=test "$SHOW" kk-show media
grep -qx "echo key=test media=test kernel=$TPUB" "$W/mt.log" &&
    pass "make -n RELEASE_KEY=test media makes TEST media" ||
    { head -5 "$W/mt.log"; fail "make -n RELEASE_KEY=test media: not TEST"; }
for g in check-appliance install-proof; do
	tmake p-$g.log -n "$SHOW" kk-show $g
	grep -qx "echo key=test media=test kernel=$TPUB" "$W/p-$g.log" &&
	    pass "make -n $g makes TEST media, the TEST kernel key's" ||
	    { head -5 "$W/p-$g.log"; fail "make -n $g: not TEST media"; }
done

tally_done
