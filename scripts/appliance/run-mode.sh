#!/bin/sh
#
# run-mode.sh -- boot one scrotwmos mode in qemu, drive the app suite over
# QMP, screendump each app, then tear the guest down.  Self-contained: qemu
# runs and is driven and killed inside this one process, so it does not
# depend on background jobs surviving between shell commands.
#
# Modes:
#   dom0   appliance: static swm-wl + an isolated container on ws1 (apps run
#          in the container).  kernel+initramfs+session disk.
#   wl     naked Wayland: bare swm-wl on the guest root, apps on the host.
#   x11    naked X: Xorg + swm-x11, apps on X.
#   web    swm-web backend (served to a browser; see note in run-all).
#
# The app suite is foot/xterm (a terminal), gvim, Firefox, Chromium -- each
# is launched by typing into the focused terminal, with the env each needs.
#
# usage: sh run-mode.sh <dom0|wl|x11|web> [outdir]
# env:   KERNEL, session images -- see the paths below (defaults).
set -u

MODE=${1:?usage: run-mode.sh <dom0|wl|x11|web> [outdir]}
OUT=${2:-/var/tmp/swmiso/shots/$MODE}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
QMP="$(dirname "$0")/qmp.py"

KERNEL=${KERNEL:-$HOME/dom0.vmlinuz}
DOM0_INITRD=${DOM0_INITRD:-$HOME/dom0.initramfs.gz}
NAKED_INITRD=${NAKED_INITRD:-$HOME/naked.initramfs.gz}
SESSION_IMG=${SESSION_IMG:-$HOME/session-work.img}   # dom0 container rootfs
KABOODLE_IMG=${KABOODLE_IMG:-$HOME/kaboodle.img}     # naked-mode root
SERIAL=/var/tmp/swmiso/run-$MODE.log
SOCK=/var/tmp/swmiso/run-$MODE.sock
CMDLINE_BASE="console=tty1 console=ttyS0,115200 rw ignore_loglevel"

mkdir -p "$OUT"
: > "$SERIAL"
rm -f "$SOCK"

case "$MODE" in
dom0) INITRD=$DOM0_INITRD; DISK=$SESSION_IMG; APPEND=$CMDLINE_BASE ;;
wl|x11|web) INITRD=$NAKED_INITRD; DISK=$KABOODLE_IMG
    APPEND="$CMDLINE_BASE swmmode=$MODE" ;;
*) echo "run-mode: unknown mode $MODE" >&2; exit 2 ;;
esac

echo "run-mode[$MODE]: booting"
qemu-system-x86_64 -enable-kvm -cpu host -m 6144 -smp 4 \
    -kernel "$KERNEL" -initrd "$INITRD" -append "$APPEND" \
    -drive file="$DISK",format=raw,if=virtio \
    -vga none -device virtio-gpu-pci \
    -device virtio-keyboard-pci -device virtio-tablet-pci \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:18080-:8080 \
    -device virtio-net-pci,netdev=n0 \
    -serial file:"$SERIAL" -vnc 0.0.0.0:1 \
    -qmp unix:"$SOCK",server,nowait -name "scrotwmos-$MODE" &
QPID=$!
trap 'kill $QPID 2>/dev/null; wait $QPID 2>/dev/null' EXIT INT TERM

# Wait for the compositor to come up (bar rendered / socket / seat).
up=0
i=0
while [ $i -lt 60 ]; do
    if grep -qaiE 'Running on Wayland|has the seat|XWayland ready|X0 sock=up|swm-web|session work: launched|new toplevel' \
        "$SERIAL" 2>/dev/null && [ -S "$SOCK" ]; then up=1; break; fi
    if grep -qaiE 'could not be started|compositor exited|Failed to init' \
        "$SERIAL" 2>/dev/null; then break; fi
    sleep 2; i=$((i + 1))
done
if [ "$up" -ne 1 ]; then
    echo "run-mode[$MODE]: FAIL compositor did not come up"
    tail -8 "$SERIAL" | sed 's/^/    /'
    exit 1
fi
sleep 3
"$QMP" "$SOCK" shot "$OUT/00-desktop.ppm"

# Launch apps by GLOBAL keybind (focus-independent) so a newly-focused app
# never eats the next command.  Binds: term=Mod+Shift+Return, edit(gvim)=
# Mod+Shift+g, ff(firefox)=Mod+Shift+f, cr(chromium)=Mod+Shift+c.  The
# program[] entries carry the env each app needs (see mk-mode-initramfs.sh
# and the dom0 config).
_key()  { "$QMP" "$SOCK" key "$@"; }
_shot() { sleep "${2:-2}"; "$QMP" "$SOCK" shot "$OUT/$1.ppm"; }

case "$MODE" in
web)
    # swm-web serves the composited session over http/ws on :8080 (forwarded
    # to host :18080).  There is no local framebuffer to grab, so render the
    # page with a headless browser on the host.  --screenshot writes PNG.
    sleep 4
    chromium --headless=new --no-sandbox --disable-gpu --hide-scrollbars \
        --window-size=1280,800 --virtual-time-budget=9000 \
        --screenshot="$OUT/01-web.png" http://localhost:18080/ >/dev/null 2>&1 || \
      firefox --headless --screenshot "$OUT/01-web.png" --window-size=1280,800 \
        http://localhost:18080/ >/dev/null 2>&1 || true
    ;;
*)  # dom0, wl, x11: a terminal then gvim, firefox, chromium by bind
    _key meta_l shift ret;  _shot 01-term 4
    _key meta_l shift g;    _shot 02-gvim 6
    _key meta_l shift f;    _shot 03-firefox 12
    _key meta_l shift c;    _shot 04-chromium 12
    ;;
esac

echo "run-mode[$MODE]: shots in $OUT"
ls "$OUT"/*.ppm 2>/dev/null | sed 's/^/    /'
