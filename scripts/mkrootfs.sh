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
# mkrootfs.sh -- create a rootfs for session isolation.
#
# Roots have flavors; flavors mean distros.  One rootfs serves any
# number of sessions and both isolation tiers (containers bind it,
# the VM tier builds a disk from it).  The rootfs is usable with
# session_launch(cfg->rootfs = "<target>").
#
# Requires root.
#
# Usage:
#     sudo ./mkrootfs.sh [-f void|ubuntu|fedora] <target_dir> [extra_packages...]
#
# Examples:
#     sudo ./mkrootfs.sh /var/lib/scrotwmos/rootfs/base
#     sudo ./mkrootfs.sh /var/lib/scrotwmos/rootfs/browser firefox mesa-dri
#     sudo ./mkrootfs.sh -f ubuntu ~/scrotwmos-root-ubuntu foot
#
# Environment (ubuntu flavor):
#     UBUNTU_RELEASE  release name (default: noble)
#     UBUNTU_MIRROR   archive mirror (default: https, arch-dependent)
#

set -e
umask 022

# --- helpers ---------------------------------------------------------------

die() {
	echo "mkrootfs: $*" >&2
	exit 1
}

usage() {
	echo "usage: mkrootfs.sh [-f void|ubuntu|fedora] <target_dir> [extra_packages...]" >&2
	exit 1
}

# --- arguments -------------------------------------------------------------

FLAVOR=void
while getopts f: ch; do
	case "$ch" in
	f)	FLAVOR="$OPTARG" ;;
	*)	usage ;;
	esac
done
shift $((OPTIND - 1))

[ $# -lt 1 ] && usage

case "$FLAVOR" in
void|ubuntu|fedora) ;;
*)	die "unknown flavor: $FLAVOR (void|ubuntu|fedora)" ;;
esac

TARGET="$1"
shift
EXTRA_PKGS="$*"

# Canonicalize: realpath collapses trailing slashes, "..", "//", and
# symlinks, so "/etc/", "//etc", and "/tmp/../etc" cannot walk past
# the blacklist.  Reject empty (an empty TARGET would turn the update
# path loose on the host's own /etc).
[ -n "$TARGET" ] || usage
TARGET=$(realpath -m -- "$TARGET") || die "cannot canonicalize $TARGET"

[ "$(id -u)" -ne 0 ] && die "must be root"

# Reject system directories.
case "$TARGET" in
""|/|/usr|/etc|/var|/home|/root|/boot|/dev|/proc|/sys|/run|/tmp)
	die "refusing to use '$TARGET' as rootfs (system directory)" ;;
esac

# --- UID/GID range for session workspaces ----------------------------------
#
# scrotwmos assigns one UID per workspace from this pool.  The rootfs
# needs passwd/group entries so programs that call getpwuid() don't get
# NULL (most handle it, but some don't).
#
UID_BASE=65000
UID_COUNT=100
GID_BASE=65000

# --- partial failure cleanup -----------------------------------------------
#
# On a fresh install, if the bootstrap fails partway (network, disk,
# ^C), remove the partial rootfs so the next run starts clean.
#
FRESH=0
cleanup() {
	if [ "$FRESH" -eq 1 ]; then
		echo "mkrootfs: bootstrap failed, removing partial $TARGET" >&2
		rm -rf "${TARGET:?}"
	fi
}
trap cleanup EXIT

# --- flavor backends -------------------------------------------------------
#
# Each backend provides: <flavor>_check (host tools), <flavor>_fresh
# (bootstrap a new tree), <flavor>_update (update an existing tree),
# <flavor>_extra (install $EXTRA_PKGS), and CACHE_DIR (purged at the
# end).  Everything after the backend runs is distro-agnostic.
#

void_check() {
	command -v xbps-install >/dev/null 2>&1 || die "xbps-install not found"

	# A fresh rootfs has no repo config.  Detect the host's repos
	# and pass them via -R so xbps can find packages (including
	# nonfree).  Updates on existing rootfs also get -R so behavior
	# does not depend on the target's stale config.
	HOST_REPOS=""
	for url in $(xbps-query -L 2>/dev/null | awk '{print $2}'); do
		if [ -n "$url" ]; then
			HOST_REPOS="$HOST_REPOS -R $url"
		fi
	done
	if [ -z "$HOST_REPOS" ]; then
		die "cannot detect xbps repositories (xbps-query -L)"
	fi
}

void_fresh() {
	# Copy host xbps signing keys so the target can verify packages.
	if ls /var/db/xbps/keys/*.plist >/dev/null 2>&1; then
		mkdir -p "$TARGET/var/db/xbps/keys"
		cp /var/db/xbps/keys/*.plist "$TARGET/var/db/xbps/keys/"
	fi
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y base-container
}

void_update() {
	# shellcheck disable=SC2086
	xbps-install -Syu $HOST_REPOS -r "$TARGET" -y
}

void_extra() {
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y $EXTRA_PKGS
}

ubuntu_check() {
	if ! command -v debootstrap >/dev/null 2>&1; then
		die "debootstrap not found (xbps-install debootstrap)"
	fi
	UBUNTU_RELEASE="${UBUNTU_RELEASE:-noble}"
	# x86 lives on archive.ubuntu.com; every other arch on ports.
	case "$(uname -m)" in
	x86_64|i686)
		_def_mirror="https://archive.ubuntu.com/ubuntu" ;;
	*)
		_def_mirror="https://ports.ubuntu.com/ubuntu-ports" ;;
	esac
	UBUNTU_MIRROR="${UBUNTU_MIRROR:-$_def_mirror}"
}

ubuntu_fresh() {
	# Base only — extras go through apt afterwards.  --include
	# drags the extras' dependency closure into debootstrap's
	# primitive configure stage, which noble's set does not
	# survive (harfbuzz); apt orders the same set fine.
	# main,universe: most desktop packages (foot included) live in
	# universe.  Void ships no ubuntu-archive-keyring, so
	# debootstrap warns that it cannot verify the Release
	# signature.
	debootstrap --variant=minbase --components=main,universe \
	    "$UBUNTU_RELEASE" "$TARGET" "$UBUNTU_MIRROR"
}

ubuntu_update() {
	# Regenerate sources from the (https) mirror: pre-fix trees
	# carry a plaintext-http sources.list forever otherwise.
	cat > "$TARGET/etc/apt/sources.list" <<SRCEOF
deb $UBUNTU_MIRROR $UBUNTU_RELEASE main universe
deb $UBUNTU_MIRROR $UBUNTU_RELEASE-updates main universe
deb $UBUNTU_MIRROR $UBUNTU_RELEASE-security main universe
SRCEOF
	chroot "$TARGET" apt-get update
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive \
	    apt-get -y upgrade
}

ubuntu_extra() {
	# Called only after ubuntu_update/_fresh; lists are current.
	# shellcheck disable=SC2086
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive \
	    apt-get -y install $EXTRA_PKGS
}

fedora_check() {
	die "fedora flavor not implemented (no dnf in Void repos; rinse is the candidate)"
}

case "$FLAVOR" in
void)	CACHE_DIR="var/cache/xbps" ;;
ubuntu)	CACHE_DIR="var/cache/apt" ;;
fedora)	CACHE_DIR="var/cache/dnf" ;;
esac

"${FLAVOR}_check"

# --- install base system ---------------------------------------------------

if [ -d "$TARGET/usr/bin" ]; then
	# Session binds live in private namespaces, invisible in the
	# host mount table; running daemons are the observable signal.
	if pgrep -x scrotwmd >/dev/null 2>&1; then
		echo "mkrootfs: WARNING: scrotwmd is running" >&2
		echo "mkrootfs: WARNING: updating under running sessions can crash them" >&2
	fi
	echo "mkrootfs: $TARGET already exists, updating ($FLAVOR)"
	"${FLAVOR}_update"
	if [ -n "$EXTRA_PKGS" ]; then
		echo "mkrootfs: installing extra packages: $EXTRA_PKGS"
		"${FLAVOR}_extra"
	fi
else
	echo "mkrootfs: creating $FLAVOR rootfs at $TARGET"
	FRESH=1
	mkdir -p "$TARGET"
	"${FLAVOR}_fresh"
	FRESH=0
	if [ "$FLAVOR" = "ubuntu" ]; then
		# Fresh trees have no apt lists yet; write sources and
		# update before any extras can install.
		"${FLAVOR}_update"
	fi
	if [ -n "$EXTRA_PKGS" ]; then
		echo "mkrootfs: installing extra packages: $EXTRA_PKGS"
		"${FLAVOR}_extra"
	fi
fi

# --- minimal identity files ------------------------------------------------
#
# Create passwd/group/shadow entries for the session UID pool.  Programs
# like foot, firefox, and dbus-daemon call getpwuid() and behave better
# when they get a real entry.
#
# Preserve system users (UID < UID_BASE) created by packages (dbus,
# polkit, seatd, etc.).  Only regenerate the ws* workspace pool.
#

echo "mkrootfs: creating passwd/group for UID pool $UID_BASE-$((UID_BASE + UID_COUNT - 1))"

# Keep package-created users on update; start fresh otherwise.
# Filter by name (strip ws* entries we regenerate), not by UID --
# nobody has UID 65534 which overlaps the ws* range.
if [ -f "$TARGET/etc/passwd" ]; then
	awk -F: '$1 !~ /^ws[0-9]+$/' "$TARGET/etc/passwd" \
	    > "$TARGET/etc/passwd.new"
else
	cat > "$TARGET/etc/passwd.new" <<'EOF'
root:x:0:0:root:/root:/bin/sh
nobody:x:65534:65534:nobody:/var/empty:/sbin/nologin
EOF
fi

if [ -f "$TARGET/etc/group" ]; then
	awk -F: '$1 !~ /^ws[0-9]+$/' "$TARGET/etc/group" \
	    > "$TARGET/etc/group.new"
else
	cat > "$TARGET/etc/group.new" <<'EOF'
root:x:0:
nobody:x:65534:
EOF
fi

if [ -f "$TARGET/etc/shadow" ]; then
	awk -F: '$1 !~ /^ws[0-9]+$/' "$TARGET/etc/shadow" \
	    > "$TARGET/etc/shadow.new"
else
	cat > "$TARGET/etc/shadow.new" <<'EOF'
root:!:1:::::
nobody:!:1:::::
EOF
fi

# Add session workspace entries.
i=0
while [ $i -lt $UID_COUNT ]; do
	uid=$((UID_BASE + i))
	gid=$((GID_BASE + i))
	name="ws${i}"
	echo "${name}:x:${uid}:${gid}:workspace ${i}:/tmp:/sbin/nologin" \
	    >> "$TARGET/etc/passwd.new"
	echo "${name}:x:${gid}:" >> "$TARGET/etc/group.new"
	echo "${name}:!:1:::::" >> "$TARGET/etc/shadow.new"
	i=$((i + 1))
done

mv "$TARGET/etc/passwd.new" "$TARGET/etc/passwd"
mv "$TARGET/etc/group.new" "$TARGET/etc/group"
mv "$TARGET/etc/shadow.new" "$TARGET/etc/shadow"
chmod 644 "$TARGET/etc/passwd" "$TARGET/etc/group"
chmod 600 "$TARGET/etc/shadow"

# --- DNS resolution --------------------------------------------------------

if [ -f /etc/resolv.conf ]; then
	cp /etc/resolv.conf "$TARGET/etc/resolv.conf"
	echo "mkrootfs: copied /etc/resolv.conf"
fi

# --- /etc/nsswitch.conf ----------------------------------------------------
#
# Without this, glibc's getpwuid/getgrnam fall back to NIS/LDAP lookups
# that hang or fail inside the namespace.
#

cat > "$TARGET/etc/nsswitch.conf" <<'EOF'
passwd:  files
group:   files
shadow:  files
hosts:   files dns
EOF

# --- /etc/hostname ---------------------------------------------------------
#
# session_launch() sets the hostname via sethostname(2) inside the UTS
# namespace.  This file is for programs that read it at startup.
#

echo "scrotwmos" > "$TARGET/etc/hostname"

# --- /etc/hosts ------------------------------------------------------------
#
# nsswitch says "hosts: files dns"; without this file, localhost does
# not resolve in a net=loopback session (no DNS there to fall back to).
#

cat > "$TARGET/etc/hosts" <<'EOF'
127.0.0.1	localhost
::1		localhost
EOF

# --- cleanup ---------------------------------------------------------------

# Remove the package cache to save space.
if [ "$FLAVOR" = "ubuntu" ]; then
	chroot "$TARGET" apt-get clean
else
	rm -rf "${TARGET:?}/${CACHE_DIR}"
fi

# --- verify ----------------------------------------------------------------
#
# File-based, distro-agnostic.  Hard failures are the invisible gaps
# that surface as "the network is broken" or NSS hangs at app start;
# warnings are quality-of-life for desktop flavors.
#

VERIFY_FAILED=0
vfail() {
	echo "mkrootfs: VERIFY FAIL: $*" >&2
	VERIFY_FAILED=1
}
vwarn() {
	echo "mkrootfs: verify warn: $*" >&2
}

[ -f "$TARGET/etc/resolv.conf" ] || \
    vfail "no /etc/resolv.conf (DNS dead in sessions)"
[ -f "$TARGET/etc/nsswitch.conf" ] || vfail "no /etc/nsswitch.conf"
[ -f "$TARGET/etc/hosts" ] || \
    vfail "no /etc/hosts (localhost dead in loopback sessions)"
grep -q '^ws0:' "$TARGET/etc/passwd" 2>/dev/null || \
    vfail "workspace uid pool missing from /etc/passwd"
[ -e "$TARGET/bin/sh" ] || [ -e "$TARGET/usr/bin/sh" ] || \
    vfail "no /bin/sh in rootfs"
if [ -z "$(ls "$TARGET/etc/ssl/certs" 2>/dev/null | head -1)" ]; then
	vwarn "no CA certificates (TLS will fail; install ca-certificates)"
fi
[ -d "$TARGET/usr/share/fonts" ] || [ -d "$TARGET/usr/share/fontconfig" ] || \
    vwarn "no fonts (GUI apps render tofu; install a font package)"

[ "$VERIFY_FAILED" -eq 0 ] || die "verification failed"

SIZE=$(du -sh "$TARGET" | cut -f1)
echo "mkrootfs: done -- $FLAVOR rootfs $TARGET ($SIZE)"
if [ "$FLAVOR" = "ubuntu" ] && \
    [ ! -f /usr/share/keyrings/ubuntu-archive-keyring.gpg ]; then
	echo "" >&2
	echo "mkrootfs: WARNING: Release signature NOT verified" >&2
	echo "mkrootfs: WARNING: no ubuntu-archive-keyring on this host;" >&2
	echo "mkrootfs: WARNING: packages fetched over TLS but unsigned" >&2
fi
echo ""
echo "  Test with:"
echo "    sudo ./build/regress/test_launch_app /usr/bin/foot"
echo "    (set cfg.rootfs = \"$TARGET\")"
