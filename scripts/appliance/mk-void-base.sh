#!/bin/sh
#
# mk-void-base.sh -- build an ACTUAL base Void Linux install to boot the naked
# window-manager modes and BYOL on, instead of the container-derived rootfs.
# This is the representative base: `xbps-install base-system` into a fresh XFS
# disk, plus the desktop pieces (seat, Xorg, fonts, mesa) and the apps, then
# the scrotwmos backends staged on top.
#
# Uses the Void mirror when reachable and the local cache otherwise, so it
# works whether or not the box can reach repo-fastly.voidlinux.org.
#
# usage: sudo sh mk-void-base.sh
# env:   OUT_IMG  image to build     (default ~/voidbase.img)
#        SIZE     image size         (default 5G)
#        MIRROR   xbps repo          (default https://repo-fastly.voidlinux.org/current)
#        CACHE    local xbps cache   (default /var/cache/xbps)
#        BUILD    scrotwmos build    (default <repo>/build)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
# Under sudo, $HOME is root's; the image is used by the invoking user, so
# default it into their home, not /root.
_home=$HOME
[ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
OUT_IMG=${OUT_IMG:-$_home/voidbase.img}
SIZE=${SIZE:-5G}
MIRROR=${MIRROR:-https://repo-fastly.voidlinux.org/current}
CACHE=${CACHE:-/var/cache/xbps}
BUILD=${BUILD:-$REPO/build}
MNT=$(mktemp -d /tmp/voidbase.XXXXXX)

[ "$(id -u)" -eq 0 ] || { echo "mk-void-base: run as root" >&2; exit 1; }

cleanup() { mountpoint -q "$MNT" && umount "$MNT" || true; rmdir "$MNT" 2>/dev/null || true; }
trap cleanup EXIT INT TERM

echo "mk-void-base: fresh $SIZE XFS image -> $OUT_IMG"
rm -f "$OUT_IMG"
fallocate -l "$SIZE" "$OUT_IMG"
mkfs.xfs -q -L swm-void "$OUT_IMG"
mount -t xfs -o loop "$OUT_IMG" "$MNT"

# Pre-seed the Void RSA repo keys (the build host's) so xbps trusts the repo
# without an interactive "import this public key?" prompt.
install -d "$MNT/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$MNT/var/db/xbps/keys/" ||
    { echo "mk-void-base: no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves" >&2; exit 1; }

# Prefer the mirror; fall back to the local cache for anything it can't fetch.
xbps-rindex -a "$CACHE"/*.xbps >/dev/null 2>&1 || true
REPOS="--repository=$MIRROR --repository=$MIRROR/nonfree --repository=$CACHE"

echo "mk-void-base: installing base-system + desktop + apps (this downloads)"
XBPS_ARCH=x86_64 xbps-install -y -S $REPOS -c "$CACHE" -r "$MNT" \
    base-system \
    eudev seatd \
    xorg-server xorg-server-xwayland xwayland-satellite xauth xterm xinit xf86-video-fbdev xf86-input-libinput \
    xcb-util xcb-util-keysyms xcb-util-wm \
    wlroots mesa-dri libgbm \
    libwebsockets libuv libev openssl libcap \
    foot gvim firefox chromium \
    dbus ca-certificates iproute2 \
    terminus-font freetype fontconfig \
    glibc-locales

echo "mk-void-base: configure the installed system"
XBPS_ARCH=x86_64 xbps-reconfigure -r "$MNT" -f glibc-locales 2>/dev/null || true
XBPS_ARCH=x86_64 xbps-reconfigure -r "$MNT" -a 2>/dev/null || true

echo "mk-void-base: stage the scrotwmos backends"
install -d "$MNT/usr/local/bin" "$MNT/usr/local/share/swm-web" "$MNT/usr/local/share/scrotwmos"
install -m 0755 "$BUILD/bin/swm-wl/swm-wl"   "$MNT/usr/local/bin/swm-wl"
install -m 0755 "$BUILD/bin/swm-x11/swm-x11" "$MNT/usr/local/bin/swm-x11"
install -m 0755 "$BUILD/bin/swm-web/swm-web" "$MNT/usr/local/bin/swm-web"
# The web client needs its vendored xterm.js (gitignored) to render terminals.
# This runs as root; hand the fetched files back so the repo tree does not end
# up with root-owned files under www/vendor.
sh "$REPO/scripts/appliance/fetch-web-vendor.sh"
[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER" "$REPO/bin/swm-web/www/vendor" 2>/dev/null || true
cp -r "$REPO/bin/swm-web/www" "$MNT/usr/local/share/swm-web/www"
install -d "$MNT/opt/scrotwmd"
install -m 0755 "$BUILD/agent/scrotwmd" "$MNT/opt/scrotwmd/scrotwmd"

echo "mk-void-base: firefox policy (open one live page, no offline first-run tabs)"
_pol='{ "policies": {
  "Homepage": { "URL": "https://en.wikipedia.org/wiki/Main_Page", "StartPage": "homepage", "Locked": true },
  "OverrideFirstRunPage": "", "OverridePostUpdatePage": "",
  "DisableProfileImport": true, "DontCheckDefaultBrowser": true, "DisableTelemetry": true,
  "UserMessaging": { "WhatsNew": false, "ExtensionRecommendations": false, "SkipOnboarding": true },
  "Preferences": {
    "browser.startup.homepage_override.mstone": { "Value": "ignore", "Status": "locked" },
    "datareporting.policy.dataSubmissionEnabled": { "Value": false, "Status": "locked" } } } }'
install -d "$MNT/usr/lib/firefox/distribution" "$MNT/etc/firefox/policies"
printf '%s\n' "$_pol" > "$MNT/usr/lib/firefox/distribution/policies.json"
printf '%s\n' "$_pol" > "$MNT/etc/firefox/policies/policies.json"

echo "mk-void-base: login user 'swm' (uid 1000)"
if ! grep -q '^swm:' "$MNT/etc/passwd"; then
    echo 'swm:x:1000:1000:scrotwmos user:/home/swm:/bin/sh' >> "$MNT/etc/passwd"
    echo 'swm:x:1000:' >> "$MNT/etc/group"
    [ -f "$MNT/etc/shadow" ] && echo 'swm:!:20000:0:99999:7:::' >> "$MNT/etc/shadow"
fi
install -d -m 0755 -o 1000 -g 1000 "$MNT/home/swm"

# The image is opened read-write by qemu as the invoking (non-root) user, so
# hand it back to them rather than leaving it root-owned.
[ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT_IMG" 2>/dev/null || true

echo "mk-void-base: done -> $OUT_IMG"
