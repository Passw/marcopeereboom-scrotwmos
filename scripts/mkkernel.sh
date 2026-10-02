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
# mkkernel.sh -- build and sign a kernel flavor.
#
# Source version and hash are pinned in kernel/upstream.  The result
# is one monolithic Image with its flavor's initramfs embedded, a
# signify signature, and a signed index that keeps every prior entry so
# rollback is always one entry away.
#
# Usage:
#     ./mkkernel.sh [-f flavor]
#
# Flavors:
#     guest-std   a guest's: the smoke initramfs, the static agent as
#                 /init (the default)
#     host        the dom0's: the scrotwmos package's tree, swm-wl as /init
#     installer   the install media: the host config and
#                 kernel/installer.fragment, the live installer's tree
#                 (INSTALLER_ROOT) as the initramfs
#     netvm       the net VM's: the guest-std config and
#                 kernel/netvm.fragment (802.1Q, no IPv6), guest-std's
#                 initramfs
#
# Environment:
#     SCROTWMOS_KEYDIR  signify key directory
#                       (default: ~/.scrotwmos/signify)
#     INSTALLER_ROOT    the installer flavor's tree, with an executable
#                       /init (mk-install-media.sh); required for it
#

set -e
umask 022

die() {
	echo "mkkernel: $*" >&2
	exit 1
}

FLAVOR=guest-std
while getopts f: ch; do
	case "$ch" in
	f)	FLAVOR="$OPTARG" ;;
	*)	die "usage: mkkernel.sh [-f flavor]" ;;
	esac
done

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILDDIR:-$ROOT/build}"
case "$BUILD" in /*) ;; *) BUILD="$ROOT/$BUILD" ;; esac
KDIR="$ROOT/kernel"
#
# The fragment to build against.  KERNEL_FRAGMENT points it elsewhere
# so a suite can check drift against a copy of its own instead of
# editing the one in the tree, which two runs at once would race and
# a killed run would leave behind.
#
# A flavor may lie over another: the base flavor's config and fragments,
# then kernel/<flavor>.fragment, merged last, which wins what it states.
# The installer is the host kernel with its own console, command line and
# initramfs; the net VM is guest-std with 802.1Q (and without IPv6).
case "$FLAVOR" in
installer)	CFGFLAVOR=host ;;
netvm)		CFGFLAVOR=guest-std ;;
*)		CFGFLAVOR=$FLAVOR ;;
esac
FRAGMENT="${KERNEL_FRAGMENT:-$KDIR/$CFGFLAVOR.fragment}"
OUT="$BUILD/kernel"
KEYDIR="${SCROTWMOS_KEYDIR:-$HOME/.scrotwmos/signify}"
ARCH="$(uname -m)"

case "$ARCH" in
aarch64)	KARCH=arm64; KIMAGE=Image ;;
x86_64)		KARCH=x86_64; KIMAGE=bzImage ;;
*)		die "unsupported arch: $ARCH" ;;
esac

[ -f "$FRAGMENT" ] || die "no fragment at $FRAGMENT"
#
# A symbol that exists on one arch only (a CPU's crypto or KVM backend)
# goes in kernel/<flavor>.fragment.<arch>, the per-arch half of the
# flavor.  It is merged after the shared fragment and read back by the
# same check, so a line that did not take still stops the build.
#
ARCHFRAG="$KDIR/$CFGFLAVOR.fragment.$ARCH"
[ -f "$ARCHFRAG" ] || ARCHFRAG=
# The overlay's own lines, merged last and checked the same way.
OVERLAY=
[ "$FLAVOR" = "$CFGFLAVOR" ] || OVERLAY="$KDIR/$FLAVOR.fragment"
[ -z "$OVERLAY" ] || [ -f "$OVERLAY" ] || die "no overlay at $OVERLAY"
read -r VER SHA < "$KDIR/upstream" || die "cannot read kernel/upstream"
[ -n "$VER" ] && [ -n "$SHA" ] || die "kernel/upstream malformed"

mkdir -p "$OUT/dl"

# --- fetch, pin-verified ---------------------------------------------------

TARBALL="$OUT/dl/linux-$VER.tar.xz"
if [ ! -f "$TARBALL" ]; then
	MAJOR="${VER%%.*}"
	echo "mkkernel: fetching linux-$VER"
	# An HTTP error fails, and a stalled fetch ends; what a failed fetch
	# left is removed, or the next run would hash it again.
	curl -fsSL --proto '=https' --max-time 1800 -o "$TARBALL" \
	    "https://cdn.kernel.org/pub/linux/kernel/v${MAJOR}.x/linux-$VER.tar.xz" ||
	    { rm -f "$TARBALL"; die "fetching linux-$VER failed"; }
fi
GOT=$(sha256sum "$TARBALL" | cut -d' ' -f1)
[ "$GOT" = "$SHA" ] ||
    { rm -f "$TARBALL"; die "linux-$VER.tar.xz hash mismatch: $GOT"; }

SRC="$OUT/linux-$VER"
if [ ! -d "$SRC" ]; then
	echo "mkkernel: extracting"
	tar -C "$OUT" -xf "$TARBALL"
fi

# --- initramfs -------------------------------------------------------------

if [ "$FLAVOR" = host ]; then
	# dom0 OS-initramfs (initramfs-as-OS): the self-contained scrotwmos
	# package -- the fully-static swm-wl + the bar font, NO deps -- extracted
	# as the root.  swm-wl is /init (PID 1).  No root needed (the package has
	# no triggers); the build user extracts it and the uid map below squashes
	# the tree to 0 in the cpio.
	PKG=$(ls "$BUILD"/pkg/scrotwmos-*.x86_64-musl.xbps 2>/dev/null | head -1)
	[ -n "$PKG" ] || die "no scrotwmos package (make pkg)"
	# A package older than the compositor's sources would seal a stale dom0
	# and a test would prove old code.  Refuse, and name the rebuild.
	# The package carries swm-vmm and the guest-std and netvm blobs too,
	# so vmm/ and the blobs count.  (Not the index: a host build rewrites
	# it.)
	# The same inputs make pkg holds the binaries to (the Makefile's
	# DOM0_SRCS).
	_stale=$(cd "$ROOT" && find Makefile bin/swm-wl lib vmm -type f \( \
	    -name '*.[ch]' -o -name Makefile -o -name '*.xml' \
	    -o -name '*.data' -o -name '*.mk' \) -newer "$PKG" 2>/dev/null |
	    head -1)
	for _gf in guest-std netvm; do
		_gblob=$(awk -v f="$_gf" '$1 == f { print $4; exit }' \
		    "$OUT/index" 2>/dev/null)
		[ -n "$_stale" ] || [ -z "$_gblob" ] ||
		    ! [ "$OUT/$_gblob" -nt "$PKG" ] || _stale="$OUT/$_gblob"
	done
	[ -z "$_stale" ] || die "scrotwmos package is older than $_stale;" \
	    "rebuild: make pkg"
	DOM0ROOT="$OUT/dom0root"
	rm -rf "$DOM0ROOT"; mkdir -p "$DOM0ROOT"
	# The .xbps is a zstd+tar archive; take only its file tree (./usr ./etc),
	# not the xbps metadata plists.
	zstd -dcq "$PKG" | tar -C "$DOM0ROOT" -xf - ./usr ./etc ||
	    die "extracting $PKG failed"
	[ -x "$DOM0ROOT/usr/local/bin/swm-wl" ] || die "$PKG had no swm-wl"

	# The selected keyboard layout, compiled to a self-contained keymap that
	# swm-wl loads at boot -- so NO /usr/share/X11/xkb tree (~3MB) ships in the
	# image.  The installer passes the operator's choice (asked first); default
	# us.  mkkeymap links the host's libxkbcommon + reads the host's xkb data.
	_layout="${SWM_KEYMAP_LAYOUT:-us}"
	_mkkm="$OUT/mkkeymap"
	if [ ! -x "$_mkkm" ] || [ "$ROOT/regress/mkkeymap.c" -nt "$_mkkm" ]; then
		# shellcheck disable=SC2046
		cc -O2 -o "$_mkkm" "$ROOT/regress/mkkeymap.c" \
		    $(pkg-config --cflags --libs xkbcommon) ||
		    die "cannot build mkkeymap (host libxkbcommon needed)"
	fi
	install -d "$DOM0ROOT/etc/scrotwmos"
	"$_mkkm" "$_layout" > "$DOM0ROOT/etc/scrotwmos/keymap.xkb" ||
	    die "mkkeymap failed for layout '$_layout'"

	# No world is baked in: one image serves every world.  A world's
	# dom0.conf, dom0.fstab and /etc/hostname come from its sealed config,
	# which the stub serves as an initrd over these defaults
	# (keys_config_cpio); the package's dom0.conf is the default.
	# The resolver file, empty: the dom0's DHCP client (dom0_net = dhcp)
	# writes it in place, and a host-network container binds it read-only;
	# with no DHCP it stays empty, and the bind still finds its source.
	install -m 0644 /dev/null "$DOM0ROOT/etc/resolv.conf"

	# The identity privsep drops the compositor to, and the mount points
	# swm-wl's PID-1 bringup mounts onto.  /init is the static compositor.
	# kvm is the group PID 1 gives /dev/kvm, as udev would; a VM session's
	# VMM runs as its own uid and keeps only that group.
	printf 'root:x:0:0:root:/root:/bin/false\n_swm:x:989:989:scrotwm compositor:/home/_swm:/bin/false\n' > "$DOM0ROOT/etc/passwd"
	printf 'root:x:0:\n_swm:x:989:\nkvm:x:990:\n' > "$DOM0ROOT/etc/group"
	install -d -m 0700 "$DOM0ROOT/home/_swm"
	for _d in proc sys dev run tmp dev/pts dev/shm run/scrotwmos; do
		install -d "$DOM0ROOT/$_d"
	done
	ln -sf usr/local/bin/swm-wl "$DOM0ROOT/init"
	# Two programs and nothing else (dom0-payload.sh), on the tree as it
	# will be packed.
	. "$ROOT/scripts/appliance/dom0-payload.sh"
	if ! _why=$(dom0_payload_why "$DOM0ROOT" image); then
		die "the dom0 image may not hold it: $_why"
	fi
	# A dir source cannot carry a device node; a supplementary cpio-spec adds
	# the console the kernel opens for PID 1's stdio.
	printf 'nod /dev/console 0600 0 0 c 5 1\n' > "$OUT/dom0.devnodes"
	ISRC="$DOM0ROOT $OUT/dom0.devnodes"
	IUID=$(id -u); IGID=$(id -g)	# extracted as the build user; mapped to 0
elif [ "$FLAVOR" = installer ]; then
	# The install media: the live installer's tree (mk-install-media.sh,
	# owned by the build user, its /init the installer's) as the
	# initramfs -- one EFI PE that boots it on metal, no loader.
	[ -n "${INSTALLER_ROOT:-}" ] && [ -x "$INSTALLER_ROOT/init" ] ||
	    die "no installer tree (INSTALLER_ROOT, with /init)"
	printf 'nod /dev/console 0600 0 0 c 5 1\n' > "$OUT/installer.devnodes"
	ISRC="$INSTALLER_ROOT $OUT/installer.devnodes"
	IUID=$(id -u); IGID=$(id -g)	# the build user's tree; mapped to 0
else
	# smoke initramfs: the static agent (scrotwmd) as /init.
	AGENT="$BUILD/agent/scrotwmd"
	[ -x "$AGENT" ] || die "no agent at $AGENT (build with: make agent)"
	if readelf -l "$AGENT" | grep -q INTERP; then
		die "$AGENT is not static"
	fi
	# Copied only when it changed, mtime kept: an unchanged agent is an
	# unchanged initramfs, and the kernel's build sees nothing to redo.
	cmp -s "$AGENT" "$OUT/init" || cp -p "$AGENT" "$OUT/init"
	# Written through a temp and moved only when it changed, like the
	# agent above: the kernel names this file as a prerequisite of
	# initramfs_data.cpio, so rewriting it every run rebuilds the cpio,
	# relinks vmlinux and makes a new blob out of identical inputs.
	# The net VM's has swm-ntp too, static, which its PID 1 runs;
	# a list of its own, so guest-std's stays as it was.
	ILIST="$OUT/initramfs.list"
	[ "$FLAVOR" = netvm ] && ILIST="$OUT/initramfs-netvm.list"
	cat > "$ILIST.tmp" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /proc 0755 0 0
file /init $OUT/init 0755 0 0
EOF
	if [ "$FLAVOR" = netvm ]; then
		NTP="$BUILD/bin/swm-ntp/swm-ntp"
		[ -x "$NTP" ] || die "no swm-ntp at $NTP (build with: make swm-ntp)"
		if readelf -l "$NTP" | grep -q INTERP; then
			die "$NTP is not static"
		fi
		cmp -s "$NTP" "$OUT/swm-ntp" || cp -p "$NTP" "$OUT/swm-ntp"
		echo "file /swm-ntp $OUT/swm-ntp 0755 0 0" >> "$ILIST.tmp"
	fi
	cmp -s "$ILIST.tmp" "$ILIST" 2>/dev/null &&
	    rm -f "$ILIST.tmp" ||
	    mv "$ILIST.tmp" "$ILIST"
	ISRC="$ILIST"
	IUID=0; IGID=0
fi

# --- configure -------------------------------------------------------------

BASE="$KDIR/config.base.$ARCH"
cd "$SRC"
if [ ! -f "$BASE" ]; then
	# First run on this arch: the base is the kernel's defconfig,
	# captured into the tree so later builds are deterministic.
	echo "mkkernel: bootstrapping $BASE from defconfig"
	make ARCH="$KARCH" defconfig >/dev/null
	cp .config "$BASE"
fi
cp "$BASE" .config

cat > "$OUT/local.fragment.tmp" <<EOF
CONFIG_INITRAMFS_SOURCE="$ISRC"
CONFIG_INITRAMFS_ROOT_UID=$IUID
CONFIG_INITRAMFS_ROOT_GID=$IGID
EOF
cmp -s "$OUT/local.fragment.tmp" "$OUT/local.fragment" 2>/dev/null &&
    rm -f "$OUT/local.fragment.tmp" ||
    mv "$OUT/local.fragment.tmp" "$OUT/local.fragment"

./scripts/kconfig/merge_config.sh -m .config \
    "$FRAGMENT" ${ARCHFRAG:+"$ARCHFRAG"} ${OVERLAY:+"$OVERLAY"} \
    "$OUT/local.fragment" >/dev/null
make ARCH="$KARCH" olddefconfig >/dev/null

# A fragment line that did not take is a hardening claim that is not
# true.  merge_config.sh -m returns before its own check, and
# olddefconfig silently drops a symbol with no prompt or an unmet
# dependency and re-enables anything another symbol selects.  So read
# the result back: every line the fragment states must be in .config
# exactly as stated, or nothing is built.
#
# A line meant as a directive is checked or the build stops; it is
# never skipped.  kconfig writes exactly two shapes, and a line that
# begins like either and is not one is a typo that would otherwise
# pass vacuously: "#CONFIG_X is not set" with no space builds the
# pattern "^#CONFIG_X=", which matches nothing, and a trailing space
# or a carriage return sends the line to the comment arm.  Both leave
# the symbol at its defconfig value while the fragment claims
# otherwise, which is the failure this loop was written to end.  A
# comment may name a symbol; it may not begin with one.
#
# Read through tr, so a CRLF fragment is checked rather than skipped,
# and with a newline appended, so a last line without one is not
# dropped by read.
#
# The per-arch fragment is checked the same way.  Its lines win the
# merge, so one that contradicts the shared fragment leaves a shared
# line that did not take, and the conflict stops the build by name.
#
_drift=0
for _frag in "$FRAGMENT" ${ARCHFRAG:+"$ARCHFRAG"} ${OVERLAY:+"$OVERLAY"}; do
	_fname=${_frag##*/}
	{ cat "$_frag"; echo; } | tr -d '\r' > "$OUT/fragment.check"
	while IFS= read -r _line; do
		# The overlay wins the merge for what it states (the
		# installer's console and command line, the net VM's 802.1Q
		# and IPv6): a base line for a symbol it names is not checked
		# here -- its own line is.
		case "$_line" in
		'CONFIG_'*=*)			_sym=${_line%%=*} ;;
		'# CONFIG_'*' is not set')	_sym=${_line#\# }
						_sym=${_sym% is not set} ;;
		*)				_sym= ;;
		esac
		if [ -n "$OVERLAY" ] && [ "$_frag" != "$OVERLAY" ] &&
		    [ -n "$_sym" ] && grep -qE "^(# )?$_sym[= ]" "$OVERLAY"; then
			continue
		fi
		case "$_line" in
		'')
			continue ;;
		'# CONFIG_'*' is not set')
			# Off is either the literal line or no line at all:
			# kconfig writes nothing for a symbol whose
			# dependencies are unmet, and an absent symbol is as
			# off as one written off.
			_sym=${_line#\# }
			_sym=${_sym% is not set}
			grep -q "^$_sym=" .config || continue ;;
		'CONFIG_'*=*)
			grep -qxF -- "$_line" .config && continue ;;
		'#CONFIG_'* | '# CONFIG_'*)
			# Meant as a directive and not written as one: the
			# space is missing, or something trails "is not set".
			die "$_fname: malformed line: $_line" ;;
		'#'*)
			continue ;;
		*)
			die "$_fname: malformed line: $_line" ;;
		esac
		echo "mkkernel: $_fname: '$_line' did not take" >&2
		_drift=1
	done < "$OUT/fragment.check"
	rm -f "$OUT/fragment.check"
done
[ "$_drift" -eq 0 ] || die "the kernel config does not match the fragment"

# --- build -----------------------------------------------------------------

# The blob is signed and its digest is the index's, so identical
# inputs must give identical bytes: without these the kernel stamps a
# build number, a date, a user and a host into UTS_VERSION and every
# run produces a different blob and a different signature.
# A fixed stamp, not the commit's date: the blob must be a function of
# its sources, and a date read from HEAD makes two builds of the same
# tree differ the moment anything is committed.  What identifies a
# blob is its digest in the signed index, not a date inside it.
KBUILD_BUILD_TIMESTAMP="Thu, 1 Jan 1970 00:00:00 +0000"
KBUILD_BUILD_USER=swm
KBUILD_BUILD_HOST=scrotwmos
# The link counter in .version is the other clock: it increments on
# every vmlinux link and lands in UTS_VERSION as "#N".
KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_TIMESTAMP KBUILD_BUILD_USER KBUILD_BUILD_HOST
export KBUILD_BUILD_VERSION

echo "mkkernel: building $FLAVOR $VER ($ARCH, $(nproc) jobs)"
make ARCH="$KARCH" -j"$(nproc)" "$KIMAGE" >"$OUT/build.log" 2>&1 || {
	tail -20 "$OUT/build.log" >&2
	die "build failed (full log: $OUT/build.log)"
}

BLOB="Image-$FLAVOR-$VER"
# Only when the bytes change, as the init above: the build is
# reproducible, and a blob rewritten with the same bytes is newer than
# the package that carries it, which then reads as stale (above) after
# every make kernel.
_blob_new=0
if ! cmp -s "arch/$KARCH/boot/$KIMAGE" "$OUT/$BLOB"; then
	cp "arch/$KARCH/boot/$KIMAGE" "$OUT/$BLOB"
	_blob_new=1
fi

# --- sign ------------------------------------------------------------------

if [ ! -f "$KEYDIR/kernel.sec" ]; then
	echo "mkkernel: generating signify keypair in $KEYDIR"
	mkdir -p "$KEYDIR"
	chmod 700 "$KEYDIR"
	signify -G -n -p "$KEYDIR/kernel.pub" -s "$KEYDIR/kernel.sec"
fi
if [ ! -f "$KDIR/keys/kernel.pub" ]; then
	cp "$KEYDIR/kernel.pub" "$KDIR/keys/kernel.pub"
elif ! cmp -s "$KEYDIR/kernel.pub" "$KDIR/keys/kernel.pub"; then
	die "$KEYDIR/kernel.pub does not match tree key kernel/keys/kernel.pub"
fi

[ "$_blob_new" = 0 ] && [ -f "$OUT/$BLOB.sig" ] ||
    signify -S -s "$KEYDIR/kernel.sec" -m "$OUT/$BLOB" -x "$OUT/$BLOB.sig"

# --- index: newest first, all history kept ---------------------------------

BSHA=$(sha256sum "$OUT/$BLOB" | cut -d' ' -f1)
[ -f "$OUT/index" ] || : > "$OUT/index"
grep -v "^$FLAVOR $VER " "$OUT/index" > "$OUT/index.new" || true
printf '%s %s %s %s\n' "$FLAVOR" "$VER" "$BSHA" "$BLOB" \
    > "$OUT/index.tmp"
cat "$OUT/index.new" >> "$OUT/index.tmp"
rm -f "$OUT/index.new"
if cmp -s "$OUT/index.tmp" "$OUT/index" && [ -f "$OUT/index.sig" ]; then
	rm -f "$OUT/index.tmp"
else
	mv "$OUT/index.tmp" "$OUT/index"
	signify -S -s "$KEYDIR/kernel.sec" -m "$OUT/index" -x "$OUT/index.sig"
fi

# --- verify what was just built --------------------------------------------

sh "$ROOT/scripts/kernel-verify.sh" "$FLAVOR" "$OUT" || \
    die "self-verification failed"

SIZE=$(du -h "$OUT/$BLOB" | cut -f1)
echo "mkkernel: done -- $FLAVOR $VER $ARCH ($SIZE) signed, indexed"
