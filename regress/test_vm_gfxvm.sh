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
# test_vm_gfxvm.sh -- the gfx VM's image under KVM: the signed gfxvm
# blob, its own initramfs, the agent as /init, booted under swm-vmm -W
# by regress/trunk_bench, its monitor.
#
#   1. swm-vmm tells it its role, swm_gfx=trunk, on its command line.
#   2. Its kernel zeroes memory at allocation and at free, as its boot
#      line says (kernel/gfxvm.fragment).
#   3. The agent takes the trunk, and ends a client's first record with
#      its END: with no slot devices (no -Y) the image's vmm-gfx finds
#      no render node and ends, and the client's port closes.
#   4. A second slot, and a deleted slot's next tag, the same.
#   5. Boot to ready, the VMM's start to that END, under 5 s at p99
#      over 20 starts; each VMM ends clean.
#   6. With a test initramfs appended that holds regress/vgfx_fake,
#      static, as /vmm-gfx: two client swm-vmm, -G venus, -R on slots 1
#      and 2, booting vgpu_client.  The agent asks PID 1 for each tag's
#      vmm-gfx, jailed; HELLO and CAPSET cross the trunk both ways, so
#      each guest gets the Venus capset and makes its context, within
#      the client's 5 s setup.  The gfx VM has its four slots' devices
#      on fake dom0 vmm-gfx (-y): the fake /vmm-gfx answers a MAP with
#      MAP_GEM, G the client's own id, which no slot device holds; the
#      gfx VM's VMM counts a strike and closes that port, and the
#      client's VMM sees its vmm-gfx hang up, nothing else broken.  A
#      slot's next client gets its vmm-gfx, ADD to CAPSET, within 5 s;
#      a client's hang-up and a client's bad message each close that
#      port alone.
#   7. With -Y, each slot's dom0 vmm-gfx a vgfx_fake -G nctx: the guest's
#      virtio_gpu driver binds all four devices, VR06 to VR09, each with its
#      own 8 GiB region, from 0x800000000 on, and the native context capset,
#      id 6, from the cache; each fake takes its HELLO and ends clean with
#      its VMM; boot to ready stays under 5 s at p99 over 20 starts, the
#      four setups made together.  A fake slot serves no native context, so
#      the image's vmm-gfx is replaced there by regress/jail_probe, static,
#      which says a line no vmm-gfx says and so ends its tag at once, and
#      one on its stderr, which PID 1 relays on the slot's console under
#      "[vmm-gfx 1] ".
#   8. The real stack on an Intel GPU, with vmm-gfx, dom0's static one,
#      given: each slot's dom0 vmm-gfx -G nctx -S in a root of the render
#      node alone, the gfx VM's own vmm-gfx (the image's) in its jail with
#      its slot's node, Venus on anv over the slot device.  The four devices
#      get i915's native context capset; two client swm-vmm, -G venus, get
#      Venus's through the trunk, make their contexts, their ring blobs and
#      their fenced commands.  Each maps its ring: the gfx VM's vmm-gfx names
#      G, the gfx VM's VMM holds it to the slot's device and asks the slot's
#      dom0 vmm-gfx for its dma-buf, and the client's VMM maps that.  Each
#      then drives a ring through its map, its reply stream a second map: the
#      commands it writes are read by vkr in the gfx VM, vkr's reply is in
#      its stream at the place it sought, and the ring's round trip is timed.
#      Venus's fence and ring round trips said; dom0's vmm-gfx on -G venus
#      does not start (Venus runs in the gfx VM alone); no vmm-gfx in the gfx
#      VM killed by its filter, no strike; each slot's vmm-gfx ends clean.  A
#      given vmm-gfx and no Intel render node fails.
#   9. A hostile image: the same, with an initramfs appended that holds the
#      swap agent (make agent-swap, GFXVM_SWAP) as /init, which names client
#      a's G for client b's MAP.  dom0 refuses it: a strike, b's port closed
#      and its device ended; client a's maps, ring and measure go on
#      untouched.  It rests on virtio-gpu's ids being one count for every
#      device (virglhack 1, which the gfx VM's PID 1 reads back): a's G is
#      then no blob of b's slot.
#  10. As the monitor starts it, as root: regress/trunk_bench -M runs
#      the monitor's own book and configs (lib/libsession/mon_gfxvm.c)
#      through the launcher.  Before the start a client gets no GPU,
#      said; then the role's parent cgroup, each slot's vmm-gfx (-G nctx
#      -S, its uid, its jail with the render node) and the VMM (-W, the
#      four -Y, the signed gfxvm image), each in the role's cgroup; two
#      clients' ports by mon_gfxvm_port and their ADDs; Venus, contexts,
#      rings and maps as in 8; trunk_bench as the compositor on client
#      1's frame channel: its SHAREABLE frame blob EXPORTed through the
#      gfx VM, one dma-buf of i915 a reply, the relay's p99 under a
#      tenth of BUS_EXPORT_MS; each DEL taken, each slot's vmm-gfx ended
#      clean, the cgroups removed.
#  11. The agent's own guest as a client on Venus, through the gfx VM: its
#      compositor says its path, GLES2 on the device, zink's GL_RENDERER and
#      the host's GPU in the Venus driver's name; a client spawned in the
#      session draws a known color, and a frame the guest sends holds it; the
#      session ends clean.  A vgpu_client on the other slot, as in 8.
#  12. The same on a volume of ROOTFS (default ~/scrotwmos-root): a
#      child the compositor spawns has MESA_LOADER_DRIVER_OVERRIDE=zink,
#      without which the root's Mesa draws with llvmpipe on Venus.
#  13. A slot's vmm-gfx killed inside the gfx VM, as test_vm_gpu.sh's leg 11
#      kills dom0's: an initramfs appended that holds regress/gfxvm_kill as
#      /init and the shipped agent as /agent, so the gfx VM is the image's and
#      slot 1's vmm-gfx is killed by its pid once client a has drawn.  Two
#      agent sessions on Venus, a on slot 1 and b on slot 2, each a client
#      drawing a known color.  PID 1 says the jail's end, the agent ends a's
#      tag, a's VMM ends the device; a draws on until its Mesa says the GPU
#      lost and wlroots tells its compositor, which lives to a clean end.  b
#      draws on, a frame at a new size, nothing broken; slot 1's next client,
#      a new tag, gets its vmm-gfx, its Venus context and its ring.
#
# Needs /dev/kvm and the gfxvm blob (make kernel, x86_64), cpio,
# vgpu_client, vgfx_fake, vgfx_fake_static and vm_wire_test.  Measured on
# a quiet box: the starts are timed.
#
# usage: test_vm_gfxvm.sh [vmm-gfx [swap-agent]]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=98

VMM="$ROOT/build/vmm/swm-vmm"
BENCH="$ROOT/build/regress/trunk_bench"
WIRE="$ROOT/build/regress/vm_wire_test"
CLIENT="$ROOT/build/regress/vgpu_client"
COLORC="$ROOT/build/regress/vm_color_client"
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
CC=0x336699		# vm_color_client's color as the window holds it
FAKE="$ROOT/build/regress/vgfx_fake_static"
YFAKE="$ROOT/build/regress/vgfx_fake"
PROBE="$ROOT/build/regress/jail_probe"
KILLI="$ROOT/build/regress/gfxvm_kill"
AGENTI="$ROOT/build/agent/scrotwmd"
GBLOB=
STARTS=20
GFX=${1:-}
SWAP=${2:-}

echo "=== The gfx VM's image ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$BENCH" ] || skip "no trunk_bench"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "gfxvm" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no gfxvm blob in the index (make kernel)"
[ "$ROOT/kernel/gfxvm.fragment" -nt "$ROOT/build/kernel/.indexed-gfxvm" ] &&
    skip "the blob is older than kernel/gfxvm.fragment (make kernel)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmgfxvm.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# verdict <log> <leg>: trunk_bench's line for the leg, and its PASS.
verdict() {
	_v=$(grep -F "trunk_bench: $2" "$1")
	echo "    ${_v:-no line}"
	case $_v in
	*": PASS")	pass "$2" ;;
	*)		fail "$2" "${_v:-no \"$2\" line}"
		[ -n "$_v" ] || tail -5 "$1" | sed 's/^/    /' ;;
	esac
}

echo "    host $(uname -r), guest $BLOB, $(cut -d' ' -f1-3 /proc/loadavg)"
L="$WORK/boot.log"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
timeout 900 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" boot $STARTS \
    < /dev/null > "$L" 2>&1
tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
grep '^trunk_bench: boot run' "$L" | sed 's/^/    /'
has "$L" " swm_gfx=trunk" "swm-vmm -W tells the guest its role"
has "$L" "heap alloc:on, heap free:on" \
    "its kernel zeroes memory at allocation and at free"
has "$L" "gfx: the agent reads the trunk" "the agent takes the trunk, caged"
has "$L" "gfx: tag 0: its vmm-gfx hung up: ended" \
    "a client's first record is ended by its END"
has "$L" "gfx: tag 1: its vmm-gfx hung up: ended" \
    "a second slot's client is ended the same"
has "$L" "gfx: tag 4: its vmm-gfx hung up: ended" \
    "a deleted slot's next tag, 4, is ended the same"
verdict "$L" "boot: each client's first record"
verdict "$L" "boot: a second slot"
verdict "$L" "boot: ready"

# 6. Two clients on vmm-gfx, the fake, inside the gfx VM.
if [ -x "$FAKE" ] && [ -x "$YFAKE" ] && [ -x "$CLIENT" ] &&
    [ -x "$WIRE" ] && command -v cpio > /dev/null 2>&1; then
	mkdir "$WORK/fake" "$WORK/client"
	cp "$FAKE" "$WORK/fake/vmm-gfx"
	(cd "$WORK/fake" && echo vmm-gfx | cpio --quiet -o -H newc -R 0:0) \
	    > "$WORK/fake.cpio"
	cp "$CLIENT" "$WORK/client/init"
	(cd "$WORK/client" && echo init | cpio --quiet -o -H newc -R 0:0) \
	    > "$WORK/client.cpio"
	echo "    the test /vmm-gfx's initramfs: $(wc -c < "$WORK/fake.cpio")" \
	    "bytes"
	FSUM=$(sha256sum "$WORK/fake.cpio" | cut -d' ' -f1)
	CSUM=$(sha256sum "$WORK/client.cpio" | cut -d' ' -f1)
	GBLOB=$(awk '$1 == "guest-std" { print $4; exit }' \
	    "$ROOT/build/kernel/index")
	GSUM=$(sha256sum "$ROOT/build/kernel/$GBLOB" | cut -d' ' -f1)
	client() {
		echo "\"$WIRE\" -P -G venus -R 9 -k 8 -B -K $GSUM -i 7" \
		    "-I $CSUM -t 60 8< \"$ROOT/build/kernel/$GBLOB\"" \
		    "7< \"$WORK/client.cpio\" < /dev/null" \
		    "> \"$WORK/client-$1.log\" 2>&1"
	}
	L="$WORK/clients.log"
	timeout 600 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
	    -i "$WORK/fake.cpio" -I "$FSUM" -y "$YFAKE" clients \
	    "$(client a)" "$(client b)" < /dev/null > "$L" 2>&1
	for f in "$L" "$WORK/client-a.log" "$WORK/client-b.log"; do
		tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
	done
	has "$L" "gfx: tag 0: added, its vmm-gfx started" \
	    "PID 1 jails slot 1's vmm-gfx at the agent's request"
	has "$L" "gfx: tag 1: added, its vmm-gfx started" \
	    "and slot 2's"
	for c in a b; do
		has "$WORK/client-$c.log" "[drm] cap set 0: id 4," \
		    "client $c: its guest gets the Venus capset through the trunk"
		has "$WORK/client-$c.log" \
		    "vgpu_client: 3d capset 6 EINVAL, capset 4 context made" \
		    "client $c: its guest makes its Venus context"
		# The closed port, met by the VMM's read (EOF) or by its next
		# send (EPIPE), whichever comes first.
		CLOSED="vgpu: vmm-gfx broke protocol: (hung up|a send failed)$"
		if grep -qE "$CLOSED" "$WORK/client-$c.log"; then
			pass "client $c: a G no slot device holds: its port closed"
		else
			fail "client $c: a G no slot device holds: its port closed"
			tail -15 "$WORK/client-$c.log" | sed 's/^/    /'
		fi
		if grep -F "broke protocol" "$WORK/client-$c.log" |
		    grep -qvE "$CLOSED"; then
			fail "client $c: its VMM sees only its own replies" \
			    "$(grep -F 'broke protocol' "$WORK/client-$c.log")"
		else
			pass "client $c: its VMM sees only its own replies"
		fi
	done
	has "$L" "trunk: bad content, strike 2 of 3" \
	    "the gfx VM's VMM: each GEM record a strike, the trunk kept"
	verdict "$L" "-Y: each slot's vmm-gfx ended clean"
	verdict "$L" "clients: a slot's next client"
	verdict "$L" "clients: a client's hang-up"
	verdict "$L" "clients: a client that sends a REPLY"
else
	skip_note "no vgfx_fake(_static), vgpu_client, vm_wire_test or cpio" 15
fi

# 7. The four slots' GPU devices, each on a fake dom0 vmm-gfx.
if [ -x "$YFAKE" ] && [ -x "$PROBE" ] &&
    command -v cpio > /dev/null 2>&1; then
	mkdir "$WORK/probe"
	cp "$PROBE" "$WORK/probe/vmm-gfx"
	(cd "$WORK/probe" && echo vmm-gfx | cpio --quiet -o -H newc -R 0:0) \
	    > "$WORK/probe.cpio"
	PSUM=$(sha256sum "$WORK/probe.cpio" | cut -d' ' -f1)
	L="$WORK/slots.log"
	timeout 900 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
	    -i "$WORK/probe.cpio" -I "$PSUM" -y "$YFAKE" boot $STARTS \
	    < /dev/null > "$L" 2>&1
	tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
	grep '^trunk_bench: boot run' "$L" | sed 's/^/    /'
	n=$(grep -c 'Initialized virtio_gpu 0.1.0 for LNRO0005' "$L")
	if [ "$n" -eq $((4 * STARTS)) ]; then
		pass "-Y: the guest's driver binds four GPU devices each boot"
	else
		fail "-Y: the guest's driver binds four GPU devices each boot" \
		    "$n bound over $STARTS boots"
	fi
	n=$(grep -c 'cap set 0: id 6, max-version 0, max-size 48' "$L")
	if [ "$n" -eq $((4 * STARTS)) ]; then
		pass "-Y: each device offers the native context capset"
	else
		fail "-Y: each device offers the native context capset" \
		    "$n over $STARTS boots"
	fi
	ok=1
	for w in 0x800000000 0xa00000000 0xc00000000 0xe00000000; do
		n=$(grep -c "Host memory window: $w +0x200000000" "$L")
		[ "$n" -eq "$STARTS" ] || ok=0
	done
	if [ $ok -eq 1 ]; then
		pass "-Y: each device its own 8 GiB region, from 32 GiB"
	else
		fail "-Y: each device its own 8 GiB region, from 32 GiB" \
		    "$(grep 'Host memory window' "$L" | head -4)"
	fi
	verdict "$L" "boot: each client's first record"
	verdict "$L" "boot: -Y, each slot's fake vmm-gfx"
	verdict "$L" "boot: ready"
	has "$L" "swm-vmm exit 0" "-Y: each VMM ends clean"
	# A slot's vmm-gfx's stderr, the probe's line, on its console.
	has "$L" "[vmm-gfx 1] jail_probe: its stderr" \
	    "a slot's vmm-gfx's stderr relayed on its slot's console"
else
	skip_note "no vgfx_fake, jail_probe or cpio" 8
fi

# 8. The real stack: dom0's slot vmm-gfx, the image's vmm-gfx, Venus.
NODE=$(render_node i915)
if [ -z "$GFX" ] || [ ! -x "$GFX" ] || [ ! -x "$CLIENT" ] ||
    [ ! -x "$WIRE" ] || [ ! -x "$YFAKE" ]; then
	skip_note "no vmm-gfx given, or no vgpu_client, vm_wire_test or \
	    vgfx_fake" 66
elif [ -z "$NODE" ]; then
	fail "the real stack: an Intel render node on i915" \
	    "none, and a vmm-gfx given"
	skip_note "no Intel render node" 65
else
	# A slot's root: the render node alone, as test_vm_gpu.sh's leg 7.
	: > "$WORK/node"
	cat > "$WORK/slot.sh" <<-EOF
		set -e
		mount --make-rprivate /
		mount --bind "$NODE" "$WORK/node"
		mount -t tmpfs none /dev/dri
		: > "$NODE"
		mount --bind "$WORK/node" "$NODE"
		mount -t tmpfs -o ro none /proc
		exec "$GFX" -G "\$2" -R 3 \${3:+-F 4 -S} -n "\$1"
	EOF
	mkdir -p "$WORK/vclient" "$WORK/empty"
	cp "$CLIENT" "$WORK/vclient/init"
	(cd "$WORK/vclient" && echo init | cpio --quiet -o -H newc -R 0:0) \
	    > "$WORK/vclient.cpio"
	(cd "$WORK/empty" && echo . | cpio --quiet -o -H newc -R 0:0) \
	    > "$WORK/empty.cpio"
	VSUM=$(sha256sum "$WORK/vclient.cpio" | cut -d' ' -f1)
	ESUM=$(sha256sum "$WORK/empty.cpio" | cut -d' ' -f1)
	SBLOB=$(awk '$1 == "guest-std" { print $4; exit }' \
	    "$ROOT/build/kernel/index")
	SSUM=$(sha256sum "$ROOT/build/kernel/$SBLOB" | cut -d' ' -f1)
	vclient() {
		echo "\"$WIRE\" -P -G venus -R 9 -k 8 -B -K $SSUM -i 7" \
		    "-I $VSUM -t 60 8< \"$ROOT/build/kernel/$SBLOB\"" \
		    "7< \"$WORK/vclient.cpio\" < /dev/null" \
		    "> \"$WORK/vclient-$1.log\" 2>&1"
	}
	L="$WORK/real.log"
	timeout 600 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
	    -i "$WORK/empty.cpio" -I "$ESUM" \
	    -g "unshare -Urm sh $WORK/slot.sh \"\$1\" nctx slot" \
	    venus "$(vclient a)" "$(vclient b)" < /dev/null > "$L" 2>&1
	for f in "$L" "$WORK/vclient-a.log" "$WORK/vclient-b.log"; do
		tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
	done
	n=$(grep -c '\[drm\] cap set 0: id 6, max-version 0, max-size 160' "$L")
	T="the real stack: the four slot devices get i915's native context"
	if [ "$n" -eq 4 ]; then
		pass "$T"
	else
		fail "$T" "$n of 4"
	fi
	for c in a b; do
		F="$WORK/vclient-$c.log"
		has "$F" "[drm] cap set 0: id 4," \
		    "the real stack, client $c: Venus's capset, from the gfx VM"
		has "$F" \
		    "vgpu_client: 3d capset 6 EINVAL, capset 4 context made" \
		    "the real stack, client $c: its Venus context made"
		T="the real stack, client $c: its ring, its commands fenced,"
		has "$F" \
		    "venus ring blob made, its commands fenced, map made" \
		    "$T its MAP served from the slot's GEM object"
		V=$(grep -F 'vgpu_client: venus fence p50' "$F")
		echo "    client $c: ${V:-no fence line}"
		has "$F" "vgpu_client: venus fence p50" \
		    "the real stack, client $c: Venus's fence round trip timed"
		V=$(grep -F 'vgpu_client: venus ring through the map' "$F")
		echo "    client $c: ${V:-no ring line}"
		has "$F" "vgpu_client: venus ring through the map: reply at" \
		    "the real stack, client $c: its ring read by vkr, replies in its map"
		V=$(grep -F 'vgpu_client: venus ring p50' "$F")
		echo "    client $c: ${V:-no ring timing}"
		has "$F" "vgpu_client: venus ring p50" \
		    "the real stack, client $c: the ring's round trip timed"
	done
	T="the real stack: each client's VMM took every MAP_REPLY"
	if grep -qF 'broke protocol' "$WORK/vclient-a.log" \
	    "$WORK/vclient-b.log"; then
		fail "$T" "$(grep -hF 'broke protocol' "$WORK"/vclient-?.log)"
	else
		pass "$T"
	fi
	# A jail's first process says its child's signal as 128 + it: 159
	# is SIGSYS, the filter's kill, which the kernel says too.
	T="the real stack: no vmm-gfx killed by its filter, no strike"
	K='fatal signal 31|a jail ended: (signal 31|status 159)|bad content, strike'
	if grep -qE "$K" "$L"; then
		fail "$T" "$(grep -E "$K" "$L" | head -2)"
	else
		pass "$T"
	fi
	verdict "$L" "-Y: each slot's vmm-gfx ended clean"

	# dom0's vmm-gfx on Venus: it does not start, and says why.
	L="$WORK/dom0.log"
	timeout 120 "$YFAKE" -g "unshare -Urm sh $WORK/slot.sh dom0 venus" \
	    -R 9 "$WIRE" -P -G venus -R 9 -k 8 -B -K "$SSUM" -i 7 \
	    -I "$VSUM" -t 60 8< "$ROOT/build/kernel/$SBLOB" \
	    7< "$WORK/vclient.cpio" < /dev/null > "$L" 2>&1
	tr -d '\r' < "$L" > "$L.t" && mv "$L.t" "$L"
	has "$L" "serves native context alone" \
	    "dom0's vmm-gfx on -G venus: it does not start, Venus is the gfx VM's"

	# 9. A hostile image: its agent names client a's G for client b.
	if [ -z "$SWAP" ] || [ ! -x "$SWAP" ]; then
		skip_note "no swap agent given (make agent-swap)" 7
	else
		mkdir "$WORK/swap"
		cp "$SWAP" "$WORK/swap/init"
		(cd "$WORK/swap" && echo init | cpio --quiet -o -H newc \
		    -R 0:0) > "$WORK/swap.cpio"
		WSUM=$(sha256sum "$WORK/swap.cpio" | cut -d' ' -f1)
		L="$WORK/swap.log"
		timeout 600 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
		    -i "$WORK/swap.cpio" -I "$WSUM" \
		    -g "unshare -Urm sh $WORK/slot.sh \"\$1\" nctx slot" \
		    venus "$(vclient sa)" "$(vclient sb)" < /dev/null \
		    > "$L" 2>&1
		for f in "$L" "$WORK/vclient-sa.log" "$WORK/vclient-sb.log"
		do
			tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
		done
		V=$(grep -F '(swap)' "$L" | head -1)
		echo "    ${V:-no swap line}"
		has "$L" "names tag 0's G" \
		    "a hostile image: its agent names client a's G for b"
		has "$L" "trunk: bad content, strike 1 of 3" \
		    "a hostile image: dom0 refuses a's G on b's slot, a strike"
		has "$WORK/vclient-sb.log" \
		    "vgpu: vmm-gfx broke protocol: hung up" \
		    "a hostile image: client b's port closed, its device ended"
		has "$WORK/vclient-sa.log" \
		    "vgpu_client: venus ring through the map: reply at" \
		    "a hostile image: client a's maps and ring untouched"
		has "$WORK/vclient-sa.log" "vgpu_client: venus ring p50" \
		    "a hostile image: client a's ring measure runs through"
		T="a hostile image: client a's VMM sees nothing broken"
		if grep -qE 'broke protocol|vgpu_client: FAIL' \
		    "$WORK/vclient-sa.log"; then
			fail "$T" "$(grep -E 'broke protocol|FAIL' \
			    "$WORK/vclient-sa.log" | head -2)"
		else
			pass "$T"
		fi
		verdict "$L" "-Y: each slot's vmm-gfx ended clean"
	fi

	# 10. The gfx VM as the monitor starts it, as root.
	if ! sudo -n true 2> /dev/null; then
		skip_note "no passwordless sudo: the monitor's start" 15
	else
		cgroup_guard
		L="$WORK/mon.log"
		sudo -n timeout 600 "$BENCH" -v "$VMM" -M "$GFX" -N "$NODE" \
		    venus "$(vclient ma)" "$(vclient mb)" < /dev/null \
		    > "$L" 2>&1
		for f in "$L" "$WORK/vclient-ma.log" "$WORK/vclient-mb.log"
		do
			sudo -n chown "$(id -u)" "$f"
			tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
		done
		verdict "$L" "-M: before the gfx VM is ready"
		verdict "$L" "-M: the gfx VM's VMM and its four slots' vmm-gfx"
		n=$(grep -c '\[drm\] cap set 0: id 6, max-version 0, max-size 160' \
		    "$L")
		T="the monitor's start: the four slot devices get native context"
		if [ "$n" -eq 4 ]; then
			pass "$T"
		else
			fail "$T" "$n of 4"
		fi
		for c in ma mb; do
			F="$WORK/vclient-$c.log"
			has "$F" "[drm] cap set 0: id 4," \
			    "the monitor's start, client $c: Venus's capset"
			has "$F" \
			    "vgpu_client: 3d capset 6 EINVAL, capset 4 context made" \
			    "the monitor's start, client $c: its Venus context"
			has "$F" \
			    "venus ring blob made, its commands fenced, map made" \
			    "the monitor's start, client $c: its ring and its map"
		done
		T="the monitor's start: no vmm-gfx killed by its filter, no strike"
		if grep -qE "$K" "$L"; then
			fail "$T" "$(grep -E "$K" "$L" | head -2)"
		else
			pass "$T"
		fi
		verdict "$L" "-M: a client's SHAREABLE frame blob EXPORTed"
		V=$(grep -F "trunk_bench: -M: EXPORT relayed" "$L")
		echo "    ${V:-no EXPORT line}"
		verdict "$L" "-M: EXPORT relayed"
		verdict "$L" "-M: each slot's vmm-gfx ended clean"
		verdict "$L" "-M: each slot's memory.max"
		verdict "$L" "-M: the role's cgroups removed"
	fi

	# agent_venus <name> <wire args> <spawn> <pattern>: the agent's own
	# guest (guest-std, the session held by vm_wire_test -s -H, with
	# the wire args) as client a on Venus through the gfx VM, a
	# vgpu_client as b, the slots' real vmm-gfx as in 8; once its
	# compositor has a renderer, spawn run in the session, and its log,
	# A, waited on until a line matches pattern.  L the bench's log.
	agent_venus() {
		A="$WORK/agent-$1.log"
		L="$WORK/agent-$1-bench.log"
		mkfifo "$WORK/hold-$1"
		AGENT="\"$WIRE\" -s -H -G venus -R 9"
		AGENT="$AGENT -K \"$ROOT/build/kernel/$SBLOB\" $2"
		AGENT="$AGENT < \"$WORK/hold-$1\" > \"$A\" 2>&1"
		timeout 600 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
		    -i "$WORK/empty.cpio" -I "$ESUM" \
		    -g "unshare -Urm sh $WORK/slot.sh \"\$1\" nctx slot" \
		    venus "$AGENT" "$(vclient "b$1")" < /dev/null > "$L" 2>&1 &
		RUN=$!
		# Read-write: the open does not wait for the session's.
		exec 3<> "$WORK/hold-$1"
		i=0
		while [ $i -lt 180 ] && ! { grep -q '^WIRE HOLDING' "$A" &&
		    grep -q 'renderer \(gles2\|pixman\)' "$A"; } 2> /dev/null
		do
			sleep 1
			i=$((i + 1))
		done
		echo "spawn $3" >&3
		i=0
		while [ $i -lt 30 ] && ! grep -q "$4" "$A"; do
			sleep 1
			i=$((i + 1))
		done
		echo >&3
		exec 3>&-
		wait $RUN
		for f in "$A" "$L"; do
			tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
		done
	}

	# 11. The agent drawing on Venus through the gfx VM: a client,
	# regress/vm_color_client as /bin/sh, spawned in the session, draws
	# a known color; a frame the guest sends holds it.
	if [ ! -x "$COLORC" ]; then
		skip_note "the agent on Venus: no vm_color_client" 8
	else
		mkdir -p "$WORK/cc/bin"
		cp "$COLORC" "$WORK/cc/bin/sh"
		(cd "$WORK/cc" && printf 'bin\nbin/sh\n' |
		    cpio --quiet -o -H newc -R 0:0) > "$WORK/color.cpio"
		agent_venus color "-I \"$WORK/color.cpio\"" vm_color_client \
		    "^WIRE FRAME .* center $CC"
		T="the agent on Venus through the gfx VM"
		has "$A" "[drm] cap set 0: id 4," "$T: Venus's capset"
		has "$A" "gpu: venus" "$T: the compositor says its path"
		has "$A" "renderer gles2 (virtio_gpu)" "$T: GLES2 on the device"
		has "$A" "GL renderer: zink Vulkan" "$T: zink's GL_RENDERER"
		has "$A" "Virtio-GPU Venus (Intel(R) " "$T: the host's GPU named"
		has "$A" "WIRE HOLDING" "$T: the session held"
		if grep -q "^WIRE FRAME .* center $CC\$" "$A"; then
			pass "$T: a client draws a known color, a frame holds it"
		else
			fail "$T: a client draws a known color, a frame holds it" \
			    "$(grep "^WIRE \(FRAME\|SPAWN\)" "$A" | tail -3)"
		fi
		has "$A" "WIRE EOF-OK" "$T: the compositor lived to a clean end"
	fi

	# 12. The root's own programs on Venus: the root's Mesa takes the
	# kernel's driver's name and tries virgl, then llvmpipe, never zink
	# by itself; the compositor names zink in every child's environment
	# (bin/scrotwmd/main.c, spawn_build_envp).  On a volume of ROOTFS,
	# a spawned env shows it.
	VOL="$WORK/root.vol"
	if [ ! -d "$ROOTFS" ] || ! make_volume "$ROOTFS" "$VOL" 4G \
	    > "$WORK/vol.log" 2>&1; then
		skip_note "the root's programs on Venus: no volume of $ROOTFS" 3
	else
		agent_venus root "-D \"$VOL\"" env \
		    "MESA_LOADER_DRIVER_OVERRIDE="
		T="the root's programs on Venus through the gfx VM"
		has "$A" "gpu: venus" "$T: the compositor says its path"
		has "$A" "MESA_LOADER_DRIVER_OVERRIDE=zink" \
		    "$T: a child's environment names zink"
		has "$A" "WIRE EOF-OK" "$T: the compositor lived to a clean end"
		rm -f "$VOL"
	fi

	# 13. A slot's vmm-gfx killed inside the gfx VM, by its pid.
	if [ ! -x "$KILLI" ] || [ ! -x "$AGENTI" ] || [ ! -x "$COLORC" ]
	then
		skip_note "a slot's vmm-gfx killed: no gfxvm_kill, agent or \
		    vm_color_client" 16
	else
		mkdir "$WORK/kill"
		cp "$KILLI" "$WORK/kill/init"
		cp "$AGENTI" "$WORK/kill/agent"
		(cd "$WORK/kill" && printf 'init\nagent\n' |
		    cpio --quiet -o -H newc -R 0:0) > "$WORK/kill.cpio"
		XSUM=$(sha256sum "$WORK/kill.cpio" | cut -d' ' -f1)
		[ -s "$WORK/color.cpio" ] || {
			mkdir -p "$WORK/cc/bin"
			cp "$COLORC" "$WORK/cc/bin/sh"
			(cd "$WORK/cc" && printf 'bin\nbin/sh\n' |
			    cpio --quiet -o -H newc -R 0:0) > "$WORK/color.cpio"
		}
		# kagent <name>: an agent's session on Venus, held on its fifo,
		# made before the bench starts: its command line is expanded
		# beside this shell's open of it.
		kagent() {
			echo "\"$WIRE\" -s -H -G venus -R 9 -K" \
			    "\"$ROOT/build/kernel/$SBLOB\" -I \"$WORK/color.cpio\"" \
			    "< \"$WORK/hold-$1\" > \"$WORK/agent-$1.log\" 2>&1"
		}
		# kwait <log> <pattern> <seconds>: until the log has it.
		kwait() {
			i=0
			while [ $i -lt "$3" ] && ! grep -q "$2" "$1" 2> /dev/null
			do
				sleep 1
				i=$((i + 1))
			done
		}
		KA="$WORK/agent-ka.log"
		KB="$WORK/agent-kb.log"
		L="$WORK/kill-bench.log"
		mkfifo "$WORK/hold-ka" "$WORK/hold-kb"
		timeout 600 "$BENCH" -v "$VMM" -k "$BLOBFILE" -K "$KSUM" \
		    -i "$WORK/kill.cpio" -I "$XSUM" \
		    -g "unshare -Urm sh $WORK/slot.sh \"\$1\" nctx slot" \
		    venus "$(kagent ka)" "$(kagent kb)" "$(vclient kc)" \
		    < /dev/null > "$L" 2>&1 &
		RUN=$!
		exec 3<> "$WORK/hold-ka" 4<> "$WORK/hold-kb"
		kwait "$KA" 'renderer \(gles2\|pixman\)' 180
		kwait "$KB" 'renderer \(gles2\|pixman\)' 60
		echo "spawn vm_color_client" >&3
		echo "spawn vm_color_client" >&4
		kwait "$KA" "^WIRE FRAME .* center $CC" 30
		kwait "$KB" "^WIRE FRAME .* center $CC" 30
		# Slot 1's vmm-gfx is killed in the gfx VM; client a draws on
		# and its output is resized, a frame each 2 s, until its
		# Mesa says the device lost and wlroots tells the compositor.
		i=0
		while [ $i -lt 60 ] &&
		    ! grep -q 'renderer: the GPU was lost' "$KA"; do
			case $((i % 2)) in
			0)	S=320x240 ;;
			*)	S=400x300 ;;
			esac
			(echo $S >&3) 2> /dev/null || break
			sleep 2
			i=$((i + 1))
		done
		sleep 2
		# Client b, on slot 2, draws on: a new size, its frames there
		# (vm_wire_test says a frame only when its color changes; the
		# last one, at the session's end, says its size).
		(echo 512x384 >&4) 2> /dev/null
		sleep 4
		(echo >&3) 2> /dev/null
		exec 3>&-
		(echo >&4) 2> /dev/null
		exec 4>&-
		wait $RUN
		for f in "$KA" "$KB" "$L" "$WORK/vclient-kc.log"; do
			tr -d '\r' < "$f" > "$f.t" && mv "$f.t" "$f"
		done
		T="a slot's vmm-gfx killed in the gfx VM"
		has "$KA" "gpu: venus" "$T: client a on Venus"
		if grep -q "^WIRE FRAME .* center $CC\$" "$KA"; then
			pass "$T: client a draws a known color first"
		else
			fail "$T: client a draws a known color first" \
			    "$(grep "^WIRE \(FRAME\|SPAWN\)" "$KA" | tail -3)"
		fi
		has "$L" "gfxvm_kill: slot 1's vmm-gfx, pid" \
		    "$T: by its pid"
		# The jail's first process says its child's SIGKILL as 137,
		# unless the agent's kill at the hang-up takes it first.
		T2="$T: PID 1 says its jail's end, killed"
		if grep -qE "gfx: a jail ended: (status 137|signal 9)" "$L"; then
			pass "$T2"
		else
			fail "$T2" "$(grep -F 'gfx: a jail ended' "$L" | head -2)"
		fi
		has "$L" "gfx: tag 0: its vmm-gfx hung up: ended" \
		    "$T: the agent ends its tag"
		has "$KA" "vgpu: vmm-gfx broke protocol" \
		    "$T: client a's VMM ends the device"
		unsplit "$KA"
		has "$KA.j" "$LOST_VENUS" \
		    "$T: client a drawing on, the GPU lost, said"
		has "$KA.j" "renderer: the GPU was lost (1 of 3)" \
		    "$T: wlroots told client a's compositor"
		has "$KA" "WIRE EOF-OK" \
		    "$T: client a's compositor lived on, to a clean end"
		if grep -q "^WIRE LAST FRAME 512x384 center $CC, " "$KB"; then
			pass "$T: client b, slot 2, draws on after it"
		else
			fail "$T: client b, slot 2, draws on after it" \
			    "$(grep "^WIRE \(LAST \)*\(FRAME\|OUTPUT\)" "$KB" |
			    tail -3)"
		fi
		hasnt "$KB" "broke protocol" \
		    "$T: client b's VMM sees nothing broken"
		has "$KB" "WIRE EOF-OK" "$T: client b ends clean"
		has "$L" "gfx: tag 4: added, its vmm-gfx started" \
		    "$T: slot 1's next client, a new tag, its vmm-gfx started"
		F="$WORK/vclient-kc.log"
		has "$F" \
		    "vgpu_client: 3d capset 6 EINVAL, capset 4 context made" \
		    "$T: slot 1's next client makes its Venus context"
		has "$F" "vgpu_client: venus ring through the map: reply at" \
		    "$T: slot 1's next client's ring read by vkr"
		verdict "$L" "-Y: each slot's vmm-gfx ended clean"
	fi
fi

tally_done
