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

#
# test_vm_gpu.sh -- the VM's GPU device under a real guest kernel
# (doc/design-vm-gpu.md): the no-GPU path, and a 3D path's front
# with the fake vmm-gfx as its peer.  The guest-std blob boots
# with an initramfs of one program, regress/vgpu_client.c as /init: the
# kernel unpacks it over the blob's own, so the guest runs the client
# and no agent.  Through the guest's virtio-gpu driver, on the no-GPU
# path, the client sets a 640x480 mode on a dumb buffer of one color,
# fills it with a second, flushes it as damage, and powers the guest off.
#
#   1. swm-vmm -G none: the driver probes the device as swm-vmm offers
#      it (no 3D, no EDID, no blobs, one scanout, no capsets); the
#      client's line; the VMM's clean exit; and the pixel window holds
#      the second color, which only the damage flush carries, in all
#      640x480 pixels at stride 640 * 4, and the word after them is 0;
#      KVM's quirks left as they are (no line says any turned off).
#      Then the client writes 1 MiB to its bus port while dom0 (here
#      vm_wire_test) reads none of it for a second from its first byte,
#      as dom0 reads none of a VM's bus while an EXPORT is out
#      (doc/design-vm-frames.md): every byte comes in order once read,
#      the writes waited the second out, and meanwhile the guest's timer
#      ticked and its GPU device answered a fenced cursor update each
#      tick within 50 ms: the VMM's loop runs on while its relay to
#      dom0 waits.
#   2. swm-vmm with no -G: no device, so no card for the client; the
#      window holds nothing; the guest still powers off clean.  The
#      pixels of 1 come from the device.
#   3. QEMU -M microvm with virtio-gpu-device, EDID off, on the modern
#      virtio-mmio transport (the driver needs VERSION_1, which the
#      legacy one, microvm's default, cannot offer): the same kernel's
#      probe says the same of QEMU's device, so the lines of 1 are the
#      driver's, not this test's reading of them; and the client draws.
#   4. The agent's own guest, launched as a VM session (vm_wire_test
#      -s): its VMM gets -G none, as every VM does.  The driver probes
#      the device, the compositor opens it in place of the window and
#      draws into its buffers with pixman, the agent answers the bus,
#      and the session ends clean.  PID 1 gave the render node to the
#      session's uid and found it in the /sys it mounted; the
#      compositor reads no 3D capset off the device, says so and tries
#      no GLES2 (doc/design-vm-guest-gpu.md).
#      Then the same session with -G nctx and -G venus, the fake
#      vmm-gfx its peer as in 5: the device's one capset, the node the
#      session uid's and found in the /sys PID 1 mounted, and the
#      compositor's "gpu: native context" or "gpu: venus".  The fake
#      answers each command but never takes a request, and at the end
#      the shared page's sequence number and the ring's head and
#      status are still 0, the alive bit unset: on native context iris
#      asks the host and libvdrm's wait ends at its bound,
#      the GPU device lost; on Venus zink's Vulkan, the Venus driver,
#      makes its ring and its watchdog sees no host; either way, said,
#      then "renderer pixman (no GLES2 on the render node)", and the
#      guest's whole life within 30 seconds, never a hang
#      (doc/design-vm-guest-gpu.md).
#   5. swm-vmm -G nctx -R, its peer regress/vgfx_fake.c as a host process
#      that runs vm_wire_test with the other end of the socket: the
#      driver probes the device as the 3D path offers it (VIRGL, blobs,
#      the host-visible region, context init; no scanout, so no KMS; one
#      capset, DRM, from the fake's setup); the client's context of Venus
#      refused by its own kernel (EINVAL), as the device did not list
#      it, and its context of DRM made and seen by the fake; the fake
#      read every message with room for a descriptor and found none, and
#      nothing that broke the protocol.  The mappings
#      (doc/design-vmm-gfx.md): the VMM says the KVM quirks it
#      turned off; the shared page mapped, a memfd of the fake's; the word
#      the guest wrote at its end read by the fake from that memfd once
#      the guest closed the page; and a second blob mapped where the
#      first was, its range free again: the fake gave two descriptors.
#   6. The same with no GPU device (vm_wire_test -s -W): the compositor
#      maps the pixel window, as a VM with no device does.
#  6b. The same, regress/win_copy.c as /init: a 4K frame copied into
#      the window through /dev/mem at most 10% slower than into RAM.
#   7. swm-vmm -G nctx -R with the real vmm-gfx as its peer (the argument,
#      the musl root's; doc/design-vmm-gfx.md), on a host whose
#      display GPU is Intel's on i915: vmm-gfx in a user and mount
#      namespace of its own whose /dev/dri holds that render node alone,
#      as the monitor's jail will hold it.  The driver sees the capset
#      of i915's native context; the client's context made; its shared
#      page made and 20 requests of contexts and 20 of VMs on it fenced,
#      those past 16 of each refused by virglrenderer.patch (vmm-gfx's
#      log says so), the file's default context the first of the 16
#      contexts; the page mapped, and in it vmm-gfx's responses, 15
#      contexts made and 5 refused, 16 VMs made and 4 refused, read by
#      the guest; and vmm-gfx ends 0 when the VMM hangs up, nothing
#      refused and no call off its list.
#      Else said and skipped.  5's client does the same on the fake.
#   8. The same with -G venus (doc/design-vmm-gfx.md): the driver
#      sees Venus's capset alone; the client's Venus context made, DRM
#      refused; its ring blob made (a memfd vkr makes, sealed by
#      vmm-gfx), a reply stream and a ring on it, the ring ended, and a
#      command naming a blob the context lacks, fenced; the ring blob
#      mapped, the memfd vmm-gfx sealed; then the ring and its reply
#      stream mapped, and the frame blob: four maps.  vmm-gfx's last
#      line counts that one failed command alone and the four maps, and
#      it ends 0, no call off Venus's list.  Else said and skipped, as 7.
#   9. The agent's session of 4 on -G nctx, the fake hanging up at the
#      guest's first SUBMIT, its first request, as a vmm-gfx that dies
#      while the compositor's Mesa waits on it
#      (doc/design-vm-guest-gpu.md): the VMM sees its vmm-gfx
#      gone and ends the device; libvdrm's wait ends at its bound, the
#      GPU device lost, said; the compositor lives on, on pixman, and
#      answers the bus to its clean end; the guest boots once and powers
#      off, never reboots.
#  10. The same on -G venus, the fake hanging up at the second SUBMIT,
#      once the Venus driver has its ring: its watchdog sees the ring
#      not alive, the device lost, said; the rest as 9.
#  11. The agent's own guest with the real vmm-gfx as in 7, -G nctx
#      (doc/design-vm-guest-gpu.md): the compositor's "gpu: native
#      context", "renderer gles2 (virtio_gpu)" and iris's GL_RENDERER,
#      Intel's, the host's own name (on an Intel Rocket Lake GT1,
#      8086:4c8b, exactly "Mesa Intel(R) Graphics (RKL GT1)").  A
#      client, regress/vm_color_client.c, spawned in the session, draws
#      a known color at each frame callback, and a frame the guest sends
#      holds it.  Then, the session held, vmm-gfx killed: the VMM sees it
#      gone and ends the device; the client draws on and dom0 resizes the
#      output, frames drawn on the dead host's device, until the guest's
#      Mesa says the GPU device lost and the compositor that wlroots
#      told it so; the last frame kept, the window holding the client's
#      color as dom0 lets go; and the compositor still answers SHUTDOWN,
#      the guest powering off, never rebooting.  Else said and skipped,
#      as 7.  vmm-gfx's memory, as the monitor's cgroup for it counts it
#      (doc/design-vmm-gfx.md, "When vmm-gfx ends"): vmm-gfx in a cgroup
#      of its own under scrotwm-gfx, made with sudo as the monitor makes
#      one; its shmem (memory.stat), the GEM objects' pages, read just
#      before the kill and again once vmm-gfx is gone: still counted, the
#      blobs the VMM maps, and no more than before; and once the VMM has
#      exited, under 1 MiB: its exit dropped the mappings, the GEM
#      objects freed.  Without sudo, said and skipped.
#  12. The same on -G venus: zink's GL_RENDERER, "zink Vulkan" and the
#      Venus driver's device name of the host's GPU, "Virtio-GPU Venus
#      (Intel(R) ..." (on one, "(Intel(R) Graphics (RKL GT1))"); the
#      Venus driver's lost line.
#  13. The VMM killed with its mappings live, vmm-gfx alive, on -G nctx
#      and -G venus: the session of 11 and its client, vmm-gfx in its
#      cgroup, its shmem counted while the client draws; then, let go,
#      vm_wire_test kills the VMM (-k): vmm-gfx ends on the hang-up, and
#      its cgroup's shmem falls under 1 MiB: the process's exit dropped
#      every mapping, and the GEM objects are freed.  Without sudo, said
#      and skipped.
#  14. The screen VM's image (doc/design-gfx-all-vm.md) on the
#      fake: swm-screen, PID 1, answers dom0 on minor 9, opens its render
#      node, finds no host, says so, and powers the VM off within 30 s.
#      It needs the screen blob (make kernel, x86_64).
#  15. The screen VM on the real vmm-gfx, the screen's (-F, -I), the
#      host's GPU: dom0's part played (vm_wire_test -S, screen_d0.c), a
#      buffer of the host's i915, one color, imported and drawn over a
#      linear output three times, each frame exported and read: every
#      frame the import's color, and vmm-gfx refused no resource of the
#      guest's (the import's handle kept in the guest's context: closed,
#      its resource left the context, and every draw of it was refused).
#      It needs what 7 needs and the screen blob.
#
# Needs /dev/kvm, cpio, vgfx_fake and the guest-std blob (make kernel); 3
# needs qemu-system-x86_64 and skips its 4 asserts without it; 7, 8, 11,
# 12 and 13 need vmm-gfx (make musl-dom0), an Intel display GPU on i915,
# and unshare; the cgroup's asserts of 11, 12 and 13 need sudo.
#
# usage: test_vm_gpu.sh [vmm-gfx]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=142

VMM="$ROOT/build/vmm/swm-vmm"
WIRE="$ROOT/build/regress/vm_wire_test"
CLIENT="$ROOT/build/regress/vgpu_client"
COLORC="$ROOT/build/regress/vm_color_client"
WINCOPY="$ROOT/build/regress/win_copy"
VGFX="$ROOT/build/regress/vgfx_fake"
GFX=${1:-}
NCTX="vgpu_client: nctx shared page made, 40 requests fenced, map made"
VENUS="vgpu_client: venus ring blob made, its commands fenced, map made"
COLOR=0x00336699
CC=0x336699		# COLOR as a pixel of the window holds it
QUIRKS="vm: KVM quirks off 0x"
NPX=$((640 * 480))

echo "=== VM GPU tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$WIRE" ] && [ -x "$CLIENT" ] && [ -x "$VGFX" ] && [ -x "$COLORC" ] ||
    skip "no vm_wire_test, vgpu_client, vgfx_fake or vm_color_client"
command -v cpio > /dev/null 2>&1 || skip "no cpio (the client's initramfs)"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no guest-std blob in the index (make kernel)"
# A blob from before DRM was in the guest's config has no driver.
[ "$ROOT/kernel/guest-std.fragment" -nt \
    "$ROOT/build/kernel/.indexed-guest-std" ] &&
    skip "the blob is older than kernel/guest-std.fragment (make kernel)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmgpu.XXXXXX")

# vmm-gfx's memory as the monitor's cgroup for it counts it (11, 12 and
# 13): a group of its own under scrotwm-gfx, vmgpu-<this pid>-<name>,
# made with sudo as the monitor makes one, and removed by this test.
# Without sudo, or with no such parent counting memory, CG is empty.
CGR=/sys/fs/cgroup/scrotwm-gfx
CG=
sudo -n true 2> /dev/null && [ -d "$CGR" ] &&
    grep -qw memory "$CGR/cgroup.subtree_control" 2> /dev/null &&
    CG=$CGR/vmgpu-$$
cg_rm() {
	[ -n "$CG" ] || return 0
	for _d in "$CG"-*; do
		[ -d "$_d" ] && sudo -n rmdir "$_d"
	done
	return 0
}
trap 'rm -rf "$WORK"; cg_rm' EXIT

# cg_gfx <name> <script>: the command that runs vmm-gfx's script in group
# CG-<name>, made new: the shell moved in first, then it execs the
# script in its own user and mount namespace, as the jail does.  With no
# CG, the script in that namespace alone.
cg_gfx() {
	if [ -z "$CG" ]; then
		echo "unshare -Urm sh $2"
		return
	fi
	sudo -n rmdir "$CG-$1" 2> /dev/null
	sudo -n mkdir "$CG-$1"
	{
		echo "sudo -n sh -c \"echo \$\$ > $CG-$1/cgroup.procs\" ||"
		echo "    exit 1"
		echo "exec unshare -Urm sh $2"
	} > "$WORK/cg-$1.sh"
	echo "sh $WORK/cg-$1.sh"
}

# cg_shmem <name>: the group's shmem in bytes (memory.stat): the pages of
# the GEM objects and memfds vmm-gfx made, not the page cache nor any
# process's own memory.  -1 when it cannot be read.
cg_shmem() {
	if [ -r "$CG-$1/memory.stat" ]; then
		awk '$1 == "shmem" { s = $2 } END { print s == "" ? -1 : s }' \
		    "$CG-$1/memory.stat"
	else
		echo -1
	fi
}

# cg_empty <name>: wait at most 10 s for no task left in the group.
cg_empty() {
	_i=0
	while [ $_i -lt 10 ] &&
	    ! grep -q '^populated 0' "$CG-$1/cgroup.events" 2> /dev/null; do
		sleep 1
		_i=$((_i + 1))
	done
}

# cg_under <name> <bytes>: the group's shmem once under bytes, waited for
# at most 10 s (the kernel folds its counters in lazily), else the last.
cg_under() {
	_i=0
	_s=$(cg_shmem "$1")
	while [ $_i -lt 10 ] && { [ "$_s" -lt 0 ] || [ "$_s" -ge "$2" ]; }; do
		sleep 1
		_i=$((_i + 1))
		_s=$(cg_shmem "$1")
	done
	echo "$_s"
}
MIB=1048576

mkdir "$WORK/rd"
cp "$CLIENT" "$WORK/rd/init"
(cd "$WORK/rd" && echo init | cpio --quiet -o -H newc -R 0:0) \
    > "$WORK/client.cpio" || skip "cpio could not write the initramfs"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
ISUM=$(sha256sum "$WORK/client.cpio" | cut -d' ' -f1)

# boot <log> [vmm-args ...]: the blob and the client under swm-vmm, the
# blob said to be the tree's (-B), so its console is hvc0.
boot() {
	_log=$1
	shift
	timeout 120 "$WIRE" -P "$@" -k 8 -B -K "$KSUM" -i 7 -I "$ISUM" -t 60 \
	    8< "$BLOBFILE" 7< "$WORK/client.cpio" < /dev/null \
	    > "$_log" 2>&1
	tr -d '\r' < "$_log" > "$_log.t" && mv "$_log.t" "$_log"
}

# has <log> <fixed string> <what>
has() {
	if grep -qF -- "$2" "$1"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $(basename "$1")"
		tail -15 "$1" | sed 's/^/    /'
	fi
}

PROBE_F="[drm] features: -virgl -edid -resource_blob -host_visible"
PROBE_S="[drm] number of scanouts: 1"
PROBE_C="[drm] number of cap sets: 0"

# 1. The device.
boot "$WORK/none.log" -G none
has "$WORK/none.log" "$PROBE_F" "-G none: the driver sees no 3D, EDID or blobs"
has "$WORK/none.log" "$PROBE_S" "-G none: one scanout"
has "$WORK/none.log" "$PROBE_C" "-G none: no capsets"
has "$WORK/none.log" "vgpu_client: 640x480 $COLOR crtc" \
    "-G none: the client set the mode and flushed its damage"
has "$WORK/none.log" "WIRE VMM EXIT 0" "-G none: the guest powered off clean"
has "$WORK/none.log" \
    "WIRE PIXELS first $COLOR same $NPX of $NPX after 0x00000000" \
    "-G none: the window holds the flushed frame, a 0 after it"
if grep -qF "$QUIRKS" "$WORK/none.log"; then
	fail "-G none: KVM's quirks untouched" "$(grep -F "$QUIRKS" \
	    "$WORK/none.log")"
else
	pass "-G none: KVM's quirks untouched"
fi
# dom0 not reading the bus for a second, as it reads none of a VM's while
# an EXPORT is out: every byte the guest wrote comes in order once read;
# its writes waited out the second; its timer ran on, and its GPU device
# answered a fenced cursor update each tick within 50 ms.
has "$WORK/none.log" "WIRE BUS 1048576 bytes, 0 not in order" \
    "-G none: the bus unread a second, then all the guest wrote, in order"
N='\([0-9]*\)'
L="vgpu_client: console 1048576 bytes in $N ms, $N ticks, the longest"
L="$L gap $N ms, the longest answer $N ms"
CON=$(sed -n "s/^.*$L\$/\\1 \\2 \\3 \\4/p" \
    "$WORK/none.log")
set -- $CON 0 0 0 0
if [ "$1" -ge 900 ]; then
	pass "-G none: the guest's console writes waited for dom0's read"
else
	fail "-G none: the guest's console writes waited for dom0's read" \
	    "its writes took $1 ms"
fi
if [ "$2" -ge 5 ] && [ "$3" -le 500 ] && [ "$4" -le 50 ]; then
	pass "-G none: meanwhile its timer and its GPU device ran on"
else
	fail "-G none: meanwhile its timer and its GPU device ran on" \
	    "$2 ticks, the longest gap $3 ms, the longest answer $4 ms"
fi

# 2. No device.
boot "$WORK/nogpu.log"
has "$WORK/nogpu.log" "vgpu_client: FAIL open /dev/dri/card0" \
    "no -G: the guest has no card"
has "$WORK/nogpu.log" "WIRE VMM EXIT 0" "no -G: the guest powered off clean"
has "$WORK/nogpu.log" \
    "WIRE PIXELS first 0x00000000 same $NPX of $NPX after 0x00000000" \
    "no -G: the window holds nothing"

# 3. The same kernel on QEMU's device.
if command -v qemu-system-x86_64 > /dev/null 2>&1; then
	timeout 120 qemu-system-x86_64 -M microvm,acpi=on -accel kvm -cpu host \
	    -global virtio-mmio.force-legacy=false -m 512M -smp 1 \
	    -kernel "$BLOBFILE" \
	    -initrd "$WORK/client.cpio" -append "console=ttyS0 panic=-1" \
	    -device virtio-gpu-device,edid=off -display none -serial stdio \
	    -monitor none -no-reboot -nic none < /dev/null \
	    2>&1 | tr -d '\r' > "$WORK/qemu.log"
	has "$WORK/qemu.log" "$PROBE_F" "QEMU's device: the same features"
	has "$WORK/qemu.log" "$PROBE_S" "QEMU's device: one scanout"
	has "$WORK/qemu.log" "$PROBE_C" "QEMU's device: no capsets"
	has "$WORK/qemu.log" "vgpu_client: 640x480 $COLOR crtc" \
	    "QEMU's device: the client set the mode and flushed its damage"
else
	skip_note "no qemu-system-x86_64" 4
fi

# The guest's programs and its kernel share the console, and a printk
# can land inside a program's line, even piece by piece: a line of the
# guest's (after the VMM's frame) that does not begin with a printk but
# holds one is a piece, kept up to the printk, and the pieces join the
# next line that holds none.  unsplit <log> writes <log>.j so joined.
unsplit() {
	awk '
	{
		if (match($0, /^vmm [0-9]+\| /) == 0) {
			print
			next
		}
		pre = substr($0, 1, RLENGTH)
		body = substr($0, RLENGTH + 1)
		if (body !~ /^\[ *[0-9]+\.[0-9]+\] / &&
		    match(body, /\[ *[0-9]+\.[0-9]+\] /)) {
			if (held == "")
				hpre = pre
			held = held substr(body, 1, RSTART - 1)
			next
		}
		# A kernel line with nothing before it: the held text goes on.
		if (held != "" && body ~ /^\[ *[0-9]+\.[0-9]+\] /) {
			print
			next
		}
		if (held != "") {
			$0 = hpre held body
			held = ""
		}
		print
	}' "$1" > "$1.j"
}

# The render node PID 1 gave the session's user: the uid the launcher
# named (vm_wire_test's WIRE UID), looked for in the joined lines: the
# node given, then found in sysfs, which only a mounted /sys can say.
node_given() {
	_uid=$(sed -n 's/^WIRE UID \([0-9]*\)$/\1/p' "$1")
	unsplit "$1"
	has "$1.j" "gpu: renderD128 given to uid ${_uid:-none}, 0600" \
	    "$2: PID 1 gave the render node to the session uid"
	has "$1.j" "gpu: renderD128 in /sys/class/drm" \
	    "$2: /sys mounted, the node in /sys/class/drm"
}

# 4. A VM session with the device, the agent its guest.
timeout 180 "$WIRE" -s -K "$BLOBFILE" < /dev/null > "$WORK/agent.log" 2>&1
tr -d '\r' < "$WORK/agent.log" > "$WORK/agent.log.t" &&
    mv "$WORK/agent.log.t" "$WORK/agent.log"
has "$WORK/agent.log" "$PROBE_S" \
    "a VM session, -G none: the driver probes the device"
has "$WORK/agent.log" "pixel window: on the GPU device" \
    "a VM session, -G none: the compositor opens the device"
has "$WORK/agent.log" "WIRE HANDSHAKE-OK" \
    "a VM session, -G none: the agent answers the bus"
node_given "$WORK/agent.log" "a VM session, -G none"
has "$WORK/agent.log" "gpu: no 3D (capsets 0x0)" \
    "a VM session, -G none: the device offers no capset, said"
has "$WORK/agent.log" "renderer pixman (no 3D on the device)" \
    "a VM session, -G none: pixman, no GLES2 tried"
has "$WORK/agent.log" "WIRE EOF-OK" "a VM session, -G none: it ends clean"

# The lines the guest's static Mesa says when its host stops answering
# (bin/swm-wl/mesa.patch): libvdrm's bound, the Venus driver's watchdog.
LOST_NCTX="vdrm: the host did not answer in 5000 ms: the GPU device is lost"
LOST_VENUS="the GPU device is lost: the host's ring is not alive"

# lived <log> <what>: the guest booted once, its compositor lived to the
# session's end, and it powered off: never a reboot, whose PID 1 does it
# when the compositor dies.
lived() {
	has "$1" "WIRE EOF-OK" "$2: the compositor lived on, to a clean end"
	if [ "$(grep -c '\] Linux version ' "$1")" -eq 1 ] &&
	    grep -qF "reboot: Power down" "$1" &&
	    ! grep -qF "reboot: Restarting system" "$1"; then
		pass "$2: the guest booted once and powered off"
	else
		fail "$2: the guest booted once and powered off" \
		    "$(grep -E '\] Linux version |reboot:' "$1")"
	fi
}

# 4 on the 3D paths, the fake vmm-gfx the VM's peer as in 5: the
# compositor sees its path in the device's one capset and PID 1 found
# the node in the /sys it mounted.  The fake answers every command and
# never takes a request, so the static Mesa's wait for the host ends at
# its bound, the device lost, said, and the compositor draws with
# pixman: the guest's whole life, from its kernel's start to its power
# off, within 30 seconds (its own clock, the power off's line).
for p in nctx venus; do
	case $p in
	nctx)	CAP=6 SAY="gpu: native context" LOST=$LOST_NCTX ;;
	venus)	CAP=4 SAY="gpu: venus" LOST=$LOST_VENUS ;;
	esac
	L="$WORK/agent-$p.log"
	timeout 180 "$VGFX" -c $CAP -R 9 "$WIRE" -s -G $p -R 9 -K "$BLOBFILE" \
	    < /dev/null > "$L" 2>&1
	tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
	has "$L" "[drm] cap set 0: id $CAP," \
	    "a VM session, -G $p: the device offers its one capset"
	has "$L" "WIRE HANDSHAKE-OK" \
	    "a VM session, -G $p: the agent answers the bus"
	node_given "$L" "a VM session, -G $p"
	has "$L" "$SAY" "a VM session, -G $p: the compositor says its path"
	has "$L.j" "$LOST" \
	    "a VM session, -G $p: no host answers: the device lost, said"
	has "$L" "renderer pixman (no GLES2 on the render node)" \
	    "a VM session, -G $p: no GLES2 from a lost device: pixman, said"
	S=$(sed -n 's/^.*\[ *\([0-9]*\)\.[0-9]*\] reboot: Power down.*$/\1/p' \
	    "$L")
	if [ -n "$S" ] && [ "$S" -lt 30 ]; then
		pass "a VM session, -G $p: powered off within 30 s, no hang"
	else
		fail "a VM session, -G $p: powered off within 30 s, no hang" \
		    "power off at ${S:-none} s"
	fi
	has "$L" "WIRE EOF-OK" "a VM session, -G $p: it ends clean"
	has "$L" " bad 0" \
	    "a VM session, -G $p: nothing that broke the fake's protocol"
	# What only a host writes, as the fake left it at the end: each
	# shared page's sequence number 0, each ring's head and status 0,
	# its alive bit among them.
	case $p in
	nctx)	W='^VGFX SHMEM [0-9]* seqno ' Z='0x00000000$'
		T="the shared page's sequence number" ;;
	venus)	W='^VGFX RING [0-9]* head ' Z='0x00000000 status 0x00000000$'
		T="the ring's head and its alive bit" ;;
	esac
	T="a VM session, -G $p: the fake never wrote $T"
	if grep -q "$W" "$L" && ! grep "$W" "$L" | grep -qv "$Z"; then
		pass "$T"
	else
		fail "$T" "$(grep "$W" "$L" || echo none said)"
	fi
done

# 5. A 3D path's front, the fake vmm-gfx its peer.
timeout 120 "$VGFX" -R 9 "$WIRE" -P -G nctx -R 9 -k 8 -K "$KSUM" -i 7 \
    -I "$ISUM" -t 60 8< "$BLOBFILE" 7< "$WORK/client.cpio" < /dev/null \
    > "$WORK/nctx.log" 2>&1
tr -d '\r' < "$WORK/nctx.log" > "$WORK/nctx.log.t" &&
    mv "$WORK/nctx.log.t" "$WORK/nctx.log"
has "$WORK/nctx.log" \
    "[drm] features: +virgl -edid +resource_blob +host_visible" \
    "-G nctx: the driver sees 3D, blobs and the host-visible region"
has "$WORK/nctx.log" "[drm] features: +context_init -blob_alignment" \
    "-G nctx: contexts name their capset"
has "$WORK/nctx.log" "[drm] KMS disabled" "-G nctx: no scanout, no KMS"
has "$WORK/nctx.log" "[drm] number of cap sets: 1" "-G nctx: one capset"
has "$WORK/nctx.log" "[drm] cap set 0: id 6," "-G nctx: it is DRM"
has "$WORK/nctx.log" \
    "vgpu_client: 3d capset 4 EINVAL, capset 6 context made" \
    "-G nctx: Venus refused by the guest's kernel, a DRM context made"
has "$WORK/nctx.log" "capset 6 name init" \
    "-G nctx: the fake vmm-gfx got the DRM context"
has "$WORK/nctx.log" "WIRE VMM EXIT 0" "-G nctx: the guest powered off clean"
has "$WORK/nctx.log" " ctx_create 1 " \
    "-G nctx: one context reached the fake, the Venus one none"
has "$WORK/nctx.log" " bad 0" \
    "-G nctx: no descriptor, nothing that broke the protocol"
has "$WORK/nctx.log" "$NCTX" \
    "-G nctx: the shared page made, requests fenced, mapped"
has "$WORK/nctx.log" "$QUIRKS" "-G nctx: KVM's quirks turned off, the mask said"
has "$WORK/nctx.log" " last 0x00c0ffee" \
    "-G nctx: the guest wrote its mapping, the fake read the word there"
has "$WORK/nctx.log" "vgpu_client: second map made" \
    "-G nctx: unmapped, a second blob mapped where it was"
has "$WORK/nctx.log" " map 2 " "-G nctx: the fake gave two descriptors"
F=$(grep -F "vgpu_client: nctx fence p50" "$WORK/nctx.log")
echo "    ${F:-no fence line}"
has "$WORK/nctx.log" "vgpu_client: nctx fence p50" \
    "-G nctx: 5000 fenced requests, each timed, the guest's round trip said"

# 6. The same with no GPU device: the compositor maps the window.
timeout 180 "$WIRE" -s -W -K "$BLOBFILE" < /dev/null > "$WORK/win.log" 2>&1
tr -d '\r' < "$WORK/win.log" > "$WORK/win.log.t" &&
    mv "$WORK/win.log.t" "$WORK/win.log"
if grep -qF "pixel window ready" "$WORK/win.log" &&
    ! grep -qF "pixel window: on the GPU device" "$WORK/win.log"; then
	pass "a VM session, no device: the compositor maps the window"
else
	fail "a VM session, no device: the compositor maps the window" \
	    "$(grep "pixel window" "$WORK/win.log")"
fi
has "$WORK/win.log" "WIRE HANDSHAKE-OK" \
    "a VM session, no device: the agent answers the bus"
has "$WORK/win.log" "WIRE EOF-OK" "a VM session, no device: it ends clean"

# 6b. The window's copy against RAM's (doc/design-vfio-copyout.md,
# Risk 4): with no GPU device, regress/win_copy.c as /init maps the
# window through /dev/mem as fb_open does and copies a 4K frame into it,
# and into RAM: at most 10% slower.  With no VFIO device KVM maps the
# window write-back whatever the guest asks, so this shows the copy, not
# the type a VM with a whole GPU gets: that leg runs on hardware.
if [ -x "$WINCOPY" ]; then
	mkdir "$WORK/wc"
	cp "$WINCOPY" "$WORK/wc/init"
	(cd "$WORK/wc" && echo init | cpio --quiet -o -H newc -R 0:0) \
	    > "$WORK/wincopy.cpio"
	timeout 180 "$WIRE" -s -W -K "$BLOBFILE" -I "$WORK/wincopy.cpio" \
	    < /dev/null > "$WORK/wincopy.log" 2>&1
	tr -d '\r' < "$WORK/wincopy.log" > "$WORK/wincopy.log.t" &&
	    mv "$WORK/wincopy.log.t" "$WORK/wincopy.log"
	grep -F "win_copy:" "$WORK/wincopy.log" | sed 's/^/    /'
	has "$WORK/wincopy.log" "slower: PASS" \
	    "the window's copy within 10% of RAM's, through /dev/mem"
else
	skip_note "no win_copy (make -C regress win_copy)" 1
fi

# 9 and 10. The session of 4, the fake hanging up while the compositor's
# Mesa waits on it: at the guest's first SUBMIT on native context, its
# first request; at the second on Venus, once the ring is made.
for p in nctx venus; do
	case $p in
	nctx)	CAP=6 END=1 LOST=$LOST_NCTX ;;
	venus)	CAP=4 END=2 LOST=$LOST_VENUS ;;
	esac
	L="$WORK/end-$p.log"
	timeout 180 "$VGFX" -x $END -c $CAP -R 9 "$WIRE" -s -G $p -R 9 \
	    -K "$BLOBFILE" < /dev/null > "$L" 2>&1
	tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
	unsplit "$L"
	has "$L" "vgpu: vmm-gfx broke protocol" \
	    "vmm-gfx gone, -G $p: the VMM sees it and ends the device"
	has "$L.j" "$LOST" "vmm-gfx gone, -G $p: the guest's GPU lost, said"
	has "$L" "renderer pixman (no GLES2 on the render node)" \
	    "vmm-gfx gone, -G $p: the compositor draws on, with pixman"
	has "$L" "WIRE HANDSHAKE-OK" \
	    "vmm-gfx gone, -G $p: the agent still answers the bus"
	lived "$L" "vmm-gfx gone, -G $p"
done

# 7. The real vmm-gfx, on this host's Intel display GPU.
NODE=
for d in /sys/class/drm/renderD*; do
	[ "$(basename "$(readlink -f "$d/device/driver" 2>/dev/null)" \
	    2>/dev/null)" = i915 ] || continue
	NODE=/dev/dri/$(basename "$d")
	break
done
if [ -z "$GFX" ] || [ ! -x "$GFX" ]; then
	skip_note "no vmm-gfx given (make musl-dom0)" 54
elif [ -z "$NODE" ]; then
	skip_note "no Intel display GPU on i915 here" 54
elif ! command -v unshare > /dev/null 2>&1 ||
    ! unshare -Urm true 2> /dev/null; then
	skip_note "no user namespace for vmm-gfx's root" 54
else
	# Its root: the render node alone in /dev/dri, bound through a
	# file of the work directory, in its own mount namespace only; and
	# no /proc, as the monitor's root for it has none (anv reads
	# i915's perf_stream_paranoid there, and takes another path).
	: > "$WORK/node"
	cat > "$WORK/gfx.sh" <<-EOF
		set -e
		mount --make-rprivate /
		mount --bind "$NODE" "$WORK/node"
		mount -t tmpfs none /dev/dri
		: > "$NODE"
		mount --bind "$WORK/node" "$NODE"
		mount -t tmpfs -o ro none /proc
		exec "$GFX" -G nctx -R 3 -n vmtest
	EOF
	timeout 120 "$VGFX" -g "unshare -Urm sh $WORK/gfx.sh" -R 9 "$WIRE" -P \
	    -G nctx -R 9 -k 8 -K "$KSUM" -i 7 -I "$ISUM" -t 60 \
	    8< "$BLOBFILE" 7< "$WORK/client.cpio" < /dev/null \
	    > "$WORK/gfx.log" 2>&1
	tr -d '\r' < "$WORK/gfx.log" > "$WORK/gfx.log.t" &&
	    mv "$WORK/gfx.log.t" "$WORK/gfx.log"
	has "$WORK/gfx.log" "[drm] cap set 0: id 6," \
	    "vmm-gfx: the driver sees native context's capset"
	has "$WORK/gfx.log" \
	    "vgpu_client: 3d capset 4 EINVAL, capset 6 context made" \
	    "vmm-gfx: the client's DRM context made"
	has "$WORK/gfx.log" "$NCTX" \
	    "vmm-gfx: the shared page made, requests fenced, mapped"
	has "$WORK/gfx.log" \
	    "contexts 15 made 5 refused, VMs 16 made 4 refused" \
	    "vmm-gfx: the guest reads vmm-gfx's responses in the mapped page"
	has "$WORK/gfx.log" "i915 context refused: 16 live" \
	    "vmm-gfx: the 17th i915 context, the file's default first, refused"
	has "$WORK/gfx.log" "vmm-gfx vmtest: ended: the VMM hung up" \
	    "vmm-gfx: it ends when the VMM hangs up"
	has "$WORK/gfx.log" "VGFX GFX EXIT 0" \
	    "vmm-gfx: it exits 0, no call off its list"
	has "$WORK/gfx.log" "WIRE VMM EXIT 0" \
	    "vmm-gfx: the guest powered off clean"

	# 8. The same on Venus.
	sed 's/-G nctx/-G venus/' "$WORK/gfx.sh" > "$WORK/venus.sh"
	timeout 120 "$VGFX" -g "unshare -Urm sh $WORK/venus.sh" -R 9 \
	    "$WIRE" -P -G venus -R 9 -k 8 -K "$KSUM" -i 7 -I "$ISUM" -t 60 \
	    8< "$BLOBFILE" 7< "$WORK/client.cpio" < /dev/null \
	    > "$WORK/venus.log" 2>&1
	tr -d '\r' < "$WORK/venus.log" > "$WORK/venus.log.t" &&
	    mv "$WORK/venus.log.t" "$WORK/venus.log"
	has "$WORK/venus.log" "[drm] cap set 0: id 4," \
	    "vmm-gfx, Venus: the driver sees Venus's capset"
	has "$WORK/venus.log" \
	    "vgpu_client: 3d capset 6 EINVAL, capset 4 context made" \
	    "vmm-gfx, Venus: DRM refused, the client's Venus context made"
	has "$WORK/venus.log" "$VENUS" \
	    "vmm-gfx, Venus: the ring blob, its commands fenced, mapped"
	has "$WORK/venus.log" "vmm-gfx vmtest: ended: the VMM hung up" \
	    "vmm-gfx, Venus: it ends when the VMM hangs up"
	has "$WORK/venus.log" \
	    "1 submits failed, 0 fences failed, 4 maps, 0 imports failed" \
	    "vmm-gfx, Venus: vkr took all but the bad command; four maps"
	has "$WORK/venus.log" "VGFX GFX EXIT 0" \
	    "vmm-gfx, Venus: it exits 0, no call off its list"
	has "$WORK/venus.log" "WIRE VMM EXIT 0" \
	    "vmm-gfx, Venus: the guest powered off clean"

	# 11 and 12.  The agent's own guest on the real vmm-gfx: GLES2 on
	# the device, the GL_RENDERER of each path; a client that draws a
	# known color, and the frame the guest sends holds it; then, the
	# session held, vmm-gfx killed.  Its pid, the shell's that execs it
	# (no pid namespace), is this test's own child's to kill.  The
	# client is /bin/sh in an initramfs of its own, unpacked over the
	# blob's: the agent's spawn runs /bin/sh, so a SPAWN starts it.
	mkdir -p "$WORK/cc/bin"
	cp "$COLORC" "$WORK/cc/bin/sh"
	(cd "$WORK/cc" && printf 'bin\nbin/sh\n' |
	    cpio --quiet -o -H newc -R 0:0) > "$WORK/color.cpio"
	DEV=$(cat "/sys/class/drm/$(basename "$NODE")/device/device" \
	    2> /dev/null)
	# gles_up <path> <name> [vm_wire_test flag]: the agent's session on
	# vmm-gfx's path, vmm-gfx in group CG-<name> (cg_gfx), its pid in
	# <name>.pid; held, on stdin from fd 3, its log in L, its runner
	# RUN; once its compositor has a renderer, the client spawned, and
	# its frames waited for until one in the pixel window holds its
	# color.
	gles_up() {
		{
			echo "echo \$\$ > $WORK/$2.pid"
			sed "s/-G nctx/-G $1/" "$WORK/gfx.sh"
		} > "$WORK/$2.sh"
		mkfifo "$WORK/hold-$2"
		timeout 240 "$VGFX" -g "$(cg_gfx "$2" "$WORK/$2.sh")" -R 9 \
		    "$WIRE" -s -H $3 -G $1 -R 9 -K "$BLOBFILE" \
		    -I "$WORK/color.cpio" < "$WORK/hold-$2" > "$L" 2>&1 &
		RUN=$!
		exec 3> "$WORK/hold-$2"
		i=0
		while [ $i -lt 120 ] && ! { grep -q '^WIRE HOLDING' "$L" &&
		    grep -q 'renderer \(gles2\|pixman\)' "$L"; }; do
			sleep 1
			i=$((i + 1))
		done
		(echo "spawn vm_color_client" >&3) 2> /dev/null
		i=0
		while [ $i -lt 30 ] && ! grep -q "^WIRE FRAME .* center $CC" \
		    "$L"; do
			sleep 1
			i=$((i + 1))
		done
		rm -f "$WORK/hold-$2"
	}
	for p in nctx venus; do
		case $p in
		nctx)	CAP=6 SAY="gpu: native context"
			GL="GL renderer: Mesa Intel(R) "
			[ "$DEV" = 0x4c8b ] && GL="GL renderer: Mesa Intel(R)\
 Graphics (RKL GT1)"
			NAME= LOST=$LOST_NCTX ;;
		venus)	CAP=4 SAY="gpu: venus" GL="GL renderer: zink Vulkan"
			NAME="Virtio-GPU Venus (Intel(R) "
			[ "$DEV" = 0x4c8b ] && NAME="Virtio-GPU Venus (Intel(R)\
 Graphics (RKL GT1))"
			LOST=$LOST_VENUS ;;
		esac
		L="$WORK/gles-$p.log"
		gles_up $p gles-$p
		# vmm-gfx killed, the blobs it gave still mapped by the VMM:
		# once it is gone its group still counts them, and no more.
		S0=$(cg_shmem gles-$p)
		GPID=$(cat "$WORK/gles-$p.pid" 2> /dev/null)
		case $GPID in
		''|*[!0-9]*)	;;
		*)	kill -KILL "$GPID" 2> /dev/null ;;
		esac
		[ -z "$CG" ] || cg_empty gles-$p
		S1=$(cg_shmem gles-$p)
		# The dead host's device in use: the client draws on, and
		# dom0 resizes the output, each a frame the compositor
		# draws, a submit to the host, until its Mesa says the
		# device lost and wlroots tells the compositor.  Two sizes in
		# turn, so each one is new; one each 2 s, for at most 40 s:
		# the host's bound is 5 s.  Then 2 s more, for a frame that
		# would come after the loss, before dom0 lets go and says
		# what the window holds.  A harness that ended early closed
		# its end: the subshell's write takes that SIGPIPE, not this
		# shell, and the asserts say why.
		i=0
		while [ $i -lt 20 ] &&
		    ! grep -q 'renderer: the GPU was lost' "$L"; do
			case $((i % 2)) in
			0)	S=320x240 ;;
			*)	S=400x300 ;;
			esac
			(echo $S >&3) 2> /dev/null || break
			sleep 2
			i=$((i + 1))
		done
		sleep 2
		(echo >&3) 2> /dev/null
		exec 3>&-
		wait $RUN
		[ -z "$CG" ] || S2=$(cg_under gles-$p $MIB)
		tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
		has "$L" "[drm] cap set 0: id $CAP," \
		    "the agent on vmm-gfx, -G $p: the device's one capset"
		has "$L" "$SAY" \
		    "the agent on vmm-gfx, -G $p: the compositor says its path"
		has "$L" "renderer gles2 (virtio_gpu)" \
		    "the agent on vmm-gfx, -G $p: GLES2 on the device"
		has "$L" "$GL" \
		    "the agent on vmm-gfx, -G $p: the path's GL_RENDERER"
		# Native context names no device but in its GL_RENDERER.
		[ -z "$NAME" ] || has "$L" "$NAME" \
		    "the agent on vmm-gfx, -G $p: the host's GPU named"
		has "$L" "WIRE HOLDING" \
		    "the agent on vmm-gfx, -G $p: the session held"
		T="the agent on vmm-gfx, -G $p: a client draws a known color"
		T="$T, the frame the guest sends holds it"
		if grep -q "^WIRE FRAME .* center $CC\$" "$L"; then
			pass "$T"
		else
			fail "$T" \
			    "$(grep "^WIRE \(FRAME\|SPAWN\)" "$L" | tail -3)"
		fi
		has "$L" "VGFX GFX EXIT 137" \
		    "the agent on vmm-gfx, -G $p: vmm-gfx killed"
		has "$L" "vgpu: vmm-gfx broke protocol" \
		    "the agent on vmm-gfx, -G $p: the VMM ends the device"
		unsplit "$L"
		has "$L.j" "$LOST" \
		    "the agent on vmm-gfx, -G $p: drawing on, the GPU lost, said"
		has "$L.j" "renderer: the GPU was lost (1 of 3)" \
		    "the agent on vmm-gfx, -G $p: wlroots told the compositor"
		# The last frame kept: what the window holds as dom0 lets
		# go, read again, is the client's color still.
		T="the agent on vmm-gfx, -G $p: the last frame kept"
		if grep -q "^WIRE LAST FRAME .* center $CC, " "$L"; then
			pass "$T"
		else
			fail "$T" \
			    "$(grep '^WIRE \(LAST \)*FRAME' "$L" | tail -3)"
		fi
		lived "$L" "the agent on vmm-gfx, -G $p, vmm-gfx killed"
		if [ -z "$CG" ]; then
			skip_note "-G $p: no sudo for its cgroup" 2
			continue
		fi
		T="the agent on vmm-gfx, -G $p: vmm-gfx killed, its cgroup"
		T="$T still counts the blobs the VMM maps, and no more"
		if [ "$S1" -gt 0 ] && [ "$S1" -le "$S0" ]; then
			pass "$T"
		else
			fail "$T" "shmem $S0 before the kill, $S1 after"
		fi
		T="the agent on vmm-gfx, -G $p: the VMM's exit drops its"
		T="$T mappings, the GEM objects freed"
		if [ "$S2" -ge 0 ] && [ "$S2" -lt $MIB ]; then
			pass "$T"
		else
			fail "$T" "shmem $S2 after the VMM's exit"
		fi
		sudo -n rmdir "$CG-gles-$p"
	done

	# 13. The VMM killed with its mappings live, vmm-gfx alive: let
	# go, vm_wire_test kills it (-k).
	for p in nctx venus; do
		if [ -z "$CG" ]; then
			skip_note "the VMM killed, -G $p: no sudo" 4
			continue
		fi
		L="$WORK/vmmkill-$p.log"
		gles_up $p vmmkill-$p -k
		S0=$(cg_shmem vmmkill-$p)
		(echo >&3) 2> /dev/null
		exec 3>&-
		wait $RUN
		cg_empty vmmkill-$p
		S2=$(cg_under vmmkill-$p $MIB)
		tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
		has "$L" "WIRE EOF-OK after kill" \
		    "the VMM killed, -G $p: its bus ends at once"
		has "$L" "vmm-gfx vmtest: ended: the VMM hung up" \
		    "the VMM killed, -G $p: vmm-gfx ends on the hang-up"
		T="the VMM killed, -G $p: the client's frame drawn, its blobs"
		T="$T counted in vmm-gfx's cgroup"
		if grep -q "^WIRE FRAME .* center $CC\$" "$L" &&
		    [ "$S0" -ge $MIB ]; then
			pass "$T"
		else
			fail "$T" "shmem $S0; $(grep "^WIRE FRAME" "$L" |
			    tail -1)"
		fi
		T="the VMM killed, -G $p: its exit drops every mapping, the"
		T="$T GEM objects freed"
		if [ "$S2" -ge 0 ] && [ "$S2" -lt $MIB ]; then
			pass "$T"
		else
			fail "$T" "shmem $S2 after both ended"
		fi
		sudo -n rmdir "$CG-vmmkill-$p"
	done
fi

# The screen VM's image (doc/design-gfx-all-vm.md), the fake
# vmm-gfx its GPU: swm-screen, PID 1 and alone in it, mounts what it
# needs, finds its bus and its render node and answers dom0 on minor 9
# (BUS_MINOR_SCENE); the fake answers no request, so Mesa finds no host,
# swm-screen says so and exits, and PID 1's exit powers the VM off,
# clean and within 30 s.  The ping vm_wire_test sends after it is not a
# message the screen takes.
SBLOB=$(awk '$1 == "screen" { print $4; exit }' "$ROOT/build/kernel/index")
L="$WORK/screen.log"
if [ -n "$SBLOB" ] && [ -f "$ROOT/build/kernel/$SBLOB" ]; then
	timeout 120 "$VGFX" -c 6 -R 9 "$WIRE" -s -G nctx -R 9 \
	    -K "$ROOT/build/kernel/$SBLOB" < /dev/null > "$L" 2>&1
	tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
else
	echo "no screen blob in the index" > "$L"
fi
has "$L" "WIRE HANDSHAKE-OK (peer v3.9)" \
    "the screen VM: swm-screen, PID 1, answers dom0 on minor 9"
has "$L" "VGFX CTX_CREATE ctx 256 capset 6 name init" \
    "the screen VM: it opened its render node, native context's"
has "$L" "init: no GLES2 on the render node" \
    "the screen VM: no host behind the fake: said, and it exits"
S=$(sed -n 's/^.*\[ *\([0-9]*\)\.[0-9]*\] reboot: Power down.*$/\1/p' "$L")
if [ -n "$S" ] && [ "$S" -lt 30 ]; then
	pass "the screen VM: PID 1's exit powers it off within 30 s"
else
	fail "the screen VM: PID 1's exit powers it off within 30 s" \
	    "power off at ${S:-none} s"
fi
has "$L" " bad 0" "the screen VM: nothing that broke the fake's protocol"

# The screen VM on the real vmm-gfx and the host's GPU (15): its jail as
# 7's, its frame and import channels on 4 and 5 (vgfx_fake -s).
L="$WORK/screen-hw.log"
if [ -z "$GFX" ] || [ -z "$NODE" ] || [ -z "$SBLOB" ] ||
    ! unshare -Urm true 2> /dev/null; then
	skip_note "no vmm-gfx, render node, user namespace or screen blob" 4
else
	: > "$WORK/snode"
	cat > "$WORK/sgfx.sh" <<-EOF
		set -e
		mount --make-rprivate /
		mount --bind "$NODE" "$WORK/snode"
		mount -t tmpfs none /dev/dri
		: > "$NODE"
		mount --bind "$WORK/snode" "$NODE"
		mount -t tmpfs -o ro none /proc
		exec "$GFX" -G nctx -R 3 -F 4 -I 5 -n screen-gfx
	EOF
	timeout 180 "$VGFX" -g "unshare -Urm sh $WORK/sgfx.sh" -s -R 9 \
	    "$WIRE" -s -G nctx -R 9 -S "$NODE" \
	    -K "$ROOT/build/kernel/$SBLOB" < /dev/null > "$L" 2>&1
	tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
	has "$L" "WIRE SCREEN imported " \
	    "the screen VM, real: dom0's buffer imported into its vmm-gfx"
	has "$L" "WIRE SCREEN 3 of 3 frames the import's color" \
	    "the screen VM, real: every frame drawn with the import"
	if grep -q "invalid res_id" "$L"; then
		fail "the screen VM, real: vmm-gfx refused no resource" \
		    "$(grep -m 1 'invalid res_id' "$L")"
	else
		pass "the screen VM, real: vmm-gfx refused no resource"
	fi
	has "$L" "VGFX GFX EXIT 0" "the screen VM, real: vmm-gfx ends 0"
fi

tally_done
