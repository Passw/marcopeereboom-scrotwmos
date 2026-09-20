#!/bin/sh
#
# fetch-web-vendor.sh -- fetch the swm-web client's vendored JS (xterm.js and
# its fit addon) into bin/swm-web/www/vendor/.
#
# The web backend serves ./www, whose index.html loads vendor/xterm.js and
# vendor/xterm-addon-fit.js to render the terminals it streams.  vendor/ is
# gitignored (third-party, not committed), so without this the served page
# shows only the bar and no terminals.  Pinned versions; run once (idempotent).
#
# usage: sh fetch-web-vendor.sh
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
VENDOR=$(cd "$HERE/../.." && pwd)/bin/swm-web/www/vendor
XTERM_VER=5.3.0
FIT_VER=0.8.0
BASE=https://cdn.jsdelivr.net/npm

mkdir -p "$VENDOR"
fetch() { # url dest
	[ -s "$2" ] && return 0
	echo "fetch-web-vendor: $2"
	curl -fsSL -o "$2" "$1"
}
fetch "$BASE/xterm@$XTERM_VER/lib/xterm.js"                "$VENDOR/xterm.js"
fetch "$BASE/xterm@$XTERM_VER/css/xterm.css"              "$VENDOR/xterm.css"
fetch "$BASE/xterm-addon-fit@$FIT_VER/lib/xterm-addon-fit.js" "$VENDOR/xterm-addon-fit.js"
echo "fetch-web-vendor: done -> $VENDOR"
