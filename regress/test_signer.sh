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
# The signer (doc/building.md, "A signer"): release/signer.sh as
# SCROTWMOS_SIGNER, through the top Makefile's sign_signify and
# sign_image, made with --eval on scratch files.  Signed by it, checked
# here: a kernel's signify signature, the media's embedded one, a dom0
# kernel and an installer kernel (swmtool release verify, swmtool-test
# pinning the TEST keys).  A signer that signs with another key, another
# kernel or another version is refused, nothing left.  signer.sh refuses
# a request it does not take, from its arguments or a forced command's:
# the installer key's signify but -e, or of an SWMR digest's 64 bytes,
# and more than SIGNER_MAX bytes.  SCROTWMOS_SIGNER with the TEST keys:
# a signing refused; a make that signs nothing goes on.
#
# usage: sh test_signer.sh [swmtool-test]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="${1:-$ROOT/build/regress/swmtool-test}"
KEYS="$ROOT/regress/signify"
SIGNER_SH="$ROOT/release/signer.sh"

. "$ROOT/regress/tally.sh"
PLAN=18

command -v signify >/dev/null || skip "no signify"
[ -x "$SWMTOOL" ] || skip "no swmtool-test (make -C regress swmtool-test)"

W=$(mktemp -d "${TMPDIR:-/tmp}/signer.XXXXXX")
[ -n "$W" ] && [ -d "$W" ] || exit 1
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

# The signer's keys: the TEST keys, which swmtool-test pins, by the names
# signer.sh takes; a kernel key made here.
S=$W/keys
mkdir -p $S
for k in release installer; do
	cp $KEYS/test-$k.sec $S/$k.sec
	cp $KEYS/test-$k.pub $S/$k.pub
done
signify -G -n -p $S/kernel.pub -s $S/kernel.sec || exit 1
# The build's key directory: the public halves alone.
D=$W/dir
mkdir -p $D
cp $S/release.pub $S/installer.pub $S/kernel.pub $D/
export SIGNER_KEYS=$S SIGNER_SWMTOOL=$SWMTOOL
i=0
while [ $i -lt 4099 ]; do printf '%c' "$(( i % 10 ))"; i=$((i + 1)); done \
    > $W/kernel
echo message > $W/msg
# The media's list, as MEDIA_SIG sends it: longer than an SWMR digest.
printf 'SHA256 (install-media.img) = %064d\nSHA256 (install-media.img.manifest) = %064d\n' \
    0 1 > $W/list

# make the line $1 (a recipe) with SCROTWMOS_SIGNER $2; make's arguments
# after.  A make of its own: none of the calling make's flags.
mk() {
	_r=$1 _s=$2; shift 2
	env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s -C "$ROOT" \
	    RELEASE_KEY=$D SCROTWMOS_SIGNER="$_s" --eval "t: ; $_r" "$@" t 2>&1
}
SIG="sh $SIGNER_SH"

out=$(mk "\$(call sign_signify,kernel,,$W/msg,$W/msg.sig)" "$SIG")
if [ $? -eq 0 ] && signify -Vq -p $S/kernel.pub -m $W/msg -x $W/msg.sig
then
	pass "signify kernel: signed by the signer, it verifies"
else
	fail "signify kernel: signed by the signer, it verifies: $out"
fi
out=$(mk "\$(call sign_signify,installer,,$W/list,$W/emb.sig,-e)" "$SIG")
if [ $? -eq 0 ] &&
    signify -Vq -e -p $S/installer.pub -m $W/emb.out -x $W/emb.sig &&
    cmp -s $W/emb.out $W/list; then
	pass "signify installer -e: embedded, the message in it"
else
	fail "signify installer -e: embedded, the message in it: $out"
fi
out=$(mk "\$(call sign_image,r,7,1700000000,$W/kernel,$W/dom0,,,$SWMTOOL)" \
    "$SIG")
if [ $? -eq 0 ] && [ -s $W/dom0 ] && [ ! -e $W/dom0.signer ] &&
    "$SWMTOOL" release verify -r -v 7 -d 1700000000 -m $W/kernel $W/dom0
then
	pass "image r: a dom0 kernel signed by the signer, verified"
else
	fail "image r: a dom0 kernel signed by the signer, verified: $out"
fi
out=$(mk "\$(call sign_image,i,1,0,$W/kernel,$W/inst,,,$SWMTOOL)" "$SIG")
if [ $? -eq 0 ] && [ -s $W/inst ]; then
	pass "image i: an installer kernel signed by the signer"
else
	fail "image i: an installer kernel signed by the signer: $out"
fi

# A signer that is not honest: its own keys, or another kernel.
cat > $W/other.sh <<EOF
#!/bin/sh
SIGNER_KEYS=$W/okeys exec sh $SIGNER_SH "\$@"
EOF
mkdir -p $W/okeys
for k in kernel installer; do
	signify -G -n -p $W/okeys/$k.pub -s $W/okeys/$k.sec || exit 1
done
out=$(mk "\$(call ksign,$W/msg,$W/bad.sig)" "sh $W/other.sh")
if [ $? -ne 0 ] && [ ! -e $W/bad.sig ] && [ ! -e $W/bad.sig.new ] &&
    printf '%s' "$out" | grep -q "signer's kernel key is not"; then
	pass "ksign: a signer's signature by another key: refused, none left"
else
	fail "ksign: a signer's signature by another key: refused: $out"
fi
cat > $W/swap.sh <<EOF
#!/bin/sh
# Signs a kernel of its own, not the one it was sent.
cat > /dev/null
printf x | cat - $W/kernel | SIGNER_KEYS=$S sh $SIGNER_SH "\$@"
EOF
out=$(mk "\$(call sign_image,r,7,1700000000,$W/kernel,$W/swap,,,$SWMTOOL)" \
    "sh $W/swap.sh")
if [ $? -ne 0 ] && [ ! -e $W/swap ] && [ ! -e $W/swap.signer ] &&
    printf '%s' "$out" | grep -q "another image"; then
	pass "a signer that signs another kernel: refused, nothing left"
else
	fail "a signer that signs another kernel: refused, nothing left: $out"
fi
cat > $W/ver.sh <<EOF
#!/bin/sh
# Signs the kernel it was sent, at a version of its own.
SIGNER_KEYS=$S exec sh $SIGNER_SH image "\$2" 9 "\$4"
EOF
out=$(mk "\$(call sign_image,r,8,1700000000,$W/kernel,$W/ver,,,$SWMTOOL)" \
    "sh $W/ver.sh")
if [ $? -ne 0 ] && [ ! -e $W/ver ] && [ ! -e $W/ver.signer ] &&
    printf '%s' "$out" | grep -q "does not verify"; then
	pass "a signer that signs another version: refused, nothing left"
else
	fail "a signer that signs another version: refused, nothing left: $out"
fi
cat > $W/fail.sh <<'EOF'
#!/bin/sh
cat > /dev/null
echo half
exit 1
EOF
out=$(mk "\$(call sign_signify,kernel,,$W/msg,$W/half.sig)" "sh $W/fail.sh")
if [ $? -ne 0 ] && [ ! -e $W/half.sig ]; then
	pass "a signer that fails: no signature left"
else
	fail "a signer that fails: no signature left: $out"
fi

# signer.sh's refusals, exit 2, nothing on stdout: of the request $2...,
# its stdin $IN (the message unless set).
srefused() {
	_w=$1; shift
	_o=$(sh $SIGNER_SH "$@" < "${IN:-$W/msg}" 2>/dev/null)
	_rc=$?
	if [ $_rc -eq 2 ] && [ -z "$_o" ]; then
		pass "signer.sh: $_w: refused (exit 2)"
	else
		fail "signer.sh: $_w: exit $_rc"
	fi
}
srefused "no such request" shell
srefused "signify with the release key" signify release
srefused "image of no kind" image x 1 0
srefused "a version not a number" image r '1;id' 0
srefused "the installer key's signify, not -e" signify installer
head -c 64 $W/kernel > $W/digest
IN=$W/digest srefused "the installer key's signify of 64 bytes (an SWMR digest)" \
    signify installer -e
IN=$W/kernel SIGNER_MAX=100 srefused "more than SIGNER_MAX bytes" \
    image r 7 1700000000
_o=$(SSH_ORIGINAL_COMMAND='signify kernel' sh $SIGNER_SH < $W/msg \
    2>/dev/null) && printf '%s\n' "$_o" > $W/fc.sig &&
    signify -Vq -p $S/kernel.pub -m $W/msg -x $W/fc.sig
if [ $? -eq 0 ]; then
	pass "signer.sh: a forced command's request, signed"
else
	fail "signer.sh: a forced command's request, signed"
fi

out=$(mk "\$(call sign_signify,kernel,,$W/msg,$W/t.sig)" "$SIG" \
    RELEASE_KEY=test)
if [ $? -ne 0 ] && [ ! -e $W/t.sig ] &&
    printf '%s' "$out" | grep -q "not the TEST keys"; then
	pass "SCROTWMOS_SIGNER with the TEST keys: a signing refused"
else
	fail "SCROTWMOS_SIGNER with the TEST keys: a signing refused: $out"
fi
out=$(mk "@:" "$SIG" RELEASE_KEY=test)
if [ $? -eq 0 ]; then
	pass "SCROTWMOS_SIGNER with the TEST keys: a make that signs nothing"
else
	fail "SCROTWMOS_SIGNER with the TEST keys: a make that signs nothing: $out"
fi

tally_done
