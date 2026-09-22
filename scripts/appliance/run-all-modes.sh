#!/bin/sh
#
# run-all-modes.sh -- boot every scrotwmos mode in qemu, run the app suite
# in each, and collect the screenshots.  This is the mode smoke test: run it
# often to catch a mode that stopped booting or an app that stopped rendering.
#
# It (re)builds the guest artifacts when asked, then drives each mode with
# run-mode.sh.  PPMs are converted to PNG if ImageMagick is present.
#
# usage:  sh run-all-modes.sh [mode ...]        # default: dom0 wl x11 web
#         REBUILD=1 sh run-all-modes.sh         # rebuild guest + initramfs first
# env:    OUTDIR   where shots go (default /var/tmp/swmiso/shots)
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
HERE=$(dirname "$0")
OUTDIR=${OUTDIR:-/var/tmp/swmiso/shots}
MODES=${*:-dom0 wl x11 web}

# No process-name sweeps: run-mode.sh starts its own qemu and kills exactly
# that PID on EXIT/INT/TERM (and flocks the disk), so it never leaves one
# behind.  Killing by 'qemu-system' name would take out unrelated KVM guests
# on the same host -- so kill only PIDs we started.

if [ "${REBUILD:-0}" = "1" ]; then
    echo "== rebuilding dom0 root + kernel + guest image + initramfs =="
    H=$HOME
    # mk-dom0-base FIRST: it regenerates ~/dom0root (kernel modules) AND the
    # shared ~/dom0.vmlinuz + its .krel stamp, so the initramfs builders below
    # pack modules that match the kernel every mode boots.  Skipping it (as the
    # old REBUILD did) rebuilds initramfs against a possibly-newer kernel -> the
    # modprobe-xfs skew.  The two initramfs builders now assert the stamp.
    sudo -n sh "$HERE/mk-dom0-base.sh"
    sudo -n env SRC_IMG="$H/session-work.img" OUT_IMG="$H/kaboodle.img" \
        BUILD="$REPO/build" sh "$HERE/mk-mode-guest.sh"
    sudo -n env DOM0ROOT="$H/dom0root" OUT="$H/naked.initramfs.gz" \
        sh "$HERE/mk-mode-initramfs.sh"
    sudo -n env DOM0ROOT="$H/dom0root" OUT="$H/dom0.initramfs.gz" \
        sh "$HERE/mk-dom0-initramfs.sh"
fi

mkdir -p "$OUTDIR"
echo "== running modes: $MODES =="
rc=0
for m in $MODES; do
    sleep 2
    echo "---- mode: $m ----"
    if sh "$HERE/run-mode.sh" "$m" "$OUTDIR/$m"; then
        echo "  $m: OK"
    else
        echo "  $m: FAILED"
        rc=1
    fi
done

# PPM -> PNG for the gallery / easy viewing.
if command -v magick >/dev/null 2>&1; then
    for p in "$OUTDIR"/*/*.ppm; do
        [ -f "$p" ] || continue
        magick "$p" "${p%.ppm}.png" 2>/dev/null || true
    done
fi

echo "== summary =="
for m in $MODES; do
    n=$(ls "$OUTDIR/$m"/*.png 2>/dev/null | wc -l)
    echo "  $m: $n shots -> $OUTDIR/$m"
done
exit $rc
