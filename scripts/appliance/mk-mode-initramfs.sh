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
if [ "$mode" = "x11" ]; then
  export HOME=/root USER=root LOGNAME=root
  cat > /etc/scrotwmos.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
program[term]		= xterm
program[edit]		= gvim
program[ff]		= firefox
program[cr]		= chromium --no-sandbox
bind[term]		= MOD+Shift+Return
bind[edit]		= MOD+Shift+g
bind[ff]		= MOD+Shift+f
bind[cr]		= MOD+Shift+c
CONF
  # Xorg on virtio-gpu via the modesetting driver; no VT switching on this
  # serial-only guest.  Bring X up first, then swm-x11 as the WM on :0.
  Xorg :0 -nolisten tcp -novtswitch -keeptty > /run/x.log 2>&1 &
  xi=0; while [ ! -e /tmp/.X11-unix/X0 ] && [ "$xi" -lt 100 ]; do sleep 0.1; xi=$((xi+1)); done
  echo "RUN: X0 sock=$( [ -e /tmp/.X11-unix/X0 ] && echo up || echo DOWN)" > /dev/ttyS0
  tail -n 40 /run/x.log > /dev/ttyS0 2>&1
  export DISPLAY=:0
  /usr/local/bin/swm-x11 > /run/swmx.log 2>&1 &
  cp=$!; ( sleep 1; tail -f /run/swmx.log ) > /dev/ttyS0 2>&1 &
elif [ "$mode" = "web" ]; then
  export HOME=/root USER=root LOGNAME=root
  # Bring the NIC up so qemu hostfwd (host:18080 -> guest:8080) can reach the
  # server: user-net gives the guest 10.0.2.15/24 via 10.0.2.2.
  NIC=$(ls /sys/class/net 2>/dev/null | grep -v lo | head -1)
  ip link set "$NIC" up 2>/dev/null
  ip addr add 10.0.2.15/24 dev "$NIC" 2>/dev/null
  ip route add default via 10.0.2.2 2>/dev/null
  echo "RUN: nic=$NIC $(ip -4 addr show "$NIC" 2>/dev/null | sed -n "s/.*inet //p" | head -1)" > /dev/ttyS0
  cat > /etc/scrotwmos.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
program[term]		= foot
bind[term]		= MOD+Shift+Return
autorun			= ws[1]:foot
CONF
  # swm-web serves ./www relative to its cwd.
  cd /usr/local/share/swm-web
  swm-web > /run/web.log 2>&1 &
  cp=$!; ( sleep 1; tail -n +1 -f /run/web.log ) > /dev/ttyS0 2>&1 &
else
  U=1000; G=1000
  install -d -m 0700 -o $U -g $G /run/swm
  install -d -m 0755 -o $U -g $G /home/user
  export SUDO_UID=$U SUDO_GID=$G HOME=/home/user USER=user LOGNAME=user
  export XDG_RUNTIME_DIR=/run/swm XDG_SEAT=seat0
  export SEATD_SOCK=/run/scrotwmos/seat.sock LIBSEAT_BACKEND=seatd
  export LANG=en_US.UTF-8 XKB_DEFAULT_LAYOUT=us GDK_BACKEND=wayland
  export WLR_RENDERER=pixman WLR_DRM_NO_MODIFIERS=1
  cat > /etc/naked-wl.conf <<CONF
modkey			= Mod4
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
session_default		= host
program[term]		= foot
program[edit]		= env GDK_BACKEND=wayland gvim
program[ff]		= env MOZ_ENABLE_WAYLAND=1 firefox
program[cr]		= env chromium --ozone-platform=wayland --no-sandbox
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
( cd "$DOM0ROOT" && find . -print0 | cpio --null -o -H newc 2>/dev/null | gzip -1 ) > "$OUT"
echo "mk-mode-initramfs: done -> $OUT"
