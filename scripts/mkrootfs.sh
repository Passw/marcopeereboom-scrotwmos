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
# mkrootfs.sh -- create a minimal Void Linux rootfs for session isolation.
#
# Creates a rootfs with base-container plus optional extra packages.
# The rootfs is usable with session_launch(cfg->rootfs = "<target>").
#
# Requires root.  Uses the host's xbps repositories.
#
# Usage:
#     sudo ./mkrootfs.sh <target_dir> [extra_packages...]
#
# Examples:
#     sudo ./mkrootfs.sh /var/lib/scrotwmos/rootfs/base
#     sudo ./mkrootfs.sh /var/lib/scrotwmos/rootfs/browser firefox mesa-dri
#     sudo ./mkrootfs.sh /var/lib/scrotwmos/rootfs/terminal foot
#

set -e
umask 022

# --- helpers ---------------------------------------------------------------

die() {
	echo "mkrootfs: $*" >&2
	exit 1
}

usage() {
	echo "usage: mkrootfs.sh <target_dir> [extra_packages...]" >&2
	exit 1
}

# --- arguments -------------------------------------------------------------

[ $# -lt 1 ] && usage

TARGET="$1"
shift
EXTRA_PKGS="$*"

[ "$(id -u)" -ne 0 ] && die "must be root"
command -v xbps-install >/dev/null 2>&1 || die "xbps-install not found"

# Reject system directories.
case "$TARGET" in
/|/usr|/etc|/var|/home|/root|/boot|/dev|/proc|/sys|/run|/tmp)
	die "refusing to use '$TARGET' as rootfs (system directory)" ;;
esac

# --- detect host repositories ----------------------------------------------
#
# A fresh rootfs has no repo config.  Detect the host's repos and pass
# them via -R so xbps can find packages (including nonfree).  Updates on
# existing rootfs use the target's own repo config.
#
HOST_REPOS=""
for url in $(xbps-query -L 2>/dev/null | awk '{print $2}'); do
	[ -n "$url" ] && HOST_REPOS="$HOST_REPOS -R $url"
done
[ -z "$HOST_REPOS" ] && die "cannot detect xbps repositories (xbps-query -L)"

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
# On a fresh install, if xbps-install fails partway (network, disk, ^C),
# remove the partial rootfs so the next run starts clean.
#
FRESH=0
cleanup() {
	if [ "$FRESH" -eq 1 ]; then
		echo "mkrootfs: bootstrap failed, removing partial $TARGET" >&2
		rm -rf "$TARGET"
	fi
}
trap cleanup EXIT

# --- install base system ---------------------------------------------------

if [ -d "$TARGET/usr/bin" ]; then
	echo "mkrootfs: $TARGET already exists, updating"
	# shellcheck disable=SC2086
	xbps-install -Syu $HOST_REPOS -r "$TARGET" -y
else
	echo "mkrootfs: creating rootfs at $TARGET"
	FRESH=1
	mkdir -p "$TARGET"

	# Copy host xbps signing keys so the target can verify packages.
	if ls /var/db/xbps/keys/*.plist >/dev/null 2>&1; then
		mkdir -p "$TARGET/var/db/xbps/keys"
		cp /var/db/xbps/keys/*.plist "$TARGET/var/db/xbps/keys/"
	fi

	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y base-container
	FRESH=0
fi

if [ -n "$EXTRA_PKGS" ]; then
	echo "mkrootfs: installing extra packages: $EXTRA_PKGS"
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y $EXTRA_PKGS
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

# --- cleanup ---------------------------------------------------------------

# Remove xbps cache to save space.
rm -rf "$TARGET/var/cache/xbps"

SIZE=$(du -sh "$TARGET" | cut -f1)
echo "mkrootfs: done -- $TARGET ($SIZE)"
echo ""
echo "  Test with:"
echo "    sudo ./build/regress/test_launch_app /usr/bin/foot"
echo "    (set cfg.rootfs = \"$TARGET\")"
