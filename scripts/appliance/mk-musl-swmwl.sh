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
# mk-musl-swmwl.sh -- rebuild the static dom0 swm-wl (and the libs it links)
# against musl, inside the ~/musl-dev musl root, into ~/musl-dev/muslbuild.
#
# dom0 is musl (byol=glibc, dom0=musl).  The musl compositor stack -- the
# wlroots/pixman/freetype/xkbcommon/wayland prefix and our no-wacom libinput
# -- is built once by mkagent inside the musl root; this
# script refreshes only the parts that change with our source (libswm,
# libsession, ... and the static swm-wl), so a source change is one command,
# not a hand-run chroot dance.  The glibc build/ tree is untouched.
#
# usage: sudo sh scripts/appliance/mk-musl-swmwl.sh
#   env: MUSLROOT   the musl chroot   (default ~/musl-dev)
#        REPO       the source tree   (default: this checkout)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSLROOT=${MUSLROOT:-$_home/musl-dev}
BD=/muslbuild				# BUILDDIR inside the chroot (= $MUSLROOT/muslbuild)

[ "$(id -u)" -eq 0 ] || { echo "mk-musl-swmwl: run as root (bind mounts + chroot)" >&2; exit 1; }
[ -x "$MUSLROOT/usr/bin/gcc" ] || { echo "mk-musl-swmwl: no musl toolchain at $MUSLROOT (see commit 8c3f1c6)" >&2; exit 1; }
[ -d "$MUSLROOT$BD/dom0/prefix" ] || { echo "mk-musl-swmwl: no musl prefix at $MUSLROOT$BD/dom0/prefix -- stand the root up first: sudo sh scripts/appliance/mk-musl-root.sh" >&2; exit 1; }

# Bind the source + kernel fs into the chroot; unmount on any exit.  Arm the
# trap BEFORE the first mount, and accumulate $mounted as we go, so a failure
# mid-loop (a busy /dev, a vanished src) still unwinds every bind already
# made -- otherwise a bind of the LIVE source tree leaks into the chroot with
# no cleanup, and the next root operation runs through it into the real repo.
mounted=""
cleanup() { for m in $mounted; do umount "$m" 2>/dev/null || umount -l "$m" 2>/dev/null || true; done; }
trap cleanup EXIT INT TERM
for pair in "$REPO:/scrotwmos" "/dev:/dev" "/proc:/proc" "/sys:/sys"; do
	src=${pair%:*}; dst="$MUSLROOT${pair#*:}"
	mkdir -p "$dst"
	# Refuse a stale pre-existing bind rather than trust and build against
	# whatever it points at; a crashed prior run must be cleared first.
	mountpoint -q "$dst" && { echo "mk-musl-swmwl: $dst already mounted -- clear a stale bind first" >&2; exit 1; }
	mount --bind "$src" "$dst"
	mounted="$dst $mounted"
done

# LD_PRELOAD off: spectrwm's libswmhack must not ride into the build.
# The musl dom0 is swm-wl only -- the same thin set mk-dom0-base.sh stages
# (swm-wl + libinput), no wlroots/mesa and no other binaries.  swm-vmm, the
# other swm-* and swmtool are NOT part of the desert dom0 and are not built
# here; the compositor and the libs it links are the whole job.
chroot "$MUSLROOT" /bin/sh -eu -c '
	cd /scrotwmos
	unset LD_PRELOAD
	for l in libcompat libswm libbus libsession; do
		make -C lib/$l BUILDDIR='"$BD"'
	done
	make -C bin/swm-wl static BUILDDIR='"$BD"'
'

WL=$MUSLROOT$BD/bin/swm-wl/dom0/swm-wl
interp=$(readelf -l "$WL" 2>/dev/null | grep -o 'ld-musl[^]]*' | head -1)
[ -n "$interp" ] || { echo "mk-musl-swmwl: built swm-wl is not musl-linked!" >&2; exit 1; }
echo "mk-musl-swmwl: done -> $WL ($interp)"
