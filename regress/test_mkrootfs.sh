#!/bin/sh
# The mkrootfs helpers, unit-tested without a network or root.
#
# The one that matters is the leak: a fedora tree ships /etc files as
# symlinks to ABSOLUTE paths (nsswitch.conf -> /etc/authselect/...), so
# a config writer that follows the link writes into the HOST's /etc, as
# root, at build time.  This plants such symlinks -- pointed at a canary
# that stands in for the host -- and proves write_base_config never
# touches it.  The registry parse and the layer digest check are unit-
# tested too, from fixtures; the live pull is the container e2e's job.
#
# usage: sh test_mkrootfs.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MK="$ROOT/scripts/mkrootfs.sh"

. "$ROOT/regress/tally.sh"
PLAN=9

WORK=$(mktemp -d "${TMPDIR:-/tmp}/mkrootfs.XXXXXX")
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# Source mkrootfs for its functions only: MKROOTFS_SOURCE_ONLY stops it
# before any build side effect, and it runs no root check in that mode.
set -- -f fedora "$WORK/fake"
MKROOTFS_SOURCE_ONLY=1 . "$MK"
# Sourcing set -e and installed mkrootfs's own EXIT trap; take ours back
# and control our own assertions.
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
set +e

# A 64-hex sha256 body, without relying on seq(1).
h64() { _i=0; _s=; while [ "$_i" -lt 64 ]; do _s="$_s$1"; _i=$((_i + 1)); done; printf %s "$_s"; }
ARM="sha256:$(h64 1)"
AMD="sha256:$(h64 2)"
CFG="sha256:$(h64 3)"
LAY="sha256:$(h64 4)"

FILES="nsswitch.conf hosts hostname resolv.conf passwd group shadow"

# ── The leak: writers never follow a symlink out of the tree ────────
TREE="$WORK/tree"
HOST="$WORK/hostetc"		# stands in for the host's /etc
mkdir -p "$TREE/etc" "$HOST"
for _f in $FILES; do
	echo "CANARY-$_f" > "$HOST/$_f"
	ln -s "$HOST/$_f" "$TREE/etc/$_f"	# absolute symlink, out of tree
done

TARGET="$TREE"
write_base_config > /dev/null 2>&1

_escaped=0
for _f in $FILES; do
	if [ "$(cat "$HOST/$_f")" != "CANARY-$_f" ]; then
		echo "    ESCAPE: the host's $_f was overwritten"
		_escaped=1
	fi
done
if [ "$_escaped" -eq 0 ]; then
	pass "write_base_config never writes through a symlink out of the tree"
else
	fail "write_base_config escaped the tree"
fi

# The always-written targets are now real files, not the symlinks.
_real=1
for _f in nsswitch.conf hosts hostname passwd group shadow; do
	[ -L "$TREE/etc/$_f" ] && { echo "    still a symlink: $_f"; _real=0; }
	[ -f "$TREE/etc/$_f" ] || { echo "    missing: $_f"; _real=0; }
done
if [ "$_real" -eq 1 ]; then
	pass "the writers replaced the symlinks with real files"
else
	fail "a writer left a symlink or wrote nothing"
fi

# ── Content: a fresh tree gets the base identity ────────────────────
FRESHTREE="$WORK/fresh"
mkdir -p "$FRESHTREE/etc"
TARGET="$FRESHTREE"
write_base_config > /dev/null 2>&1
if grep -q '^root:' "$FRESHTREE/etc/passwd" &&
    grep -q '^nobody:' "$FRESHTREE/etc/passwd" &&
    ! grep -q '^ws0:' "$FRESHTREE/etc/passwd" &&
    grep -q 'localhost' "$FRESHTREE/etc/hosts" &&
    grep -q 'files' "$FRESHTREE/etc/nsswitch.conf" &&
    [ "$(cat "$FRESHTREE/etc/hostname")" = scrotwmos ]; then
	pass "a fresh tree gets root+nobody, hosts, nsswitch and hostname"
else
	fail "the base identity files are wrong on a fresh tree"
fi

# ── The registry index: pick this arch's manifest ──────────────────
# Pretty-printed, as registry.fedoraproject.org actually serves it (the
# parser tokenizes on whitespace -- see the note on fedora_arch_manifest).
cat > "$WORK/index.json" <<EOF
{
    "schemaVersion": 2,
    "mediaType": "application/vnd.oci.image.index.v1+json",
    "manifests": [
        {
            "mediaType": "application/vnd.oci.image.manifest.v1+json",
            "digest": "$ARM",
            "size": 572,
            "platform": {
                "architecture": "arm64",
                "os": "linux"
            }
        },
        {
            "mediaType": "application/vnd.oci.image.manifest.v1+json",
            "digest": "$AMD",
            "size": 572,
            "platform": {
                "architecture": "amd64",
                "os": "linux"
            }
        }
    ]
}
EOF
FEDORA_ARCH=amd64
if [ "$(fedora_arch_manifest "$WORK/index.json")" = "$AMD" ]; then
	pass "fedora_arch_manifest picks the amd64 digest"
else
	fail "fedora_arch_manifest did not pick amd64"
fi
FEDORA_ARCH=arm64
if [ "$(fedora_arch_manifest "$WORK/index.json")" = "$ARM" ]; then
	pass "fedora_arch_manifest picks the arm64 digest"
else
	fail "fedora_arch_manifest did not pick arm64"
fi

# ── The manifest: layer digests, never the config blob ─────────────
cat > "$WORK/manifest.json" <<EOF
{"config":{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"$CFG","size":820},"layers":[{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"$LAY","size":123}]}
EOF
_out=$(fedora_layer_digests "$WORK/manifest.json")
if [ "$_out" = "$LAY" ]; then
	pass "fedora_layer_digests returns the layer digest"
else
	fail "fedora_layer_digests returned '$_out', want $LAY"
fi
if echo "$_out" | grep -q "$CFG"; then
	fail "fedora_layer_digests leaked the config blob digest"
else
	pass "fedora_layer_digests excludes the config blob"
fi

# ── The blob digest check ──────────────────────────────────────────
printf 'hello scrotwmos' > "$WORK/blob"
_sum=$(sha256sum "$WORK/blob" | cut -d' ' -f1)
if blob_matches "$WORK/blob" "sha256:$_sum"; then
	pass "blob_matches accepts the named digest"
else
	fail "blob_matches rejected the correct digest"
fi
if blob_matches "$WORK/blob" "sha256:$(h64 0)"; then
	fail "blob_matches accepted a wrong digest"
else
	pass "blob_matches rejects a wrong digest"
fi

tally_done
