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

# HTTPS authenticates the transport, not the bytes.  Pin the SHA-256 of each
# artifact and verify after fetch: a mis-serving/poisoned CDN yields JS that a
# browser would then execute.  A verified file is also the idempotency check --
# a truncated earlier download (non-empty but wrong) is re-fetched, not trusted.
XTERM_JS_SHA=f0aea0f75f48559013ae6643c2479dd737d26da42d5524e6d2b70915ae6523c7
XTERM_CSS_SHA=832f3f2c603b43ad4351ff04970150cc7a873014276db126a6065c6dd81e4872
FIT_JS_SHA=10f3194c5f17c1786fb7d5db865c1ec8539b6736a318063fd38bdaaf7c46848f

mkdir -p "$VENDOR"
sha_ok() { echo "$2  $1" | sha256sum -c --status 2>/dev/null; }
fetch() { # url dest sha
	if sha_ok "$2" "$3"; then return 0; fi		# already correct
	echo "fetch-web-vendor: $2"
	curl -fsSL --proto '=https' --proto-redir '=https' -o "$2.tmp" "$1" ||
		{ echo "fetch-web-vendor: download failed: $1" >&2; return 1; }
	if ! sha_ok "$2.tmp" "$3"; then
		rm -f "$2.tmp"
		echo "fetch-web-vendor: SHA-256 mismatch for $1" >&2
		return 1
	fi
	mv "$2.tmp" "$2"
}
fetch "$BASE/xterm@$XTERM_VER/lib/xterm.js"                  "$VENDOR/xterm.js"             "$XTERM_JS_SHA"
fetch "$BASE/xterm@$XTERM_VER/css/xterm.css"                 "$VENDOR/xterm.css"            "$XTERM_CSS_SHA"
fetch "$BASE/xterm-addon-fit@$FIT_VER/lib/xterm-addon-fit.js" "$VENDOR/xterm-addon-fit.js" "$FIT_JS_SHA"
echo "fetch-web-vendor: done -> $VENDOR"
