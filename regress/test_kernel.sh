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

# Kernel truth tests: the signed guest-std blob verifies, boots and
# says hello, tampering and unknown flavors are refused; then swm-vmm
# end to end — bus wire, halt, deadline, pixel window, disk, the -k
# path on the blob itself — and the host's own kernel direct-loaded
# with make guestrd's initramfs.  qemu stands in only where swm-vmm
# cannot run.
#
# usage: sh test_kernel.sh [blobdir]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/build/kernel}"
SWMTOOL="${SWMTOOL:-$ROOT/build/installer/swmtool}"
# swmtool kernel-verify, run in the tree as the build runs it.
kv() {
	(cd "$ROOT" && "$SWMTOOL" kernel-verify "$@")
}

. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

ARCH="$(uname -m)"
case "$ARCH" in
aarch64)
	QEMU="$(command -v qemu-system-aarch64 2>/dev/null || true)"
	;;
x86_64)
	QEMU="$(command -v qemu-system-x86_64 2>/dev/null || true)"
	[ -n "$QEMU" ] || [ ! -x /usr/libexec/qemu-kvm ] || \
	    QEMU=/usr/libexec/qemu-kvm
	;;
*)
	skip "unsupported arch: $ARCH"
	;;
esac
[ -f "$OUT/index" ] || skip "no kernel artifacts (build with: make kernel)"

# The blob bakes the agent into its initramfs: a blob older than the
# kernel sources is a different program wearing this tree's name, and
# running it produces misleading FAILs, not honest ones.  Branch
# switches refresh source mtimes, so after a checkout this demands a
# rebuild even when content matches — that is the cheap side of the
# trade.
# The agent is scrotwmd (bin/scrotwmd) on libbus and libcompat,
# linked static in the musl root against the dom0 stack pinned in
# bin/swm-wl/upstream: any of those edited is a blob to rebuild too.
# Two artifacts, two source lists.  The agent is built from its own
# sources (its code and Makefile, not its man page); the kernel's config and fragment are not among them, so
# they must not be read as making it stale.  The blob is built from
# everything, the agent included, so it is stale when either is.
AGENT_SRCS="$ROOT/mk/agent.mk $ROOT/bin/swm-wl/upstream $ROOT/bin/scrotwmd/*.[ch] $ROOT/bin/scrotwmd/Makefile \
    $ROOT/bin/swm-wl/wlr-layer-shell-unstable-v1.xml \
    $ROOT/lib/libbus/* $ROOT/lib/libcompat/* \
    $ROOT/lib/libsession/session_uid.c $ROOT/lib/libsession/session_uid.h \
    $ROOT/kernel/fb_cmdline.c $ROOT/kernel/fb_cmdline.h \
    $ROOT/kernel/count.c $ROOT/kernel/count.h \
    $ROOT/kernel/modules.c $ROOT/kernel/modules.h \
    $ROOT/kernel/osrelease.c $ROOT/kernel/osrelease.h"
for _src in $AGENT_SRCS; do
	[ -f "$_src" ] || continue
	if [ "$_src" -nt "$ROOT/build/agent/scrotwmd" ]; then
		skip "the agent is older than $_src (rebuild: make agent)"
	fi
done
for _src in "$ROOT/kernel"/* "$ROOT/kernel/keys"/* \
    "$ROOT/mk/kconfig.mk" $AGENT_SRCS; do
	[ -f "$_src" ] || continue
	if [ "$_src" -nt "$OUT/.indexed-guest-std" ]; then
		skip "kernel artifacts older than $_src (rebuild: make kernel)"
	fi
done
# The blob holds the agent as $OUT/init, copied only when its bytes
# change: an agent relinked to the same bytes (check-build relinks it)
# is newer than the blob and still the blob's.  So the bytes are
# compared, and the init's time with the blob's.
if ! cmp -s "$ROOT/build/agent/scrotwmd" "$OUT/init" ||
    [ "$OUT/init" -nt "$OUT/.indexed-guest-std" ]; then
	skip "kernel artifacts older than the agent (rebuild: make kernel)"
fi

# qemu is the oracle only where our own loader cannot run: the TCG
# boot smoke everywhere, the wire over qemu on a box with no KVM or no
# backend.  Neither gates the rest.
WIRETEST="$ROOT/build/regress/vm_wire_test"
VMM="$ROOT/build/vmm/swm-vmm"
HALTTEST="$ROOT/build/regress/test_vmm_halt"
VMM_OK=0
[ -e /dev/kvm ] && [ -x "$VMM" ] && VMM_OK=1
# Five always-run artifact asserts (the fifth is the in-process signify
# verifier) and eighty-one over swm-vmm; the qemu boot leg (hello plus
# the W^X verdict, two) and the PCI reference boots (two) need qemu;
# the qemu wire leg (three) only stands in where swm-vmm cannot run.
PLAN=$((90 + (1 - VMM_OK) * 3))
[ -n "$QEMU" ] || skip_note "no qemu system emulator for $ARCH" 2

# Boot the blob; arch decides machine, console, and accelerator.
# stdin comes from /dev/null: -nographic qemu muxes its monitor on
# stdio and takes the terminal raw — run foreground from an
# interactive shell it hangs producing ZERO output until the
# timeout.
run_qemu() {
	_blob="$1"
	_log="$2"
	shift 2
	case "$ARCH" in
	aarch64)
		timeout 240 "$QEMU" -M virt -cpu max -m 512 \
		    -nographic -no-reboot -kernel "$_blob" "$@" \
		    < /dev/null > "$_log" 2>&1
		;;
	x86_64)
		timeout 240 "$QEMU" -M q35 -cpu max -m 512 \
		    -nographic -no-reboot -kernel "$_blob" \
		    -append "console=ttyS0" "$@" \
		    < /dev/null > "$_log" 2>&1
		;;
	esac
}

WORK=$(mktemp -d /tmp/swmkrn.XXXXXX)
QPID=""
VPID=""
# Only pids this script started, and the work dir.
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	[ -n "$QPID" ] && kill "$QPID" 2>/dev/null
	[ -n "$VPID" ] && kill "$VPID" 2>/dev/null
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

echo "=== kernel artifact tests ==="

# ── unit: index round-trip ──────────────────────────────────────────
LINE=$(grep '^guest-std ' "$OUT/index" | head -1 || true)
set -- $LINE
if [ $# -eq 4 ] && [ "${#3}" -eq 64 ] && [ -f "$OUT/$4" ]; then
	pass "index entry round-trips (guest-std $2)"
	BLOB_SHA="$3"
	BLOB="$4"
else
	fail "index entry malformed: '$LINE'"
	tally_done
fi

# ── positive: signature chain verifies ──────────────────────────────
if kv guest-std "$OUT" >/dev/null 2>&1; then
	pass "trust chain verifies"
else
	fail "trust chain does not verify"
fi

# ── positive: the blob boots and says hello ─────────────────────────
if [ -n "$QEMU" ]; then
	run_qemu "$OUT/$BLOB" "$WORK/serial.log" || true
	if grep -q 'guest-std hello' "$WORK/serial.log"; then
		pass "guest-std boots: hello on serial"
	else
		tail -10 "$WORK/serial.log" | sed 's/^/    /'
		fail "no hello from guest (TCG boot)"
	fi
	# W^X is required.  DEBUG_WX (pinned on in the fragment) audits the
	# kernel page tables at boot and prints the verdict; assert it is
	# clean, so a config change that maps a page writable and executable
	# in the static kernel -- dropping the STRICT_KERNEL_RWX enforcer
	# included -- is caught here.  It guards the requirement, not any
	# one option.
	if grep -q 'Checked W+X mappings: passed' "$WORK/serial.log"; then
		pass "guest kernel is W^X clean at boot (DEBUG_WX verdict)"
	else
		grep -a 'W+X' "$WORK/serial.log" | sed 's/^/    /'
		fail "guest kernel maps writable-executable pages, or DEBUG_WX did not run"
	fi
fi

# ── reference: what the guest says of a PCIe bus found through ACPI ──
# The lines swm-vmm's boot is held to below are the lines Linux prints
# for a bus another VMM declares.  QEMU's q35, booted above, declares
# its ECAM by MCFG, as swm-vmm does: the ECAM line for domain 0000 and
# the PCI0 root bridge.  QEMU's microvm with its PCIe bus and ACPI on,
# no PCI device, is the machine nearest swm-vmm's (ACPI alone, no
# port 0xCF8): the root bridge, and a PNP0C02 resource reserving its
# ECAM.  It names its ECAM by the root bridge's _CBA and gives no MCFG,
# so its early boot says "No config space access function found",
# which swm-vmm's MCFG keeps from its guest; no firmware bug either way.
if [ "$ARCH" != x86_64 ]; then
	skip_note "the PCI reference boots are x86 only" 2
elif [ -n "$QEMU" ]; then
	if grep -qE 'PCI: ECAM \[mem 0x[0-9a-f]+-0x[0-9a-f]+\] \(base 0x[0-9a-f]+\) for domain 0000 \[bus 00-' \
	    "$WORK/serial.log" && grep -q \
	    'ACPI: PCI Root Bridge \[PCI0\] (domain 0000' "$WORK/serial.log" &&
	    ! grep -q '\[Firmware Bug\]' "$WORK/serial.log"; then
		pass "reference: QEMU's q35 MCFG gives the ECAM and root bridge lines"
	else
		grep -a -i 'ecam\|root bridge' "$WORK/serial.log" | sed 's/^/    /'
		fail "reference: the q35 boot lacks the ECAM or root bridge line"
	fi
	_accel="-cpu max"
	[ -r /dev/kvm ] && [ -w /dev/kvm ] && _accel="-accel kvm -cpu host"
	# shellcheck disable=SC2086
	timeout 240 "$QEMU" -M microvm,pcie=on,acpi=on $_accel -m 512 \
	    -nographic -no-reboot -kernel "$OUT/$BLOB" \
	    -append "console=ttyS0" < /dev/null > "$WORK/microvm.log" 2>&1 || true
	if grep -q 'ACPI: PCI Root Bridge \[PCI0\] (domain 0000' \
	    "$WORK/microvm.log" && grep -qE \
	    'acpi PNP0C02:[0-9a-f]+: Reserved \[mem 0x[0-9a-f]+-0x[0-9a-f]+\]' \
	    "$WORK/microvm.log" &&
	    ! grep -q '\[Firmware Bug\]' "$WORK/microvm.log"; then
		pass "reference: QEMU's microvm PCIe bus gives the root bridge and PNP0C02 lines"
	else
		grep -a -i 'pci\|ecam\|PNP0C02' "$WORK/microvm.log" | sed 's/^/    /'
		fail "reference: the microvm boot lacks the root bridge or PNP0C02 line"
	fi
else
	skip_note "the PCI reference boots: no qemu" 2
fi

# ── negative: bit-flipped blob is refused ───────────────────────────
mkdir -p "$WORK/tampered"
cp "$OUT/index" "$OUT/index.sig" "$WORK/tampered/"
cp "$OUT/$BLOB" "$WORK/tampered/$BLOB"
printf 'X' | dd of="$WORK/tampered/$BLOB" bs=1 seek=4096 conv=notrunc 2>/dev/null
if kv guest-std "$WORK/tampered" >/dev/null 2>&1; then
	fail "tampered blob VERIFIED (trust chain broken)"
else
	pass "tampered blob refused"
fi

# ── negative: flavor missing from index is refused ──────────────────
if kv guest-nonexistent "$OUT" >/dev/null 2>&1; then
	fail "unknown flavor VERIFIED"
else
	pass "flavor missing from index refused"
fi

# ── positive+negative: the in-process verifier (the boot path) ───────
# swmtool kernel-verify above is the operator's check; this is the C
# the VMM actually boots on -- signify Ed25519 over the index, no fork.
# It needs its own binary, which check-kernel builds via kvm-tests; run
# standalone without it, note the gap rather than miscount.
if [ -x "$ROOT/build/regress/test_signify" ]; then
	if "$ROOT/build/regress/test_signify" "$ROOT" >/dev/null 2>&1; then
		pass "in-process signify verifies the index and refuses tampering"
	else
		"$ROOT/build/regress/test_signify" "$ROOT" 2>&1 | sed 's/^/    /'
		fail "in-process signify verification is broken"
	fi
else
	skip_note "test_signify not built (make check-kernel builds it)" 1
fi

# ── bus wire over virtio-console ────────────────────────────────────
#
# The guest agent (in the initramfs) serves the bus on /dev/hvc0;
# the host end is libbus verbatim against qemu's chardev socket.
# Where swm-vmm runs, the wire asserts live in its section; this is
# the oracle where swm-vmm cannot run.

if [ "$VMM_OK" -eq 1 ]; then
	echo "  note: wire asserts run over swm-vmm on this box; qemu leg not applicable"
elif [ ! -x "$WIRETEST" ]; then
	skip_note "vm_wire_test not built (make check-kernel builds it)" 3
elif [ -z "$QEMU" ]; then
	skip_note "wire over qemu: no qemu" 3
else
	QPID=""
	run_qemu "$OUT/$BLOB" "$WORK/wire-serial.log" \
	    -device virtio-serial-pci \
	    -chardev socket,id=c0,path="$WORK/wire.sock",server=on,wait=off \
	    -device virtserialport,chardev=c0 &
	QPID=$!

	# Attach the peer BEFORE the guest boots, as the compositor
	# does: qemu 11 tears the listener down when the guest opens a
	# port nobody is attached to, and an established connection is
	# also the production shape.  The handshake blocks until the
	# agent opens the port; PORT_OPEN gates delivery on both
	# transports.
	_i=0
	while [ $_i -lt 100 ]; do
		[ -S "$WORK/wire.sock" ] && break
		sleep 0.1
		_i=$((_i + 1))
	done
	timeout 120 "$WIRETEST" "$WORK/wire.sock" \
	    > "$WORK/wire.out" 2>&1 &
	WTPID=$!

	if wait_log '\[compositor nobody\] wire ready' "$WORK/wire-serial.log" 2400; then
		pass "wire: guest found the port and listens"
	else
		fail "guest never reported wire ready"
	fi

	if wait "$WTPID"; then
		pass "wire: handshake + PONG over virtio-console"
	else
		sed 's/^/    /' "$WORK/wire.out" 2>/dev/null
		tail -5 "$WORK/wire-serial.log" | sed 's/^/    /'
		fail "wire echo failed"
	fi

	if wait_log '\[compositor nobody\] wire ok' "$WORK/wire-serial.log" 50; then
		pass "wire: guest reports handshake on serial"
	else
		fail "guest never reported wire ok"
	fi

	kill "$QPID" 2>/dev/null
	wait "$QPID" 2>/dev/null
	QPID=""
fi

# ── our own loader (KVM) ────────────────────────────────────────────

if [ "$VMM_OK" -ne 1 ]; then
	skip_note "swm-vmm (needs /dev/kvm and make vmm)" 81
else
	# No wire: the agent says hello and powers off, and the power-off
	# is the guest writing SLP_EN to the sleep port our FADT names,
	# which the VMM takes as a clean end.  The guest's serial is the
	# VMM's stdout and the VMM's own words are its stderr: kept apart,
	# so nothing the guest prints can pass for the VMM's record.
	# No -u: the guest says it runs its userland as nobody, from
	# PID 1 — never root, never a user of the volume's choosing.
	if timeout 60 "$VMM" -d "$OUT" -t 20 > "$WORK/vmm.out" \
	    2> "$WORK/vmm.err" && \
	    grep -q 'guest-std hello' "$WORK/vmm.out" && \
	    grep -q '^vmm [0-9][0-9]*| guest-std no user named: userland runs as nobody' "$WORK/vmm.out" && \
	    grep -q 'guest powered off' "$WORK/vmm.err"; then
		pass "swm-vmm boots the signed blob to hello, a nobody's userland; the guest powers off through ACPI"
	else
		tail -n 4 "$WORK/vmm.out" "$WORK/vmm.err" | sed 's/^/    /'
		fail "swm-vmm boot failed, or the guest could not power off"
	fi

	# The console follows the kernel's provenance: the blob we resolved
	# from the signed index is the tree's, so hvc0.  Its first line is
	# the kernel's first, "Linux version", replayed once the console
	# port is up (kernel/patches/0003): no line before it was lost.
	if grep -q '^swm-vmm: cmdline: console=hvc0 ' "$WORK/vmm.err" && \
	    head -n 1 "$WORK/vmm.out" | tr -d '\r' | \
	    grep -q '^vmm [0-9][0-9]*| \[ *0\.000000\] Linux version '; then
		pass "swm-vmm boot: the signed blob's console is hvc0, its first line the kernel's \"Linux version\""
	else
		grep 'cmdline' "$WORK/vmm.err" | sed 's/^/    /'
		head -n 2 "$WORK/vmm.out" | sed 's/^/    /'
		fail "swm-vmm boot: the signed blob is not on hvc0, or its first lines were lost"
	fi

	# The guest's own memory types: KVM zeroes the MTRRs, which Linux
	# reads as "disabled by BIOS" and answers uncacheable for every
	# range — the window included, at any address.  The VMM sets a
	# write-back default, and the kernel says so on the way up.
	if grep -q 'MTRR map:' "$WORK/vmm.out" &&
	    ! grep -q 'MTRRs disabled' "$WORK/vmm.out"; then
		pass "the guest is given a write-back default memory type"
	else
		grep -i mtrr "$WORK/vmm.out" | sed 's/^/    /'
		fail "the guest's MTRRs are disabled: its window maps uncached"
	fi
	# A kernel that finds its tables or its CPUID at odds with itself
	# says "Firmware Bug"; ours must give it no cause.
	if grep -q 'Firmware Bug' "$WORK/vmm.out"; then
		grep 'Firmware Bug' "$WORK/vmm.out" | sed 's/^/    /'
		fail "the guest kernel reports a firmware bug: our tables or CPUID lie"
	else
		pass "swm-vmm boot: the guest kernel reports no firmware bug"
	fi
	# The PCI bus: the guest finds the root
	# bridge and bus 0's ECAM from the ACPI tables alone, the PNP0C02
	# resource reserves that ECAM, no PCI error is said, and with no
	# function registered the bus is empty: Linux names each function
	# it finds as "pci 0000:bb:dd.f: [vendor:device]", and none shows.
	# The lines are those the QEMU reference boots above show for their
	# own PCIe buses.
	if grep -q 'ACPI: PCI Root Bridge \[PCI0\] (domain 0000 \[bus 00\])' \
	    "$WORK/vmm.out" && grep -qF \
	    'ECAM [mem 0xe0000000-0xe00fffff] (base 0xe0000000) for domain 0000 [bus 00-00]' \
	    "$WORK/vmm.out"; then
		pass "swm-vmm boot: the guest finds the PCI0 root bridge and bus 0's ECAM"
	else
		grep -a -i 'pci\|ecam\|mmconfig' "$WORK/vmm.out" | sed 's/^/    /'
		fail "swm-vmm boot: no PCI0 root bridge, or no ECAM for bus 0"
	fi
	if grep -qE 'acpi PNP0C02:[0-9a-f]+: Reserved \[mem 0xe0000000-0xe00fffff\]' \
	    "$WORK/vmm.out"; then
		pass "swm-vmm boot: the PNP0C02 resource reserves the ECAM"
	else
		grep -a 'PNP0C02' "$WORK/vmm.out" | sed 's/^/    /'
		fail "swm-vmm boot: the ECAM is not reserved by a motherboard resource"
	fi
	if grep -qE 'No config space access function found|does not support PCI|not using ECAM|\[Firmware Bug\]|pci 0000:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: \[' \
	    "$WORK/vmm.out"; then
		grep -aE 'No config space|support PCI|ECAM|Firmware Bug|pci 0000:' \
		    "$WORK/vmm.out" | sed 's/^/    /'
		fail "swm-vmm boot: a PCI error line, or a function on a bus that has none"
	else
		pass "swm-vmm boot: no PCI error line, and bus 0 holds no function"
	fi
	# The VMM's record of what it loaded: the blob's exact length and
	# its sha256, on the VMM's own stream.  That digest must be the
	# index's, and sha256sum's — an implementation we did not write.
	_sum=$(sha256sum "$OUT/$BLOB" | cut -d' ' -f1)
	_len=$(wc -c < "$OUT/$BLOB" | tr -d ' ')
	if [ "$_sum" = "$BLOB_SHA" ] && \
	    grep -q "^swm-vmm: kernel $_len bytes sha256=$_sum\$" "$WORK/vmm.err"; then
		pass "swm-vmm boot: the record of the kernel is its length and the index's sha256, and sha256sum agrees"
	else
		echo "    index $BLOB_SHA, sha256sum $_sum, $_len bytes"
		grep 'sha256' "$WORK/vmm.err" | sed 's/^/    /'
		fail "the VMM's record of the kernel it booted is wrong"
	fi

	if timeout 60 "$VMM" -d "$WORK/tampered" -t 20 \
	    > "$WORK/vmm-tamper.log" 2>&1; then
		fail "swm-vmm BOOTED a tampered blob"
	else
		pass "swm-vmm refuses the tampered blob"
	fi

	# ── a VM is a session ──────────────────────────────────────────
	#
	# Same agent, same libbus bytes; the transport is our virtio-mmio
	# device, and the VMM is launched the way every session daemon
	# is: vm_wire_test -s runs the none driver — socketpair, fork,
	# exec swm-vmm -f <fd> — then speaks the bus, sends SHUTDOWN,
	# destroys, and expects EOF.  The VMM's serial console lands in
	# the same log.

	# Negative: the bus must be a socket; a stray fd number is refused
	# before the guest runs.
	if timeout 60 "$VMM" -d "$OUT" -t 5 -f 8 8< /dev/null \
	    > "$WORK/vmm-badfd.log" 2>&1; then
		fail "swm-vmm accepted a device as its bus"
	elif grep -q 'not a socket' "$WORK/vmm-badfd.log" && \
	    grep -q 'wire setup failed' "$WORK/vmm-badfd.log"; then
		pass "swm-vmm refuses a bus fd that is not a socket"
	else
		tail -3 "$WORK/vmm-badfd.log" | sed 's/^/    /'
		fail "swm-vmm failed the bad bus fd for the wrong reason"
	fi

	# -T, the trunk: it is the net device (no -n, -N), has no share
	# (-s), takes no descriptor on its bus, and its stdio is no
	# socket, as its filter lets sendmsg through.  Each refusal comes
	# before any descriptor option is looked at.
	for _x in "-n 9" "-N 10.0.0.2" "-s 9 -g 100"; do
		# shellcheck disable=SC2086
		if timeout 30 "$VMM" -T 8 $_x -d "$OUT" -t 1 < /dev/null \
		    > "$WORK/vmm-T.log" 2>&1; then
			fail "swm-vmm accepted -T with $_x"
		elif grep -q -- '-T takes no -n, -N or -s' \
		    "$WORK/vmm-T.log"; then
			pass "swm-vmm refuses -T with $_x"
		else
			tail -2 "$WORK/vmm-T.log" | sed 's/^/    /'
			fail "swm-vmm refused -T with $_x for the wrong reason"
		fi
	done
	# A client's -N address is inside the client block, or its MAC
	# could be the trunk's: one outside is refused before the device.
	for _a in 0.0.0.1 10.0.0.2; do
		if timeout 30 "$VMM" -n 9 -N "$_a::100.64.0.1:255.255.255.252" \
		    -d "$OUT" -t 1 9< /dev/null < /dev/null \
		    > "$WORK/vmm-N.log" 2>&1; then
			fail "swm-vmm accepted -N $_a"
		elif grep -q -- "-N $_a::.*: no client address first" \
		    "$WORK/vmm-N.log"; then
			pass "swm-vmm refuses -N $_a, outside the client block"
		else
			tail -2 "$WORK/vmm-N.log" | sed 's/^/    /'
			fail "swm-vmm refused -N $_a for the wrong reason"
		fi
	done
	# The clients' resolver (-D): one address, and only beside -T.
	for _d in "9.9.9:not an address" "0.0.0.0:not an address" \
	    "9.9.9.9:-D needs -T"; do
		if timeout 30 "$VMM" -D "${_d%%:*}" -d "$OUT" -t 1 \
		    9< /dev/null < /dev/null > "$WORK/vmm-D.log" 2>&1; then
			fail "swm-vmm accepted -D ${_d%%:*}"
		elif grep -q -- "${_d#*:}" "$WORK/vmm-D.log"; then
			pass "swm-vmm refuses -D ${_d%%:*}: ${_d#*:}"
		else
			tail -2 "$WORK/vmm-D.log" | sed 's/^/    /'
			fail "swm-vmm refused -D ${_d%%:*} for the wrong reason"
		fi
	done
	# The net VM's time servers (-P): a list, and only beside -T.
	for _d in "9.9.9:not 1 to 4" "1.1.1.1,,2.2.2.2:not 1 to 4" \
	    "1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4,5.5.5.5:not 1 to 4" \
	    "9.9.9.9:-P needs -T"; do
		if timeout 30 "$VMM" -P "${_d%%:*}" -d "$OUT" -t 1 \
		    9< /dev/null < /dev/null > "$WORK/vmm-P.log" 2>&1; then
			fail "swm-vmm accepted -P ${_d%%:*}"
		elif grep -q -- "${_d#*:}" "$WORK/vmm-P.log"; then
			pass "swm-vmm refuses -P ${_d%%:*}: ${_d#*:}"
		else
			tail -2 "$WORK/vmm-P.log" | sed 's/^/    /'
			fail "swm-vmm refused -P ${_d%%:*} for the wrong reason"
		fi
	done
	# A bus the trunk takes is one that takes no descriptor: a
	# socket that would is refused, before the guest exists.
	if [ ! -x "$WIRETEST" ]; then
		skip_note "vm_wire_test not built (make check-kernel builds it)" 1
	elif timeout 30 "$WIRETEST" -0 9 "$VMM" -T 8 -f 9 -d "$OUT" -t 1 \
	    8< /dev/null < /dev/null > "$WORK/vmm-Tbus.log" 2>&1; then
		fail "swm-vmm accepted -T with a bus that takes descriptors"
	elif grep -q 'the bus -f 9 takes descriptors' "$WORK/vmm-Tbus.log"
	then
		pass "swm-vmm refuses -T with a bus that takes descriptors"
	else
		tail -2 "$WORK/vmm-Tbus.log" | sed 's/^/    /'
		fail "swm-vmm refused -T's bus for the wrong reason"
	fi
	# One stdio fd a socket at a time, the others not, so each refusal
	# names its own fd.
	for _fd in 0 1 2; do
		if [ ! -x "$WIRETEST" ]; then
			skip_note "vm_wire_test not built (make check-kernel" \
			    "builds it)" 1
		elif timeout 30 "$WIRETEST" -0 "$_fd" "$VMM" -T 8 -d "$OUT" \
		    -t 1 < /dev/null > "$WORK/vmm-Tsock.log" 2>&1; then
			fail "swm-vmm accepted -T with a socket for fd $_fd"
		elif grep -q "fd $_fd is a socket" "$WORK/vmm-Tsock.log"; then
			pass "swm-vmm refuses -T with a socket for fd $_fd"
		else
			tail -2 "$WORK/vmm-Tsock.log" | sed 's/^/    /'
			fail "swm-vmm refused a socket fd $_fd for the wrong" \
			    "reason"
		fi
	done
	if timeout 60 "$VMM" -T 8 -d "$OUT" -t 5 8< /dev/null < /dev/null \
	    > "$WORK/vmm-Tnull.log" 2>&1; then
		fail "swm-vmm accepted a device as its trunk control socket"
	elif grep -q 'not a SEQPACKET socket' "$WORK/vmm-Tnull.log" && \
	    grep -q 'net setup failed' "$WORK/vmm-Tnull.log"; then
		pass "swm-vmm refuses a trunk control fd that is not a socket"
	else
		tail -3 "$WORK/vmm-Tnull.log" | sed 's/^/    /'
		fail "swm-vmm refused the bad trunk fd for the wrong reason"
	fi

	# The halt reaches a guest that never exits: hostile is exit 2.
	# timeout: a lost kick must FAIL here, not hang the harness.
	if [ -x "$HALTTEST" ]; then
		if timeout 60 "$HALTTEST" > "$WORK/halt.out" 2>&1; then
			pass "swm-vmm halts a spinning guest: hostile 2, peer 0," \
			    "deadline 0; its RAM a memfd another process maps"
		else
			sed 's/^/    /' "$WORK/halt.out"
			fail "swm-vmm halt did not reach a spinning guest"
		fi
	else
		skip_note "test_vmm_halt not built" 1
	fi

	# The -t deadline fires on its own.
	timeout 60 "$VMM" -d "$OUT" -t 1 > "$WORK/vmm-alarm.log" 2>&1
	RC=$?
	if [ "$RC" -eq 0 ] && \
	    grep -q 'signal 14, stopping guest' "$WORK/vmm-alarm.log"; then
		pass "swm-vmm stops clean on its deadline"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-alarm.log" | sed 's/^/    /'
		fail "swm-vmm did not stop cleanly on its deadline"
	fi

	# TERM ends a guest nobody is talking to, cleanly.
	"$VMM" -d "$OUT" -t 400 > "$WORK/vmm-term.log" 2>&1 &
	VPID=$!
	wait_log 'guest-std hello' "$WORK/vmm-term.log" 300
	kill -TERM "$VPID" 2>/dev/null
	# Bounded: a TERM that does not land is the regression this leg
	# exists to catch — it must FAIL, not hang the harness on wait.
	_i=0
	while [ $_i -lt 300 ]; do
		kill -0 "$VPID" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	if kill -0 "$VPID" 2>/dev/null; then
		kill -9 "$VPID" 2>/dev/null
		wait "$VPID" 2>/dev/null
		RC=137
	else
		wait "$VPID"
		RC=$?
	fi
	VPID=""
	if [ "$RC" -eq 0 ] && \
	    grep -q 'signal 15, stopping guest' "$WORK/vmm-term.log"; then
		pass "swm-vmm stops clean on TERM"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-term.log" | sed 's/^/    /'
		fail "swm-vmm did not stop cleanly on TERM"
	fi

	FBTEST="$ROOT/build/regress/test_vmm_fb"
	if [ ! -x "$FBTEST" ]; then
		skip_note "test_vmm_fb not built" 1
	elif timeout 180 "$FBTEST" "$VMM" "$OUT" > "$WORK/fb.log" 2>&1; then
		pass "the pixel window reaches the compositor read-only"
	else
		sed 's/^/    /' "$WORK/fb.log" | tail -8
		fail "the pixel window did not reach the compositor"
	fi

	# The guest's serial rides the VMM's stdout.  A log reader that
	# went away must not let the guest's next byte end the VMM by
	# SIGPIPE, with none of the exit codes: the deadline must still
	# be what ends it, and the exit still 0.
	( timeout 60 "$VMM" -d "$OUT" -t 5 < /dev/null 2> "$WORK/vmm-pipe.err"
	  echo "vmm exit=$?" > "$WORK/vmm-pipe.rc" ) | head -c 1 > /dev/null
	if grep -q '^vmm exit=0$' "$WORK/vmm-pipe.rc" 2>/dev/null && \
	    grep -q 'signal 14, stopping guest' "$WORK/vmm-pipe.err"; then
		pass "swm-vmm outlives a serial reader that went away"
	else
		cat "$WORK/vmm-pipe.rc" 2>/dev/null | sed 's/^/    /'
		tail -3 "$WORK/vmm-pipe.err" | sed 's/^/    /'
		fail "swm-vmm did not survive the serial pipe closing"
	fi

	# ── the disk ───────────────────────────────────────────────────
	#
	# A -b that is not a regular read-write file is refused before
	# the guest exists.  A real one is /dev/vda inside, XFS from the
	# host's mkfs, and the guest bumps a number on it every boot: the
	# second boot reading what the first wrote is the reboot proof.
	# No wire, so the guest says its piece and powers off.
	if timeout 60 "$VMM" -d "$OUT" -t 5 -b 8 8<> /dev/null < /dev/null \
	    > "$WORK/vmm-baddisk.log" 2>&1; then
		fail "swm-vmm accepted /dev/null as a disk"
	elif grep -q 'not a regular file' "$WORK/vmm-baddisk.log" && \
	    grep -q 'disk setup failed' "$WORK/vmm-baddisk.log"; then
		pass "swm-vmm refuses a disk that is not a regular file"
	else
		tail -3 "$WORK/vmm-baddisk.log" | sed 's/^/    /'
		fail "swm-vmm failed the bad disk for the wrong reason"
	fi

	# One kernel per boot: -k excludes the blob's -d and -F, and -i
	# means nothing without -k, since the blob carries its initramfs.
	if timeout 30 "$VMM" -k 99 -d "$OUT" -t 1 < /dev/null \
	    > "$WORK/vmm-kd.log" 2>&1; then
		fail "swm-vmm accepted -k together with -d"
	elif grep -q 'takes no -d or -F' "$WORK/vmm-kd.log"; then
		pass "swm-vmm refuses -k together with -d"
	else
		tail -2 "$WORK/vmm-kd.log" | sed 's/^/    /'
		fail "swm-vmm refused -k with -d for the wrong reason"
	fi
	# -B says what the -k file is; with no -k there is nothing to say.
	if timeout 30 "$VMM" -d "$OUT" -B -t 1 < /dev/null \
	    > "$WORK/vmm-B.log" 2>&1; then
		fail "swm-vmm accepted -B without -k"
	elif grep -q -- '-B needs -k' "$WORK/vmm-B.log"; then
		pass "swm-vmm refuses -B without -k"
	else
		tail -2 "$WORK/vmm-B.log" | sed 's/^/    /'
		fail "swm-vmm refused -B without -k for the wrong reason"
	fi
	if timeout 30 "$VMM" -d "$OUT" -i 99 -t 1 < /dev/null \
	    > "$WORK/vmm-i.log" 2>&1; then
		fail "swm-vmm accepted -i without -k"
	elif grep -q 'needs -k' "$WORK/vmm-i.log"; then
		pass "swm-vmm refuses -i without -k"
	else
		tail -2 "$WORK/vmm-i.log" | sed 's/^/    /'
		fail "swm-vmm refused -i without -k for the wrong reason"
	fi

	# A digest is a promise about a file the launcher opened: -K
	# without -k, and -I without -i, name nothing to hold it to.  A
	# file that reads otherwise boots nothing and gets no record —
	# the refusal the blob gets against its signed index — and an
	# initramfs refused leaves the kernel's record standing alone.
	_zero=0000000000000000000000000000000000000000000000000000000000000000
	if timeout 30 "$VMM" -d "$OUT" -K "$_zero" -t 1 < /dev/null \
	    > "$WORK/vmm-K.log" 2>&1; then
		fail "swm-vmm accepted -K without -k"
	elif grep -q '^swm-vmm: -K needs -k' "$WORK/vmm-K.log"; then
		pass "swm-vmm refuses -K without -k"
	else
		tail -2 "$WORK/vmm-K.log" | sed 's/^/    /'
		fail "swm-vmm refused -K without -k for the wrong reason"
	fi
	if timeout 30 "$VMM" -k 8 -I "$_zero" -t 1 8< "$OUT/$BLOB" < /dev/null \
	    > "$WORK/vmm-I.log" 2>&1; then
		fail "swm-vmm accepted -I without -i"
	elif grep -q '^swm-vmm: -I needs -i' "$WORK/vmm-I.log"; then
		pass "swm-vmm refuses -I without -i"
	else
		tail -2 "$WORK/vmm-I.log" | sed 's/^/    /'
		fail "swm-vmm refused -I without -i for the wrong reason"
	fi
	if timeout 30 "$VMM" -k 8 -K 0123abc -t 1 8< "$OUT/$BLOB" < /dev/null \
	    > "$WORK/vmm-Kshort.log" 2>&1; then
		fail "swm-vmm accepted a digest that is not 64 hex digits"
	elif grep -q '^swm-vmm: -K: not a sha256 in 64 hex digits' "$WORK/vmm-Kshort.log"; then
		pass "swm-vmm refuses a digest that is not 64 hex digits"
	else
		tail -2 "$WORK/vmm-Kshort.log" | sed 's/^/    /'
		fail "swm-vmm refused the short digest for the wrong reason"
	fi
	# The guest's user is the launcher's word, held to the grammar
	# the guest itself accepts: an id of zero is never a user, and
	# is refused before anything is opened.
	if timeout 30 "$VMM" -k 8 -u 'root:0:0' -t 1 8< "$OUT/$BLOB" < /dev/null \
	    > "$WORK/vmm-u.log" 2>&1; then
		fail "swm-vmm accepted -u with uid 0"
	elif grep -q '^swm-vmm: -u: not name:uid:gid' "$WORK/vmm-u.log"; then
		pass "swm-vmm refuses -u with uid 0"
	else
		tail -2 "$WORK/vmm-u.log" | sed 's/^/    /'
		fail "swm-vmm refused -u for the wrong reason"
	fi
	# The guest's parser ends its token at a space, as a command line
	# needs; the VMM's argument must be the token and nothing after
	# it, or whoever passes -u could append kernel parameters.
	if timeout 30 "$VMM" -k 8 -u 'vm1:500001:500001 panic=0' -t 1 \
	    8< "$OUT/$BLOB" < /dev/null > "$WORK/vmm-u2.log" 2>&1; then
		fail "swm-vmm accepted -u with a second token behind it"
	elif grep -q '^swm-vmm: -u: not name:uid:gid' "$WORK/vmm-u2.log"; then
		pass "swm-vmm refuses -u with anything behind the token"
	else
		tail -2 "$WORK/vmm-u2.log" | sed 's/^/    /'
		fail "swm-vmm refused the trailing token for the wrong reason"
	fi
	timeout 30 "$VMM" -k 8 -K "$_zero" -t 5 8< "$OUT/$BLOB" < /dev/null \
	    > "$WORK/vmm-Kbad.log" 2>&1
	RC=$?
	if [ "$RC" -eq 1 ] && \
	    grep -q '^swm-vmm: kernel: sha256 [0-9a-f]* is not the expected 0000' \
	    "$WORK/vmm-Kbad.log" && \
	    ! grep -q 'bytes sha256=' "$WORK/vmm-Kbad.log"; then
		pass "swm-vmm -K: a kernel whose digest is not the launcher's boots nothing and gets no record"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-Kbad.log" | sed 's/^/    /'
		fail "the kernel with the wrong digest was not refused, or was recorded"
	fi
	head -c 4096 /dev/urandom > "$WORK/rd.bin"
	timeout 30 "$VMM" -k 8 -i 7 -I "$_zero" -t 5 8< "$OUT/$BLOB" \
	    7< "$WORK/rd.bin" < /dev/null > "$WORK/vmm-Ibad.log" 2>&1
	RC=$?
	if [ "$RC" -eq 1 ] && \
	    grep -q '^swm-vmm: kernel [0-9]* bytes sha256=' "$WORK/vmm-Ibad.log" && \
	    grep -q '^swm-vmm: initrd: sha256 [0-9a-f]* is not the expected 0000' \
	    "$WORK/vmm-Ibad.log" && \
	    ! grep -q '^swm-vmm: initrd [0-9]* bytes sha256=' "$WORK/vmm-Ibad.log"; then
		pass "swm-vmm -I: an initramfs whose digest is not the launcher's boots nothing; the kernel is recorded, the initramfs is not"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-Ibad.log" | sed 's/^/    /'
		fail "the initramfs with the wrong digest was not refused, or was recorded"
	fi
	rm -f "$WORK/rd.bin"

	# The blob is itself a bzImage.  -k boots the TAMPERED copy from
	# a descriptor: its flipped byte sits in a setup sector the direct
	# loader never executes, so it boots the same; no chain is checked
	# and the log says so; the record is the digest of what was read
	# — sha256sum's of the tampered file, not the index's — and the
	# guest powers off through ACPI.  The -k path proven without a
	# host kernel, and proven to read the descriptor it was given.
	# Then: an initrd the size of RAM is refused by its size before a
	# byte of it is read, a device as the kernel and a truncated
	# kernel are refused before the guest runs, and -k never takes
	# the blob's -F.
	_tsum=$(sha256sum "$WORK/tampered/$BLOB" | cut -d' ' -f1)
	_tlen=$(wc -c < "$WORK/tampered/$BLOB" | tr -d ' ')
	if timeout 60 "$VMM" -k 8 -t 20 8< "$WORK/tampered/$BLOB" < /dev/null \
	    > "$WORK/vmm-kblob.out" 2> "$WORK/vmm-kblob.err" && \
	    grep -q 'booting kernel fd 8 (as it is)' "$WORK/vmm-kblob.err" && \
	    [ "$_tsum" != "$BLOB_SHA" ] && \
	    grep -q "^swm-vmm: kernel $_tlen bytes sha256=$_tsum\$" \
	    "$WORK/vmm-kblob.err" && \
	    grep -q 'guest-std hello' "$WORK/vmm-kblob.out" && \
	    grep -q 'guest powered off' "$WORK/vmm-kblob.err"; then
		pass "swm-vmm -k boots the tampered blob from its descriptor, unverified, recorded as read"
	else
		tail -n 4 "$WORK/vmm-kblob.out" "$WORK/vmm-kblob.err" | sed 's/^/    /'
		fail "swm-vmm -k did not boot the tampered blob from its descriptor, or misrecorded it"
	fi
	# The disposables' kernels, each its index's blob, boot under
	# swm-vmm and power off: the one with an IP stack, which no box
	# without a network path boots as a session, and the one with none.
	_dok=1
	for _f in disposable disposable-nonet; do
		_b=$(awk -v f="$_f" '$1 == f { print $4; exit }' "$OUT/index")
		if [ -z "$_b" ] || ! timeout 60 "$VMM" -k 8 -t 20 \
		    8< "$OUT/$_b" < /dev/null > "$WORK/vmm-$_f.out" \
		    2> "$WORK/vmm-$_f.err" || ! grep -q ' hello' \
		    "$WORK/vmm-$_f.out" || ! grep -q 'guest powered off' \
		    "$WORK/vmm-$_f.err"; then
			echo "    $_f: ${_b:-no line in the index}"
			tail -n 3 "$WORK/vmm-$_f.out" "$WORK/vmm-$_f.err" \
			    2> /dev/null | sed 's/^/    /'
			_dok=0
		fi
	done
	if [ "$_dok" -eq 1 ]; then
		pass "the disposables' two kernels boot under swm-vmm"
	else
		fail "a disposable's kernel did not boot under swm-vmm"
	fi
	# Nothing said it is the tree's blob, so it is not taken for one:
	# the same bytes, on -k with no -B, get ttyS0 (vmm/main.c).  The
	# console is chosen by provenance, never by -k or the file.
	if grep -q '^swm-vmm: cmdline: console=ttyS0 ' "$WORK/vmm-kblob.err" && \
	    tr -d '\r' < "$WORK/vmm-kblob.out" | \
	    grep -q 'printk: console \[ttyS0\] enabled'; then
		pass "swm-vmm -k with no -B: a kernel not said to be the blob boots on ttyS0"
	else
		grep -h 'cmdline\|console \[' "$WORK/vmm-kblob.err" "$WORK/vmm-kblob.out" | \
		    sed 's/^/    /'
		fail "swm-vmm -k with no -B: the console is not ttyS0"
	fi
	# "The size of RAM": an initrd as large as the guest's RAM leaves no
	# room above the kernel and is refused by its size before a byte is
	# read.  RAM is pinned with -m (raw bytes) so the case does not drift
	# with the default -- at the 3 GiB default this would be a 3 GiB test
	# file; 128 MiB is above the floor, the kernel fits, a 128 MiB initrd
	# cannot.
	truncate -s 128M "$WORK/hole.img"
	if timeout 30 "$VMM" -k 8 -i 7 -m 134217728 -t 1 8< "$OUT/$BLOB" 7< "$WORK/hole.img" \
	    < /dev/null > "$WORK/vmm-kbig.log" 2>&1; then
		fail "swm-vmm accepted an initrd the size of the guest's RAM"
	elif grep -q 'initrd: [0-9]* bytes, wanted' "$WORK/vmm-kbig.log" && \
	    ! grep -q 'initrd [0-9]* bytes sha256=' "$WORK/vmm-kbig.log"; then
		pass "swm-vmm refuses an initrd the size of RAM by its size, before reading it"
	else
		tail -3 "$WORK/vmm-kbig.log" | sed 's/^/    /'
		fail "the oversize initrd was refused for the wrong reason, or read first"
	fi
	rm -f "$WORK/hole.img"
	if timeout 30 "$VMM" -k 8 -t 1 8< /dev/null < /dev/null \
	    > "$WORK/vmm-knull.log" 2>&1; then
		fail "swm-vmm accepted a device as its kernel"
	elif grep -q 'kernel fd 8: not a regular file' "$WORK/vmm-knull.log"; then
		pass "swm-vmm refuses a kernel descriptor that is not a regular file"
	else
		tail -3 "$WORK/vmm-knull.log" | sed 's/^/    /'
		fail "the device kernel was refused for the wrong reason"
	fi
	head -c 2M "$OUT/$BLOB" > "$WORK/truncated.img"
	if timeout 30 "$VMM" -k 8 -t 5 8< "$WORK/truncated.img" < /dev/null \
	    > "$WORK/vmm-ktrunc.log" 2>&1; then
		fail "swm-vmm booted a truncated kernel"
	elif grep -q 'payload shorter than its header says' \
	    "$WORK/vmm-ktrunc.log"; then
		pass "swm-vmm refuses a truncated kernel by its own header"
	else
		tail -3 "$WORK/vmm-ktrunc.log" | sed 's/^/    /'
		fail "the truncated kernel was refused for the wrong reason, or not"
	fi
	rm -f "$WORK/truncated.img"
	if timeout 30 "$VMM" -k 8 -F guest-std -t 1 8< "$OUT/$BLOB" < /dev/null \
	    > "$WORK/vmm-kF.log" 2>&1; then
		fail "swm-vmm accepted -k together with -F"
	elif grep -q 'takes no -d or -F' "$WORK/vmm-kF.log"; then
		pass "swm-vmm refuses -k together with -F"
	else
		tail -2 "$WORK/vmm-kF.log" | sed 's/^/    /'
		fail "swm-vmm refused -k with -F for the wrong reason"
	fi

	# The descriptor options are checked before anything is opened:
	# no two may name the same file (a guest handed its disk as its
	# next initramfs would author its own PID 1), and stdio is never
	# one of them (0 and 1 are the guest's console, 2 the VMM's log).
	if timeout 30 "$VMM" -k 8 -i 8 -t 1 8< "$OUT/$BLOB" < /dev/null \
	    > "$WORK/vmm-same.log" 2>&1; then
		fail "swm-vmm accepted one file as both kernel and initrd"
	elif grep -q 'name the same file' "$WORK/vmm-same.log"; then
		pass "swm-vmm refuses one file as both kernel and initrd"
	else
		tail -2 "$WORK/vmm-same.log" | sed 's/^/    /'
		fail "the shared file was refused for the wrong reason"
	fi
	if timeout 30 "$VMM" -k 0 -t 1 < "$OUT/$BLOB" \
	    > "$WORK/vmm-stdio.log" 2>&1; then
		fail "swm-vmm accepted stdin as its kernel"
	elif grep -q 'stdio is not an option' "$WORK/vmm-stdio.log"; then
		pass "swm-vmm refuses stdio as a descriptor option"
	else
		tail -2 "$WORK/vmm-stdio.log" | sed 's/^/    /'
		fail "stdin was refused for the wrong reason"
	fi

	# /dev/kvm by descriptor (-M), as the monitor hands it to a VMM
	# whose root has no /dev: the kvm device, read-write, and nothing
	# else.  Without -M (every other leg here) the VMM opens it itself.
	if timeout 30 "$VMM" -M 9 -k 8 -t 1 8< "$OUT/$BLOB" 9<> /dev/null \
	    < /dev/null > "$WORK/vmm-M-file.log" 2>&1; then
		fail "swm-vmm accepted another device as /dev/kvm"
	elif grep -q 'not /dev/kvm' "$WORK/vmm-M-file.log"; then
		pass "swm-vmm refuses -M on a descriptor that is not /dev/kvm"
	else
		tail -2 "$WORK/vmm-M-file.log" | sed 's/^/    /'
		fail "-M on another device was refused for the wrong reason"
	fi
	timeout 30 "$VMM" -M 9 -k 8 -t 2 8< "$OUT/$BLOB" 9<> /dev/kvm \
	    < /dev/null > "$WORK/vmm-M.out" 2> "$WORK/vmm-M.log"
	if grep -q 'booting kernel fd 8' "$WORK/vmm-M.log" &&
	    ! grep -q 'vm setup failed' "$WORK/vmm-M.log"; then
		pass "swm-vmm boots on the /dev/kvm it was handed (-M)"
	else
		tail -3 "$WORK/vmm-M.log" | sed 's/^/    /'
		fail "swm-vmm did not boot on its -M descriptor"
	fi

	# Four vcpus (-c): the signed guest brings every one up, by the
	# MADT, the per-vcpu cpuid and KVM's INIT/SIPI, and powers off.
	timeout 60 "$VMM" -d "$OUT" -c 4 -t 30 < /dev/null \
	    > "$WORK/vmm-c4.out" 2> "$WORK/vmm-c4.log"
	RC=$?
	if [ "$RC" -eq 0 ] &&
	    grep -aq 'smp: Brought up 1 node, 4 CPUs' "$WORK/vmm-c4.out" &&
	    grep -aq 'guest powered off' "$WORK/vmm-c4.log"; then
		pass "swm-vmm -c 4: the guest brings up 4 CPUs and powers off"
	else
		grep -a 'smp:\|smpboot' "$WORK/vmm-c4.out" | sed 's/^/    /'
		tail -3 "$WORK/vmm-c4.log" | sed 's/^/    /'
		fail "swm-vmm -c 4: not 4 CPUs, or no clean end (rc=$RC)"
	fi

	# A kernel that crashes: a bzImage whose payload is ud2, with the
	# header fields the loader demands and nothing else.  The guest
	# triple-faults at its first instruction and the VMM says so with
	# exit 3, not a clean 0 — the -t backstop would give 0, so a
	# missed crash shows.
	_put() {	# _put <offset> <bytes>, into $_IMG
		printf "$2" | dd of="$_IMG" bs=1 seek="$1" \
		    conv=notrunc 2>/dev/null
	}
	_skeleton() {	# _skeleton <image>: the header, payload zeros
		_IMG="$1"
		head -c 4096 /dev/zero > "$_IMG"
		_put 497 '\001'			# setup_sects 1
		_put 500 '\300'			# syssize 192 paragraphs
		_put 510 '\125\252'		# the boot flag
		_put 514 'HdrS'
		_put 518 '\014\002'		# protocol 2.12
		_put 556 '\377\377\377\177'	# initrd_addr_max
		_put 600 '\000\000\020'		# pref_address 1M
		_put 608 '\000\000\200'		# init_size 8M
	}
	_skeleton "$WORK/crash.img"
	_put 1024 '\017\013'		# ud2
	timeout 30 "$VMM" -k 8 -t 5 8< "$WORK/crash.img" < /dev/null \
	    > "$WORK/vmm-crash.log" 2>&1
	RC=$?
	if [ "$RC" -eq 3 ] && grep -q 'shutdown: rip=' "$WORK/vmm-crash.log"; then
		pass "swm-vmm reports a guest that triple-faults as exit 3, not a clean stop"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-crash.log" | sed 's/^/    /'
		fail "a crashed guest was not reported as exit 3"
	fi
	rm -f "$WORK/crash.img"

	# A kernel that asks to reboot: the same skeleton, its payload a
	# write of the reset value to the reset register the FADT names.
	# A reboot is its own end, exit 4 — neither the clean stop the -t
	# backstop would give nor a crash — so the launcher can decide
	# what a guest that reboots gets.  First it writes three bytes to
	# COM1 — an escape, then "Q!" — and the VMM's stdout must carry
	# the text and not the escape: a guest console cannot drive the
	# operator's terminal.
	_skeleton "$WORK/reboot.img"
	# mov dx,0x3f8; mov al,0x1b; out; mov al,'Q'; out; mov al,'!'; out;
	# mov dx,0x602; mov al,0xcf; out dx,al
	_put 1024 '\146\272\370\003\260\033\356\260\121\356\260\041\356\146\272\002\006\260\317\356'
	timeout 30 "$VMM" -k 8 -t 5 8< "$WORK/reboot.img" < /dev/null \
	    > "$WORK/vmm-reboot.log" 2>&1
	RC=$?
	if [ "$RC" -eq 4 ] && grep -q 'guest asked to reboot' "$WORK/vmm-reboot.log"; then
		pass "swm-vmm reports a guest that writes the reset register as exit 4, a reboot"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-reboot.log" | sed 's/^/    /'
		fail "a rebooting guest was not reported as exit 4"
	fi
	if grep -q 'Q!' "$WORK/vmm-reboot.log" && \
	    ! LC_ALL=C grep -q "$(printf '\033')" "$WORK/vmm-reboot.log" && \
	    ! LC_ALL=C grep -q "$(printf '\r')" "$WORK/vmm-reboot.log"; then
		pass "the guest's serial passes text and drops control bytes, carriage return included"
	else
		LC_ALL=C od -c "$WORK/vmm-reboot.log" | head -3 | sed 's/^/    /'
		fail "the guest's serial passed an escape, or dropped the text"
	fi
	rm -f "$WORK/reboot.img"

	# A guest that never stops talking: the same skeleton, its payload
	# an endless loop of one byte to COM1.  The VMM's stdout is a log
	# or the operator's terminal, and a userland cannot be allowed to
	# fill either: past the budget the bytes are dropped and the VMM
	# says so once on stderr, then the deadline ends the guest.
	_skeleton "$WORK/flood.img"
	# mov dx,0x3f8; mov al,'A'; 1: out dx,al; jmp 1b
	_put 1024 '\146\272\370\003\260\101\356\353\375'
	timeout 60 "$VMM" -k 8 -t 8 8< "$WORK/flood.img" < /dev/null \
	    > "$WORK/vmm-flood.out" 2> "$WORK/vmm-flood.err"
	RC=$?
	_bytes=$(wc -c < "$WORK/vmm-flood.out" | tr -d ' ')
	_said=$(grep -c 'serial budget of .* spent' "$WORK/vmm-flood.err")
	# The budget counts whole framed lines (vmm/serial.c), the guest's
	# cut at SERIAL_LINE_MAX: the flood is one line, "vmm <pid>| " and
	# its bytes, over and over.  Exactly as many of them as fit the
	# budget: one more is past it, one fewer is a broken counter, and
	# the prefix's length is the pid's, so the line is read back.
	_line=$(head -n 1 "$WORK/vmm-flood.out" | wc -c | tr -d ' ')
	# All but the last line: that is the line the guest had open when it
	# was stopped, ended at the VMM's end -- the same shape, shorter.
	_kinds=$(head -n -1 "$WORK/vmm-flood.out" | sort -u | wc -l | tr -d ' ')
	_want=-1
	[ "$_line" -gt 0 ] && _want=$((1048576 / _line * _line))
	# Then the end the VMM held, at most 64 KiB of the same lines.
	if [ "$RC" -eq 0 ] && [ "$_said" -eq 1 ] && [ "$_kinds" -eq 1 ] && \
	    head -n 1 "$WORK/vmm-flood.out" | grep -q '^vmm [0-9][0-9]*| AA*$' && \
	    tail -n 1 "$WORK/vmm-flood.out" | grep -q '^vmm [0-9][0-9]*| AA*$' && \
	    [ "$_bytes" -ge "$_want" ] && \
	    [ "$_bytes" -le $((_want + 65536)) ]; then
		pass "a guest that floods its serial is cut at the budget in whole lines, said once"
	else
		echo "    exit=$RC bytes=$_bytes want=$_want line=$_line kinds=$_kinds said=$_said"
		tail -3 "$WORK/vmm-flood.err" | sed 's/^/    /'
		fail "a flooding guest was not cut at the serial budget"
	fi
	rm -f "$WORK/flood.img"

	# ── the host's own kernel ────────────────────────────────────────
	#
	# Not our blob: the kernel the host runs, as it is on /boot, with
	# the initramfs make guestrd builds from our agent and the host's
	# modules.  It finds the serial port and our devices through the
	# ACPI tables, inserts the modules, mounts the disk, and counts —
	# the same proof as the blob's, on the kernel a real VM boots.
	# Needs the kernel readable, its modules, modprobe, mkfs.xfs, cpio,
	# and zstd where the modules are packed with it.
	HOSTK="/boot/vmlinuz-$(uname -r)"
	HOSTMODS="/lib/modules/$(uname -r)"
	_tools=1
	for _t in mkfs.xfs modprobe cpio; do
		command -v "$_t" > /dev/null 2>&1 || _tools=0
	done
	if [ -d "$HOSTMODS" ] && \
	    [ -n "$(find "$HOSTMODS" -name '*.ko.zst' -print -quit 2>/dev/null)" ] && \
	    ! command -v zstd > /dev/null 2>&1; then
		_tools=0
	fi
	if [ ! -r "$HOSTK" ] || [ ! -d "$HOSTMODS" ] || [ "$_tools" -ne 1 ]; then
		skip_note "host kernel $HOSTK, its modules, mkfs.xfs, modprobe, cpio or zstd missing" 10
	elif ! MAKEFLAGS= MAKELEVEL= make -s -f "$ROOT/mk/guestrd.mk" guestrd \
	    GUESTRD_KERNEL="$HOSTK" GUESTRD_AGENT="$ROOT/build/agent/scrotwmd" \
	    GUESTRD="$WORK/guest.cpio" GUESTRD_STAMPS="$WORK/guestrd" \
	    > "$WORK/guestrd.log" 2>&1; then
		sed 's/^/    /' "$WORK/guestrd.log" | tail -5
		fail "make guestrd could not build the host kernel's initramfs"
		fail "host kernel: the record: not reached"
		fail "host kernel: the console: not reached"
		fail "host kernel: the agent boots: not reached"
		fail "host kernel: the modules load: not reached"
		fail "host kernel: the disk counts: not reached"
		fail "host kernel: the wire: not reached"
		fail "host kernel: the launcher's record of the kernel: not reached"
		fail "host kernel: the launcher's record of the initramfs: not reached"
		fail "host kernel: the launcher's console: not reached"
	else
		# What the builder resolved, from its own word; the agent's
		# count must match it, and the kernel's own lines must show
		# the disk the modules brought.
		_want=$(sed -n 's/^guestrd: .* modules://p' "$WORK/guestrd.log" | \
		    wc -w | tr -d ' ')
		truncate -s 512M "$WORK/hostdisk.img"
		mkfs.xfs -q "$WORK/hostdisk.img" > "$WORK/mkfs-host.log" 2>&1 || \
		    sed 's/^/    /' "$WORK/mkfs-host.log"
		# The VMM is told what the launcher expects of both files,
		# from sha256sum here; a file that read otherwise would boot
		# nothing.  The guest's serial (stdout, CR LF) and the VMM's
		# own words (stderr) kept apart: the record is asserted on
		# the VMM's.
		_ksum=$(sha256sum "$HOSTK" | cut -d' ' -f1)
		_klen=$(wc -c < "$HOSTK" | tr -d ' ')
		_rsum=$(sha256sum "$WORK/guest.cpio" | cut -d' ' -f1)
		_rlen=$(wc -c < "$WORK/guest.cpio" | tr -d ' ')
		for _n in 1 2; do
			timeout 60 "$VMM" -k 8 -K "$_ksum" -i 7 -I "$_rsum" -t 15 \
			    -b 9 8< "$HOSTK" 7< "$WORK/guest.cpio" \
			    9<> "$WORK/hostdisk.img" \
			    < /dev/null > "$WORK/vmm-host$_n.log" \
			    2> "$WORK/vmm-host$_n.err"
			tr -d '\r' < "$WORK/vmm-host$_n.log" > "$WORK/vmm-host$_n.txt"
		done
		# The record: what the VMM says it loaded is what sha256sum
		# says the files are, exact lengths, kernel and initramfs.
		if grep -q "^swm-vmm: kernel $_klen bytes sha256=$_ksum\$" \
		    "$WORK/vmm-host1.err" && \
		    grep -q "^swm-vmm: initrd $_rlen bytes sha256=$_rsum\$" \
		    "$WORK/vmm-host1.err"; then
			pass "host kernel: the VMM's record of kernel and initramfs matches sha256sum"
		else
			grep 'sha256' "$WORK/vmm-host1.err" | sed 's/^/    /'
			fail "host kernel: the VMM's record of what it booted is wrong"
		fi
		# The agent's lines have no trailing anchor: PID 1 and the kernel
		# share this console, and a printk can land between the words
		# and the newline.  The line's start, after the VMM's frame, is
		# the anchor that matters: a relayed line carries its prefix
		# there, never this.
		if grep -q '^vmm [0-9][0-9]*| guest-std hello' "$WORK/vmm-host1.txt" && \
		    grep -q 'ACPI: DSDT.*SWMVMM' "$WORK/vmm-host1.txt" && \
		    grep 'Kernel command line:' "$WORK/vmm-host1.txt" | \
		    grep -qv 'virtio_mmio.device=' && \
		    grep -q 'guest powered off' "$WORK/vmm-host1.err"; then
			pass "host kernel: $(basename "$HOSTK") reads our tables, no device token, boots our agent, powers off"
		else
			grep -E 'guest-std|swm-vmm|panic|DSDT|command line' \
			    "$WORK/vmm-host1.txt" | tail -8 | sed 's/^/    /'
			fail "host kernel: the agent never said hello, or the tables were not read"
		fi
		# A config's own kernel: nothing says it is the tree's, so its
		# console is ttyS0, as it always was, and /init has its console
		# before it runs.
		if grep -q '^swm-vmm: cmdline: console=ttyS0 ' "$WORK/vmm-host1.err" && \
		    grep 'Kernel command line:' "$WORK/vmm-host1.txt" | \
		    grep -q 'console=ttyS0 '; then
			pass "host kernel: a config's own kernel boots on ttyS0"
		else
			grep -h 'cmdline\|command line' "$WORK/vmm-host1.err" \
			    "$WORK/vmm-host1.txt" | sed 's/^/    /'
			fail "host kernel: the console is not ttyS0"
		fi
		# make guestrd was given only the kernel file; the archive it
		# built must name the running kernel, and the agent under it
		# must find no skew and insert every module on the build's
		# list.  That the version came from the header and not from
		# uname is test_guestrd's decoy case.
		if grep -q "for $(uname -r)," "$WORK/guestrd.log" && \
		    grep -q "^vmm [0-9][0-9]*| guest-std modules $_want loaded for $(uname -r)" \
		    "$WORK/vmm-host1.txt" && \
		    ! grep -q 'guest-std kernel skew' "$WORK/vmm-host1.txt"; then
			pass "host kernel: make guestrd's archive names $(uname -r), the agent finds no skew and inserted all $_want modules"
		else
			grep -E 'guest-std|module' "$WORK/vmm-host1.txt" | tail -8 | \
			    sed 's/^/    /'
			fail "host kernel: not every module loaded, or a skew was reported"
		fi
		for _n in 1 2; do
			if grep -q '^vmm [0-9][0-9]*| guest-std nobody root on /dev/vda' "$WORK/vmm-host$_n.txt" && \
			    grep -q '^vmm [0-9][0-9]*| guest-std nobody initramfs deleted: [1-9][0-9]* entries' "$WORK/vmm-host$_n.txt" && \
			    grep -q "^vmm [0-9][0-9]*| guest-std nobody disk boot $_n" "$WORK/vmm-host$_n.txt" && \
			    grep -q 'virtio_blk virtio[0-9]*: \[vda\]' "$WORK/vmm-host$_n.txt" && \
			    grep -q 'XFS (vda): Ending clean mount' "$WORK/vmm-host$_n.txt"; then
				pass "host kernel boot $_n: vda by the host's virtio_blk, XFS the root, counted $_n"
			else
				grep -E 'guest-std|vda|XFS' "$WORK/vmm-host$_n.txt" | \
				    tail -8 | sed 's/^/    /'
				fail "host kernel boot $_n: no disk count, or not by the modules"
			fi
		done
		# The wire under the host kernel, launched as a VM session
		# is: vm_wire_test -s through the none driver, which opens
		# the kernel and the initramfs, hashes them, says so, and
		# hands the VMM descriptors and the digests it must find.
		# The launcher's record must be sha256sum's.
		if [ ! -x "$WIRETEST" ]; then
			skip_note "vm_wire_test not built (make check-kernel builds it)" 4
		else
			timeout 120 "$WIRETEST" -s -K "$HOSTK" -I "$WORK/guest.cpio" \
			    > "$WORK/wire-host.out" 2> "$WORK/wire-host.err"
			RC=$?
			tr -d '\r' < "$WORK/wire-host.out" > "$WORK/wire-host.txt"
			# The answer came from the guest's compositor, relayed by
			# its PID 1 under the prefix, and PID 1 says from the
			# kernel's record that the compositor is the user the
			# launcher folded the session's name into — the number
			# the launcher printed, no other.
			_wuid=$(sed -n 's/^WIRE UID \([0-9][0-9]*\)$/\1/p' "$WORK/wire-host.txt" | head -1)
			if [ "$RC" -eq 0 ] && grep -q 'WIRE PONG-OK' "$WORK/wire-host.txt" && \
			    grep -q '^vmm [0-9][0-9]*| \[compositor wire\] wire ok$' "$WORK/wire-host.txt" && \
			    [ -n "$_wuid" ] && \
			    grep -q "^vmm [0-9][0-9]*| guest-std wire compositor uid $_wuid gid $_wuid nnp 1 bnd 0" "$WORK/wire-host.txt"; then
				pass "host kernel: the wire answers through the none driver, kernel and initramfs as descriptors, from the session's user"
			else
				echo "    exit=$RC"
				grep -hE 'WIRE|guest-std|swm-vmm|session' "$WORK/wire-host.txt" \
				    "$WORK/wire-host.err" | tail -8 | sed 's/^/    /'
				fail "host kernel: the wire failed through the none driver"
			fi
			if grep -q "session wire: kernel $HOSTK $_klen bytes sha256=$_ksum\$" \
			    "$WORK/wire-host.err"; then
				pass "host kernel: the launcher's record of the kernel is sha256sum's"
			else
				grep 'session wire' "$WORK/wire-host.err" | sed 's/^/    /'
				fail "host kernel: the launcher's record of the kernel is wrong or missing"
			fi
			if grep -q "session wire: initrd $WORK/guest.cpio $_rlen bytes sha256=$_rsum\$" \
			    "$WORK/wire-host.err"; then
				pass "host kernel: the launcher's record of the initramfs is sha256sum's"
			else
				grep 'session wire' "$WORK/wire-host.err" | sed 's/^/    /'
				fail "host kernel: the launcher's record of the initramfs is wrong or missing"
			fi
			# The launcher opened a config's kernel_path, not the
			# blob, and says nothing more: ttyS0.
			if grep -q 'swm-vmm: cmdline: console=ttyS0 ' \
			    "$WORK/wire-host.txt" "$WORK/wire-host.err"; then
				pass "host kernel: the launcher gives a config's kernel no -B: ttyS0"
			else
				grep -h 'cmdline' "$WORK/wire-host.txt" \
				    "$WORK/wire-host.err" | sed 's/^/    /'
				fail "host kernel: through the launcher, the console is not ttyS0"
			fi
		fi
	fi

	if ! command -v mkfs.xfs > /dev/null 2>&1; then
		skip_note "mkfs.xfs not installed; the disk boots need a filesystem" 3
	else
		# Sparse: mkfs.xfs wants 300M and the guest touches a page.
		truncate -s 512M "$WORK/disk.img"
		mkfs.xfs -q "$WORK/disk.img" > "$WORK/mkfs.log" 2>&1 || \
		    sed 's/^/    /' "$WORK/mkfs.log"
		# No wire: the guest counts, scans 5s for a vport, and
		# powers itself off through ACPI, which ends the VMM; the
		# deadline is the backstop.
		for _n in 1 2; do
			timeout 60 "$VMM" -d "$OUT" -t 15 -b 9 9<> "$WORK/disk.img" \
			    < /dev/null > "$WORK/vmm-disk$_n.log" 2>&1
			# The guest's console is a tty: its lines end CR LF.
			# The disk is the root, the count is on it, and it was
			# left clean by the boot before: a root powered off
			# read-write is recovered, not mounted clean.
			tr -d '\r' < "$WORK/vmm-disk$_n.log" > "$WORK/vmm-disk$_n.txt"
			if grep -q '^vmm [0-9][0-9]*| guest-std nobody root on /dev/vda' "$WORK/vmm-disk$_n.txt" && \
			    grep -q '^vmm [0-9][0-9]*| guest-std nobody initramfs deleted: [1-9][0-9]* entries' "$WORK/vmm-disk$_n.txt" && \
			    grep -q "^vmm [0-9][0-9]*| guest-std nobody disk boot $_n" "$WORK/vmm-disk$_n.txt" && \
			    grep -q 'XFS (vda): Ending clean mount' "$WORK/vmm-disk$_n.txt"; then
				pass "boot $_n: the guest rooted on /dev/vda, mounted clean, counted $_n"
			else
				grep -E 'guest-std|virtio|vda|XFS|xfs' "$WORK/vmm-disk$_n.log" | \
				    tail -8 | sed 's/^/    /'
				fail "boot $_n: no disk count from the guest"
			fi
		done

		# The GSP firmware: the signed blob with the indexed gpu-fw
		# archive as -i, on a root of Void's layout, /lib a link to
		# usr/lib with a usr/lib/firmware of its own.  The archive is
		# the whole GPU's sign: PID 1 inserts NVIDIA's modules on it,
		# and with no NVIDIA GPU the driver says so and is gone, its
		# two modules after it with it, while every other module of
		# the list is in: the DRM helpers and nouveau, its last (a
		# module, never built in: it probed the GPU at boot, and no
		# nouveau line is here), so no driver version is found, the
		# root's own firmware stays (the bind over /lib/firmware is
		# proven on real hardware), PID 1 keeps the agent in place of
		# the archive's glibc compositor, shuts the loader, and the
		# guest powers off.
		_fwl=$(grep '^gpu-fw-ga10x ' "$OUT/index" | head -1 || true)
		set -- $_fwl
		if [ $# -ne 4 ] || [ ! -f "$OUT/$4" ]; then
			skip_note "no gpu-fw line in the index (make gpu-fw MIRROR=...)" 1
		else
			_fwsha=$3
			_fwblob=$4
			printf '%s\n' /dummy '0 0' 'd--755 0 0' \
			    'lib l--777 0 0 usr/lib' 'usr d--755 0 0' \
			    'lib d--755 0 0' 'firmware d--755 0 0' '$' '$' '$' \
			    > "$WORK/fwroot.proto"
			truncate -s 512M "$WORK/fwdisk.img"
			mkfs.xfs -q -p "$WORK/fwroot.proto" "$WORK/fwdisk.img" \
			    > "$WORK/mkfs-fw.log" 2>&1 || \
			    sed 's/^/    /' "$WORK/mkfs-fw.log"
			timeout 120 "$VMM" -k 8 -B -K "$BLOB_SHA" -i 7 \
			    -I "$_fwsha" -m 1073741824 -t 20 -b 9 \
			    8< "$OUT/$BLOB" 7< "$OUT/$_fwblob" \
			    9<> "$WORK/fwdisk.img" < /dev/null \
			    > "$WORK/vmm-fw.log" 2>&1
			tr -d '\r' < "$WORK/vmm-fw.log" > "$WORK/vmm-fw.txt"
			_nin=$(($(grep -vc '/nvidia[^/]*\.ko$' "$OUT/modules/modules.gpu" 2>/dev/null || echo 0)))
			if grep -q 'NVRM: No NVIDIA GPU found' "$WORK/vmm-fw.txt" && \
			    grep -q '| guest-std nobody /lib/modules/[^ ]*/nvidia.ko errno=19' "$WORK/vmm-fw.txt" && \
			    grep -q '/nouveau\.ko$' "$OUT/modules/modules.gpu" && \
			    grep -q "| guest-std nobody modules $_nin loaded for .* from /modules.gpu" "$WORK/vmm-fw.txt" && \
			    ! grep -q 'nouveau.*probe' "$WORK/vmm-fw.txt" && \
			    grep -q '| guest-std nobody modules: the loader shut' "$WORK/vmm-fw.txt" && \
			    grep -q '| guest-std nobody gpu: no NVIDIA driver: /proc/driver/nvidia/version: errno 2' "$WORK/vmm-fw.txt" && \
			    grep -q '| guest-std nobody initramfs deleted: [1-9][0-9]* entries' "$WORK/vmm-fw.txt" && \
			    grep -q '| guest-std nobody gpu: no compositor on nouveau: the agent, with pixman' "$WORK/vmm-fw.txt" && \
			    grep -q 'guest powered off' "$WORK/vmm-fw.txt"; then
				pass "gpu-fw: the archive given, NVIDIA's modules tried: no GPU, the driver gone, nouveau's module in, the loader shut, the agent draws"
			else
				grep -E 'guest-std|firmware|initrd|NVRM|modules|panic' \
				    "$WORK/vmm-fw.txt" | tail -12 | sed 's/^/    /'
				fail "gpu-fw: the archive did not bring NVIDIA's modules and nouveau's, or the loader stayed open"
			fi
		fi
	fi

	if [ ! -x "$WIRETEST" ]; then
		skip_note "vm_wire_test not built (make check-kernel builds it)" 9
	else
		# The filter on every thread of a VMM that has a bus.  The
		# console's io thread exists before the install, so a filter
		# that reached the vcpu thread alone would leave the thread
		# that reads the peer outside it, and the group leader's
		# status would still say 2.  vm_wire_test -H holds the VMM
		# after the handshake until a newline on its stdin lets go.
		mkfifo "$WORK/hold"
		exec 4<> "$WORK/hold"
		# Kept apart: WIRE lines and the guest serial on stdout, the
		# VMM's own words (the census marker among them) on stderr,
		# so the census guard below reads a stream no guest can write.
		timeout 300 "$WIRETEST" -s -H < "$WORK/hold" \
		    > "$WORK/vmm-hold.out" 2> "$WORK/vmm-hold.err" &
		_hp=$!
		if wait_log 'WIRE HOLDING' "$WORK/vmm-hold.out" 300; then
			VPID=$(sed -n 's/^WIRE SESSION pid \([0-9][0-9]*\) bus fd.*$/\1/p' \
			    "$WORK/vmm-hold.out" | head -1)
			_threads=0
			_filtered=0
			for _t in /proc/"$VPID"/task/*/status; do
				_threads=$((_threads + 1))
				grep -q '^Seccomp:[[:space:]]*2$' "$_t" 2>/dev/null && \
				    _filtered=$((_filtered + 1))
			done
			if [ -n "$VPID" ] && [ "$_threads" -ge 2 ] && \
			    [ "$_filtered" -eq "$_threads" ] && \
			    ! grep -q 'census build' "$WORK/vmm-hold.err"; then
				pass "swm-vmm serves its guest under its own seccomp filter on all $_threads threads"
			else
				echo "    threads=$_threads filtered=$_filtered"
				grep -h '^Seccomp' /proc/"$VPID"/task/*/status 2>/dev/null | \
				    sed 's/^/    /'
				fail "swm-vmm has a thread outside its seccomp filter"
			fi
		else
			tail -n 5 "$WORK/vmm-hold.out" "$WORK/vmm-hold.err" | sed 's/^/    /'
			fail "swm-vmm never reached the hold; the filter on its threads not asserted"
		fi
		echo >&4
		wait "$_hp" 2>/dev/null
		exec 4>&-

		# The session: launched, spoken to, shut down, destroyed.
		if timeout 300 "$WIRETEST" -s > "$WORK/vmm-wire.log" 2>&1; then
			pass "swm-vmm session: launched through the none driver, handshake + PONG"
		else
			tail -8 "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "swm-vmm session failed"
		fi
		# The tables are the only way the guest can have found its
		# wire: the DSDT was read, and its command line carries no
		# device token.
		if grep -q 'ACPI: DSDT.*SWMVMM' "$WORK/vmm-wire.log" && \
		    grep 'Kernel command line:' "$WORK/vmm-wire.log" | \
		    grep -qv 'virtio_mmio.device='; then
			pass "swm-vmm session: the guest read our ACPI tables, no device token on its command line"
		else
			grep -E 'DSDT|command line' "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "the guest never saw our DSDT, or a device token is back"
		fi
		# The launcher opened the signed blob (session_blob_open) and
		# said so (-B): hvc0.
		if grep -q 'swm-vmm: cmdline: console=hvc0 ' "$WORK/vmm-wire.log"; then
			pass "swm-vmm session: the launcher says the blob is the tree's: hvc0"
		else
			grep 'cmdline' "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "swm-vmm session: the launcher's blob is not on hvc0"
		fi
		_wuid=$(tr -d '\r' < "$WORK/vmm-wire.log" | sed -n 's/^WIRE UID \([0-9][0-9]*\)$/\1/p' | head -1)
		tr -d '\r' < "$WORK/vmm-wire.log" > "$WORK/vmm-wire.txt"
		if grep -q '^vmm [0-9][0-9]*| \[compositor wire\] wire ok$' "$WORK/vmm-wire.txt" && \
		    [ -n "$_wuid" ] && \
		    grep -q '^vmm [0-9][0-9]*| guest-std wire compositor holds no /dev/mem' "$WORK/vmm-wire.txt" && \
		    grep -q "^vmm [0-9][0-9]*| guest-std wire compositor uid $_wuid gid $_wuid nnp 1 bnd 0" "$WORK/vmm-wire.txt"; then
			pass "swm-vmm session: guest reports handshake on serial, from the session's user, holding no /dev/mem"
		else
			grep 'guest-std\|WIRE UID' "$WORK/vmm-wire.log" | tail -4 | sed 's/^/    /'
			fail "swm-vmm guest never reported wire ok, or not as the session's user"
		fi
		if grep -q '\[compositor wire\] shutdown' "$WORK/vmm-wire.log"; then
			pass "swm-vmm session: SHUTDOWN over the bus powers the guest off"
		else
			fail "guest did not act on SHUTDOWN"
		fi
		# SHUTDOWN ends the guest by its own hand: it powers off
		# through ACPI, the VMM exits, destroy finds it gone within
		# the grace and never needs the TERM.
		if grep -q 'WIRE DESTROY-OK' "$WORK/vmm-wire.log" && \
		    grep -q 'guest powered off' "$WORK/vmm-wire.log" && \
		    grep -q 'WIRE EOF-OK' "$WORK/vmm-wire.log"; then
			pass "swm-vmm session: SHUTDOWN powers the guest off, destroy finds it gone, the bus reads EOF"
		else
			grep -E 'WIRE|stopping|powered' "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "SHUTDOWN did not end the session by the guest's own power-off"
		fi

		# TERM inside the SHUTDOWN grace: grace=0 lands the TERM
		# while the agent is still reading the SHUTDOWN, and the
		# signal must win cleanly — destroy, EOF, no wedge.
		if SWM_SHUTDOWN_GRACE_MS=0 timeout 300 "$WIRETEST" -s \
		    > "$WORK/vmm-graze.log" 2>&1 && \
		    grep -q 'WIRE DESTROY-OK' "$WORK/vmm-graze.log" && \
		    grep -q 'WIRE EOF-OK' "$WORK/vmm-graze.log"; then
			pass "swm-vmm session: TERM during the SHUTDOWN grace stays clean"
		else
			tail -6 "$WORK/vmm-graze.log" | sed 's/^/    /'
			fail "TERM during the SHUTDOWN grace broke the contract"
		fi

		# Death is contained: kill -9 the VMM, the bus reads EOF.
		# The driver then destroys the already-reaped pid: fast,
		# ESRCH/ECHILD-tolerant, no recycled-pid SIGKILL.
		if timeout 300 "$WIRETEST" -s -k > "$WORK/vmm-kill.log" 2>&1 && \
		    grep -q 'WIRE EOF-OK after kill' "$WORK/vmm-kill.log" && \
		    grep -q 'WIRE REAPED-OK' "$WORK/vmm-kill.log" && \
		    grep -q 'WIRE DESTROY-REAPED-OK' "$WORK/vmm-kill.log"; then
			pass "swm-vmm session: kill -9 reaches the bus as EOF, reaped"
		else
			tail -6 "$WORK/vmm-kill.log" | sed 's/^/    /'
			fail "a killed VMM did not surface as EOF"
		fi
	fi
fi

tally_done
