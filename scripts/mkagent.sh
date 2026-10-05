#!/bin/sh
#
# Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#
# mkagent.sh -- build the guest agent: scrotwmd, static.
#
# The agent is the host's compositor, carried into every guest by the
# initramfs, so bus versions never skew.  Nothing packages a static
# wlroots stack, so this builds one from sources pinned by version and
# digest in bin/scrotwmd/upstream -- wayland, pixman, libdrm,
# xkbcommon and wlroots, each trimmed to what a headless, pixman-only
# compositor needs -- into build/agent/prefix, then links scrotwmd
# against those archives alone (bin/scrotwmd/Makefile, target static).
# The result is build/agent/scrotwmd, one stripped file with no
# interpreter, which make kernel and mkguestrd.sh install as /init,
# and build/agent/scrotwmd.debug, its symbols, tied to it by build id.
#
# Trust: the digest in bin/scrotwmd/upstream is the whole of it.  A
# tarball that verifies is built with its own meson files, as a build
# is; whoever edits a pin line vouches for what that tarball does on
# their machine.  Downloads are https only, redirects included.
#
# One stack: the first pin or option that changed since the last build
# empties the prefix and rebuilds all of them, in the order the pin
# file lists them, so nothing links against a neighbor built from an
# older pin.  The stamp holds the pin line, the options, the common
# meson arguments and this script's own digest.
#
# Usage:
#     ./mkagent.sh
#
# Environment:
#     BUILDDIR  the build tree (default: <repo>/build)
#

set -e
umask 022

die() {
	echo "mkagent: $*" >&2
	exit 1
}

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILDDIR:-$ROOT/build}"
case "$BUILD" in /*) ;; *) BUILD="$ROOT/$BUILD" ;; esac
# Flavor: the guest agent (headless, pixman) or the dom0 compositor
# (drm+libinput, pixman) -- the same static-build engine, two pin sets
# and two wlroots option sets.  MKAGENT_FLAVOR=dom0 selects the second.
FLAVOR="${MKAGENT_FLAVOR:-agent}"
case "$FLAVOR" in
agent)	OUT="$BUILD/agent";	PINS="$ROOT/bin/scrotwmd/upstream" ;;
dom0)	OUT="$BUILD/dom0";	PINS="$ROOT/bin/swm-wl/upstream" ;;
*)	die "unknown flavor: $FLAVOR (agent|dom0)" ;;
esac
DL="$BUILD/agent/dl"		# one shared download cache for both flavors
SRC="$OUT/src"
PREFIX="$OUT/prefix"
SELF="$ROOT/scripts/mkagent.sh"

# --- the tools, and the versions upstream's build files demand ----------

need() {
	command -v "$1" >/dev/null 2>&1 || die "$1 not found: a build dependency"
}
for _t in meson ninja bison pkg-config python3 curl tar xz gzip sha256sum \
    readelf objcopy; do
	need "$_t"
done

# "a.b.c" >= "x.y.z", numerically, field by field; a field's trailing
# letters (1.4rc1, 1.9.0.dev) do not count.
version_ge() {
	_have="$1"; _want="$2"
	while [ -n "$_want" ]; do
		_h="${_have%%.*}"; _w="${_want%%.*}"
		_h="${_h%%[!0-9]*}"; _w="${_w%%[!0-9]*}"
		[ -n "$_h" ] || _h=0
		[ -n "$_w" ] || _w=0
		[ "$_h" -gt "$_w" ] && return 0
		[ "$_h" -lt "$_w" ] && return 1
		case "$_have" in *.*) _have="${_have#*.}" ;; *) _have="" ;; esac
		case "$_want" in *.*) _want="${_want#*.}" ;; *) _want="" ;; esac
	done
	return 0
}

_v="$(meson --version)"
version_ge "$_v" 1.4 || die "meson $_v is older than the 1.4 upstream needs"
_v="$(bison --version | sed -n '1s/.* //p')"
version_ge "$_v" 3.6 || die "bison $_v is older than the 3.6 xkbcommon needs"

# The prefix first, so a dependency built here shadows the host's;
# the host supplies only wayland-protocols, libffi and expat, from
# wherever its own pkg-config looks.
HOST_PC_PATH="$(pkg-config --variable=pc_path pkg-config 2>/dev/null)"
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig:$HOST_PC_PATH"
unset PKG_CONFIG_PATH

pkg-config --atleast-version=1.47 wayland-protocols ||
	die "wayland-protocols 1.47 or newer is needed (host package)"

# Size: compile every dependency with per-function/per-data sections, so the
# final swm-wl link (-Wl,--gc-sections) drops UNUSED FUNCTIONS across the whole
# static stack (wlroots/pixman/freetype/xkbcommon/libinput/...), not just whole
# unused objects.  meson picks these up at setup, autotools/make via CFLAGS.
export CFLAGS="${CFLAGS:-} -ffunction-sections -fdata-sections"
export CXXFLAGS="${CXXFLAGS:-} -ffunction-sections -fdata-sections"

# --- the pins -------------------------------------------------------------

[ -r "$PINS" ] || die "cannot read $PINS"
mkdir -p "$DL" "$SRC" "$PREFIX"

# Options per dependency: everything a headless, pixman-only, static
# compositor does not need is off.  wayland builds its own scanner,
# into the prefix, so the host's version does not matter.
options() {
	case "$1" in
	wayland)
		echo "-Dscanner=true -Dlibraries=true -Dtests=false" \
		    "-Ddocumentation=false -Ddtd_validation=false" ;;
	pixman)
		echo "-Dtests=disabled -Ddemos=disabled -Dgtk=disabled" \
		    "-Dlibpng=disabled -Dopenmp=disabled" ;;
	libdrm)
		echo "-Dintel=disabled -Dradeon=disabled -Damdgpu=disabled" \
		    "-Dnouveau=disabled -Dvmwgfx=disabled -Domap=disabled" \
		    "-Dexynos=disabled -Dfreedreno=disabled -Dtegra=disabled" \
		    "-Dvc4=disabled -Detnaviv=disabled -Dcairo-tests=disabled" \
		    "-Dman-pages=disabled -Dvalgrind=disabled -Dtests=false" \
		    "-Dudev=false" ;;
	libxkbcommon)
		echo "-Denable-tools=false -Denable-x11=false" \
		    "-Denable-wayland=false -Denable-docs=false" \
		    "-Denable-xkbregistry=false -Denable-bash-completion=false" \
		    "-Dxkb-config-root=/usr/share/X11/xkb" \
		    "-Dxkb-config-extra-path=/etc/xkb" \
		    "-Dx-locale-root=/usr/share/X11/locale" ;;
	wlroots)
		if [ "$FLAVOR" = dom0 ]; then
			# dom0: real hardware, software-rendered.  drm+libinput
			# backends, pixman renderer (no gbm/mesa/EGL/vulkan --
			# gbm is required only for gles2), session via libseat
			# (client only; our monitor is the server), no xwayland.
			echo "-Dbackends=drm,libinput -Drenderers=[]" \
			    "-Dallocators=[] -Dsession=enabled -Dxwayland=disabled" \
			    "-Dxcb-errors=disabled -Dcolor-management=disabled" \
			    "-Dlibliftoff=disabled -Dexamples=false"
		else
			echo "-Dbackends=[] -Drenderers=[] -Dallocators=[]" \
			    "-Dsession=disabled -Dxwayland=disabled" \
			    "-Dxcb-errors=disabled -Dcolor-management=disabled" \
			    "-Dlibliftoff=disabled -Dexamples=false"
		fi ;;
	freetype2|freetype)
		# minimal: the bar reads Terminus (pcf/otb bitmap) natively;
		# no harfbuzz/png/brotli/zlib/bzip2.
		echo "-Dharfbuzz=disabled -Dpng=disabled -Dbrotli=disabled" \
		    "-Dzlib=disabled -Dbzip2=disabled -Dtests=disabled" ;;
	libevdev)
		echo "-Dtests=disabled -Ddocumentation=disabled" ;;
	libudev-zero)
		# A plain POSIX Makefile, no configure options -- the build
		# branch below drives it (make install-static).  It provides the
		# libudev API over sysfs, static and daemonless, so libinput and
		# wlroots link libudev.a from the prefix and the dom0 needs no
		# eudev, no libudev.so and no udevd (open-questions.html: "no
		# udev ... the compositor scans sysfs").
		echo "" ;;
	libinput)
		# no wacom (kills the glib pull), no gui/tests/docs; libudev is
		# libudev-zero from the prefix (static, built just above), so the
		# dom0 swm-wl links no libudev.so and runs no udevd.
		echo "-Dlibwacom=false -Ddebug-gui=false -Dtests=false" \
		    "-Ddocumentation=false" ;;
	libseat)
		# CLIENT library only: no seatd daemon, no builtin, no logind.
		# wlroots links this; our privsep monitor is the seat server.
		echo "-Dserver=disabled -Dlibseat-builtin=disabled" \
		    "-Dlibseat-seatd=enabled -Dlibseat-logind=disabled" \
		    "-Dexamples=disabled -Dman-pages=disabled" ;;
	libdisplay-info)
		echo "" ;;		# no options; hwdata optional
	mtdev)
		# autotools -- built by the autotools branch below, no meson.
		echo "" ;;
	*)
		die "no options for $1" ;;
	esac
}

COMMON="--prefix=$PREFIX --libdir=lib --default-library=static --buildtype=release --wrap-mode=nofallback -Dwerror=false"

#
# options() dies for a name it does not know, but a die inside $( )
# ends the subshell and nothing more: the caller went on with an
# empty option string, configured the dependency with COMMON alone —
# for wlroots that is every backend and every renderer — and wrote a
# stamp holding the empty string, so the wrong build was cached and
# no later run disagreed with it.  Read the status where it can be
# read.
#
opts_for() {
	OPTS=$(options "$1") || die "no options for $1"
}
# The script's behavior, not its prose: a comment must not cost a
# rebuild of wayland, pixman, libdrm, xkbcommon and wlroots.
SELFSUM="$(sed '/^[[:space:]]*#/d' "$SELF" | sha256sum | cut -d' ' -f1)"

# --- fetch, pin-verified; then decide what is stale -----------------------

stale=0
while read -r NAME VER SHA URL; do
	[ -n "$NAME" ] || continue
	case "$NAME" in \#*) continue ;; esac
	[ -n "$VER" ] && [ -n "$SHA" ] && [ -n "$URL" ] ||
		die "$PINS: malformed line for $NAME"
	case "$URL" in https://*) ;; *) die "$NAME: not an https URL" ;; esac

	TARBALL="$DL/$(basename "$URL")"
	if [ ! -f "$TARBALL" ]; then
		echo "mkagent: fetching $NAME-$VER"
		curl -fsSL --proto '=https' --proto-redir '=https' \
		    -o "$TARBALL.tmp" "$URL" || die "cannot fetch $URL"
		mv "$TARBALL.tmp" "$TARBALL"
	fi
	GOT=$(sha256sum "$TARBALL" | cut -d' ' -f1)
	[ "$GOT" = "$SHA" ] || die "$(basename "$TARBALL") hash mismatch: $GOT"

	STAMP="$OUT/$NAME.stamp"
	opts_for "$NAME"
	WANT="$VER $SHA $OPTS $COMMON $SELFSUM"
	if [ "$stale" -eq 0 ] &&
	    { [ ! -f "$STAMP" ] || [ "$(cat "$STAMP")" != "$WANT" ]; }; then
		stale=1
	fi
done < "$PINS"

# --- build: every dependency, whenever any pin is stale ---------------------

if [ "$stale" -eq 1 ]; then
	echo "mkagent: a pin or an option changed: rebuilding the stack"
	rm -rf "$PREFIX" "$SRC" "$OUT/obj" "$OUT/scrotwmd" \
	    "$OUT/scrotwmd.full" "$OUT/scrotwmd.debug"
	rm -f "$OUT"/*.stamp
	mkdir -p "$PREFIX" "$SRC"
fi

while read -r NAME VER SHA URL; do
	[ -n "$NAME" ] || continue
	case "$NAME" in \#*) continue ;; esac
	STAMP="$OUT/$NAME.stamp"
	opts_for "$NAME"
	WANT="$VER $SHA $OPTS $COMMON $SELFSUM"
	[ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$WANT" ] && continue

	TARBALL="$DL/$(basename "$URL")"
	# One top-level directory per archive, whatever it is called
	# (a GitHub tag archive names it after the tag).
	SRCDIR="$SRC/$NAME-$VER"
	rm -rf "$SRC/$NAME-"* "$SRC/.extract"
	mkdir -p "$SRC/.extract"
	tar -C "$SRC/.extract" -xf "$TARBALL"
	_top="$(ls -1 "$SRC/.extract" | head -1)"
	[ -n "$_top" ] && [ "$(ls -1 "$SRC/.extract" | wc -l)" -eq 1 ] ||
		die "$(basename "$TARBALL") does not unpack to one directory"
	mv "$SRC/.extract/$_top" "$SRCDIR"
	rmdir "$SRC/.extract"

	# libinput hardcodes shared_library('input', ...) in its meson.build,
	# so --default-library=static is ignored and no libinput.a is ever
	# produced -- the reason a static dom0 swm-wl could not link libinput.
	# Rewrite it to library(), which then honours --default-library=static
	# and emits libinput.a (version/soversion kwargs are ignored for a
	# static lib).  Assert the pattern first: a libinput bump that moves it
	# must fail loudly here, not silently ship a shared-only build that
	# breaks the -static link downstream.
	if [ "$NAME" = libinput ]; then
		grep -q "shared_library('input'," "$SRCDIR/meson.build" ||
			die "libinput: shared_library('input',) not found to patch (upstream changed?)"
		sed -i "s/shared_library('input',/library('input',/" \
		    "$SRCDIR/meson.build"
	fi

	echo "mkagent: building $NAME-$VER"
	if [ -f "$SRCDIR/meson.build" ]; then
		# shellcheck disable=SC2086
		meson setup "$SRCDIR/build-static" "$SRCDIR" $COMMON \
		    $OPTS > "$OUT/$NAME.setup.log" 2>&1 ||
			die "meson setup $NAME failed: see $OUT/$NAME.setup.log"
		ninja -C "$SRCDIR/build-static" install \
		    > "$OUT/$NAME.build.log" 2>&1 ||
			die "build of $NAME failed: see $OUT/$NAME.build.log"
	elif [ -x "$SRCDIR/configure" ] || [ -f "$SRCDIR/autogen.sh" ]; then
		# autotools (mtdev): static-only, into the prefix.  Its .pc
		# lands where the later meson deps (libinput) look.
		# shellcheck disable=SC2086
		( cd "$SRCDIR" &&
		  { [ -x ./configure ] || ./autogen.sh; } &&
		  ./configure --prefix="$PREFIX" --libdir="$PREFIX/lib" \
		      --enable-static --disable-shared $OPTS &&
		  make && make install ) > "$OUT/$NAME.build.log" 2>&1 ||
			die "autotools build of $NAME failed: see $OUT/$NAME.build.log"
	elif [ -f "$SRCDIR/Makefile" ]; then
		# plain POSIX Makefile (libudev-zero): install-static builds
		# libudev.a and installs it + the header + libudev.pc into the
		# prefix, where the later meson deps (libinput, wlroots) find it
		# via pkg-config.  install-static, not install, so NO libudev.so
		# is built or shipped -- static and daemonless is the point.
		( cd "$SRCDIR" &&
		  make install-static PREFIX="$PREFIX" LIBDIR="$PREFIX/lib" ) \
		    > "$OUT/$NAME.build.log" 2>&1 ||
			die "make build of $NAME failed: see $OUT/$NAME.build.log"
		# Fail closed: the static lib + its .pc MUST be in the prefix,
		# or the later meson deps silently fall back to a host libudev.
		if [ "$NAME" = libudev-zero ]; then
			[ -f "$PREFIX/lib/libudev.a" ] && [ -f "$PREFIX/lib/pkgconfig/libudev.pc" ] ||
				die "libudev-zero: libudev.a or libudev.pc missing from the prefix after install-static"
		fi
	else
		die "$NAME: no meson.build, configure or Makefile in the source"
	fi
	echo "$WANT" > "$STAMP"
done < "$PINS"

[ -x "$PREFIX/bin/wayland-scanner" ] || die "no wayland-scanner in the prefix"

# The dom0 flavor builds only the static stack; swm-wl is linked against
# it by its own Makefile.  Stop here.
if [ "$FLAVOR" = dom0 ]; then
	echo "mkagent: dom0 static stack built at $PREFIX"
	echo "mkagent: next -- make -C bin/swm-wl static DOM0_PREFIX=$PREFIX"
	exit 0
fi

# --- the agent -------------------------------------------------------------

echo "mkagent: linking scrotwmd, static"
make -C "$ROOT/bin/scrotwmd" static BUILDDIR="$BUILD" \
    AGENT_PREFIX="$PREFIX" > "$OUT/link.log" 2>&1 ||
	{ cat "$OUT/link.log" >&2; die "static link failed"; }
# A new warning from the linker is a new NSS or dlopen pull-in; the
# one known (getpwuid, the container path's HOME fallback) is not.
if grep -i 'warning' "$OUT/link.log" | grep -v getpwuid | grep -q .; then
	grep -i 'warning' "$OUT/link.log" | grep -v getpwuid >&2
	# Drop the link: the next run must relink and warn again, or the
	# second run reads "Nothing to be done" and ships the binary this
	# one refused.
	rm -f "$OUT/scrotwmd.full"
	die "the static link warns about something new"
fi

FULL="$OUT/scrotwmd.full"
AGENT="$OUT/scrotwmd"
[ -x "$FULL" ] || die "no $FULL after the link"
if readelf -l "$FULL" | grep -q INTERP; then
	die "$FULL wants an interpreter: it is not static"
fi
# Strip the product, keep the symbols: a guest oops names an address,
# and the .debug beside the agent resolves it.  Judged on the products
# themselves, never on a record of the last link: this toolchain is
# byte-deterministic, so a full rebuild reproduces the same .full, and
# a guard that compares only those bytes would skip the split with the
# products missing (the stale wipe removes them) and leave no agent at
# all, or leave one older than the sources the stale guard checks it
# against.
if [ ! -f "$AGENT" ] || [ ! -f "$AGENT.debug" ] || [ "$FULL" -nt "$AGENT" ]; then
	objcopy --only-keep-debug "$FULL" "$AGENT.debug.tmp"
	objcopy --strip-all "$FULL" "$AGENT.tmp"
	# Replaced only when the bytes change, like the kernel's blob: the
	# suites judge the blob by the agent's age, and an agent rewritten
	# with the same bytes reads as newer than a blob that carries it.
	for _f in "$AGENT.debug" "$AGENT"; do
		if cmp -s "$_f.tmp" "$_f"; then
			rm -f "$_f.tmp"
		else
			mv "$_f.tmp" "$_f"
		fi
	done
fi
[ -s "$AGENT" ] && [ -s "$AGENT.debug" ] ||
	die "the agent or its symbols did not survive the split"
echo "mkagent: $AGENT, $(wc -c < "$AGENT") bytes, static; symbols in $AGENT.debug"
