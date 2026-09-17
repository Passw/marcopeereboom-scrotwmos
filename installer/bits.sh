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
# bits.sh -- provision a Void system into a scrotwmos dom0.
#
# Stage 1 (BYOL): run on a running Void with ROOT=/.  Stage 2: run
# against a mounted target root with ROOT=/mnt.  The same steps serve
# both; swmtool install will subsume it.
#
# It copies artifacts prebuilt on the build host (both ends are
# Void, so the ABI matches) rather than building from source in the
# target -- faster to prove the shape; a build-on-target mode is a later
# refinement.  It is destructive to the TARGET only (packages, files,
# services under ROOT) -- never run it at a real dom0 you care about
# before it has run in a VM.
#
# usage: sudo sh bits.sh [ROOT]        (ROOT defaults to /)
#   env: SCROTWMOS_SRC  the built source tree (default: this repo)
#        SWM_USER       the dom0 user to auto-launch as (default: void)
#        SWM_KEYBOARD   the compositor's xkb layout (default: unset,
#                       so libxkbcommon's own default)

set -eu

ROOT="${1:-/}"
SRC="${SCROTWMOS_SRC:-$(cd "$(dirname "$0")/.." && pwd)}"
USER_NAME="${SWM_USER:-void}"
KEYBOARD="${SWM_KEYBOARD:-}"

# Where the launcher's tree lives on the target.  swm-wl resolves it by
# walking /proc/self/exe upward for a root-owned scripts/kernel-verify.sh
# (session_launcher_tree_root), so the binary and that marker, the
# pubkey, and the signed blob must share this prefix.
PREFIX=/usr/lib/scrotwmos

die() { echo "bits: $1" >&2; exit 1; }

# Single-quote a value for safe literal inclusion in a generated shell
# script: every ' becomes '\'' so the value cannot break out of its
# quotes and run as a command.  bits.sh is also a standalone BYOL entry
# point (SWM_USER/SWM_KEYBOARD from the environment), so it must be safe
# on its own, not only when swmtool has already validated the values.
sqesc() { printf "%s" "$1" | sed "s/'/'\\\\''/g"; }

[ "$(id -u)" -eq 0 ] || die "run as root (installs packages, writes $ROOT)"
[ -f "$SRC/build/kernel/index" ] || \
    die "no signed guest blob in $SRC (run make kernel)"

# Preflight every artifact the tree tar will pull: a missing one must be
# a clear message here, not a tar error swallowed by the pipe below.
for _a in build/bin/swm-wl/swm-wl build/bin/swm-x11/swm-x11 \
    build/bin/swm-web/swm-web build/bin/scrotwmd/scrotwmd \
    build/bin/scrotwmctl/scrotwmctl build/installer/swmtool \
    build/vmm/swm-vmm; do
	[ -e "$SRC/$_a" ] || \
	    die "missing $_a (run make && make vmm && make kernel)"
done

# ── runtime dependencies (minimal, justified, one at a time) ────────
# A goal of the dom0 is a small dependency set, so this is NOT a bulk
# install of everything wlroots might want.  It is the set found
# necessary by dogfooding a minimal Void until the compositor and a VM
# session actually run -- add a line only when something fails without
# it, and prune anything that turns out unneeded.  Each entry says why.
# (Grown from runs in a VM; start empty and add with care.)
#
# Candidates to test, in the order the compositor needs them:
#   wlroots0.20    the compositor library itself
#   qemu           the VMM's fallback / the guest kernel run path
# The seat is NOT here on purpose: in sessions mode the root privsep
# monitor is the seat server, so no seatd/elogind daemon is installed --
# see the seat section below.  Only the libseat library is needed, and
# it rides in with wlroots.
RUNDEPS=""		# each one added when a VM run needs it

echo "bits: installing the proven-minimal runtime set"
for pkg in $RUNDEPS; do
	echo "bits:   + $pkg"
	if [ "$ROOT" = "/" ]; then
		xbps-install -Sy "$pkg"
	else
		xbps-install -Sy -r "$ROOT" "$pkg"
	fi
done
[ -n "$RUNDEPS" ] || echo "bits:   (none recorded yet -- run the VM dogfood to discover the set)"

# ── the scrotwmos tree ──────────────────────────────────────────────
# Mirror the subset the launcher needs under PREFIX: the binaries where
# they are in-tree (so /proc/self/exe resolves), the verifier marker,
# the tree pubkey, and the signed blob.  Root-owned and not group- or
# world-writable, as the tree-root walk requires.
echo "bits: installing the scrotwmos tree at $ROOT$PREFIX"
dst="$ROOT$PREFIX"
rm -rf "$dst"
install -d -m 0755 "$dst"
(cd "$SRC" && \
    tar cf - \
        build/bin/swm-wl/swm-wl \
        build/bin/swm-x11/swm-x11 \
        build/bin/swm-web/swm-web \
        build/bin/scrotwmd/scrotwmd \
        build/bin/scrotwmctl/scrotwmctl \
        build/installer/swmtool \
        build/vmm/swm-vmm \
        build/kernel/index build/kernel/index.sig \
        build/kernel/Image-guest-std-* \
        kernel/keys/kernel.pub \
        scripts/kernel-verify.sh) | (cd "$dst" && tar xf -)
chown -R 0:0 "$dst"
chmod -R go-w "$dst"

# Put the user-facing binaries on PATH by symlink; /proc/self/exe still
# resolves through the link to the real tree path, so the walk holds.
install -d -m 0755 "$ROOT/usr/local/bin"
for b in swm-wl swm-x11 swm-web scrotwmctl; do
	ln -sf "$PREFIX/build/bin/$b/$b" "$ROOT/usr/local/bin/$b"
done
ln -sf "$PREFIX/build/installer/swmtool" "$ROOT/usr/local/bin/swmtool"

# ── seat: NO seatd, NO elogind ──────────────────────────────────────
# Sessions mode uses no seat daemon.  A dom0 config names
# container/vm sessions, so the compositor comes up as root, the privsep
# monitor stays root and IS the seat server (lib/libsession/seat.c on
# /run/scrotwmos/seat.sock), and the compositor child drops privilege
# and connects to it.  seatd/elogind are only for bare wl (no isolation,
# unprivileged compositor) -- not this.  Only the libseat *library* is
# needed, and it rides in with wlroots.  So nothing is installed or
# enabled here; the wiring is env vars on the launch below.
echo "bits: seat = root privsep monitor (no seatd, no elogind)"

# The login user and its kvm group (for the VM tier's swm-vmm) are the
# installer's to create, in the target it built, before this runs -- not
# provisioning's.  A BYOL stage-1 root brings its own user; either way,
# bits does not touch accounts.  The service run script below only sets
# the group's access on /dev/kvm at boot.

# ── the launcher and a default config ───────────────────────────────
# start-swm.sh is the interactive/bare launcher (it re-execs under sudo
# and leans on the system seat manager).  The dom0 does not use it to
# come up -- the service below does that as root -- but install it for
# manual starts.
install -m 0755 "$SRC/scripts/start-swm.sh" "$ROOT/usr/local/bin/start-swm"

install -d -m 0755 "$ROOT/etc/scrotwmos"
if [ ! -f "$ROOT/etc/scrotwmos/dom0.conf" ]; then
	cat > "$ROOT/etc/scrotwmos/dom0.conf" <<'CONF'
# scrotwmos dom0 -- default config.  A host workspace and one example
# container session; edit or extend (session_isolation, session_ram,
# session_disk, session_color) as needed.
CONF
fi

# ── the swm-wl runit service (NO autologin, NO getty) ────────────────
# The dom0 comes up as a system service, not a login.  runit runs it as
# root at boot; it sets the identity the monitor drops the compositor to
# ($USER_NAME), points libseat at our own monitor seat server, and takes
# a VT with openvt.  No agetty --autologin, no display manager, no
# .profile hook.
echo "bits: installing the swm-wl service"
svdir="$ROOT/etc/sv/swm-wl"
install -d -m 0755 "$svdir"
# The values are written single-quoted (and quote-escaped), so a hostile
# user or keyboard string is an inert literal, never a command; the rest
# of the script is a literal heredoc.
{
	printf '#!/bin/sh\n'
	printf "SWM_DOM0_USER='%s'\n" "$(sqesc "$USER_NAME")"
	printf "SWM_KEYBOARD='%s'\n" "$(sqesc "$KEYBOARD")"
} > "$svdir/run"
cat >> "$svdir/run" <<'EOF'
exec 2>&1
export PATH=/usr/local/bin:/usr/bin:/bin

# KVM plumbing for the VM tier (nested KVM on capable hardware).
modprobe kvm_intel 2>/dev/null || modprobe kvm_amd 2>/dev/null || true
if [ -e /dev/kvm ]; then
	chgrp kvm /dev/kvm 2>/dev/null || true
	chmod 660 /dev/kvm 2>/dev/null || true
fi

# The identity the root monitor drops the compositor to.  SUDO_UID/GID
# is how privsep learns it (the same channel sudo would use); there is
# no sudo here because the service already runs as root.
U=$(id -u "$SWM_DOM0_USER" 2>/dev/null)
G=$(id -g "$SWM_DOM0_USER" 2>/dev/null)
export SUDO_UID="$U" SUDO_GID="$G"
export HOME="/home/$SWM_DOM0_USER" USER="$SWM_DOM0_USER" LOGNAME="$SWM_DOM0_USER"

# The compositor's keyboard layout, if the install named one.  Set on
# the launch environment, not from compositor code -- the operator owns
# their env; libxkbcommon reads XKB_DEFAULT_LAYOUT.
[ -n "$SWM_KEYBOARD" ] && export XKB_DEFAULT_LAYOUT="$SWM_KEYBOARD"

# No logind, so nothing makes /run/user/$U; any short user-owned dir works.
export XDG_RUNTIME_DIR=/run/swm
mkdir -p "$XDG_RUNTIME_DIR"
chown "$U:$G" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"

# Sessions mode: point libseat at the root monitor's own seat server.
# NOT the builtin backend, NOT a system seatd -- the monitor is the seat.
export SEATD_SOCK=/run/scrotwmos/seat.sock
export LIBSEAT_BACKEND=seatd

# Take VT 2 and run the compositor on it.  The monitor forks first and
# creates the seat socket before the child reaches libseat.
export SWM_VT=2
exec openvt -c 2 -f -s -w -- \
    /usr/local/bin/swm-wl -f /etc/scrotwmos/dom0.conf
EOF
chmod 0755 "$svdir/run"

# Enable it: the symlink target is absolute on the running system, so it
# is correct whether ROOT is / or a mounted target.
install -d -m 0755 "$ROOT/etc/runit/runsvdir/default"
ln -sf /etc/sv/swm-wl "$ROOT/etc/runit/runsvdir/default/swm-wl"

echo "bits: done. Target $ROOT provisioned; the swm-wl service comes up"
echo "bits: at boot on VT 2 (no login, no seatd)."
