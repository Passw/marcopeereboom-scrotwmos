#!/bin/sh
#
# Launch scrotwmos on a real X server via startx.
# Usage: ./test.sh
#
# Run from a text console (ctrl-alt-F2 or ssh).
#

set -e

SCRIPTDIR="$(cd "$(dirname "$0")" && pwd)"
WM="${SCRIPTDIR}/../build/bin/swm-x11/swm-x11"

unset LD_PRELOAD

# Build
echo "==> building"
make -C "${SCRIPTDIR}/.." -j"$(nproc 2>/dev/null || echo 4)"

if [ ! -x "$WM" ]; then
	echo "error: ${WM} not found or not executable" >&2
	exit 1
fi

# Clone ~/.xinitrc, swap in swm-x11, add an xterm for safety
XINITRC=$(mktemp /tmp/scrotwmos-xinitrc.XXXXXX)
sed "s|/usr/bin/spectrwm|xterm \& \n${WM}|" ~/.xinitrc > "$XINITRC"
chmod +x "$XINITRC"

cleanup() {
	rm -f "$XINITRC"
}
trap cleanup EXIT

echo "==> starting X with swm-x11"
echo "    (an xterm will open as a safety net)"
echo "    ctrl-alt-F1 to get back to your main console if stuck"
startx "$XINITRC"
