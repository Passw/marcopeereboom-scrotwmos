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
# The dom0 appliance boots to its compositor through the EFI stub.
#
# test_stub.sh proves the stub's crypto/chainload with a stand-in payload; this
# proves the whole appliance: the `host` UKI (the appliance's own kernel with
# the dom0 initramfs-as-OS compiled in -- the fully-static swm-wl as PID 1, its
# xkb/font data, no shell, no init) is a real EFISTUB PE, and swmstub decrypts,
# authenticates and LoadImage/StartImages it into a running compositor.
#
# We seal that PE with mkkeys under one username+password slot, lay it on a
# removable-path FAT ESP with swmstub.efi + keys.wrap, boot under qemu/OVMF,
# drive the stub's console, and wait for swm-wl's OWN bring-up line -- proof
# the whole path ran: stub -> unlock -> decrypt+authenticate -> LoadImage ->
# StartImage -> EFISTUB -> Linux -> initramfs -> swm-wl PID 1 -> its PID-1
# bringup (mounts, seat env) -> privsep drop to _swm -> DRM+libinput backends
# up (libudev-zero scanning /sys, the coldplug path) -> the
# Wayland display is served.  Reaching that line means the fully-static dom0
# came up on virtio-gpu + virtio-input, not just that the kernel booted.
#
# The boot carries the real M7 handoff (mkkeys seals a disk key, so the stub
# serves its appended initrd).  So we assert what verify-appliance-usb.sh
# asserts of it (handoff_check.sh): the kernel took and freed the initrd and
# the monitor consumed /swm-handoff with no other "monitor keys:" line.
# Then a dump of all guest RAM, taken once the compositor is up, is scanned
# for the handoff's secrets: no payload, one master (the monitor's), and no
# disk key (this boot maps no swmdata, and the monitor wiped its copy).
#
# The boot runs behind an Intel vIOMMU (qemu_console --viommu), and the
# virtio disk and GPU map their DMA through it.  So we assert what the host
# fragments set (iommu_check.sh): VT-d on with no cmdline word, the default
# domain translated and strict, interrupts remapped, and no DMA fault.
#
# And the dom0 runs no program of its own: the world's config asks for
# an autorun, a bar_action and a session with no isolation, and once the
# compositor is up the driver presses the keys for a terminal on the host
# session and for the search menu.  Each is refused on the console, the
# compositor says it runs under its filter, PID 1 says the flags
# /dev got, and no fork reaches an exec.
#
# Then a second boot on qemu's std VGA alone, a GPU the dom0 has no driver
# for: the compositor comes up on simpledrm, over OVMF's framebuffer.
# Each boot opens F9 and its screendump is read: the IOMMU and a shared
# group under the vIOMMU, "none" without one.
#
# usage: sh test_host_boot.sh
#   env: FLAVOR  kernel flavor to boot (default host)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STUB="$ROOT/build/swmstub/swmstub.efi"
DRIVER="$ROOT/build/regress/qemu_console"
MKKEYS="$ROOT/build/regress/mkkeys"
SCAN="$ROOT/build/regress/handoff_scan"
PPM="$ROOT/build/regress/ppm_region"
OUT="$ROOT/build/kernel"
FLAVOR="${FLAVOR:-host}"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-180}"		# bcrypt + AEAD over a 14M image + boot to
					# /init, TCG-slow on a shared CI box
TEST_USER=marco
TEST_PASS='correct horse battery staple'	# never echoed; must not leak

. "$ROOT/regress/tally.sh"
. "$ROOT/regress/handoff_check.sh"
. "$ROOT/regress/iommu_check.sh"
PLAN=33

[ -f "$STUB" ]   || skip "no swmstub.efi (make check-stub, or make -C bin/swmstub RELEASE_KEY=test)"
[ -x "$DRIVER" ] || skip "no qemu_console driver (make -C regress)"
[ -x "$MKKEYS" ] || skip "no mkkeys (make -C regress)"
[ -x "$SCAN" ] || skip "no handoff_scan (make -C regress)"
[ -x "$PPM" ] || skip "no ppm_region (make -C regress)"
[ -f "$OUT/index" ] || skip "no kernel artifacts (build with: make kernel-host)"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"

# The host blob, found through the signed index (its presence there is also
# proof make kernel-host signed and indexed it).  Skip -- do not fail -- when the host
# flavor was not built: check-kernel builds guest-std, kernel-host builds host.
LINE=$(grep "^$FLAVOR " "$OUT/index" | head -1)
[ -n "$LINE" ] || skip "no '$FLAVOR' flavor in the kernel index (build with: make kernel-host)"
BLOB="$OUT/$(echo "$LINE" | awk '{print $4}')"
[ -f "$BLOB" ] || skip "kernel index names $BLOB but it is missing (rebuild: make kernel-host)"

# ── unit: the host blob is a real EFISTUB PE ────────────────────────
# Cheap, and it catches a kernel config regression that drops EFI_STUB
# without paying for a three-minute qemu boot to discover it.  An x86 bzImage
# built with CONFIG_EFI_STUB is a PE32+: "MZ" at 0, and the little-endian
# offset at 0x3c points at the "PE\0\0" signature.
MAGIC=$(dd if="$BLOB" bs=1 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n')
if [ "$MAGIC" = "4d5a" ]; then
	pass "host kernel carries the DOS/MZ header (a PE image)"
else
	fail "host kernel is not a PE image (magic=$MAGIC, want 4d5a)"
fi

PEOFF=$(od -An -tu1 -j 60 -N 4 "$BLOB" 2>/dev/null | tr -s ' ' | \
	awk '{print $1 + $2*256 + $3*65536 + $4*16777216}')
PESIG=$(dd if="$BLOB" bs=1 skip="${PEOFF:-0}" count=4 2>/dev/null | od -An -tx1 | tr -d ' \n')
if [ "$PESIG" = "50450000" ]; then
	pass "host kernel has the PE\\0\\0 signature (EFISTUB, LoadImage-able)"
else
	fail "host kernel has no PE signature at 0x$( printf %x "${PEOFF:-0}" ) (got '$PESIG')"
fi

# ── boot: seal the host PE and chainload it through the stub ─────────
WORK=$(mktemp -d "${TMPDIR:-/tmp}/hostboot.XXXXXX")
# The RAM dump holds whatever the guest held (the master): on disk in
# /var/tmp, not in a tmpfs /tmp, and deleted after the scan and on any exit.
RAM=$(mktemp -d /var/tmp/hostboot-ram.XXXXXX)
cleanup() { rm -rf "$WORK" "$RAM" 2>/dev/null; }
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$WORK/esp/EFI/BOOT"
cp "$STUB" "$WORK/esp/EFI/BOOT/BOOTX64.EFI"
# mkkeys writes keys.wrap AND seals the host kernel at this world's derived
# boot-blob filename, so the stub finds the same name it computes from the
# master -- the installer's provisioning path, exercised here as a fixture.
# The world has a home key too (SWM_HOME_OUT1), so the stub's home path, the
# handoff's home field and the monitor's held copy all run; the raw dump the
# fixture writes is deleted at once, nothing here opens a home.  The world's
# config (SWM_CONFDIR) is the package's dom0.conf with allow_hotplug on --
# the image's own has it off, so the dom0 logging it allowed proves the
# world's dom0.conf replaced the image's -- and an fstab with one probe
# line, a device that does not exist: the image has no fstab, so the
# dom0's failed mount of the probe proves the served fstab is the one PID
# 1 read.  (The hostname rides in the same archive; it is not logged, so
# the world is not named on the console.)
#
# The config asks the dom0 to run a program of its own each way it could,
# and the dom0 refuses each (doc/appliance-os.md, "Three programs"): at start,
# an autorun, a bar_action and a session with no isolation; once up, the
# keys spawn a terminal on the host session and open the search menu.
# The start's refusals and the probe's failed mount raise the guru's band,
# and a band has every key until Esc has continued every alert: guru_grab off, so
# the keys reach their bindings (the band's grab is test_guru_band's).
mkdir -p "$WORK/conf"
cat > "$WORK/conf/$TEST_USER.conf" <<CONF
modkey			= Mod1
session_default		= host
bar_font		= Terminus:pixelsize=16
allow_hotplug		= 1
guru_grab		= 0
autorun			= ws[1]:/usr/local/bin/swm-vmm
bar_action		= /usr/local/bin/swm-vmm
session_isolation[plain] = none
session_daemon[plain]	= /usr/local/bin/swm-vmm
CONF
PROBE_DEV=/dev/swm-config-probe
printf '%s /srv/probe xfs ro\n' "$PROBE_DEV" > "$WORK/conf/$TEST_USER.fstab"
printf 'hostboot\n' > "$WORK/conf/$TEST_USER.hostname"
SWM_CONFDIR="$WORK/conf" SWM_WPASS1="$TEST_PASS" SWM_HOME_OUT1="$WORK/home.key" \
    "$MKKEYS" -m "$WORK/esp/keys.wrap" "$WORK/esp" "$TEST_USER" "$BLOB" \
	|| { fail "mkkeys could not seal the host kernel onto the ESP"; tally_done; }
rm -f "$WORK/home.key"

KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
# The VM's memory: the stub holds the sealed blob and its decryption,
# and the kernel's EFI stub unpacks the image (80 MB with the GPU drivers)
# below its limit; qemu_console's 256 MB --esp default no longer holds
# them.  The other appliance legs give 3072; 1024 keeps the RAM scan short.
MEM="--mem 1024"

cp "$OVMF_VARS" "$WORK/vars.fd"
LOG="$WORK/boot.log"
# swm-wl serves its Wayland socket (main.c:9682).  On the dom0 the diagnostics
# stay on the serial console (capture_diagnostics does not redirect for PID 1),
# so this reaches serial -- proof the whole path ran: swm-wl booted as PID 1,
# privsep-dropped to _swm, the DRM backend came up (libudev-zero scanning /sys
# found the virtio-gpu), a wlr_output was modeset, and the display is served.
INIT_MARK="Running on Wayland display"
# The dom0 closes its boot coldplug window a few seconds after the display
# comes up, and says whether runtime hotplug is allowed: the test waits for
# the whole of that line as the world's dom0.conf has it (the image's says
# refused, and the boot times out).
HOTPLUG_MARK="runtime hotplug allowed (allow_hotplug=1)"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 45)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars.fd" $KVM $MEM --viommu \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "$HOTPLUG_MARK" --timeout "$BOOT_SECS" \
    --move --wait 2 \
    --key "alt shift ret" --wait 2 --key "alt shift slash" --wait 2 \
    --key "alt f9" --wait 2 --keyshot "$WORK/f9.ppm" \
    --memdump "$RAM/ram.elf" \
    --key esc --wait 1 --key "alt f10" --wait 2 --key ret --wait 2 \
    --type-env SWM_TEST_PASS --key ret --wait 2 \
    --key "alt shift delete" --wait 2 --keyshot "$WORK/lock.ppm" \
    --key "alt shift delete" --wait 1 \
    --type-env SWM_TEST_PASS --key ret --wait 3 \
    > "$LOG" 2>"$WORK/drv.log"
RC=$?

grep -aqF "ACCESS GRANTED" "$LOG" 2>/dev/null \
	&& pass "swmstub: the correct credential unlocked the world master" \
	|| { sed 's/^/    /' "$LOG" 2>/dev/null | tail -20; \
	     fail "swmstub: correct credential did not unlock the host image"; }

# The kernel banner alone would pass with a broken initramfs or a dead
# backend; the Wayland-display line proves swm-wl booted as PID 1 AND brought
# up DRM+libinput (libudev-zero over /sys) and served the display.
[ $RC -eq 0 ] && grep -aqF "$INIT_MARK" "$LOG" 2>/dev/null \
	&& pass "swmstub: booted the dom0 UKI to swm-wl serving Wayland (EFISTUB)" \
	|| { sed 's/^/    /' "$LOG" 2>/dev/null | tail -30; \
	     sed 's/^/    /' "$WORK/drv.log" 2>/dev/null | tail -3; \
	     fail "swmstub: the dom0 UKI did not reach a running compositor (rc=$RC)"; }

# The keyboard must actually work, not just the display: swm-wl serves the
# Wayland socket even if the keymap failed, so assert the keymap loaded (a
# missing/corrupt keymap.xkb, or a lost fallback, is a silent no-input brick).
if grep -aqE "could not build an xkb keymap|precompiled keymap failed to load" "$LOG" 2>/dev/null; then
	sed 's/^/    /' "$LOG" 2>/dev/null | tail -15
	fail "swm-wl: keymap did not load -- the keyboard would be dead"
else
	pass "swm-wl: the keymap loaded (keyboard live)"
fi

# The IOMMU: on, translated and strict from the fragments, not a cmdline.
WHY=$(iommu_why "$LOG")
[ -z "$WHY" ] \
	&& pass "the dom0 kernel runs VT-d strict, remapped, with no DMA fault" \
	|| { grep -aE 'iommu:|DMAR' "$LOG" | head -20 | sed 's/^/    /'; \
	     fail "the IOMMU: $WHY"; }

# The world's config: its fstab, not the image's, is the one PID 1 read.
grep -aqF "dom0 init: mount $PROBE_DEV" "$LOG" 2>/dev/null &&
    grep -aqF "runtime hotplug allowed (allow_hotplug=1)" "$LOG" 2>/dev/null \
	&& pass "the world's dom0.conf and fstab replaced the image's" \
	|| { grep -a 'dom0 init:' "$LOG" | head -10 | sed 's/^/    /'; \
	     fail "the world's config did not reach the dom0"; }

# The dom0 runs no program of its own: each way the config asked, refused,
# in the dom0's words, and nothing forked that got as far as an exec.
NOTHING="the dom0 runs no program of its own; refused"
for _r in "autorun: $NOTHING" "bar_action: $NOTHING" \
    "session plain: a daemon with no isolation: $NOTHING" \
    "spawn_custom: 'term' routes to session host, which has no daemon: $NOTHING" \
    "search: $NOTHING"; do
	if grep -aqF "$_r" "$LOG" 2>/dev/null; then
		pass "the dom0 refused: ${_r%%: *}"
	else
		grep -aE 'refused|execvp|spawn' "$LOG" | head -10 |
		    sed 's/^/    /'
		fail "the dom0 did not refuse: ${_r%%: *}"
	fi
done
# And the kernel holds it: the compositor cannot exec at all, an ELF it
# wrote to a memfd included; and /dev, which no user-namespace test can
# mount, is nosuid,noexec.  virtio-gpu-pci is no VGA device and OVMF's
# framebuffer is not its BAR, so it has neither boot_vga nor boot_display:
# the dom0 names no display GPU and gives no render node out (a glass
# iGPU has boot_vga; its render node's mode is the glass checklist's).
for _r in "dom0: the compositor runs under its filter (exec, ptrace, bpf, mounts, namespaces, io_uring refused; a DRM ioctl off its list kills)" \
    "dom0 init: mounted /dev (devtmpfs,nosuid,noexec)" \
    "dom0 init: no display GPU named" \
    "dom0: renderer pixman" \
    "dom0: first frame"; do
	if grep -aqF "$_r" "$LOG" 2>/dev/null; then
		pass "$_r"
	else
		grep -a 'dom0' "$LOG" | head -10 | sed 's/^/    /'
		fail "no line: $_r"
	fi
done
# The screen VM (doc/design-gfx-all-vm.md, decision 19): virtio-gpu is
# no display GPU on i915, so the monitor makes no start, says why once,
# and raises the band that says so, #08030008; no start fails, so no
# backoff band (#08030005) and no end band (#08030004).  The compositor
# drew under its DRM call list: had it made a GPU context or another
# ioctl off the list, the kernel would have killed it, and the monitor
# would have said so.
if grep -aqF "screen: not started: no display GPU on i915" \
    "$LOG" && grep -aqF "#08030008" "$LOG" &&
    ! grep -aqE "screen: started|#08030005|#08030004" "$LOG"; then
	pass "no i915: no screen VM, said once, its band, no start, no backoff"
else
	grep -aE 'screen:|#0803' "$LOG" | head -8 | sed 's/^/    /'
	fail "no i915: the screen VM's start was not refused once, banded"
fi
if [ "$(grep -acF "screen: not started:" "$LOG")" -eq 1 ] &&
    ! grep -aqF "monitor: swm-wl crashed" "$LOG"
then
	pass "the screen's refusal said once; swm-wl never crashed (its filter)"
else
	grep -aE 'screen: not started|swm-wl crashed' "$LOG" | head -5 |
	    sed 's/^/    /'
	fail "the screen's refusal said more than once, or swm-wl crashed"
fi

# Every exec-failure line a fork of these would leave: autorun's, a
# spawn's, the search menu's, bar_action's, and a session daemon's exit.
EXECFAIL="spawn: execvp|: exec '|bar_action: exec|execve failed"
if grep -aqE "$EXECFAIL" "$LOG" 2>/dev/null; then
	grep -aE "$EXECFAIL" "$LOG" | head -5 | sed 's/^/    /'
	fail "the dom0 forked a program that tried to exec"
else
	pass "the dom0 forked no program that tried to exec"
fi

# The handoff: served as the initrd, unpacked, freed, consumed by the monitor.
WHY=$(handoff_why "$LOG")
[ -z "$WHY" ] \
	&& pass "the boot handoff initrd was unpacked, freed and consumed" \
	|| { grep -a 'monitor keys:' "$LOG" | sed 's/^/    /'; \
	     fail "the boot handoff: $WHY"; }

# All guest RAM, once the compositor is up: no copy of the handoff survives
# but the monitor's master and its held home key, and no disk key (no swmdata
# is mapped here, and no home).
WHY=$(SWM_WPASS="$TEST_PASS" ram_why "$SCAN" "$RAM/ram.elf" "$WORK/esp" \
    "$TEST_USER" 0 1)
[ -z "$WHY" ] \
	&& pass "guest RAM: no handoff copy, the monitor's master only" \
	|| fail "guest RAM: $WHY"

# F9 on the glass, behind the vIOMMU: MOD+F9 drew the
# IOMMU line as "VT-d, 1 unit" -- its last three cells lit (to x 208 at
# 1280x800, 8-pixel cells from x 8) and dark past them -- and the two non-bridge
# functions of the ICH9 device (00:1f.2, 00:1f.3), one group, marked
# shared (x 624..672).  The panel's body line i is at y 64 + 16 * i (its
# iommu line, 2, at 96..112).  Its rows are not fixed: the GPU part, of
# as many lines as the panel says it drew ("panel 9: gpu part N lines",
# in the console's log), starts two lines under the approval ("panel 9:
# approve line N"), then the ME's note ("panel 9: note N lines",
# none when not said) and a line under it, then the devices' header, then
# the seven devices, 00:1f.2 and 00:1f.3 the last two.
# dark: ppm_region's share under its band (exit 1), not an error (2).
dark() {
	"$PPM" "$@" 0.01 100 >/dev/null 2>&1
	[ $? -eq 1 ]
}
f9_ok() {
	"$PPM" "$1" $(($2 - 24)) 96 "$2" 112 1 100 >/dev/null 2>&1 &&
	    dark "$1" "$3" 96 1270 112
}
# The y of the device row d (1..7) on a boot whose log is $1, or nothing.
f9_dev_y() {
	_a=$(grep -a 'panel 9: approve line [0-9]*' "$1" | tail -1 |
	    sed 's/.*panel 9: approve line \([0-9]*\).*/\1/')
	_n=$(grep -a 'panel 9: gpu part [0-9]* lines' "$1" | tail -1 |
	    sed 's/.*panel 9: gpu part \([0-9]*\) lines.*/\1/')
	_m=$(grep -a 'panel 9: note [0-9]* lines' "$1" | tail -1 |
	    sed 's/.*panel 9: note \([0-9]*\) lines.*/\1/')
	[ -n "$_a" ] && [ -n "$_n" ] &&
	    echo $((64 + 16 * (_a + 2 + _n + ${_m:-0} + 1 + $2)))
}
_y=$(f9_dev_y "$LOG" 6)
f9_ok "$WORK/f9.ppm" 208 212 && [ -n "$_y" ] &&
    "$PPM" "$WORK/f9.ppm" 624 "$_y" 672 $((_y + 32)) 1 100 >/dev/null 2>&1 \
	&& pass "F9 under VT-d: the IOMMU and its unit, a shared group marked" \
	|| fail "F9 under VT-d: not the IOMMU line or no shared mark (f9.ppm)"

# The trusted path (doc/design-gfx-all-vm.md, decision 8), on qemu's
# keyboard, a real one: F10's lock takes the world's password at once
# and unlocks; the lock key raises the lock again, and the key pressed
# under it reaches dom0, not the field (nothing is refused); the lock shows
# the world's mark, which the monitor derived from the master it holds,
# in one of the mark's eight colors (lib/libsession/world_mark.c), a
# color the lock has nowhere else; the password typed at it unlocks.
said() {
	grep -aqF "$1" "$LOG" 2>/dev/null
}
count() {
	grep -acF "$1" "$LOG" 2>/dev/null
}
said "panel 10: locking the screen" &&
    [ "$(count "lock: the screen is unlocked")" -ge 1 ] &&
    ! said "lock: the password was refused" \
	&& pass "F10's lock takes the world's password at once" \
	|| fail "F10's lock: the password typed at it did not unlock"
[ "$(count "spawn_custom: lock: the dom0's own lock")" = 2 ] &&
    [ "$(count "lock: the screen is locked")" = 2 ] \
	&& pass "the lock key locks; under the lock it reaches dom0 alone" \
	|| fail "the lock key did not lock, or locked twice"
# The cursor's tag goes on the cursor plane (wl_cursor.c): virtio-gpu
# has one, and once the mouse moved the arrow is on it, with no band.
said "cursor: output Virtual-1 takes the cursor plane" &&
    ! said "refused the cursor plane" \
	&& pass "virtio-gpu: the cursor on its cursor plane, no band" \
	|| fail "virtio-gpu: the cursor not on its plane, or a band"
_mark=
for _c in ff4040 ff9933 ffee44 44eeff 5588ff bb66ff ff66cc ffffff; do
	[ "$("$PPM" -f -c "$_c" "$WORK/lock.ppm" 2>/dev/null)" != "-1 -1" ] &&
	    [ -f "$WORK/lock.ppm" ] && _mark=$_c
done
said "monitor: the world's mark sent" && said "lock: the world's mark came" &&
    [ -n "$_mark" ] \
	&& pass "the lock shows the world's mark, from the monitor" \
	|| fail "the lock shows no world's mark (lock.ppm)"
[ "$(count "lock: the screen is unlocked")" = 2 ] \
	&& pass "the world's password unlocks the lock the lock key raised" \
	|| fail "the world's password did not unlock the lock key's lock"

# The password must never appear on the console, on any path.
if grep -aqF "$TEST_PASS" "$LOG" 2>/dev/null; then
	fail "swmstub: the password was echoed to the console -- LEAK"
else
	pass "swmstub: the password was never echoed (no leak)"
fi

# ── boot again: a GPU the dom0 has no driver for ───────────────────────
# qemu's std VGA alone (qemu_console --vga-std): the dom0 has no bochs
# driver, so it draws on the framebuffer OVMF left, through simpledrm
# (host.fragment.x86_64's GPUs), as on a machine whose GPU it does not
# drive.  The kernel says simpledrm took the framebuffer, and swm-wl
# serves its display on it.
cp "$OVMF_VARS" "$WORK/vars.fd"
VLOG="$WORK/vga.log"
SWM_TEST_PASS="$TEST_PASS" timeout $((BOOT_SECS + 45)) "$DRIVER" \
    --esp "$WORK/esp" --ovmf "$OVMF" --vars "$WORK/vars.fd" $KVM $MEM --vga-std \
    --expect "username: " --send "$TEST_USER" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "$INIT_MARK" --timeout "$BOOT_SECS" \
    --move --wait 2 \
    --key "alt f9" --wait 2 --keyshot "$WORK/vf9.ppm" \
    > "$VLOG" 2>"$WORK/vdrv.log"
RC=$?
[ $RC -eq 0 ] && grep -aqF "$INIT_MARK" "$VLOG" 2>/dev/null &&
    grep -aqE '\[drm\] Initialized simpledrm ' "$VLOG" 2>/dev/null \
	&& pass "a GPU with no driver: swm-wl serves its display on simpledrm" \
	|| { grep -aE 'drm|simple|Wayland|backend' "$VLOG" | tail -15 |
	     sed 's/^/    /'; \
	     fail "a GPU with no driver: no display on simpledrm (rc=$RC)"; }

# dom0 draws with pixman alone, on simpledrm too, under its DRM call
# list; no screen VM, said, its band.
grep -aqF "dom0: renderer pixman" "$VLOG" &&
    grep -aqF "dom0: first frame" "$VLOG" &&
    grep -aqF "screen: not started: no display GPU on i915" "$VLOG" &&
    grep -aqF "#08030008" "$VLOG" \
	&& pass "simpledrm: pixman drew a frame; no screen VM, its band" \
	|| { grep -aE 'dom0:|screen:' "$VLOG" | tail -8 | sed 's/^/    /'; \
	     fail "simpledrm: no pixman frame, or no screen VM refusal"; }

# simpledrm has no cursor plane: no tag, said in the log, and no band,
# which would take the keys F9 needs below (doc/design-gfx-all-vm.md,
# "The cursor tag").
grep -aqE "cursor: output [^ ]+ has no cursor plane" "$VLOG" &&
    ! grep -aqF "#07020001" "$VLOG" \
	&& pass "simpledrm: no cursor plane, said in the log, no band" \
	|| fail "simpledrm: no cursor plane line, or a band"

# F9 with no IOMMU: "none: every device can reach all memory", lit to x
# 424 and dark past it, and none of the seven devices' rows marked
# shared (their rows read from the log, as above).
_y=$(f9_dev_y "$VLOG" 1)
f9_ok "$WORK/vf9.ppm" 424 432 && [ -n "$_y" ] &&
    dark "$WORK/vf9.ppm" 616 "$_y" 1270 $((_y + 7 * 16)) \
	&& pass "F9 with no IOMMU: says every device can reach all memory" \
	|| fail "F9 with no IOMMU: not its line, or a mark (vf9.ppm)"

tally_done
