#!/bin/sh
#
# Launch scrotwmos X11 backend.
#
# Usage:
#   ./start-x11.sh                  # from a text console (startx)
#   ./start-x11.sh --nested         # Xephyr window inside current X
#   ./start-x11.sh --nested myconf  # nested with custom config
#   ./start-x11.sh myconfig         # from a text console with config
#
# From a TTY:
#   Uses startx.  Switch to a text console first (ctrl-alt-F2).
#
# Nested (--nested):
#   Opens a Xephyr window inside your current X session.
#   No need to leave your desktop.  Requires Xephyr installed.
#

set -e

SCRIPTDIR="$(cd "$(dirname "$0")" && pwd)"
WM="${SCRIPTDIR}/backend-x11/swm-x11"
CONF=""
MODE=""
XEPHYR_SIZE="1280x1024"
XEPHYR_DISPLAY=":1"

# Parse args.
while [ $# -gt 0 ]; do
	case "$1" in
	--nested)
		MODE="nested"
		shift
		;;
	--size)
		shift
		XEPHYR_SIZE="$1"
		shift
		;;
	-*)
		echo "usage: $0 [--nested [--size WxH]] [config-file]" >&2
		exit 1
		;;
	*)
		CONF="$1"
		shift
		;;
	esac
done

unset LD_PRELOAD

# Build if needed.
if [ ! -x "$WM" ]; then
	echo "==> building"
	make -C "${SCRIPTDIR}" -j"$(nproc 2>/dev/null || echo 4)"
fi

if [ ! -x "$WM" ]; then
	echo "error: ${WM} not found or not executable" >&2
	exit 1
fi

WM_ARGS=""
if [ -n "$CONF" ]; then
	WM_ARGS="-c ${CONF}"
fi

case "$MODE" in
nested)
	if [ -z "$DISPLAY" ]; then
		echo "error: --nested requires a running X session" >&2
		exit 1
	fi

	if ! command -v Xephyr >/dev/null 2>&1; then
		echo "error: Xephyr not found (install xorg-server-xephyr)" >&2
		exit 1
	fi

	# Find a free display number.
	_num=1
	while [ -e "/tmp/.X${_num}-lock" ]; do
		_num=$((_num + 1))
	done
	XEPHYR_DISPLAY=":${_num}"

	XEPHYR_PID=""
	cleanup() {
		if [ -n "$XEPHYR_PID" ]; then
			kill "$XEPHYR_PID" 2>/dev/null || true
			wait "$XEPHYR_PID" 2>/dev/null || true
		fi
	}
	trap cleanup EXIT

	echo "==> starting Xephyr on ${XEPHYR_DISPLAY} (${XEPHYR_SIZE})"
	Xephyr "$XEPHYR_DISPLAY" -screen "$XEPHYR_SIZE" -ac 2>/dev/null &
	XEPHYR_PID=$!
	sleep 1

	if ! kill -0 "$XEPHYR_PID" 2>/dev/null; then
		echo "error: Xephyr failed to start" >&2
		exit 1
	fi

	echo "==> starting swm-x11 (xterm as safety net)"
	echo "    close the Xephyr window to exit"
	export DISPLAY="$XEPHYR_DISPLAY"
	xterm &
	# shellcheck disable=SC2086
	exec "$WM" $WM_ARGS
	;;

"")
	# TTY / startx mode.
	XINITRC=$(mktemp /tmp/scrotwmos-xinitrc.XXXXXX)

	{
		echo "#!/bin/sh"
		echo "xterm &"
		if [ -n "$CONF" ]; then
			echo "exec ${WM} -c \"${CONF}\""
		else
			echo "exec ${WM}"
		fi
	} > "$XINITRC"
	chmod +x "$XINITRC"

	cleanup() {
		rm -f "$XINITRC"
	}
	trap cleanup EXIT

	echo "==> starting X with swm-x11"
	echo "    (an xterm will open as a safety net)"
	echo "    ctrl-alt-F1 to get back to your main console if stuck"
	startx "$XINITRC"
	;;
esac
