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
#      session uid's and found in the /sys PID 1 mounted, Mesa reaching
#      the device, the compositor's "gpu: native context" or "gpu:
#      venus", and, as this agent's static Mesa has neither native
#      context nor zink, "renderer pixman (no GLES2 on the render
#      node)".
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
#      mapped, the memfd vmm-gfx sealed; vmm-gfx's last line counts
#      that one failed command alone, and it ends 0, no call off Venus's
#      list.  Else said and skipped, as 7.
#
# Needs /dev/kvm, cpio, vgfx_fake and the guest-std blob (make kernel); 3
# needs qemu-system-x86_64 and skips its 4 asserts without it; 7 and 8
# need vmm-gfx (make musl-dom0), an Intel display GPU on i915, and unshare.
#
# usage: test_vm_gpu.sh [vmm-gfx]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=76

VMM="$ROOT/build/vmm/swm-vmm"
WIRE="$ROOT/build/regress/vm_wire_test"
CLIENT="$ROOT/build/regress/vgpu_client"
VGFX="$ROOT/build/regress/vgfx_fake"
GFX=${1:-}
NCTX="vgpu_client: nctx shared page made, 40 requests fenced, map made"
VENUS="vgpu_client: venus ring blob made, its commands fenced, map made"
COLOR=0x00336699
QUIRKS="vm: KVM quirks off 0x"
NPX=$((640 * 480))

echo "=== VM GPU tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$WIRE" ] && [ -x "$CLIENT" ] && [ -x "$VGFX" ] ||
    skip "no vm_wire_test, vgpu_client or vgfx_fake"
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
trap 'rm -rf "$WORK"' EXIT

mkdir "$WORK/rd"
cp "$CLIENT" "$WORK/rd/init"
(cd "$WORK/rd" && echo init | cpio --quiet -o -H newc -R 0:0) \
    > "$WORK/client.cpio" || skip "cpio could not write the initramfs"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
ISUM=$(sha256sum "$WORK/client.cpio" | cut -d' ' -f1)

# boot <log> [vmm-args ...]: the blob and the client under swm-vmm.
boot() {
	_log=$1
	shift
	timeout 120 "$WIRE" -P "$@" -k 8 -K "$KSUM" -i 7 -I "$ISUM" -t 60 \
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

# The render node PID 1 gave the session's user: the uid the launcher
# named (vm_wire_test's WIRE UID).  PID 1 and the guest's kernel share
# the console, and a printk can land inside PID 1's line: its rest is
# then the next line, after the VMM's frame.  Cut the printk out and
# join the two before the lines are looked for: the node given, then
# found in sysfs, which only a mounted /sys can say.
node_given() {
	_uid=$(sed -n 's/^WIRE UID \([0-9]*\)$/\1/p' "$1")
	awk '
	/^vmm [0-9]+\| guest-std / && /.\[ *[0-9]+\.[0-9]+\] / {
		sub(/\[ *[0-9]+\.[0-9]+\] .*$/, "")
		held = $0
		next
	}
	held != "" {
		sub(/^vmm [0-9]+\| /, "")
		$0 = held $0
		held = ""
	}
	{ print }' "$1" > "$1.pid1"
	has "$1.pid1" "gpu: renderD128 given to uid ${_uid:-none}, 0600" \
	    "$2: PID 1 gave the render node to the session uid"
	has "$1.pid1" "gpu: renderD128 in /sys/class/drm" \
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

# 4 on the 3D paths, the fake vmm-gfx the VM's peer as in 5: the
# compositor sees its path in the device's one capset, PID 1 found the
# node in the /sys it mounted, and Mesa reaches the device and has no
# driver for it: this agent's static Mesa has neither native context
# nor zink, so pixman, said.
for p in nctx venus; do
	case $p in
	nctx)	CAP=6 SAY="gpu: native context" ;;
	venus)	CAP=4 SAY="gpu: venus" ;;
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
	has "$L" "virtio_gpu: driver missing" \
	    "a VM session, -G $p: Mesa reached the device, no driver"
	has "$L" "$SAY" "a VM session, -G $p: the compositor says its path"
	has "$L" "renderer pixman (no GLES2 on the render node)" \
	    "a VM session, -G $p: no GLES2 on this Mesa: pixman, said"
	has "$L" "WIRE EOF-OK" "a VM session, -G $p: it ends clean"
	has "$L" " bad 0" \
	    "a VM session, -G $p: nothing that broke the fake's protocol"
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

# 7. The real vmm-gfx, on this host's Intel display GPU.
NODE=
for d in /sys/class/drm/renderD*; do
	[ "$(basename "$(readlink -f "$d/device/driver" 2>/dev/null)" \
	    2>/dev/null)" = i915 ] || continue
	NODE=/dev/dri/$(basename "$d")
	break
done
if [ -z "$GFX" ] || [ ! -x "$GFX" ]; then
	skip_note "no vmm-gfx given (make musl-dom0)" 15
elif [ -z "$NODE" ]; then
	skip_note "no Intel display GPU on i915 here" 15
elif ! command -v unshare > /dev/null 2>&1 ||
    ! unshare -Urm true 2> /dev/null; then
	skip_note "no user namespace for vmm-gfx's root" 15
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
	    "1 submits failed, 0 fences failed, 1 maps, 0 imports failed" \
	    "vmm-gfx, Venus: vkr took all but the bad command; one map"
	has "$WORK/venus.log" "VGFX GFX EXIT 0" \
	    "vmm-gfx, Venus: it exits 0, no call off its list"
	has "$WORK/venus.log" "WIRE VMM EXIT 0" \
	    "vmm-gfx, Venus: the guest powered off clean"
fi

tally_done
