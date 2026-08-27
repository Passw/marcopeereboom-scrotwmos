#!/bin/sh
#
# Launch scrotwmos X11 backend.
#
# Usage:
#   ./start-x11.sh              # xinit on current VT
#   ./start-x11.sh -c myconf    # with custom config
#   ./start-x11.sh --nested     # Xephyr inside current X session
#

set -e

SCRIPTDIR="$(cd "$(dirname "$0")" && pwd)"
WM="${SCRIPTDIR}/../build/bin/swm-x11/swm-x11"
CONF=""
MODE=""
XEPHYR_SIZE="1280x1024"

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
	-c)
		shift
		CONF="$1"
		shift
		;;
	-*)
		echo "usage: $0 [--nested [--size WxH]] [-c config]" >&2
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

	echo "==> starting swm-x11"
	export DISPLAY="$XEPHYR_DISPLAY"
	# shellcheck disable=SC2086
	exec "$WM" $WM_ARGS
	;;

"")
	# Find a free display number.
	_dnum=1
	while [ -e "/tmp/.X${_dnum}-lock" ]; do
		_dnum=$((_dnum + 1))
	done

	# Detect current VT.
	_vt=""
	_active=$(cat /sys/class/tty/tty0/active 2>/dev/null)
	if [ -n "$_active" ]; then
		_vt=$(echo "$_active" | sed 's/tty//')
	fi

	VT_ARG=""
	if [ -n "$_vt" ]; then
		VT_ARG="vt${_vt}"
	fi

	# shellcheck disable=SC2086
	exec xinit "$WM" $WM_ARGS -- ":${_dnum}" $VT_ARG
	;;
esac
