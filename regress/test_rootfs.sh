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

# make rootfs (mk/rootfs.mk), its steps run as targets, without a
# network or root: ROOTFS_SUDO is empty and each root is a fixture.
#
# The leak first: a fedora tree ships /etc files as symlinks to ABSOLUTE
# paths (nsswitch.conf -> /etc/authselect/...), so a writer that follows
# the link writes the HOST's /etc, as root.  The etc step is run on such
# symlinks, pointed at a canary that stands in for the host.  Then the
# fedora pull, whole, from a registry of files: the arch's manifest, the
# layers in order, a layer whose digest is not its name refused, and a
# pull that fails at its second layer continued, not begun again.  The
# refusals last.  The live pull is the container e2e's.
#
# usage: sh test_rootfs.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MK="$ROOT/mk/rootfs.mk"

# make test passes ROOTFS= to regress: a make sets a command-line
# variable in its children's environment and in MAKEFLAGS after "-- ".
# This file's makes take only the words it gives them; the parent's
# flags (its -j, its jobserver) stand.
unset ROOTFS
MAKEFLAGS=${MAKEFLAGS:+${MAKEFLAGS%%-- *}}

. "$ROOT/regress/tally.sh"
PLAN=21

WORK=$(mktemp -d "${TMPDIR:-/tmp}/rootfs.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM HUP

# rfs <root> <stamps> [make args...]: make rootfs.mk's targets as this
# user, on the fixture root.
rfs() {
	_r=$1 _s=$2
	shift 2
	make -s --no-print-directory -f "$MK" ROOTFS="$_r" ROOTFS_STAMPS="$_s" \
	    ROOTFS_SUDO= "$@"
}

# --- the etc step ------------------------------------------------------------

FILES="nsswitch.conf hosts hostname resolv.conf passwd group shadow"
TREE="$WORK/tree"
HOST="$WORK/hostetc"		# stands in for the host's /etc
S="$WORK/s-tree"
mkdir -p "$TREE/etc" "$HOST" "$S"
for _f in $FILES; do
	echo "CANARY-$_f" > "$HOST/$_f"
	ln -s "$HOST/$_f" "$TREE/etc/$_f"	# absolute symlink, out of tree
done
# Only the etc step: what it follows from is taken as made (-o).
rfs "$TREE" "$S" -o "$S/nvidia" -o "$S/locale.list" "$S/etc" \
    > "$WORK/etc.out" 2>&1
_rc=$?

_escaped=0
for _f in $FILES; do
	if [ "$(cat "$HOST/$_f")" != "CANARY-$_f" ]; then
		echo "    ESCAPE: the host's $_f was overwritten"
		_escaped=1
	fi
done
if [ "$_rc" -eq 0 ] && [ "$_escaped" -eq 0 ]; then
	pass "the etc step never writes through a symlink out of the tree"
else
	sed 's/^/    /' "$WORK/etc.out"
	fail "the etc step escaped the tree, or failed (exit $_rc)"
fi

_real=1
for _f in nsswitch.conf hosts hostname passwd group shadow; do
	[ -L "$TREE/etc/$_f" ] && { echo "    still a symlink: $_f"; _real=0; }
	[ -f "$TREE/etc/$_f" ] || { echo "    missing: $_f"; _real=0; }
	grep -q CANARY "$TREE/etc/$_f" 2>/dev/null &&
	    { echo "    read through the symlink: $_f"; _real=0; }
done
if [ "$_real" -eq 1 ]; then
	pass "the symlinks became real files, none read through"
else
	fail "a writer left a symlink, wrote nothing, or read the host's file"
fi

FRESH="$WORK/fresh"
S="$WORK/s-fresh"
mkdir -p "$FRESH/etc" "$S"
printf '%s\n' 'root:x:0:0:root:/root:/bin/sh' 'ws3:x:500003:500003::/:/bin/sh' \
    'nobody:x:65534:65534:nobody:/var/empty:/sbin/nologin' > "$FRESH/etc/passwd"
rfs "$FRESH" "$S" -o "$S/nvidia" -o "$S/locale.list" "$S/etc" \
    > /dev/null 2>&1
if grep -q '^root:' "$FRESH/etc/passwd" &&
    grep -q '^nobody:' "$FRESH/etc/passwd" &&
    ! grep -q '^ws3:' "$FRESH/etc/passwd" &&
    grep -q '^root:' "$FRESH/etc/group" &&
    grep -q 'localhost' "$FRESH/etc/hosts" &&
    grep -q '^hosts: *files dns' "$FRESH/etc/nsswitch.conf" &&
    grep -qx 'LANG=en_US.UTF-8' "$FRESH/etc/locale.conf" &&
    [ "$(cat "$FRESH/etc/hostname")" = scrotwmos ] && [ -f "$S/etc" ]; then
	pass "a tree gets root and nobody, ws* gone, hosts, nsswitch, locale, hostname"
else
	fail "the base /etc is wrong, or the step left no stamp"
fi

# --- the essentials, answer.c's list -----------------------------------------

cat > "$WORK/answer.c" <<'EOF'
static const char *other[] = { "not-this", NULL };
const char *const	answer_essentials[] = {
	/* a shell, "quoted words" in a comment */
	"bash", "foot",
	/*
	 * "more words"
	 */
	"zstd",
	NULL
};
const char *const	after[] = { "nor-this", NULL };
EOF
S="$WORK/s-ess"
rfs "$WORK/ess" "$S" ROOTFS_ESSENTIALS_C="$WORK/answer.c" "$S/essentials" \
    > /dev/null 2>&1
if [ "$(tr '\n' ' ' < "$S/essentials" 2>/dev/null)" = "bash foot zstd " ]; then
	pass "the essentials are answer_essentials' names, no comment's, no other list's"
else
	fail "the essentials read: $(tr '\n' ' ' < "$S/essentials" 2>/dev/null)"
fi
printf 'int x;\n' > "$WORK/none.c"
if ! rfs "$WORK/ess" "$WORK/s-ess2" ROOTFS_ESSENTIALS_C="$WORK/none.c" \
    "$WORK/s-ess2/essentials" > /dev/null 2>&1 &&
    [ ! -e "$WORK/s-ess2/essentials" ]; then
	pass "a file with no answer_essentials is refused, no list left"
else
	fail "an empty essentials list was taken"
fi

# --- the fedora pull, from a registry of files -------------------------------

REG="$WORK/reg"
B="$REG/v2/fedora"
mkdir -p "$B/manifests" "$B/blobs" "$WORK/l1/etc" "$WORK/l2/usr/bin"
sha() { sha256sum < "$1" | cut -c1-64; }
echo one > "$WORK/l1/etc/os-release"
echo two > "$WORK/l2/usr/bin/tool"
tar -C "$WORK/l1" -czf "$WORK/l1.tgz" etc
tar -C "$WORK/l2" -czf "$WORK/l2.tgz" usr
L1=$(sha "$WORK/l1.tgz")
L2=$(sha "$WORK/l2.tgz")
CFG=$(printf '%064d' 3)
cp "$WORK/l1.tgz" "$B/blobs/sha256:$L1"
cat > "$WORK/manifest.json" <<EOF
{"config":{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"sha256:$CFG","size":820},"layers":[{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"sha256:$L1","size":1},{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"sha256:$L2","size":1}]}
EOF
MD=$(sha "$WORK/manifest.json")
cp "$WORK/manifest.json" "$B/manifests/sha256:$MD"
ARM=$(printf '%064d' 1)
cat > "$B/manifests/latest" <<EOF
{
    "schemaVersion": 2,
    "manifests": [
        {
            "digest": "sha256:$ARM",
            "platform": { "architecture": "arm64", "os": "linux" }
        },
        {
            "digest": "sha256:$MD",
            "platform": { "architecture": "amd64", "os": "linux" }
        }
    ]
}
EOF
FED="$WORK/fedora"
S="$WORK/s-fedora"
F="$S/fedora"
fed() { rfs "$FED" "$S" ROOTFS_FLAVOR=fedora FEDORA_REGISTRY="file://$REG" "$@"; }

fed FEDORA_ARCH=arm64 "$F/arch" > /dev/null 2>&1
if [ "$(cat "$F/arch" 2>/dev/null)" = "sha256:$ARM" ]; then
	pass "the index gives arm64 its digest"
else
	fail "arm64's digest is not the index's"
fi
rm -f "$F/arch"
fed "$F/arch" > /dev/null 2>&1
if [ "$(cat "$F/arch" 2>/dev/null)" = "sha256:$MD" ]; then
	pass "the index gives amd64 its digest"
else
	fail "amd64's digest is not the index's"
fi

# The second layer's blob is not served yet: the pull stops there.
fed "$S/base" > "$WORK/fed1.out" 2>&1
_rc=$?
if [ "$_rc" -ne 0 ] && [ -f "$F/x-$L1" ] && [ ! -e "$F/x-$L2" ] &&
    [ -f "$FED/etc/os-release" ] && [ ! -e "$S/base" ]; then
	pass "a missing layer stops the pull after the first, no base stamp"
else
	sed 's/^/    /' "$WORK/fed1.out"
	fail "the pull with a missing layer (exit $_rc)"
fi
if grep -q "$L1" "$F/layers.mk" && grep -q "$L2" "$F/layers.mk" &&
    ! grep -q "$CFG" "$F/layers.mk"; then
	pass "the layers are the manifest's two, not its config"
else
	fail "layers.mk is not the manifest's layers"
fi

# A blob whose digest is not its name is refused, and leaves nothing.
echo forged > "$B/blobs/sha256:$L2"
fed "$S/base" > "$WORK/fed2.out" 2>&1
_rc=$?
if [ "$_rc" -ne 0 ] && grep -q "digest mismatch for sha256:$L2" \
    "$WORK/fed2.out" && [ ! -e "$F/blob-$L2" ] && [ ! -e "$F/x-$L2" ]; then
	pass "a layer that is not its digest is refused, nothing left of it"
else
	sed 's/^/    /' "$WORK/fed2.out"
	fail "a forged layer was taken (exit $_rc)"
fi

# Served: the pull continues at the second layer.  The first is not
# extracted again (its stamp's time stands), and its blob is not fetched
# again (it is gone from the registry).
cp "$WORK/l2.tgz" "$B/blobs/sha256:$L2"
rm "$B/blobs/sha256:$L1"
_t=$(stat -c %y "$F/x-$L1")
fed "$S/base" > "$WORK/fed3.out" 2>&1
_rc=$?
if [ "$_rc" -eq 0 ] && [ -f "$S/base" ] && [ -f "$FED/usr/bin/tool" ] &&
    [ "$(stat -c %y "$F/x-$L1")" = "$_t" ]; then
	pass "run again, the pull continues at the second layer, not the first"
else
	sed 's/^/    /' "$WORK/fed3.out"
	fail "the rerun did not continue (exit $_rc)"
fi
if [ ! -e "$F/blob-$L1" ] && [ ! -e "$F/blob-$L2" ]; then
	pass "the layers' blobs are gone after their extract"
else
	fail "a layer blob stayed in the stamps"
fi
# Made, run again with the registry empty: nothing fetched, nothing
# extracted, no stamp remade.
rm -rf "$REG"
_t=$(stat -c %y "$F/x-$L2" "$S/base")
fed "$S/base" > "$WORK/fed4.out" 2>&1
_rc=$?
if [ "$_rc" -eq 0 ] && [ "$(stat -c %y "$F/x-$L2" "$S/base")" = "$_t" ]; then
	pass "made, run again, it fetches and extracts nothing"
else
	sed 's/^/    /' "$WORK/fed4.out"
	fail "made, the rerun did work again (exit $_rc)"
fi

# --- refusals ----------------------------------------------------------------

for _sys in /etc / /tmp/../etc /usr/; do
	if rfs "$_sys" "$WORK/s-sys" "$WORK/s-sys/flavor" > /dev/null 2>&1; then
		_bad=$_sys
	fi
done
if [ -z "${_bad:-}" ]; then
	pass "a system directory is refused, however it is spelled"
else
	fail "$_bad was taken as a root"
fi

NOT="$WORK/notroot"
mkdir -p "$NOT"
echo data > "$NOT/keep"
if ! rfs "$NOT" "$WORK/s-not" "$WORK/s-not/flavor" > "$WORK/not.out" 2>&1 &&
    grep -q 'holds files and is not a root' "$WORK/not.out" &&
    [ -f "$NOT/keep" ]; then
	pass "a directory that holds files and is not a root is refused"
else
	fail "a directory of files was taken as a root"
fi

if ! rfs "$FED" "$S" ROOTFS_FLAVOR=void "$S/flavor" > "$WORK/fl.out" 2>&1 &&
    grep -q 'is a fedora root, not void' "$WORK/fl.out"; then
	pass "a root keeps its flavor"
else
	fail "a fedora root was taken as void"
fi

if ! make -s -f "$MK" > "$WORK/none.out" 2>&1 &&
    grep -q 'no ROOTFS' "$WORK/none.out"; then
	pass "no ROOTFS is an error"
else
	fail "make rootfs ran with no ROOTFS"
fi

if ! rfs "$FED" "$S" ROOTFS_FLAVOR=arch "$S/flavor" > /dev/null 2>&1; then
	pass "an unknown flavor is an error"
else
	fail "ROOTFS_FLAVOR=arch was taken"
fi

# --- the session daemon, ROOTFS_AGENT ----------------------------------------

# Only the agent step: the root taken as verified (-o).  A static ELF
# lands at 0755 and a second run makes nothing; a dynamic ELF, a script
# and a name that is not a plain path are refused, nothing installed.
AG="$WORK/ag"
S="$WORK/s-ag"
mkdir -p "$AG/opt/scrotwmd" "$S"
printf 'void _start(void) { for (;;) ; }\n' > "$WORK/s.c"
printf 'int main(void) { return 0; }\n' > "$WORK/d.c"
printf '#!/bin/sh\n' > "$WORK/agent.sh"
chmod 0755 "$WORK/agent.sh"
agent() {
	rfs "$AG" "$S" -o "$S/verified" ROOTFS_AGENT="$1" "$S/agent" \
	    > "$WORK/ag.out" 2>&1
}
if ! cc -static -nostdlib -o "$WORK/static" "$WORK/s.c" 2> /dev/null ||
    ! cc -o "$WORK/dynamic" "$WORK/d.c" 2> /dev/null; then
	skip_note "no static and dynamic ELF fixtures (cc)" 3
else
	if agent "$WORK/static" &&
	    cmp -s "$WORK/static" "$AG/opt/scrotwmd/scrotwmd" &&
	    [ "$(stat -c %a "$AG/opt/scrotwmd/scrotwmd")" = 755 ] &&
	    _t=$(stat -c %Y "$S/agent") && sleep 1 &&
	    agent "$WORK/static" && [ "$(stat -c %Y "$S/agent")" = "$_t" ]
	then
		pass "a static agent lands at /opt/scrotwmd 0755, once"
	else
		sed 's/^/    /' "$WORK/ag.out"
		fail "the static agent did not land, or was installed again"
	fi
	rm -f "$S/agent" "$AG/opt/scrotwmd/scrotwmd"
	if ! agent "$WORK/dynamic" &&
	    grep -q 'not an executable static ELF' "$WORK/ag.out" &&
	    ! agent "$WORK/agent.sh" &&
	    grep -q 'not an executable static ELF' "$WORK/ag.out" &&
	    [ ! -e "$AG/opt/scrotwmd/scrotwmd" ] && [ ! -e "$S/agent" ]; then
		pass "a dynamic ELF and a script are refused as the agent"
	else
		sed 's/^/    /' "$WORK/ag.out"
		fail "a dynamic ELF or a script was taken as the agent"
	fi
	if ! agent "$WORK/x y" && grep -q 'not a plain path' "$WORK/ag.out" &&
	    ! agent "$WORK/none" && grep -q 'no agent at' "$WORK/ag.out"; then
		pass "an agent name not a plain path, or no file, is refused"
	else
		sed 's/^/    /' "$WORK/ag.out"
		fail "a bad agent name was taken"
	fi
fi

tally_done
