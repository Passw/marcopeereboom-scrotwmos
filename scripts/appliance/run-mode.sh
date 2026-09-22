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
# The QMP driver is a small C helper (the tree is C + POSIX sh, no Python);
# build it on demand next to the other run artifacts.
QMPSRC="$(dirname "$0")/qmp.c"
QMP=/var/tmp/swmiso/qmp
mkdir -p /var/tmp/swmiso
if [ ! -x "$QMP" ] || [ "$QMPSRC" -nt "$QMP" ]; then
    cc -Wall -Wextra -o "$QMP" "$QMPSRC" || { echo "run-mode: cannot build qmp" >&2; exit 1; }
fi

KERNEL=${KERNEL:-$HOME/dom0.vmlinuz}
DOM0_INITRD=${DOM0_INITRD:-$HOME/dom0.initramfs.gz}
NAKED_INITRD=${NAKED_INITRD:-$HOME/naked.initramfs.gz}
SESSION_IMG=${SESSION_IMG:-$HOME/session-work.img}   # dom0 container rootfs
KABOODLE_IMG=${KABOODLE_IMG:-$HOME/kaboodle.img}     # naked-mode root
BYOL_ROOTFS=${BYOL_ROOTFS:-$HOME/byol-rootfs.img}    # byol container rootfs (a real Void rootfs)
SERIAL=/var/tmp/swmiso/run-$MODE.log
SOCK=/var/tmp/swmiso/run-$MODE.sock
CMDLINE_BASE="console=tty1 console=ttyS0,115200 rw ignore_loglevel"

mkdir -p "$OUT"
: > "$SERIAL"
rm -f "$SOCK"

NET="-netdev user,id=n0 -device virtio-net-pci,netdev=n0"
DISK2=""
case "$MODE" in
dom0) INITRD=$DOM0_INITRD; DISK=$SESSION_IMG; APPEND=$CMDLINE_BASE ;;
byol) INITRD=$NAKED_INITRD; DISK=$KABOODLE_IMG
    # byol boots the real base (vda) and gives its container its OWN rootfs
    # image (vdb) -- a real Void rootfs with the full app set + scrotwmd, not
    # a bind of the live base and not the minimal appliance session image.
    DISK2=$BYOL_ROOTFS
    APPEND="$CMDLINE_BASE swmmode=$MODE" ;;
wl|x11) INITRD=$NAKED_INITRD; DISK=$KABOODLE_IMG
    APPEND="$CMDLINE_BASE swmmode=$MODE" ;;
web) INITRD=$NAKED_INITRD; DISK=$KABOODLE_IMG
    APPEND="$CMDLINE_BASE swmmode=$MODE"
    # only web needs the guest's http/ws port on the host
    NET="-netdev user,id=n0,hostfwd=tcp:127.0.0.1:18080-:8080 -device virtio-net-pci,netdev=n0" ;;
*) echo "run-mode: unknown mode $MODE" >&2; exit 2 ;;
esac

# Serialize access to the disk image(s): two qemu opening the same raw image
# read-write from two kernels corrupts its XFS.  Take a non-blocking lock and
# fail loudly rather than silently corrupt (and never rely on a VNC-port clash
# to serialize, which forbids intentional parallelism too).
exec 9>"$DISK.lock"
flock -n 9 || { echo "run-mode[$MODE]: $DISK is in use by another run" >&2; exit 1; }
if [ -n "$DISK2" ]; then
    exec 8>"$DISK2.lock"
    flock -n 8 || { echo "run-mode[$MODE]: $DISK2 is in use by another run" >&2; exit 1; }
fi

echo "run-mode[$MODE]: booting"
# No -snapshot: its tmpfs overlay can exhaust host memory.  Disk writes
# persist to the image instead; the launcher clears browser profiles at start
# so shots stay clean, and mk-*-guest / mk-void-base re-provision for a reset.
qemu-system-x86_64 -enable-kvm -cpu host -m 4096 -smp 4 \
    -kernel "$KERNEL" -initrd "$INITRD" -append "$APPEND" \
    -drive file="$DISK",format=raw,if=virtio \
    ${DISK2:+-drive file="$DISK2",format=raw,if=virtio} \
    -vga none -device virtio-gpu-pci \
    -device virtio-keyboard-pci -device virtio-tablet-pci \
    $NET \
    -serial file:"$SERIAL" -vnc 127.0.0.1:1 \
    -qmp unix:"$SOCK",server,nowait -name "scrotwmos-$MODE" &
QPID=$!
trap 'kill $QPID 2>/dev/null; wait $QPID 2>/dev/null' EXIT INT TERM HUP

# Wait for the compositor to come up (bar rendered / socket / seat).
up=0
i=0
while [ $i -lt 60 ]; do
    if grep -qaiE 'Running on Wayland|has the seat|XWayland ready|Welcome to scrotwmos|swm-web|session work: launched|new toplevel' \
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

# One app per workspace so every screenshot shows exactly that app: switch
# to a fresh workspace, spawn the app by global keybind (term=Mod+Shift+
# Return, gvim=Mod+Shift+g, firefox=Mod+Shift+f, chromium=Mod+Shift+c), wait
# until it actually renders (a new surface maps), then grab it.  Apps launch
# plainly -- chromium falls back to XWayland where there is no native Wayland.
_key()  { "$QMP" "$SOCK" key "$@"; }
_ws()   { "$QMP" "$SOCK" key meta_l "$1"; sleep 1; }
_shot() { "$QMP" "$SOCK" shot "$OUT/$1.ppm"; }
_mapped() { grep -acE 'mapped|managing|surface .* map' "$SERIAL" 2>/dev/null; }
# wait until the mapped-surface count reaches $1, or $2 seconds pass
_wait() { _t=0; while [ "$(_mapped)" -lt "$1" ] && [ "$_t" -lt "$2" ]; do
            sleep 2; _t=$((_t + 2)); done; sleep "${3:-3}"; }

case "$MODE" in
web)
    # swm-web serves the composited session over http/ws on :8080 (forwarded
    # to host :18080).  Render the live page with a headless browser.  A private
    # per-run profile dir means no shared-default-profile lock to clean up (so
    # no killing other chromiums by name), and a hard timeout means the capture
    # can never hang the run.  Give the page real wall-clock time first: it
    # renders its terminals over a WebSocket, not on the load event.
    _prof=$(mktemp -d /tmp/webshot.XXXXXX)
    sleep 8
    timeout 60 chromium --headless=new --no-sandbox --hide-scrollbars \
        --user-data-dir="$_prof" --no-first-run --no-default-browser-check \
        --window-size=1280,800 --virtual-time-budget=12000 \
        --screenshot="$OUT/01-web.png" http://localhost:18080/ >/dev/null 2>&1 || true
    rm -rf "$_prof"
    ;;
*)  # dom0, wl, x11, byol: a terminal, gvim, chromium, a tiled workspace, and
    # firefox LAST.  firefox can pop a modal "already running" notice on its
    # first-run self-restart (seen in the container modes); if it ran earlier it
    # would grab input and break every capture after it, so it goes last.
    n=$(_mapped); _key meta_l shift ret; _wait $((n + 1)) 20 4;  _shot 01-term
    _ws 2; n=$(_mapped); _key meta_l shift g; _wait $((n + 1)) 30 4; _shot 02-gvim
    # chromium opens chrome://version; press Enter to accept its first-run
    # dialog (Accept is focused), then let the page actually render.
    _ws 3; n=$(_mapped); _key meta_l shift c; _wait $((n + 1)) 50 4
    _key ret; sleep 20; _shot 03-chromium
    # A fresh workspace with several apps at once, to show the tiling.
    # Terminals + editor (not a second browser, which would hit its profile
    # lock and pop an "already running" dialog).
    _ws 4
    n=$(_mapped); _key meta_l shift ret; _wait $((n + 1)) 20 2
    n=$(_mapped); _key meta_l shift g;   _wait $((n + 1)) 30 3
    n=$(_mapped); _key meta_l shift ret; _wait $((n + 1)) 20 3
    _shot 04-tiled
    # firefox last: its first-run restart can pop a modal that grabs input.
    _ws 5; n=$(_mapped); _key meta_l shift f; _wait $((n + 1)) 50 14; _shot 05-firefox
    ;;
esac

echo "run-mode[$MODE]: shots in $OUT"
ls "$OUT"/*.ppm 2>/dev/null | sed 's/^/    /'
