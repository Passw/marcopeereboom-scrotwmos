#!/bin/sh
#
# mk-mode-guest.sh -- provision the "kaboodle" guest rootfs image used to
# demonstrate the naked window-manager modes (naked Wayland, naked X, web)
# in qemu.  It starts from the session app rootfs (which already carries
# foot/gvim/firefox/chromium + the static scrotwmd) and adds, offline from
# the local xbps cache, the pieces the bare modes need:
#
#   eudev   -- udevadm + the 60-input-id rules that TAG input devices with
#              ID_INPUT_*, without which libinput reports "no input devices"
#              and the compositor's backend fails to start.
#   seatd   -- the seat daemon for a truly bare session (the appliance modes
#              use the privsep monitor instead; see run-mode.sh).
#   xorg-server, xterm, xinit, xf86-video-fbdev -- the naked-X mode.
#
# It then stages the freshly built backends (swm-wl static, swm-x11,
# swm-web) into /usr/local/bin and gives the guest a uid-1000 "user" the
# privsep monitor drops the compositor to.
#
# The build host may have no network to the Void mirror, so everything is
# installed from /var/cache/xbps, turned into a local repo with xbps-rindex.
#
# usage: sudo sh mk-mode-guest.sh
# env:   SRC_IMG   source rootfs image   (default ~/session-work.img)
#        OUT_IMG   guest image to build  (default ~/kaboodle.img)
#        CACHE     xbps package cache    (default /var/cache/xbps)
#        BUILD     scrotwmos build dir   (default <repo>/build)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
SRC_IMG=${SRC_IMG:-$HOME/session-work.img}
OUT_IMG=${OUT_IMG:-$HOME/kaboodle.img}
CACHE=${CACHE:-/var/cache/xbps}
BUILD=${BUILD:-$REPO/build}
MNT=$(mktemp -d /tmp/kaboodle.XXXXXX)

[ "$(id -u)" -eq 0 ] || { echo "mk-mode-guest: must run as root" >&2; exit 1; }
[ -f "$SRC_IMG" ] || { echo "mk-mode-guest: no source image $SRC_IMG" >&2; exit 1; }

cleanup() { mountpoint -q "$MNT" && umount "$MNT" || true; rmdir "$MNT" 2>/dev/null || true; }
trap cleanup EXIT INT TERM

echo "mk-mode-guest: copying $SRC_IMG -> $OUT_IMG"
cp --reflink=auto "$SRC_IMG" "$OUT_IMG"

echo "mk-mode-guest: indexing the local package cache as a repo"
xbps-rindex -a "$CACHE"/*.xbps >/dev/null 2>&1 || true

echo "mk-mode-guest: mounting the guest root"
mount -t xfs -o loop "$OUT_IMG" "$MNT"

echo "mk-mode-guest: installing eudev + seat + X (offline, from the cache)"
XBPS_ARCH=x86_64 xbps-install -r "$MNT" --repository="$CACHE" -c "$CACHE" -y \
    eudev seatd xterm xinit xorg-server xf86-video-fbdev xf86-input-libinput \
    xcb-util xcb-util-keysyms xcb-util-wm \
    libwebsockets libuv libev openssl libcap iproute2 tmux

echo "mk-mode-guest: staging the backends"
install -m 0755 "$BUILD/bin/swm-wl/dom0/swm-wl" "$MNT/usr/local/bin/swm-wl"
install -m 0755 "$BUILD/bin/swm-x11/swm-x11"    "$MNT/usr/local/bin/swm-x11"
install -m 0755 "$BUILD/bin/swm-web/swm-web"    "$MNT/usr/local/bin/swm-web"
# swm-web's browser UI (index.html + the canvas/ws client)
install -d "$MNT/usr/local/share/swm-web"
cp -r "$REPO/bin/swm-web/www" "$MNT/usr/local/share/swm-web/www"

# A real, rendered "live" page for the browsers to open, since there is no
# internet: styled HTML with a JavaScript clock that ticks, so the shot shows
# the browser actually laying out and running a page.
install -d "$MNT/usr/local/share/scrotwmos"
cat > "$MNT/usr/local/share/scrotwmos/hello.html" <<'HTML'
<!doctype html><html lang="en"><head><meta charset="utf-8">
<title>scrotwmos</title><style>
 html,body{height:100%;margin:0}
 body{font-family:system-ui,sans-serif;color:#eaf6f8;
   background:radial-gradient(120% 120% at 20% 10%,#0e7c8a 0%,#0b2530 55%,#08151b 100%);
   display:flex;flex-direction:column;align-items:center;justify-content:center;gap:14px}
 h1{font-size:12vw;margin:0;letter-spacing:-.03em;font-weight:800}
 p{font-size:2.2vw;margin:0;color:#9fd6df}
 #clock{font-family:ui-monospace,monospace;font-size:3.2vw;
   background:rgba(255,255,255,.08);border:1px solid rgba(255,255,255,.15);
   padding:10px 22px;border-radius:12px}
</style></head><body>
 <h1>scrotwmos</h1>
 <p>a live page &mdash; rendered and scripted by this browser</p>
 <div id="clock">starting&hellip;</div>
 <script>
  function tick(){document.getElementById('clock').textContent=new Date().toString();}
  tick();setInterval(tick,1000);
 </script>
</body></html>
HTML

# Firefox: open that page as the homepage, and suppress the first-run /
# what's-new / data-notice tabs (they need the network and show "Problem
# loading page" offline).  Distribution + /etc policy are the standard, distro
# way to configure this.  Written to both locations Firefox looks in.
if [ -d "$MNT/usr/lib/firefox" ]; then
    _pol='{ "policies": {
  "Homepage": { "URL": "https://en.wikipedia.org/wiki/Main_Page", "StartPage": "homepage", "Locked": true },
  "OverrideFirstRunPage": "", "OverridePostUpdatePage": "",
  "DisableProfileImport": true, "DontCheckDefaultBrowser": true,
  "DisableTelemetry": true,
  "UserMessaging": { "WhatsNew": false, "ExtensionRecommendations": false,
    "SkipOnboarding": true },
  "Preferences": {
    "browser.startup.homepage_override.mstone": { "Value": "ignore", "Status": "locked" },
    "datareporting.policy.dataSubmissionEnabled": { "Value": false, "Status": "locked" },
    "trailhead.firstrun.didSeeAboutWelcome": { "Value": true, "Status": "locked" } } } }'
    install -d "$MNT/usr/lib/firefox/distribution" "$MNT/etc/firefox/policies"
    printf '%s\n' "$_pol" > "$MNT/usr/lib/firefox/distribution/policies.json"
    printf '%s\n' "$_pol" > "$MNT/etc/firefox/policies/policies.json"
fi

echo "mk-mode-guest: install the login user 'swm' (uid 1000)"
# A real account: the naked sessions (Wayland, X, web) run as this user, not
# root -- representative of a real login, and required by apps like Chromium
# that refuse to run as root.
grep -q '^swm:' "$MNT/etc/passwd" || \
    echo 'swm:x:1000:1000:scrotwmos user:/home/swm:/bin/sh' >> "$MNT/etc/passwd"
grep -q '^swm:' "$MNT/etc/group" || echo 'swm:x:1000:' >> "$MNT/etc/group"
if [ -f "$MNT/etc/shadow" ] && ! grep -q '^swm:' "$MNT/etc/shadow"; then
    echo 'swm:!:20000:0:99999:7:::' >> "$MNT/etc/shadow"   # locked password
fi
install -d -m 0755 -o 1000 -g 1000 "$MNT/home/swm"

# swm-web opens 3 login-shell terminals on connect (main.c: for i<3).  Each
# sources this ~/.profile.  mkdir is atomic, so the three near-simultaneous
# logins claim unique indices: terminal 0 runs a tiled tmux (three panes), the
# other two stay plain shells -- so the web view shows tmux tiled alongside two
# more terminals, tiled by swm-web.
cat > "$MNT/home/swm/.profile" <<'PROFILE'
if [ -z "${TMUX:-}" ] && command -v tmux >/dev/null 2>&1; then
	# The first login creates a tiled tmux; the others see the server's
	# session and stay plain shells.  tmux's own single-instance server does
	# the "am I first" arbitration and self-cleans -- no /tmp counter to spin
	# on a mkdir error or leak across the session respawn.
	tmux has-session -t web 2>/dev/null ||
	    exec tmux new-session -A -s web \; \
	        split-window -h \; split-window -v \; select-layout tiled
fi
PROFILE
chown 1000:1000 "$MNT/home/swm/.profile"

echo "mk-mode-guest: done -> $OUT_IMG"
