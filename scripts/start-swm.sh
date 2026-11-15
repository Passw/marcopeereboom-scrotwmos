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

# Start scrotwmos on a virtual console (real DRM, real input).
# Not over ssh: DRM master and input belong to the seat in front of
# you, and an ssh login has no seat.
#
# usage: start-swm.sh [config]

set -e

SWM_BIN="${SWM_BIN:-$HOME/scrotwmos/build/bin/swm-wl/swm-wl}"
SWM_CONF="${SWM_CONF:-${1:-$HOME/swm-console.conf}}"
SWM_LOG="${SWM_LOG:-$HOME/swm-console.log}"
# The guests' serial consoles ride the compositor's stdout; kept
# apart from the log, whose lines are the launcher's record.
SWM_SERIAL="${SWM_SERIAL:-$HOME/swm-serial.log}"

die() {
	echo "start-swm: $1" >&2
	exit 1
}

[ -x "$SWM_BIN" ] || die "no compositor at $SWM_BIN (run make)"
[ -r "$SWM_CONF" ] || die "no config at $SWM_CONF"

# Only the first pass can judge this.  sudo allocates a pty, so the
# re-exec below sees /dev/pts/N no matter which VT you started on —
# checking again there would kill the privileged pass for being
# privileged.  tty(1) prints "not a tty" on stdout and exits non-zero.
swm_tty=""
if [ -z "${SWM_REEXEC:-}" ]; then
	swm_tty=$(tty 2>/dev/null) || true
	case "$swm_tty" in
	/dev/tty[0-9]*)	;;
	*)		die "needs a virtual console (this is: $swm_tty)" ;;
	esac
fi

# The seat socket is group-gated, and group membership is granted at
# login — a session older than the usermod still cannot reach it.
# Unreadable here surfaces four frames deep in libseat as a DRM
# error, which reads like a graphics fault and is not one.
if [ "$(id -u)" -ne 0 ] && [ -S /run/seatd.sock ] &&
    ! [ -r /run/seatd.sock ]; then
	die "no access to /run/seatd.sock; log out of this console and back in"
fi

# No logind here, so nothing creates /run/user/$uid.  Any short,
# user-owned dir works — the Wayland socket lives in it, and
# AF_UNIX sun_path is only 108 bytes, so keep it short.
XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/swm-$(id -u)}"
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
export XDG_RUNTIME_DIR

# spectrwm sets this to libswmhack; it must not follow us in.
unset LD_PRELOAD

# Name the console for the monitor, which will not guess.  Asking
# /dev/tty0 which VT is in the foreground answers honestly and
# disastrously: run over ssh and the monitor would take the console
# somebody else is sitting at.  We already know we are on a VT — the
# check above proved it — so say which one.
SWM_VT="${SWM_VT:-${swm_tty#/dev/tty}}"
export SWM_VT

# The logs are made here, by the user, before any privilege: root then
# writes into files the user owns and can read, and never creates or
# chowns a path the user named — a root-side create-and-chown on a
# caller-controlled path is a privilege escalation under a restricted
# sudoers grant.  On the re-exec'd root pass they already exist.
[ -e "$SWM_LOG" ] || : > "$SWM_LOG"
[ -e "$SWM_SERIAL" ] || : > "$SWM_SERIAL"

# Container and VM sessions are built by the privsep monitor, which
# needs the privileges it then drops: namespaces, mounts, cgroups,
# /dev/kvm.  Re-exec under sudo: without the monitor a container session
# is refused and a VM runs as you (driver none).  HOME must
# survive: sudo would hand the monitor /root, and it refuses a home
# that is not the invoking user's.
if [ "$(id -u)" -ne 0 ] && grep -qE \
    '^[[:space:]]*session_isolation\[[^]]*\][[:space:]]*=[[:space:]]*(container|vm)' \
    "$SWM_CONF"; then
	echo "start-swm: isolated sessions need the monitor; re-exec as root"
	exec sudo HOME="$HOME" XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" \
	    SWM_BIN="$SWM_BIN" SWM_CONF="$SWM_CONF" SWM_LOG="$SWM_LOG" \
	    SWM_SERIAL="$SWM_SERIAL" \
	    SWM_VT="$SWM_VT" SWM_REEXEC=1 "$0"
fi

# The compositor drops privilege back to the invoking user, but the
# sudo re-exec above hands the root pass root's USER and SHELL, and the
# compositor keeps whatever it was launched with.  A host program it
# then spawns would run with USER=root and SHELL=/bin/sh, and foot would
# open the wrong shell.  Establish the invoking user's identity here, in
# the launcher, the way a login or .xinitrc does -- never in the
# compositor.  Read it from the passwd file so SHELL is the login shell
# whatever this script was run from; SUDO_UID names the invoking user on
# the root pass, id -u on the first.  HOME is already carried across the
# re-exec above and privsep guards it, so it is left alone.
swm_uid="${SUDO_UID:-$(id -u)}"
swm_ent=$(getent passwd "$swm_uid" 2>/dev/null || true)
if [ -n "$swm_ent" ]; then
	USER=$(echo "$swm_ent" | cut -d: -f1)
	swm_shell=$(echo "$swm_ent" | cut -d: -f7)
	[ -n "$USER" ] && export USER LOGNAME="$USER"
	[ -n "$swm_shell" ] && export SHELL="$swm_shell"
fi

# Errors go to the screen AND the log: hiding stderr in a file makes
# a compositor that refused to start look like a script that did
# nothing at all.  The guests' serial output (stdout) goes to its own
# file: a guest's bytes must not land in the record's stream or on
# the operator's terminal.
# WLR_BACKENDS unset on purpose: wlroots picks DRM on a TTY.
"$SWM_BIN" -f "$SWM_CONF" 2>&1 > "$SWM_SERIAL" | tee "$SWM_LOG"
