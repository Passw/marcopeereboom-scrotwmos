#!/bin/sh
#
# mk-mode-initramfs.sh -- build the initramfs that boots the naked modes.
#
# It reuses the tools already in the dom0 initramfs tree ($DOM0ROOT: sh,
# mount, switch_root, udevd, modprobe) but replaces the init with a boot
# stub that mounts the guest disk (/dev/vda = kaboodle.img) and switch_roots
# into it, running the mode launcher INLINE via `switch_root ... /bin/sh -c`
# so nothing inside the image has to be maintained by hand.
#
# The launcher, per swmmode= on the kernel cmdline:
#   wl   -- bare swm-wl (privsep monitor is the seat server), apps autorun
#   x11  -- Xorg + swm-x11
#   web  -- swm-web
#
# The dom0 init is restored on exit, so this never disturbs the dom0 image.
#
# usage: sudo sh mk-mode-initramfs.sh
# env:   DOM0ROOT  initramfs tree   (default ~/dom0root)
#        OUT       initramfs to write(default ~/naked.initramfs.gz)
set -eu

DOM0ROOT=${DOM0ROOT:-$HOME/dom0root}
OUT=${OUT:-$HOME/naked.initramfs.gz}
[ "$(id -u)" -eq 0 ] || { echo "mk-mode-initramfs: run as root" >&2; exit 1; }
[ -d "$DOM0ROOT" ] || { echo "mk-mode-initramfs: no $DOM0ROOT" >&2; exit 1; }

BAK=$(mktemp /tmp/dom0-init.XXXXXX)
cp "$DOM0ROOT/init" "$BAK"
restore() { cp "$BAK" "$DOM0ROOT/init"; chmod +x "$DOM0ROOT/init"; rm -f "$BAK"; }
trap restore EXIT INT TERM

cat > "$DOM0ROOT/init" <<'BOOT'
#!/bin/sh
# naked-mode boot: mount the guest disk and switch_root into it, launching
# the compositor INLINE (mode from swmmode= on the cmdline).
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
udevd --daemon
udevadm trigger --action=add --type=subsystems
udevadm trigger --action=add --type=devices
udevadm settle || true
modprobe virtio_blk 2>/dev/null; modprobe xfs 2>/dev/null
modprobe virtio_gpu 2>/dev/null; modprobe evdev 2>/dev/null
i=0; while [ ! -e /dev/vda ] && [ "$i" -lt 100 ]; do sleep 0.1; i=$((i+1)); done
mkdir -p /newroot
if ! mount -t xfs /dev/vda /newroot; then
	echo "naked-boot: mount /dev/vda FAILED" > /dev/console; exec sh
fi

RUN='
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sys /sys 2>/dev/null
[ -e /dev/null ] || mount -t devtmpfs dev /dev 2>/dev/null
mount -t tmpfs run /run 2>/dev/null
mount -t tmpfs tmp /tmp 2>/dev/null
mkdir -p /dev/pts /dev/shm /run/scrotwmos
mount -t devpts devpts /dev/pts 2>/dev/null
mount -t tmpfs shm /dev/shm 2>/dev/null
# Re-run udev IN the guest so its own 60-input-id rules tag the input
# devices with ID_INPUT_* -- libinput ignores untagged devices ("no input
# devices") and the backend then fails to start.
modprobe evdev 2>/dev/null
udevd --daemon 2>/dev/null
udevadm trigger --action=add --type=subsystems 2>/dev/null
udevadm trigger --action=add --type=devices 2>/dev/null
udevadm settle 2>/dev/null || true
i=0; while [ ! -e /dev/dri/card0 ] && [ "$i" -lt 60 ]; do sleep 0.1; i=$((i+1)); done
echo "RUN: dri=$(ls /dev/dri 2>/dev/null|tr "\n" " ") input=$(ls /dev/input 2>/dev/null|tr "\n" " ")" > /dev/ttyS0
mode=$(sed -n "s/.*swmmode=\([a-z0-9]*\).*/\1/p" /proc/cmdline)
echo "RUN: mode=$mode" > /dev/ttyS0
# Networking so the browsers can load real web pages: qemu user-net gives
# the guest 10.0.2.15/24 via 10.0.2.2, with DNS at 10.0.2.3.
NIC=$(ls /sys/class/net 2>/dev/null | grep -v lo | head -1)
ip link set "$NIC" up 2>/dev/null
ip addr add 10.0.2.15/24 dev "$NIC" 2>/dev/null
ip route add default via 10.0.2.2 2>/dev/null
printf "nameserver 10.0.2.3\n" > /etc/resolv.conf
echo "RUN: net $NIC $(ip -4 addr show "$NIC" 2>/dev/null | sed -n "s/.*inet //p" | head -1)" > /dev/ttyS0
# Fresh browser profiles each boot (no -snapshot), so no "did not shut down
# correctly" bubble and a clean first render.
rm -rf /home/swm/.mozilla /home/swm/.config/chromium /home/swm/.cache 2>/dev/null
if [ "$mode" = "x11" ]; then
  cat > /etc/scrotwmos.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
program[term]		= xterm
program[edit]		= gvim
program[ff]		= firefox
program[cr]		= chromium https://en.wikipedia.org/wiki/Main_Page
bind[term]		= MOD+Shift+Return
bind[edit]		= MOD+Shift+g
bind[ff]		= MOD+Shift+f
bind[cr]		= MOD+Shift+c
CONF
  # Run the X session as the unprivileged user (uid 1000), not root:
  # chromium refuses to run as root, and a real X login is a user session
  # anyway.  Xorg.wrap is setuid, so the user can start X; allow it off a
  # console.  startx sets up the auth cookie so the session reaches :0.
  mkdir -p /etc/X11
  printf "allowed_users=anybody\nneeds_root_rights=yes\n" > /etc/X11/Xwrapper.config
  install -d -m 0755 -o 1000 -g 1000 /home/swm
  install -d -m 0700 -o 1000 -g 1000 /run/user1000
  echo "RUN: startx as user swm (uid 1000)" > /dev/ttyS0
  setpriv --reuid 1000 --regid 1000 --init-groups \
    env HOME=/home/swm USER=swm LOGNAME=swm XDG_RUNTIME_DIR=/run/user1000 \
    startx /usr/local/bin/swm-x11 -- :0 -nolisten tcp -novtswitch -keeptty \
    > /run/x.log 2>&1 &
  cp=$!; ( sleep 2; tail -n +1 -f /run/x.log ) > /dev/ttyS0 2>&1 &
elif [ "$mode" = "web" ]; then
  # swm-web is the in-browser build of swm (the WM served to a browser).  The
  # demo shows it in a REAL firefox running INSIDE the guest, in a swm-wl
  # session -- so QMP grabs the guest framebuffer (firefox rendering the swm
  # web UI: swm-web opens three terminals, terminal 0 runs a tiled tmux via
  # ~swm/.profile).  No host browser; firefox reaches swm-web over loopback.
  ip link set lo up 2>/dev/null
  U=1000; G=1000
  install -d -m 0755 -o $U -g $G /home/swm
  install -d -m 0700 -o $U -g $G /run/user1000
  install -d -m 0700 -o $U -g $G /run/swm
  # 1) the server, as the user, from its www dir (serves :8080)
  ( cd /usr/local/share/swm-web
    setpriv --reuid $U --regid $G --init-groups \
      env HOME=/home/swm USER=swm LOGNAME=swm XDG_RUNTIME_DIR=/run/user1000 \
      swm-web > /run/web.log 2>&1 ) &
  ( sleep 1; tail -n +1 -f /run/web.log ) > /dev/ttyS0 2>&1 &
  # 2) a swm-wl compositor hosting firefox in kiosk mode at the server
  export SUDO_UID=$U SUDO_GID=$G HOME=/home/swm USER=swm LOGNAME=swm
  export XDG_RUNTIME_DIR=/run/swm XDG_SEAT=seat0
  export SEATD_SOCK=/run/scrotwmos/seat.sock LIBSEAT_BACKEND=seatd
  export LANG=en_US.UTF-8 XKB_DEFAULT_LAYOUT=us
  export WLR_RENDERER=pixman WLR_DRM_NO_MODIFIERS=1 MOZ_ENABLE_WAYLAND=1
  # firefox is spawned by the driver over a keybind (Mod+Shift+f) -- the same
  # reliable path the wl/x11 modes use; program[] supports args (like the
  # chromium example), so kiosk mode + the loopback URL go here.
  cat > /etc/web-wl.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
session_default		= host
program[ff]		= firefox --kiosk http://localhost:8080/
bind[ff]		= MOD+Shift+f
CONF
  swm-wl -f /etc/web-wl.conf <>/dev/tty1 > /run/swm.log 2>&1 &
  cp=$!; ( sleep 1; tail -f /run/swm.log ) > /dev/ttyS0 2>&1 &
elif [ "$mode" = "byol" ]; then
  # BYOL: the user brings up swm-wl on their own Void install with an isolated
  # container session (the sessions model, user-launched, not baked into an
  # appliance image).  The container gets its OWN rootfs image -- the same
  # separate session rootfs the dom0 appliance uses (vdb here) -- not a bind of
  # the live base, so it is a real isolated container, not a copy of the host.
  mount -t cgroup2 cgroup2 /sys/fs/cgroup 2>/dev/null
  install -d -m 0700 -o 1000 -g 1000 /run/swm
  install -d -m 0755 -o 1000 -g 1000 /home/swm
  # Fresh container home each boot on a tmpfs (like the dom0 appliance): the
  # base disk persists, so a leftover browser profile/lock from an earlier run
  # trips the firefox already-running dialog and the chromium restore bubble.
  # (No apostrophes here -- the launcher is one single-quoted string.)
  install -d -m 0755 /srv/work
  mount -t tmpfs -o mode=0755,uid=500001,gid=500001 tmpfs /srv/work
  install -d /srv/rootfs
  modprobe virtio_blk 2>/dev/null; modprobe xfs 2>/dev/null
  i=0; while [ ! -e /dev/vdb ] && [ "$i" -lt 100 ]; do sleep 0.1; i=$((i+1)); done
  # -o nouuid: the container rootfs may be a copy of the base and share its
  # XFS UUID, which xfs otherwise refuses to mount alongside the base.
  mount -t xfs -o nouuid /dev/vdb /srv/rootfs 2>/dev/null && \
    echo "RUN: container rootfs vdb mounted ($(ls /srv/rootfs/opt/scrotwmd 2>/dev/null))" > /dev/ttyS0 || \
    echo "RUN: WARNING vdb mount failed" > /dev/ttyS0
  export SUDO_UID=1000 SUDO_GID=1000 HOME=/home/swm USER=swm LOGNAME=swm
  export XDG_RUNTIME_DIR=/run/swm XDG_SEAT=seat0
  export SEATD_SOCK=/run/scrotwmos/seat.sock LIBSEAT_BACKEND=seatd
  export WLR_RENDERER=pixman WLR_DRM_NO_MODIFIERS=1
  cat > /etc/byol.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
session_default		= host
session_isolation[work]	= container
session_rootfs[work]	= /srv/rootfs
session_daemon[work]	= /opt/scrotwmd/scrotwmd
session_net[work]	= host
session_gpu[work]	= 1
session_uid[work]	= 500001
session_mount[work]	= /srv/work /home/work rw
session_env[work]	= HOME=/home/work
session_env[work]	= USER=work
session_env[work]	= SHELL=/bin/sh
session_env[work]	= TERM=foot
session_env[work]	= LANG=en_US.UTF-8
session_env[work]	= XKB_DEFAULT_LAYOUT=us
session_pids_max[work]	= 512
session_mem_max[work]	= 4G
program[term]		= foot
program[edit]		= gvim
program[ff]		= firefox
program[cr]		= chromium https://en.wikipedia.org/wiki/Main_Page
bind[term]		= MOD+Shift+Return
bind[edit]		= MOD+Shift+g
bind[ff]		= MOD+Shift+f
bind[cr]		= MOD+Shift+c
workspace_session[1]	= work
workspace_session[2]	= work
workspace_session[3]	= work
workspace_session[4]	= work
workspace_session[5]	= work
CONF
  swm-wl -f /etc/byol.conf <>/dev/tty1 > /run/swm.log 2>&1 &
  cp=$!; ( sleep 1; tail -n +1 -f /run/swm.log ) > /dev/ttyS0 2>&1 &
else
  U=1000; G=1000
  install -d -m 0700 -o $U -g $G /run/swm
  install -d -m 0755 -o $U -g $G /home/swm
  export SUDO_UID=$U SUDO_GID=$G HOME=/home/swm USER=swm LOGNAME=swm
  export XDG_RUNTIME_DIR=/run/swm XDG_SEAT=seat0
  export SEATD_SOCK=/run/scrotwmos/seat.sock LIBSEAT_BACKEND=seatd
  export LANG=en_US.UTF-8 XKB_DEFAULT_LAYOUT=us
  export WLR_RENDERER=pixman WLR_DRM_NO_MODIFIERS=1
  cat > /etc/naked-wl.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
session_default		= host
program[term]		= foot
program[edit]		= gvim
program[ff]		= firefox
program[cr]		= chromium https://en.wikipedia.org/wiki/Main_Page
bind[term]		= MOD+Shift+Return
bind[edit]		= MOD+Shift+g
bind[ff]		= MOD+Shift+f
bind[cr]		= MOD+Shift+c
autorun			= ws[1]:foot
CONF
  swm-wl -f /etc/naked-wl.conf <>/dev/tty1 > /run/swm.log 2>&1 &
  cp=$!; ( sleep 1; tail -f /run/swm.log ) > /dev/ttyS0 2>&1 &
fi
wait "$cp"
echo "RUN: compositor exited $?" > /dev/ttyS0
while true; do sleep 3600; done
'
exec switch_root /newroot /bin/sh -c "$RUN"
BOOT
chmod +x "$DOM0ROOT/init"

echo "mk-mode-initramfs: packing $OUT"
# Kernel<->module skew guard: refuse to pack if this root's module tree does
# not match the release of the kernel run-mode boots (stamped by mk-dom0-base).
_kstamp="${KERNEL:-$HOME/dom0.vmlinuz}.krel"
if [ -f "$_kstamp" ]; then
	_krel=$(cat "$_kstamp")
	[ -d "$DOM0ROOT/usr/lib/modules/$_krel" ] || \
	    { echo "mk-mode-initramfs: $DOM0ROOT modules != kernel $_krel; rerun mk-dom0-base.sh" >&2; exit 1; }
fi

( cd "$DOM0ROOT" && find . -print0 | cpio --null -o -H newc | gzip -1 ) > "$OUT"
# cpio errors are visible (no 2>/dev/null); verify the archive is non-empty
# and a valid gzip, or a corrupt initramfs only shows up as a boot failure.
gzip -t "$OUT" 2>/dev/null && [ -s "$OUT" ] || { echo "$(basename "$0"): $OUT is empty or not a valid gzip" >&2; exit 1; }
echo "mk-mode-initramfs: done -> $OUT"
