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
# The musl dom0 is swm-wl only -- one fully-static binary (libinput, libudev-
# zero and wlroots linked in), no .so and no other binaries.  swm-vmm, the
# other swm-* and swmtool are NOT part of the desert dom0 and are not built
# here; the compositor and the libs it links are the whole job.
# The dom0 objects and binary are removed first, so the link ALWAYS reruns.
# make keys the swm-wl binary off its .o and .a prerequisites, not off the
# mkagent prefix it links against; when mkagent rebuilds that prefix (a new
# pin, e.g. libudev-zero replacing the dynamic libudev), swm-wl's inputs look
# unchanged and `make static` prints "Nothing to be done" -- leaving the old,
# dynamically-linked binary in place.  A clean dom0 build closes that hole.
chroot "$MUSLROOT" /bin/sh -eu -c '
	cd /scrotwmos
	unset LD_PRELOAD
	for l in libcompat libswm libbus libsession libkeys; do
		make -C lib/$l BUILDDIR='"$BD"'
	done
	rm -rf '"$BD"'/bin/swm-wl/dom0
	# The chroot has no wayland-scanner on PATH; the mkagent prefix built
	# one (mk-musl-root asserts it).  Without this a fresh checkout, whose
	# protocol XML is newer than the shared generated header, cannot build.
	make -C bin/swm-wl static BUILDDIR='"$BD"' \
	    SCANNER='"$BD"'/dom0/prefix/bin/wayland-scanner
'

# The dom0 swm-wl is the initramfs-as-OS TCB: it must be FULLY static -- no
# ELF interpreter and no DT_NEEDED (open-questions.html Trust Model: "no
# dynamic linker").  Assert it here, in the build script, so a regression back
# to a dynamic link fails the build rather than shipping a binary the
# initramfs cannot run (no loader, no .so on the desert).
WL=$MUSLROOT$BD/bin/swm-wl/dom0/swm-wl
[ -f "$WL" ] || { echo "mk-musl-swmwl: swm-wl did not build at $WL" >&2; exit 1; }
# Read the ELF header first: if readelf cannot, a later `grep -c` of empty
# output would print 0 and a corrupt binary would masquerade as fully static.
readelf -h "$WL" >/dev/null 2>&1 || { echo "mk-musl-swmwl: $WL is not a readable ELF" >&2; exit 1; }
ninterp=$(readelf -l "$WL" 2>/dev/null | grep -c INTERP || true)
nneeded=$(readelf -d "$WL" 2>/dev/null | grep -c NEEDED || true)
if [ "$ninterp" -ne 0 ] || [ "$nneeded" -ne 0 ]; then
	echo "mk-musl-swmwl: swm-wl is NOT fully static (INTERP=$ninterp, DT_NEEDED=$nneeded):" >&2
	readelf -l "$WL" 2>/dev/null | grep INTERP >&2 || true
	readelf -d "$WL" 2>/dev/null | grep NEEDED >&2 || true
	exit 1
fi
# W^X: no segment may be writable AND executable (flags "RWE"), stack included.
if readelf -lW "$WL" 2>/dev/null | grep -E 'LOAD|GNU_STACK' | grep -q 'RWE'; then
	echo "mk-musl-swmwl: swm-wl has a W+X segment -- W^X violated:" >&2
	readelf -lW "$WL" 2>/dev/null | grep -E 'LOAD|GNU_STACK' >&2
	exit 1
fi
echo "mk-musl-swmwl: done -> $WL (fully static, W^X: no interpreter, no DT_NEEDED, no W+X segment)"
