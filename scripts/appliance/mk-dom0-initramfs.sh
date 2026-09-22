#!/bin/sh
#
# mk-dom0-initramfs.sh -- build the dom0 (appliance) initramfs.
#
# dom0 boots the static swm-wl as the compositor and brings up an isolated
# `work` container on workspace 1 that carries the apps.  Two things this
# bakes in that the POC needed (see the dom0-init):
#   * WLR_RENDERER=pixman -- the static swm-wl has no GL.
#   * switch_root off the initramfs into a tmpfs -- the container's
#     pivot_root(2) cannot leave the initial ramfs.
#
# It writes the dom0 config (with keybinds for the whole app suite, launched
# INTO the container with the env each app needs) and the dom0 init into the
# initramfs tree, then packs it.  dom0root/init is left as the dom0 init so
# mk-mode-initramfs.sh's backup/restore round-trips cleanly.
#
# usage: sudo sh mk-dom0-initramfs.sh
# env:   DOM0ROOT (default ~/dom0root)  OUT (default ~/dom0.initramfs.gz)
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
# Resolve the invoking user's home: this runs under sudo, where $HOME is
# /root, but the dom0 root and initramfs live in the user's home (mk-dom0-base
# writes them there).
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
DOM0ROOT=${DOM0ROOT:-$_home/dom0root}
OUT=${OUT:-$_home/dom0.initramfs.gz}
[ "$(id -u)" -eq 0 ] || { echo "mk-dom0-initramfs: run as root" >&2; exit 1; }
[ -d "$DOM0ROOT" ] || { echo "mk-dom0-initramfs: no $DOM0ROOT" >&2; exit 1; }

echo "mk-dom0-initramfs: writing dom0 config (app keybinds)"
mkdir -p "$DOM0ROOT/etc/scrotwmos"
cat > "$DOM0ROOT/etc/scrotwmos/dom0.conf" <<'CONF'
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
program[term]		= foot
program[edit]		= gvim
program[ff]		= firefox
program[cr]		= chromium https://en.wikipedia.org/wiki/Main_Page
bind[term]		= MOD+Shift+Return
bind[edit]		= MOD+Shift+g
bind[ff]		= MOD+Shift+f
bind[cr]		= MOD+Shift+c

session_isolation[work]	= container
session_rootfs[work]	= /srv/session-root
session_daemon[work]	= /opt/scrotwmd/scrotwmd
session_net[work]	= host
session_gpu[work]	= 1
session_mount[work]	= /srv/work /home/work rw
session_env[work]	= HOME=/home/work
session_env[work]	= USER=work
session_env[work]	= SHELL=/bin/sh
session_env[work]	= TERM=foot
session_env[work]	= LANG=en_US.UTF-8
session_env[work]	= XKB_DEFAULT_LAYOUT=us
session_pids_max[work]	= 512
session_mem_max[work]	= 4G
session_uid[work]	= 500001
session_color[work]	= #2e8bc0
workspace_session[1]	= work
workspace_session[2]	= work
workspace_session[3]	= work
workspace_session[4]	= work
workspace_session[5]	= work
CONF

echo "mk-dom0-initramfs: installing the dom0 init"
install -m 0755 "$HERE/dom0-init" "$DOM0ROOT/init"

# ip(8) for the container's networking comes from the root's own iproute2
# (mk-dom0-base installs it, musl) -- do NOT copy the host's glibc ip here, or
# the initramfs would carry a glibc binary + loader it cannot even run.
[ -x "$DOM0ROOT/usr/bin/ip" ] || [ -x "$DOM0ROOT/sbin/ip" ] || \
    { echo "mk-dom0-initramfs: no ip(8) in $DOM0ROOT -- rebuild it: sudo sh $HERE/mk-dom0-base.sh" >&2; exit 1; }

# Kernel<->module skew guard: mk-dom0-base stamps the release of the kernel
# run-mode boots ($KOUT.krel); refuse to pack an initramfs whose module tree
# does not match it, or the guest boots that kernel with the wrong modules and
# `modprobe xfs`/virtio silently fail.
_kstamp="${KERNEL:-$_home/dom0.vmlinuz}.krel"
if [ -f "$_kstamp" ]; then
	_krel=$(cat "$_kstamp")
	[ -d "$DOM0ROOT/usr/lib/modules/$_krel" ] || \
	    { echo "mk-dom0-initramfs: $DOM0ROOT modules != kernel $_krel; rerun mk-dom0-base.sh so kernel+modules are one set" >&2; exit 1; }
fi

echo "mk-dom0-initramfs: packing $OUT"
( cd "$DOM0ROOT" && find . -print0 | cpio --null -o -H newc | gzip -1 ) > "$OUT"
# cpio errors are visible (no 2>/dev/null); verify the archive is non-empty
# and a valid gzip, or a corrupt initramfs only shows up as a boot failure.
gzip -t "$OUT" 2>/dev/null && [ -s "$OUT" ] || { echo "$(basename "$0"): $OUT is empty or not a valid gzip" >&2; exit 1; }
echo "mk-dom0-initramfs: done -> $OUT"
