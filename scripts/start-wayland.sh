#!/bin/sh
#
# Launch scrotwmos Wayland backend.
#
# Usage:
#   ./start-wayland.sh                  # from a TTY (uses DRM/KMS)
#   ./start-wayland.sh myconfig         # with custom config file
#   ./start-wayland.sh --nested         # nested inside existing compositor
#   ./start-wayland.sh --headless       # headless (for testing)
#
# From a TTY:
#   The compositor talks directly to DRM/KMS.  Switch to a TTY first
#   (ctrl-alt-F2).  Do NOT run from inside a running X or Wayland session.
#
# Nested:
#   Runs inside an existing Wayland or X11 session as a window.
#   Useful for development/testing without leaving your desktop.
#
# Headless:
#   No display at all.  Uses pixman renderer.  Good for automated tests.
#

set -e

SCRIPTDIR="$(cd "$(dirname "$0")" && pwd)"
WM="${SCRIPTDIR}/../build/bin/swm-wl/swm-wl"
CONF=""
MODE=""

# Parse args.
while [ $# -gt 0 ]; do
	case "$1" in
	--nested)
		MODE="nested"
		shift
		;;
	--headless)
		MODE="headless"
		shift
		;;
	-*)
		echo "usage: $0 [--nested | --headless] [config-file]" >&2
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

# Ensure XDG_RUNTIME_DIR is set (Wayland requires it).
if [ -z "$XDG_RUNTIME_DIR" ]; then
	XDG_RUNTIME_DIR="/tmp/scrotwmos-runtime-$(id -u)"
	mkdir -p "$XDG_RUNTIME_DIR"
	chmod 0700 "$XDG_RUNTIME_DIR"
	export XDG_RUNTIME_DIR
	echo "==> XDG_RUNTIME_DIR not set, using ${XDG_RUNTIME_DIR}"
fi

# Build command line.
WM_ARGS=""
if [ -n "$CONF" ]; then
	WM_ARGS="-f ${CONF}"
fi

case "$MODE" in
nested)
	# Detect which session we're inside.
	if [ -n "$WAYLAND_DISPLAY" ]; then
		echo "==> starting nested in Wayland session (${WAYLAND_DISPLAY})"
		export WLR_BACKENDS=wayland
	elif [ -n "$DISPLAY" ]; then
		echo "==> starting nested in X11 session (${DISPLAY})"
		export WLR_BACKENDS=x11
	else
		echo "error: --nested requires a running Wayland or X11 session" >&2
		exit 1
	fi
	;;
headless)
	echo "==> starting headless (no display)"
	export WLR_BACKENDS=headless
	export WLR_RENDERER=pixman
	;;
"")
	# Direct / TTY mode.
	if [ -n "$WAYLAND_DISPLAY" ] || [ -n "$DISPLAY" ]; then
		echo "warning: running from an existing session."
		echo "         use --nested to run inside it, or switch to a TTY."
		echo "         proceeding with DRM backend (may fail)..."
		echo ""
	fi
	echo "==> starting on DRM/KMS"

	# Run (don't exec) so we can restore the VT if the compositor
	# crashes or is killed without proper cleanup.  A dirty exit
	# leaves the console in graphics mode, preventing startx.
	# shellcheck disable=SC2086
	"$WM" $WM_ARGS
	_rc=$?

	# Best-effort VT restore: switch to text mode and back.
	if command -v chvt >/dev/null 2>&1; then
		_vt=$(tty 2>/dev/null | sed 's|/dev/tty||')
		if [ -n "$_vt" ] && [ "$_vt" -gt 0 ] 2>/dev/null; then
			chvt "$_vt" 2>/dev/null || true
		fi
	fi

	exit "$_rc"
	;;
esac

# Nested / headless modes: exec is fine, no VT to restore.
# shellcheck disable=SC2086
exec "$WM" $WM_ARGS
